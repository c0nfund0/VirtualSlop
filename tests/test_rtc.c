/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_rtc.c - the CMOS RTC's interrupts (src/dev/cmos.c) with an injected
 * clock: status C's flags (PF, AF, UF, IRQF), read-to-clear, IRQ 8's level,
 * the periodic rate, the update-ended interrupt once a second, and the alarm
 * as Linux's rtc-cmos sets it (exact h:m:s, the next second: what
 * hwclock's update interrupts run on), "don't care" fields, BCD/binary,
 * 12 h with PM, and seconds a late poll skipped. Run by tests/test_rtc.sh.
 */
#include <stdio.h>
#include <string.h>
#include "dev/cmos.h"
#include "dev/pic_pit.h"
#include "core/bus.h"

static uint64_t now_ns;              /* host_ns() */
static int64_t wall_off;             /* the wall clock: its seconds tick 0.6 s after host_ns()'s */
static int64_t wall(void) { return (int64_t)((now_ns + 400000000ull) / 1000000000ull) + wall_off; }
static void set_wall(int64_t s) { wall_off = s - (int64_t)((now_ns + 400000000ull) / 1000000000ull); }
static int irq8, irq8_rises;
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

uint64_t host_ns(void) { return now_ns; }
void host_time(HostTime *t)
{
    memset(t, 0, sizeof *t);
    int64_t s = ((wall() % 86400) + 86400) % 86400;
    t->year = 2026; t->month = 12; t->day = 23; t->dow = 3;
    t->hour = (int)(s / 3600); t->min = (int)(s / 60 % 60); t->sec = (int)(s % 60);
}
void pic_set_irq(int irq, int level)
{
    if (irq != 8) return;
    if (level && !irq8) irq8_rises++;
    irq8 = level;
}
volatile uint64_t pit_irq_at;
uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }   /* src/core/base.c's */
static uint32_t (*cin)(void *, uint16_t, int);
static void (*cout)(void *, uint16_t, int, uint32_t);
int bus_add_port(uint16_t lo, uint16_t hi, uint32_t (*in)(void *, uint16_t, int), void (*out)(void *, uint16_t, int, uint32_t), void *ctx)
{ (void)lo; (void)hi; (void)ctx; cin = in; cout = out; return 1; }

static void wr(uint8_t idx, uint8_t v) { cout(NULL, 0x70, 1, idx); cout(NULL, 0x71, 1, v); }
static uint8_t rd(uint8_t idx) { cout(NULL, 0x70, 1, idx); return (uint8_t)cin(NULL, 0x71, 1); }
/* time passes; the machine polls the RTC when it is due, as machine.c does */
static void run_ms(uint64_t ms, uint64_t step_ms)
{
    for (uint64_t t = 0; t < ms; t += step_ms) {
        now_ns += step_ms * 1000000ull;
        if (rtc_irq_at && now_ns >= rtc_irq_at) rtc_poll();
    }
}
static uint8_t b(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

int main(void)
{
    now_ns = 5000ull * 1000000000ull + 300000000ull;   /* host_ns() seconds and the wall's apart */
    set_wall(10 * 3600 + 2 * 60 + 5);                  /* 10:02:05 */
    cmos_register();
    CHECK(rd(0x0C) == 0 && !irq8, "status C clear at start");
    CHECK(rd(0x04) == 0x10 && rd(0x02) == 0x02 && rd(0x00) == 0x05, "time in BCD 24 h");

    /* update-ended: UF + IRQF once a second, read clears, IRQ 8 drops */
    wr(0x0B, 0x02 | 0x10);
    run_ms(1000, 10);
    CHECK(irq8 && irq8_rises == 1, "UIE: IRQ 8 raised within a second (%d)", irq8_rises);
    uint8_t c = rd(0x0C);
    CHECK((c & 0xB0) == 0x90, "status C: IRQF|UF, no AF (%02x; PF runs at status A's rate)", c);
    CHECK(!irq8 && rd(0x0C) == 0, "read clears C and drops IRQ 8");
    run_ms(3000, 10);
    CHECK(irq8_rises == 2, "not raised again while C was not read (%d)", irq8_rises);
    rd(0x0C);
    int r0 = irq8_rises;
    for (int i = 0; i < 5; i++) { run_ms(1000, 10); if (irq8) rd(0x0C); }
    CHECK(irq8_rises - r0 == 5, "five seconds, five update interrupts (%d)", irq8_rises - r0);
    wr(0x0B, 0x02);
    rd(0x0C);
    run_ms(2000, 10);
    CHECK(!irq8 && (rd(0x0C) & 0x10), "UIE off: UF set, no IRQ");

    /* periodic: 1024 Hz (rate 6) */
    wr(0x0A, 0x26); wr(0x0B, 0x02 | 0x40);
    r0 = irq8_rises;
    for (int i = 0; i < 1000; i++) { run_ms(1, 1); if (irq8) { CHECK(rd(0x0C) & 0x40, "PF"); } }
    CHECK(irq8_rises - r0 >= 900 && irq8_rises - r0 <= 1024, "PIE at 1024 Hz: %d in a second", irq8_rises - r0);
    wr(0x0B, 0x02); rd(0x0C);
    wr(0x0A, 0x20);   /* rate 0: off */
    wr(0x0B, 0x02 | 0x40);
    run_ms(1000, 1);
    CHECK(!irq8, "rate 0: no periodic interrupt");
    wr(0x0B, 0x02); wr(0x0A, 0x26); rd(0x0C);

    /* the alarm as Linux sets it for an update interrupt: the next second */
    for (int mode = 0; mode < 3; mode++) {   /* BCD 24 h, binary 24 h, BCD 12 h */
        uint8_t bm = mode == 0 ? 0x02 : mode == 1 ? 0x06 : 0x00;
        wr(0x0B, bm); rd(0x0C);
        int64_t t = wall() + 1;
        int h = (int)(t / 3600 % 24), m = (int)(t / 60 % 60), s = (int)(t % 60);
        if (mode == 2) { h = 13; set_wall(13 * 3600 + 59 * 60 + 58); m = 59; s = 59; }   /* 1:59:59 PM */
        uint8_t hh = mode == 1 ? (uint8_t)h : mode == 2 ? (uint8_t)(b(h % 12 ? h % 12 : 12) | (h >= 12 ? 0x80 : 0)) : b(h);
        wr(0x01, mode == 1 ? (uint8_t)s : b(s)); wr(0x03, mode == 1 ? (uint8_t)m : b(m)); wr(0x05, hh);
        wr(0x0B, bm | 0x20);
        if (mode == 2) CHECK(rd(0x04) == 0x81, "12 h: 1 PM reads 0x81 (%02x)", rd(0x04));
        r0 = irq8_rises;
        run_ms(2100, 10);
        c = rd(0x0C);
        CHECK(irq8_rises - r0 == 1 && (c & 0xA0) == 0xA0, "mode %d: the alarm %02d:%02d:%02d rang once (C %02x)", mode, h, m, s, c);
        run_ms(5000, 10);
        CHECK(!irq8 && !(rd(0x0C) & 0x20), "mode %d: and not again in the next seconds", mode);
        wr(0x0B, bm);
    }
    /* an alarm in the past does not ring; one a minute ahead does, in time */
    wr(0x0B, 0x02); rd(0x0C);
    int64_t t = wall() - 1;
    wr(0x01, b((int)(t % 60))); wr(0x03, b((int)(t / 60 % 60))); wr(0x05, b((int)(t / 3600 % 24)));
    wr(0x0B, 0x02 | 0x20);
    run_ms(5000, 10);
    CHECK(!irq8, "an alarm a second ago: no interrupt");
    t = wall() + 60;
    wr(0x01, b((int)(t % 60))); wr(0x03, b((int)(t / 60 % 60))); wr(0x05, b((int)(t / 3600 % 24)));
    run_ms(58000, 100);
    CHECK(!irq8, "a minute ahead: not yet after 58 s");
    run_ms(3000, 100);
    CHECK(irq8 && (rd(0x0C) & 0x20), "...but by 61 s");
    /* don't care: seconds 30 of every minute */
    wr(0x01, 0x30); wr(0x03, 0xC0); wr(0x05, 0xFF);
    rd(0x0C);
    r0 = irq8_rises;
    for (int i = 0; i < 180; i++) { run_ms(1000, 100); if (irq8) rd(0x0C); }
    CHECK(irq8_rises - r0 == 3, "xx:xx:30 rang once a minute for three minutes (%d)", irq8_rises - r0);
    /* all don't care: every second, as before */
    wr(0x01, 0xC0); wr(0x03, 0xC0); wr(0x05, 0xC0);
    rd(0x0C);
    r0 = irq8_rises;
    for (int i = 0; i < 4; i++) { run_ms(1000, 10); if (irq8) rd(0x0C); }
    CHECK(irq8_rises - r0 == 4, "all don't care: every second (%d)", irq8_rises - r0);
    /* a poll late by 3 s (the vCPU thread busy): the second it skipped still rings */
    wr(0x0B, 0x02); rd(0x0C);
    t = wall() + 2;
    wr(0x01, b((int)(t % 60))); wr(0x03, b((int)(t / 60 % 60))); wr(0x05, b((int)(t / 3600 % 24)));
    wr(0x0B, 0x02 | 0x20);
    run_ms(500, 10);
    now_ns += 3000000000ull;   /* no poll in between */
    rtc_poll();
    CHECK(irq8 && (rd(0x0C) & 0x20), "a late poll: the skipped alarm second still rings");
    /* SET (B bit 7): no updates, no flags */
    wr(0x0B, 0x80 | 0x02 | 0x10); rd(0x0C);
    run_ms(3000, 10);
    CHECK(!irq8 && !(rd(0x0C) & 0x10), "SET: no update-ended interrupt");
    /* C and D are read-only */
    wr(0x0C, 0xFF); wr(0x0D, 0);
    CHECK(rd(0x0C) == 0 && rd(0x0D) == 0x80, "C and D are read-only");

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
