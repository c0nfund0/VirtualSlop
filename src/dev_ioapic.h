/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_ioapic.h - I/O APIC (82093AA-style), and the MP table that tells a
 * guest about it.
 *
 * Included by vslop_core.h. Only present when the platform gives the guest
 * a local APIC (g_apic): the hypervisor emulates each CPU's local APIC and
 * vslop the I/O APIC, which turns interrupt lines into APIC messages through
 * the platform's hv_msi_pin(). The 8259 PIC stays connected as well, through
 * LINT0 in "virtual wire" mode, so DOS and BIOS code see no difference; an
 * operating system that switches to the I/O APIC masks the PIC.
 *
 * 24 inputs at 0xFEC00000. ISA IRQ n is input n, except the timer (IRQ0),
 * which is input 2, as on PCs; the MP table and, later, ACPI say so.
 */

#define IOAPIC_BASE 0xFEC00000ull
#define IOAPIC_PINS 24

static int g_apic;   /* set by the platform before machine_reset(): the guest has local APICs */
static int g_ncpu = 1;   /* virtual CPUs; APIC ids 0..g_ncpu-1; more than one needs g_apic */

/* platform: deliver the APIC message (MSI address/data form) for I/O APIC input `pin` */
static void hv_msi_pin(int pin, uint64_t addr, uint32_t data);

static struct {
    uint8_t id, sel;
    uint64_t redir[IOAPIC_PINS];
    uint32_t level;          /* input lines as they are now, one bit per pin */
} ioa;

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
static void ioapic_set_irq(int pin, int level)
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
static void ioapic_eoi(uint8_t vector)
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
static void ioapic_isa_irq(int irq, int level) { ioapic_set_irq(irq == 0 ? 2 : irq, level); }

/* ------------------------------------------------------------- MP table
 * Intel MultiProcessor Specification 1.4 tables in the BIOS segment, where
 * a kernel without ACPI looks for its interrupt routing: one CPU, the I/O
 * APIC, and ISA IRQ n on input n (the timer on input 2). */
static void mp_table_write(void)
{
    if (!g_apic) return;
    const uint32_t fp = 0xF0E00, ct = 0xF0E10;
    memset(gpa_fixed(fp, 0x200), 0, 0x200);
    uint8_t *t = gpa_fixed(ct, 0x200 - (ct - fp));     /* the table stays inside that area */
    int n = 0, len = 44;
    uint8_t ioapic_id = (uint8_t)g_ncpu;   /* after the CPUs' APIC ids */
    #define MP_ENT(...) do { uint8_t e_[] = { __VA_ARGS__ }; memcpy(t + len, e_, sizeof e_); len += (int)sizeof e_; n++; } while (0)
    for (int c = 0; c < g_ncpu; c++)   /* CPU c: enabled (+ boot processor for 0) */
        MP_ENT(0, (uint8_t)c, 0x14, (uint8_t)(c ? 0x01 : 0x03), 0x00, 0x06, 0, 0, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    MP_ENT(1, 0, 'P', 'C', 'I', ' ', ' ', ' ');
    MP_ENT(1, 1, 'I', 'S', 'A', ' ', ' ', ' ');
    MP_ENT(2, ioapic_id, 0x11, 0x01, 0x00, 0x00, 0xC0, 0xFE);                            /* I/O APIC at FEC00000 */
    MP_ENT(3, 3, 0, 0, 1, 0, ioapic_id, 0);                                              /* ExtINT: PIC on input 0 */
    for (int irq = 0; irq < 16; irq++)
        if (irq != 2) MP_ENT(3, 0, 0, 0, 1, (uint8_t)irq, ioapic_id, (uint8_t)(irq == 0 ? 2 : irq));
    MP_ENT(4, 3, 0, 0, 1, 0, 0xFF, 0);                                                   /* ExtINT on every LINT0 */
    MP_ENT(4, 1, 0, 0, 1, 0, 0xFF, 1);                                                   /* NMI on every LINT1 */
    #undef MP_ENT
    memcpy(t, "PCMP", 4);
    t[4] = (uint8_t)len; t[5] = (uint8_t)(len >> 8);
    t[6] = 4;                                          /* spec 1.4 */
    memcpy(t + 8, "VSLOP   ", 8);
    memcpy(t + 16, "VSLOP PC    ", 12);
    t[34] = (uint8_t)n; t[35] = (uint8_t)(n >> 8);
    wr32(ct + 36, 0xFEE00000u);                        /* local APIC address */
    uint8_t sum = 0;
    for (int i = 0; i < len; i++) sum = (uint8_t)(sum + t[i]);
    t[7] = (uint8_t)-sum;

    uint8_t *f = gpa_fixed(fp, 16);
    memcpy(f, "_MP_", 4);
    wr32(fp + 4, ct);
    f[8] = 1; f[9] = 4;                                /* 16 bytes, spec 1.4; feature bytes 0: virtual wire */
    sum = 0;
    for (int i = 0; i < 16; i++) sum = (uint8_t)(sum + f[i]);
    f[10] = (uint8_t)-sum;
}

static void ioapic_reset(void)
{
    memset(&ioa, 0, sizeof ioa);
    ioa.id = (uint8_t)g_ncpu;   /* APIC ids 0..g_ncpu-1 are the CPUs' */
    for (int i = 0; i < IOAPIC_PINS; i++) ioa.redir[i] = RE_MASKED;
}
static void ioapic_register(void)
{
    ioapic_reset();
    bus_add_mmio(IOAPIC_BASE, IOAPIC_BASE + 0xFFF, ioapic_read, ioapic_write, NULL);
}
