/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_snap.h - device-state snapshots (Stage V, docs/ROADMAP.md).
 *
 * Included by vslop_core.h, after every Stage 2 module it touches (PIC, PIT,
 * port 61h, CMOS/RTC, i8042, UART) and after `ram`/`ram_size`/`ram_high`.
 *
 * Scope (third increment, 2026-12-18): the whole machine - guest RAM, every
 * vCPU (registers, MSRs, x87/SSE/AVX through XSAVE, the local APIC, pending
 * interrupts/exceptions and run state: struct CpuState) and every device
 * module (the Stage 2 ones here, the rest in vslop_snap_dev.h). Not in a
 * snapshot, by design (docs/ROADMAP.md Stage V): disk contents and the
 * NAT's open connections (vslop_snap_dev.h's comment says how each is
 * handled). The control port's "snapshot save NAME" / "snapshot load NAME"
 * use it on a paused machine (src/ctl/control.c); each CPU reads and sets its
 * own state on its own thread there.
 *
 * Loading is two passes over the file (snap_apply_ex()): the first checks
 * everything - format, sizes, this machine's -m/-smp/devices/disks/TPM
 * file/platform against the snapshot's, every section present - and
 * changes nothing; only then the second writes. A refused file leaves the
 * running machine as it was.
 *
 * Format: a small header, then length-prefixed, tagged sections, one per
 * module, so a future vslop with new or changed modules can skip sections it
 * does not recognise, and a snapshot from an old vslop fails to load with a
 * clear error instead of silently misreading new-format data as old. Every
 * field is written and read at an explicit width (never a raw struct
 * memcpy), so the byte layout does not depend on this build's struct padding.
 *
 * Clocks (the design's "one non-obvious correctness trap"): the PIT
 * counters and the CMOS periodic/update-ended timers do not store wall-clock
 * time, they store a host_ns() instant (t0, or the next-due instant) that
 * every read measures elapsed real time against. Saved as an absolute
 * instant, that instant is in the past by however long the snapshot sat on
 * disk, and the first read after loading would see a huge elapsed time and
 * either report nonsense or fire a storm of "missed" timer interrupts
 * catching up. Fixed by saving every such field as its *offset* from "now"
 * (snap_t_save) and re-anchoring it to the restore instant's "now" on load
 * (snap_t_load) - the offset, not the instant, is what is actually saved.
 * A zero instant means "nothing scheduled" in every one of these fields
 * (checked against each field's own code before relying on it here) and
 * is passed through unchanged, never offset.
 *
 * Size limit (2026-12-17, bench report 18:13): the whole snapshot is built
 * in one in-memory buffer and written/read with a single host_save_file()/
 * host_pread() call, both of which take a 32-bit length. A snapshot whose
 * total size (dominated by RAM) would reach 4 GiB is refused outright by
 * snap_save()/snap_load() rather than silently truncated, which is what a
 * version-1 build of this file did. Lifting this needs a streaming
 * file-write primitive (write the header, then RAM, then the device
 * sections, in bounded chunks at increasing file offsets) that the host
 * contract does not have yet - not attempted this round.
 */

/* Where "snapshot save NAME" (src/ctl/control.c) writes, and the only thing
 * that bounds it: by default the directory vslop was started in, or
 * wherever `-snapdir DIR` says. Fixes bench report 2026-12-17 18:13
 * (security): NAME used to be passed straight to host_save_file() as a
 * path, so a token holder could write to any file vslop's process can
 * reach - overwriting another instance's disk, for one. snap_name_ok()
 * below requires a bare file name (no `/`, `\`, `:`, not "." or "..", not
 * empty) and snap_path() joins it to this fixed directory, the same
 * "only the folder named at start, never a path from the client" rule
 * tools/vslop_mgr.py already relies on for disk images.
 * Fixes bench report 2026-12-17 18:33 (Windows): a name Windows treats
 * specially must be refused too, the same rule tools/vslop_mgr.py's
 * WIN_DEVICES already applies to disk image names, ported here so it is
 * enforced (and tested) on both builds rather than only where it would
 * actually bite: a trailing `.` or ` ` (Windows silently drops both, so
 * "snap.bin." would be read back as "snap.bin", not what was asked for),
 * and the part before the first `.`, case-insensitively, being a device
 * name (CON, PRN, AUX, NUL, CONIN$, CONOUT$, CLOCK$, COM0-9, LPT0-9) -
 * `snapshot save COM9` on a Windows host does not create an ordinary file
 * at all. */
#ifndef VSLOP_CORE_VSLOP_SNAP_H
#define VSLOP_CORE_VSLOP_SNAP_H
#include "core/base.h"
#include "core/snap_fmt.h"

extern const char *g_snapdir;
int snap_path(const char *name, size_t n, char *out, size_t outn);
int snap_name_ok(const char *s, size_t n);   /* a bare file name, as above (capture.h uses it too) */
int snap_build(SnapBuf *out);
int snap_exists(const char *path);
int snap_save_ex(const char *path, const CpuState *cpus);
int snap_save(const char *path);
int snap_apply_ex(const uint8_t *buf, size_t sz, int apply, CpuState *cpus);
int snap_apply(const uint8_t *buf, size_t sz);
int snap_read(const char *path, uint8_t **buf, size_t *n);

#endif /* VSLOP_CORE_VSLOP_SNAP_H */
