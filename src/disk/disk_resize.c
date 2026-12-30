/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_resize.c - see disk_resize.h. */
#include "disk/disk_resize.h"
#include "core/base.h"
#include "disk/disk_vdi.h"
#include "disk/disk_vhd.h"
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "core/vslop_config.h"

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))   /* %llu, as the codebase's vsnprintf() takes it there */
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int drs_fail(char *err, size_t errn, const char *fmt, ...);
static int drs_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}

int disk_resize_parse(const char *s, uint64_t *bytes)
{
    uint64_t n = 0;
    int digits = 0;
    for (; *s >= '0' && *s <= '9'; s++, digits++) {
        if (n > DRS_MAX_BYTES >> 20) return 0;   /* no wrap: far above the limit already */
        n = n * 10 + (uint64_t)(*s - '0');
    }
    unsigned sh = 20;
    if (*s == 'M' || *s == 'm') s++;
    else if (*s == 'G' || *s == 'g') { sh = 30; s++; }
    else if (*s == 'T' || *s == 't') { sh = 40; s++; }
    if (*s == 'B' || *s == 'b') s++;
    if (!digits || *s || !n || n > DRS_MAX_BYTES >> sh) return 0;
    *bytes = n << sh;
    return 1;
}

/* ------------------------------------------------------------ snapshots */
typedef struct { const char *dir; const uint8_t *uuid; int child; char name[300]; } DrsKids;
static int drs_kid_one(void *ctx, const char *name)
{
    DrsKids *k = (DrsKids *)ctx;
    size_t n = strlen(name);
    if (n < 5 || (strcmp(name + n - 4, ".vdi") && strcmp(name + n - 4, ".VDI"))) return 1;
    char *p = dsnap_resolve(k->dir, name);
    HostFile f;
    int ro = 0;
    VdiHdr h;
    const char *why = NULL;
    if (p && host_open(&f, p, 0, &ro)) {
        if (vdi_header(f, &h, &why) && !why && h.type == 4 && !memcmp(h.link, k->uuid, 16)) {
            k->child = 1;
            snprintf(k->name, sizeof k->name, "%s", p);
        }
        host_close(f);
    }
    free(p);
    return !k->child;
}
/* 1 = a VDI in the Snapshots folder next to path builds on the image uuid */
static int drs_has_child(const char *path, const uint8_t uuid[16], char *name, size_t namen)
{
    size_t cut = 0;   /* path's folder: up to its last separator ("" = the current one) */
    for (size_t i = 0; path[i]; i++)
        if (path[i] == '/' || (cfg_win_paths && (path[i] == '\\' || (i == 1 && path[i] == ':')))) cut = i + 1;
    char *dir = (char *)malloc(cut + 1);
    if (dir) { memcpy(dir, path, cut); dir[cut] = 0; }
    char *snaps = dir ? dsnap_resolve(dir, DSNAP_DIR) : NULL;
    DrsKids k;
    memset(&k, 0, sizeof k);
    k.dir = snaps; k.uuid = uuid;
    if (snaps && host_path_exists(snaps)) host_list_dir(snaps, drs_kid_one, &k);
    if (k.child) snprintf(name, namen, "%s", k.name);
    free(dir); free(snaps);
    return k.child;
}

/* ------------------------------------------------------------ VDI */
/* One step: the image grows to nb blocks of the size `bytes` (when nb
 * blocks hold it; else as far as one move of data slots reaches:
 * vdi_header() refuses an image that counts more slots than blocks). */
static int drs_step(HostFile f, const VdiHdr *h, const char *path, uint64_t nb, uint64_t bytes, char *err, size_t errn)
{
    uint8_t hb[512];
    uint64_t stride = (uint64_t)h->bsize + h->extra;
    if (nb < h->nblocks) nb = h->nblocks;   /* a header may count more blocks than its size needs */
    if (!host_pread(f, 0, hb, sizeof hb)) return drs_fail(err, errn, "%s: cannot read its header", path);
    /* the map as it is, every entry checked */
    uint32_t *map = (uint32_t *)malloc((size_t)nb * 4);
    if (!map) return drs_fail(err, errn, "out of memory");
    if (!host_pread(f, h->off_map, map, h->nblocks * 4)) { free(map); return drs_fail(err, errn, "%s: cannot read the block map", path); }
    vdi_map_swap(map, h->nblocks);
    for (uint32_t i = 0; i < h->nblocks; i++)
        if (map[i] < VDI_ZERO && map[i] >= h->nalloc) { free(map); return drs_fail(err, errn, "%s: damaged block map (entry %u)", path, i); }
    for (uint64_t i = h->nblocks; i < nb; i++) map[i] = VDI_FREE;
    int ok = 1;
    uint32_t off_map = h->off_map, off_data = h->off_data, nalloc = h->nalloc;
    if ((uint64_t)off_map + nb * 4 > off_data) {
        /* the map does not fit: the new map goes where data slots 0..m-1
         * are, the data start moves m slots on (old slot s = new slot
         * s - m). A block in a slot below m moves first: into a slot at or
         * above m that no block uses (left so by an interrupted resize),
         * else into a new slot at the end. While the old header is in
         * force the new slots count as allocated, so they must fit its
         * block count; with few free blocks a step moves fewer slots and
         * reaches a smaller size (the next step goes on). */
        uint8_t *ref = (uint8_t *)calloc(nalloc + 1, 1);
        if (!ref) { free(map); return drs_fail(err, errn, "out of memory"); }
        for (uint32_t i = 0; i < h->nblocks; i++) if (map[i] < VDI_ZERO) ref[map[i]] = 1;
        uint64_t m = (nb * 4 + stride - 1) / stride, base = 0, extra = 0, nref = 0;
        uint32_t *pre = (uint32_t *)malloc(((size_t)m + 1) * 4);   /* pre[k]: blocks in slots below k */
        if (!pre) { free(ref); free(map); return drs_fail(err, errn, "out of memory"); }
        for (uint64_t k = 0; k < nalloc; k++) nref += ref[k];
        pre[0] = 0;
        for (uint64_t k = 0; k < m; k++) pre[k + 1] = pre[k] + (k < nalloc ? ref[k] : 0);
        for (;; m--) {   /* the most slots this step can free */
            uint64_t front = pre[m], holes = m < nalloc ? (nalloc - m) - (nref - front) : 0;
            base = m > nalloc ? m : nalloc;
            extra = front > holes ? front - holes : 0;
            int fits = m * stride / 4 > h->nblocks;   /* the new map holds more than the old */
            if (fits && (!extra || base + extra <= h->nblocks)) break;
            if (m == 1 || !fits) { free(pre); free(ref); free(map); return drs_fail(err, errn, "%s has every block allocated, so its block map has no room to grow in place; "
                                    "copy it to a new VDI first (vslop clone of the VM, or VBoxManage clonemedium), then resize the copy; "
                                    "or grow it with qemu-img resize", path); }
        }
        free(pre);
        if (m * stride / 4 < nb) { nb = m * stride / 4; bytes = nb * h->bsize; }   /* this step's size */
        uint64_t top = extra ? base + extra : nalloc, end = off_data + (top > m ? top : m) * stride;
        uint64_t fr = host_free_space(path, NULL, 0), need = extra * stride + (64u << 20);
        if (fr != UINT64_MAX && fr < need) { free(ref); free(map); return drs_fail(err, errn, "%s: the drive needs %llu MB free for the blocks that move", path, (unsigned long long)(need >> 20)); }
        if ((uint64_t)off_data + m * stride > UINT32_MAX)
            { free(ref); free(map); return drs_fail(err, errn, "%s: the new layout does not fit the VDI header's offsets", path); }
        uint32_t *dest = (uint32_t *)malloc((size_t)m * 4 + 4);
        uint8_t *buf = (uint8_t *)malloc(stride);
        if (!dest || !buf) { free(dest); free(buf); free(ref); free(map); return drs_fail(err, errn, "out of memory"); }
        /* 1: the copies, where no block (or no counted slot) is */
        uint64_t hole = m, next = base;
        for (uint64_t k = 0; ok && k < m && k < nalloc; k++) {
            if (!ref[k]) continue;
            while (hole < nalloc && ref[hole]) hole++;
            dest[k] = (uint32_t)(hole < nalloc ? hole++ : next++);
            ok = host_pread(f, off_data + k * stride, buf, (uint32_t)stride) && host_pwrite(f, off_data + (uint64_t)dest[k] * stride, buf, (uint32_t)stride);
        }
        free(buf);
        if (ok && host_size(f) < end) ok = host_truncate(f, end);
        if (ok) ok = host_flush(f);
        /* 2: new slots counted (those between nalloc and base read as
         * zeros, no block uses them), then the blocks point at the copies */
        if (ok && extra) ok = vdi_pwrite32(f, 0x184, (uint32_t)top) && host_flush(f);
        for (uint32_t i = 0; ok && i < h->nblocks; i++)
            if (map[i] < m) {
                map[i] = dest[map[i]];
                ok = vdi_pwrite32(f, h->off_map + (uint64_t)i * 4, map[i]);
            }
        free(dest);
        free(ref);
        if (ok) ok = host_flush(f);
        /* 3: the new map where slots 0..m-1 were, numbered from the new data start */
        for (uint64_t i = 0; i < nb; i++) if (map[i] < VDI_ZERO) map[i] -= (uint32_t)m;
        uint8_t *mb = (uint8_t *)map;
        for (uint64_t i = 0; i < nb; i++) vdi_put32(mb + i * 4, map[i]);
        if (ok) ok = host_pwrite(f, off_data, mb, (uint32_t)(nb * 4)) && host_flush(f);
        off_map = off_data;
        off_data = (uint32_t)(off_data + m * stride);
        nalloc = (uint32_t)((top > m ? top : m) - m);
    } else {
        uint8_t *mb = (uint8_t *)map;
        for (uint64_t i = h->nblocks; i < nb; i++) vdi_put32(mb + i * 4, VDI_FREE);
        if (nb > h->nblocks) ok = host_pwrite(f, off_map + (uint64_t)h->nblocks * 4, mb + (size_t)h->nblocks * 4, (uint32_t)((nb - h->nblocks) * 4)) && host_flush(f);
    }
    free(map);
    /* 4: the header's layout, size and block count in one write of its first sector */
    if (ok) {
        vdi_put32(hb + 0x154, off_map);
        vdi_put32(hb + 0x158, off_data);
        vdi_put32(hb + 0x170, (uint32_t)bytes);
        vdi_put32(hb + 0x174, (uint32_t)(bytes >> 32));
        vdi_put32(hb + 0x180, (uint32_t)nb);
        vdi_put32(hb + 0x184, nalloc);
        ok = host_pwrite(f, 0, hb, sizeof hb) && host_flush(f);
    }
    if (!ok) return drs_fail(err, errn, "%s: cannot write%s; the image is whole, at its old size", path, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "");
    return 1;
}
static int drs_vdi(HostFile f, const VdiHdr *h0, const char *path, uint64_t bytes, char *err, size_t errn)
{
    if (h0->type == 2) return drs_fail(err, errn, "%s is a fixed-size VDI; vslop grows dynamic ones (VirtualBox's default) and raw images", path);
    if (h0->type == 4) return drs_fail(err, errn, "%s is a snapshot's differencing image; resize the disk itself, with no snapshots", path);
    if (h0->hdr < 0x180) return drs_fail(err, errn, "%s: an old VDI header vslop does not change", path);
    char kid[300];
    if (drs_has_child(path, h0->uuid, kid, sizeof kid))
        return drs_fail(err, errn, "%s has snapshots (%s builds on it); delete them first, or the snapshots no longer match it", path, kid);
    uint64_t nb = (bytes + h0->bsize - 1) / h0->bsize;
    if (nb > VDI_MAX_BLOCKS) return drs_fail(err, errn, "%s: more than %u blocks", path, VDI_MAX_BLOCKS);
    VdiHdr h = *h0;
    for (int step = 0; step < 8; step++) {   /* one step, two when the first may only move a few slots */
        if (!drs_step(f, &h, path, nb, bytes, err, errn)) return 0;
        const char *why = NULL;
        if (!vdi_header(f, &h, &why) || why) return drs_fail(err, errn, "%s: the grown image does not check: %s", path, why ? why : "no header");
        if (h.size == bytes) return 1;
    }
    return drs_fail(err, errn, "%s: grown to %llu MB only", path, (unsigned long long)(h.size >> 20));
}

int disk_resize(const char *path, uint64_t bytes, char *err, size_t errn)
{
    if (bytes > DRS_MAX_BYTES || bytes & ((1u << 20) - 1)) return drs_fail(err, errn, "the size must be whole MB, at most 16 TB");
    if (dsnap_near_frozen(path))
        return drs_fail(err, errn, "%s has snapshots (%s next to it lists it); delete them first, or the snapshots no longer match it", path, DSNAP_FILE);
    HostFile f;
    int ro = 0;
    if (!host_open(&f, path, 1, &ro))
        return drs_fail(err, errn, "cannot open %s%s", path, ro == HOST_OPEN_BUSY ? ": it is in use (the VM is running?); power the VM off first" : "");
    if (ro) { host_close(f); return drs_fail(err, errn, "%s cannot be written (a read-only file?)", path); }
    if (vhd_file_is(f)) { host_close(f); return drs_fail(err, errn, "%s is a VHD or VHDX image: vslop -resize grows VDI and raw images, not VHD or VHDX yet", path); }
    VdiHdr h;
    const char *why = NULL;
    int vdi = vdi_header(f, &h, &why), ok;
    uint64_t now = vdi ? h.size : host_size(f);
    if (vdi && why) ok = drs_fail(err, errn, "%s: %s", path, why);
    else if (bytes < now) ok = drs_fail(err, errn, "%s is %llu MB; vslop makes disks larger, never smaller", path, (unsigned long long)(now >> 20));
    else if (bytes == now) ok = 1;
    else if (vdi) ok = drs_vdi(f, &h, path, bytes, err, errn);
    else ok = host_truncate(f, bytes) && host_flush(f) ? 1 : drs_fail(err, errn, "%s: cannot make it %llu bytes", path, (unsigned long long)bytes);
    host_close(f);
    return ok;
}

int disk_resize_main(const char *path, const char *size)
{
    uint64_t b;
    char err[700];
    if (!disk_resize_parse(size, &b)) {
        fprintf(stderr, "vslop -resize: the size is MB, or with M, G or T (40G), at most 16T; not \"%s\"\n", size);
        return 1;
    }
    if (!disk_resize(path, b, err, sizeof err)) { fprintf(stderr, "vslop -resize: %s\n", err); return 1; }
    printf("vslop: %s is %llu MB; the guest's partition is as it was: make it larger in the guest\n", path, (unsigned long long)(b >> 20));
    return 0;
}
