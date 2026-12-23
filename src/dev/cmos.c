/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cmos.c - see cmos.h. */
#include "dev/cmos.h"
#include "core/snap_fmt.h"
#include "core/bus.h"
#include "dev/pic_pit.h"
/* ------------------------------------------------------- CMOS/RTC, ports 70h/71h
 * Stage 2 module. 128-byte NVRAM (MC146818-compatible baseline), index/data
 * port pair. The RTC date/time fields (00h,02h,04h,06h-09h) are computed
 * fresh from the host clock on every read rather than stored - same policy
 * as int1a()'s existing time handling elsewhere in this file: the host
 * clock is authoritative and not actually settable from the guest, so
 * writes to those offsets are accepted (so guest code doesn't choke on a
 * failing I/O write) but silently don't stick. Status B's BCD/binary (bit
 * 2) and 24h/12h (bit 1) mode bits are honored since guest RTC drivers
 * commonly check them. Update-in-progress (status A bit 7) always reads
 * as clear: every read is computed atomically from host_time(), so
 * there's no tearing for a guest to need to avoid. The 0x2E/0x2F checksum
 * is computed correctly over 0x10-0x2D but nothing on the host side
 * validates it; it exists so guest code that *does* check it sees something
 * consistent rather than garbage.
 *
 * Interrupts (IRQ 8): the periodic interrupt at status A's rate (PIE), the
 * update-ended interrupt once a second (UIE) and the alarm (AIE: hours,
 * minutes and seconds each equal to the time or "don't care", 11xxxxxxb),
 * with their flags in status C (read clears them and drops IRQ 8). Linux
 * runs /dev/rtc's update interrupts (hwclock) on the alarm, set to the next
 * second: until 0.5 only an all-"don't care" alarm rang, so they never came
 * (owner's DEV guest, 2026-12-23: rtc0 0 in /proc/interrupts). A second the
 * polls missed (a late poll) is checked afterwards, up to RTC_ALARM_CATCHUP. Status A's update-in-progress bit is set for the last
 * 244 us of each second. Windows, with no HPET, times its clocks with these;
 * without them its kernel waited forever (owner's Windows 11 test,
 * 2026-12-16). Seconds here follow host_ns(), not the wall clock's second
 * boundary. */
uint8_t cmos[128];
uint8_t cmos_idx;
uint64_t rtc_per_next, rtc_upd_next;   /* host_ns() of the next periodic / update event, 0 = none */
volatile uint64_t rtc_irq_at;          /* host_ns() at which IRQ 8 is next due, 0 = nothing scheduled */

#define RTC_ALARM_CATCHUP 64   /* seconds checked against the alarm at one update, at most */
static int rtc_alarm_last = -1;   /* second of the day last checked against the alarm, -1 = none */

/* a time field as the guest reads it (status B: BCD or binary, 12 or 24 h; in
 * 12 h the hour's bit 7 is PM) */
static uint8_t rtc_field(int idx, const HostTime *t)
{
    int bin = cmos[0x0B] & 4, h24 = cmos[0x0B] & 2, val, pm = 0;
    switch (idx) {
    case 0x00: val = t->sec; break;
    case 0x02: val = t->min; break;
    case 0x04: val = h24 ? t->hour : (t->hour % 12 ? t->hour % 12 : 12); pm = !h24 && t->hour >= 12; break;
    case 0x06: val = t->dow + 1; break;
    case 0x07: val = t->day; break;
    case 0x08: val = t->month; break;
    default:   val = t->year % 100; break;  /* 0x09 */
    }
    return (uint8_t)((bin ? (uint8_t)val : bcd(val)) | (pm ? 0x80 : 0));
}
/* the alarm (01h, 03h, 05h) against a second of the day */
static int rtc_alarm_at(int tod)
{
    HostTime t = { 0 };
    t.hour = tod / 3600; t.min = tod / 60 % 60; t.sec = tod % 60;
    static const uint8_t al[3] = { 0x01, 0x03, 0x05 }, tf[3] = { 0x00, 0x02, 0x04 };
    for (int i = 0; i < 3; i++)
        if ((cmos[al[i]] & 0xC0) != 0xC0 && cmos[al[i]] != rtc_field(tf[i], &t)) return 0;
    return 1;
}
/* any second since the last check, this one included, the alarm's */
static int rtc_alarm_due(void)
{
    HostTime t;
    host_time(&t);
    int now = (t.hour * 60 + t.min) * 60 + t.sec;
    if (now < 0 || now >= 86400) now = 0;   /* a host clock out of range: no wrap arithmetic on it */
    int from = rtc_alarm_last, hit = 0;
    int gap = from < 0 ? 0 : (now - from + 86400) % 86400;
    if (gap == 0 || gap > RTC_ALARM_CATCHUP) gap = 1, from = (now + 86399) % 86400;   /* first check, a repeat or a long stop: now only */
    for (int k = 1; k <= gap && !hit; k++) hit = rtc_alarm_at((from + k) % 86400);
    rtc_alarm_last = now;
    return hit;
}

static uint64_t rtc_period_ns(void)
{
    int rate = cmos[0x0A] & 0x0F;
    if (!rate || ((cmos[0x0A] >> 4) & 7) != 2) return 0;   /* off, or the divider not at 32.768 kHz */
    if (rate < 3) rate += 7;
    return (1000000000ULL << (rate - 1)) / 32768;
}
/* bring status C up to now and raise IRQ 8 if an enabled flag is set */
void rtc_poll(void)
{
    uint64_t now = host_ns(), per = rtc_period_ns();
    if (!per) rtc_per_next = 0;
    else {
        if (!rtc_per_next) rtc_per_next = now + per;
        if (now >= rtc_per_next) {
            cmos[0x0C] |= 0x40;
            rtc_per_next += per * ((now - rtc_per_next) / per + 1);
        }
    }
    if (!rtc_upd_next) rtc_upd_next = (now / 1000000000ULL + 1) * 1000000000ULL;
    if (now >= rtc_upd_next && !(cmos[0x0B] & 0x80)) {
        cmos[0x0C] |= 0x10;
        if (rtc_alarm_due()) cmos[0x0C] |= 0x20;
        rtc_upd_next = (now / 1000000000ULL + 1) * 1000000000ULL;
    }
    if ((cmos[0x0C] & cmos[0x0B] & 0x70) && !(cmos[0x0C] & 0x80)) {
        cmos[0x0C] |= 0x80;
        pic_set_irq(8, 1);
    }
    uint64_t at = 0;
    if ((cmos[0x0B] & 0x40) && rtc_per_next) at = rtc_per_next;
    if ((cmos[0x0B] & 0x30) && (!at || rtc_upd_next < at)) at = rtc_upd_next;
    rtc_irq_at = at;
}
/* the earliest timer interrupt due, PIT or RTC: platform layers sleep until it */
uint64_t timer_next_at(void)
{
    uint64_t a = pit_irq_at, b = rtc_irq_at;
    return !a ? b : !b ? a : a < b ? a : b;
}

static uint32_t cmos_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    if (port == 0x70) return 0xFF;  /* index register is conventionally write-only */
    uint8_t idx = cmos_idx & 0x7F;
    switch (idx) {
    case 0x00: case 0x02: case 0x04: case 0x06: case 0x07: case 0x08: case 0x09: {
        HostTime t;
        host_time(&t);
        return rtc_field(idx, &t);
    }
    case 0x0A: {
        uint64_t ns = host_ns() % 1000000000ULL;
        return (uint8_t)((cmos[idx] & 0x7F) | (ns >= 1000000000ULL - 244000 && !(cmos[0x0B] & 0x80) ? 0x80 : 0));
    }
    case 0x0C: {
        rtc_poll();
        uint8_t v = cmos[0x0C];
        cmos[0x0C] = 0;
        pic_set_irq(8, 0);
        rtc_poll();   /* reschedule */
        return v;
    }
    default: return cmos[idx];
    }
}
static void cmos_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    if (port == 0x70) { cmos_idx = (uint8_t)v; return; }
    uint8_t idx = cmos_idx & 0x7F;
    if (idx == 0x0C || idx == 0x0D) return;   /* status C and D are read-only (D: "valid RAM and time") */
    cmos[idx] = (uint8_t)v;  /* writes to the RTC fields don't stick, see above */
    if (idx == 0x0A) rtc_per_next = 0;   /* new rate: restart the periodic timer */
    if (idx == 0x01 || idx == 0x03 || idx == 0x05 || idx == 0x0B) rtc_alarm_last = -1;   /* a new alarm: from now on */
    if (idx == 0x0A || idx == 0x0B) rtc_poll();
}
void cmos_register(void)
{
    memset(cmos, 0, sizeof cmos);
    cmos[0x0A] = 0x26;  /* status A: conventional default divider/rate */
    cmos[0x0B] = 0x02;  /* status B: 24-hour mode, BCD data mode */
    cmos[0x0D] = 0x80;  /* status D: battery/CMOS data valid */
    cmos_idx = 0;
    rtc_per_next = rtc_upd_next = 0;
    rtc_irq_at = 0;
    rtc_alarm_last = -1;
    bus_add_port(0x70, 0x71, cmos_in, cmos_out, NULL);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
void snap_save_cmos(SnapBuf *out, uint64_t now)
{
    SnapBuf b = { 0 };
    snap_put(&b, cmos, sizeof cmos);
    snap_pu8(&b, cmos_idx);
    snap_pu64(&b, snap_t_save(now, rtc_per_next));
    snap_pu64(&b, snap_t_save(now, rtc_upd_next));
    snap_pu64(&b, snap_t_save(now, rtc_irq_at));
    snap_section(out, SNAP_T_CMOS, &b);
}
int snap_load_cmos(SnapRd *r, uint64_t now, int apply)
{
    uint8_t loaded[sizeof cmos], idx;
    uint64_t peroff, updoff, irqoff;
    if (!snap_get(r, loaded, sizeof loaded) || !snap_gu8(r, &idx) ||
        !snap_gu64(r, &peroff) || !snap_gu64(r, &updoff) || !snap_gu64(r, &irqoff)) return 0;
    if (!apply) return 1;
    memcpy(cmos, loaded, sizeof cmos); cmos_idx = idx;
    rtc_per_next = snap_t_load(now, peroff); rtc_upd_next = snap_t_load(now, updoff); rtc_irq_at = snap_t_load(now, irqoff);
    rtc_alarm_last = -1;
    return 1;
}
