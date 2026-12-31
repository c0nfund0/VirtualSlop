/* SPDX-License-Identifier: GPL-3.0-or-later */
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
 * Size: any, and the RAM is never copied whole. A save builds the device
 * sections in memory and writes the file in pieces (host_save_pieces()):
 * the header, the RAM straight from guest memory (then the memory added
 * while running, section HRM0: dev/dev_virtio_mem.h), the rest. A load
 * (snap_open()) reads everything but the RAM's bytes, checks it all, and
 * only then reads the RAM straight into guest memory; if that read fails
 * part-way, the control port marks the machine crashed (reset it). Every
 * vCPU stays parked meanwhile. A file larger than this machine's RAM plus
 * SNAP_DEV_BYTES_MAX is refused before anything is allocated for it.
 * snap_build()/snap_apply() keep the whole file in memory (tests, fuzz).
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
/* 1 = nothing that lasts stands in the way of a save now (no pause
 * needed; a command in flight is not looked at); 0 = snap_err says why
 * and what to do. The control port's `snapshot check`. */
int snap_can_save(void);
int snap_exists(const char *path);
int snap_save_ex(const char *path, const CpuState *cpus);
int snap_save(const char *path);
int snap_apply_ex(const uint8_t *buf, size_t sz, int apply, CpuState *cpus);
int snap_apply(const uint8_t *buf, size_t sz);
int snap_read(const char *path, uint8_t **buf, size_t *n);
/* A streamed load (the control port, docs above): snap_open() reads all
 * but the RAM's bytes, snap_apply_file() checks (apply 0) or applies them,
 * snap_load_ram() reads the RAM straight into guest memory, snap_close(). */
typedef struct { HostFile f; int open; uint8_t *buf; size_t n; uint64_t ram_at, hot_at; } SnapFile;   /* hot_at: HRM0's contents in the file, 0 without */
int snap_open(const char *path, SnapFile *sf);
int snap_apply_file(const SnapFile *sf, int apply, CpuState *cpus);
int snap_load_ram(const SnapFile *sf);
void snap_close(SnapFile *sf);
/* The snapshot being written or read now, for the windows' progress bar
 * (0.5): SNAP_PROG_SAVE or SNAP_PROG_LOAD with *pct the share of the
 * file's bytes written or read so far (0..100; a save's device sections
 * are built first, at 0), or SNAP_PROG_NONE. Any thread may ask; the one
 * saving or loading sets it (snap_save_ex(), snap_open() to snap_close()). */
enum { SNAP_PROG_NONE, SNAP_PROG_SAVE, SNAP_PROG_LOAD };
int snap_progress(int *pct);
/* Live snapshots (disk/disk_snap.h dsnap_live()): the state file of a
 * snapshot in the VM's snapshots.cfg holds section DSN0, its link - the
 * snapshot's id and "{UUID}" of the file's name. snap_link_set() before
 * a save writes it, before a load requires it (the same); with file NULL
 * (the default) a save writes none and a load refuses a file that has
 * one: such a state is restored only through its snapshot. */
void snap_link_set(uint32_t snap, const char *file);
void snap_save_link(SnapBuf *b);
int snap_load_link(SnapRd *r, int apply);
const char *snap_link_needed(void);

#endif /* VSLOP_CORE_VSLOP_SNAP_H */
