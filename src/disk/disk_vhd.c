/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_vhd.c - see disk_vhd.h. */
#include "disk/disk_vhd.h"

#define SEC 512u

static uint32_t vh_be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}
static uint64_t vh_be64(const uint8_t *p) { return (uint64_t)vh_be32(p) << 32 | vh_be32(p + 4); }
static void vh_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void vh_put64(uint8_t *p, uint64_t v) { vh_put32(p, (uint32_t)(v >> 32)); vh_put32(p + 4, (uint32_t)v); }
/* one's complement of the byte sum, the 4 bytes at skip counted as zero */
static uint32_t vh_sum(const uint8_t *p, size_t n, size_t skip)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++)
        if (i < skip || i >= skip + 4) s += p[i];
    return ~s;
}
static int vh_fail(char *err, size_t errn, const char *msg)
{
    snprintf(err, errn, "%s", msg);
    return 0;
}

int vhd_kind(const VhdIo *io)
{
    uint8_t h[SEC];
    if (io->size >= 8 && io->rd(io->ctx, 0, h, 8) && !memcmp(h, "vhdxfile", 8)) return 2;
    if (io->size >= SEC && io->rd(io->ctx, io->size - SEC, h, SEC) && !memcmp(h, "conectix", 8)) return 1;
    if (io->size >= SEC && io->rd(io->ctx, 0, h, 8) && !memcmp(h, "conectix", 8)) return 1;   /* a copy at 0, cut short */
    return 0;
}

/* [a, a + an) and [b, b + bn) overlap */
static int vh_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return a < b + bn && b < a + an; }
static int vh_cmp32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

#define VH_W2RU 0x57327275u   /* "W2ru": a relative Windows path, UTF-16LE */
#define VH_W2KU 0x57326B75u   /* "W2ku": an absolute one */
/* A differencing VHD's parent: its unique id, time stamp and locators
 * (dh: the checked dynamic header). Every locator inside the file, at
 * most VHD_LOC_BYTES, each kind once. */
static int vh_locators(Vhd *v, const uint8_t *dh, char *err, size_t errn)
{
    memcpy(v->puid, dh + 40, 16);
    v->pts = vh_be32(dh + 56);
    v->prel[0] = v->pabs[0] = 0;
    int seen = 0;
    uint8_t *b = (uint8_t *)malloc(VHD_LOC_BYTES);
    if (!b) return vh_fail(err, errn, "out of memory");
    int ok = 1;
    for (int i = 0; i < 8 && ok; i++) {
        const uint8_t *e = dh + 0x240 + 24 * i;
        uint32_t code = vh_be32(e), len = vh_be32(e + 8);
        uint64_t off = vh_be64(e + 16);
        int k = code == VH_W2RU ? 1 : code == VH_W2KU ? 2 : 0;
        if (!k || !len) continue;   /* none, or a kind vslop does not follow (Mac, the old ASCII ones) */
        if (seen & k) ok = vh_fail(err, errn, "the differencing VHD names a kind of parent locator twice (the file is damaged)");
        else if (len > VHD_LOC_BYTES || len % 2 || off < SEC || off > v->foot_off || v->foot_off - off < len)
            ok = vh_fail(err, errn, "a parent locator of the differencing VHD lies outside the file or is too long");
        else if (!v->io.rd(v->io.ctx, off, b, len)) ok = vh_fail(err, errn, "cannot read the differencing VHD's parent locator");
        else if (!utf16_path_to8(b, len / 2, k == 1 ? v->prel : v->pabs))
            ok = vh_fail(err, errn, "a parent locator of the differencing VHD is not a valid path");
        seen |= k;
    }
    free(b);
    if (ok && !v->prel[0] && !v->pabs[0]) ok = vh_fail(err, errn, "the differencing VHD names no Windows path to its parent");
    return ok;
}

/* The dynamic header and the BAT, checked (disk_vhd.h "Untrusted input"). */
static int vh_dynamic(Vhd *v, char *err, size_t errn)
{
    uint8_t dh[1024];
    uint64_t doff = vh_be64(v->foot + 16);
    if (doff % SEC || doff < SEC || doff > v->foot_off || v->foot_off - doff < sizeof dh)
        return vh_fail(err, errn, "the dynamic VHD's header offset is outside the file (the file is damaged)");
    if (!v->io.rd(v->io.ctx, doff, dh, sizeof dh)) return vh_fail(err, errn, "cannot read the dynamic VHD's header");
    if (memcmp(dh, "cxsparse", 8)) return vh_fail(err, errn, "the dynamic VHD has no dynamic header (the file is damaged)");
    if (vh_sum(dh, sizeof dh, 36) != vh_be32(dh + 36))
        return vh_fail(err, errn, "the dynamic VHD's header checksum does not match (the file is damaged)");
    if (vh_be32(dh + 24) >> 16 != 1) return vh_fail(err, errn, "the dynamic VHD's header is of a version vslop does not read");
    uint64_t bat = vh_be64(dh + 16);
    uint32_t entries = vh_be32(dh + 28), bs = vh_be32(dh + 32);
    if (bs < VHD_BS_MIN || bs > VHD_BS_MAX || (bs & (bs - 1)))
        return vh_fail(err, errn, "the VHD's block size is not one vslop reads (a power of two, 64 KB to 32 MB)");
    uint64_t need = (v->size + bs - 1) / bs;
    if (entries > VHD_BAT_MAX || need > entries) return vh_fail(err, errn, "the VHD's block table does not fit its size");
    v->nblk = (uint32_t)need;
    v->bsize = bs;
    v->bmp = (bs / SEC / 8 + SEC - 1) / SEC * SEC;
    uint64_t bat_bytes = (uint64_t)entries * 4;
    if (bat % SEC || bat < SEC || bat > v->foot_off || v->foot_off - bat < bat_bytes ||
        vh_overlap(bat, bat_bytes, doff, sizeof dh))
        return vh_fail(err, errn, "the VHD's block table is outside the file or on its header (the file is damaged)");
    v->bat_off = bat;
    v->doff = doff;
    if (v->diff && !vh_locators(v, dh, err, errn)) return 0;
    v->bat = (uint32_t *)malloc((size_t)v->nblk * 4 + 4);
    v->full = (uint8_t *)calloc((size_t)v->nblk + 1, 1);
    uint32_t *sorted = (uint32_t *)malloc((size_t)v->nblk * 4 + 4);
    if (!v->bat || !v->full || !sorted) { free(sorted); return vh_fail(err, errn, "out of memory"); }
    uint8_t *raw = (uint8_t *)v->bat;   /* read in place, then turned into host order */
    if (v->nblk && !v->io.rd(v->io.ctx, bat, raw, v->nblk * 4)) { free(sorted); return vh_fail(err, errn, "cannot read the VHD's block table"); }
    uint64_t span = (uint64_t)v->bmp + bs;
    uint32_t used = 0;
    int ok = 1;
    for (uint32_t i = 0; i < v->nblk && ok; i++) {
        uint32_t e = vh_be32(raw + (size_t)i * 4);
        v->bat[i] = e;
        if (e == VHD_FREE) continue;
        uint64_t at = (uint64_t)e * SEC;
        if (at < SEC || at > v->foot_off || v->foot_off - at < span || vh_overlap(at, span, doff, sizeof dh) ||
            vh_overlap(at, span, bat, bat_bytes))
            ok = vh_fail(err, errn, "a block of the VHD lies outside the file or on its headers (the file is damaged)");
        sorted[used++] = e;
    }
    if (ok && used > 1) {   /* no two blocks share bytes: a write to one would change the other */
        qsort(sorted, used, 4, vh_cmp32);
        for (uint32_t i = 1; i < used && ok; i++)
            if ((uint64_t)(sorted[i] - sorted[i - 1]) * SEC < span)
                ok = vh_fail(err, errn, "two blocks of the VHD overlap (the file is damaged)");
    }
    free(sorted);
    return ok;
}

static int vh_flush(const Vhd *v) { return !v->io.flush || v->io.flush(v->io.ctx); }
static int vh_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}
/* The last sector (v->foot) is no footer. All zeros: the host stopped after
 * the file had grown and before the footer written there reached the drive;
 * a dynamic VHD's copy at 0 is then the footer (v->foot). 1 = it is used. */
static int vh_copy(Vhd *v)
{
    uint8_t c[SEC];
    if (!vh_zero(v->foot, SEC) || !v->io.rd(v->io.ctx, 0, c, SEC) || memcmp(c, "conectix", 8) ||
        vh_sum(c, SEC, 64) != vh_be32(c + 64) || (vh_be32(c + 60) != 3 && vh_be32(c + 60) != 4)) return 0;
    memcpy(v->foot, c, SEC);
    return 1;
}

Vhd *vhd_open_io(const VhdIo *io, int ro, char *err, size_t errn) { return vhd_open_io2(io, ro, 0, err, errn); }
Vhd *vhd_open_io2(const VhdIo *io, int ro, unsigned flags, char *err, size_t errn)
{
    err[0] = 0;
    int k = vhd_kind(io);
    if (!k) return NULL;
    if (k == 2) { vh_fail(err, errn, "it is a VHDX image: vslop's own engine reads VHD, not VHDX (convert it to VHD or VDI)"); return NULL; }
    Vhd *v = (Vhd *)calloc(1, sizeof *v);
    if (!v) { vh_fail(err, errn, "out of memory"); return NULL; }
    v->io = *io;
    v->ro = ro;
    int ok = 1, copy = 0;
    if (io->size < SEC || !io->rd(io->ctx, io->size - SEC, v->foot, SEC) ||
        (memcmp(v->foot, "conectix", 8) && !(copy = vh_copy(v))))
        ok = vh_fail(err, errn, "the VHD's footer at its end is missing (the file is cut short or damaged)");
    else if (vh_sum(v->foot, SEC, 64) != vh_be32(v->foot + 64))
        ok = vh_fail(err, errn, "the VHD's footer checksum does not match (the file is damaged)");
    if (ok) {
        uint32_t type = vh_be32(v->foot + 60);
        v->size = vh_be64(v->foot + 48);
        v->foot_off = copy ? io->size : io->size - SEC;   /* the copy: the footer's place is after the file's zeros */
        if (vh_be32(v->foot + 12) >> 16 != 1) ok = vh_fail(err, errn, "the VHD is of a format version vslop does not read");
        else if (type == 4 && !(flags & VHD_ALLOW_PARENT))
            ok = vh_fail(err, errn, "it is a differencing VHD (built on a parent disk), opened here only as a disk's image");
        else if (type != 2 && type != 3 && type != 4) ok = vh_fail(err, errn, "the VHD's disk type is not fixed, dynamic or differencing");
        else if (!v->size || v->size % SEC || v->size > VHD_MAX_BYTES)
            ok = vh_fail(err, errn, "the VHD's size is not whole sectors of at most 2040 GB");
        else if (v->foot[84] && !ro)
            ok = vh_fail(err, errn, "the VHD is marked as part of a saved Hyper-V state: resume or discard that state first");
        else if (type == 2) {
            if (v->size > v->foot_off) ok = vh_fail(err, errn, "the fixed VHD is smaller than its footer says (the file is cut short)");
        } else {
            v->dyn = 1;
            v->diff = type == 4;
            if (io->size % SEC) ok = vh_fail(err, errn, "the dynamic VHD is not whole sectors long (the file is damaged)");
            else ok = vh_dynamic(v, err, errn);
        }
        if (ok && copy && !ro && (!io->wr(io->ctx, v->foot_off, v->foot, SEC) || !vh_flush(v)))
            ok = vh_fail(err, errn, "cannot write the VHD's lost footer again");
    }
    if (!ok) { vhd_free(v); return NULL; }
    return v;
}

void vhd_free(Vhd *v)
{
    if (!v) return;
    free(v->bat);
    free(v->full);
    free(v);
}

/* Every sector of block b present (its bitmap all ones)? Learned once. -1 = cannot read */
static int vh_full(Vhd *v, uint32_t b, uint8_t *bm)
{
    if (v->full[b]) return 1;
    if (!v->io.rd(v->io.ctx, (uint64_t)v->bat[b] * SEC, bm, v->bmp)) return -1;
    uint32_t bytes = v->bsize / SEC / 8;
    for (uint32_t i = 0; i < bytes; i++) if (bm[i] != 0xFF) return 0;
    v->full[b] = 1;
    return 1;
}
static int vh_bit(const uint8_t *bm, uint32_t s) { return bm[s / 8] >> (7 - s % 8) & 1; }

int vhd_read(Vhd *v, uint64_t off, uint8_t *buf, uint32_t n)
{
    if (off > v->size || n > v->size - off) return 0;
    if (!v->dyn) return v->io.rd(v->io.ctx, off, buf, n);
    uint8_t *bm = NULL;
    int ok = 1;
    while (n && ok) {
        uint32_t b = (uint32_t)(off / v->bsize), in = (uint32_t)(off % v->bsize);
        uint32_t k = v->bsize - in < n ? v->bsize - in : n;
        uint32_t e = v->bat[b];
        if (e == VHD_FREE) {
            if (v->diff) { if (!v->prd || !v->prd(v->pctx, off, buf, k)) { free(bm); return 0; } }
            else memset(buf, 0, k);
        } else {
            if (!bm && !v->full[b] && !(bm = (uint8_t *)malloc(v->bmp))) return 0;
            int full = vh_full(v, b, bm);
            ok = full >= 0 && v->io.rd(v->io.ctx, (uint64_t)e * SEC + v->bmp + in, buf, k);
            for (uint32_t s = in / SEC; ok && !full && s <= (in + k - 1) / SEC; s++) {
                if (vh_bit(bm, s)) continue;   /* absent: zeros (the parent's), whatever the file has there */
                uint32_t a = s * SEC > in ? s * SEC - in : 0, z = (s + 1) * SEC - in;
                if (z > k) z = k;
                if (!v->diff) memset(buf + a, 0, z - a);
                else ok = v->prd && v->prd(v->pctx, off + a, buf + a, z - a);
            }
        }
        off += k; buf += k; n -= k;
    }
    free(bm);
    return ok;
}

/* A new block b holding data (k bytes at in) at the footer's place (disk_vhd.h, crash safety). */
static int vh_alloc(Vhd *v, uint32_t b, uint32_t in, const uint8_t *data, uint32_t k)
{
    uint64_t at = v->foot_off, span = (uint64_t)v->bmp + v->bsize, nf = at + span;
    if (nf / SEC > UINT32_MAX) return 0;   /* the BAT counts sectors in 32 bits */
    uint8_t *blk = (uint8_t *)calloc(1, (size_t)span);
    if (!blk) return 0;
    memset(blk, 0xFF, v->bmp);
    if (v->diff) {   /* the rest of the block as it read: the parent's */
        uint64_t at0 = (uint64_t)b * v->bsize, m = v->size - at0 < v->bsize ? v->size - at0 : v->bsize;
        if (!v->prd || !v->prd(v->pctx, at0, blk + v->bmp, (uint32_t)m)) { free(blk); return 0; }
    }
    memcpy(blk + v->bmp + in, data, k);
    if (!v->io.wr(v->io.ctx, nf, v->foot, SEC)) {   /* 1: the footer, after the new block */
        if (v->io.trunc) v->io.trunc(v->io.ctx, at + SEC);
        free(blk);
        return 0;
    }
    v->foot_off = nf;   /* the file ends there now, whatever follows */
    int ok = v->io.wr(v->io.ctx, at, blk, (uint32_t)span);   /* 2: bitmap and data */
    free(blk);
    uint8_t e[4];
    vh_put32(e, (uint32_t)(at / SEC));
    if (!ok || !v->io.wr(v->io.ctx, v->bat_off + (uint64_t)b * 4, e, 4)) return 0;   /* 3: the BAT entry */
    v->bat[b] = (uint32_t)(at / SEC);
    v->full[b] = 1;
    return 1;
}
/* A write into stored block b whose bitmap may have clear bits: data, then the bits. */
static int vh_into(Vhd *v, uint32_t b, uint32_t in, const uint8_t *data, uint32_t k)
{
    uint64_t base = (uint64_t)v->bat[b] * SEC;
    if (v->full[b]) return v->io.wr(v->io.ctx, base + v->bmp + in, data, k);
    uint8_t *bm = (uint8_t *)malloc(v->bmp);
    int full = bm ? vh_full(v, b, bm) : -1;
    int ok = full >= 0 && v->io.wr(v->io.ctx, base + v->bmp + in, data, k);
    if (ok && !full) {
        for (uint32_t s = in / SEC; s < (in + k) / SEC; s++) bm[s / 8] = (uint8_t)(bm[s / 8] | 0x80u >> (s % 8));
        uint32_t s0 = in / SEC / 8 / SEC * SEC, s1 = ((in + k) / SEC / 8 / SEC + 1) * SEC;   /* the bitmap's sectors touched */
        if (s1 > v->bmp) s1 = v->bmp;
        ok = v->io.wr(v->io.ctx, base + s0, bm + s0, s1 - s0);
    }
    free(bm);
    return ok;
}

int vhd_write(Vhd *v, uint64_t off, const uint8_t *buf, uint32_t n)
{
    if (v->ro || off > v->size || n > v->size - off || off % SEC || n % SEC) return 0;
    if (!v->dyn) return v->io.wr(v->io.ctx, off, buf, n);
    while (n) {
        uint32_t b = (uint32_t)(off / v->bsize), in = (uint32_t)(off % v->bsize);
        uint32_t k = v->bsize - in < n ? v->bsize - in : n;
        if (!(v->bat[b] == VHD_FREE ? vh_alloc(v, b, in, buf, k) : vh_into(v, b, in, buf, k))) return 0;
        off += k; buf += k; n -= k;
    }
    return 1;
}

/* ------------------------------------------------------------ differencing VHDs */
void vhd_set_parent(Vhd *v, int (*rd)(void *ctx, uint64_t off, void *buf, uint32_t n), void *ctx)
{
    v->prd = rd;
    v->pctx = ctx;
}
int vhd_extent(const Vhd *v, uint64_t off, uint64_t *len)
{
    *len = 0;
    if (off >= v->size) return 0;
    if (!v->dyn) { *len = v->size - off; return 1; }
    uint64_t end = (off / v->bsize + 1) * v->bsize;
    *len = (end < v->size ? end : v->size) - off;
    return v->bat[off / v->bsize] != VHD_FREE;
}
/* vslop's differencing VHD: two header slots, each with its two locators */
#define VH_HDR_A   512u
#define VH_HDR_B   1536u
#define VH_LOC_A   2560u                       /* slot A: W2ru, then W2ku, VHD_LOC_BYTES each */
#define VH_LOC_B   (VH_LOC_A + 2 * VHD_LOC_BYTES)
#define VH_BAT     (VH_LOC_B + 2 * VHD_LOC_BYTES)
/* the dynamic header dh's parent fields and locators for slot (0 A, 1 B);
 * the locators' data into loc (2 * VHD_LOC_BYTES) */
static int vh_parent_fields(uint8_t *dh, int slot, const uint8_t puid[16], uint32_t pts, const char *rel, const char *abs,
                            uint8_t *loc, char *err, size_t errn)
{
    static uint8_t u[2][2 * UTF16_PATH_UNITS];
    int n[2] = { rel && rel[0] ? utf16_path_from8(rel, u[0]) : 0, abs && abs[0] ? utf16_path_from8(abs, u[1]) : 0 };
    if (n[0] < 0 || n[1] < 0 || (!n[0] && !n[1]))
        return vh_fail(err, errn, "the parent's path cannot be written into a VHD (at most 1024 characters, no control characters)");
    memcpy(dh + 40, puid, 16);
    vh_put32(dh + 56, pts);
    memset(dh + 0x40, 0, 512 + 8 * 24);
    /* the parent's name: the last part of a path, UTF-16 big-endian, at most 256 units */
    int src = n[0] ? 0 : 1, from = 0;
    for (int i = 0; i < n[src]; i++) {
        uint16_t c = (uint16_t)(u[src][2 * i] | u[src][2 * i + 1] << 8);
        if (c == '\\' || c == '/') from = i + 1;
    }
    for (int i = from, o = 0; i < n[src] && o < 256; i++, o++) {
        dh[0x40 + 2 * o] = u[src][2 * i + 1];
        dh[0x40 + 2 * o + 1] = u[src][2 * i];
    }
    memset(loc, 0, 2 * VHD_LOC_BYTES);
    uint64_t base = slot ? VH_LOC_B : VH_LOC_A;
    for (int k = 0, e = 0; k < 2; k++) {
        if (!n[k]) continue;
        uint8_t *ent = dh + 0x240 + 24 * e++;
        vh_put32(ent, k ? VH_W2KU : VH_W2RU);
        vh_put32(ent + 4, VHD_LOC_BYTES);   /* the space, in bytes, as Windows writes it */
        vh_put32(ent + 8, (uint32_t)n[k] * 2);
        vh_put64(ent + 16, base + (uint64_t)k * VHD_LOC_BYTES);
        memcpy(loc + (size_t)k * VHD_LOC_BYTES, u[k], (size_t)n[k] * 2);
    }
    vh_put32(dh + 36, 0);
    vh_put32(dh + 36, vh_sum(dh, 1024, 36));
    return 1;
}
int vhd_build_diff(uint64_t size, uint32_t bsize, const uint8_t puid[16], uint32_t pts, const char *rel, const char *abs,
                   const uint8_t id[16], uint32_t timestamp, uint8_t **out, size_t *n, char *err, size_t errn)
{
    *out = NULL;
    *n = 0;
    if (!bsize) bsize = VHD_BLOCK;
    if (bsize < VHD_BS_MIN || bsize > VHD_BS_MAX || (bsize & (bsize - 1))) return vh_fail(err, errn, "a VHD block is 64 KB to 32 MB, a power of two");
    if (!size || size % SEC || size > VHD_MAX_BYTES) return vh_fail(err, errn, "a VHD is whole sectors of at most 2040 GB");
    uint64_t entries = (size + bsize - 1) / bsize, bat_bytes = (entries * 4 + SEC - 1) / SEC * SEC;
    if (entries > VHD_BAT_MAX) return vh_fail(err, errn, "too many blocks for a VHD");
    size_t total = (size_t)(VH_BAT + bat_bytes + SEC);
    uint8_t *f = (uint8_t *)calloc(1, total);
    if (!f) return vh_fail(err, errn, "out of memory");
    uint8_t foot[SEC];
    vhd_footer(foot, size, id, timestamp);
    vh_put32(foot + 60, 4);   /* differencing */
    vh_put32(foot + 64, 0);
    vh_put32(foot + 64, vh_sum(foot, SEC, 64));
    memcpy(f, foot, SEC);
    memcpy(f + total - SEC, foot, SEC);
    uint8_t *dh = f + VH_HDR_A;
    memcpy(dh, "cxsparse", 8);
    vh_put64(dh + 8, ~0ull);
    vh_put64(dh + 16, VH_BAT);
    vh_put32(dh + 24, 0x00010000);
    vh_put32(dh + 28, (uint32_t)entries);
    vh_put32(dh + 32, bsize);
    if (!vh_parent_fields(dh, 0, puid, pts, rel, abs, f + VH_LOC_A, err, errn)) { free(f); return 0; }
    memset(f + VH_BAT, 0xFF, (size_t)entries * 4);   /* no block stored: all the parent's */
    *out = f;
    *n = total;
    return 1;
}
int vhd_relink(Vhd *v, const uint8_t puid[16], uint32_t pts, const char *rel, const char *abs, char *err, size_t errn)
{
    if (!v->diff || v->ro) return vh_fail(err, errn, "it is not a differencing VHD open for writing");
    if ((v->doff != VH_HDR_A && v->doff != VH_HDR_B) || v->bat_off < VH_BAT)
        return vh_fail(err, errn, "it is not one of vslop's differencing VHDs (no room for a second header)");
    int slot = v->doff == VH_HDR_A;   /* the one not in use */
    uint8_t dh[1024], *loc = (uint8_t *)malloc(2 * VHD_LOC_BYTES);
    if (!loc) return vh_fail(err, errn, "out of memory");
    int ok = v->io.rd(v->io.ctx, v->doff, dh, sizeof dh) || vh_fail(err, errn, "cannot read its header");
    ok = ok && vh_parent_fields(dh, slot, puid, pts, rel, abs, loc, err, errn);
    /* 1: the new header and locators where nothing reads them yet */
    ok = ok && ((v->io.wr(v->io.ctx, slot ? VH_LOC_B : VH_LOC_A, loc, 2 * VHD_LOC_BYTES) &&
                 v->io.wr(v->io.ctx, slot ? VH_HDR_B : VH_HDR_A, dh, sizeof dh) &&
                 (!v->io.flush || v->io.flush(v->io.ctx))) || vh_fail(err, errn, "cannot write it"));
    free(loc);
    if (!ok) return 0;
    /* 2: the footer names it: one sector at the end, then the copy at 0 */
    uint8_t foot[SEC];
    memcpy(foot, v->foot, SEC);
    vh_put64(foot + 16, slot ? VH_HDR_B : VH_HDR_A);
    vh_put32(foot + 64, 0);
    vh_put32(foot + 64, vh_sum(foot, SEC, 64));
    if (!v->io.wr(v->io.ctx, v->foot_off, foot, SEC) || (v->io.flush && !v->io.flush(v->io.ctx)))
        return vh_fail(err, errn, "cannot write its footer");
    memcpy(v->foot, foot, SEC);
    v->doff = slot ? VH_HDR_B : VH_HDR_A;
    memcpy(v->puid, puid, 16);
    v->pts = pts;
    snprintf(v->prel, sizeof v->prel, "%s", rel ? rel : "");
    snprintf(v->pabs, sizeof v->pabs, "%s", abs ? abs : "");
    if (!v->io.wr(v->io.ctx, 0, foot, SEC) || (v->io.flush && !v->io.flush(v->io.ctx)))
        return vh_fail(err, errn, "cannot write its footer's copy");
    return 1;
}

/* ------------------------------------------------------------ growing (disk_vhd.h) */
/* [off, off + n) of the file, outside the disk so far: zeros, written only where it is not */
static int vh_clear(Vhd *v, uint64_t off, uint64_t n)
{
    uint8_t *b = (uint8_t *)malloc(65536);
    int ok = b != NULL;
    for (uint32_t k; ok && n; off += k, n -= k) {
        k = n < 65536 ? (uint32_t)n : 65536;
        ok = v->io.rd(v->io.ctx, off, b, k);
        if (!ok || vh_zero(b, k)) continue;
        memset(b, 0, k);
        ok = v->io.wr(v->io.ctx, off, b, k);
    }
    free(b);
    return ok;
}
/* v's footer for a disk of size bytes */
static void vh_foot_for(const Vhd *v, uint64_t size, uint8_t f[SEC])
{
    uint8_t g[SEC];
    static const uint8_t none[16];
    vhd_footer(g, size, none, 0);
    memcpy(f, v->foot, SEC);
    vh_put64(f + 48, size);
    memcpy(f + 56, g + 56, 4);
    /* these creators' files take their size from the geometry in some
     * readers (qemu-img), which can only say it roughly */
    if (!memcmp(f + 28, "vpc ", 4) || !memcmp(f + 28, "vs  ", 4) || !memcmp(f + 28, "qemu", 4)) memcpy(f + 28, "win ", 4);
    vh_put32(f + 64, 0);
    vh_put32(f + 64, vh_sum(f, SEC, 64));
}
static int vh_wfail(char *err, size_t errn) { return vh_fail(err, errn, "cannot write it; the disk is whole, at its old size"); }

static int vh_grow_fixed(Vhd *v, uint64_t bytes, char *err, size_t errn)
{
    uint64_t old = v->foot_off;
    if (old % SEC || old - v->size > (1u << 20))
        return vh_fail(err, errn, "the fixed VHD has other data between the disk and its footer, which vslop does not move");
    uint8_t f[SEC], z[SEC];
    vh_foot_for(v, bytes, f);
    uint64_t nf = bytes > old ? bytes : old;
    if (!vh_clear(v, v->size, old - v->size) || !vh_flush(v)) return vh_wfail(err, errn);
    if (!v->io.wr(v->io.ctx, nf, f, SEC) || !vh_flush(v)) {
        if (nf == old) v->io.wr(v->io.ctx, old, v->foot, SEC);
        else if (v->io.trunc) v->io.trunc(v->io.ctx, old + SEC);
        return vh_wfail(err, errn);
    }
    memcpy(v->foot, f, SEC);
    v->foot_off = nf;
    v->size = bytes;
    /* the old footer is now a sector of the new space: zeros, as the rest (a failure leaves only that) */
    memset(z, 0, SEC);
    if (nf != old && v->io.wr(v->io.ctx, old, z, SEC)) vh_flush(v);
    return 1;
}

/* The blocks in [lo, hi) - the bigger table's place - moved to the end of
 * the file. The footer goes behind them first; each block's table entry
 * changes only when all copies are on the drive. */
static int vh_clear_way(Vhd *v, uint64_t lo, uint64_t hi, char *err, size_t errn)
{
    uint64_t span = (uint64_t)v->bmp + v->bsize, old = v->foot_off, to = old > hi ? old : hi;
    uint32_t n = 0, k = 0;
    for (uint32_t i = 0; i < v->nblk; i++)
        n += v->bat[i] != VHD_FREE && vh_overlap((uint64_t)v->bat[i] * SEC, span, lo, hi - lo);
    uint64_t nf = to + n * span;
    if (nf == old) return 1;
    if (nf / SEC > UINT32_MAX) return vh_fail(err, errn, "the VHD's file would be larger than the format allows (2 TB)");
    uint8_t *b = (uint8_t *)malloc((size_t)span);
    if (!b) return vh_fail(err, errn, "out of memory");
    if (!v->io.wr(v->io.ctx, nf, v->foot, SEC)) {
        if (v->io.trunc) v->io.trunc(v->io.ctx, old + SEC);
        free(b);
        return vh_wfail(err, errn);
    }
    v->foot_off = nf;   /* the file ends there now, whatever follows */
    int ok = vh_flush(v);
    for (uint32_t i = 0; ok && i < v->nblk && k < n; i++) {
        uint64_t at = (uint64_t)v->bat[i] * SEC;
        if (v->bat[i] == VHD_FREE || !vh_overlap(at, span, lo, hi - lo)) continue;
        ok = v->io.rd(v->io.ctx, at, b, (uint32_t)span) && v->io.wr(v->io.ctx, to + k++ * span, b, (uint32_t)span);
    }
    free(b);
    ok = ok && vh_flush(v);
    k = 0;
    for (uint32_t i = 0; ok && i < v->nblk && k < n; i++) {
        if (v->bat[i] == VHD_FREE || !vh_overlap((uint64_t)v->bat[i] * SEC, span, lo, hi - lo)) continue;
        uint8_t e[4];
        uint32_t sec = (uint32_t)((to + k++ * span) / SEC);
        vh_put32(e, sec);
        if ((ok = v->io.wr(v->io.ctx, v->bat_off + (uint64_t)i * 4, e, 4))) v->bat[i] = sec;
    }
    return (ok && vh_flush(v)) || vh_wfail(err, errn);
}

void vhd_footer_fixed(uint8_t f[512], uint64_t size, const uint8_t id[16], uint32_t timestamp)
{
    vhd_footer(f, size, id, timestamp);
    vh_put64(f + 16, ~0ull);
    vh_put32(f + 60, 2);
    vh_put32(f + 64, 0);
    vh_put32(f + 64, vh_sum(f, SEC, 64));
}
int vhd_grow(Vhd *v, uint64_t bytes, char *err, size_t errn)
{
    err[0] = 0;
    if (v->ro) return vh_fail(err, errn, "it is open read-only");
    if (v->diff) return vh_fail(err, errn, "it is a differencing VHD (built on a parent disk)");
    if (bytes < v->size) return vh_fail(err, errn, "a disk is made larger, never smaller");
    if (bytes % SEC || bytes > VHD_MAX_BYTES) return vh_fail(err, errn, "a VHD holds at most 2040 GB (a VHDX holds more)");
    if (!v->dyn) return bytes == v->size || vh_grow_fixed(v, bytes, err, errn);
    uint8_t dh[SEC * 2], f[SEC], c[SEC];
    if (!v->io.rd(v->io.ctx, v->doff, dh, sizeof dh) || !v->io.rd(v->io.ctx, 0, c, SEC)) return vh_fail(err, errn, "cannot read its header");
    if (bytes == v->size)   /* a resize stopped between the two footers: finished here */
        return !memcmp(c, v->foot, SEC) || (v->io.wr(v->io.ctx, 0, v->foot, SEC) && vh_flush(v)) || vh_wfail(err, errn);
    uint64_t need = (bytes + v->bsize - 1) / v->bsize;
    uint32_t have = vh_be32(dh + 28);
    if (memcmp(dh, "cxsparse", 8) || vh_sum(dh, sizeof dh, 36) != vh_be32(dh + 36) || have < v->nblk)
        return vh_fail(err, errn, "its header has changed since it was opened");
    if (need > VHD_BAT_MAX) return vh_fail(err, errn, "the VHD's blocks are too small for that size (vslop clone into a VHDX has room)");
    uint32_t nb = (uint32_t)need, tail = (uint32_t)((need * 4 + SEC - 1) / SEC * SEC - (uint64_t)v->nblk * 4);
    uint64_t lo = v->bat_off + ((uint64_t)have * 4 + SEC - 1) / SEC * SEC, hi = v->bat_off + (need * 4 + SEC - 1) / SEC * SEC;
    if (hi > lo && vh_overlap(lo, hi - lo, v->doff, sizeof dh))
        return vh_fail(err, errn, "the VHD's header follows its block table, which has no room to grow (vslop clone makes a copy that has)");
    /* all the memory first: from here on only the file can fail */
    uint32_t *bat = (uint32_t *)malloc((size_t)nb * 4);
    uint8_t *full = (uint8_t *)calloc((size_t)nb + 1, 1), *ff = (uint8_t *)malloc(tail ? tail : 1);
    int ok = bat && full && ff;
    if (!ok) vh_fail(err, errn, "out of memory");
    else memset(ff, 0xFF, tail);
    if (ok && hi > lo) ok = vh_clear_way(v, lo, hi, err, errn);
    /* the last block's part past the old end: zeros */
    uint32_t in = (uint32_t)(v->size % v->bsize), last = v->nblk - 1;
    if (ok && in && v->bat[last] != VHD_FREE)
        ok = vh_clear(v, (uint64_t)v->bat[last] * SEC + v->bmp + in, v->bsize - in) || vh_wfail(err, errn);
    /* the table's new entries, not counted yet: no block */
    if (ok) ok = (!tail || v->io.wr(v->io.ctx, v->bat_off + (uint64_t)v->nblk * 4, ff, tail)) && vh_flush(v) ? 1 : vh_wfail(err, errn);
    if (ok && nb > have) {   /* the header counts them: its first sector, one write */
        uint8_t was[SEC];
        memcpy(was, dh, SEC);
        vh_put32(dh + 28, nb);
        vh_put32(dh + 36, 0);
        vh_put32(dh + 36, vh_sum(dh, sizeof dh, 36));
        if (!v->io.wr(v->io.ctx, v->doff, dh, SEC) || !vh_flush(v)) {
            v->io.wr(v->io.ctx, v->doff, was, SEC);
            ok = vh_wfail(err, errn);
        }
    }
    if (ok) {   /* the size: the copy at 0, then the footer at the end, which is what counts */
        vh_foot_for(v, bytes, f);
        if (!v->io.wr(v->io.ctx, 0, f, SEC) || !vh_flush(v) || !v->io.wr(v->io.ctx, v->foot_off, f, SEC) || !vh_flush(v)) {
            v->io.wr(v->io.ctx, v->foot_off, v->foot, SEC);
            v->io.wr(v->io.ctx, 0, c, SEC);
            ok = vh_wfail(err, errn);
        }
    }
    if (ok) {
        memcpy(bat, v->bat, (size_t)v->nblk * 4);
        for (uint32_t i = v->nblk; i < nb; i++) bat[i] = VHD_FREE;
        memcpy(full, v->full, v->nblk);
        free(v->bat); free(v->full);
        v->bat = bat; v->full = full;
        bat = NULL; full = NULL;
        v->nblk = nb;
        v->size = bytes;
        memcpy(v->foot, f, SEC);
    }
    free(bat); free(full); free(ff);
    return ok;
}

/* vhd_attach(), vhd_rw(), vhd_rebind(), vhd_detach(): disk_chain.c (a VHD may be the top of a chain) */
