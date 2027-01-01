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
 *      clash with the source in VirtualBox's media registry), a ".vhd" a
 *      new dynamic VHD (a new unique id; disk/vhd_write.h), a ".vhdx" a new
 *      dynamic VHDX (new GUIDs; disk/disk_vhdx.h), any other a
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

enum { DC_DISK, DC_FILE, DC_LINK };
#define DC_FILE_MAX    (64u << 20)
#define DC_SPARE_BYTES (256ull << 20)
#define DC_JOBS_MAX    16

typedef struct {
    const char *src;   /* an absolute path, as vm.cfg names it */
    const char *dst;   /* a file name in the new folder (no folder part) */
    int kind;          /* DC_DISK, DC_FILE, DC_LINK (src: the source snapshot's image, from dcopy_linked_image()) */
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
    const char *linked;    /* --linked SNAPSHOT: its name (DC_LINK jobs); NULL for a full copy */
    const char *dst_name;  /* the new folder's name (the source's record of its linked clones) */
} DcPlan;

/* 1 = the new folder is there, whole; 0 = nothing was made, err says why. */
int dcopy_clone(const DcPlan *p, char *err, size_t errn);

/* Linked clone (0.4): the clone's disks are new differencing images in
 * its Snapshots folder on the source snapshot's images, which the clone's
 * vm.cfg names by absolute path; its snapshots.cfg has one snapshot, the
 * source's (marked "linked": never deleted or merged into), and the
 * source's DSNAP_LINKS records the clone (disk_snap.h), so the source
 * keeps those images. dcopy_linked_image(): the absolute path of the
 * image snapshot snap of the VM in src_dir froze for the disk vm.cfg
 * names as disk (absolute); 1 = out has it, else err says why. */
int dcopy_linked_image(const char *src_dir, const char *snap, const char *disk, char *out, size_t n, char *err, size_t errn);

/* The parts vslop import (disk/ova.h) shares with the clone:
 *   - progress: "VERB NAME: N%" on stdout, one line per 5% of total
 *     (verb NULL: "copying"; quiet: none);
 *   - dcopy_write_image(): a disk of size bytes read through rd (whole
 *     1 MB pieces, the last one shorter) written as dst: a ".vdi" name a
 *     new dynamic VDI, a ".vhd" a new dynamic VHD, a ".vhdx" a new
 *     dynamic VHDX, any other a raw
 *     file; blocks of zeros not written. rd returns 1 (buf filled), 2 (the piece is all zeros, buf not
 *     filled: a hole the source knows of, so a sparse image's empty
 *     terabytes are not scanned) or 0 (err says why);
 *   - dcopy_rm_tmp(): a temporary folder and the plain files in it
 *     removed (1 = gone). */
typedef struct { uint64_t done, total; int pct; int quiet; const char *name; const char *verb; } DcProg;
void dcopy_progress(DcProg *pg, uint64_t n);
typedef int (*DcRead)(void *ctx, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn);
int dcopy_write_image(DcRead rd, void *ctx, uint64_t size, const char *dst, DcProg *pg, char *err, size_t errn);
int dcopy_rm_tmp(const char *tmp);

/* vslop export (disk/ova_export.h): a VM's disk read as the VM sees it now.
 * dcopy_src_open(): the disk vm.cfg names as disk (absolute) of the VM in
 * src_dir - through its snapshots.cfg, the current image and the chain
 * under it (as a clone reads it); a raw image, a VDI, a .vbox; a ".vmdk"
 * name through disk/img_read.h (monolithicSparse or streamOptimized: one
 * file; a descriptor with extent files is refused). Opened read-only, so a
 * running VM's disk is refused ("in use"). One open at a time (the VDI
 * layer's handles are released at close). NULL = err says why.
 * dcopy_src_read() is a DcRead (2: a hole the VMDK knows of). */
typedef struct DcSrc DcSrc;
DcSrc *dcopy_src_open(const char *src_dir, const char *disk, char *err, size_t errn);
uint64_t dcopy_src_size(const DcSrc *s);       /* bytes, a multiple of 512 */
const char *dcopy_src_image(const DcSrc *s);   /* the file read first (the current image) */
int dcopy_src_vdi(const DcSrc *s);             /* 1 = a VDI (or .vbox), 2 = a VDI with a snapshot chain */
int dcopy_src_read(void *ctx, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn);
void dcopy_src_close(DcSrc *s);

#endif /* VSLOP_DISK_DISK_COPY_H */
