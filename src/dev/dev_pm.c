/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_pm.c - see dev_pm.h. */
#include "dev/dev_pm.h"
#include "core/bus.h"
#include "dev/pic_pit.h"
#include "dev/dev_pci.h"

#define PM_TMR_HZ 3579545ULL

/* 64-bit atomics for the deadlines below (atom_t is 32 bits) */
#if defined(_MSC_VER)
#include <intrin.h>
typedef volatile __int64 pm_u64;
#define PM_LOAD64(p)      ((uint64_t)_InterlockedOr64((p), 0))
#define PM_XCHG64(p, v)   ((uint64_t)_InterlockedExchange64((p), (__int64)(v)))
#define PM_CAS64(p, o, n) (_InterlockedCompareExchange64((p), (__int64)(n), (__int64)(o)) == (__int64)(o))
#else
typedef volatile uint64_t pm_u64;
#define PM_LOAD64(p)      __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define PM_XCHG64(p, v)   __atomic_exchange_n((p), (uint64_t)(v), __ATOMIC_SEQ_CST)
#define PM_CAS64(p, o, n) __sync_bool_compare_and_swap((p), (uint64_t)(o), (uint64_t)(n))
#endif

static PciFn *pci_pm;
static int pm_port = -1;      /* bus handle of the I/O block */
static volatile atom_t pm_quick = -1;   /* the bus's quick-port slot for the timer (bus.h), -1 none */
uint16_t pm1_sts, pm1_en, pm1_cnt, gpe_sts, gpe_en;
volatile atom_t g_poweroff;  /* the guest switched the machine off; the platform stops */
static volatile atom_t pm_pwrbtn_req;   /* pm_power_button() asked; machine_poll() takes it */
volatile atom_t pm_pwrbtn_presses;   /* how many presses reached PM1 status (for tests, "stat") */

#define PM1_PWRBTN 0x0100u   /* PM1 status/enable bit 8: power button */
#define PM_SCI_IRQ 9         /* as the FADT says (dev_acpi.h SCI_IRQ) */

/* The SCI line: some enabled event is pending. vCPU thread, LOCK() held. */
static void pm_sci_update(void)
{
    static int level;
    int l = ((pm1_sts & pm1_en & PM1_PWRBTN) != 0) || ((gpe_sts & gpe_en) != 0);
    if (l != level) { level = l; pic_set_irq(PM_SCI_IRQ, l); }
}

uint16_t pm_base(void)
{
    if (!pci_pm || !(pci_pm->cfg[0x80] & 1)) return 0;
    return (uint16_t)((pci_pm->cfg[0x40] | (pci_pm->cfg[0x41] << 8)) & 0xFFC0);
}

/* The timer's own clock: host time less an offset, so a snapshot load
 * (src/core/vslop_snap_dev.c) can make it continue from where it was saved
 * instead of jumping by the time in between. The offset changes only then,
 * with every CPU parked, so pm_timer_quick() reads it without the lock. */
static uint64_t pm_ns_off;
uint64_t pm_vns(void) { return host_ns() - pm_ns_off; }
/* the timer reads v at host_ns() `at` */
MAYBE_UNUSED static void pm_set_vns(uint64_t v, uint64_t at) { pm_ns_off = at - v; }

static uint32_t pm_timer(void)
{
    uint64_t ns = pm_vns();
    /* split to keep the product inside 64 bits */
    uint64_t t = (ns / 1000000000ULL) * PM_TMR_HZ + (ns % 1000000000ULL) * PM_TMR_HZ / 1000000000ULL;
    return (uint32_t)t & 0xFFFFFF;
}

/* Any thread, no lock (machine_quick_io()): a 32-bit read of the timer
 * register while the bus still sends that port here. */
int pm_timer_quick(uint16_t port, int sz, uint32_t *v)
{
    long slot = ATOM_LOAD(&pm_quick);
    if (sz != 4 || slot < 0 || !port || bus_quick_port((int)slot) != port) return 0;
    *v = pm_timer();
    return 1;
}

static uint32_t pm_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx;
    uint32_t v = 0;
    for (int i = 0; i < sz; i++) {
        int off = (port + i - pm_base()) & 0x3F;
        uint8_t b = 0;
        switch (off & ~1) {
        case 0x00: b = (uint8_t)(pm1_sts >> (8 * (off & 1))); break;
        case 0x02: b = (uint8_t)(pm1_en >> (8 * (off & 1))); break;
        case 0x04: b = (uint8_t)((pm1_cnt | 1) >> (8 * (off & 1))); break;   /* SCI_EN */
        case 0x08: case 0x0A: b = (uint8_t)(pm_timer() >> (8 * (off - 8))); break;
        case 0x0C: b = (uint8_t)(gpe_sts >> (8 * (off & 1))); break;
        case 0x0E: b = (uint8_t)(gpe_en >> (8 * (off & 1))); break;
        }
        v |= (uint32_t)b << (8 * i);
    }
    return v;
}
static void pm_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    for (int i = 0; i < sz; i++) {
        int off = (port + i - pm_base()) & 0x3F;
        uint8_t b = (uint8_t)(v >> (8 * i));
        int sh = 8 * (off & 1);
        switch (off & ~1) {
        case 0x00: pm1_sts &= (uint16_t)~(b << sh); pm_sci_update(); break;   /* write 1 to clear */
        case 0x02: pm1_en = (uint16_t)((pm1_en & ~(0xFF << sh)) | (b << sh)); pm_sci_update(); break;
        case 0x04:
            pm1_cnt = (uint16_t)((pm1_cnt & ~(0xFF << sh)) | (b << sh));
            if (pm1_cnt & 0x2000) {                                       /* SLP_EN */
                pm1_cnt &= (uint16_t)~0x2000;
                if (((pm1_cnt >> 10) & 7) == 0) {                         /* S5 */
                    ATOM_XCHG(&g_poweroff, 1);
                    ATOM_XCHG(&g_quit, 1);
                }
            }
            break;
        case 0x0C: gpe_sts &= (uint16_t)~(b << sh); pm_sci_update(); break;
        case 0x0E: gpe_en = (uint16_t)((gpe_en & ~(0xFF << sh)) | (b << sh)); pm_sci_update(); break;
        }
    }
}

/* PMBA or PMREGMISC changed: move the I/O block. */
static void pm_cfg_written(PciFn *f)
{
    (void)f;
    uint16_t b = pm_base();
    if (pm_port < 0) pm_port = bus_add_port(0, 0, pm_in, pm_out, NULL);
    if (b) bus_move_port(pm_port, b, (uint16_t)(b + 0x3F));
    else bus_move_port(pm_port, 1, 0);   /* off: an empty range */
    if (ATOM_LOAD(&pm_quick) < 0) ATOM_XCHG(&pm_quick, bus_quick_add(pm_port, 0));
    bus_quick_set((int)ATOM_LOAD(&pm_quick), b ? (uint16_t)(b + 8) : 0);
}

/* A general-purpose event (GPE0 status bit): the DSDT's \_GPE._Exx. CPU 0's
 * thread, LOCK() held. */
void pm_gpe_raise(int bit)
{
    gpe_sts |= (uint16_t)(1u << (bit & 15));
    pm_sci_update();
}

/* Called from pci_reset(): the function, with its I/O block at the default place. */
void pm_pci_add(void)
{
    PciFn *f = pci_fn_new(1, 3, 0x8086, 0x7113, 0x06800003u, 0x00);   /* bridge/other, rev 3 */
    f->cfg[0x3D] = 1;                                     /* interrupt pin A (SCI, IRQ 9) */
    f->cfg[0x3C] = 9;
    f->cfg[0x40] = 0x01;                                  /* PMBA: I/O space indicator */
    f->wmask[0x40] = 0xC0; f->wmask[0x41] = 0xFF; f->wmask[0x42] = f->wmask[0x43] = 0;
    f->wmask[0x80] = 0x01;
    f->cfg_written = pm_cfg_written;
    pci_pm = f;
    pm1_sts = pm1_en = pm1_cnt = gpe_sts = gpe_en = 0;
    pm_sci_update();
}

/* The built-in BIOS and Linux direct boot have no firmware to do it, so
 * place the block the way a BIOS would. */
void pm_enable_default(void)
{
    pci_pm->cfg[0x40] = (uint8_t)(PM_IO_DEFAULT | 1);
    pci_pm->cfg[0x41] = (uint8_t)(PM_IO_DEFAULT >> 8);
    pci_pm->cfg[0x80] |= 1;
    pm_cfg_written(pci_pm);
}

/* ---- the power button */

/* Press it: any thread. The press reaches the guest on the vCPU thread's
 * next machine_poll(). */
void pm_power_button(void)
{
    ATOM_XCHG(&pm_pwrbtn_req, 1);
    kick();
}

/* From machine_poll(): a press waiting becomes PWRBTN_STS. Only an OS that
 * enabled the event sees it; a press before that (firmware, an OS still
 * booting) is not kept for later, as a real button's is not either: the
 * status bit stays set, but no SCI comes until PWRBTN_EN is. */
void pm_poll(void)
{
    if (!pm_pwrbtn_req || !ATOM_XCHG(&pm_pwrbtn_req, 0)) return;
    if (!pci_pm) return;
    pm1_sts |= PM1_PWRBTN;
    ATOM_XCHG(&pm_pwrbtn_presses, pm_pwrbtn_presses + 1);
    pm_sci_update();
}

/* pm_shutdown(): press the button and, unless the guest switches the
 * machine off itself within `seconds`, switch it off then (as the control
 * port's "poweroff"). One watcher thread at a time; a later call moves the
 * deadline. seconds 0: press only. Returns 0 if the watcher could not start
 * (the press still happened). pm_shutdown_later(): the same with the press
 * press_in seconds from now (the guest agent was asked first: the button
 * only if the guest still runs then); pm_press_now() brings such a press
 * forward (the agent reported its shutdown failed).
 * Any thread sets a deadline; whoever acts on one takes it out first in one
 * atomic step (SEC-016), so each press and each switch-off happens once and
 * a deadline moved meanwhile counts, not the old one. */
static pm_u64 pm_off_deadline;     /* host_ns(); 0 = none */
static pm_u64 pm_press_deadline;   /* host_ns(); 0 = none */
static volatile atom_t pm_watcher_on;
static void pm_watch_main(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t d = PM_LOAD64(&pm_off_deadline), pd = PM_LOAD64(&pm_press_deadline), now = host_ns();
        if (ATOM_LOAD(&g_poweroff) || ATOM_LOAD(&g_quit)) break;
        if (pd && now >= pd && PM_CAS64(&pm_press_deadline, pd, 0)) {
            fprintf(stderr, "vslop: the guest is still running: pressing its power button\n");
            pm_power_button();
        }
        if (d && now >= d && PM_CAS64(&pm_off_deadline, d, 0)) {
            fprintf(stderr, "vslop: the guest did not shut down in time: switching the machine off\n");
            ATOM_XCHG(&g_poweroff, 1);
            ATOM_XCHG(&g_quit, 1);
            kick();
            break;
        }
        host_sleep_ms(100);
    }
    ATOM_XCHG(&pm_watcher_on, 0);
}
static int pm_watch(void)
{
    if (ATOM_XCHG(&pm_watcher_on, 1)) return 1;   /* already watching: the new deadlines count */
    if (host_thread(pm_watch_main, NULL)) return 1;
    ATOM_XCHG(&pm_watcher_on, 0);
    return 0;
}
int pm_shutdown_later(unsigned seconds, unsigned press_in)
{
    uint64_t now = host_ns();
    PM_XCHG64(&pm_press_deadline, press_in ? now + (uint64_t)press_in * 1000000000ull : 0);   /* now: one still armed is dropped */
    if (!press_in) pm_power_button();
    if (seconds) PM_XCHG64(&pm_off_deadline, now + (uint64_t)seconds * 1000000000ull);
    if (!seconds && !press_in) return 1;
    return pm_watch();
}
int pm_shutdown(unsigned seconds) { return pm_shutdown_later(seconds, 0); }
void pm_press_now(void)
{
    if (PM_XCHG64(&pm_press_deadline, 0)) pm_power_button();
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ------------------------------------------------- power management, fw_cfg */
void snap_save_pm(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu16(&b, pm1_sts); snap_pu16(&b, pm1_en); snap_pu16(&b, pm1_cnt);
    snap_pu16(&b, gpe_sts); snap_pu16(&b, gpe_en);
    snap_pu64(&b, (snap_now_ns ? snap_now_ns : host_ns()) - pm_ns_off);   /* as of the CPU states (snap_fmt.h) */
    snap_section(out, SNAP_T_PM, &b);
}
int snap_load_pm(SnapRd *r, int apply)
{
    uint16_t a, b2, c, d, e; uint64_t vns;
    if (!snap_gu16(r, &a) || !snap_gu16(r, &b2) || !snap_gu16(r, &c) || !snap_gu16(r, &d) || !snap_gu16(r, &e) ||
        !snap_gu64(r, &vns)) return 0;
    if (!apply) return 1;
    pm1_sts = a; pm1_en = b2; pm1_cnt = c; gpe_sts = d; gpe_en = e;
    pm_set_vns(vns, snap_now_ns ? snap_now_ns : host_ns());   /* as of the load's moment, the TSCs' (snap_fmt.h) */
    return 1;
}
