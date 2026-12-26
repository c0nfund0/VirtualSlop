/* SPDX-License-Identifier: GPL-3.0-or-later */
/* base.c - see base.h. */
#include "core/base.h"
#include "bios/regs.h"
#include "core/snap_fmt.h"

uint8_t bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

volatile atom_t g_quit, g_reset;
PLAT_TLS int plat_lock_depth;
uint8_t *ram;   /* guest-ram-setup */
/* Guest RAM is one host buffer, `ram`, mapped in two parts as on a PC:
 * ram_size bytes from address 0 (at most RAM_LOW_MAX, so the top 1 GB below
 * 4 GB stays free for devices), and ram_high bytes from 4 GB, stored in the
 * buffer right after the low part. Everything the core touches is low. */
#define RAM_LOW_MAX   0xC0000000u
uint32_t ram_size = 512u << 20;   /* default -m 512 */
uint64_t ram_high;
/* -m: split a total size in MB into the two parts */
/* An external firmware image (-bios), see fw_load(); fw_size 0 = built-in BIOS. */
uint8_t *fw_img, *fw_mem;
uint32_t fw_size;
/* -bios-vars: the image's lowest fw_flash_len bytes are a flash chip
 * (dev_fw.h, dev_pflash.h), not memory; the platforms map only the rest. */
uint32_t fw_flash_len;

void ram_set_mb(uint64_t mb)
{
    if (mb > RAM_MB_MAX) mb = RAM_MB_MAX;   /* -m's bound (opt_m): mb << 20 must not wrap (AUD-14) */
    uint64_t total = mb << 20;
    ram_size = (uint32_t)(total > RAM_LOW_MAX ? RAM_LOW_MAX : total);
    ram_high = total - ram_size;
}

/* Helpers for device modules that may not all be in use yet. */

#if defined(__GNUC__)

#else

#endif

/* VSLOP_DEBUG: names of the traces to switch on ("stat,keys"). Read from the
 * environment once at start (debug_load()); the control port (control.h) can
 * replace it while the machine runs, and bumps dbg_gen so that each trace's
 * debug_on() looks at it again. g_debug[127] is never written: the string
 * always ends inside the array, even while being replaced. */
char g_debug[128];
volatile int dbg_gen = 1;
void debug_load(void)
{
    const char *e = getenv("VSLOP_DEBUG");
    if (e) snprintf(g_debug, sizeof g_debug - 1, "%s", e);
    dbg_gen++;   /* a trace asked before this (WHP: exits, from the partition's set-up) looks again */
    static const char *const levels[] = { "error", "warn", "note", "debug" };
    const char *l = getenv("VSLOP_LOG");
    for (int i = 0; l && i < 4; i++)
        if (!strcmp(l, levels[i])) g_log_level = i;
}

/* Is trace `name` on? `seen` and `on` are the caller's own statics. */
int debug_on(const char *name, int *seen, int *on)
{
    if (*seen != dbg_gen) {
        *seen = dbg_gen;
        *on = strstr(g_debug, name) != NULL;
        static int unbuffered;
        if (*on && !unbuffered++) setvbuf(stderr, NULL, _IONBF, 0);   /* nothing lost if vslop hangs or is closed */
    }
    return *on;
}

/* VSLOP_DEBUG=net also times exits (the platform layer fills these; the
 * network's line prints them): memory-mapped and port I/O exits, the time
 * spent emulating them, the part of it in vslop's device code, and the
 * emulator's calls back for registers and address translation. Debug
 * counters only: CPU threads add to them without a lock. */
struct xst_state xst;
static int xt_dbg, xt_seen;
int xt_on(void) { return debug_on("net", &xt_seen, &xt_dbg); }  /* dow: 0 = Sunday */
/* -rtc utc (the default since 2026-12-19): the CMOS clock shows UTC;
 * -rtc local: the host's local time, which Windows expects there (a
 * Windows guest without it, or without RealTimeIsUniversal set, runs hours
 * off). Linux distributions normally expect UTC. Read by each platform's
 * host_time(); set once from the command line. */
int g_rtc_utc = 1;
