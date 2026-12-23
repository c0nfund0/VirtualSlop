/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_vdi.h - VirtualBox disk images (.vdi), read and written in place,
 * including VMs with snapshots (chains of differencing images).
 *
 * Included by vslop_core.h; disk_open() calls vdi_open() first, and
 * disk_rw() comes here for a VDI, so a VirtualBox VM's disk boots without
 * converting it.
 *
 * Header (VDI 1.1, little-endian; offsets from the start of the file):
 *   000h  64 bytes  text ("<<< Oracle VM VirtualBox Disk Image >>>\n")
 *   040h  u32  signature BEDA107Fh        044h  u32  version (1.1 = 00010001h)
 *   048h  u32  header size, counted from 048h (180h, or 190h with LCHS geometry)
 *   04Ch  u32  image type: 1 dynamic, 2 fixed, 4 differencing (a snapshot)
 *   050h  u32  flags     054h  256 bytes comment
 *   154h  u32  block map offset            158h  u32  data offset
 *   15Ch  16 bytes legacy geometry         16Ch  u32  unused
 *   170h  u64  disk size in bytes          178h  u32  block size (normally 1 MB)
 *   17Ch  u32  extra bytes before each block's data
 *   180h  u32  blocks in the disk          184h  u32  blocks allocated in this file
 *   188h  uuid this image                  198h  uuid last modification
 *   1A8h  uuid parent image (differencing images)
 *   1B8h  uuid parent's last modification when this image was made
 * The block map has one u32 per block of the virtual disk: its index in the
 * data area (data at offset + index * (block size + extra) + extra), or
 * FFFFFFFFh (not in this file) or FFFFFFFEh (all zeros). A UUID is
 * VirtualBox's RTUUID as stored on x86: the first three fields little-endian
 * ("{01020304-0506-0708-...}" is stored 04 03 02 01 06 05 08 07 ...).
 *
 * Snapshots: when VirtualBox takes a snapshot it freezes the VM's disk image
 * and puts a new differencing image on top (in the VM's Snapshots folder);
 * the VM then writes only to the newest one. A block that is FFFFFFFFh in an
 * image is read from its parent, and so on down to the base image (dynamic
 * or fixed), where it reads as zeros; FFFFFFFEh reads as zeros and does not
 * look further. Rules kept here:
 *  - Only the top image of a chain is ever opened for writing. A first write
 *    to a block it does not have copies the block's current contents up the
 *    chain into a new block of the top image (copy on write), then writes.
 *  - Parents are opened read-only and never modified. Each parent must be
 *    the image the child was made from: its UUID is the child's parent UUID
 *    and its modification UUID is the one the child recorded (else it has
 *    been changed since, and the snapshot's data no longer fits it).
 *  - An image that has children (snapshots on top of it, found in the VM's
 *    .vbox file or by a differencing image in the nearby folders naming it as
 *    parent) is never written: writing it would change what every snapshot
 *    above it contains. The guest then gets an in-memory overlay: its writes
 *    are kept in RAM and lost when vslop exits; vslop says so.
 * Parents are found through the VM's .vbox file (given as -hda, or found in
 * the image's folder or the one above), else by reading the headers of the
 * .vdi files in the image's folder, its Snapshots subfolder and the folder
 * above. See disk_vbox.h for the .vbox file.
 *
 * Crash safety: a new block is written whole into a slot no block uses,
 * then (if it was appended) the header's allocated count is raised, then
 * the block map points at it. A failure or crash at any step leaves an
 * image whose map points only at written data: at worst a slot nobody
 * uses, which the next new block (or -compact) takes. Freed slots (TRIM)
 * are unmapped first and punched out afterwards. vslop does not flush
 * between the steps (nor does VirtualBox): the order holds for a crash of
 * vslop, not for a power failure of the host.
 *
 * vslop's own snapshots (disk_snap.h): a chain may end in a raw image (a
 * "raw level": no header, the file is the disk), named with its UUID in the
 * VM's snapshots.cfg, which also names a base disk of vm.cfg's outside the
 * folders searched above. An image that snapshots.cfg lists as frozen (part
 * of a snapshot, not the VM's current state) is never written either:
 * opened for writing directly it gets the in-memory overlay too.
 *
 * Where files found near an image may lead (SECURITY.md AUD-02, AUD-03):
 * snapshots.cfg and a .vbox found near the image only into their own
 * folder (or, for snapshots.cfg, to a disk vm.cfg names: disk_snap.h); a
 * .vbox given as the disk names parents anywhere, but the image written
 * must be in its folder or in VirtualBox.xml (the user's own registry).
 *
 * Every header value, offset, block map entry and size comes from an
 * untrusted file and is checked before use (SECURITY.md SEC-012).
 */
#ifndef VSLOP_DISK_DISK_VDI_H
#define VSLOP_DISK_DISK_VDI_H
#include "core/base.h"
#include "bios/bios_disk.h"
#include "disk/disk_snap.h"   /* DsImage */

#ifndef MAYBE_UNUSED   /* test harnesses include this file without vslop_core.h */
#define MAYBE_UNUSED __attribute__((unused))
#endif

#define VDI_FREE 0xFFFFFFFFu   /* block map: not in this image (the parent's data) */
#define VDI_ZERO 0xFFFFFFFEu   /* block map: zeros */

/* The format is little-endian, header fields and block-map entries alike
 * (AUD-25): every write of one goes through these, whatever the host's
 * byte order. */
MAYBE_UNUSED static inline uint32_t vdi_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
MAYBE_UNUSED static inline void vdi_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
/* One 32-bit field of the file (a header field, a map entry). 1 = written. */
MAYBE_UNUSED static inline int vdi_pwrite32(HostFile f, uint64_t off, uint32_t v)
{
    uint8_t b[4];
    vdi_put32(b, v);
    return host_pwrite(f, off, b, 4);
}
/* A block map between the file's order and the host's, in place (the same
 * swap both ways; nothing changes on a little-endian host). */
MAYBE_UNUSED static inline void vdi_map_swap(uint32_t *m, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        uint8_t b[4];
        memcpy(b, &m[i], 4);
        m[i] = vdi_get32(b);
    }
}

/* A checked VDI header (vdi_header()). */
typedef struct {
    uint32_t type, hdr, bsize, extra, nblocks, nalloc, off_map, off_data;
    uint64_t size;
    uint8_t uuid[16], modify[16], link[16], pmodify[16];   /* zero when the header has none */
} VdiHdr;
/* Read and check the header of an open file: 0 = no VDI signature; else 1,
 * with *err NULL when the image is usable, or saying why not. */
int vdi_header(HostFile f, VdiHdr *o, const char **err);

typedef struct Vdi {
    struct Vdi *parent;    /* next older image of the chain; NULL at the base */
    struct Vdi *all_next;  /* every Vdi made, for vdi_release_all() */
    HostFile h;
    int has_h, ro;
    int raw;               /* a raw image at the bottom of a vslop snapshot chain: no map, the file is the disk */
    char *path;
    uint32_t *map;         /* block map, as in the file (file levels) */
    uint32_t *freel;       /* writable file level: data slots below nalloc no block uses (TRIM, a failed write) */
    uint32_t nfree;
    uint8_t **mem;         /* the in-memory overlay level: one buffer per written block */
    uint64_t size, mem_used;
    uint32_t type, nblocks, nalloc, bsize, extra, off_map, off_data;
    uint8_t uuid[16], modify[16], link[16], pmodify[16];
    uint64_t fid[2], fsize; int fid_ok;   /* which file h is (disk_note_ids()); fsize: a raw base's size */
} Vdi;
/* disk_reopen()'s part for one image of a chain: see bios_disk.h. */
void vdi_note_ids(Vdi *top);
int disk_file_readable(HostFile h);
int vdi_reopen(Vdi *v, char *why, size_t n);
extern const char *vdi_snapshot;
extern int vdi_snapshot_used;
void vdi_release_all(void);
int vdi_open(Disk *d, const char *path, int rw);
int vdi_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr);
/* TRIM of bytes [off, off+n): every whole block of the top image in the
 * range stops using its data (FFFFFFFFh in a base image, FFFFFFFEh - zeros,
 * not the parent's data - in a differencing one), the slot is punched out
 * of the file and reused by the next new block. Partial blocks, parents
 * and the in-memory overlay are left alone. 1 = ok. */
int vdi_discard(Disk *d, uint64_t off, uint64_t n);
/* vslop -compact IMAGE.vdi: see disk_vdi.c. 1 = done (or nothing to do). */
int vdi_compact(const char *path);

/* Live snapshots (0.3; the machine paused, no disk request in flight, the
 * disk flushed by the caller). Both refuse - 0, err says why - with d
 * running on exactly as before, or switch it completely.
 * vdi_push(): d's next writes go to the differencing image at path, made
 * (vdi_create_diff()) on d's current top - a VDI file level, or a whole
 * raw file, which then needs raw_uuid, the UUID snapshots.cfg gives it.
 * The old top stays open as its read-only parent; nothing is re-read.
 * vdi_switch(): d runs on the chain paths[0] (the new top, a differencing
 * image opened for writing) .. paths[n-1] (its base), ims[i] the image
 * snapshots.cfg lists for paths[i] (its UUID; a raw base's recorded size
 * and modification time). Each level is checked against the next as
 * vdi_open() checks a chain. The lowest levels the running chain has
 * already stay open as they are; the rest of the old chain is closed. */
int vdi_push(Disk *d, const char *path, const uint8_t raw_uuid[16], char *err, size_t errn);
int vdi_switch(Disk *d, const char *const *paths, const DsImage *const *ims, int n, char *err, size_t errn);

#endif /* VSLOP_DISK_DISK_VDI_H */
