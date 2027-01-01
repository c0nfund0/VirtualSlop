/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_ioapic.c - see dev_ioapic.h. */
#include "dev/dev_ioapic.h"
#include "dev/dev_cpuhp.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "dev/fseg_layout.h"

int g_apic;   /* set by the platform before machine_reset(): the guest has local APICs */
int g_ncpu = 1;

struct ioa_state ioa;

/* redirection entry fields */
#define RE_VECTOR(e)  ((uint8_t)(e))
#define RE_DLVMODE(e) ((uint32_t)((e) >> 8) & 7)
#define RE_DESTLOG(e) ((uint32_t)((e) >> 11) & 1)
#define RE_RIRR       (1ull << 14)
#define RE_LEVEL      (1ull << 15)
#define RE_MASKED     (1ull << 16)
#define RE_DEST(e)    ((uint32_t)((e) >> 56))

static void ioapic_deliver(int pin)
{
    uint64_t e = ioa.redir[pin];
    uint64_t addr = 0xFEE00000ull | ((uint64_t)RE_DEST(e) << 12) | (RE_DESTLOG(e) << 2);
    uint32_t data = RE_VECTOR(e) | (RE_DLVMODE(e) << 8) | (1u << 14) | ((e & RE_LEVEL) ? 1u << 15 : 0);
    if (e & RE_LEVEL) ioa.redir[pin] |= RE_RIRR;   /* until the guest's EOI for this vector */
    hv_msi_pin(pin, addr, data);
}

/* An input line changed: 1 = asserted (polarity is not modelled). */
void ioapic_set_irq(int pin, int level)
{
    if (!g_apic || pin < 0 || pin >= IOAPIC_PINS) return;
    uint32_t bit = 1u << pin, was = ioa.level & bit;
    if (level) ioa.level |= bit; else ioa.level &= ~bit;
    uint64_t e = ioa.redir[pin];
    if (!level || (e & RE_MASKED)) return;
    if (e & RE_LEVEL) { if (!(e & RE_RIRR)) ioapic_deliver(pin); }
    else if (!was) ioapic_deliver(pin);
}

/* The guest signalled end-of-interrupt for `vector` (level-triggered only). */
void ioapic_eoi(uint8_t vector)
{
    for (int pin = 0; pin < IOAPIC_PINS; pin++) {
        uint64_t e = ioa.redir[pin];
        if (!(e & RE_LEVEL) || RE_VECTOR(e) != vector || !(e & RE_RIRR)) continue;
        ioa.redir[pin] &= ~RE_RIRR;
        if ((ioa.level & (1u << pin)) && !(e & RE_MASKED)) ioapic_deliver(pin);
    }
}

static uint64_t ioapic_read(void *ctx, uint64_t a, int sz)
{
    (void)ctx; (void)sz;
    uint32_t off = (uint32_t)(a - IOAPIC_BASE);
    if (off == 0x00) return ioa.sel;
    if (off != 0x10) return 0;
    uint8_t r = ioa.sel;
    if (r == 0x00) return (uint32_t)ioa.id << 24;
    if (r == 0x01) return ((IOAPIC_PINS - 1) << 16) | 0x11;
    if (r == 0x02) return (uint32_t)ioa.id << 24;
    if (r >= 0x10 && r < 0x10 + 2 * IOAPIC_PINS) {
        uint64_t e = ioa.redir[(r - 0x10) / 2];
        return (r & 1) ? (uint32_t)(e >> 32) : (uint32_t)e;
    }
    return 0;
}
static void ioapic_write(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx; (void)sz;
    uint32_t off = (uint32_t)(a - IOAPIC_BASE), val = (uint32_t)v;
    if (off == 0x00) { ioa.sel = (uint8_t)val; return; }
    if (off != 0x10) return;
    uint8_t r = ioa.sel;
    if (r == 0x00) { ioa.id = (uint8_t)((val >> 24) & 0x0F); return; }
    if (r < 0x10 || r >= 0x10 + 2 * IOAPIC_PINS) return;
    int pin = (r - 0x10) / 2;
    uint64_t e = ioa.redir[pin];
    if (r & 1) e = (e & 0xFFFFFFFFull) | ((uint64_t)val << 32);
    else e = (e & ~0xFFFFFFFFull) | (val & ~(uint32_t)(RE_RIRR | (1u << 12)))   /* read-only bits */
             | (e & RE_RIRR);
    ioa.redir[pin] = e;
    /* unmasking a level-triggered input that is still asserted delivers it */
    if (!(e & RE_MASKED) && (e & RE_LEVEL) && !(e & RE_RIRR) && (ioa.level & (1u << pin)))
        ioapic_deliver(pin);
}

/* The PIC's IRQ lines also reach the I/O APIC (called from pic_set_irq). */
void ioapic_isa_irq(int irq, int level) { ioapic_set_irq(irq == 0 ? 2 : irq, level); }

/* The I/O APIC's ID, the same in the register, the MP table and the MADT.
 * The register keeps 4 bits. Up to 14 CPUs it comes after the CPUs' local
 * APIC ids (0..ncpu-1), as before; beyond that no 4-bit value is free of
 * them, and it is 0, as QEMU and SeaBIOS always use: I/O APIC and local
 * APIC ids are separate name spaces on APIC-bus-less (xAPIC) systems, and
 * 15 is avoided because it was the broadcast id on the old serial APIC bus. */
uint8_t ioapic_id(int ncpu) { return ncpu >= 1 && ncpu <= 14 ? (uint8_t)ncpu : 0; }

/* ------------------------------------------------------------- MP table
 * Intel MultiProcessor Specification 1.4 tables in the BIOS segment, where
 * a kernel without ACPI looks for its interrupt routing: the CPUs, the I/O
 * APIC, and ISA IRQ n on input n (the timer on input 2). The floating
 * pointer and the table have their own areas (fseg_layout.h); the table's
 * size follows the CPU count. */
void mp_table_write(void)
{
    if (!g_apic) return;
    if (g_ncpu < 1 || g_ncpu > MP_MAX_CPUS) die("MP table: %d CPUs", g_ncpu);   /* configuration, not guest input */
    const uint32_t fp = FSEG_MP_FP, ct = FSEG_MP_TABLE, size = MP_TABLE_SIZE(g_ncpu);
    uint8_t *t = gpa_fixed(ct, size);
    memset(gpa_fixed(ct, FSEG_MP_TABLE_MAX), 0, FSEG_MP_TABLE_MAX);
    uint32_t n = 0, len = 44;
    const uint8_t id = ioapic_id(g_ncpu);
    #define MP_ENT(...) do { uint8_t e_[] = { __VA_ARGS__ }; \
        if (len + sizeof e_ > size) die("internal: MP table size"); \
        memcpy(t + len, e_, sizeof e_); len += (uint32_t)sizeof e_; n++; } while (0)
    for (int c = 0; c < g_ncpu; c++)   /* CPU c: enabled if it is there (+ boot processor for 0) */
        MP_ENT(0, (uint8_t)c, 0x14, (uint8_t)(c ? cpu_on(c) : 0x03), 0x00, 0x06, 0, 0, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    MP_ENT(1, 0, 'P', 'C', 'I', ' ', ' ', ' ');
    MP_ENT(1, 1, 'I', 'S', 'A', ' ', ' ', ' ');
    MP_ENT(2, id, 0x11, 0x01, 0x00, 0x00, 0xC0, 0xFE);                                   /* I/O APIC at FEC00000 */
    MP_ENT(3, 3, 0, 0, 1, 0, id, 0);                                                     /* ExtINT: PIC on input 0 */
    for (int irq = 0; irq < 16; irq++)
        if (irq != 2) MP_ENT(3, 0, 0, 0, 1, (uint8_t)irq, id, (uint8_t)(irq == 0 ? 2 : irq));
    MP_ENT(4, 3, 0, 0, 1, 0, 0xFF, 0);                                                   /* ExtINT on every LINT0 */
    MP_ENT(4, 1, 0, 0, 1, 0, 0xFF, 1);                                                   /* NMI on every LINT1 */
    #undef MP_ENT
    if (len != size) die("internal: MP table size");
    memcpy(t, "PCMP", 4);
    t[4] = (uint8_t)len; t[5] = (uint8_t)(len >> 8);
    t[6] = 4;                                          /* spec 1.4 */
    memcpy(t + 8, "VSLOP   ", 8);
    memcpy(t + 16, "VSLOP PC    ", 12);
    t[34] = (uint8_t)n; t[35] = (uint8_t)(n >> 8);
    wr32(ct + 36, 0xFEE00000u);                        /* local APIC address */
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) sum = (uint8_t)(sum + t[i]);
    t[7] = (uint8_t)-sum;

    uint8_t *f = gpa_fixed(fp, 16);
    memset(f, 0, 16);
    memcpy(f, "_MP_", 4);
    wr32(fp + 4, ct);
    f[8] = 1; f[9] = 4;                                /* 16 bytes, spec 1.4; feature bytes 0: virtual wire */
    sum = 0;
    for (int i = 0; i < 16; i++) sum = (uint8_t)(sum + f[i]);
    f[10] = (uint8_t)-sum;
}

void ioapic_reset(void)
{
    memset(&ioa, 0, sizeof ioa);
    ioa.id = ioapic_id(g_ncpu);
    for (int i = 0; i < IOAPIC_PINS; i++) ioa.redir[i] = RE_MASKED;
}
void ioapic_register(void)
{
    ioapic_reset();
    bus_add_mmio(IOAPIC_BASE, IOAPIC_BASE + 0xFFF, ioapic_read, ioapic_write, NULL);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ------------------------------------------------------------- I/O APIC */
void snap_save_ioapic(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, ioa.id); snap_pu8(&b, ioa.sel);
    snap_pu32(&b, IOAPIC_PINS);
    for (int i = 0; i < IOAPIC_PINS; i++) snap_pu64(&b, ioa.redir[i]);
    snap_pu32(&b, ioa.level);
    snap_section(out, SNAP_T_IOA, &b);
}
int snap_load_ioapic(SnapRd *r, int apply)
{
    uint8_t id, sel; uint32_t n, level; uint64_t re[IOAPIC_PINS];
    if (!snap_gu8(r, &id) || !snap_gu8(r, &sel) || !snap_gu32(r, &n) || n != IOAPIC_PINS) return 0;
    for (int i = 0; i < IOAPIC_PINS; i++) if (!snap_gu64(r, &re[i])) return 0;
    if (!snap_gu32(r, &level)) return 0;
    if (!apply) return 1;
    ioa.id = id & 0x0F; ioa.sel = sel; memcpy(ioa.redir, re, sizeof re); ioa.level = level;
    return 1;
}
