/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * disk_vdi.h - VirtualBox disk images (.vdi), read and written in place.
 *
 * Included by vslop_core.h; disk_open() recognises the format and disk_rw()
 * comes here, so a VirtualBox VM's disk boots without converting it.
 *
 * Layout (VDI 1.1): a 512-byte header (pre-header with signature BEDA107Fh at
 * 40h, then: image type at 4Ch (1 dynamic, 2 fixed, 4 differencing), block
 * map offset at 154h, data offset at 158h, disk size at 170h, block size at
 * 178h (normally 1 MB), extra bytes per block at 17Ch, block counts at 180h
 * and 184h), then the block map: one 32-bit entry per block of the virtual
 * disk, giving the block's index in the data area, or FFFFFFFFh (never
 * written) / FFFFFFFEh (all zeros), both of which read as zeros. Writing to
 * such a block appends a new block to the file and records it in the map
 * and the header's count of allocated blocks.
 *
 * Not supported: differencing images (a VM's snapshots), which need their
 * parent image; vslop refuses them with a message rather than show the
 * guest a disk without its earlier contents.
 */

typedef struct Vdi {
    uint32_t *map;            /* block map, as in the file */
    uint32_t nblocks, nalloc, bsize, extra, off_map, off_data;
} Vdi;

#define VDI_FREE 0xFFFFFFFFu
#define VDI_ZERO 0xFFFFFFFEu

static uint32_t vdi_rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* 1 = a VDI image, set up in d; 0 = not VDI; dies on a VDI it cannot use. */
static int vdi_open(Disk *d, const char *path)
{
    uint8_t h[512];
    if (host_size(d->h) < 512 || !host_pread(d->h, 0, h, 512) || vdi_rd32(h + 0x40) != 0xBEDA107Fu) return 0;
    uint32_t ver = vdi_rd32(h + 0x44), type = vdi_rd32(h + 0x4C);
    if (ver >> 16 != 1) die("%s: VDI version %u.%u is not supported", path, ver >> 16, ver & 0xFFFF);
    if (type == 4)
        die("%s is a VirtualBox snapshot (differencing image) and needs its parent disk;\n"
            "boot the parent .vdi, or merge the snapshots in VirtualBox first", path);
    if (type != 1 && type != 2) die("%s: VDI image type %u is not supported", path, type);
    Vdi *v = (Vdi *)calloc(1, sizeof *v);
    if (!v) die("out of memory");
    v->off_map = vdi_rd32(h + 0x154);
    v->off_data = vdi_rd32(h + 0x158);
    uint64_t size = (uint64_t)vdi_rd32(h + 0x170) | (uint64_t)vdi_rd32(h + 0x174) << 32;
    v->bsize = vdi_rd32(h + 0x178);
    v->extra = vdi_rd32(h + 0x17C);
    v->nblocks = vdi_rd32(h + 0x180);
    v->nalloc = vdi_rd32(h + 0x184);
    if (!v->bsize || (v->bsize & 511) || (v->extra & 511) || (uint64_t)v->nblocks * v->bsize < size)
        die("%s: damaged VDI header", path);
    /* SECURITY.md SEC-012: nblocks/bsize/extra come straight from the header
     * and feed 32-bit arithmetic downstream (the block map's read length
     * just below, vdi_block_at()'s per-block stride) - reject anything that
     * could make that arithmetic wrap instead of widening every site that
     * uses it. VirtualBox's own default block size is 1 MiB; these caps are
     * generously above any real image (a 16 M block, 64 MiB-block image is
     * a petabyte-scale disk) while keeping every downstream computation far
     * from 32-bit overflow. */
    if (v->bsize > (64u << 20) || v->extra > (1u << 20) || v->nblocks > (16u << 20))
        die("%s: VDI block size or count exceeds a sane limit", path);
    {
        uint64_t fsize = host_size(d->h);
        if (v->off_map + (uint64_t)v->nblocks * 4 > fsize)
            die("%s: VDI block map runs past the end of the file", path);
        if (v->off_data + (uint64_t)v->nalloc * ((uint64_t)v->bsize + v->extra) > fsize)
            die("%s: VDI data area runs past the end of the file", path);
    }
    v->map = (uint32_t *)malloc((size_t)v->nblocks * 4 + 4);
    if (!v->map || !host_pread(d->h, v->off_map, v->map, v->nblocks * 4)) die("%s: cannot read the VDI block map", path);
    for (uint32_t i = 0; i < v->nblocks; i++)
        if (v->map[i] < VDI_ZERO && v->map[i] >= v->nalloc) die("%s: damaged VDI block map", path);
    d->vdi = v;
    d->nsec = size / d->ssz;
    return 1;
}

static uint64_t vdi_block_at(const Vdi *v, uint32_t idx)
{
    /* (uint64_t) first: SEC-012's header-time caps make bsize+extra safe in
     * 32 bits today, but compute this in 64 bits anyway rather than rely on
     * the caps never changing. */
    return v->off_data + (uint64_t)idx * ((uint64_t)v->bsize + v->extra) + v->extra;
}

/* Bytes [off, off+n) of the virtual disk. */
static int vdi_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    Vdi *v = d->vdi;
    while (n) {
        uint32_t b = (uint32_t)(off / v->bsize), in = (uint32_t)(off % v->bsize);
        uint32_t chunk = v->bsize - in < n ? v->bsize - in : n;
        if (b >= v->nblocks) return 0;
        uint32_t e = v->map[b];
        if (e < VDI_ZERO) {
            uint64_t at = vdi_block_at(v, e) + in;
            if (!(wr ? host_pwrite(d->h, at, buf, chunk) : host_pread(d->h, at, buf, chunk))) return 0;
        } else if (!wr) {
            memset(buf, 0, chunk);
        } else {
            /* first write to this block: append a new block (the data, zeros
             * around it), then point the map at it, then count it */
            uint8_t *blk = (uint8_t *)calloc(1, (size_t)v->bsize + v->extra);
            if (!blk) return 0;
            memcpy(blk + v->extra + in, buf, chunk);
            uint32_t idx = v->nalloc;
            int ok = host_pwrite(d->h, vdi_block_at(v, idx) - v->extra, blk, v->bsize + v->extra);
            free(blk);
            if (!ok) return 0;
            v->map[b] = idx;
            v->nalloc++;
            if (!host_pwrite(d->h, v->off_map + (uint64_t)b * 4, &v->map[b], 4) ||
                !host_pwrite(d->h, 0x184, &v->nalloc, 4)) return 0;
        }
        off += chunk; buf += chunk; n -= chunk;
    }
    return 1;
}
