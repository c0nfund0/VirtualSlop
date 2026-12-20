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
    char *path;        /* the file written (a VDI chain's top image), for messages and free space */
    uint64_t fs_at, fs_bytes;   /* -disk-reserve: when free space was last looked at, bytes written since */
    int serial;        /* the number in its serial (VSLOP-HD-0002...): 0 = 1, hd's; -drive's extras count on */
} Disk;
extern Disk hd, fd_user, fd, cd;
extern Disk tools_cd;
extern int g_ahci;
int ahci_has_disks(void);
/* -hd-bus ide|ahci|virtio: the controller -hda is on (dev_virtio_blk.h).
 * g_hd_bus -1 = the default: where -ahci/-ide/-bios put it (ahci_has_disks()).
 * The CD drives stay where ahci_has_disks() says. */
enum { HD_BUS_IDE, HD_BUS_AHCI, HD_BUS_VIRTIO };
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
/* TRIM: give sectors [lba, lba+cnt) back to the host where the image can
 * (raw: punched holes; VDI: whole blocks of the top image). Contents of the
 * range are undefined afterwards but read the same each time. 0 = range
 * outside the disk or the disk is read-only. */
int disk_discard(Disk *d, uint64_t lba, uint64_t cnt);
/* The image's written data to stable storage (the guest's FLUSH). 1 = done
 * (or nothing to do: read-only, an in-memory overlay); 0 = the host refused
 * (host_io_error() says why). */
int disk_flush(Disk *d);
extern int last13;
void fail(Regs *r, int code);
void okr(Regs *r);
void int13(Regs *r);
void snap_save_disks(SnapBuf *out);
int snap_load_disks(SnapRd *r, int apply);

#endif /* VSLOP_BIOS_BIOS_DISK_H */
