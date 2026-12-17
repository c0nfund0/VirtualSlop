/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_pm.h - ACPI power management: the PIIX4 power-management function.
 *
 * Included by vslop_core.h. PCI function 00:01.3 (8086:7113), as on QEMU's
 * "pc" machine. Its configuration register 40h (PMBA) places a 64-byte block
 * of I/O ports, enabled by bit 0 of register 80h (PMREGMISC). The ACPI
 * tables (dev_acpi.h, FADT) point the OS at these registers:
 *
 *   +00h PM1 status     +02h PM1 enable     +04h PM1 control
 *   +08h PM timer: 24-bit counter at 3.579545 MHz, the clock UEFI firmware
 *        (OVMF) and Windows use for delays and to calibrate other timers
 *   +0Ch GPE0 status    +0Eh GPE0 enable    (general-purpose events: none yet)
 *
 * Writing PM1 control with SLP_EN and sleep type 0 (S5, soft off) powers the
 * machine off. SCI_EN reads as 1: the machine is always in ACPI mode (the
 * FADT has no SMI command port).
 *
 * The power button is ACPI's fixed-feature one (the FADT's PWR_BUTTON flag
 * is clear, so no DSDT device is needed): pm_power_button() - from any
 * thread: the control port's "shutdown", a service being stopped - sets
 * PWRBTN_STS (PM1 status bit 8) on the vCPU thread's next machine_poll();
 * while the OS has PWRBTN_EN set in PM1 enable, that raises the SCI (IRQ 9,
 * level, active high), until the OS writes the status bit back to clear it.
 * The OS then does what its power-button setting says (Windows: shut down;
 * Linux: logind/acpid power off, or a desktop's dialog first).
 * pm_shutdown(seconds) presses it and, if the guest has not switched itself
 * off within that time, switches the machine off as "poweroff" does.
 */

#define PM_IO_DEFAULT 0xB000u   /* where the built-in BIOS and Linux boot place it */
#define PM_TMR_HZ 3579545ULL

static PciFn *pci_pm;
static int pm_port = -1;      /* bus handle of the I/O block */
static uint16_t pm1_sts, pm1_en, pm1_cnt, gpe_sts, gpe_en;
static volatile atom_t g_poweroff;  /* the guest switched the machine off; the platform stops */
static volatile atom_t pm_pwrbtn_req;   /* pm_power_button() asked; machine_poll() takes it */
static volatile atom_t pm_pwrbtn_presses;   /* how many presses reached PM1 status (for tests, "stat") */

#define PM1_PWRBTN 0x0100u   /* PM1 status/enable bit 8: power button */
#define PM_SCI_IRQ 9         /* as the FADT says (dev_acpi.h SCI_IRQ) */

/* The SCI line: some enabled event is pending. vCPU thread, LOCK() held. */
static void pm_sci_update(void)
{
    static int level;
    int l = ((pm1_sts & pm1_en & PM1_PWRBTN) != 0) || ((gpe_sts & gpe_en) != 0);
    if (l != level) { level = l; pic_set_irq(PM_SCI_IRQ, l); }
}

static uint16_t pm_base(void)
{
    if (!pci_pm || !(pci_pm->cfg[0x80] & 1)) return 0;
    return (uint16_t)((pci_pm->cfg[0x40] | (pci_pm->cfg[0x41] << 8)) & 0xFFC0);
}

/* The timer's own clock: host time less an offset, so a snapshot load
 * (src/vslop_snap_dev.h) can make it continue from where it was saved
 * instead of jumping by the time in between. */
static uint64_t pm_ns_off;
static uint64_t pm_vns(void) { return host_ns() - pm_ns_off; }
MAYBE_UNUSED static void pm_set_vns(uint64_t v) { pm_ns_off = host_ns() - v; }

static uint32_t pm_timer(void)
{
    uint64_t ns = pm_vns();
    /* split to keep the product inside 64 bits */
    uint64_t t = (ns / 1000000000ULL) * PM_TMR_HZ + (ns % 1000000000ULL) * PM_TMR_HZ / 1000000000ULL;
    return (uint32_t)t & 0xFFFFFF;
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
}

/* Called from pci_reset(): the function, with its I/O block at the default place. */
static void pm_pci_add(void)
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
static void pm_enable_default(void)
{
    pci_pm->cfg[0x40] = (uint8_t)(PM_IO_DEFAULT | 1);
    pci_pm->cfg[0x41] = (uint8_t)(PM_IO_DEFAULT >> 8);
    pci_pm->cfg[0x80] |= 1;
    pm_cfg_written(pci_pm);
}

/* ---- the power button */

/* Press it: any thread. The press reaches the guest on the vCPU thread's
 * next machine_poll(). */
MAYBE_UNUSED static void pm_power_button(void)
{
    ATOM_XCHG(&pm_pwrbtn_req, 1);
    kick();
}

/* From machine_poll(): a press waiting becomes PWRBTN_STS. Only an OS that
 * enabled the event sees it; a press before that (firmware, an OS still
 * booting) is not kept for later, as a real button's is not either: the
 * status bit stays set, but no SCI comes until PWRBTN_EN is. */
static void pm_poll(void)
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
 * (the press still happened). */
static volatile uint64_t pm_off_deadline;   /* host_ns(); 0 = none */
static volatile atom_t pm_watcher_on;
static void pm_watch_main(void *arg)
{
    (void)arg;
    for (;;) {
        uint64_t d = pm_off_deadline;
        if (g_poweroff || g_quit) break;
        if (d && host_ns() >= d) {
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
MAYBE_UNUSED static int pm_shutdown(unsigned seconds)
{
    pm_power_button();
    if (!seconds) return 1;
    pm_off_deadline = host_ns() + (uint64_t)seconds * 1000000000ull;
    if (ATOM_XCHG(&pm_watcher_on, 1)) return 1;   /* already watching: the new deadline counts */
    if (host_thread(pm_watch_main, NULL)) return 1;
    ATOM_XCHG(&pm_watcher_on, 0);
    return 0;
}
