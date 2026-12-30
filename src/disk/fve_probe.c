/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fve_probe.c - BitLocker volumes on a disk, read-only (disk/fve_probe.h) */
#include "disk/fve_probe.h"
#include <stdio.h>
#include <string.h>

static uint32_t fv_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t fv_le64(const uint8_t *p) { return (uint64_t)fv_le32(p) | (uint64_t)fv_le32(p + 4) << 32; }

int fve_is_bitlocker(const uint8_t *p) { return !memcmp(p + 3, "-FVE-FS-", 8); }

typedef struct {
    FveRead rd;
    void *ctx;
    uint64_t size;
    int found, volumes;
    char *why;
    size_t whyn;
} Fv;

/* n bytes at byte off: 1 = read */
static int fv_read(Fv *f, uint64_t off, uint8_t *buf, uint32_t n, const char *what)
{
    if (off > f->size || f->size - off < n) {
        snprintf(f->why, f->whyn, "%s lies past the disk's end", what);
        return 0;
    }
    if (!f->rd(f->ctx, off, buf, n)) {
        snprintf(f->why, f->whyn, "%s cannot be read", what);
        return 0;
    }
    return 1;
}
/* a volume starting at byte off: 1 = looked at */
static int fv_volume(Fv *f, uint64_t off)
{
    uint8_t s[512];
    if (!fv_read(f, off, s, sizeof s, "a partition")) return 0;
    f->volumes++;
    if (fve_is_bitlocker(s)) f->found++;
    return 1;
}
/* a volume's boot sector (not a partition table): a file system's OEM id */
static int fv_is_volume(const uint8_t *s)
{
    static const char *const oem[] = { "NTFS    ", "MSDOS5.0", "EXFAT   ", "MSWIN4.1", "MSWIN4.0", "-FVE-FS-" };
    for (size_t i = 0; i < sizeof oem / sizeof oem[0]; i++)
        if (!memcmp(s + 3, oem[i], 8)) return 1;
    return 0;
}
static int fv_gpt(Fv *f)
{
    static const uint32_t ss_try[] = { 512, 4096 };
    uint8_t h[512];
    for (size_t t = 0; t < 2; t++) {
        uint32_t ss = ss_try[t];
        if (!fv_read(f, ss, h, sizeof h, "the GPT header")) return 0;
        if (memcmp(h, "EFI PART", 8)) continue;
        uint64_t lba = fv_le64(h + 72);
        uint32_t num = fv_le32(h + 80), esz = fv_le32(h + 84);
        if (num > FVE_GPT_MAX || esz < 128 || esz > 1024 || esz % 8 || lba < 2 || lba > f->size / ss) {
            snprintf(f->why, f->whyn, "the GPT header is not one Windows writes (%u entries of %u bytes)", (unsigned)num, (unsigned)esz);
            return 0;
        }
        uint8_t e[1024];
        static const uint8_t zero[16];
        for (uint32_t i = 0; i < num; i++) {
            if (!fv_read(f, lba * ss + (uint64_t)i * esz, e, esz, "the GPT's partition entries")) return 0;
            if (!memcmp(e, zero, 16)) continue;
            uint64_t first = fv_le64(e + 32), last = fv_le64(e + 40);
            if (first > last || last >= f->size / ss) {
                snprintf(f->why, f->whyn, "GPT entry %u lies outside the disk", (unsigned)i + 1);
                return 0;
            }
            if (!fv_volume(f, first * ss)) return 0;
        }
        return 1;
    }
    snprintf(f->why, f->whyn, "the disk's protective MBR names a GPT, but there is none");
    return 0;
}
static int fv_ext(Fv *f, uint64_t base)
{
    uint64_t ebr = base;
    uint8_t s[512];
    for (int k = 0; k < FVE_EBR_MAX; k++) {
        if (!fv_read(f, ebr * 512, s, sizeof s, "an extended partition")) return 0;
        if (s[510] != 0x55 || s[511] != 0xAA) { snprintf(f->why, f->whyn, "an extended partition's table is broken"); return 0; }
        const uint8_t *a = s + 446, *b = s + 462;
        if (a[4] && fv_le32(a + 12) && !fv_volume(f, (ebr + fv_le32(a + 8)) * 512)) return 0;
        if (!b[4] || !fv_le32(b + 8)) return 1;
        uint64_t next = base + fv_le32(b + 8);
        if (next <= ebr) { snprintf(f->why, f->whyn, "an extended partition's chain goes back"); return 0; }
        ebr = next;
    }
    snprintf(f->why, f->whyn, "more than %d logical partitions", FVE_EBR_MAX);
    return 0;
}

int fve_scan(FveRead rd, void *ctx, uint64_t size, int *found, int *volumes, char *why, size_t whyn)
{
    Fv f = { rd, ctx, size, 0, 0, why, whyn };
    uint8_t s[512];
    int ok = 1;
    if (whyn) why[0] = 0;
    if (size < 512) ok = 0, snprintf(why, whyn, "the disk is smaller than one sector");
    else if (!fv_read(&f, 0, s, sizeof s, "the disk's first sector")) ok = 0;
    else if (fv_is_volume(s)) {   /* a volume with no partition table */
        f.volumes = 1;
        f.found = fve_is_bitlocker(s);
    } else if (s[510] == 0x55 && s[511] == 0xAA) {
        int gpt = 0;
        for (int i = 0; i < 4 && ok; i++) {
            const uint8_t *e = s + 446 + 16 * i;
            if (e[0] != 0 && e[0] != 0x80) { ok = 0; snprintf(why, whyn, "the disk's partition table is broken"); break; }
            if (!e[4]) continue;
            if (e[4] == 0xEE) { gpt = 1; continue; }
            if (!fv_le32(e + 12)) continue;
            if (e[4] == 0x05 || e[4] == 0x0F || e[4] == 0x85) ok = fv_ext(&f, fv_le32(e + 8));
            else ok = fv_volume(&f, (uint64_t)fv_le32(e + 8) * 512);
        }
        if (ok && gpt) ok = fv_gpt(&f);
    }
    /* else: no table and no file system: an empty disk (nothing to look at) */
    if (found) *found = f.found;
    if (volumes) *volumes = f.volumes;
    if (!ok) return FVE_UNKNOWN;
    return f.found ? FVE_FOUND : FVE_NONE;
}
