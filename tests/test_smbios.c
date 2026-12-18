/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_smbios.c - src/dev/dev_smbios.c without the machine: the structures
 * walk back cleanly (lengths, string sets, the end marker), the entry
 * points' checksums and fields, the UUID byte order, memory devices and
 * ranges for small, split (below/above 4 GB) and very large RAM, the CPU
 * counts, -uuid parsing, and that a buffer too small is refused rather
 * than overrun.
 *
 * With an output directory argument it also writes dmidecode dump files
 * (entry point at 0, table at 32, as `dmidecode --dump-bin` makes them),
 * which tests/test_smbios.sh decodes with `dmidecode --from-dump`.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/dev_smbios.h"   /* -Isrc; linked with src/dev/dev_smbios.c built -DSMBIOS_STANDALONE */

static int checks, fails;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)g16(p) | (uint32_t)g16(p + 2) << 16; }
static uint64_t g64(const uint8_t *p) { return (uint64_t)g32(p) | (uint64_t)g32(p + 4) << 32; }

typedef struct { const uint8_t *s; uint8_t type, len; uint16_t handle; int nstr; const char *str[8]; } Smb;

/* Walk the table; every structure's formatted part and string set must lie
 * inside it, and the last one must be type 127. Returns the count, or -1. */
static int walk(const uint8_t *t, uint32_t n, Smb *out, int max)
{
    uint32_t o = 0;
    int k = 0;
    while (o < n) {
        if (n - o < 4 || k >= max) return -1;
        Smb *m = &out[k];
        memset(m, 0, sizeof *m);
        m->s = t + o; m->type = t[o]; m->len = t[o + 1]; m->handle = g16(t + o + 2);
        if (m->len < 4 || m->len > n - o) return -1;
        uint32_t p = o + m->len;
        if (p + 1 < n && t[p] == 0 && t[p + 1] == 0) p += 2;   /* no strings */
        else {
            for (;;) {
                if (p >= n) return -1;
                const char *str = (const char *)t + p;
                size_t l = strnlen(str, n - p);
                if (p + l >= n) return -1;
                if (l == 0) { p++; break; }
                if (m->nstr < 8) m->str[m->nstr] = str;
                m->nstr++;
                p += (uint32_t)l + 1;
            }
        }
        o = p; k++;
        if (m->type == 127) return o == n ? k : -1;
    }
    return -1;
}
static const char *sstr(const Smb *m, int off)
{
    uint8_t i = m->s[off];
    return i && i <= m->nstr && i <= 8 ? m->str[i - 1] : "";
}
static const Smb *find(const Smb *m, int n, uint8_t type, int nth)
{
    for (int i = 0; i < n; i++) if (m[i].type == type && nth-- == 0) return &m[i];
    return NULL;
}
static uint8_t sum8(const uint8_t *p, int n) { uint8_t s = 0; while (n--) s = (uint8_t)(s + *p++); return s; }

static void dump(const char *dir, const char *name, const uint8_t *t, uint32_t n, uint16_t count, uint16_t maxsize)
{
    if (!dir) return;
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(1); }
    uint8_t ep[32];
    memset(ep, 0, sizeof ep);
    if (strstr(name, "21")) smbios_ep21(ep, n, 32, count, maxsize);
    else smbios_ep3(ep, n, 32);
    fwrite(ep, 1, 32, f);
    fwrite(t, 1, n, f);
    fclose(f);
}

static void check_config(const char *what, const SmbiosConfig *c, const char *dir)
{
    static uint8_t t[65536];
    Smb m[600];
    uint16_t count = 0, maxsize = 0;
    uint32_t n = smbios_build(c, t, sizeof t, &count, &maxsize);
    CHECK(n > 0);
    if (!n) { fprintf(stderr, "  (%s)\n", what); return; }
    int k = walk(t, n, m, 600);
    CHECK(k > 0);
    if (k <= 0) { fprintf(stderr, "  (%s: table does not walk)\n", what); return; }
    CHECK(k == count);
    uint16_t mx = 0;
    for (int i = 0; i < k; i++) {
        uint32_t sz = (uint32_t)((i + 1 < k ? m[i + 1].s : t + n) - m[i].s);
        if (sz > mx) mx = (uint16_t)sz;
        CHECK(m[i].handle == i);   /* unique, in order */
    }
    CHECK(mx == maxsize);

    CHECK((find(m, k, 0, 0) != NULL) == (c->bios_info != 0));
    const Smb *s1 = find(m, k, 1, 0);
    CHECK(s1 && s1->len == 0x1B);
    if (s1) {
        CHECK(!strcmp(sstr(s1, 4), "VirtualSlop"));
        CHECK(!strcmp(sstr(s1, 5), "vslop PC"));
        const uint8_t *u = s1->s + 8, *x = c->uuid;
        CHECK(u[0] == x[3] && u[1] == x[2] && u[2] == x[1] && u[3] == x[0]);   /* little-endian fields */
        CHECK(u[4] == x[5] && u[5] == x[4] && u[6] == x[7] && u[7] == x[6]);
        CHECK(!memcmp(u + 8, x + 8, 8));
        static const uint8_t zero[16];
        CHECK((sstr(s1, 7)[0] != 0) == (memcmp(x, zero, 16) != 0));       /* serial only with a UUID */
    }
    CHECK(find(m, k, 3, 0) != NULL);
    const Smb *s4 = find(m, k, 4, 0);
    CHECK(s4 && s4->len == 0x30 && find(m, k, 4, 1) == NULL);
    if (s4) {
        int nc = c->ncpu;
        CHECK(s4->s[0x23] == (nc > 255 ? 255 : nc));
        CHECK(g16(s4->s + 0x2A) == nc && g16(s4->s + 0x2E) == nc);
        CHECK(((g16(s4->s + 0x26) & 8) != 0) == (nc > 1));
    }
    /* memory: 17s add up to the RAM, each <= 16 GB, all pointing at the 16 */
    uint64_t total = c->ram_low + c->ram_high, sum = 0;
    const Smb *s16 = find(m, k, 16, 0);
    CHECK(s16 && s16->len == 0x17);
    int ndimm = 0;
    for (const Smb *d; (d = find(m, k, 17, ndimm)); ndimm++) {
        CHECK(d->len == 0x28);
        CHECK(s16 && g16(d->s + 4) == s16->handle);
        uint16_t mb = g16(d->s + 0x0C);
        uint64_t sz = mb == 0x7FFF ? (uint64_t)g32(d->s + 0x1C) << 20 : (uint64_t)mb << 20;
        CHECK(sz > 0 && (sz <= SMB_DIMM_MAX || total / SMB_DIMM_MAX >= SMB_DIMMS));
        sum += sz;
    }
    CHECK(sum == total);
    if (s16) {
        CHECK(g16(s16->s + 0x0D) == ndimm && ndimm <= SMB_DIMMS);
        uint32_t cap = g32(s16->s + 7);
        uint64_t capb = cap == 0x80000000u ? g64(s16->s + 0x0F) : (uint64_t)cap << 10;
        CHECK(capb == total);
    }
    /* 19s: exactly the RAM ranges */
    int n19 = 0;
    for (const Smb *r; (r = find(m, k, 19, n19)); n19++) {
        uint64_t st = g32(r->s + 4), en = g32(r->s + 8);
        if (st == 0xFFFFFFFFu) { st = g64(r->s + 0x0F); en = g64(r->s + 0x17); }
        else { st <<= 10; en = (en << 10) | 0x3FF; }
        if (n19 == 0 && c->ram_low) CHECK(st == 0 && en == c->ram_low - 1);
        else CHECK(st == c->ram_high_base && en == c->ram_high_base + c->ram_high - 1);
    }
    CHECK(n19 == (c->ram_low != 0) + (c->ram_high != 0));
    CHECK(find(m, k, 32, 0) != NULL);

    /* entry points */
    uint8_t e3[24], e2[31];
    smbios_ep3(e3, n, 0x12345678abcull);
    CHECK(!memcmp(e3, "_SM3_", 5) && sum8(e3, 24) == 0 && e3[6] == 24 && e3[7] == 3);
    CHECK(g32(e3 + 12) == n && g64(e3 + 16) == 0x12345678abcull);
    smbios_ep21(e2, n, 0xF2000, count, maxsize);
    CHECK(!memcmp(e2, "_SM_", 4) && sum8(e2, 31) == 0 && sum8(e2 + 16, 15) == 0);
    CHECK(!memcmp(e2 + 16, "_DMI_", 5) && g16(e2 + 22) == n && g32(e2 + 24) == 0xF2000);
    CHECK(g16(e2 + 28) == count && g16(e2 + 8) == maxsize);

    /* too small a buffer: refused, nothing written past it */
    uint8_t *small = malloc(n + 16);
    memset(small, 0xAA, n + 16);
    uint16_t c2, m2;
    CHECK(smbios_build(c, small, n - 1, &c2, &m2) == 0);
    for (uint32_t i = n - 1; i < n + 16; i++) CHECK(small[i] == 0xAA);
    CHECK(smbios_build(c, small, n, &c2, &m2) == n);
    free(small);

    char f3[64], f21[64];
    snprintf(f3, sizeof f3, "%s-ep3.bin", what);
    snprintf(f21, sizeof f21, "%s-ep21.bin", what);
    dump(dir, f3, t, n, count, maxsize);
    if (n <= 0xFFFF) dump(dir, f21, t, n, count, maxsize);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : NULL;
    SmbiosConfig c;

    memset(&c, 0, sizeof c);                       /* built-in BIOS, 512 MB, 1 CPU, no UUID */
    c.ram_low = 512ull << 20; c.ram_high_base = 1ull << 32; c.ncpu = 1; c.bios_info = 1;
    check_config("bios-512m", &c, dir);

    memset(&c, 0, sizeof c);                       /* OVMF, 8 GB (3 + 5), 4 CPUs, a UUID */
    c.ram_low = 3ull << 30; c.ram_high = 5ull << 30; c.ram_high_base = 1ull << 32; c.ncpu = 4;
    CHECK(smbios_uuid_parse("{0123ABCD-4567-89ab-cdef-0011223344FF}", c.uuid));
    check_config("uefi-8g", &c, dir);

    memset(&c, 0, sizeof c);                       /* odd sizes: 20 GB above 4 GB -> 2 DIMMs */
    c.ram_low = 3ull << 30; c.ram_high = 20ull << 30; c.ram_high_base = 1ull << 32; c.ncpu = 64;
    check_config("uefi-23g", &c, dir);

    memset(&c, 0, sizeof c);                       /* very large: 6 TB, extended fields, 300 CPUs */
    c.ram_low = 3ull << 30; c.ram_high = 6ull << 40; c.ram_high_base = 1ull << 32; c.ncpu = 300;
    check_config("huge", &c, dir);

    /* -uuid parsing */
    uint8_t u[16];
    CHECK(smbios_uuid_parse("00112233-4455-6677-8899-aabbccddeeff", u));
    CHECK(u[0] == 0x00 && u[3] == 0x33 && u[15] == 0xFF);
    char txt[37];
    smb_uuid_text(u, txt);
    CHECK(!strcmp(txt, "00112233-4455-6677-8899-aabbccddeeff"));
    const char *bad[] = { "", "00112233-4455-6677-8899-aabbccddeef", "00112233-4455-6677-8899-aabbccddeeffa",
                          "0011223344556677-8899-aabbccddeeff---", "00112233-4455-6677-8899-aabbccddeegf",
                          "{00112233-4455-6677-8899-aabbccddeeff", "00112233_4455-6677-8899-aabbccddeeff" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!smbios_uuid_parse(bad[i], u));

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
