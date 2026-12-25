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

/* type 4 (differencing: parent_uuid set) or 1 (dynamic: parent_uuid NULL) */
static int vd_create(const char *path, uint64_t size, const uint8_t *parent_uuid, const uint8_t *parent_modify,
                     const uint8_t uuid[16], char *err, size_t errn)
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
    if (!vdi_uuid_new(modify)) { free(b); snprintf(err, errn, "no random numbers from the host"); return 0; }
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
    return vd_create(path, size, parent_uuid, parent_modify, uuid, err, errn);
}
int vdi_create_dynamic(const char *path, uint64_t size, const uint8_t uuid[16], char *err, size_t errn)
{
    return vd_create(path, size, NULL, NULL, uuid, err, errn);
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

int vdi_merge(HostFile child, HostFile parent, int parent_raw, char *err, size_t errn)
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
