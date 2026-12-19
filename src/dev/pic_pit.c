/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pic_pit.c - see pic_pit.h. */
#include "dev/pic_pit.h"
#include "core/snap_fmt.h"
#include "core/bus.h"
#include "dev/dev_ioapic.h"

Pic pic_m, pic_s;   /* dev_ioapic.h */
void pic_set_irq(int irq, int level)
{
    ioapic_isa_irq(irq, level);   /* the same line goes to the I/O APIC, if there is one */
    Pic *p = irq < 8 ? &pic_m : &pic_s;
    uint8_t m = (uint8_t)(1u << (irq & 7));
    if (level) { if (!(p->line & m)) p->irr |= m; p->line |= m; }
    else p->line &= (uint8_t)~m;
}
/* requests: latched edges, and level-triggered inputs whose line is high */
static uint8_t pic_req(const Pic *p) { return (uint8_t)(p->irr | (p->line & p->elcr)); }
/* highest-priority unmasked request not blocked by one in service, or -1 */
static int pic_top(const Pic *p, uint8_t irr)
{
    uint8_t req = irr & (uint8_t)~p->imr;
    for (int i = 0; i < 8; i++) {
        if (p->isr & (1u << i)) return -1;
        if (req & (1u << i)) return i;
    }
    return -1;
}
int pic_pending(void)
{
    return pic_top(&pic_m, (uint8_t)(pic_req(&pic_m) | (pic_top(&pic_s, pic_req(&pic_s)) >= 0 ? 4 : 0))) >= 0;
}
/* end of interrupt, as the BIOS's own handlers send it */
void pic_eoi(int irq)
{
    if (irq >= 8) { pic_s.isr &= (uint8_t)~(1u << (irq & 7)); irq = 2; }
    pic_m.isr &= (uint8_t)~(1u << irq);
}
/* the CPU's interrupt acknowledge: returns the vector to deliver */
uint8_t pic_ack(void)
{
    int s = pic_top(&pic_s, pic_req(&pic_s));
    int i = pic_top(&pic_m, (uint8_t)(pic_req(&pic_m) | (s >= 0 ? 4 : 0)));
    if (i < 0) return (uint8_t)(pic_m.vector_base + 7);  /* spurious */
    pic_m.isr |= (uint8_t)(1u << i);
    if (i == 2 && s >= 0) {
        pic_s.isr |= (uint8_t)(1u << s); pic_s.irr &= (uint8_t)~(1u << s);
        return (uint8_t)(pic_s.vector_base + s);
    }
    pic_m.irr &= (uint8_t)~(1u << i);
    return (uint8_t)(pic_m.vector_base + i);
}

void pic_reset(Pic *p)
{
    memset(p, 0, sizeof *p);   /* ELCR 0: every input edge-triggered */
    p->imr = 0xFF;  /* real 8259 powers up with every line masked */
}
static uint32_t pic_in(void *ctx, uint16_t port, int sz)
{
    (void)sz;
    Pic *p = (Pic *)ctx;
    if (port & 1) return p->imr;
    return p->read_isr ? p->isr : pic_req(p);
}
void pic_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)sz;
    Pic *p = (Pic *)ctx;
    uint8_t val = (uint8_t)v;
    if (port & 1) {
        if (p->init) {
            if (p->icw_idx == 0) p->vector_base = val & 0xF8;  /* ICW2 */
            p->icw_idx++;
            if (p->icw_idx >= p->icw_n) p->init = 0;
            return;
        }
        p->imr = val;  /* OCW1 */
        return;
    }
    if (val & 0x10) {  /* ICW1: starts the init sequence */
        p->init = 1; p->icw_idx = 0;
        /* ICW2 always follows; ICW3 always follows too (both PC PICs are
         * wired cascaded); ICW4 follows only if IC4 (bit 0) is set. */
        p->icw_n = 1 + 1 + (val & 1);
        p->irr = p->isr = 0;
        return;
    }
    if (val & 0x08) {  /* OCW3 */
        if (val & 2) p->read_isr = val & 1;
        return;
    }
    if ((val & 0xE0) == 0x60) p->isr &= (uint8_t)~(1u << (val & 7));        /* specific EOI */
    else if (val & 0x20) for (int i = 0; i < 8; i++)                        /* non-specific EOI */
        if (p->isr & (1u << i)) { p->isr &= (uint8_t)~(1u << i); break; }
}
/* ELCR: IRQ 0, 1, 2, 8 and 13 are always edge-triggered (masks as the PIIX) */
static uint32_t elcr_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    return port == 0x4D0 ? pic_m.elcr : pic_s.elcr;
}
static void elcr_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    if (port == 0x4D0) pic_m.elcr = (uint8_t)(v & 0xF8);
    else pic_s.elcr = (uint8_t)(v & 0xDE);
}
void pic_set_level(int irq, int level)
{
    Pic *p = irq < 8 ? &pic_m : &pic_s;
    uint8_t m = (uint8_t)(1u << (irq & 7));
    elcr_out(NULL, irq < 8 ? 0x4D0 : 0x4D1, 1, level ? (p->elcr | m) : (p->elcr & (uint8_t)~m));
}
void pic_register(Pic *p, uint16_t base)
{
    pic_reset(p);
    bus_add_port(base, (uint16_t)(base + 1), pic_in, pic_out, p);
    if (p == &pic_m) bus_add_port(0x4D0, 0x4D1, elcr_in, elcr_out, NULL);
}
Counter pit_ctr[3];
/* host_ns() at which counter 0 next raises IRQ0, 0 = nothing scheduled.
 * Written on the vCPU thread; a platform's timer thread may read it to know
 * when to wake the vCPU loop. */
volatile uint64_t pit_irq_at;

static uint64_t pit_ticks(const Counter *c)  /* input clock ticks since the count was loaded */
{ return (uint64_t)((double)(host_ns() - c->t0) / 1e9 * 1193182.0); }
static int pit_periodic(const Counter *c) { return (c->mode & 3) >= 2; }  /* modes 2, 3 (and aliases 6, 7) */
static uint64_t pit_period_ns(const Counter *c)
{ return (uint64_t)((double)(c->reload ? c->reload : 65536u) * 1e9 / 1193182.0); }

static uint16_t pit_count(const Counter *c)
{
    uint32_t reload = c->reload ? c->reload : 65536u;
    uint64_t ticks = pit_ticks(c);
    if (!pit_periodic(c)) return (uint16_t)(reload - ticks);  /* one-shot: runs on through zero */
    return (uint16_t)(reload - (ticks % reload));
}
/* Counter 2's output pin, readable at port 61h bit 5. Operating systems time
 * a known interval with it to measure the CPU's clock rate. */
static int pit_out2(void)
{
    const Counter *c = &pit_ctr[2];
    uint32_t reload = c->reload ? c->reload : 65536u;
    uint64_t ticks = pit_ticks(c);
    if ((c->mode & 3) == 3) return (ticks % reload) < (reload + 1) / 2;
    if (c->mode == 0) return ticks >= reload;
    return 1;
}
/* Raise IRQ0 when counter 0's time has come. Called from machine_poll(). */
void pit_poll(void)
{
    uint64_t at = pit_irq_at, now;
    if (!at || (now = host_ns()) < at) return;
    pic_set_irq(0, 0);
    pic_set_irq(0, 1);
    const Counter *c = &pit_ctr[0];
    if (!pit_periodic(c)) { pit_irq_at = 0; return; }
    /* One tick per call: the PIC holds only one pending IRQ0, and the loop
     * calls again before every guest entry, so missed ticks are made up one
     * at a time - unless we are hopelessly behind, then drop them. */
    uint64_t period = pit_period_ns(c);
    at += period;
    if (now > at + 200000000ULL) at = now + period;
    pit_irq_at = at;
}
static uint32_t pit_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x43) return 0xFF;  /* command register is write-only */
    Counter *c = &pit_ctr[port - 0x40];
    uint16_t v = c->latched ? c->latch_val : pit_count(c);
    uint8_t byte;
    if (c->rl == 2) byte = H8(v);
    else if (c->rl == 1) byte = L8(v);
    else { byte = c->read_phase ? H8(v) : L8(v); c->read_phase ^= 1; }
    if (c->rl != 3 || c->read_phase == 0) c->latched = 0;  /* fully consumed */
    return byte;
}
void pit_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint8_t val = (uint8_t)v;
    if (port == 0x43) {
        int sel = val >> 6;
        if (sel == 3) return;  /* 8254-only read-back command: not implemented */
        Counter *c = &pit_ctr[sel];
        int rl = (val >> 4) & 3;
        if (rl == 0) {  /* latch current count; does not touch rl/mode */
            if (!c->latched) { c->latch_val = pit_count(c); c->latched = 1; c->read_phase = 0; }
            return;
        }
        c->rl = (uint8_t)rl;
        c->mode = (val >> 1) & 7;
        c->write_phase = c->read_phase = 0;
        c->latched = 0;
        if (sel == 0) pit_irq_at = 0;  /* nothing fires until a count is written */
        return;
    }
    Counter *c = &pit_ctr[port - 0x40];
    if (c->rl == 2) c->reload = (uint16_t)(val << 8);
    else if (c->rl == 1) c->reload = val;
    else if (!c->write_phase) { c->write_lo = val; c->write_phase = 1; return; }
    else { c->reload = (uint16_t)((val << 8) | c->write_lo); c->write_phase = 0; }
    c->t0 = host_ns();
    if (c == &pit_ctr[0]) pit_irq_at = c->t0 + pit_period_ns(c);
}
void pit_init(void)
{
    uint64_t now = host_ns();
    for (int i = 0; i < 3; i++) {
        memset(&pit_ctr[i], 0, sizeof pit_ctr[i]);
        pit_ctr[i].rl = 3;
        pit_ctr[i].t0 = now;
    }
    bus_add_port(0x40, 0x43, pit_in, pit_out, NULL);
}

/* ------------------------------------------------------- port 61h (PC/XT)
 * Stage 2 module. Bit 0 = PIT channel 2 gate, bit 1 = speaker data enable
 * (both just stored, no audio output exists to drive). Bit 4 = DRAM refresh
 * toggle, which flips roughly every 15us on real hardware; some old DOS
 * programs busy-loop on it as a crude timing source instead of the PIT.
 * Speaker-output-state readback bits vary across chipset generations and
 * aren't confidently implemented here - unwritten bits just echo back
 * whatever was last written. */
uint8_t port61;
uint64_t port61_t0;
uint64_t port61_read_at;  /* host_ns() of the last read: a guest polling this port is timing something */

static uint32_t port61_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)port; (void)sz;
    port61_read_at = host_ns();
    double secs = (double)(port61_read_at - port61_t0) / 1e9;
    uint64_t toggles = (uint64_t)(secs / 15e-6);
    uint8_t refresh = (toggles & 1) ? 0x10 : 0;
    return (uint8_t)((port61 & ~0x30u) | refresh | (pit_out2() ? 0x20 : 0));
}
static void port61_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)port; (void)sz;
    port61 = (uint8_t)v;
}
void port61_init(void)
{
    port61_t0 = host_ns();
    bus_add_port(0x61, 0x61, port61_in, port61_out, NULL);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
void snap_save_pic(SnapBuf *out)
{
    SnapBuf b = { 0 };
    const Pic *ps[2] = { &pic_m, &pic_s };
    for (int i = 0; i < 2; i++) {
        const Pic *p = ps[i];
        snap_pu8(&b, p->irr); snap_pu8(&b, p->isr); snap_pu8(&b, p->imr);
        snap_pu32(&b, (uint32_t)p->init); snap_pu32(&b, (uint32_t)p->icw_idx); snap_pu32(&b, (uint32_t)p->icw_n);
        snap_pu8(&b, p->vector_base); snap_pu8(&b, (uint8_t)p->read_isr); snap_pu8(&b, p->line);
    }
    snap_pu8(&b, pic_m.elcr); snap_pu8(&b, pic_s.elcr);   /* (2026-12-19; older files end before: 0) */
    snap_section(out, SNAP_T_PIC, &b);
}
int snap_load_pic(SnapRd *r, int apply)
{
    Pic loaded[2];
    for (int i = 0; i < 2; i++) {
        Pic *p = &loaded[i];
        uint32_t init, icw_idx, icw_n;
        uint8_t read_isr;
        if (!snap_gu8(r, &p->irr) || !snap_gu8(r, &p->isr) || !snap_gu8(r, &p->imr) ||
            !snap_gu32(r, &init) || !snap_gu32(r, &icw_idx) || !snap_gu32(r, &icw_n) ||
            !snap_gu8(r, &p->vector_base) || !snap_gu8(r, &read_isr) || !snap_gu8(r, &p->line)) return 0;
        p->init = (int)init; p->icw_idx = (int)icw_idx; p->icw_n = (int)icw_n; p->read_isr = read_isr;
        p->elcr = 0;
    }
    if (r->i < r->n && (!snap_gu8(r, &loaded[0].elcr) || !snap_gu8(r, &loaded[1].elcr))) return 0;
    loaded[0].elcr &= 0xF8; loaded[1].elcr &= 0xDE;
    if (!apply) return 1;
    pic_m = loaded[0]; pic_s = loaded[1];
    return 1;
}

void snap_save_pit(SnapBuf *out, uint64_t now)
{
    SnapBuf b = { 0 };
    for (int i = 0; i < 3; i++) {
        const Counter *c = &pit_ctr[i];
        snap_pu16(&b, c->reload); snap_pu8(&b, c->rl); snap_pu8(&b, c->mode);
        snap_pu8(&b, c->write_phase); snap_pu8(&b, c->write_lo); snap_pu8(&b, c->read_phase);
        snap_pu8(&b, (uint8_t)c->latched); snap_pu16(&b, c->latch_val);
        snap_pu64(&b, snap_t_save(now, c->t0));
    }
    snap_pu64(&b, snap_t_save(now, pit_irq_at));
    snap_section(out, SNAP_T_PIT, &b);
}
int snap_load_pit(SnapRd *r, uint64_t now, int apply)
{
    Counter loaded[3];
    for (int i = 0; i < 3; i++) {
        Counter *c = &loaded[i];
        uint8_t latched;
        uint64_t t0off;
        if (!snap_gu16(r, &c->reload) || !snap_gu8(r, &c->rl) || !snap_gu8(r, &c->mode) ||
            !snap_gu8(r, &c->write_phase) || !snap_gu8(r, &c->write_lo) || !snap_gu8(r, &c->read_phase) ||
            !snap_gu8(r, &latched) || !snap_gu16(r, &c->latch_val) || !snap_gu64(r, &t0off)) return 0;
        c->latched = latched; c->t0 = snap_t_load(now, t0off);
    }
    uint64_t irqoff;
    if (!snap_gu64(r, &irqoff)) return 0;
    if (!apply) return 1;
    memcpy(pit_ctr, loaded, sizeof pit_ctr);
    pit_irq_at = snap_t_load(now, irqoff);
    return 1;
}

void snap_save_port61(SnapBuf *out, uint64_t now)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, port61);
    snap_pu64(&b, snap_t_save(now, port61_t0));
    snap_pu64(&b, snap_t_save(now, port61_read_at));
    snap_section(out, SNAP_T_P61, &b);
}
int snap_load_port61(SnapRd *r, uint64_t now, int apply)
{
    uint8_t v; uint64_t t0off, raoff;
    if (!snap_gu8(r, &v) || !snap_gu64(r, &t0off) || !snap_gu64(r, &raoff)) return 0;
    if (!apply) return 1;
    port61 = v; port61_t0 = snap_t_load(now, t0off); port61_read_at = snap_t_load(now, raoff);
    return 1;
}
