/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_b64_diskmark.c - bench/b64/diskmark.h, the marker that makes a disk
 * a vslbench64 test disk: made and read back, and every damaged or
 * hostile marker refused (the benchmark writes only where a valid marker
 * says it may). Run by tests/test_vslbench64.sh.
 */
#include <stdio.h>
#include <string.h>
#include "../bench/b64/diskmark.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

/* a marker with chosen fields and a correct checksum */
static void forge(uint8_t b[512], uint64_t disk, uint64_t off, uint64_t len)
{
    dm_make(b, 42, 64ULL << 20);
    dm_put64(b + 32, disk);
    dm_put64(b + 40, off);
    dm_put64(b + 48, len);
    dm_put32(b + 504, dm_crc32(b, 504));
}

int main(void)
{
    uint8_t b[512], f[512];
    struct dm_marker m;
    const char *why;

    /* made and read back */
    CHECK(dm_make(b, 0x1122334455667788ULL, 1ULL << 30) == 0);
    CHECK(dm_parse(b, 0, &m, &why) == 0);
    CHECK(m.id == 0x1122334455667788ULL && m.disk_bytes == 1ULL << 30);
    CHECK(m.area_off == DM_MB && m.area_len == (1ULL << 30) - DM_MB);
    CHECK(dm_parse(b, 1ULL << 30, &m, &why) == 0);
    CHECK(b[510] != 0x55 || b[511] != 0xAA);                     /* never a boot sector */
    CHECK(memchr(b + 64, 0, 440) != NULL);                       /* the note ends */

    /* sizes dm_make refuses */
    CHECK(dm_make(b, 1, DM_MIN_BYTES - DM_MB) == -1);
    CHECK(dm_make(b, 1, DM_MAX_BYTES + DM_MB) == -1);
    CHECK(dm_make(b, 1, (64ULL << 20) + 512) == -1);

    /* the disk is smaller than the marker says */
    dm_make(b, 7, 64ULL << 20);
    CHECK(dm_parse(b, 32ULL << 20, &m, &why) == -1);
    CHECK(dm_parse(b, 64ULL << 20, &m, &why) == 0);

    /* damage: magic, one bit anywhere, version */
    uint8_t c[512];
    memcpy(c, b, 512); c[0] ^= 1;
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    for (int i = 0; i < 504; i += 37) {
        memcpy(c, b, 512); c[i] ^= 0x10;
        CHECK(dm_parse(c, 0, &m, &why) == -1);
    }
    memcpy(c, b, 512); dm_put32(c + 16, 2); dm_put32(c + 504, dm_crc32(c, 504));
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    memset(c, 0, 512);
    CHECK(dm_parse(c, 0, &m, &why) == -1);                        /* an empty disk */
    memset(c, 0xFF, 512);
    CHECK(dm_parse(c, 0, &m, &why) == -1);

    /* hostile fields with a valid checksum */
    forge(c, 64ULL << 20, 0, 32ULL << 20);                        /* area over the marker */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, 64ULL << 20, DM_MB + 512, 32ULL << 20);              /* not MB aligned */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, 64ULL << 20, DM_MB, 64ULL << 20);                    /* past the end */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, 64ULL << 20, 1ULL << 63, 1ULL << 63);                /* sum wraps */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, 64ULL << 20, DM_MB, ~0ULL << 20);                    /* huge length */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, ~0ULL << 20, DM_MB, 1ULL << 40);                     /* disk size out of range */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, 64ULL << 20, DM_MB, 0);                              /* empty area */
    CHECK(dm_parse(c, 0, &m, &why) == -1);
    forge(c, 64ULL << 20, 2 * DM_MB, 62ULL << 20);                /* the whole rest: fine */
    CHECK(dm_parse(c, 0, &m, &why) == 0);

    /* the fill record */
    dm_make(b, 99, 64ULL << 20);
    dm_parse(b, 0, &m, &why);
    dm_fill_make(f, 99, 10ULL << 20);
    CHECK(dm_fill_parse(f, &m) == 10ULL << 20);
    dm_fill_make(f, 98, 10ULL << 20);                             /* another disk's */
    CHECK(dm_fill_parse(f, &m) == 0);
    dm_fill_make(f, 99, m.area_len + 1);                          /* more than the area */
    CHECK(dm_fill_parse(f, &m) == 0);
    dm_fill_make(f, 99, 10ULL << 20); f[30] ^= 1;                  /* damaged */
    CHECK(dm_fill_parse(f, &m) == 0);
    memset(f, 0, 512);
    CHECK(dm_fill_parse(f, &m) == 0);

    /* SIZE arguments */
    CHECK(dm_size_arg("1G") == 1ULL << 30);
    CHECK(dm_size_arg("512M") == 512ULL << 20);
    CHECK(dm_size_arg("64") == 64ULL << 20);
    CHECK(dm_size_arg("2GB") == 2ULL << 30);
    CHECK(dm_size_arg("4T") == DM_MAX_BYTES);
    CHECK(dm_size_arg("5T") == 0);
    CHECK(dm_size_arg("8M") == 0);
    CHECK(dm_size_arg("") == 0);
    CHECK(dm_size_arg("G") == 0);
    CHECK(dm_size_arg("1.5G") == 0);
    CHECK(dm_size_arg("-1G") == 0);
    CHECK(dm_size_arg("99999999999999999999999") == 0);
    CHECK(dm_size_arg("18446744073709551615M") == 0);

    if (fails) return 1;
    printf("diskmark: all checks passed\n");
    return 0;
}
