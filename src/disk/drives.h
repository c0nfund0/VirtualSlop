/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * drives.h - "-drive FILE[,bus=ide|ahci|virtio|nvme][,media=disk|cdrom][,ro]":
 * more than one hard disk or CD, each on the controller it names.
 *
 * The classic options stay what they were: -hda is the hard disk (`hd`,
 * on -hd-bus), -cdrom the CD (`cd`), -guest-tools the second CD. A
 * -drive fills those first, in order: the first media=disk drive becomes
 * `hd` when there is no -hda (its bus= then sets -hd-bus), the first
 * media=cdrom drive becomes `cd` when there is no -cdrom and its bus= is
 * where `cd` goes anyway (AHCI with -ahci/-bios, else IDE). So
 * "-drive win.img" is "-hda win.img", and BIOS boot, snapshots and the
 * window title see it as before. Every other drive is an extra drive:
 *
 *   bus=ahci   the first free AHCI port (0-5; `hd`, `cd` and the tools CD
 *              keep ports 0, 1, 2 when they are on AHCI; -cd-drive's empty
 *              drive takes the highest port left)
 *   bus=ide    the first free IDE position: primary master, primary slave,
 *              secondary master, secondary slave
 *   bus=virtio a virtio-blk device of its own, PCI 00:12.0, 00:13.0, 00:14.0
 *              (disks only)
 *   bus=nvme   the first disk only (`hd`, -hd-bus nvme): the NVMe
 *              controller has one namespace
 *
 * The default bus: a disk goes where `hd` goes (hd_bus(); AHCI when `hd`
 * is on NVMe), a CD where `cd` goes. At most DRIVE_MAX drives; a bus with no room left is an
 * error at start-up, not a silent drop.
 *
 * Extra drives are for the firmware (OVMF) and the OS; the built-in BIOS's
 * INT 13h still has only `hd` (80h) and `cd`. Machine snapshots hold
 * where each extra drive is and its size (section DRV0; a load refuses
 * other drives), their controllers' state in the controllers' sections;
 * their writes go to the image at once, as `hd`'s do. -disk-reserve and
 * "disk full" hold every writable drive the same way (disk_guard.h).
 */
#ifndef VSLOP_DISK_DRIVES_H
#define VSLOP_DISK_DRIVES_H
#include "core/base.h"
#include "bios/bios_disk.h"
#include "core/snap_fmt.h"

#define DRIVE_MAX        8
#define DRIVE_VIRTIO_MAX 3          /* extra virtio-blk devices (PCI 00:12.0-00:14.0) */
#define DRIVE_VBLK_SLOT0 0x12

typedef struct {
    const char *file;               /* as given (no options) */
    int bus;                        /* HD_BUS_*, -1 = the default */
    int cdrom, ro;
    /* where drives_open() put it */
    Disk *disk;                     /* &hd, &cd, or an extra */
    int extra;                      /* not hd/cd: unit is its place on `bus` */
    int unit;                       /* AHCI port, IDE 0-3 (channel * 2 + slave), virtio index */
} DriveCfg;
extern DriveCfg g_drives[DRIVE_MAX];
extern int g_ndrives;

/* the option's value (no "-drive"): 1 = ok, else err */
int drive_parse(const char *v, char *err, size_t errn);
/* opts_machine[]'s hook for -drive */
int drive_option(int argc, char **argv, int *i);
#define DRIVE_USAGE \
    "  -drive FILE[,bus=ide|ahci|virtio|nvme][,media=disk|cdrom][,ro]  one more disk\n" \
    "            or CD; bus=nvme only for the first disk\n" \
    "            (up to 8): the first disk is -hda, the first CD -cdrom if not given;\n" \
    "            the rest go to free AHCI ports, IDE positions or virtio-blk devices of\n" \
    "            their own (UEFI and the OS see them; the built-in BIOS only the first)\n"

/* Open the drives (dies on an error) and place the extras; after -hda,
 * -cdrom and -guest-tools are open (machine_open_disks()). */
void drives_open(void);
/* -cd-drive [on|off] (0.7, vm.cfg "cd-drive"): on (the default), a machine
 * with no CD drive (no -cdrom, no media=cdrom -drive, no -guest-tools)
 * gets an empty one, so a disc can go in while it runs (control port
 * `cdrom insert`, the window's Devices menu). It boots from nothing, so
 * the boot order stays as it was. drives_cd_auto() places it
 * (bios_disk.h cd_auto_unit), after drives_open(); a machine snapshot
 * taken without it loads and takes it away again (dev_ata.c). */
extern int g_cd_drive;
int cd_drive_option(int argc, char **argv, int *i);
void drives_cd_auto(void);
/* The extra drive at AHCI port / IDE unit `unit` (bus HD_BUS_AHCI or
 * HD_BUS_IDE), or NULL; *atapi = 1 for a CD. */
Disk *drive_at(int bus, int unit, int *atapi);
/* The k-th extra virtio-blk drive (0..DRIVE_VIRTIO_MAX-1) or NULL */
Disk *drive_virtio(int k);
/* how many extra drives */
int drives_extra(void);
/* machine snapshots (src/core/vslop_snap_dev.c): section DRV0 */
void snap_save_drives(SnapBuf *out);
int snap_load_drives(SnapRd *r, int apply);
const char *snap_drives_needed(void);
/* every open, writable disk: hd, then the extras (k from 0; NULL at the end) */
Disk *drive_writable(int k);

/* ---- disks attached while the machine runs (0.6: control port `disk
 * attach|detach`, the window's Devices menu; ctl/control.c drives the
 * device side, dev_ahci.h ahci_hotplug()). Only raw, VHD and VHDX images, on AHCI: a
 * hot-added disk is an extra drive like -drive's, at the first free AHCI
 * port, and stays one across a machine reset; at the next start vm.cfg's
 * disk line brings it back.
 *
 * drive_hot_open(): no lock needed; the file at path opened for writing
 * as a raw image, a VHD or a VHDX into *nd (a VirtualBox image, an empty file, one opened
 * only read-only or a file already in use by this machine is refused).
 * drive_hot_add(): lock held; *nd becomes the extra drive at the first
 * free AHCI port, returned (-1: none left, or DRIVE_MAX drives; why).
 * drive_hot_remove(): lock held; the extra AHCI disk at port goes out of
 * the list, its Disk comes back in *old for the caller to flush and close
 * with drive_hot_close() after the device let go of it (0 = no extra disk
 * there: hd and CDs are not removed). */
int drive_hot_open(Disk *nd, const char *path, char *why, size_t n);
int drive_hot_add(const Disk *nd, const char *file, char *why, size_t n);
int drive_hot_remove(int port, Disk *old);
void drive_hot_close(Disk *old);
/* attached or detached since start: the VM's disks are not vm.cfg's, so
 * live disk snapshots and save state refuse (ctl/control.c) */
int drives_hot_changed(void);
/* The extra drive at AHCI port (NULL: none): its file as given */
const char *drive_file_at(int bus, int unit);

#endif /* VSLOP_DISK_DRIVES_H */
