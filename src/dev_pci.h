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
 *
 * For device modules (a display, disk or network controller...):
 *  - pci_add_device(fn) in the module's register function: fn() is called at
 *    every reset to create the module's function(s) with pci_fn_new().
 *  - pci_bar_mem()/pci_bar_io() declare a BAR; pci_bar_addr() reads where
 *    the guest put it (0 = unplaced or decoding off). The cfg_written hook
 *    runs after every configuration write: move bus_add_mmio()/bus_add_port()
 *    ranges there. The built-in BIOS places unplaced BARs (pci_bios_place());
 *    a UEFI firmware or the OS places them otherwise.
 *  - pci_irq(f, level): the device's interrupt condition. Goes out as an MSI
 *    on each rising edge if the guest enabled the MSI capability
 *    (pci_add_msi()), else on the INTx line: pin p of slot s is PIIX PIRQ
 *    (s + p - 1) & 3, which reaches I/O APIC input 16 + that (the DSDT's _PRT
 *    says the same) and, if the guest routed it (ISA bridge 60h-63h), a PIC
 *    IRQ. Lines are shared: the level is the OR of every function on it.
 */

typedef struct PciFn {
    uint8_t dev, fn;
    uint8_t cfg[256];
    uint8_t wmask[256];
    void (*cfg_written)(struct PciFn *f);   /* device hook: after any write */
    void *ctx;                               /* the device module's own state */
    uint8_t msi_cap;                         /* offset of the MSI capability, 0 = none */
    uint8_t irq_level;                       /* pci_irq() state */
} PciFn;

static PciFn pci_fns[16];
static PciFn *pci_isa;       /* the ISA bridge: PIRQ routing registers 60h-63h */
static void (*pci_adders[8])(void);
static int pci_nadders;
static PciFn *pci_ide;       /* the IDE function, for dev_ata.h */
static int pci_nfns;
static uint32_t pci_addr;    /* CF8h */

static void pm_pci_add(void);
static void ioapic_set_irq(int pin, int level);
static void pic_set_irq(int irq, int level);
static void pci_put16(PciFn *f, int off, uint16_t v) { f->cfg[off] = L8(v); f->cfg[off + 1] = H8(v); }

static PciFn *pci_fn_new(uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device,
                         uint32_t class_rev, uint8_t header_type)
{
    if (pci_nfns >= (int)(sizeof pci_fns / sizeof pci_fns[0])) die("too many PCI functions");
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
    f->wmask[0x05] = 0x04;                          /* ... interrupt disable */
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

/* ---- BARs */
/* Memory BAR `i` (0-5) of `size` bytes (a power of two, at least 16);
 * 64-bit ones take BARs i and i+1. */
MAYBE_UNUSED static void pci_bar_mem(PciFn *f, int i, uint32_t size, int is64, int prefetch)
{
    int off = 0x10 + 4 * i;
    uint32_t m = ~(size - 1) & ~0xFu;
    for (int k = 0; k < 4; k++) f->wmask[off + k] = (uint8_t)(m >> (8 * k));
    f->cfg[off] = (uint8_t)((is64 ? 4 : 0) | (prefetch ? 8 : 0));
    if (is64) for (int k = 4; k < 8; k++) f->wmask[off + k] = 0xFF;
}
MAYBE_UNUSED static void pci_bar_io(PciFn *f, int i, uint32_t size)
{
    int off = 0x10 + 4 * i;
    uint32_t m = ~(size - 1) & 0xFFFCu;
    f->wmask[off] = (uint8_t)m; f->wmask[off + 1] = (uint8_t)(m >> 8);
    f->cfg[off] = 1;
}
/* Where BAR i is now, or 0 if unplaced or its decoding is off. */
MAYBE_UNUSED static uint64_t pci_bar_addr(const PciFn *f, int i)
{
    int off = 0x10 + 4 * i;
    uint32_t lo = (uint32_t)f->cfg[off] | (uint32_t)f->cfg[off + 1] << 8 | (uint32_t)f->cfg[off + 2] << 16 | (uint32_t)f->cfg[off + 3] << 24;
    if (lo & 1) return (f->cfg[0x04] & 1) ? (lo & 0xFFFCu) : 0;
    if (!(f->cfg[0x04] & 2)) return 0;
    uint64_t a = lo & ~0xFu;
    if ((lo & 6) == 4) a |= (uint64_t)((uint32_t)f->cfg[off + 4] | (uint32_t)f->cfg[off + 5] << 8 |
                                       (uint32_t)f->cfg[off + 6] << 16 | (uint32_t)f->cfg[off + 7] << 24) << 32;
    return a;
}
static uint32_t pci_bar_size(const PciFn *f, int i)
{
    int off = 0x10 + 4 * i;
    uint32_t m = (uint32_t)f->wmask[off] | (uint32_t)f->wmask[off + 1] << 8 | (uint32_t)f->wmask[off + 2] << 16 | (uint32_t)f->wmask[off + 3] << 24;
    if (!m) return 0;
    if (f->cfg[off] & 1) m |= 0xFFFF0000u;   /* I/O: 16-bit; the low flag bits are 0 in the mask */
    return ~m + 1;
}

/* The built-in BIOS has no PCI enumeration of its own: place every BAR still
 * at 0 (memory from E0000000h, I/O from D000h) and turn decoding on. */
static void pci_bios_place(void)
{
    uint64_t mem = 0xE0000000u;
    uint32_t io = 0xD000;
    for (int n = 0; n < pci_nfns; n++) {
        PciFn *f = &pci_fns[n];
        if (f->cfg[0x0E] & 0x7F) continue;            /* type 0 headers only */
        for (int i = 0; i < 6; i++) {
            uint32_t sz = pci_bar_size(f, i);
            int off = 0x10 + 4 * i, is64 = !(f->cfg[off] & 1) && (f->cfg[off] & 6) == 4;
            if (sz && !(f->cfg[off] & ~0xFu) && !f->cfg[off + 1] && !f->cfg[off + 2] && !f->cfg[off + 3]) {
                if (f->cfg[off] & 1) {
                    io = (io + sz - 1) & ~(sz - 1);
                    f->cfg[off] = (uint8_t)(io | 1); f->cfg[off + 1] = (uint8_t)(io >> 8);
                    io += sz;
                    f->cfg[0x04] |= 1;
                } else {
                    mem = (mem + sz - 1) & ~(uint64_t)(sz - 1);
                    for (int k = 0; k < 4; k++) f->cfg[off + k] = (uint8_t)((f->cfg[off + k] & (k ? 0 : 0xF)) | (uint8_t)(mem >> (8 * k)));
                    mem += sz;
                    f->cfg[0x04] |= 2;
                }
            }
            if (is64) i++;
        }
        if (f->cfg_written) f->cfg_written(f);
    }
}

/* ---- MSI capability (32/64-bit address, one vector) */
MAYBE_UNUSED static void pci_add_msi(PciFn *f, uint8_t at)
{
    f->cfg[at] = 0x05;                    /* capability id: MSI */
    f->cfg[at + 1] = f->cfg[0x34];        /* next: the previous head of the list */
    f->cfg[0x34] = at;
    f->cfg[0x06] |= 0x10;                 /* status: has a capability list */
    f->cfg[at + 2] = 0x80;                /* message control: 64-bit address capable */
    f->wmask[at + 2] = 0x01;              /* MSI enable */
    for (int k = 4; k < 12; k++) f->wmask[at + k] = 0xFF;   /* address */
    f->wmask[at + 4] = 0xFC;
    f->wmask[at + 12] = f->wmask[at + 13] = 0xFF;            /* data */
    f->msi_cap = at;
}
static int pci_msi_on(const PciFn *f) { return f->msi_cap && (f->cfg[f->msi_cap + 2] & 1); }
static void pci_msi_send(PciFn *f)
{
    const uint8_t *c = f->cfg + f->msi_cap;
    uint64_t a = (uint64_t)(c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24) |
                 (uint64_t)(c[8] | c[9] << 8 | c[10] << 16 | (uint32_t)c[11] << 24) << 32;
    hv_msi(a, (uint32_t)(c[12] | c[13] << 8));
}

/* ---- INTx */
static void pci_intx_update(int line)
{
    int level = 0;
    for (int n = 0; n < pci_nfns; n++) {
        PciFn *f = &pci_fns[n];
        if (f->cfg[0x3D] && ((f->dev + f->cfg[0x3D] - 1) & 3) == line && f->irq_level &&
            !pci_msi_on(f) && !(f->cfg[0x05] & 4)) level = 1;
    }
    ioapic_set_irq(16 + line, level);
    uint8_t route = pci_isa ? pci_isa->cfg[0x60 + line] : 0x80;
    if (!(route & 0x80) && (route & 0x0F) > 2) pic_set_irq(route & 0x0F, level);
}
/* The device's interrupt condition is now `level`. */
MAYBE_UNUSED static void pci_irq(PciFn *f, int level)
{
    int was = f->irq_level;
    f->irq_level = (uint8_t)(level != 0);
    if (level) f->cfg[0x06] |= 0x08; else f->cfg[0x06] &= (uint8_t)~0x08;   /* status: interrupt */
    if (pci_msi_on(f)) { if (level && !was) pci_msi_send(f); return; }
    if (f->cfg[0x3D]) pci_intx_update((f->dev + f->cfg[0x3D] - 1) & 3);
}

/* A device module's function(s), created again at every reset. */
MAYBE_UNUSED static void pci_add_device(void (*add)(void))
{
    if (pci_nadders >= (int)(sizeof pci_adders / sizeof pci_adders[0])) die("too many PCI device modules");
    pci_adders[pci_nadders++] = add;
}

static void pci_reset(void)
{
    pci_nfns = 0;
    pci_addr = 0;
    pci_fn_new(0, 0, 0x8086, 0x1237, 0x06000002u, 0x00);         /* host bridge */
    pci_isa = pci_fn_new(1, 0, 0x8086, 0x7000, 0x06010000u, 0x80);   /* ISA bridge; multi-function */
    for (int i = 0x60; i < 0x64; i++) pci_isa->cfg[i] = 0x80;   /* PIRQ A-D: not routed to the PIC */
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
    for (int i = 0; i < pci_nadders; i++) pci_adders[i]();   /* device modules */
}

static void pci_register(void)
{
    pci_reset();
    bus_add_port(0xCF8, 0xCFF, pci_in, pci_out, NULL);
}
