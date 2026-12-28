/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * diskmark.h - the marker that makes a disk a vslbench64 test disk, shared
 * by the benchmark OS (disk.c, which refuses any disk without it) and
 * vslbench-host (hostdisk.c: -make-disk writes it, -disk-bench checks it).
 * Pure functions, no platform calls: tests/test_vslbench64_disk.sh builds
 * them into a unit test.
 *
 * Layout of a test disk (all numbers little-endian):
 *   bytes 0..511        the marker (below); never written by the benchmark
 *   bytes 64K..64K+4K   the fill record: the benchmark writes it once the
 *                       test area has been written through (DM_FILL_OFF)
 *   the rest of the first MB: nothing
 *   area_off..+area_len the test area (from 1 MB on): the benchmark
 *                       overwrites it freely
 *
 * The marker:
 *   0   16  "VSLBENCH64-DISK1"
 *   16  4   version (1)
 *   20  4   0
 *   24  8   id (random, chosen by -make-disk)
 *   32  8   the disk's size in bytes when it was made
 *   40  8   area_off: first byte of the test area (a multiple of 1 MB)
 *   48  8   area_len: its length in bytes (a multiple of 1 MB)
 *   56  8   0
 *   64  440 a NUL-terminated note for a person who finds the disk
 *   504 4   CRC-32 (IEEE) of bytes 0..503
 *   508 4   0 (so bytes 510-511 are never 55 AA: no firmware boots it)
 * The fill record (DM_FILL_OFF, 512 bytes of the 4 KB written):
 *   0   16  "VSLBENCH64-FILL1"
 *   16  8   the marker's id
 *   24  8   bytes of the test area written through, from its start
 *   504 4   CRC-32 of bytes 0..503
 *
 * Whatever is read from a disk is untrusted: every field is checked
 * against bounds (and the disk's own size) before use.
 */
#ifndef VSLBENCH64_DISKMARK_H
#define VSLBENCH64_DISKMARK_H
#include <stdint.h>
#include <stddef.h>

#define DM_MAGIC      "VSLBENCH64-DISK1"
#define DM_FILL_MAGIC "VSLBENCH64-FILL1"
#define DM_VERSION    1
#define DM_MB         (1ULL << 20)
#define DM_AREA_OFF   DM_MB                 /* where -make-disk puts the test area */
#define DM_FILL_OFF   65536ULL              /* the fill record, 4 KB aligned */
#define DM_MIN_BYTES  (16ULL << 20)         /* smallest test disk: 16 MB */
#define DM_MAX_BYTES  (1ULL << 42)          /* largest: 4 TB */
#define DM_NOTE "vslbench64 test disk: the benchmark overwrites everything from the first MB on. " \
                "Made by vslbench-host -make-disk. Keep no data on it."

struct dm_marker {
    uint64_t id, disk_bytes, area_off, area_len;
};

static inline uint32_t dm_crc32(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
static inline void dm_put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline void dm_put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static inline uint32_t dm_get32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | p[i]; return v; }
static inline uint64_t dm_get64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static inline int dm_same(const uint8_t *p, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) if (p[i] != (uint8_t)s[i]) return 0;
    return 1;
}
static inline void dm_zero(uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = 0; }

/* the marker sector for a disk of disk_bytes (a multiple of 1 MB, within
 * DM_MIN_BYTES..DM_MAX_BYTES): 0, or -1 for a size out of range */
static inline int dm_make(uint8_t out[512], uint64_t id, uint64_t disk_bytes)
{
    if (disk_bytes < DM_MIN_BYTES || disk_bytes > DM_MAX_BYTES || disk_bytes % DM_MB) return -1;
    dm_zero(out, 512);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)DM_MAGIC[i];
    dm_put32(out + 16, DM_VERSION);
    dm_put64(out + 24, id);
    dm_put64(out + 32, disk_bytes);
    dm_put64(out + 40, DM_AREA_OFF);
    dm_put64(out + 48, disk_bytes - DM_AREA_OFF);
    const char *n = DM_NOTE;
    for (int i = 0; i < 439 && n[i]; i++) out[64 + i] = (uint8_t)n[i];
    dm_put32(out + 504, dm_crc32(out, 504));
    return 0;
}

/* Check a disk's first 512 bytes. dev_bytes: the size the disk reports
 * (0: unknown, not checked). 0 and *m filled, or -1 with the reason. */
static inline int dm_parse(const uint8_t in[512], uint64_t dev_bytes, struct dm_marker *m, const char **why)
{
    if (!dm_same(in, DM_MAGIC, 16)) { *why = "no vslbench64 test disk marker"; return -1; }
    if (dm_get32(in + 504) != dm_crc32(in, 504)) { *why = "marker damaged (checksum)"; return -1; }
    if (dm_get32(in + 16) != DM_VERSION) { *why = "marker of another version"; return -1; }
    m->id = dm_get64(in + 24);
    m->disk_bytes = dm_get64(in + 32);
    m->area_off = dm_get64(in + 40);
    m->area_len = dm_get64(in + 48);
    if (m->disk_bytes < DM_MIN_BYTES || m->disk_bytes > DM_MAX_BYTES) { *why = "marker: disk size out of range"; return -1; }
    if (m->area_off < DM_MB || m->area_off % DM_MB || m->area_len < DM_MB || m->area_len % DM_MB ||
        m->area_off > m->disk_bytes || m->area_len > m->disk_bytes - m->area_off) {
        *why = "marker: test area out of range"; return -1;
    }
    if (dev_bytes && m->area_off + m->area_len > dev_bytes) { *why = "marker: test area past the disk's end"; return -1; }
    return 0;
}

/* the fill record (out: 512 bytes; the caller writes a 4 KB block of it and zeros) */
static inline void dm_fill_make(uint8_t out[512], uint64_t id, uint64_t filled)
{
    dm_zero(out, 512);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)DM_FILL_MAGIC[i];
    dm_put64(out + 16, id);
    dm_put64(out + 24, filled);
    dm_put32(out + 504, dm_crc32(out, 504));
}
/* bytes of the test area already written through (0 when the record is
 * missing, damaged, of another disk or claims more than the area) */
static inline uint64_t dm_fill_parse(const uint8_t in[512], const struct dm_marker *m)
{
    if (!dm_same(in, DM_FILL_MAGIC, 16) || dm_get32(in + 504) != dm_crc32(in, 504) || dm_get64(in + 16) != m->id) return 0;
    uint64_t f = dm_get64(in + 24);
    return f <= m->area_len ? f : 0;
}

/* "512M", "1G", "4096" (MB without a suffix): bytes, or 0 if not a size
 * within DM_MIN_BYTES..DM_MAX_BYTES and a multiple of 1 MB */
static inline uint64_t dm_size_arg(const char *s)
{
    uint64_t v = 0;
    int digits = 0;
    for (; *s >= '0' && *s <= '9'; s++, digits++) {
        if (v > (DM_MAX_BYTES >> 20)) return 0;
        v = v * 10 + (uint64_t)(*s - '0');
    }
    if (!digits) return 0;
    uint64_t mul = DM_MB;
    if (*s == 'G' || *s == 'g') { mul = 1ULL << 30; s++; }
    else if (*s == 'M' || *s == 'm') s++;
    else if (*s == 'T' || *s == 't') { mul = 1ULL << 40; s++; }
    if (*s == 'B' || *s == 'b') s++;
    if (*s || v > DM_MAX_BYTES / mul) return 0;
    v *= mul;
    return v >= DM_MIN_BYTES && v <= DM_MAX_BYTES ? v : 0;
}

#endif /* VSLBENCH64_DISKMARK_H */
