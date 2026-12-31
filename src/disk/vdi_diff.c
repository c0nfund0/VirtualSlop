/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vdi_diff.c - see vdi_diff.h. */
#include "disk/vdi_diff.h"
#include "disk/disk_vdi.h"

static void vd_wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void vd_wr64(uint8_t *p, uint64_t v) { vd_wr32(p, (uint32_t)v); vd_wr32(p + 4, (uint32_t)(v >> 32)); }
int vdi_uuid_new(uint8_t u[16])
{
    if (!host_random(u, 16)) return 0;
    /* RFC 4122 version 4, in the byte order a VDI header stores it */
    u[7] = (uint8_t)((u[7] & 0x0F) | 0x40);
    u[8] = (uint8_t)((u[8] & 0x3F) | 0x80);
    return 1;
}

/* type 4 (differencing: parent_uuid set) or 1 (dynamic: parent_uuid NULL);
 * modify NULL: a new random modification UUID */
static int vd_create(const char *path, uint64_t size, const uint8_t *parent_uuid, const uint8_t *parent_modify,
                     const uint8_t uuid[16], const uint8_t *modify_given, char *err, size_t errn)
{
    size &= ~511ull;
    uint64_t nb = (size + VDI_DIFF_BLOCK - 1) / VDI_DIFF_BLOCK;
    if (!size || nb > VDI_MAX_BLOCKS)
        { snprintf(err, errn, "a disk of %llu bytes cannot have a%s VDI image", (unsigned long long)size, parent_uuid ? " snapshot" : ""); return 0; }
    if (host_path_exists(path)) { snprintf(err, errn, "%s exists already", path); return 0; }
    uint32_t off_map = 0x200, off_data = (uint32_t)((off_map + nb * 4 + 511) & ~511ull);
    uint8_t *b = (uint8_t *)calloc(1, off_data);
    if (!b) { snprintf(err, errn, "out of memory"); return 0; }
    static const char text[] = "<<< Oracle VM VirtualBox Disk Image >>>\n";
    memcpy(b, text, sizeof text - 1);
    vd_wr32(b + 0x40, 0xBEDA107Fu);
    vd_wr32(b + 0x44, 0x00010001u);
    vd_wr32(b + 0x48, 0x190);
    vd_wr32(b + 0x4C, parent_uuid ? 4 : 1);     /* differencing, or dynamic */
    vd_wr32(b + 0x154, off_map);
    vd_wr32(b + 0x158, off_data);
    vd_wr32(b + 0x168, 512);                    /* legacy geometry: sector size (VirtualBox checks it) */
    vd_wr64(b + 0x170, size);
    vd_wr32(b + 0x178, VDI_DIFF_BLOCK);
    vd_wr32(b + 0x180, (uint32_t)nb);
    uint8_t modify[16];
    if (modify_given) memcpy(modify, modify_given, 16);
    else if (!vdi_uuid_new(modify)) { free(b); snprintf(err, errn, "no random numbers from the host"); return 0; }
    memcpy(b + 0x188, uuid, 16);
    memcpy(b + 0x198, modify, 16);
    if (parent_uuid) {
        memcpy(b + 0x1A8, parent_uuid, 16);
        memcpy(b + 0x1B8, parent_modify, 16);
    }
    vd_wr32(b + 0x1D4, 512);                    /* LCHS geometry: sector size */
    memset(b + off_map, 0xFF, (size_t)nb * 4);  /* every block: the parent's (dynamic: zeros) */
    int ok = host_save_file(path, b, off_data);
    free(b);
    if (!ok) { snprintf(err, errn, "cannot write %s%s", path, host_io_error() == HOST_IO_FULL ? ": the drive is full" : ""); return 0; }
    return 1;
}

int vdi_create_diff(const char *path, uint64_t size, const uint8_t parent_uuid[16], const uint8_t parent_modify[16],
                    const uint8_t uuid[16], char *err, size_t errn)
{
    return vd_create(path, size, parent_uuid, parent_modify, uuid, NULL, err, errn);
}
int vdi_create_dynamic(const char *path, uint64_t size, const uint8_t uuid[16], char *err, size_t errn)
{
    return vd_create(path, size, NULL, NULL, uuid, NULL, err, errn);
}
int vdi_create_dynamic_ids(const char *path, uint64_t size, const uint8_t uuid[16], const uint8_t modify[16], char *err, size_t errn)
{
    return vd_create(path, size, NULL, NULL, uuid, modify, err, errn);
}

int vdi_is_name(const char *name)
{
    size_t n = strlen(name);
    if (n < 5) return 0;
    const char *e = name + n - 4;
    return e[0] == '.' && (e[1] | 0x20) == 'v' && (e[2] | 0x20) == 'd' && (e[3] | 0x20) == 'i';
}
int vdi_create_blank(const char *path, long long mb, char *err, size_t errn)
{
    if (mb <= 0 || (unsigned long long)mb > (unsigned long long)VDI_MAX_BLOCKS * (VDI_DIFF_BLOCK >> 20))
        { snprintf(err, errn, "a VDI image is 1 MB to %u MB, not %lld MB", VDI_MAX_BLOCKS * (VDI_DIFF_BLOCK >> 20), mb); return 0; }
    uint8_t u[16];
    if (!vdi_uuid_new(u)) { snprintf(err, errn, "no random numbers from the host"); return 0; }
    return vdi_create_dynamic(path, (uint64_t)mb << 20, u, err, errn);
}

int vdi_ids(HostFile f, uint8_t uuid[16], uint8_t modify[16], uint64_t *size, char *err, size_t errn)
{
    VdiHdr h;
    const char *why;
    if (!vdi_header(f, &h, &why)) { snprintf(err, errn, "not a VDI image"); return 0; }
    if (why) { snprintf(err, errn, "%s", why); return 0; }
    memcpy(uuid, h.uuid, 16);
    memcpy(modify, h.modify, 16);
    if (size) *size = h.size;
    return 1;
}

int vdi_relink(HostFile f, const uint8_t parent_uuid[16], const uint8_t parent_modify[16], char *err, size_t errn)
{
    VdiHdr h;
    const char *why;
    if (!vdi_header(f, &h, &why) || why || h.type != 4 || h.hdr < 0x180) { snprintf(err, errn, "not a differencing VDI image"); return 0; }
    uint8_t b[32];
    memcpy(b, parent_uuid, 16);
    memcpy(b + 16, parent_modify, 16);
    if (!host_pwrite(f, 0x1A8, b, 32) || !host_flush(f)) { snprintf(err, errn, "cannot write its header"); return 0; }
    return 1;
}

/* An open VDI's header and block map; *map malloc'ed. */
static int vd_load(HostFile f, VdiHdr *h, uint32_t **map, const char *what, char *err, size_t errn)
{
    const char *why;
    if (!vdi_header(f, h, &why)) { snprintf(err, errn, "%s is not a VDI image", what); return 0; }
    if (why) { snprintf(err, errn, "%s: %s", what, why); return 0; }
    *map = (uint32_t *)malloc((size_t)h->nblocks * 4 + 4);
    if (!*map || !host_pread(f, h->off_map, *map, h->nblocks * 4)) { free(*map); *map = NULL; snprintf(err, errn, "%s: cannot read its block map", what); return 0; }
    vdi_map_swap(*map, h->nblocks);   /* little-endian in the file (AUD-25) */
    for (uint32_t i = 0; i < h->nblocks; i++)
        if ((*map)[i] < VDI_ZERO && (*map)[i] >= h->nalloc) { free(*map); *map = NULL; snprintf(err, errn, "%s: damaged block map", what); return 0; }
    return 1;
}

typedef struct {
    VdiHdr c, p;
    uint32_t *cmap, *pmap, *newmap, *freel;
    uint32_t nfree, nalloc;   /* the parent's slots after the merge */
    uint64_t psize;           /* raw parent: its size */
    int raw;
} VdMerge;
static void vd_free(VdMerge *m) { free(m->cmap); free(m->pmap); free(m->newmap); free(m->freel); }

/* Load both images and plan where each of the child's blocks goes. */
static int vd_plan(VdMerge *m, HostFile child, HostFile parent, int raw, char *err, size_t errn)
{
    memset(m, 0, sizeof *m);
    m->raw = raw;
    if (!vd_load(child, &m->c, &m->cmap, "the snapshot image", err, errn)) return 0;
    if (m->c.type != 4) { snprintf(err, errn, "the snapshot image is not a differencing image"); return 0; }
    if (raw) {
        m->psize = host_size(parent);
        if (m->psize < m->c.size) { snprintf(err, errn, "the base image is smaller than the snapshot image"); return 0; }
        return 1;
    }
    if (!vd_load(parent, &m->p, &m->pmap, "the parent image", err, errn)) return 0;
    if (m->p.bsize != m->c.bsize || m->p.nblocks < m->c.nblocks) {
        snprintf(err, errn, "the parent image's block size or size differs from the snapshot image's; vslop cannot merge them");
        return 0;
    }
    uint8_t *used = (uint8_t *)calloc((size_t)m->p.nalloc / 8 + 1, 1);
    m->newmap = (uint32_t *)malloc((size_t)m->p.nblocks * 4 + 4);
    m->freel = (uint32_t *)malloc((size_t)m->p.nblocks * 4 + 4);
    if (!used || !m->newmap || !m->freel) { free(used); snprintf(err, errn, "out of memory"); return 0; }
    memcpy(m->newmap, m->pmap, (size_t)m->p.nblocks * 4);
    for (uint32_t i = 0; i < m->p.nblocks; i++)
        if (m->pmap[i] < VDI_ZERO) {
            if (used[m->pmap[i] / 8] >> (m->pmap[i] % 8) & 1) { free(used); snprintf(err, errn, "the parent image: damaged block map"); return 0; }
            used[m->pmap[i] / 8] |= (uint8_t)(1 << (m->pmap[i] % 8));
        }
    for (uint32_t i = m->p.nalloc; i-- > 0;) if (!(used[i / 8] >> (i % 8) & 1)) m->freel[m->nfree++] = i;
    free(used);
    m->nalloc = m->p.nalloc;
    for (uint32_t b = 0; b < m->c.nblocks; b++) {
        uint32_t e = m->cmap[b];
        if (e == VDI_FREE) continue;
        if (e == VDI_ZERO) {
            if (m->p.type == 2) continue;   /* fixed: zeros written into its slot */
            m->newmap[b] = m->p.type == 4 ? VDI_ZERO : VDI_FREE;
        } else if (m->pmap[b] >= VDI_ZERO) {
            m->newmap[b] = m->nfree ? m->freel[--m->nfree] : m->nalloc++;
        }
    }
    return 1;
}

int vdi_merge_need(HostFile child, HostFile parent, int parent_raw, uint64_t *bytes, char *err, size_t errn)
{
    VdMerge m;
    int ok = vd_plan(&m, child, parent, parent_raw, err, errn);
    if (ok && parent_raw) {
        uint64_t data = 0, alloc = host_alloc_size(parent);
        for (uint32_t b = 0; b < m.c.nblocks; b++) if (m.cmap[b] < VDI_ZERO) data += m.c.bsize;
        uint64_t room = m.psize > alloc ? m.psize - alloc : 0;   /* a sparse file grows where it is written */
        *bytes = data < room ? data : room;
    } else if (ok) {
        *bytes = (uint64_t)(m.nalloc - m.p.nalloc) * ((uint64_t)m.p.bsize + m.p.extra);
    }
    vd_free(&m);
    return ok;
}

static uint64_t vd_at(const VdiHdr *h, uint32_t slot) { return h->off_data + (uint64_t)slot * ((uint64_t)h->bsize + h->extra) + h->extra; }

/* the bytes of block b of a disk of size bytes in blocks of bs (the last one may be short) */
static uint32_t vd_len(uint64_t size, uint32_t bs, uint32_t b)
{
    uint64_t off = (uint64_t)b * bs;
    if (off >= size) return 0;
    return size - off < bs ? (uint32_t)(size - off) : bs;
}
static void vd_prog(VdiProg *pg, uint32_t n)
{
    if (!pg) return;
    pg->done += n;
    if (pg->show) pg->show(pg);
}

int vdi_data_bytes(HostFile f, uint64_t *bytes, char *err, size_t errn)
{
    VdiHdr h;
    uint32_t *map = NULL;
    *bytes = 0;
    if (!vd_load(f, &h, &map, "the image", err, errn)) return 0;
    for (uint32_t b = 0; b < h.nblocks; b++)
        if (map[b] < VDI_ZERO) *bytes += vd_len(h.size, h.bsize, b);
    free(map);
    return 1;
}

int vdi_merge(HostFile child, HostFile parent, int parent_raw, VdiProg *pg, char *err, size_t errn)
{
    VdMerge m;
    if (!vd_plan(&m, child, parent, parent_raw, err, errn)) { vd_free(&m); return 0; }
    uint32_t bs = m.c.bsize;
    uint8_t *blk = (uint8_t *)calloc(1, bs), *zero = (uint8_t *)calloc(1, bs);
    int ok = blk && zero;
    if (!ok) snprintf(err, errn, "out of memory");
    /* 1: the data (and zeros where they are written), into slots no reader uses */
    for (uint32_t b = 0; ok && b < m.c.nblocks; b++) {
        uint32_t e = m.cmap[b];
        if (e == VDI_FREE) continue;
        uint64_t off = (uint64_t)b * bs;
        uint32_t n = bs;
        if (off >= m.c.size) continue;
        if (m.c.size - off < n) n = (uint32_t)(m.c.size - off);
        if (e < VDI_ZERO && !host_pread(child, vd_at(&m.c, e), blk, n)) { snprintf(err, errn, "cannot read the snapshot image (block %u)", b); ok = 0; break; }
        if (e < VDI_ZERO) vd_prog(pg, n);
        const uint8_t *src = e < VDI_ZERO ? blk : zero;
        if (m.raw) {
            if (e == VDI_ZERO && host_punch(parent, off, n)) continue;
            ok = host_pwrite(parent, off, src, n);
        } else if (e < VDI_ZERO || m.p.type == 2) {
            uint32_t slot = m.newmap[b];
            if (slot >= VDI_ZERO) continue;
            if (m.p.extra) {   /* a new slot's extra bytes: zeros, as disk_vdi.c writes them */
                uint8_t *x = (uint8_t *)calloc(1, m.p.extra);
                ok = x && host_pwrite(parent, vd_at(&m.p, slot) - m.p.extra, x, m.p.extra);
                free(x);
            }
            ok = ok && host_pwrite(parent, vd_at(&m.p, slot), src, n);
            if (ok && n < bs) ok = host_pwrite(parent, vd_at(&m.p, slot) + n, zero, bs - n);
        }
        if (!ok) snprintf(err, errn, "cannot write the parent image (block %u)%s", b, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    }
    if (ok && !host_flush(parent)) { snprintf(err, errn, "cannot flush the parent image"); ok = 0; }
    if (ok && !m.raw) {
        /* 2: the allocated count, 3: the block map, each flushed */
        if (m.nalloc != m.p.nalloc && (!vdi_pwrite32(parent, 0x184, m.nalloc) || !host_flush(parent))) {
            snprintf(err, errn, "cannot write the parent image's header"); ok = 0;
        }
        vdi_map_swap(m.newmap, m.p.nblocks);   /* to the file's order for the write, and back */
        int mw = ok && host_pwrite(parent, m.p.off_map, m.newmap, m.p.nblocks * 4);
        vdi_map_swap(m.newmap, m.p.nblocks);
        if (ok && (!mw || !host_flush(parent))) {
            snprintf(err, errn, "cannot write the parent image's block map"); ok = 0;
        }
        /* 4: slots no block uses any more go back to the host (a later
         * write takes them; disk_vdi.c finds them at open) */
        for (uint32_t b = 0; ok && b < m.p.nblocks; b++)
            if (m.pmap[b] < VDI_ZERO && m.newmap[b] >= VDI_ZERO)
                host_punch(parent, vd_at(&m.p, m.pmap[b]) - m.p.extra, (uint64_t)bs + m.p.extra);
        host_io_error();
    }
    free(blk); free(zero);
    vd_free(&m);
    return ok;
}

/* ------------------------------------------------------------ combine */
typedef struct {
    int n;
    uint64_t size, rawsize;   /* the disk's (the current image's); a raw base's file */
    uint32_t bs, nb;          /* the block size, the current image's block count */
    VdiHdr h[VDI_CHAIN_MAX];
    uint32_t *map[VDI_CHAIN_MAX];
} VdChain;
static void vd_chain_free(VdChain *c) { for (int k = 0; k < c->n; k++) free(c->map[k]); }
static int vd_chain_load(VdChain *c, const VdiLayer *l, int n, char *err, size_t errn)
{
    memset(c, 0, sizeof *c);
    if (n < 1 || n > VDI_CHAIN_MAX) { snprintf(err, errn, "a chain of %d images", n); return 0; }
    if (l[0].raw) { snprintf(err, errn, "the current image is not a VDI image"); return 0; }
    for (int k = 0; k < n; k++) {
        if (l[k].raw) {
            if (k != n - 1) { snprintf(err, errn, "a raw image above the base"); return 0; }
            c->rawsize = host_size(l[k].h);
            if (c->rawsize < c->size) { snprintf(err, errn, "the base image is smaller than the disk"); return 0; }
            break;
        }
        char what[40];
        snprintf(what, sizeof what, "image %d of the chain", k + 1);
        if (!vd_load(l[k].h, &c->h[k], &c->map[k], what, err, errn)) return 0;
        c->n = k + 1;
        const VdiHdr *h = &c->h[k];
        if (k == 0) { c->size = h->size; c->bs = h->bsize; c->nb = h->nblocks; }
        else if (h->bsize != c->bs) { snprintf(err, errn, "the images' block sizes differ; vslop cannot combine them"); return 0; }
        if (k < n - 1 && h->type != 4) { snprintf(err, errn, "%s is not a differencing image, but has a parent", what); return 0; }
        if (k == n - 1 && h->type == 4) { snprintf(err, errn, "the base image is a differencing image"); return 0; }
        if ((uint64_t)c->nb * c->bs < c->size) { snprintf(err, errn, "the current image's block map is short"); return 0; }
    }
    c->n = n;
    return 1;
}
/* where block b comes from: 1 = data at *off of layer *k, 0 = zeros */
static int vd_chain_src(const VdChain *c, const VdiLayer *l, uint32_t b, int *k, uint64_t *off)
{
    for (int i = 0; i < c->n; i++) {
        if (l[i].raw) {   /* the bottom: the file is the disk */
            *k = i; *off = (uint64_t)b * c->bs;
            return *off < c->rawsize;
        }
        uint32_t e = b < c->h[i].nblocks ? c->map[i][b] : VDI_FREE;
        if (e == VDI_FREE) continue;   /* the parent's */
        if (e == VDI_ZERO) return 0;
        *k = i; *off = vd_at(&c->h[i], e);
        return 1;
    }
    return 0;   /* free in a dynamic base: zeros */
}
int vdi_chain_need(const VdiLayer *l, int n, uint64_t *bytes, uint64_t *size, char *err, size_t errn)
{
    VdChain c;
    *bytes = *size = 0;
    int ok = vd_chain_load(&c, l, n, err, errn);
    for (uint32_t b = 0; ok && b < c.nb; b++) {
        int k = 0;
        uint64_t off = 0;
        if (vd_chain_src(&c, l, b, &k, &off)) *bytes += vd_len(c.size, c.bs, b);
    }
    if (ok) *size = c.size;
    vd_chain_free(&c);
    return ok;
}
static int vd_zero(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}
int vdi_combine(const VdiLayer *l, int n, HostFile out, int out_vdi, VdiProg *pg, char *err, size_t errn)
{
    VdChain c;
    VdiHdr oh;
    memset(&oh, 0, sizeof oh);
    uint32_t *omap = NULL, nalloc = 0;
    uint8_t *blk = NULL;
    int ok = vd_chain_load(&c, l, n, err, errn);
    if (ok && out_vdi) {
        const char *why = NULL;
        if (!vdi_header(out, &oh, &why) || why || oh.type != 1 || oh.nalloc || oh.extra)
            ok = 0, snprintf(err, errn, "the new image is not an empty dynamic VDI image");
        else if (oh.bsize != c.bs || oh.size != c.size || oh.nblocks != c.nb)
            ok = 0, snprintf(err, errn, "the new image's size or block size differs from the disk's");
        else if (!(omap = (uint32_t *)malloc((size_t)c.nb * 4 + 4))) ok = 0, snprintf(err, errn, "out of memory");
        else memset(omap, 0xFF, (size_t)c.nb * 4);
    } else if (ok && !host_truncate(out, c.size)) {
        ok = 0, snprintf(err, errn, "cannot make the new image %llu bytes%s", (unsigned long long)c.size,
                         host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    }
    if (ok && !(blk = (uint8_t *)malloc(c.bs))) ok = 0, snprintf(err, errn, "out of memory");
    for (uint32_t b = 0; ok && b < c.nb; b++) {
        int k = 0;
        uint64_t off = 0;
        uint32_t len = vd_len(c.size, c.bs, b);
        if (!len || !vd_chain_src(&c, l, b, &k, &off)) continue;
        if (!host_pread(l[k].h, off, blk, len)) { ok = 0; snprintf(err, errn, "cannot read image %d of the chain (block %u)", k + 1, b); break; }
        vd_prog(pg, len);
        if (vd_zero(blk, len)) continue;   /* zeros: a hole, or a free block */
        if (out_vdi) {
            if (len < c.bs) memset(blk + len, 0, c.bs - len);   /* a VDI block is whole in the file */
            ok = host_pwrite(out, vd_at(&oh, nalloc), blk, c.bs);
            omap[b] = nalloc++;
        } else {
            ok = host_pwrite(out, (uint64_t)b * c.bs, blk, len);
        }
        if (!ok) snprintf(err, errn, "cannot write the new image (block %u)%s", b, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    }
    if (ok && out_vdi) {   /* the data first, then the block map and the count: the image is whole only at the end */
        vdi_map_swap(omap, c.nb);
        ok = host_flush(out) && host_pwrite(out, oh.off_map, omap, c.nb * 4) && vdi_pwrite32(out, 0x184, nalloc);
        if (!ok) snprintf(err, errn, "cannot write the new image's block map%s", host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    }
    if (ok && !host_flush(out)) { ok = 0; snprintf(err, errn, "cannot flush the new image"); }
    free(blk); free(omap);
    vd_chain_free(&c);
    return ok;
}
