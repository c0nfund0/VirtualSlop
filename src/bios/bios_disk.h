/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * bios_disk.h - disk drives and BIOS disk services (INT 13h, El Torito).
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_BIOS_BIOS_DISK_H
#define VSLOP_BIOS_BIOS_DISK_H
#include "core/base.h"
#include "bios/regs.h"
#include "core/snap_fmt.h"
/* ------------------------------------------------------------------ disks */
typedef struct {
    HostFile h; uint64_t off, nsec; uint32_t ssz, cyl, heads, spt; int present, ro, type;
    struct Vdi *vdi;   /* a VirtualBox image (disk_vdi.h), or NULL for a raw one */
    struct Vhd *vhd;   /* a VHD on h (disk_vhd.h), or NULL */
    struct VhdxDisk *vhdx;   /* a VHDX on h (disk_vhdx_host.h), or NULL */
    char *path;        /* the file written (a VDI chain's top image), for messages and free space */
    uint64_t fs_at, fs_bytes;   /* -disk-reserve: when free space was last looked at, bytes written since */
    int serial;        /* the number in its serial (VSLOP-HD-0002...): 0 = 1, hd's; -drive's extras count on */
    /* a raw image's file, to know it again after its drive went away (disk_reopen()) */
    uint64_t fid[2], fsize; int fid_ok;
    int drive;         /* cd, tools_cd: the machine has this CD drive (it stays when its disc is taken out) */
    unsigned media_gen;   /* cd, tools_cd: +1 at each change of disc (cd_media_swap()); ATAPI's unit attention */
    int wt;            /* the guest turned the disk's write cache off (ATA SET FEATURES 82h): every write is
                        * flushed. Cleared when the controller attaches the disk at reset; not in snapshots */
    int unlocked_io;   /* device lock: a device thread is using this disk without the lock (the AHCI
                        * worker's flush, dev_ahci.c ahci_flush(); the virtio-blk and NVMe workers'
                        * requests); disk_reopen() waits for it */
    atom_t io_busy;    /* atomic: host calls on the image running now without the device lock (disk_io_*());
                        * a caller under the lock waits for 0 before it uses the image (disk_io_wait()) */
} Disk;
extern Disk hd, fd_user, fd, cd;
extern Disk tools_cd;
extern int g_ahci;
int ahci_has_disks(void);
/* -hd-bus ide|ahci|virtio|nvme: the controller -hda is on (dev_virtio_blk.h).
 * g_hd_bus -1 = the default: where -ahci/-ide/-bios put it (ahci_has_disks()).
 * The CD drives stay where ahci_has_disks() says. */
enum { HD_BUS_IDE, HD_BUS_AHCI, HD_BUS_VIRTIO, HD_BUS_NVME };   /* NVMe: -hda only (dev_nvme.h) */
extern int g_hd_bus;
int hd_bus(void);
extern const char *boot_order;
extern int et_valid, et_media, et_seg, et_cnt;
extern uint32_t et_rba;
int disk_open(Disk *d, const char *path, int rw, uint32_t ssz);
/* Set by the platform (NULL: not asked): a disk to be written that opened
 * read-only is asked about here; 1 = it is a frozen image of the disk
 * snapshots of the VM named in vm (its vm.cfg name, untrusted text), and
 * disk_open() refuses it at start instead of giving the guest write errors. */
extern int (*disk_snap_owner)(const char *path, char *vm, size_t vmn);
void hd_geom(Disk *d);
void fd_geom(Disk *d);
extern uint64_t disk_st_rd, disk_st_wr, disk_st_rd_b, disk_st_wr_b, disk_st_fail;
int disk_rw(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr);
/* A guest write a device can hold (src/disk/disk_guard.h): 1 = written, 0 =
 * failed (tell the guest), DISK_HOLD = the host drive could not take it and
 * -werror stop is on - the machine is pausing; keep the command as it is
 * (busy) and run it again from the retry function given to
 * disk_hold_register(). */
#define DISK_HOLD (-1)
int disk_write_hold(Disk *d, uint64_t lba, uint32_t cnt, const uint8_t *buf);
/* A guest read a device can hold (0.5): as disk_write_hold(), held only when
 * the drive holding the image went away (HOST_IO_GONE) - the machine pauses
 * until it is back; any other failed read is the guest's error as before. */
int disk_read_hold(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf);
/* After d's files are open or its chain changed: note which files they are
 * (host_file_id(), sizes), for disk_reopen(). */
void disk_note_ids(Disk *d);
/* The drive holding d went away and the machine is held: every file of d
 * that no longer answers is opened again by its path - only if it is the
 * same file (its id, a raw image's size, a VDI's UUID). 1 = all answer
 * now; 0 = not there yet (stay held, try later); -1 = another file is
 * there now (why says so; stay held). Lock held. */
int disk_reopen(Disk *d, char *why, size_t n);
/* TRIM: give sectors [lba, lba+cnt) back to the host where the image can
 * (raw: punched holes; VDI: whole blocks of the top image). Contents of the
 * range are undefined afterwards but read the same each time. 0 = range
 * outside the disk or the disk is read-only. */
int disk_discard(Disk *d, uint64_t lba, uint64_t cnt);
/* The image's written data to stable storage (the guest's FLUSH). 1 = done
 * (or nothing to do: read-only, an in-memory overlay); 0 = the host refused
 * (host_io_error() says why). */
int disk_flush(Disk *d);
/* 1 = d's file holds the disk's bytes as they are, from d->off (a raw image
 * or a fixed VHD; never a VHDX): a device may punch holes into d->h itself. */
int disk_flat(const Disk *d);
/* A guest request's host I/O on a device's own thread WITHOUT the device
 * lock (the virtio-blk and NVMe workers, docs/DISK_LOCKING.md). The same
 * calls, holds and counts as disk_write_hold()/disk_read_hold()/
 * disk_flush()/disk_discard(), split where the lock is needed:
 *   disk_io_may()   lock held, before: 1 = go; 0 = hold the request now
 *                   (DISK_HOLD's case: the machine is held, or the drive
 *                   is below -disk-reserve). wr: a write of `bytes`
 *   disk_io_out()   lock held once: marks d in use (io_busy, unlocked_io),
 *                   THEN lets go of the lock, so no one who takes it next
 *                   can miss the calls that follow
 *   disk_io_rw(), disk_io_flush(), disk_io_discard(), disk_io_zero()   NO lock (one
 *                   thread per disk at a time; or all of it under the
 *                   lock, without out/back): the image's host calls;
 *                   1 = done, 0 = failed with *err host_io_error()'s kind
 *   disk_io_back()  no lock: the marks off, the lock taken again
 *   disk_io_done()  lock held, after: the counters (`bytes` moved) and a
 *                   failure as disk_write_hold()/disk_read_hold() report
 *                   it: 1 = done, 0 = the guest's error, DISK_HOLD = hold
 *                   the request (the machine is pausing). kind DIO_*.
 * What runs unlocked touches only the image (its handles, a VDI's, VHD's
 * or VHDX's block map, log and chain, which no two open disks share):
 * disk_reopen() leaves a disk alone while the device
 * counts it in d->unlocked_io, and every caller under the lock waits for
 * d->io_busy to reach 0 first (disk_io_wait(): INT 13h on the same disk, disk_grow_live()). */
enum { DIO_READ, DIO_WRITE, DIO_FLUSH };
int disk_io_may(Disk *d, int wr, uint64_t bytes);
int disk_io_rw(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr, int *err);
int disk_io_flush(Disk *d, int *err);
int disk_io_discard(Disk *d, uint64_t lba, uint64_t cnt);
/* zeros in sectors [lba, lba + cnt): punched out of a raw image when unmap
 * (holes read as zeros), else written from `zeros` (zn bytes of them) */
int disk_io_zero(Disk *d, uint64_t lba, uint64_t cnt, int unmap, const uint8_t *zeros, uint32_t zn, int *err);
int disk_io_done(Disk *d, int kind, uint64_t bytes, int ok, int err);
void disk_io_out(Disk *d);
void disk_io_back(Disk *d);
void disk_io_finish(Disk *d); /* vslop ends (any thread, lock or not): a host write or flush under way runs to its end, at most 5 s */
void disk_io_wait(Disk *d);   /* until no disk_io_*() call runs on d (any thread; spins, then sleeps) */
extern int last13;
void fail(Regs *r, int code);
void okr(Regs *r);
void int13(Regs *r);
/* Changing the disc of a CD drive while the machine runs (0.5: control
 * port `cdrom`, the window's Devices > Insert disc / Insert Guest Tools
 * CD). Only cd and tools_cd: the drives made at start (cd->drive; cd is
 * there without -cdrom too unless -cd-drive off); none is added later.
 * cd_media_open(): the image at path, opened read-only as a raw 2048-byte
 * sector image (as -cdrom's, without VirtualBox images, whose reader
 * cannot be closed again) into *nd, no lock needed; 0 with why in err.
 * cd_media_swap(): the machine lock held: *nd (NULL: no disc) goes into
 * drive d and d's old disc comes back in *old (old->present 0: none) for
 * the caller to close with cd_media_close() after letting go of the lock;
 * the ATAPI drive reports the change (dev_ata.c). 0 = refused (d is no
 * CD drive, or holds a VirtualBox image). */
int cd_media_open(Disk *nd, const char *path, char *err, size_t errn);
int cd_media_swap(Disk *d, const Disk *nd, Disk *old);
void cd_media_close(Disk *old);
/* Where cd is. -cdrom's drive (and -drive's first CD) sits at AHCI port 1
 * or the IDE secondary master, as always. The empty drive -cd-drive on
 * (0.7, the default) gives a machine with no CD drive is cd as well, at
 * cd_auto_unit (disk/drives.h drives_cd_auto(): an AHCI port, or an IDE
 * unit = channel * 2 + slave); -1: there is none. cd_unit(): cd's AHCI
 * port (ahci 1) or IDE unit (0). */
extern int cd_auto_unit;
static inline int cd_unit(int ahci) { return cd_auto_unit >= 0 ? cd_auto_unit : ahci ? 1 : 2; }
/* A machine snapshot taken without that drive was loaded (dev_ata.c): the
 * machine goes on without it, as the snapshot's had none. Its disc, if
 * any, is closed. Lock held or the machine quiesced. */
void cd_auto_remove(void);
void snap_save_disks(SnapBuf *out);
int snap_load_disks(SnapRd *r, int apply);

#endif /* VSLOP_BIOS_BIOS_DISK_H */
