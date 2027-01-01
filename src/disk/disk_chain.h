/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_chain.h - VHD and VHDX disks on the disk layer, with their parents:
 * a differencing VHD (type 4) or VHDX (has a parent locator) is the top of
 * a chain whose lower images it names by path. This finds, confines,
 * opens and checks those parents; the formats themselves are disk_vhd.c
 * and disk_vhdx.c. The Disk glue (vhd_attach(), vhdx_attach() and their
 * rw, rebind, detach) lives here too.
 *
 * Every parent path is untrusted input (the file may come from anywhere;
 * SECURITY.md "VHD and VHDX chains"). A parent is used only when:
 *  - it is found from the child's own locators: the relative one (W2ru,
 *    relative_path) taken relative to the child's folder, else the last
 *    part of the absolute one (W2ku, absolute_win32_path) as a name in the
 *    child's folder. No absolute path, drive, stream or device path (':'),
 *    UNC path, DOS device name (CON, NUL, COM1 ...), or name ending in a
 *    dot or space is followed; ".." only as far as the VM folder;
 *  - it is inside the VM folder - the child's folder, or the one above it
 *    when the child is in a "Snapshots" folder - or is exactly a disk the
 *    user named (dsnap_trusted(): vm.cfg's disks; a linked clone's base);
 *  - no link or reparse point is on its way inside that folder (where the
 *    platform tells real paths: dsnap_host->canon);
 *  - it is of the child's format and size, opened read-only, and its
 *    identity is what the child recorded, before anything of it is read:
 *    a VHD's unique id is the child's parent id, a VHDX's DataWriteGuid
 *    the child's parent_linkage (or parent_linkage2);
 *  - the chain is at most VXC_MAX_DEPTH files, and no file twice (the
 *    host's file ids): a loop is refused.
 * Parents are never written. An image a VM folder's snapshots.cfg lists
 * as frozen is opened read-only even for writing (the start then refuses
 * it, as for a raw base: disk_snap_owner).
 *
 * The snapshot operations (disk_snap_ops.c) use the rest: a new child
 * (vxc_create_diff()), a child pointed at another parent (vxc_relink()),
 * a child merged into its parent (vxc_merge(), the order of vdi_merge():
 * every block the child holds is written into the parent through the
 * parent's own crash-safe write, the child shadowing each one until the
 * commit; a VHDX parent keeps its DataWriteGuid, so the child and its
 * siblings' links stay valid at every step), and the live switches.
 */
#ifndef VSLOP_DISK_DISK_CHAIN_H
#define VSLOP_DISK_DISK_CHAIN_H
#include "core/base.h"
#include "bios/bios_disk.h"

#define VXC_VHD  1
#define VXC_VHDX 2
#define VXC_MAX_DEPTH 60   /* files in one chain (DSNAP_MAX_DEPTH) */

/* The format of the file by its bytes: 0 (neither), VXC_VHD, VXC_VHDX. */
int vxc_kind_file(HostFile f);
/* The identity of the open VHD or VHDX f, as a child records it and
 * snapshots.cfg lists it: uuid (a VHD's unique id, a VHDX's page 83 id),
 * link (what a child made now records: a VHD's unique id, a VHDX's
 * DataWriteGuid), the virtual size. 1 = ok. */
int vxc_ids(HostFile f, uint8_t uuid[16], uint8_t link[16], uint64_t *size, char *err, size_t errn);
/* f is a differencing VHD or VHDX whose identity (vxc_ids()) is uuid */
int vxc_is_diff(HostFile f, const uint8_t uuid[16]);
/* A new differencing image at path (must not exist; written whole by
 * host_save_file()) of the parent's format, on the parent open as parent
 * at parent_path, with uuid its identity. Its locator holds the parent's
 * path relative to path's folder (and the absolute one when it is a
 * Windows path). 1 = ok. */
int vxc_create_diff(const char *path, HostFile parent, const char *parent_path, const uint8_t uuid[16], char *err, size_t errn);
/* The differencing image child (at child_path) names parent (at
 * parent_path): when its link or paths are not that's, it is pointed
 * there (*changed = 1), crash-safe (disk_vhd.h, disk_vhdx.h); child must
 * then be open for writing. check: only *changed is said (nothing is
 * written; child may be read-only). 1 = ok. */
int vxc_relink(HostFile child, const char *child_path, HostFile parent, const char *parent_path, int check, int *changed,
               char *err, size_t errn);
/* The VHD or VHDX f holds data of its own (a block written, or zeros it
 * records): 1; 0 none (it reads all its parent's); -1 not readable. */
int vxc_written(HostFile f);
/* Bytes the parent's file may grow by when child is merged into it. */
int vxc_merge_need(HostFile child, HostFile parent, uint64_t *bytes, char *err, size_t errn);
/* Merge the differencing image child into parent (open for writing at
 * parent_path; its own parents, if any, are found from it). 1 = done and
 * flushed; on 0 nothing anyone reads has changed (merging again finishes). */
int vxc_merge(HostFile child, HostFile parent, const char *parent_path, char *err, size_t errn);

/* Live snapshots (the machine paused, d flushed): vxc_push(): d's next
 * writes go to the new child at path (made on d's current top), the old
 * top staying open as its read-only parent. vxc_switch(): d runs on the
 * chain whose top is path (opened, its parents found and checked) and the
 * old chain is closed; refused (0, err) with d as it was. */
int vxc_push(Disk *d, const char *path, char *err, size_t errn);
int vxc_switch(Disk *d, const char *path, char *err, size_t errn);
/* d (a VHD or VHDX disk): its top's identity (vxc_ids()'s uuid); the open
 * handle of the file of its chain whose identity is uuid. 1 = found. */
int vxc_disk_uuid(const Disk *d, uint8_t uuid[16]);
int vxc_disk_handle(const Disk *d, const uint8_t uuid[16], HostFile *h);

/* A disk made bytes large (disk_vhd.h, disk_vhdx.h "Growing": how, and why
 * a stop at any point leaves it whole). vxc_grow_file(): the image open for
 * writing as f, not in use (vslop -resize). vxc_grow(): the VHD or VHDX a
 * running machine has open as d, no request in flight; a fixed-size one is
 * refused (disk_grow.h says why). 1 = done and flushed, *was (may be NULL)
 * its size before; 0 = refused or failed, err says why, the disk as it was. */
int vxc_grow_file(HostFile f, uint64_t bytes, uint64_t *was, char *err, size_t errn);
int vxc_grow(Disk *d, uint64_t bytes, char *err, size_t errn);
/* f is a differencing image made on the VHD or VHDX that link (vxc_ids())
 * identifies */
int vxc_child_of(HostFile f, const uint8_t link[16]);

/* The files of the chain whose top is top (top first), found and checked
 * as a start finds them, then closed: for the HCS engine, which gives
 * the VM access to each (src/host/hcs_win.c). paths[i] malloc'ed. n, or -1
 * (err). */
int vxc_chain_paths(const char *top, char **paths, int max, char *err, size_t errn);

#endif /* VSLOP_DISK_DISK_CHAIN_H */
