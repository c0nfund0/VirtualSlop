/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vhd_write.c - see vhd_write.h. */
#include "disk/vhd_write.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void vhd_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static void vhd_be64(uint8_t *p, uint64_t v)
{
    vhd_be32(p, (uint32_t)(v >> 32));
    vhd_be32(p + 4, (uint32_t)v);
}

/* one's complement of the byte sum, the checksum field counted as zero */
static uint32_t vhd_checksum(const uint8_t *p, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) s += p[i];
    return ~s;
}

/* The specification's CHS calculation (its appendix "CHS calculation"). */
static void vhd_geometry(uint64_t size, uint8_t *p)
{
    uint64_t total = size / 512;
    uint32_t spt, heads, cth;
    if (total > 65535ull * 16 * 255) total = 65535ull * 16 * 255;
    if (total >= 65535ull * 16 * 63) {
        spt = 255;
        heads = 16;
        cth = (uint32_t)(total / spt);
    } else {
        spt = 17;
        cth = (uint32_t)(total / spt);
        heads = (cth + 1023) / 1024;
        if (heads < 4) heads = 4;
        if (cth >= heads * 1024 || heads > 16) {
            spt = 31;
            heads = 16;
            cth = (uint32_t)(total / spt);
        }
        if (cth >= heads * 1024) {
            spt = 63;
            heads = 16;
            cth = (uint32_t)(total / spt);
        }
    }
    uint32_t cyl = cth / heads;
    p[0] = (uint8_t)(cyl >> 8);
    p[1] = (uint8_t)cyl;
    p[2] = (uint8_t)heads;
    p[3] = (uint8_t)spt;
}

void vhd_footer(uint8_t f[512], uint64_t size, const uint8_t id[16], uint32_t timestamp)
{
    memset(f, 0, 512);
    memcpy(f, "conectix", 8);
    vhd_be32(f + 8, 2);                 /* features: the reserved bit, always set */
    vhd_be32(f + 12, 0x00010000);       /* format version 1.0 */
    vhd_be64(f + 16, 512);              /* the dynamic header's offset */
    vhd_be32(f + 24, timestamp);
    memcpy(f + 28, "win ", 4);          /* creator: readers take the size from f + 48 */
    vhd_be32(f + 32, 0x000a0000);
    memcpy(f + 36, "Wi2k", 4);
    vhd_be64(f + 40, size);             /* original size */
    vhd_be64(f + 48, size);             /* current size */
    vhd_geometry(size, f + 56);
    vhd_be32(f + 60, 3);                /* disk type: dynamic */
    memcpy(f + 68, id, 16);
    vhd_be32(f + 64, vhd_checksum(f, 512));
}

static int vhd_all_zero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}

int vhd_write_dynamic(const VhdWriteJob *j, uint64_t *stored, char *err, size_t errn)
{
    if (stored) *stored = 0;
    if (j->size < VHD_BLOCK || j->size > VHD_MAX_BYTES || j->size % 512) {
        snprintf(err, errn, "a disk of %llu bytes cannot be a VHD (2 MB to 2040 GB, whole sectors)",
                 (unsigned long long)j->size);
        return 0;
    }
    uint32_t entries = (uint32_t)((j->size + VHD_BLOCK - 1) / VHD_BLOCK);   /* <= 1044480 */
    size_t bat_bytes = ((size_t)entries * 4 + 511) & ~(size_t)511;
    uint8_t *bat = (uint8_t *)malloc(bat_bytes);
    uint8_t *buf = (uint8_t *)malloc(512 + VHD_BLOCK);
    int ok = 0;
    if (!bat || !buf) { snprintf(err, errn, "out of memory"); goto done; }
    memset(bat, 0xFF, bat_bytes);
    memset(buf, 0xFF, 512);             /* the sector bitmap: every sector present */
    uint8_t *data = buf + 512;
    uint64_t pos = 1536 + bat_bytes;    /* the next block, sector aligned */
    uint64_t nstored = 0;
    for (uint32_t blk = 0; blk < entries; blk++) {
        uint64_t start = (uint64_t)blk * VHD_BLOCK;
        uint32_t want = j->size - start < VHD_BLOCK ? (uint32_t)(j->size - start) : VHD_BLOCK;
        memset(data, 0, VHD_BLOCK);     /* the tail of a short last block reads as zeros */
        if (!j->rd(j->rd_ctx, start, data, want)) {
            snprintf(err, errn, "cannot read the source disk at %llu MB", (unsigned long long)(start >> 20));
            goto done;
        }
        if (!vhd_all_zero(data, VHD_BLOCK)) {
            if (!j->wr(j->wr_ctx, pos, buf, 512 + VHD_BLOCK)) {
                snprintf(err, errn, "cannot write the VHD (is the drive full?)");
                goto done;
            }
            vhd_be32(bat + (size_t)blk * 4, (uint32_t)(pos / 512));   /* pos < 2.1 TB: fits in 32 bits of sectors */
            pos += 512 + VHD_BLOCK;
            nstored++;
        }
        if (j->progress) j->progress(j->progress_ctx, start + want, j->size);
    }
    uint8_t footer[512], dyn[1024];
    vhd_footer(footer, j->size, j->id, j->timestamp);
    memset(dyn, 0, sizeof dyn);
    memcpy(dyn, "cxsparse", 8);
    vhd_be64(dyn + 8, ~0ull);           /* data offset: unused */
    vhd_be64(dyn + 16, 1536);           /* the BAT */
    vhd_be32(dyn + 24, 0x00010000);
    vhd_be32(dyn + 28, entries);
    vhd_be32(dyn + 32, VHD_BLOCK);
    vhd_be32(dyn + 36, vhd_checksum(dyn, sizeof dyn));
    if (!j->wr(j->wr_ctx, 0, footer, 512) || !j->wr(j->wr_ctx, 512, dyn, sizeof dyn) ||
        !j->wr(j->wr_ctx, 1536, bat, (uint32_t)bat_bytes) || !j->wr(j->wr_ctx, pos, footer, 512)) {
        snprintf(err, errn, "cannot write the VHD (is the drive full?)");
        goto done;
    }
    if (stored) *stored = nstored;
    ok = 1;
done:
    free(bat);
    free(buf);
    return ok;
}
