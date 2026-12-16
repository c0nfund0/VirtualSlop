// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * fuzz_virtiofs.c - libFuzzer harness for shared folders: the virtio
 * transport (src/dev_virtio.h), the FUSE server (src/dev_virtiofs.h) and the
 * host file system layer (src/host_fs_posix.h), on the machine model with no
 * hypervisor (tests/control_stub.h), against a throwaway folder tree.
 *
 * At start: a temporary folder (under $TMPDIR, else build/fuzz/tmp) with
 * share/ (shared read-write) and outside/ (must never be reached). Each
 * input starts from a fresh share/ (a few files, a folder, a link pointing
 * out, a FIFO), a device reset and FUSE_INIT, then runs operations:
 *
 *   0  FUSE request: u8 opcode, u8 node selector, u8 fh selector, u8 reply
 *      cap selector, u8 body length, body (fh/nodeid fields patched in
 *      from earlier replies so deeper paths are reached)
 *   1  raw descriptor chain on queue 0 or 1: u8 count (1-8), 16 bytes each,
 *      u16 head, u8 available index bump
 *   2  BAR0 write: u16 offset, u8 size, u64 value
 *   3  BAR0 read: u16 offset, u8 size
 *   4  PCI configuration write: u8 offset, u8 size, u32 value
 *   5  device reset and set-up again
 *
 * After each input, outside/ must hold exactly what it started with (one
 * file, unchanged contents and mode): any difference is an escape and
 * aborts. Anything ASan/UBSan reports is a finding too.
 */
#define VFS_MAX_NODES   256u
#define VFS_MAX_HANDLES 32u
#include "../control_stub.h"
#include <dirent.h>
#include <ftw.h>
#include <sys/stat.h>
#include <unistd.h>

static char fz_root[512], fz_share[600], fz_out[600];
static uint64_t bar;
static uint64_t qdesc[2] = { 0x100000, 0x110000 }, qavail[2], qused[2];
static uint16_t qsize[2] = { 64, 256 }, aidx[2];

static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | 8u << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | 8u << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}

static void setup(void)
{
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    cfg_wr(4, 2, 7);
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 1); mw(0x0C, 4, 1); mw(0x14, 1, 0x0B);
    for (int q = 0; q < 2; q++) {
        qavail[q] = qdesc[q] + 0x8000; qused[q] = qdesc[q] + 0xC000;
        mw(0x16, 2, (uint64_t)q); mw(0x18, 2, qsize[q]);
        mw(0x20, 8, qdesc[q]); mw(0x28, 8, qavail[q]); mw(0x30, 8, qused[q]);
        uint16_t z = 0;
        gpa_write(qavail[q], &z, 2); gpa_write(qavail[q] + 2, &z, 2);
        mw(0x1C, 2, 1);
        aidx[q] = 0;
    }
    mw(0x14, 1, 0x0F);
}

#define REQ_AT 0x800000u
#define REP_AT 0xA00000u
static void post(int q, const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)(i + 1);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(qdesc[q] + 16u * (uint32_t)i, e, 16);
    }
    uint16_t h = 0;
    gpa_write(qavail[q] + 4 + 2u * (aidx[q] % qsize[q]), &h, 2);
    aidx[q]++;
    gpa_write(qavail[q] + 2, &aidx[q], 2);
    mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
}

static uint64_t ids[16], fhs[16];
static int nids, nfhs;
static uint8_t rep[64];
static int fuse(uint32_t op, uint64_t node, const uint8_t *body, uint32_t blen, uint32_t cap)
{
    uint8_t h[40];
    uint32_t len = 40 + blen;
    uint64_t uq = 1;
    memset(h, 0, 40);
    memcpy(h, &len, 4); memcpy(h + 4, &op, 4); memcpy(h + 8, &uq, 8); memcpy(h + 16, &node, 8);
    gpa_write(REQ_AT, h, 40);
    if (blen) gpa_write(REQ_AT + 0x1000, body, blen);
    uint64_t a[4]; uint32_t l[4]; uint16_t f[4];
    int n = 0;
    a[n] = REQ_AT; l[n] = 40; f[n++] = 0;
    if (blen) { a[n] = REQ_AT + 0x1000; l[n] = blen; f[n++] = 0; }
    if (cap) { a[n] = REP_AT; l[n] = cap; f[n++] = 2; }
    memset(rep, 0, sizeof rep);
    gpa_write(REP_AT, rep, sizeof rep);
    post(op == 2 || op == 42 ? 0 : 1, a, l, f, n);
    gpa_read(REP_AT, rep, sizeof rep);
    int32_t err;
    memcpy(&err, rep + 4, 4);
    return err;
}

/* ---- the folder tree */
static int rm_cb(const char *p, const struct stat *st, int fl, struct FTW *f)
{
    (void)st; (void)fl;
    if (f->level > 0) remove(p);
    return 0;
}
static void put(const char *dir, const char *name, const char *text)
{
    char p[800];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    if (f) { fputs(text, f); fclose(f); }
}
static int open_cb(const char *p, const struct stat *st, int fl, struct FTW *f)
{
    (void)f;
    if (fl == FTW_D || fl == FTW_DNR || (st && S_ISDIR(st->st_mode))) chmod(p, 0755);   /* guest chmod 000 */
    return 0;
}
static void fresh_share(void)
{
    chmod(fz_share, 0755);
    nftw(fz_share, open_cb, 16, FTW_PHYS);
    nftw(fz_share, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    char p[800], q[800];
    put(fz_share, "a", "alpha");
    put(fz_share, "b", "bravo bravo");
    snprintf(p, sizeof p, "%s/d", fz_share); mkdir(p, 0755);
    put(fz_share, "d/c", "charlie");
    snprintf(p, sizeof p, "%s/l", fz_share); snprintf(q, sizeof q, "%s/secret", fz_out); symlink(q, p);
    snprintf(p, sizeof p, "%s/dl", fz_share); symlink(fz_out, p);
    snprintf(p, sizeof p, "%s/f", fz_share); mkfifo(p, 0644);
}
static void check_outside(void)
{
    DIR *d = opendir(fz_out);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    if (d) closedir(d);
    char p[800], b[64] = { 0 };
    snprintf(p, sizeof p, "%s/secret", fz_out);
    FILE *f = fopen(p, "rb");
    size_t k = f ? fread(b, 1, sizeof b - 1, f) : 0;
    if (f) fclose(f);
    struct stat st;
    if (n != 1 || k != 6 || memcmp(b, "SECRET", 6) || stat(p, &st) || (st.st_mode & 07777) != 0600) {
        fprintf(stderr, "ESCAPE: outside/ changed (%d entries, %zu bytes)\n", n, k);
        abort();
    }
}

static void fz_init(void)
{
    const char *t = getenv("TMPDIR");
    snprintf(fz_root, sizeof fz_root, "%s/vslop-fuzz-virtiofs-XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(fz_root)) { perror("mkdtemp"); exit(1); }
    snprintf(fz_share, sizeof fz_share, "%s/share", fz_root);
    snprintf(fz_out, sizeof fz_out, "%s/outside", fz_root);
    mkdir(fz_share, 0755); mkdir(fz_out, 0755);
    put(fz_out, "secret", "SECRET");
    char p[800];
    snprintf(p, sizeof p, "%s/secret", fz_out);
    chmod(p, 0600);
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    char opt[700], err[200];
    snprintf(opt, sizeof opt, "fz=%s", fz_share);
    if (!vfs_parse_opt(opt, err, sizeof err)) { fprintf(stderr, "%s\n", err); exit(1); }
    g_ahci = 0;
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) { fz_init(); inited = 1; }
    fresh_share();
    setup();
    nids = nfhs = 0;
    ids[nids++] = 1;
    { uint32_t in[4] = { 7, 31, 65536, 0xFFFFFFFFu }; fuse(26, 0, (const uint8_t *)in, 16, 80); }
    size_t i = 0;
    int steps = 0;
    while (i < size && steps++ < 64) {
        uint8_t op = data[i++] % 6;
        if (op == 0) {
            if (size - i < 5) break;
            uint32_t opc = (uint32_t)data[i] % 53;
            uint8_t ns = data[i + 1], fs = data[i + 2], cs = data[i + 3];
            uint32_t bl = data[i + 4];
            i += 5;
            if (bl > size - i) bl = (uint32_t)(size - i);
            uint8_t body[300];
            memcpy(body, data + i, bl);
            i += bl;
            /* the handle-carrying opcodes have fh first; patch a known one in */
            if ((fs & 0x80) && nfhs && bl >= 8) memcpy(body, &fhs[fs % nfhs], 8);
            if ((fs & 0x40) && nids && bl >= 8) memcpy(body, &ids[(fs >> 3) % nids], 8);   /* RENAME newdir, forget */
            uint64_t node = (ns & 0x80) ? (uint64_t)ns * 0x0101010101ull : ids[ns % nids];
            static const uint32_t caps[8] = { 0, 8, 16, 40, 120, 144, 4096, 1u << 20 };
            int r = fuse(opc, node, body, bl, caps[cs & 7]);
            if (r == 0 && (opc == 1 || opc == 9 || opc == 35 || opc == 8) && nids < 16) memcpy(&ids[nids++], rep + 16, 8);
            if (r == 0 && (opc == 14 || opc == 27) && nfhs < 16) memcpy(&fhs[nfhs++], rep + 16, 8);
        } else if (op == 1) {
            if (size - i < 4) break;
            int q = data[i] & 1, n = 1 + data[i] / 2 % 8;
            i++;
            for (int k = 0; k < n && size - i >= 16; k++, i += 16) gpa_write(qdesc[q] + 16u * (uint32_t)k, data + i, 16);
            if (size - i < 3) break;
            uint16_t head; memcpy(&head, data + i, 2);
            uint8_t bump = data[i + 2];
            i += 3;
            gpa_write(qavail[q] + 4 + 2u * (aidx[q] % qsize[q]), &head, 2);
            aidx[q] = (uint16_t)(aidx[q] + bump);
            gpa_write(qavail[q] + 2, &aidx[q], 2);
            mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
        } else if (op == 2) {
            if (size - i < 11) break;
            uint16_t off; uint64_t v;
            memcpy(&off, data + i, 2); memcpy(&v, data + i + 3, 8);
            int sz = 1 << (data[i + 2] & 3);
            i += 11;
            mw(off % 0x4000u, sz, v);
        } else if (op == 3) {
            if (size - i < 3) break;
            uint16_t off; memcpy(&off, data + i, 2);
            mr(off % 0x4000u, 1 << (data[i + 2] & 3));
            i += 3;
        } else if (op == 4) {
            if (size - i < 6) break;
            uint32_t v; memcpy(&v, data + i + 2, 4);
            int off = data[i];
            if (off >= 0x10 && off < 0x18) off = 0x40;   /* keep BAR0 where it is */
            cfg_wr(off, 1 << (data[i + 1] % 3), v);
            i += 6;
        } else {
            setup();
            fuse(26, 0, (const uint8_t *)"\x07\0\0\0\x1f\0\0\0\0\0\0\0\0\0\0\0", 16, 80);
            nids = 1; nfhs = 0;
        }
    }
    mw(0x14, 1, 0);   /* reset: closes every host handle */
    check_outside();
    return 0;
}
