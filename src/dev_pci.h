/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_pci.h - PCI configuration space (mechanism #1, ports CF8h/CFCh-CFFh).
 *
 * Included by vslop_core.h. Just enough PCI for an operating system to find
 * the devices that need it, with no memory-mapped I/O: a host bridge, an ISA
 * bridge, and the IDE controller (dev_ata.h), modelled on the Intel 440FX /
 * PIIX3 chipset that QEMU's "pc" machine also uses, so stock drivers bind:
 *
 *   00.0  8086:1237  host bridge (i440FX)
 *   01.0  8086:7000  ISA bridge (PIIX3)
 *   01.1  8086:7010  IDE controller (PIIX3), legacy ports, bus-master DMA
 *   01.3  8086:7113  power management (PIIX4), ACPI registers (dev_pm.h)
 *
 * Each function has a 256-byte configuration space and a per-byte mask of
 * which bits the guest may change; base address registers report their size
 * the standard way (write all ones, read back the mask). Port CF9h is the
 * chipset's reset control register.
 */

typedef struct PciFn {
    uint8_t dev, fn;
    uint8_t cfg[256];
    uint8_t wmask[256];
    void (*cfg_written)(struct PciFn *f);   /* device hook: after any write */
} PciFn;

static PciFn pci_fns[8];
static PciFn *pci_ide;       /* the IDE function, for dev_ata.h */
static int pci_nfns;
static uint32_t pci_addr;    /* CF8h */

static void pm_pci_add(void);
static void pci_put16(PciFn *f, int off, uint16_t v) { f->cfg[off] = L8(v); f->cfg[off + 1] = H8(v); }

static PciFn *pci_fn_new(uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device,
                         uint32_t class_rev, uint8_t header_type)
{
    PciFn *f = &pci_fns[pci_nfns++];
    memset(f, 0, sizeof *f);
    f->dev = dev; f->fn = fn;
    pci_put16(f, 0x00, vendor);
    pci_put16(f, 0x02, device);
    f->cfg[0x08] = (uint8_t)class_rev;              /* revision */
    f->cfg[0x09] = (uint8_t)(class_rev >> 8);       /* programming interface */
    f->cfg[0x0A] = (uint8_t)(class_rev >> 16);      /* subclass */
    f->cfg[0x0B] = (uint8_t)(class_rev >> 24);      /* class */
    f->cfg[0x0E] = header_type;
    f->wmask[0x04] = 0x07;                          /* command: I/O, memory, bus master */
    f->wmask[0x0C] = f->wmask[0x0D] = 0xFF;         /* cache line size, latency timer */
    f->wmask[0x3C] = 0xFF;                          /* interrupt line (scratch for the OS) */
    for (int i = 0x40; i < 0x100; i++) f->wmask[i] = 0xFF;  /* chipset-specific registers */
    return f;
}

static PciFn *pci_find(uint32_t addr)
{
    if (!(addr & 0x80000000u) || ((addr >> 16) & 0xFF)) return NULL;   /* disabled, or not bus 0 */
    uint8_t dev = (addr >> 11) & 0x1F, fn = (addr >> 8) & 7;
    for (int i = 0; i < pci_nfns; i++)
        if (pci_fns[i].dev == dev && pci_fns[i].fn == fn) return &pci_fns[i];
    return NULL;
}

static uint32_t pci_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx;
    if (port == 0xCF8 && sz == 4) return pci_addr;
    if (port < 0xCFC) return sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
    PciFn *f = pci_find(pci_addr);
    if (!f) return sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
    int off = (int)(pci_addr & 0xFC) + (port - 0xCFC);
    uint32_t v = 0;
    for (int i = 0; i < sz && off + i < 256; i++) v |= (uint32_t)f->cfg[off + i] << (8 * i);
    return v;
}
static void pci_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    if (port == 0xCF8 && sz == 4) { pci_addr = v & 0x80FFFFFCu; return; }
    if (port == 0xCF9 && sz == 1) { if (v & 4) ATOM_XCHG(&g_reset, 1); return; }  /* PIIX reset control */
    if (port < 0xCFC) return;
    PciFn *f = pci_find(pci_addr);
    if (!f) return;
    int off = (int)(pci_addr & 0xFC) + (port - 0xCFC);
    for (int i = 0; i < sz && off + i < 256; i++) {
        uint8_t m = f->wmask[off + i], b = (uint8_t)(v >> (8 * i));
        f->cfg[off + i] = (uint8_t)((f->cfg[off + i] & ~m) | (b & m));
    }
    if (f->cfg_written) f->cfg_written(f);
}

/* An I/O BAR's current base, or 0 if I/O decoding is off. */
static uint16_t pci_io_bar(const PciFn *f, int off)
{
    if (!(f->cfg[0x04] & 1)) return 0;
    return (uint16_t)((f->cfg[off] | (f->cfg[off + 1] << 8)) & 0xFFFC);
}

static void pci_reset(void)
{
    pci_nfns = 0;
    pci_addr = 0;
    pci_fn_new(0, 0, 0x8086, 0x1237, 0x06000002u, 0x00);         /* host bridge */
    pci_fn_new(1, 0, 0x8086, 0x7000, 0x06010000u, 0x80);         /* ISA bridge; multi-function */
    PciFn *ide = pci_fn_new(1, 1, 0x8086, 0x7010, 0x01018000u, 0x00);
    /* Programming interface 80h: both channels in legacy mode (fixed ports
     * 1F0h/170h, IRQ 14/15), with bus-master DMA through BAR4: 16 I/O ports,
     * placed at C000h the way a BIOS would. */
    pci_put16(ide, 0x04, 0x0005);              /* I/O decoding and bus mastering on */
    pci_put16(ide, 0x20, 0xC001);              /* BAR4: I/O space */
    ide->wmask[0x20] = 0xF0; ide->wmask[0x21] = 0xFF;   /* 16 ports: low 4 bits fixed */
    pci_ide = ide;
    ide->cfg[0x41] = 0x80;                     /* IDETIM: primary channel decode enable */
    ide->cfg[0x43] = 0x80;                     /* ... secondary */
    pm_pci_add();                              /* 01.3, power management (dev_pm.h) */
}

static void pci_register(void)
{
    pci_reset();
    bus_add_port(0xCF8, 0xCFF, pci_in, pci_out, NULL);
}
