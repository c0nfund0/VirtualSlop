/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * boot_trace.h - VSLOP_DEBUG=boot: where a boot spends its time before the
 * guest OS runs. From each machine reset (the CPUs just made) until the
 * OS's own driver takes the boot disk's controller, one line per milestone
 * on stderr, in milliseconds since the reset (host_ns(), monotonic), each
 * with what happened since the milestone before: the disk reads and writes
 * vslop made from the images (every controller and the built-in BIOS's
 * INT 13h go through disk_rw()), the MB, the time spent in them, and the
 * returns from the hypervisor's run call ("exits"). Then one summary line,
 * and the trace stops: afterwards, and with the trace off, each hook below
 * is one relaxed load of a flag.
 *
 * Milestones, in the order a UEFI boot meets them, and how each is seen:
 *   start          machine_reset() made the CPUs (a guest reset starts a
 *                  new trace; a reset before the OS took over is said so)
 *   first exit     the hypervisor's run call returned the first time: the
 *                  CPU runs the firmware
 *   console        the first line of console text (COM1 or port E9h);
 *                  every console line is shown with its time while tracing
 *                  (at most BT_LINES_MAX, BT_LINE_MAX characters each, only
 *                  printable ASCII: escape sequences are dropped)
 *   boot option    a console line with "BdsDxe: loading" (OVMF's boot
 *                  manager picked a boot entry and loads its file)
 *   loader starts  "BdsDxe: starting": the loaded image (shim, GRUB,
 *                  Windows Boot Manager) runs; the closest sign of GRUB's
 *                  start vslop sees (GRUB itself prints nothing to COM1 with
 *                  a graphical terminal)
 *   EFI stub       "EFI stub: ": the Linux kernel's EFI stub prints (GRUB
 *                  is done; Ubuntu's kernels say "Loaded initrd ...")
 *   ExitBootSvcs   a virtio device the firmware had running (DRIVER_OK)
 *                  is reset (status 0): OVMF's virtio drivers do that in
 *                  their ExitBootServices() handler, so the OS loader just
 *                  left the firmware (with -rng on, the default, there is
 *                  always one)
 *   OS virtio      after that, the first virtio device set up again
 *                  (status ACKNOWLEDGE): the OS's PCI drivers run
 *   OS disk        the OS's driver takes the disk controller, the end:
 *                  NVMe CC.EN 1 -> 0 (Linux's and Windows' drivers disable
 *                  the controller the firmware left enabled; OVMF never
 *                  does on a fresh machine); AHCI GHC.HR (an HBA reset) or
 *                  a virtio-blk device's set-up, after the loader started
 *                  or ExitBootServices (the firmware does both earlier)
 * Without any of them (a BIOS boot, -kernel, an IDE disk) the trace ends
 * after BT_DEADLINE_S seconds. A snapshot load ends it too.
 *
 * Threads: the exit and disk hooks run on any CPU's thread or a device
 * worker without the device lock: counters are atomic adds, milestones are
 * claimed once by an atomic bit and printed under the module's own spin
 * flag (held only to format and print a line, never with another lock
 * taken inside). The console and controller hooks run with the device
 * lock held (their devices' handlers); bt_reset() too (machine_reset()).
 * Guest-driven work is bounded: a fixed number of milestones and console
 * lines a trace, and at most BT_TRACES_MAX traces a run.
 */
#ifndef VSLOP_CORE_BOOT_TRACE_H
#define VSLOP_CORE_BOOT_TRACE_H
#include <stdint.h>
#include <stddef.h>

#define BT_LINE_MAX    200   /* characters of a console line kept */
#define BT_LINES_MAX   48    /* console lines shown a trace */
#define BT_TRACES_MAX  16    /* traces a run (guest resets) */
#define BT_DEADLINE_S  120   /* no OS driver seen: the trace ends */

/* 1 while a trace runs. Read through BT_ON() only. */
extern int bt_active_;
#if defined(_MSC_VER)
#define BT_ON() (*(volatile int *)&bt_active_)
#else
#define BT_ON() __atomic_load_n(&bt_active_, __ATOMIC_RELAXED)
#endif

enum { BT_CTRL_NVME, BT_CTRL_AHCI };

void bt_reset(int ncpu);                      /* machine_reset(), CPUs made: a new trace if VSLOP_DEBUG=boot */
void bt_stop(const char *why);                /* end a running trace now, with its summary */
void bt_exit(void);                           /* the hypervisor's run call returned (any thread) */
void bt_disk(int wr, uint64_t bytes, uint64_t ns);   /* one disk transfer done (any thread) */
void bt_console(uint8_t c);                   /* a byte of COM1 / port E9h output */
void bt_ctrl_reset(int ctrl);                 /* NVMe CC.EN 1 -> 0, AHCI GHC.HR */
void bt_virtio_status(uint16_t virtio_id, uint8_t old, uint8_t s);   /* a driver wrote a virtio status */

/* The pure parts, for tests/test_boot_trace.c. */
typedef struct {
    char buf[BT_LINE_MAX + 1];
    int n;
    int esc;      /* 0 text, 1 after ESC, 2 in a CSI sequence, 3 in a string, 4 one more byte to skip */
    int esc_n;    /* bytes of the sequence or string so far */
} BtLine;
/* One byte of console output. Returns 1 when a line is finished: it is in
 * out (NUL-terminated, trimmed, printable ASCII only, never empty). */
int bt_line_feed(BtLine *l, uint8_t c, char *out, size_t outn);
/* Which milestone a console line is (BT_M_*), or -1. */
int bt_line_milestone(const char *s);
enum { BT_M_START, BT_M_EXIT1, BT_M_CONSOLE, BT_M_LOADING, BT_M_STARTING, BT_M_STUB,
       BT_M_EBS, BT_M_OSVIRTIO, BT_M_OSDISK, BT_M_N };
/* "+1234.5 ms: 12 disk reads, 3.1 MB in 45.0 ms, 0 writes; 52000 exits" */
size_t bt_fmt_phase(char *out, size_t n, uint64_t dt_ns, uint64_t rd, uint64_t rd_b,
                    uint64_t wr, uint64_t disk_ns, uint64_t exits);
#endif
