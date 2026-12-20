/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_copy.h - the files of `vslop clone NAME NEWNAME` (docs/USAGE.md
 * "vslop commands"): a VM's disks copied as they are now, into a new VM
 * folder made whole or not at all.
 *
 * ctl/vmlib.c plans the clone (which files, their new names, the new
 * vm.cfg); this does the file work, through the platform's host_* calls:
 *   1. a temporary folder next to the new one (".NEWNAME.clone"; a stale
 *      one, left by an interrupted clone, is emptied and removed first -
 *      only plain files, never a folder inside it);
 *   2. the space: the bytes the copies can take (below) plus
 *      DC_SPARE_BYTES must be free on the drive, else nothing is written;
 *   3. each job: DC_DISK copies a disk's current state - through the
 *      source's snapshots.cfg (disk_snap.h: its current image, the chain
 *      under it read as the VM reads it) - into one flat image with no
 *      snapshots: a ".vdi" name gets a new dynamic VDI (a new UUID: no
 *      clash with the source in VirtualBox's media registry), any other a
 *      raw file; blocks of zeros are not written (sparse). DC_FILE copies
 *      a small file (at most DC_FILE_MAX) byte for byte;
 *   4. vm.cfg written last, the temporary folder renamed to the new one
 *      (refused when that exists). A failure anywhere removes the
 *      temporary folder: there is either a whole new VM or none.
 *
 * Progress: "copying FILE: N%" lines on stdout, one per 5%, so the
 * manager can show them. Attackers: the source's snapshots.cfg and VDI
 * headers are files (as at a VM start: the same readers and confinement);
 * the plan's paths come from vm.cfg through vmlib.c.
 */
#ifndef VSLOP_DISK_DISK_COPY_H
#define VSLOP_DISK_DISK_COPY_H
#include <stddef.h>
#include <stdint.h>

enum { DC_DISK, DC_FILE };
#define DC_FILE_MAX    (64u << 20)
#define DC_SPARE_BYTES (256ull << 20)
#define DC_JOBS_MAX    16

typedef struct {
    const char *src;   /* an absolute path, as vm.cfg names it */
    const char *dst;   /* a file name in the new folder (no folder part) */
    int kind;          /* DC_DISK, DC_FILE */
} DcJob;

typedef struct {
    const char *src_dir;   /* the source VM's folder (its snapshots.cfg) */
    const char *tmp_dir;   /* made, filled, renamed to dst_dir */
    const char *dst_dir;   /* must not exist */
    const DcJob *job;
    int njob;
    const char *cfg;       /* the new vm.cfg */
    size_t ncfg;
    int quiet;             /* no progress lines */
} DcPlan;

/* 1 = the new folder is there, whole; 0 = nothing was made, err says why. */
int dcopy_clone(const DcPlan *p, char *err, size_t errn);

#endif /* VSLOP_DISK_DISK_COPY_H */
