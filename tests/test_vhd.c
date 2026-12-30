// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_vhd.c - drives src/disk/disk_vhd.c (VHD images on the native engine)
 * without a hypervisor; tests/test_vhd.sh checks the files against qemu-img.
 *
 *   test_vhd read  DISK RAW          every byte of the disk equals RAW
 *   test_vhd write DISK MODEL [N S]  N random writes (default 300, seed S)
 *                                    go to the disk and to MODEL alike, read
 *                                    back as they go; the disk equals MODEL
 *   test_vhd crash DISK MODEL K S    as write, but the file refuses every
 *                                    write from its K-th on (vslop stopped
 *                                    between two steps); the image opened
 *                                    again must check, and every sector be
 *                                    its old or its new contents. Exit 0;
 *                                    prints "crashed" when K was reached
 *   test_vhd make  RAW OUT           OUT: RAW as vhd_write_dynamic() writes it
 *   test_vhd refuse DISK TEXT        the image is refused, the reason has TEXT
 *   test_vhd hostile                 malformed headers (built here) refused,
 *                                    random damage never crashes
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "disk/disk_vhd.h"   /* -Isrc; linked with src/disk/disk_vhd.c, vhd_write.c */
#include "stub_host_disk.h"

uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static void bye(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}

/* ---- the file, with the crash switch: writes from the limit on fail */
/* A new block's write (n == span: bitmap and data) cut by the crash is torn:
 * its first half written, the rest junk, so a BAT entry that pointed at it
 * too early would read junk. Shorter writes (a footer, a BAT entry, a
 * sector of data) are whole or not at all, as a sector is on the drive. */
typedef struct { int fd; long writes, limit; uint32_t span; } TFile;
static int t_rd(void *c, uint64_t off, void *b, uint32_t n) { return pread(((TFile *)c)->fd, b, n, (off_t)off) == (ssize_t)n; }
static int t_wr(void *c, uint64_t off, const void *b, uint32_t n)
{
    TFile *t = (TFile *)c;
    if (t->limit && ++t->writes >= t->limit) {
        if (t->writes == t->limit && n == t->span) {
            uint8_t *j = malloc(n);
            memcpy(j, b, n / 2);
            memset(j + n / 2, 0xEE, n - n / 2);
            if (pwrite(t->fd, j, n, (off_t)off) != (ssize_t)n) bye("torn write");
            free(j);
        }
        return 0;
    }
    return pwrite(t->fd, b, n, (off_t)off) == (ssize_t)n;
}
static int t_trunc(void *c, uint64_t size)
{
    TFile *t = (TFile *)c;
    if (t->limit && t->writes >= t->limit) return 0;   /* stopped: nothing more reaches the file */
    return ftruncate(t->fd, (off_t)size) == 0;
}
static Vhd *t_open(const char *path, TFile *t, int ro, char *err, size_t errn)
{
    memset(t, 0, sizeof *t);
    if ((t->fd = open(path, ro ? O_RDONLY : O_RDWR)) < 0) bye("cannot open %s", path);
    VhdIo io = { t, t_rd, t_wr, t_trunc, host_size(t->fd), NULL };
    return vhd_open_io(&io, ro, err, errn);
}
static uint8_t *slurp(const char *path, size_t *n)
{
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) bye("cannot open %s", path);
    uint8_t *p = malloc((size_t)st.st_size + 1);
    if (!p || read(fd, p, (size_t)st.st_size) != st.st_size) bye("cannot read %s", path);
    close(fd);
    *n = (size_t)st.st_size;
    return p;
}
static void spill(const char *path, const uint8_t *p, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, p, n) != (ssize_t)n) bye("cannot write %s", path);
    close(fd);
}

static int same_as(Vhd *v, const uint8_t *model, size_t n)
{
    if (v->size != n) { printf("size %llu, model %zu\n", (unsigned long long)v->size, n); return 0; }
    uint8_t *b = malloc(1 << 20);
    for (size_t off = 0; off < n; off += 1 << 20) {
        uint32_t k = n - off < (1u << 20) ? (uint32_t)(n - off) : 1u << 20;
        if (!vhd_read(v, off, b, k)) { printf("read at %zu failed\n", off); free(b); return 0; }
        if (memcmp(b, model + off, k)) {
            for (uint32_t i = 0; i < k; i++)
                if (b[i] != model[off + i]) { printf("differs at byte %zu\n", off + i); break; }
            free(b);
            return 0;
        }
    }
    free(b);
    return 1;
}

static uint64_t rng;
static uint32_t rnd(void) { rng = rng * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rng >> 33); }

/* n random writes; returns the number done before a refused one (crash) */
static int writes(Vhd *v, uint8_t *model, size_t size, int n, long *crash_at, uint64_t *c_off, uint32_t *c_len, uint8_t **c_old)
{
    uint8_t *b = malloc(5u << 20), *rb = malloc(5u << 20);
    uint64_t sec = size / 512;
    for (int i = 0; i < n; i++) {
        uint32_t len = 1 + (rnd() % 8 == 0 ? rnd() % 8192 : rnd() % 64);   /* sectors; some across 2 MB blocks */
        if (len > sec) len = (uint32_t)sec;
        uint64_t lba = ((uint64_t)rnd() << 16 ^ rnd()) % (sec - len + 1);
        uint32_t nb = len * 512;
        for (uint32_t j = 0; j < nb; j++) b[j] = (uint8_t)rnd();
        if (!vhd_write(v, lba * 512, b, nb)) {
            if (!crash_at) bye("write %d (%u sectors at %llu) failed", i, len, (unsigned long long)lba);
            *crash_at = i; *c_off = lba * 512; *c_len = nb;
            *c_old = malloc(nb);
            memcpy(*c_old, model + lba * 512, nb);
            memcpy(model + lba * 512, b, nb);   /* the model holds the new data; c_old the old */
            free(b); free(rb);
            return i;
        }
        memcpy(model + lba * 512, b, nb);
        if (!vhd_read(v, lba * 512, rb, nb) || memcmp(rb, b, nb)) bye("write %d does not read back", i);
    }
    free(b); free(rb);
    return n;
}

static int cmd_read(const char *disk, const char *raw)
{
    char err[300];
    TFile t;
    size_t n;
    uint8_t *m = slurp(raw, &n);
    Vhd *v = t_open(disk, &t, 1, err, sizeof err);
    if (!v) bye("%s: not opened: %s", disk, err[0] ? err : "not a VHD");
    int ok = same_as(v, m, n);
    vhd_free(v);
    free(m);
    if (!ok) bye("%s differs from %s", disk, raw);
    return 0;
}
static int cmd_write(const char *disk, const char *model_path, int n, long limit)
{
    char err[300];
    TFile t;
    size_t size;
    uint8_t *model = slurp(model_path, &size);
    Vhd *v = t_open(disk, &t, 0, err, sizeof err);
    if (!v) bye("%s: not opened: %s", disk, err[0] ? err : "not a VHD");
    t.limit = limit;
    t.span = v->dyn ? v->bmp + v->bsize : 0;
    long crashed = -1;
    uint64_t c_off = 0;
    uint32_t c_len = 0;
    uint8_t *c_old = NULL;
    writes(v, model, size, n, limit ? &crashed : NULL, &c_off, &c_len, &c_old);
    vhd_free(v);
    close(t.fd);
    /* as the next start sees the file */
    v = t_open(disk, &t, 1, err, sizeof err);
    if (!v) bye("%s: after %s, not opened again: %s", disk, crashed >= 0 ? "the crash" : "the writes", err);
    int ok;
    if (crashed < 0) {
        ok = same_as(v, model, size);
    } else {   /* each sector of the write cut short: old or new; every other sector as the model */
        uint8_t *now = malloc(size);
        ok = vhd_read(v, 0, now, (uint32_t)size);
        for (uint64_t s = 0; ok && s < size / 512; s++) {
            const uint8_t *got = now + s * 512, *want = model + s * 512;
            int in = s * 512 >= c_off && s * 512 < c_off + c_len;
            if (!memcmp(got, want, 512)) continue;
            if (in && !memcmp(got, c_old + (s * 512 - c_off), 512)) continue;
            printf("sector %llu is neither old nor new (write %ld cut at file write %ld)\n", (unsigned long long)s, crashed, limit);
            ok = 0;
        }
        free(now);
        printf("crashed at write %ld\n", crashed);
    }
    vhd_free(v);
    close(t.fd);
    free(c_old);
    if (!ok) bye("%s: not what was written", disk);
    if (crashed < 0) spill(model_path, model, size);
    free(model);
    return 0;
}

typedef struct { const uint8_t *p; size_t n; int fd; } MkCtx;
static int mk_rd(void *c, uint64_t off, void *b, uint32_t n)
{
    MkCtx *m = (MkCtx *)c;
    memset(b, 0, n);
    if (off < m->n) memcpy(b, m->p + off, m->n - off < n ? m->n - off : n);
    return 1;
}
static int mk_wr(void *c, uint64_t off, const void *b, uint32_t n) { return pwrite(((MkCtx *)c)->fd, b, n, (off_t)off) == (ssize_t)n; }
static int cmd_make(const char *raw, const char *out)
{
    size_t n;
    uint8_t *p = slurp(raw, &n);
    MkCtx m = { p, n, open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644) };
    VhdWriteJob j;
    memset(&j, 0, sizeof j);
    j.size = n;
    memset(j.id, 0x5A, 16);
    j.rd = mk_rd; j.rd_ctx = &m; j.wr = mk_wr; j.wr_ctx = &m;
    char err[200];
    if (m.fd < 0 || !vhd_write_dynamic(&j, NULL, err, sizeof err)) bye("make: %s", err);
    close(m.fd);
    free(p);
    return 0;
}
static int cmd_refuse(const char *disk, const char *text)
{
    char err[300];
    TFile t;
    Vhd *v = t_open(disk, &t, 0, err, sizeof err);
    if (v) bye("%s was opened", disk);
    if (!strstr(err, text)) bye("%s: refused with \"%s\", not \"%s\"", disk, err, text);
    printf("refused: %s\n", err);
    return 0;
}

/* ---- hostile images, in memory */
typedef struct { uint8_t *p; size_t n; } Mem;
static struct { uint64_t off; uint32_t n; } wlog[8];
static int nwlog;
static int m_rd(void *c, uint64_t off, void *b, uint32_t n)
{
    Mem *m = (Mem *)c;
    if (off > m->n || n > m->n - off) return 0;
    memcpy(b, m->p + off, n);
    return 1;
}
static int m_wr(void *c, uint64_t off, const void *b, uint32_t n)
{
    Mem *m = (Mem *)c;
    if (nwlog < 8) { wlog[nwlog].off = off; wlog[nwlog].n = n; }
    nwlog++;
    if (off > m->n || n > m->n - off) {   /* grows, as a file does, up to a bound */
        if (off > (64u << 20) || n > (64u << 20) - off) return 0;
        uint8_t *q = realloc(m->p, (size_t)(off + n));
        if (!q) return 0;
        memset(q + m->n, 0, (size_t)(off + n) - m->n);
        m->p = q; m->n = (size_t)(off + n);
    }
    memcpy(m->p + off, b, n);
    return 1;
}
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }
static uint32_t sum(const uint8_t *p, size_t n, size_t skip)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) if (i < skip || i >= skip + 4) s += p[i];
    return ~s;
}
/* a dynamic VHD of size bytes, 64 KB blocks, blocks 0 and 1 stored: footer copy,
 * header at 512, BAT at 1536, blocks, footer. foot/dyn/bat offsets returned. */
#define HB 65536u
static Mem hostile_base(uint64_t size)
{
    uint32_t nb = (uint32_t)((size + HB - 1) / HB), batb = (nb * 4 + 511) & ~511u, span = 512 + HB;
    uint64_t d0 = 1536 + batb, fo = d0 + 2ull * span;
    Mem m = { calloc(1, (size_t)fo + 512), (size_t)fo + 512 };
    uint8_t *f = m.p + fo, *dh = m.p + 512;
    vhd_footer(f, size, (const uint8_t *)"0123456789abcdef", 1);
    memcpy(m.p, f, 512);
    memcpy(dh, "cxsparse", 8);
    put64(dh + 8, ~0ull); put64(dh + 16, 1536); put32(dh + 24, 0x10000); put32(dh + 28, nb); put32(dh + 32, HB);
    put32(dh + 36, sum(dh, 1024, 36));
    memset(m.p + 1536, 0xFF, batb);
    put32(m.p + 1536, (uint32_t)(d0 / 512));
    put32(m.p + 1540, (uint32_t)((d0 + span) / 512));
    memset(m.p + d0, 0xFF, 512);
    memset(m.p + d0 + span, 0x00, 512);   /* block 1: every sector absent (a block another program made) */
    memset(m.p + d0 + 512, 0xAB, HB);
    memset(m.p + d0 + span + 512, 0xCD, HB);
    return m;
}
static void refix(Mem *m)   /* checksums made right again after a change */
{
    uint8_t *f = m->p + m->n - 512;
    put32(f + 64, sum(f, 512, 64));
    if (m->n >= 1536 && !memcmp(m->p + 512, "cxsparse", 8)) put32(m->p + 512 + 36, sum(m->p + 512, 1024, 36));
}
static Vhd *m_open(Mem *m, int ro, char *err, size_t errn)
{
    VhdIo io = { m, m_rd, m_wr, NULL, m->n, NULL };
    return vhd_open_io(&io, ro, err, errn);
}
static void expect_refused(Mem *m, const char *text, const char *what)
{
    char err[300];
    Vhd *v = m_open(m, 0, err, sizeof err);
    CHECK(!v && strstr(err, text), "%s: %s (wanted \"%s\")", what, v ? "opened" : err, text);
    vhd_free(v);
    free(m->p);
}
static int cmd_hostile(void)
{
    char err[300];
    const uint64_t SZ = 4 * HB;
    Mem m = hostile_base(SZ);
    Vhd *v = m_open(&m, 0, err, sizeof err);
    CHECK(v && v->dyn && v->size == SZ, "the base image: %s", err);
    if (v) {   /* block 1's absent sectors read as zeros; a write sets only its sectors' bits */
        uint8_t b[1024], z[1024], w[512];
        memset(z, 0, sizeof z);
        CHECK(vhd_read(v, HB, b, 1024) && !memcmp(b, z, 1024), "absent sectors are not zeros");
        CHECK(vhd_read(v, 0, b, 512) && b[0] == 0xAB && b[511] == 0xAB, "block 0's data");
        memset(w, 0x77, sizeof w);
        CHECK(vhd_write(v, HB + 512, w, 512), "write into block 1");
        CHECK(vhd_read(v, HB, b, 1024) && !memcmp(b, z, 512) && !memcmp(b + 512, w, 512), "block 1 after a write: sector 0 zeros, 1 written");
        CHECK(!vhd_write(v, 3, w, 512) && !vhd_write(v, SZ - 256, w, 512) && !vhd_write(v, SZ, w, 512), "unaligned or past-the-end writes taken");
        uint8_t big[2048];
        CHECK(!vhd_read(v, SZ - 1024, big, 2048), "a read past the end taken");
        size_t before = m.n;
        uint64_t fo = v->foot_off;
        nwlog = 0;
        CHECK(vhd_write(v, 3 * HB, w, 512) && m.n == before + 512 + HB && !memcmp(m.p + m.n - 512, "conectix", 8),
              "a new block: the file grows by one block, the footer at its end");
        /* the order (disk_vhd.h crash safety): the footer after the new block, the block, its BAT entry */
        CHECK(nwlog == 3 && wlog[0].off == fo + 512 + HB && wlog[0].n == 512 && wlog[1].off == fo && wlog[1].n == 512 + HB &&
              wlog[2].off == 1536 + 3 * 4 && wlog[2].n == 4, "a new block's writes: %d, in the wrong order", nwlog);
        vhd_free(v);
        Vhd *v2 = m_open(&m, 1, err, sizeof err);   /* opened again: the new block is there */
        CHECK(v2 && vhd_read(v2, 3 * HB, b, 512) && !memcmp(b, w, 512), "the new block, opened again: %s", err);
        vhd_free(v2);
    }
    free(m.p);

    /* each refusal, with a checksum that matches (so the check behind it is what refuses) */
    m = hostile_base(SZ); put32(m.p + m.n - 512 + 60, 4); refix(&m); expect_refused(&m, "differencing", "type 4");
    m = hostile_base(SZ); put32(m.p + m.n - 512 + 60, 7); refix(&m); expect_refused(&m, "disk type", "type 7");
    m = hostile_base(SZ); m.p[m.n - 512 + 50] ^= 1; expect_refused(&m, "checksum", "footer checksum");
    m = hostile_base(SZ); m.p[512 + 40] ^= 1; expect_refused(&m, "header checksum", "header checksum");
    m = hostile_base(SZ); put64(m.p + m.n - 512 + 48, 1000); refix(&m); expect_refused(&m, "whole sectors", "size not sectors");
    m = hostile_base(SZ); put64(m.p + m.n - 512 + 48, VHD_MAX_BYTES + 512); refix(&m); expect_refused(&m, "2040 GB", "size too big");
    m = hostile_base(SZ); put64(m.p + m.n - 512 + 48, SZ * 2); refix(&m); expect_refused(&m, "block table", "BAT too small for the size");
    m = hostile_base(SZ); put32(m.p + 512 + 32, 3 * HB); refix(&m); expect_refused(&m, "block size", "block size not a power of 2");
    m = hostile_base(SZ); put32(m.p + 512 + 32, 512); refix(&m); expect_refused(&m, "block size", "block size too small");
    m = hostile_base(SZ); put32(m.p + 512 + 28, VHD_BAT_MAX + 1); refix(&m); expect_refused(&m, "block table", "too many entries");
    m = hostile_base(SZ); put64(m.p + 512 + 16, 1ull << 40); refix(&m); expect_refused(&m, "block table", "BAT past the end");
    m = hostile_base(SZ); put64(m.p + 512 + 16, 512); refix(&m); expect_refused(&m, "block table", "BAT on the header");
    m = hostile_base(SZ); put64(m.p + m.n - 512 + 16, m.n); refix(&m); expect_refused(&m, "header offset", "header past the end");
    m = hostile_base(SZ); put64(m.p + m.n - 512 + 16, 3); refix(&m); expect_refused(&m, "header offset", "header unaligned");
    m = hostile_base(SZ); memcpy(m.p + 512, "xxsparse", 8); expect_refused(&m, "no dynamic header", "header cookie");
    m = hostile_base(SZ); put32(m.p + 1536, 0xFFFFFFF0u); expect_refused(&m, "outside the file", "block past the end");
    m = hostile_base(SZ); put32(m.p + 1536, 1); expect_refused(&m, "headers", "block on the header");
    m = hostile_base(SZ); put32(m.p + 1536, (uint32_t)((m.n - 512) / 512 - 1)); expect_refused(&m, "outside the file", "block over the footer");
    m = hostile_base(SZ); { uint32_t a = (uint32_t)(m.p[1536] << 24 | m.p[1537] << 16 | m.p[1538] << 8 | m.p[1539]); put32(m.p + 1540, a + 1); }
    expect_refused(&m, "overlap", "two blocks overlapping");
    m = hostile_base(SZ); m.p[m.n - 512 + 84] = 1; refix(&m); expect_refused(&m, "saved", "saved state");
    m = hostile_base(SZ); put32(m.p + m.n - 512 + 12, 0x20000); refix(&m); expect_refused(&m, "version", "footer version 2");
    m = hostile_base(SZ); memset(m.p + m.n - 512, 0, 8); expect_refused(&m, "footer at its end is missing", "footer lost, copy at 0");
    m = hostile_base(SZ); m.n -= 100; expect_refused(&m, "footer at its end is missing", "cut short");
    {   /* VHDX */
        Mem x = { calloc(1, 1 << 16), 1 << 16 };
        memcpy(x.p, "vhdxfile", 8);
        expect_refused(&x, "VHDX", "VHDX");
    }
    {   /* a fixed VHD whose footer claims more than the file holds; and one that fits */
        Mem f = { calloc(1, 4096 + 512), 4096 + 512 };
        uint8_t id[16] = { 1 };
        vhd_footer(f.p + 4096, 8192, id, 1);
        put32(f.p + 4096 + 60, 2); put64(f.p + 4096 + 16, ~0ull); refix(&f);
        expect_refused(&f, "smaller than its footer", "fixed: size past the file");
        f.p = calloc(1, 4096 + 512); f.n = 4096 + 512;
        vhd_footer(f.p + 4096, 4096, id, 1);
        put32(f.p + 4096 + 60, 2); put64(f.p + 4096 + 16, ~0ull); refix(&f);
        Vhd *fv = m_open(&f, 0, err, sizeof err);
        uint8_t b[512];
        memset(b, 0x11, 512);
        CHECK(fv && !fv->dyn && fv->size == 4096 && vhd_write(fv, 3584, b, 512) && !vhd_write(fv, 4096, b, 512) &&
              !memcmp(f.p + 4096, "conectix", 8), "fixed: the guest's last sector, never the footer: %s", err);
        vhd_free(fv);
        free(f.p);
    }
    {   /* not a VHD at all: no error, the caller takes it as raw */
        Mem r = { calloc(1, 8192), 8192 };
        Vhd *rv = m_open(&r, 0, err, sizeof err);
        CHECK(!rv && !err[0], "a raw image: %s", err);
        free(r.p);
    }

    /* random damage to the headers, the BAT and the bitmaps (checksums made
     * right half the time): never a crash or a read outside the file */
    rng = 99;
    int opened = 0;
    for (int it = 0; it < 20000; it++) {
        m = hostile_base(SZ);
        int nflip = 1 + (int)(rnd() % 6);
        for (int k = 0; k < nflip; k++) {
            size_t where;
            switch (rnd() % 4) {
            case 0: where = m.n - 512 + rnd() % 512; break;
            case 1: where = 512 + rnd() % 1024; break;
            case 2: where = 1536 + rnd() % 512; break;
            default: where = rnd() % m.n; break;
            }
            m.p[where] = (uint8_t)(rnd() % 3 ? rnd() : (rnd() & 1 ? 0xFF : 0));
        }
        if (rnd() & 1) refix(&m);
        v = m_open(&m, (int)(rnd() & 1), err, sizeof err);
        if (v) {
            opened++;
            uint8_t b[4096];
            for (int k = 0; k < 8; k++) {
                uint64_t off = (uint64_t)(rnd() % (uint32_t)(v->size / 512)) * 512;
                uint32_t n = v->size - off < sizeof b ? (uint32_t)(v->size - off) : (uint32_t)sizeof b;
                (void)vhd_read(v, off, b, n);
                if (!v->ro) (void)vhd_write(v, off, b, n & ~511u);
            }
            vhd_free(v);
        } else {
            CHECK(err[0], "damaged image %d: refused without a reason", it);
        }
        free(m.p);
    }
    printf("hostile: %d of 20000 damaged images still opened (checked reads/writes ran)\n", opened);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 4 && !strcmp(argv[1], "read")) return cmd_read(argv[2], argv[3]);
    if (argc >= 4 && !strcmp(argv[1], "write")) {
        rng = argc > 5 ? strtoull(argv[5], NULL, 0) : 1;
        return cmd_write(argv[2], argv[3], argc > 4 ? atoi(argv[4]) : 300, 0);
    }
    if (argc >= 6 && !strcmp(argv[1], "crash")) {
        rng = strtoull(argv[5], NULL, 0);
        return cmd_write(argv[2], argv[3], 50, atol(argv[4]));
    }
    if (argc >= 4 && !strcmp(argv[1], "make")) return cmd_make(argv[2], argv[3]);
    if (argc >= 4 && !strcmp(argv[1], "refuse")) return cmd_refuse(argv[2], argv[3]);
    if (argc >= 2 && !strcmp(argv[1], "hostile")) {
        int r = cmd_hostile();
        printf(r ? "hostile: %d failures\n" : "hostile: ok\n", fails);
        return r;
    }
    fprintf(stderr, "usage: see tests/test_vhd.c\n");
    return 2;
}
