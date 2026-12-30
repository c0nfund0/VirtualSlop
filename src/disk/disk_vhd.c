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

Vhd *vhd_open_io(const VhdIo *io, int ro, char *err, size_t errn)
{
    err[0] = 0;
    int k = vhd_kind(io);
    if (!k) return NULL;
    if (k == 2) { vh_fail(err, errn, "it is a VHDX image: vslop's own engine reads VHD, not VHDX (convert it to VHD or VDI)"); return NULL; }
    Vhd *v = (Vhd *)calloc(1, sizeof *v);
    if (!v) { vh_fail(err, errn, "out of memory"); return NULL; }
    v->io = *io;
    v->ro = ro;
    int ok = 1;
    if (io->size < SEC || !io->rd(io->ctx, io->size - SEC, v->foot, SEC) || memcmp(v->foot, "conectix", 8))
        ok = vh_fail(err, errn, "the VHD's footer at its end is missing (the file is cut short or damaged)");
    else if (vh_sum(v->foot, SEC, 64) != vh_be32(v->foot + 64))
        ok = vh_fail(err, errn, "the VHD's footer checksum does not match (the file is damaged)");
    if (ok) {
        uint32_t type = vh_be32(v->foot + 60);
        v->size = vh_be64(v->foot + 48);
        v->foot_off = io->size - SEC;
        if (vh_be32(v->foot + 12) >> 16 != 1) ok = vh_fail(err, errn, "the VHD is of a format version vslop does not read");
        else if (type == 4) ok = vh_fail(err, errn, "it is a differencing VHD (built on a parent disk): not read yet; merge it first");
        else if (type != 2 && type != 3) ok = vh_fail(err, errn, "the VHD's disk type is not fixed or dynamic");
        else if (!v->size || v->size % SEC || v->size > VHD_MAX_BYTES)
            ok = vh_fail(err, errn, "the VHD's size is not whole sectors of at most 2040 GB");
        else if (v->foot[84] && !ro)
            ok = vh_fail(err, errn, "the VHD is marked as part of a saved Hyper-V state: resume or discard that state first");
        else if (type == 2) {
            if (v->size > v->foot_off) ok = vh_fail(err, errn, "the fixed VHD is smaller than its footer says (the file is cut short)");
        } else {
            v->dyn = 1;
            if (io->size % SEC) ok = vh_fail(err, errn, "the dynamic VHD is not whole sectors long (the file is damaged)");
            else ok = vh_dynamic(v, err, errn);
        }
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
            memset(buf, 0, k);
        } else {
            if (!bm && !v->full[b] && !(bm = (uint8_t *)malloc(v->bmp))) return 0;
            int full = vh_full(v, b, bm);
            ok = full >= 0 && v->io.rd(v->io.ctx, (uint64_t)e * SEC + v->bmp + in, buf, k);
            for (uint32_t s = in / SEC; ok && !full && s <= (in + k - 1) / SEC; s++) {
                if (vh_bit(bm, s)) continue;   /* absent: zeros, whatever the file has there */
                uint32_t a = s * SEC > in ? s * SEC - in : 0, z = (s + 1) * SEC - in;
                if (z > k) z = k;
                memset(buf + a, 0, z - a);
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

/* ------------------------------------------------------------ the disk layer */
typedef struct { HostFile h; } VhFile;
static int vh_hrd(void *c, uint64_t off, void *buf, uint32_t n) { return host_pread(((VhFile *)c)->h, off, buf, n); }
static int vh_hwr(void *c, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(((VhFile *)c)->h, off, buf, n); }
/* (host_io_error() is left to the caller: the failed write's reason, a full drive, decides the hold) */
static int vh_htrunc(void *c, uint64_t size) { return host_truncate(((VhFile *)c)->h, size); }

int vhd_file_is(HostFile f)
{
    VhFile vf = { f };
    VhdIo io = { &vf, vh_hrd, vh_hwr, NULL, host_size(f) };
    int k = vhd_kind(&io);
    host_io_error();
    return k != 0;
}

int vhd_attach(Disk *d, char *err, size_t errn)
{
    VhFile *vf = (VhFile *)calloc(1, sizeof *vf);
    if (!vf) { snprintf(err, errn, "out of memory"); return -1; }
    vf->h = d->h;
    VhdIo io = { vf, vh_hrd, vh_hwr, vh_htrunc, host_size(d->h) };
    Vhd *v = vhd_open_io(&io, d->ro, err, errn);
    host_io_error();
    if (!v) { free(vf); return err[0] ? -1 : 0; }
    v->file = vf;
    d->vhd = v;
    d->nsec = v->size / d->ssz;
    return 1;
}
void vhd_rebind(Disk *d) { if (d->vhd) ((VhFile *)d->vhd->file)->h = d->h; }
void vhd_detach(Disk *d)
{
    if (!d->vhd) return;
    free(d->vhd->file);
    vhd_free(d->vhd);
    d->vhd = NULL;
}
int vhd_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    Vhd *v = d->vhd;
    if (!wr) return vhd_read(v, off, buf, n);
    int ok = vhd_write(v, off, buf, n);
    d->fsize = v->foot_off + SEC;   /* disk_reopen() knows the file by its size */
    return ok;
}
