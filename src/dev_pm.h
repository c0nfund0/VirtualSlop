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
 * FADT has no SMI command port), and nothing raises the SCI yet.
 */

#define PM_IO_DEFAULT 0xB000u   /* where the built-in BIOS and Linux boot place it */
#define PM_TMR_HZ 3579545ULL

static PciFn *pci_pm;
static int pm_port = -1;      /* bus handle of the I/O block */
static uint16_t pm1_sts, pm1_en, pm1_cnt, gpe_sts, gpe_en;
static volatile atom_t g_poweroff;  /* the guest switched the machine off; the platform stops */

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
        case 0x00: pm1_sts &= (uint16_t)~(b << sh); break;               /* write 1 to clear */
        case 0x02: pm1_en = (uint16_t)((pm1_en & ~(0xFF << sh)) | (b << sh)); break;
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
        case 0x0C: gpe_sts &= (uint16_t)~(b << sh); break;
        case 0x0E: gpe_en = (uint16_t)((gpe_en & ~(0xFF << sh)) | (b << sh)); break;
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
