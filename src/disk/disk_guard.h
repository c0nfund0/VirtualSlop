/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_guard.h - what vslop does when the host drive cannot take the
 * guest's disk writes.
 *
 *   -werror stop|report   stop (default): a guest write the host refuses
 *                         (drive full, quota, any write error) is held and
 *                         the whole machine pauses with a message; the
 *                         write is tried again when the machine resumes
 *                         (by itself every few seconds, or at once on the
 *                         control port's `resume`), and only then does the
 *                         guest see its command finish. Like QEMU's
 *                         werror=enospc/stop. report: the guest gets a disk
 *                         error, as before (most file systems then need a
 *                         check: why stop is the default).
 *   -disk-reserve MB      before writing to a writable image, look (at most
 *                         every 2 s or 64 MB) at the free space on the drive
 *                         holding it; below MB (default 2048; 0 = off) pause
 *                         the same way, and resume by itself once there is
 *                         MB free again.
 *
 * A drive that goes away (pulled, powered off, a share disconnected:
 * HOST_IO_GONE) holds reads too (disk_read_hold(), 0.5): the machine
 * pauses with "the drive holding X is not answering", and each retry first
 * opens the disk's files again by their paths (disk_reopen(): only the
 * same files), so plugging the drive back in lets the machine go on as if
 * nothing happened. Why: the owner's drive with the VM, vslop and the
 * manager on it was pulled by accident (2026-12-23); the VM died.
 *
 * Why: the owner's host drive filled up, vslop handed the guest write
 * errors in the middle of its writes and the guest's file system needed a
 * repair (2026-12-18).
 *
 * Who holds what: ATA PIO and bus-master DMA (dev_ata.c) and AHCI, NCQ
 * included (dev_ahci.c) hold a failed write - the command stays busy - and
 * register a retry function. Writes that cannot wait - the BIOS's INT 13h
 * (floppies, DOS), which runs inside one BIOS call - get the error as
 * before, with a message on the console. The UEFI variable
 * store, the TPM state and snapshot files say so on the console and are
 * retried or refused on their own (dev_fw.c, dev_tpm.c, vslop_snap.c).
 *
 * The pause is the control port's (src/ctl/control.c): ctl_held() counts
 * disk_hold, so every CPU parks at its stopping point; CPU 0 calls
 * disk_guard_park() there, which retries. `stat` and the Windows title
 * show disk_guard_msg().
 *
 * All state is under the device lock except disk_hold and disk_hold_gen,
 * which any thread may read.
 */
#ifndef VSLOP_DISK_DISK_GUARD_H
#define VSLOP_DISK_DISK_GUARD_H
#include "core/base.h"
#include "bios/bios_disk.h"

enum { DG_RUN, DG_FULL, DG_ERROR, DG_SPACE, DG_GONE };   /* disk_hold: running, or why held */
extern int g_werror_stop;                /* -werror: 1 stop (default), 0 report */
extern uint64_t g_disk_reserve;          /* -disk-reserve, bytes; 0 = off */
extern volatile int disk_hold;           /* DG_*; written under the lock, read anywhere */
extern volatile unsigned disk_hold_gen;  /* changes whenever the message does */

/* Option parsing for both platform files. 1 = taken (and *i moved past its
 * value), 0 = not one of these; dies on a bad value. */
int disk_guard_option(int argc, char **argv, int *i);
/* After the disks are open: a note when a writable image's drive is
 * already below the reserve. */
void disk_guard_start(void);
/* The current message ("host disk full writing X: ..."), 0 = not held. */
int disk_guard_msg(char *out, size_t n);
/* A device's retry function: run when the machine resumes, lock held. */
void disk_hold_register(void (*retry)(void));

/* bios_disk.c's side. Before a holdable write of `bytes` to d: 0 = do not
 * write, hold (the machine is held already, or the drive is below the
 * reserve: then this starts the hold). */
int disk_guard_may_write(Disk *d, uint64_t bytes);
/* Before a holdable read: 0 = hold it (the machine is held because a drive
 * went away; nothing is read until it is back). */
int disk_guard_may_read(void);
/* The host refused a write to d (host_io_error() kind k). can_hold: the
 * caller can hold the command. 1 = hold it now (-werror stop, the machine
 * is pausing); 0 = the guest gets the error (said on the console). Also for
 * a read that failed with HOST_IO_GONE (disk_read_hold()). */
int disk_guard_failed(Disk *d, int k, int can_hold);

/* CPU 0, lock held, parked (ctl_cpu0_point()): retry when due. */
void disk_guard_park(void);
/* The control port's resume: retry at once, below the reserve too. */
void disk_guard_resume(void);

/* vslop -compact IMAGE: give an image's unused space back to the host (raw:
 * zero runs punched out; VDI: vdi_compact()). Dies on failure. */
int disk_compact(const char *path);

#endif /* VSLOP_DISK_DISK_GUARD_H */
