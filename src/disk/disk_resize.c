/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_resize.c - see disk_resize.h. */
#include "disk/disk_resize.h"
#include "core/base.h"
#include "disk/disk_vdi.h"
#include "disk/disk_vhd.h"
#include "disk/disk_chain.h"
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
#define DRS_MAX_LOOK 4096   /* images looked into, at most (more: refused) */
typedef struct { const char *dir; const uint8_t *id; int kind, child, looked; char name[300]; } DrsKids;
/* name ends in one of the extensions a child of kind has (0: VDI) */
static int drs_kid_name(const char *name, int kind)
{
    static const char *const ext[][2] = { { ".vdi", ".vdi" }, { ".vhd", ".avhd" }, { ".vhdx", ".avhdx" } };   /* .avhd(x): Hyper-V's checkpoints */
    size_t n = strlen(name);
    for (int k = 0; k < 2; k++) {
        const char *e = ext[kind][k];
        size_t m = strlen(e), i = 0;
        if (n <= m) continue;
        while (i < m && (name[n - m + i] >= 'A' && name[n - m + i] <= 'Z' ? name[n - m + i] + 32 : name[n - m + i]) == e[i]) i++;
        if (i == m) return 1;
    }
    return 0;
}
static int drs_kid_one(void *ctx, const char *name)
{
    DrsKids *k = (DrsKids *)ctx;
    if (!drs_kid_name(name, k->kind)) return 1;
    if (++k->looked > DRS_MAX_LOOK) return 0;
    char *p = dsnap_resolve(k->dir, name);
    HostFile f;
    int ro = 0;
    VdiHdr h;
    const char *why = NULL;
    if (p && host_open(&f, p, 0, &ro)) {   /* (the disk itself, open for writing, refuses this) */
        if (k->kind ? vxc_child_of(f, k->id)
                    : vdi_header(f, &h, &why) && !why && h.type == 4 && !memcmp(h.link, k->id, 16)) {
            k->child = 1;
            snprintf(k->name, sizeof k->name, "%s", p);
        }
        host_close(f);
    }
    free(p);
    return !k->child;
}
int disk_resize_free(const char *path, int kind, const uint8_t id[16], char *err, size_t errn)
{
    char why[600];
    if (!dsnap_size_free(path, why, sizeof why)) return drs_fail(err, errn, "%s: %s", path, why);
    if (!id) return 1;
    size_t cut = 0;   /* path's folder: up to its last separator ("" = the current one) */
    for (size_t i = 0; path[i]; i++)
        if (path[i] == '/' || (cfg_win_paths && (path[i] == '\\' || (i == 1 && path[i] == ':')))) cut = i + 1;
    char *dir = (char *)malloc(cut + 1);
    if (dir) { memcpy(dir, path, cut); dir[cut] = 0; }
    char *snaps = dir ? dsnap_resolve(dir, DSNAP_DIR) : NULL;
    DrsKids k;
    memset(&k, 0, sizeof k);
    k.id = id; k.kind = kind;
    int ok = snaps != NULL;
    if (!ok) drs_fail(err, errn, "out of memory");
    for (int i = kind ? 0 : 1; ok && i < 2 && !k.child; i++) {   /* a VHD's or VHDX's children (Hyper-V's) may be next to it */
        k.dir = i ? snaps : dir;
        const char *look = k.dir[0] ? k.dir : ".";
        if (host_path_exists(look)) host_list_dir(look, drs_kid_one, &k);
    }
    if (k.child) ok = drs_fail(err, errn, "%s has snapshots (%s builds on it); delete them first, or the snapshots no longer match it", path, k.name);
    else if (k.looked > DRS_MAX_LOOK) ok = drs_fail(err, errn, "%s: more than %d images near it, too many to see whether one builds on it", path, DRS_MAX_LOOK);
    free(dir); free(snaps);
    return ok;
}

/* ------------------------------------------------------------ VDI */
/* hb, the header's first sector, gets n's layout, size and block count, in
 * one write. 1 = there and flushed. *took: the file has n, not hb's old
 * values (a failed flush whose write could not be taken back, too). */
static int drs_header(HostFile f, uint8_t hb[512], const VdiHdr *n, int *took)
{
    uint8_t was[512];
    memcpy(was, hb, sizeof was);
    vdi_put32(hb + 0x154, n->off_map);
    vdi_put32(hb + 0x158, n->off_data);
    vdi_put32(hb + 0x170, (uint32_t)n->size);
    vdi_put32(hb + 0x174, (uint32_t)(n->size >> 32));
    vdi_put32(hb + 0x180, n->nblocks);
    vdi_put32(hb + 0x184, n->nalloc);
    *took = host_pwrite(f, 0, hb, 512);
    int ok = *took && host_flush(f);
    if (!ok && host_pwrite(f, 0, was, sizeof was)) *took = 0;
    return ok;
}
/* One step (h and *map - checked, h->nblocks entries - describe the file
 * before and after it, whether it is done or fails half-way, so a running
 * machine can go on with them): the image grows to nb blocks of the size `bytes` (when nb
 * blocks hold it; else as far as one move of data slots reaches:
 * vdi_header() refuses an image that counts more slots than blocks). */
static int drs_step(HostFile f, VdiHdr *h, uint32_t **pmap, const char *path, uint64_t nb, uint64_t bytes, char *err, size_t errn)
{
    uint8_t hb[512];
    uint64_t stride = (uint64_t)h->bsize + h->extra;
    if (nb < h->nblocks) nb = h->nblocks;   /* a header may count more blocks than its size needs */
    if (!host_pread(f, 0, hb, sizeof hb)) return drs_fail(err, errn, "%s: cannot read its header", path);
    /* the new map: a copy that grows; the file's own is *pmap */
    uint32_t *map = (uint32_t *)malloc((size_t)nb * 4), *cur = *pmap;
    uint8_t *mb = (uint8_t *)malloc((size_t)nb * 4);   /* ... in the file's byte order */
    if (!map || !mb) { free(map); free(mb); return drs_fail(err, errn, "out of memory"); }
    memcpy(map, cur, (size_t)h->nblocks * 4);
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
        if (!ref) { free(mb); free(map); return drs_fail(err, errn, "out of memory"); }
        for (uint32_t i = 0; i < h->nblocks; i++) if (map[i] < VDI_ZERO) ref[map[i]] = 1;
        uint64_t m = (nb * 4 + stride - 1) / stride, base = 0, extra = 0, nref = 0;
        uint32_t *pre = (uint32_t *)malloc(((size_t)m + 1) * 4);   /* pre[k]: blocks in slots below k */
        if (!pre) { free(ref); free(mb); free(map); return drs_fail(err, errn, "out of memory"); }
        for (uint64_t k = 0; k < nalloc; k++) nref += ref[k];
        pre[0] = 0;
        for (uint64_t k = 0; k < m; k++) pre[k + 1] = pre[k] + (k < nalloc ? ref[k] : 0);
        for (;; m--) {   /* the most slots this step can free */
            uint64_t front = pre[m], holes = m < nalloc ? (nalloc - m) - (nref - front) : 0;
            base = m > nalloc ? m : nalloc;
            extra = front > holes ? front - holes : 0;
            int fits = m * stride / 4 > h->nblocks;   /* the new map holds more than the old */
            if (fits && (!extra || base + extra <= h->nblocks)) break;
            if (m == 1 || !fits) { free(pre); free(ref); free(mb); free(map); return drs_fail(err, errn, "%s has every block allocated, so its block map has no room to grow in place; "
                                    "copy it to a new VDI first (vslop clone of the VM, or VBoxManage clonemedium), then resize the copy; "
                                    "or grow it with qemu-img resize", path); }
        }
        free(pre);
        if (m * stride / 4 < nb) { nb = m * stride / 4; bytes = nb * h->bsize; }   /* this step's size */
        uint64_t top = extra ? base + extra : nalloc, end = off_data + (top > m ? top : m) * stride;
        uint64_t fr = host_free_space(path, NULL, 0), need = extra * stride + (64u << 20);
        if (fr != UINT64_MAX && fr < need) { free(ref); free(mb); free(map); return drs_fail(err, errn, "%s: the drive needs %llu MB free for the blocks that move", path, (unsigned long long)(need >> 20)); }
        if ((uint64_t)off_data + m * stride > UINT32_MAX)
            { free(ref); free(mb); free(map); return drs_fail(err, errn, "%s: the new layout does not fit the VDI header's offsets", path); }
        uint32_t *dest = (uint32_t *)malloc((size_t)m * 4 + 4);
        uint8_t *buf = (uint8_t *)malloc(stride);
        if (!dest || !buf) { free(dest); free(buf); free(ref); free(mb); free(map); return drs_fail(err, errn, "out of memory"); }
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
        if (ok && extra) {
            ok = vdi_pwrite32(f, 0x184, (uint32_t)top);
            if (ok) { h->nalloc = (uint32_t)top; vdi_put32(hb + 0x184, h->nalloc); }
            ok = ok && host_flush(f);
        }
        for (uint32_t i = 0; ok && i < h->nblocks; i++)
            if (map[i] < m) {
                map[i] = dest[map[i]];
                ok = vdi_pwrite32(f, h->off_map + (uint64_t)i * 4, map[i]);
                if (ok) cur[i] = map[i];
            }
        free(dest);
        free(ref);
        if (ok) ok = host_flush(f);
        /* 3: the new map where slots 0..m-1 were, numbered from the new data start */
        for (uint64_t i = 0; i < nb; i++) if (map[i] < VDI_ZERO) map[i] -= (uint32_t)m;
        for (uint64_t i = 0; i < nb; i++) vdi_put32(mb + i * 4, map[i]);
        if (ok) ok = host_pwrite(f, off_data, mb, (uint32_t)(nb * 4)) && host_flush(f);
        off_map = off_data;
        off_data = (uint32_t)(off_data + m * stride);
        nalloc = (uint32_t)((top > m ? top : m) - m);
    } else {
        for (uint64_t i = h->nblocks; i < nb; i++) vdi_put32(mb + i * 4, VDI_FREE);
        if (nb > h->nblocks) ok = host_pwrite(f, off_map + (uint64_t)h->nblocks * 4, mb + (size_t)h->nblocks * 4, (uint32_t)((nb - h->nblocks) * 4)) && host_flush(f);
    }
    free(mb);
    /* 4: the header's layout, size and block count */
    VdiHdr now = *h;
    now.off_map = off_map; now.off_data = off_data;
    now.size = bytes; now.nblocks = (uint32_t)nb; now.nalloc = nalloc;
    int took = 0;
    ok = ok && drs_header(f, hb, &now, &took);
    if (took) {
        free(cur);
        *pmap = map;
        *h = now;
    } else {
        free(map);
    }
    if (!ok) return drs_fail(err, errn, "%s: cannot write%s; the image is whole, at %llu MB", path, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "", (unsigned long long)(h->size >> 20));
    return 1;
}
int disk_resize_vdi(HostFile f, VdiHdr *h, uint32_t **map, const char *path, uint64_t bytes, char *err, size_t errn)
{
    if (h->type == 2) return drs_fail(err, errn, "%s is a fixed-size VDI; vslop grows dynamic ones (VirtualBox's default) and raw images", path);
    if (h->type == 4) return drs_fail(err, errn, "%s is a snapshot's differencing image; resize the disk itself, with no snapshots", path);
    if (h->hdr < 0x180) return drs_fail(err, errn, "%s: an old VDI header vslop does not change", path);
    uint64_t nb = (bytes + h->bsize - 1) / h->bsize;
    if (nb > VDI_MAX_BLOCKS) return drs_fail(err, errn, "%s: more than %u blocks", path, VDI_MAX_BLOCKS);
    for (int step = 0; step < 8; step++) {   /* one step, two when the first may only move a few slots */
        if (!drs_step(f, h, map, path, nb, bytes, err, errn)) return 0;
        VdiHdr now;
        const char *why = NULL;
        if (!vdi_header(f, &now, &why) || why) return drs_fail(err, errn, "%s: the grown image does not check: %s", path, why ? why : "no header");
        if (h->size == bytes) return 1;
    }
    return drs_fail(err, errn, "%s: grown to %llu MB only", path, (unsigned long long)(h->size >> 20));
}
static int drs_vdi(HostFile f, VdiHdr *h, const char *path, uint64_t bytes, char *err, size_t errn)
{
    if (h->type == 1 && !disk_resize_free(path, 0, h->uuid, err, errn)) return 0;
    /* the map as it is, every entry checked */
    uint32_t *map = (uint32_t *)malloc((size_t)h->nblocks * 4 + 4);
    if (!map) return drs_fail(err, errn, "out of memory");
    int ok = host_pread(f, h->off_map, map, h->nblocks * 4) || drs_fail(err, errn, "%s: cannot read the block map", path);
    if (ok) vdi_map_swap(map, h->nblocks);
    for (uint32_t i = 0; ok && i < h->nblocks; i++)
        if (map[i] < VDI_ZERO && map[i] >= h->nalloc) ok = drs_fail(err, errn, "%s: damaged block map (entry %u)", path, i);
    ok = ok && disk_resize_vdi(f, h, &map, path, bytes, err, errn);
    free(map);
    return ok;
}

/* ------------------------------------------------------------ VHD, VHDX */
static int drs_vx(HostFile f, int kind, const char *path, uint64_t bytes, char *err, size_t errn)
{
    char why[400];
    uint8_t id[16], link[16];
    if (!vxc_ids(f, id, link, NULL, why, sizeof why)) return drs_fail(err, errn, "%s: %s", path, why);
    if (vxc_is_diff(f, id)) return drs_fail(err, errn, "%s is a snapshot's differencing image; resize the disk itself, with no snapshots", path);
    if (!disk_resize_free(path, kind, link, err, errn)) return 0;
    return vxc_grow_file(f, bytes, NULL, why, sizeof why) || drs_fail(err, errn, "%s: %s", path, why);
}
/* A fixed VHD has its one footer at the end (disk_vhd.h "Growing"): when a
 * power failure kept the file's new length but not the new footer, the file
 * is the grown disk and a sector of zeros. Asked for that size again, vslop
 * writes the footer (with a new unique id). -1 = not such a file. */
static int drs_refoot(HostFile f, const char *path, uint64_t bytes, char *err, size_t errn)
{
    uint8_t b[512], id[16];
    if (!drs_kid_name(path, VXC_VHD) || host_size(f) != bytes + sizeof b || bytes > VHD_MAX_BYTES || !host_pread(f, bytes, b, sizeof b)) return -1;
    for (size_t i = 0; i < sizeof b; i++) if (b[i]) return -1;
    if (!host_random(id, sizeof id)) return drs_fail(err, errn, "no random numbers from the host");
    vhd_footer_fixed(b, bytes, id, 0);
    if (!host_pwrite(f, bytes, b, sizeof b) || !host_flush(f)) return drs_fail(err, errn, "%s: cannot write its footer", path);
    fprintf(stderr, "vslop: %s had lost its footer (a resize stopped by a power failure): written again\n", path);
    return 1;
}

int disk_resize(const char *path, uint64_t bytes, char *err, size_t errn)
{
    if (bytes > DRS_MAX_BYTES || bytes & ((1u << 20) - 1)) return drs_fail(err, errn, "the size must be whole MB, at most 16 TB");
    if (!disk_resize_free(path, 0, NULL, err, errn)) return 0;
    HostFile f;
    int ro = 0;
    if (!host_open(&f, path, 1, &ro))
        return drs_fail(err, errn, "cannot open %s%s", path, ro == HOST_OPEN_BUSY ? ": it is in use (the VM is running?); power the VM off first" : "");
    if (ro) { host_close(f); return drs_fail(err, errn, "%s cannot be written (a read-only file?)", path); }
    VdiHdr h;
    const char *why = NULL;
    int vdi = vdi_header(f, &h, &why), vx = vdi ? 0 : vxc_kind_file(f), ok;
    if (vx) { ok = drs_vx(f, vx, path, bytes, err, errn); host_close(f); return ok; }
    if (!vdi && (ok = drs_refoot(f, path, bytes, err, errn)) >= 0) { host_close(f); return ok; }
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
