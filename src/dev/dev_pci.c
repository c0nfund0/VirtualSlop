/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_pci.c - see dev_pci.h. */
#include "dev/dev_pci.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "dev/pic_pit.h"
#include "dev/dev_pm.h"
#include "dev/dev_ioapic.h"
#include "dev/fseg_layout.h"

PciFn pci_fns[32];
static PciFn *pci_isa;       /* the ISA bridge: PIRQ routing registers 60h-63h */
static void (*pci_adders[32])(void);
static int pci_nadders;
PciFn *pci_ide;       /* the IDE function, for dev_ata.h */
int pci_nfns;
static uint32_t pci_addr;
void pci_put16(PciFn *f, int off, uint16_t v) { f->cfg[off] = L8(v); f->cfg[off + 1] = H8(v); }

PciFn *pci_fn_new(uint8_t dev, uint8_t fn, uint16_t vendor, uint16_t device,
                         uint32_t class_rev, uint8_t header_type)
{
    if (pci_nfns >= (int)(sizeof pci_fns / sizeof pci_fns[0])) die("too many PCI functions");
    /* two functions at one address: the guest would see only the first
     * (pci_find()), so a slot clash between devices is a bug, never silent */
    for (int i = 0; i < pci_nfns; i++)
        if (pci_fns[i].dev == dev && pci_fns[i].fn == fn)
            die("PCI %02x.%x: two devices at one address (%04X:%04X and %04X:%04X) - a vslop bug, please report it",
                dev, fn, pci_fns[i].cfg[0] | pci_fns[i].cfg[1] << 8, pci_fns[i].cfg[2] | pci_fns[i].cfg[3] << 8, vendor, device);
    if (dev > 31 || fn > 7) die("PCI %02x.%x: no such address", dev, fn);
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
uint16_t pci_io_bar(const PciFn *f, int off)
{
    if (!(f->cfg[0x04] & 1)) return 0;
    return (uint16_t)((f->cfg[off] | (f->cfg[off + 1] << 8)) & 0xFFFC);
}

/* ---- BARs */
/* Memory BAR `i` (0-5) of `size` bytes (a power of two, at least 16);
 * 64-bit ones take BARs i and i+1. */
void pci_bar_mem(PciFn *f, int i, uint32_t size, int is64, int prefetch)
{
    if (is64) { pci_bar_mem64(f, i, size, prefetch); return; }
    int off = 0x10 + 4 * i;
    uint32_t m = ~(size - 1) & ~0xFu;
    for (int k = 0; k < 4; k++) f->wmask[off + k] = (uint8_t)(m >> (8 * k));
    f->cfg[off] = (uint8_t)(prefetch ? 8 : 0);
}
/* A 64-bit memory BAR (i and i + 1) of any power-of-two size from 16 bytes:
 * a size of 4 GB or more leaves the low dword's address bits read-only. */
void pci_bar_mem64(PciFn *f, int i, uint64_t size, int prefetch)
{
    int off = 0x10 + 4 * i;
    uint64_t m = ~(size - 1) & ~0xFull;
    for (int k = 0; k < 8; k++) f->wmask[off + k] = (uint8_t)(m >> (8 * k));
    f->cfg[off] = (uint8_t)(4 | (prefetch ? 8 : 0));
}
void pci_bar_io(PciFn *f, int i, uint32_t size)
{
    int off = 0x10 + 4 * i;
    uint32_t m = ~(size - 1) & 0xFFFCu;
    f->wmask[off] = (uint8_t)m; f->wmask[off + 1] = (uint8_t)(m >> 8);
    f->cfg[off] = 1;
}
/* Where BAR i is now, or 0 if unplaced or its decoding is off. */
uint64_t pci_bar_addr(const PciFn *f, int i)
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
static uint64_t pci_bar_size(const PciFn *f, int i)
{
    int off = 0x10 + 4 * i;
    uint64_t m = (uint32_t)f->wmask[off] | (uint32_t)f->wmask[off + 1] << 8 | (uint32_t)f->wmask[off + 2] << 16 | (uint32_t)f->wmask[off + 3] << 24;
    int is64 = !(f->cfg[off] & 1) && (f->cfg[off] & 6) == 4 && i < 5;
    if (is64)
        m |= (uint64_t)((uint32_t)f->wmask[off + 4] | (uint32_t)f->wmask[off + 5] << 8 |
                        (uint32_t)f->wmask[off + 6] << 16 | (uint32_t)f->wmask[off + 7] << 24) << 32;
    if (!m) return 0;
    if (f->cfg[off] & 1) m |= 0xFFFF0000u;   /* I/O: 16-bit; the low flag bits are 0 in the mask */
    if (!is64) m |= 0xFFFFFFFF00000000ull;
    return ~m + 1;
}

/* ---- the 64-bit window (above RAM and 4 GB). Only a device that asks for
 * it (pci_mmio64_need(): today -gpu3d venus's host-visible memory region)
 * makes one; without it the machine is as before (no window in the ACPI
 * tables, every BAR below 4 GB). The built-in BIOS places 64-bit
 * prefetchable BARs of PCI_MMIO64_MIN or more there; the ACPI tables'
 * _CRS declares it (acpi_tables_write()), so the OS keeps them. A UEFI
 * firmware ignores it: vslop turns OVMF's own 64-bit aperture off
 * (dev_fwcfg.c, docs/Q35_STUDY.md), so OVMF puts such a BAR below 4 GB
 * if it fits in the 32-bit window, which _CRS declares too. */
static uint64_t pci_mmio64_len;
void pci_mmio64_need(uint64_t size)
{
    uint64_t want = pci_mmio64_len + size, len = 1ull << 30;
    while (len < want && len < (1ull << 40)) len <<= 1;
    pci_mmio64_len = len;
}
/* base and length of the window; 0 = none. Base: the first address above
 * RAM (and 4 GB), aligned to the window's own size so a BAR of up to that
 * size is naturally aligned inside it. */
uint64_t pci_mmio64_window(uint64_t *len)
{
    *len = pci_mmio64_len;
    if (!pci_mmio64_len) return 0;
    uint64_t top = RAM_HIGH_BASE + ram_high;
    return (top + pci_mmio64_len - 1) & ~(pci_mmio64_len - 1);
}

/* The built-in BIOS has no PCI enumeration of its own: place every BAR still
 * at 0 (memory from E0000000h, I/O from D000h; large 64-bit prefetchable
 * ones in the 64-bit window, largest first) and turn decoding on. */
static void pci_place_mem(PciFn *f, int off, uint64_t at)
{
    int n = (f->cfg[off] & 6) == 4 ? 8 : 4;
    for (int k = 0; k < n; k++) f->cfg[off + k] = (uint8_t)((f->cfg[off + k] & (k ? 0 : 0xF)) | (uint8_t)(at >> (8 * k)));
    f->cfg[0x04] |= 2;
}
static int pci_bar_unplaced(const PciFn *f, int off)
{
    return !(f->cfg[off] & ~0xFu) && !f->cfg[off + 1] && !f->cfg[off + 2] && !f->cfg[off + 3] &&
           ((f->cfg[off] & 7) != 4 || (!f->cfg[off + 4] && !f->cfg[off + 5] && !f->cfg[off + 6] && !f->cfg[off + 7]));
}
void pci_bios_place(void)
{
    uint64_t mem = 0xE0000000u, w64len, w64 = pci_mmio64_window(&w64len), w64end = w64 + w64len;
    uint32_t io = 0xD000;
    /* the 64-bit window first, largest BAR first (each a power of two: aligned) */
    for (uint64_t want = w64len; w64 && want >= PCI_MMIO64_MIN; want >>= 1)
        for (int n = 0; n < pci_nfns; n++) {
            PciFn *f = &pci_fns[n];
            if (f->cfg[0x0E] & 0x7F) continue;
            for (int i = 0; i < 5; i++) {
                int off = 0x10 + 4 * i;
                if ((f->cfg[off] & 0xF) != 0xC) continue;   /* 64-bit prefetchable memory */
                if (pci_bar_size(f, i) == want && pci_bar_unplaced(f, off) && want <= w64end - w64) {
                    pci_place_mem(f, off, w64);
                    w64 += want;
                }
                i++;
            }
        }
    for (int n = 0; n < pci_nfns; n++) {
        PciFn *f = &pci_fns[n];
        if (f->cfg[0x0E] & 0x7F) continue;            /* type 0 headers only */
        for (int i = 0; i < 6; i++) {
            uint64_t sz = pci_bar_size(f, i);
            int off = 0x10 + 4 * i, is64 = !(f->cfg[off] & 1) && (f->cfg[off] & 6) == 4;
            if (sz && pci_bar_unplaced(f, off)) {
                if (f->cfg[off] & 1) {
                    io = (io + (uint32_t)sz - 1) & ~((uint32_t)sz - 1);
                    f->cfg[off] = (uint8_t)(io | 1); f->cfg[off + 1] = (uint8_t)(io >> 8);
                    io += (uint32_t)sz;
                    f->cfg[0x04] |= 1;
                } else if (sz < (1ull << 28)) {         /* a large one that missed the window stays unplaced */
                    mem = (mem + sz - 1) & ~(sz - 1);
                    pci_place_mem(f, off, mem);
                    mem += sz;
                }
            }
            if (is64) i++;
        }
        if (f->cfg_written) f->cfg_written(f);
    }
    if (!g_apic) pci_bios_route();
}

/* -noapic: no I/O APIC, so a PCI device's INTx reaches the CPU only through
 * the PIC, where the PIIX routes PIRQ A-D (ISA bridge 60h-63h). Without an
 * MSI-capable local APIC either, every PCI device is on INTx. What a PC
 * BIOS does (and SeaBIOS for QEMU's "pc"): PIRQ A, B -> IRQ 10, C, D ->
 * IRQ 11, both level-triggered (ELCR), each function's interrupt line
 * (3Ch) set to its IRQ, and a "$PIR" routing table in the F segment for an
 * OS that routes them itself (Linux reads it and the PIIX's registers).
 * With the APIC on, the OS uses the I/O APIC inputs 16-19 (ACPI _PRT) and
 * none of this is written. */
static const uint8_t pirq_irq[4] = { 10, 10, 11, 11 };
void pci_bios_route(void)
{
    if (!pci_isa) return;
    for (int i = 0; i < 4; i++) {
        pci_isa->cfg[0x60 + i] = pirq_irq[i];
        pic_set_level(pirq_irq[i], 1);
    }
    for (int n = 0; n < pci_nfns; n++) {
        PciFn *f = &pci_fns[n];
        if (f->cfg[0x3D] >= 1 && f->cfg[0x3D] <= 4 && f != pci_ide)   /* IDE: legacy mode, IRQ 14/15 */
            f->cfg[0x3C] = pirq_irq[(f->dev + f->cfg[0x3D] - 1) & 3];
    }
    for (int line = 0; line < 4; line++) pci_intx_update(line);   /* a line already up reaches the PIC now */
    /* $PIR (Microsoft's "PCI IRQ Routing Table Specification" 1.0): header,
     * then one entry per slot with a function: for INTA-D the link (the
     * PIIX register that routes it, 60h-63h, as Linux's PIIX router reads
     * it) and the IRQs it may take. */
    uint8_t *t = gpa_fixed(FSEG_PIR, FSEG_PIR_MAX);
    memset(t, 0, FSEG_PIR_MAX);
    uint32_t used = 0, n = 0;
    for (int k = 0; k < pci_nfns; k++) used |= 1u << (pci_fns[k].dev & 31);
    for (int s = 0; s < 32; s++) {
        if (!(used & (1u << s))) continue;
        uint8_t *e = t + 32 + 16 * n++;
        e[0] = 0; e[1] = (uint8_t)(s << 3);
        for (int p = 0; p < 4; p++) {
            e[2 + 3 * p] = (uint8_t)(0x60 + ((s + p) & 3));
            e[3 + 3 * p] = 0x00; e[4 + 3 * p] = 0x0C;   /* IRQ 10 and 11 */
        }
        e[14] = (uint8_t)s;   /* slot number: built-in */
    }
    uint32_t size = 32 + 16 * n;
    memcpy(t, "$PIR", 4);
    t[4] = 0; t[5] = 1;                                     /* version 1.0 */
    t[6] = (uint8_t)size; t[7] = (uint8_t)(size >> 8);
    t[8] = 0; t[9] = (uint8_t)(1 << 3);                     /* router: bus 0, 01.0 */
    t[10] = 0x00; t[11] = 0x0C;                             /* IRQs only PCI uses: 10, 11 */
    t[12] = 0x86; t[13] = 0x80; t[14] = 0x00; t[15] = 0x70; /* compatible router 8086:7000 (PIIX3) */
    uint8_t sum = 0;
    for (uint32_t i = 0; i < size; i++) sum = (uint8_t)(sum + t[i]);
    t[31] = (uint8_t)-sum;
}

/* ---- MSI capability (32/64-bit address, one vector)
 * A capability's id, next pointer and the fields that describe it are
 * read-only, whatever the function's 40h-FFh mask said before: a guest
 * that rewrote them could loop or redirect every driver's capability walk. */
void pci_add_msi(PciFn *f, uint8_t at)
{
    for (int k = 0; k < 14; k++) f->wmask[at + k] = 0;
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
int pci_msi_on(const PciFn *f) { return f->msi_cap && (f->cfg[f->msi_cap + 2] & 1); }
void pci_msi_send(PciFn *f)
{
    const uint8_t *c = f->cfg + f->msi_cap;
    uint64_t a = (uint64_t)(c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24) |
                 (uint64_t)(c[8] | c[9] << 8 | c[10] << 16 | (uint32_t)c[11] << 24) << 32;
    hv_msi(a, (uint32_t)(c[12] | c[13] << 8));
}
void pci_add_msix(PciFn *f, PciMsix *m, uint8_t at, int nvec, int bar,
                                      uint32_t tab_off, uint32_t pba_off)
{
    if (nvec < 1 || nvec > PCI_MSIX_MAX) die("internal: MSI-X vector count %d", nvec);
    memset(m, 0, sizeof *m);
    m->f = f; m->nvec = nvec; m->tab_off = tab_off; m->pba_off = pba_off;
    for (int i = 0; i < nvec; i++) m->tab[16 * i + 12] = 1;   /* every vector masked at reset */
    for (int k = 0; k < 12; k++) f->wmask[at + k] = 0;      /* id, next, table size, BIR/offsets: read-only */
    f->cfg[at] = 0x11;                    /* capability id: MSI-X */
    f->cfg[at + 1] = f->cfg[0x34];
    f->cfg[0x34] = at;
    f->cfg[0x06] |= 0x10;
    pci_put16(f, at + 2, (uint16_t)(nvec - 1));   /* table size - 1 */
    f->wmask[at + 3] = 0xC0;              /* enable, function mask */
    uint32_t t = tab_off | (uint32_t)bar, p = pba_off | (uint32_t)bar;
    for (int k = 0; k < 4; k++) { f->cfg[at + 4 + k] = (uint8_t)(t >> (8 * k)); f->cfg[at + 8 + k] = (uint8_t)(p >> (8 * k)); }
    f->msix_cap = at;
}
int pci_msix_on(const PciFn *f) { return f && f->msix_cap && (f->cfg[f->msix_cap + 3] & 0x80); }
static int pci_msix_masked(const PciMsix *m, int vec)
{
    return (m->f->cfg[m->f->msix_cap + 3] & 0x40) || (m->tab[16 * vec + 12] & 1);
}
static void pci_msix_fire(PciMsix *m, int vec)
{
    const uint8_t *e = m->tab + 16 * vec;
    uint64_t a = (uint64_t)rd32_p(e) | (uint64_t)rd32_p(e + 4) << 32;
    hv_msi(a, rd32_p(e + 8));
}
/* Raise vector `vec` (out-of-range vectors are ignored); a masked vector
 * is remembered in the PBA and sent when unmasked. */
void pci_msix_send(PciMsix *m, int vec)
{
    if (!m->f || vec < 0 || vec >= m->nvec || !pci_msix_on(m->f)) return;
    if (pci_msix_masked(m, vec)) { m->pending[vec] = 1; return; }
    pci_msix_fire(m, vec);
}
/* Deliver pending vectors that are no longer masked. */
void pci_msix_poll(PciMsix *m)
{
    if (!m->f || !pci_msix_on(m->f)) return;
    for (int i = 0; i < m->nvec; i++)
        if (m->pending[i] && !pci_msix_masked(m, i)) { m->pending[i] = 0; pci_msix_fire(m, i); }
}
/* An access at offset `off` of the BAR holding the table: 1 if it was the
 * table's or the PBA's (*v read or written), 0 if not. Any size, any
 * alignment; only the vector control's mask bit is writable there. */
int pci_msix_mmio(PciMsix *m, uint64_t off, int sz, uint64_t *v, int write)
{
    uint64_t tn = 16u * (uint64_t)m->nvec, pn = 8;
    if (off >= m->tab_off && off - m->tab_off < tn) {
        uint64_t o = off - m->tab_off, r = 0;
        for (int i = 0; i < sz; i++) {
            uint64_t b = o + (uint64_t)i;
            if (b >= tn) break;
            if (write) {
                uint8_t x = (uint8_t)(*v >> (8 * i));
                if ((b & 15) == 12) x &= 1; else if ((b & 15) > 12) x = 0;
                m->tab[b] = x;
            } else r |= (uint64_t)m->tab[b] << (8 * i);
        }
        if (write) pci_msix_poll(m); else *v = r;
        return 1;
    }
    if (off >= m->pba_off && off - m->pba_off < pn) {
        if (!write) {
            uint64_t bits = 0, r = 0;
            for (int i = 0; i < m->nvec; i++) if (m->pending[i]) bits |= 1ull << i;
            uint64_t o = off - m->pba_off;
            for (int i = 0; i < sz && o + (uint64_t)i < pn; i++) r |= ((bits >> (8 * (o + (uint64_t)i))) & 0xFF) << (8 * i);
            *v = r;
        }
        return 1;
    }
    return 0;
}

/* ---- INTx */
void pci_intx_update(int line)
{
    int level = 0;
    for (int n = 0; n < pci_nfns; n++) {
        PciFn *f = &pci_fns[n];
        if (f->cfg[0x3D] && ((f->dev + f->cfg[0x3D] - 1) & 3) == line && f->irq_level &&
            !pci_msi_on(f) && !(f->msix_cap && (f->cfg[f->msix_cap + 3] & 0x80)) && !(f->cfg[0x05] & 4)) level = 1;
    }
    ioapic_set_irq(16 + line, level);
    uint8_t route = pci_isa ? pci_isa->cfg[0x60 + line] : 0x80;
    if (!(route & 0x80) && (route & 0x0F) > 2) pic_set_irq(route & 0x0F, level);
}
/* The device's interrupt condition is now `level`. */
void pci_irq(PciFn *f, int level)
{
    int was = f->irq_level;
    f->irq_level = (uint8_t)(level != 0);
    if (level) f->cfg[0x06] |= 0x08; else f->cfg[0x06] &= (uint8_t)~0x08;   /* status: interrupt */
    if (pci_msi_on(f)) { if (level && !was) pci_msi_send(f); return; }
    if (f->cfg[0x3D]) pci_intx_update((f->dev + f->cfg[0x3D] - 1) & 3);
}

/* A device module's function(s), created again at every reset. */
void pci_add_device(void (*add)(void))
{
    if (pci_nadders >= (int)(sizeof pci_adders / sizeof pci_adders[0])) die("too many PCI device modules");
    pci_adders[pci_nadders++] = add;
}

int g_ide = 1;
static void pci_ide_add(void);
void pci_reset(void)
{
    pci_nfns = 0;
    pci_addr = 0;
    pci_fn_new(0, 0, 0x8086, 0x1237, 0x06000002u, 0x00);         /* host bridge */
    pci_isa = pci_fn_new(1, 0, 0x8086, 0x7000, 0x06010000u, 0x80);   /* ISA bridge; multi-function */
    for (int i = 0x60; i < 0x64; i++) pci_isa->cfg[i] = 0x80;   /* PIRQ A-D: not routed to the PIC */
    pci_ide = NULL;
    if (g_ide) pci_ide_add();
    pm_pci_add();                              /* 01.3, power management (dev_pm.h) */
    for (int i = 0; i < pci_nadders; i++) pci_adders[i]();   /* device modules */
}
/* 01.1: the PIIX3 IDE function (not with -profile secure: g_ide 0) */
static void pci_ide_add(void)
{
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
}

void pci_register(void)
{
    pci_reset();
    bus_add_port(0xCF8, 0xCFF, pci_in, pci_out, NULL);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ---------------------------------------------------- PCI configuration
 * The functions themselves are made by pci_reset() from the command line,
 * so a snapshot only fits a machine with the same functions in the same
 * places: checked by position, slot and vendor/device ID. Applied after
 * every device's own state (snap_apply()'s last step), each function's
 * cfg_written hook then moves its BARs and re-evaluates its interrupt. */
void snap_save_pci(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu32(&b, pci_addr);
    snap_pu32(&b, (uint32_t)pci_nfns);
    for (int i = 0; i < pci_nfns; i++) {
        const PciFn *f = &pci_fns[i];
        snap_pu8(&b, f->dev); snap_pu8(&b, f->fn);
        snap_put(&b, f->cfg, 256);
        snap_pu8(&b, f->irq_level);
    }
    snap_section(out, SNAP_T_PCI, &b);
}
static uint8_t (*snap_pci_cfg)[256];   /* staged by the parse, written by snap_pci_finish() */
static uint8_t snap_pci_irq[32];
static uint32_t snap_pci_addr;
static uint32_t snap_pci_missing;     /* this machine's functions (by index) the snapshot lacks */
/* A snapshot holds this machine's functions in order; one marked
 * snap_optional (a device added since: virtio-rng in 0.4) may be missing
 * from an older vslop's snapshot. It is then left as at power-on
 * (snap_pci_finish()): that guest never saw it. */
int snap_load_pci(SnapRd *r, int apply)
{
    uint32_t addr, n;
    snap_pci_missing = 0;
    if (!snap_gu32(r, &addr) || !snap_gu32(r, &n)) return 0;
    if (n > (uint32_t)pci_nfns || n > 32) return snap_fail("the snapshot's PCI devices differ from this machine's (%u functions, here %d)", n, pci_nfns);
    static uint8_t cfg[32][256];
    uint8_t irq[32] = { 0 };
    int j = 0;
    for (uint32_t i = 0; i < n; i++, j++) {
        uint8_t dev, fn, c[256], q;
        if (!snap_gu8(r, &dev) || !snap_gu8(r, &fn) || !snap_get(r, c, 256) || !snap_gu8(r, &q)) return 0;
        while (j < pci_nfns && pci_fns[j].snap_optional && (dev != pci_fns[j].dev || fn != pci_fns[j].fn || memcmp(c, pci_fns[j].cfg, 4)))
            snap_pci_missing |= 1u << j++;
        if (j >= pci_nfns) return snap_fail("the snapshot's PCI devices differ from this machine's (%u functions, here %d)", n, pci_nfns);
        const PciFn *f = &pci_fns[j];
        if (dev != f->dev || fn != f->fn || memcmp(c, f->cfg, 4))
            return snap_fail("the snapshot's PCI device at %02x.%x (%02x%02x:%02x%02x) is not this machine's (%02x.%x) - "
                             "start vslop with the same options as when it was saved", dev, fn,
                             c[1], c[0], c[3], c[2], f->dev, f->fn);
        memcpy(cfg[j], c, 256);
        irq[j] = q;
    }
    for (; j < pci_nfns; j++) {
        if (!pci_fns[j].snap_optional) return snap_fail("the snapshot's PCI devices differ from this machine's (%u functions, here %d)", n, pci_nfns);
        snap_pci_missing |= 1u << j;
    }
    if (!apply) return 1;
    snap_pci_cfg = cfg;
    memcpy(snap_pci_irq, irq, sizeof irq);
    snap_pci_addr = addr;
    return 1;
}
int snap_pci_absent(uint8_t dev)
{
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].dev == dev && (snap_pci_missing >> i & 1)) return 1;
    return 0;
}
/* Last: configuration space in, then each function's hook. */
void snap_pci_finish(void)
{
    if (!snap_pci_cfg) return;
    pci_addr = snap_pci_addr;
    for (int i = 0; i < pci_nfns; i++) {
        /* what the guest could have written (wmask) and the status register
         * come from the file; read-only bytes stay this machine's own */
        PciFn *f = &pci_fns[i];
        if (snap_pci_missing >> i & 1) {   /* not in the snapshot: as at power-on, decoding off, no MSI-X */
            f->cfg[4] = f->cfg[5] = 0;
            if (f->msix_cap) f->cfg[f->msix_cap + 3] &= (uint8_t)~0xC0;
            if (f->msi_cap) f->cfg[f->msi_cap + 2] &= (uint8_t)~1;
            f->irq_level = 0;
            continue;
        }
        for (int k = 0; k < 256; k++)
            f->cfg[k] = (k == 6 || k == 7) ? snap_pci_cfg[i][k]
                      : (uint8_t)((f->cfg[k] & ~f->wmask[k]) | (snap_pci_cfg[i][k] & f->wmask[k]));
        f->irq_level = snap_pci_irq[i];
    }
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].cfg_written) pci_fns[i].cfg_written(&pci_fns[i]);
    snap_pci_cfg = NULL;
}
