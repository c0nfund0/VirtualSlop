/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_grow.c - see disk_grow.h. */
#include "disk/disk_grow.h"
#include "disk/disk_chain.h"
#include "disk/disk_guard.h"
#include "disk/disk_resize.h"
#include "disk/disk_vdi.h"

static int dg_no(char *err, size_t errn, const char *why)
{
    snprintf(err, errn, "%s", why);
    return 0;
}

static int dg_raw(Disk *d, uint64_t bytes, char *err, size_t errn)
{
    if (d->off) return dg_no(err, errn, "the disk is only a part of its file");
    if (!disk_resize_free(d->path, 0, NULL, err, errn)) return 0;
    uint64_t old = host_size(d->h), end = d->nsec * 512;
    if (old >= end + 512) {   /* longer than the disk: an earlier try failed and could not be taken back */
        if (!host_truncate(d->h, end)) return dg_no(err, errn, "the drive holding it refused the change");
        d->fsize = old = end;
    }
    host_punch(d->h, old, bytes - old);   /* sparse before it is longer (Windows): no space is taken for a moment */
    host_io_error();
    int ok = host_truncate(d->h, bytes);
    int sparse = ok && host_punch(d->h, old, bytes - old);   /* nothing there yet: only whether the drive can */
    if (sparse && host_flush(d->h)) {
        d->fsize = bytes;
        return 1;
    }
    int full = host_io_error() == HOST_IO_FULL;
    if (!host_truncate(d->h, old)) host_io_error();
    d->fsize = host_size(d->h);   /* disk_reopen() knows the file by its size */
    return dg_no(err, errn, ok && !sparse ? "the drive holding it has no sparse files: power the VM off and use vslop -resize"
                          : full ? "the drive holding it is full" : "the drive holding it refused the larger size");
}

/* The slots of v's file no block uses, for the next new blocks (disk_vdi.h);
 * used: room for v->nalloc bytes, zeroed. */
static void dg_vdi_free(Vdi *v, uint8_t *used)
{
    for (uint32_t i = 0; i < v->nblocks; i++) if (v->map[i] < VDI_ZERO) used[v->map[i]] = 1;
    v->nfree = 0;
    for (uint32_t i = v->nalloc; i-- > 0;) if (!used[i]) v->freel[v->nfree++] = i;
}
static int dg_vdi(Disk *d, uint64_t bytes, char *err, size_t errn)
{
    Vdi *v = d->vdi;
    if (v->mem) return dg_no(err, errn, "the disk's image is part of a snapshot: this run's writes are kept in memory");
    if (v->parent || v->raw || v->type == 4) return dg_no(err, errn, "the disk is a snapshot's differencing image; its size is its parent's");
    if (v->type != 1) return dg_no(err, errn, "it is a fixed-size VDI, which vslop does not grow (vslop clone makes a dynamic copy)");
    if (v->ro || !v->has_h || !v->freel) return dg_no(err, errn, "the disk is read-only");
    if (bytes <= v->size) {   /* one of two steps was made before (disk_grow.h): the image is larger than the machine's disk */
        if (bytes == v->size && host_flush(v->h)) return 1;
        snprintf(err, errn, "the image is %llu MB large already: ask for more than that", (unsigned long long)(v->size >> 20));
        return 0;
    }
    if (!disk_resize_free(v->path, 0, v->uuid, err, errn)) return 0;
    VdiHdr h;
    const char *why = NULL;
    if (!vdi_header(v->h, &h, &why) || why || h.type != v->type || h.size != v->size || h.bsize != v->bsize || h.extra != v->extra ||
        h.nblocks != v->nblocks || h.nalloc != v->nalloc || h.off_map != v->off_map || h.off_data != v->off_data)
        return dg_no(err, errn, "the image's header cannot be read, or is not what it was when the disk was opened");
    /* the memory the bigger disk needs, before anything changes */
    uint64_t nb = (bytes + v->bsize - 1) / v->bsize;
    if (nb < v->nblocks) nb = v->nblocks;
    if (nb > UINT32_MAX / 4) return dg_no(err, errn, "too many blocks");
    uint32_t *fl = (uint32_t *)malloc((size_t)nb * 4 + 4);
    uint8_t *used = (uint8_t *)calloc((size_t)nb + 1, 1);
    if (!fl || !used) { free(fl); free(used); return dg_no(err, errn, "out of memory"); }
    int ok = disk_resize_vdi(v->h, &h, &v->map, v->path, bytes, err, errn);
    /* done or stopped half-way (blocks moved, one of two steps): what the file is now */
    v->size = h.size;
    v->nblocks = h.nblocks; v->nalloc = h.nalloc;
    v->off_map = h.off_map; v->off_data = h.off_data;
    free(v->freel);
    v->freel = fl;
    dg_vdi_free(v, used);
    free(used);
    return ok;
}

static int dg_vx(Disk *d, uint64_t bytes, char *err, size_t errn)
{
    uint8_t id[16], link[16];
    char why[400];
    if (!vxc_ids(d->h, id, link, NULL, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    /* a differencing image's own reason first (vxc_grow()'s) */
    if (!vxc_is_diff(d->h, id) && !disk_resize_free(d->path, d->vhdx ? VXC_VHDX : VXC_VHD, link, err, errn)) return 0;
    return vxc_grow(d, bytes, err, errn);
}

int disk_grow_live(Disk *d, uint64_t bytes, char *err, size_t errn)
{
    if (!d->present) return dg_no(err, errn, "there is no disk");
    if (d == &cd || d == &tools_cd || d->drive || d->ssz != 512) return dg_no(err, errn, "a CD drive's disc has the size it has");
    if (d == &fd || d == &fd_user) return dg_no(err, errn, "a floppy has the size it has");
    if (d->ro) return dg_no(err, errn, "the disk is read-only");
    if (bytes & ((1u << 20) - 1) || bytes > DRS_MAX_BYTES) return dg_no(err, errn, "the size must be whole MB, at most 16 TB");
    if (bytes / 512 <= d->nsec) return dg_no(err, errn, "a disk is made larger, never smaller");
    if (disk_hold) return dg_no(err, errn, "the machine is held because a host drive refused a disk write: resolve that first");
    if (!d->path) return dg_no(err, errn, "there is no image");
    /* a device thread's host call without the lock ends first; none starts
     * while the lock is held here (bios_disk.h disk_io_out()) */
    disk_io_wait(d);
    /* what the guest wrote so far first: the steps count on it being there */
    host_io_error();
    if (!disk_flush(d)) { host_io_error(); return dg_no(err, errn, "the drive holding it does not take what was written so far"); }
    int ok = d->vdi ? dg_vdi(d, bytes, err, errn) : d->vhd || d->vhdx ? dg_vx(d, bytes, err, errn) : dg_raw(d, bytes, err, errn);
    host_io_error();   /* said in err: not the next guest write's */
    if (ok) d->nsec = bytes / 512;
    return ok;
}
