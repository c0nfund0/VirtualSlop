/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmgs.c - src/disk/vmgs.c and src/core/uefi_vars.c (the guest state
 * file's UEFI variables, MokList written from the host) on synthetic v1
 * and v3 files built here from the layouts in docs/GPUP_PLAN.md 6.9:
 * reading, MokList added and read back, idempotence, a second
 * certificate, a vendor that was not there, everything else kept byte for
 * byte, a write that fails halfway leaving the old state current, the
 * encryption query, and hostile files refused. Then uefi_vmgs_mok_file()
 * on a real file (the host contract: the backup, the read back).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "disk/vmgs.h"
#include "core/uefi_vars.h"
#include "disk/inflate.h"
#include "stub_host_disk.h"   /* host_flush() */
#include <sys/file.h>
#include <fcntl.h>

/* a test file, 0600 as vslop's own */
static FILE *wopen(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}

/* the rest of the file part of the host contract src/host/uefi_vmgs_file.c
 * uses, as the platforms do it (host_open's lock: flock) */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, rw ? O_RDWR : O_RDONLY);
    if (fd < 0) return 0;
    if (flock(fd, (rw ? LOCK_EX : LOCK_SH) | LOCK_NB)) { close(fd); *ro = HOST_OPEN_BUSY; return 0; }
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *b, uint32_t n) { return pread(f, b, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *b, uint32_t n) { return pwrite(f, b, n, (off_t)off) == (ssize_t)n; }
void host_close(HostFile f) { close(f); }
int host_path_exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    char tmp[700];
    (void)cb; (void)ctx;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = wopen(tmp);
    if (!f) return 0;
    for (int i = 0; i < nv; i++) if (fwrite(v[i].p, 1, v[i].n, f) != v[i].n) { fclose(f); return 0; }
    return !fclose(f) && !rename(tmp, path);
}

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t crc(const uint8_t *p, size_t n) { return infl_crc32(0, p, n); }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void p64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---- a file in memory ---- */
typedef struct { uint8_t *p; size_t n; int writes, fail_at; } Mem;
static int m_rd(void *c, uint64_t off, void *b, uint32_t n)
{
    Mem *m = c;
    if (off > m->n || n > m->n - off) return 0;
    memcpy(b, m->p + off, n);
    return 1;
}
static int m_wr(void *c, uint64_t off, const void *b, uint32_t n)
{
    Mem *m = c;
    if (m->fail_at && ++m->writes >= m->fail_at) return 0;
    if (off > m->n || n > m->n - off) return 0;
    memcpy(m->p + off, b, n);
    return 1;
}
static int m_fl(void *c) { (void)c; return 1; }
static VmgsIo mio(Mem *m) { VmgsIo io = { m, m_rd, m_wr, m_fl, m->n }; return io; }

static void footer(Mem *m) { memcpy(m->p + m->n - 512, "conectix", 8); }

static void guid(const char *s, uint8_t g[16])
{
    static const int pos[16] = { 6, 4, 2, 0, 11, 9, 16, 14, 19, 21, 24, 26, 28, 30, 32, 34 };
    for (int i = 0; i < 16; i++) { unsigned v = 0; if (sscanf(s + pos[i], "%2x", &v) != 1) v = 0; g[i] = (uint8_t)v; }
}
static size_t u16(const char *a, uint8_t *o)   /* ASCII -> UTF-16LE with the NUL */
{
    size_t k = 0;
    for (; *a; a++) { o[k++] = (uint8_t)*a; o[k++] = 0; }
    o[k++] = 0; o[k++] = 0;
    return k;
}

#define G_GLOBAL "8be4df61-93ca-11d2-aa0d-00e098032b8c"
#define G_SHIM   "605dab50-e046-4300-abb6-3dd810dd8b23"
#define G_DB     "d719b2cb-3d3a-4596-a3bc-dad00e67656f"

/* two small "certificates": DER SEQUENCEs of the right shape */
static uint8_t cert1[300], cert2[200];
static void make_certs(void)
{
    cert1[0] = 0x30; cert1[1] = 0x82; cert1[2] = 0x01; cert1[3] = 0x28;   /* 296 bytes follow */
    for (int i = 4; i < 300; i++) cert1[i] = (uint8_t)(i * 7);
    cert2[0] = 0x30; cert2[1] = 0x81; cert2[2] = 197;
    for (int i = 3; i < 200; i++) cert2[i] = (uint8_t)(i * 13 + 1);
}

/* ---- version 3 ---- */
#define V3_BLOCKS 64
static size_t v3_var(uint8_t *o, const char *vendor, const char *name, uint32_t attr, const uint8_t *d, uint16_t dn)
{
    uint8_t nm[128];
    size_t nb = u16(name, nm);
    memset(o, 0, 48);
    p32(o + 4, (uint32_t)(48 + nb + dn));
    p32(o + 8, attr);
    o[12] = 0xE8; o[13] = 0x07;   /* a timestamp to keep */
    guid(vendor, o + 28);
    p16(o + 44, (uint32_t)nb);
    p16(o + 46, dn);
    memcpy(o + 48, nm, nb);
    memcpy(o + 48 + nb, d, dn);
    return 48 + nb + dn;
}
static void v3_header(uint8_t *h, uint32_t seq, uint32_t ft, uint16_t enc)
{
    memset(h, 0, 168);
    memcpy(h, "GUESTRTS", 8);
    p32(h + 8, 0x00030000);
    p32(h + 16, seq);
    p32(h + 20, 168);
    p32(h + 24, ft);
    p32(h + 28, 1);
    p16(h + 32, enc);
    p32(h + 12, crc(h, 168));
}
static void v3_entry(uint8_t *t, int i, uint32_t off, uint32_t alloc, uint64_t valid, uint32_t attr)
{
    uint8_t *e = t + i * 64;
    memset(e, 0, 64);
    p32(e, off); p32(e + 4, alloc); p64(e + 8, valid); p32(e + 44, attr);
}
/* headers: slot 0 valid (sequence 5), slot 1 empty; table at block 2;
 * file 1 (variables) at block 3; file 2 (another file) at blocks 5-6 */
static Mem v3_build(int with_mok_req)
{
    Mem m = { calloc(1, V3_BLOCKS * 4096 + 512), V3_BLOCKS * 4096 + 512, 0, 0 };
    uint8_t blob[4096], *t = m.p + 2 * 4096, boot[2] = { 1, 0 }, dbd[40];
    size_t n = 0;
    memset(dbd, 0x5a, sizeof dbd);
    n += v3_var(blob + n, G_GLOBAL, "BootOrder", 7, boot, 2);
    n += v3_var(blob + n, G_DB, "db", 0x27, dbd, sizeof dbd);
    if (with_mok_req) {
        n += v3_var(blob + n, G_SHIM, "MokNew", 3, boot, 2);
        n += v3_var(blob + n, G_SHIM, "MokAuth", 3, boot, 1);
    }
    memcpy(m.p + 3 * 4096, blob, n);
    v3_entry(t, 0, 2, 1, 4096, 0);
    v3_entry(t, 1, 3, 1, n, 0);
    v3_entry(t, 2, 5, 2, 8000, 0);
    for (int i = 0; i < 8192; i++) m.p[5 * 4096 + i] = (uint8_t)(i ^ 0xA5);
    v3_header(m.p, 5, 2, 0);
    footer(&m);
    return m;
}
static void v3_rehdr(Mem *m) { p32(m->p + 12, 0); p32(m->p + 12, crc(m->p, 168)); }

static int has_var(UefiVars *uv, const char *vendor, const char *name, uint32_t *len)
{
    UefiGuid g;
    guid(vendor, g.b);
    return uefi_vars_get(uv, &g, name, NULL, NULL, len);
}

static const char *g_out;   /* argv[1]: files for the script's independent checks */
static void save(const char *name, const Mem *m)
{
    char path[600];
    if (!g_out) return;
    snprintf(path, sizeof path, "%s/%s", g_out, name);
    FILE *f = wopen(path);
    if (f) { fwrite(m->p, 1, m->n, f); fclose(f); }
}

static void test_v3(void)
{
    char err[400];
    Mem m = v3_build(1);
    VmgsIo io = mio(&m);
    UefiVars uv;
    CHECK(vmgs_encrypted(&io, err, sizeof err) == 0);
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    CHECK(vmgs_version(uv.impl) == 3 && vmgs_count(uv.impl) == 4);
    CHECK(has_var(&uv, G_SHIM, "MokNew", NULL));
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 1);
    int ch = 0;
    CHECK(uefi_vars_commit(&uv, &ch, err, sizeof err) && ch == 1);
    uefi_vars_close(&uv);
    /* read back from the file */
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    uint32_t len = 0;
    const uint8_t *d;
    uint32_t attr;
    UefiGuid shim;
    guid(G_SHIM, shim.b);
    CHECK(uefi_vars_get(&uv, &shim, "MokList", &attr, &d, &len) && attr == 3);
    CHECK(len == 28 + 16 + sizeof cert1 && uefi_siglist_has_x509(d, len, cert1, sizeof cert1) == 1);
    CHECK(!memcmp(d + 28, UEFI_GUID_SHIM_LOCK.b, 16));
    CHECK(!has_var(&uv, G_SHIM, "MokNew", NULL) && !has_var(&uv, G_SHIM, "MokAuth", NULL));
    UefiGuid gg;
    guid(G_GLOBAL, gg.b);
    CHECK(uefi_vars_get(&uv, &gg, "BootOrder", &attr, &d, &len) && attr == 7 && len == 2 && d[0] == 1);
    CHECK(vmgs_at(uv.impl, 0)->ts[0] == 0xE8);   /* the timestamp kept */
    /* the other file and the active header */
    int other_ok = 1;
    for (int i = 0; i < 8192; i++) if (m.p[5 * 4096 + i] != (uint8_t)(i ^ 0xA5)) other_ok = 0;
    CHECK(other_ok);
    CHECK(g32(m.p + 512 + 16) == 6);   /* slot 1 now current */
    /* again: nothing to do */
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 2);
    CHECK(uefi_vars_commit(&uv, &ch, err, sizeof err) && ch == 0);
    /* a second certificate: appended */
    CHECK(uefi_mok_add(&uv, cert2, sizeof cert2, err, sizeof err) == 1);
    CHECK(uefi_vars_commit(&uv, &ch, err, sizeof err) && ch == 1);
    CHECK(uefi_vars_get(&uv, &shim, "MokList", &attr, &d, &len));
    CHECK(uefi_siglist_has_x509(d, len, cert1, sizeof cert1) == 1 && uefi_siglist_has_x509(d, len, cert2, sizeof cert2) == 1);
    CHECK(g32(m.p + 16) == 7);   /* slot 0 again */
    uefi_vars_close(&uv);
    save("v3-after.vmgs", &m);

    /* a write that fails before the header: the old state stays current */
    Mem c = v3_build(0);
    io = mio(&c);
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    c.fail_at = 3;   /* data, table, then the header fails */
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 1);
    CHECK(!uefi_vars_commit(&uv, &ch, err, sizeof err));
    uefi_vars_close(&uv);
    c.fail_at = 0;
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    CHECK(!has_var(&uv, G_SHIM, "MokList", NULL) && vmgs_count(uv.impl) == 2);
    uefi_vars_close(&uv);
    free(c.p);

    /* MokList with other attributes: refused */
    c = v3_build(0);
    io = mio(&c);
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    uint8_t junk[44];
    memset(junk, 0, sizeof junk);
    CHECK(uefi_vars_set(&uv, &shim, "MokList", 7, junk, 0, err, sizeof err));
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 0 && strstr(err, "attributes"));
    CHECK(uefi_vars_set(&uv, &shim, "MokList", 3, junk, 20, err, sizeof err));   /* not a list sequence */
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 0);
    CHECK(uefi_mok_add(&uv, cert1, 10, err, sizeof err) == 0);                  /* not a certificate */
    uefi_vars_close(&uv);
    free(c.p);
    free(m.p);
}

static int v3_refused(Mem *m, const char *want)
{
    char err[400] = "";
    Vmgs *v;
    VmgsIo io = mio(m);
    int ok = vmgs_open(&v, &io, err, sizeof err);
    if (ok) vmgs_close(v);
    if (!ok && want && !strstr(err, want)) printf("  (refused as: %s)\n", err);
    free(m->p);
    return !ok && (!want || strstr(err, want));
}

static void test_v3_hostile(void)
{
    Mem m;
    m = v3_build(0); m.p[20] ^= 1; CHECK(v3_refused(&m, "no valid guest state header"));          /* bad CRC */
    m = v3_build(0); p32(m.p + 24, V3_BLOCKS + 5); v3_rehdr(&m); CHECK(v3_refused(&m, "file table"));
    m = v3_build(0); p32(m.p + 2 * 4096 + 64, V3_BLOCKS - 1); p32(m.p + 2 * 4096 + 68, 9); CHECK(v3_refused(&m, "outside"));
    m = v3_build(0); p64(m.p + 2 * 4096 + 72, 5000); CHECK(v3_refused(&m, "outside"));             /* valid > alloc */
    m = v3_build(0); p32(m.p + 2 * 4096 + 128, 3); CHECK(v3_refused(&m, "overlap"));               /* file 2 on file 1 */
    m = v3_build(0); p32(m.p + 3 * 4096 + 4, 49); CHECK(v3_refused(&m, "damaged"));               /* a variable's length */
    m = v3_build(0); p32(m.p + 3 * 4096 + 4, 0xFFFFFFF0u); CHECK(v3_refused(&m, "damaged"));
    m = v3_build(0); m.p[3 * 4096 + 48 + 18] = 'X'; CHECK(v3_refused(&m, "UTF-16"));             /* the name's NUL gone */
    m = v3_build(0); m.p[3 * 4096 + 48] = 0x00; m.p[3 * 4096 + 49] = 0xD8; CHECK(v3_refused(&m, "UTF-16"));   /* lone surrogate */
    m = v3_build(0); p64(m.p + 2 * 4096 + 72, (uint64_t)VMGS_NVRAM_MAX + 1); p32(m.p + 2 * 4096 + 68, 63);
    CHECK(v3_refused(&m, NULL));
    m = v3_build(0); memset(m.p + m.n - 512, 0, 8); CHECK(v3_refused(&m, "footer"));
    m = v3_build(0); p32(m.p + 2 * 4096 + 68, 0); CHECK(v3_refused(&m, "boot the VM once"));       /* no variables */
    /* a second valid header whose sequence is not one apart */
    m = v3_build(0); v3_header(m.p + 512, 9, 2, 0); CHECK(v3_refused(&m, "not one apart"));
    /* encrypted: refused with what to do, and the query says so */
    char err[400];
    m = v3_build(0); v3_header(m.p, 5, 2, 1);
    VmgsIo io = mio(&m);
    CHECK(vmgs_encrypted(&io, err, sizeof err) == 1);
    CHECK(v3_refused(&m, "vTPM off"));
    m = v3_build(0); p32(m.p + 2 * 4096 + 64 + 44, 1);
    io = mio(&m);
    CHECK(vmgs_encrypted(&io, err, sizeof err) == 1);
    CHECK(v3_refused(&m, "encrypted"));
}

/* ---- version 1 ---- */
#define V1_SECTORS 4096            /* 2 MB of data */
#define V1_PART_FIRST 34
#define V1_SLOT_SECT 1000
static const char *V1_JSON =
    "{\"Version\":1,\"Devices\":{\"AC6B8DC1-3257-4A70-B1B2-A9C9215659AD\":{\"Version\":{\"Major\":8,\"Minor\":0},"
    "\"States\":{\"Nvram\":{\"Vendors\":{"
    "\"" G_GLOBAL "\":{\"Variables\":{\"BootOrder\":{\"Attributes\":7,\"Data\":[1,0]},"
    "\"Lang\":{\"Attributes\":7,\"Data\":[101, 110, 103]}}},"
    "\"" G_SHIM "\":{\"Variables\":{\"MokNew\":{\"Attributes\":3,\"Data\":[1,2]},\"MokAuth\":{\"Attributes\":3,\"Data\":[9]},"
    "\"Odd\\u0041\\\"name\":{\"Attributes\":3,\"Data\":[]}}}"
    "},\"LastUpdateTime\":\"2026-12-29T10:00:00Z\"},\"SecureBootTemplate\":{\"Id\":\"272e7447\"}}},"
    "\"other\":{\"keep\":\"caf\\u00e9 \xc3\xa9 \xf0\x9f\x98\x80\",\"n\":[1.5e3,-2,true,false,null]}}}";
static const char *V1_JSON_NOSHIM =
    "{\"Devices\":{\"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad\":{\"States\":{\"Nvram\":{\"Vendors\":{"
    "\"" G_GLOBAL "\":{\"Variables\":{\"BootOrder\":{\"Attributes\":7,\"Data\":[1,0]}}}}}}}}}";

/* UTF-8 -> UTF-16LE (the test's JSON is well formed) */
static size_t to16(const char *s, uint8_t *o, int nul)
{
    size_t k = 0;
    const unsigned char *u = (const unsigned char *)s;
    while (*u) {
        uint32_t c;
        if (*u < 0x80) c = *u++;
        else if ((*u & 0xE0) == 0xC0) { c = (uint32_t)(*u & 31) << 6 | (u[1] & 63); u += 2; }
        else if ((*u & 0xF0) == 0xE0) { c = (uint32_t)(*u & 15) << 12 | (uint32_t)(u[1] & 63) << 6 | (u[2] & 63); u += 3; }
        else { c = (uint32_t)(*u & 7) << 18 | (uint32_t)(u[1] & 63) << 12 | (uint32_t)(u[2] & 63) << 6 | (u[3] & 63); u += 4; }
        if (c >= 0x10000) { c -= 0x10000; p16(o + k, 0xD800 + (c >> 10)); p16(o + k + 2, 0xDC00 + (c & 0x3FF)); k += 4; }
        else { p16(o + k, c); k += 2; }
    }
    if (nul) { o[k++] = 0; o[k++] = 0; }
    return k;
}

static void v1_header(uint8_t *h, uint32_t seq, uint32_t active, uint64_t valid0, uint64_t valid1)
{
    memset(h, 0, 0x60);
    memcpy(h, "GUESTRTS", 8);
    p32(h + 8, 0x00010000);
    p32(h + 16, seq);
    p32(h + 20, 0x60);
    p32(h + 24, 0x20);
    p32(h + 28, active);
    p64(h + 32, 2); p64(h + 40, V1_SLOT_SECT); p64(h + 48, valid0);
    p64(h + 64, 2 + V1_SLOT_SECT); p64(h + 72, V1_SLOT_SECT); p64(h + 80, valid1);
    p32(h + 12, crc(h, 0x60));
}

static uint64_t PART;   /* the partition's byte offset */
static Mem v1_build(const char *json, size_t json_len16_override)
{
    Mem m = { calloc(1, V1_SECTORS * 512 + 512), V1_SECTORS * 512 + 512, 0, 0 };
    uint8_t *gh = m.p + 512, *ent = m.p + 1024;
    uint64_t last = V1_SECTORS - 34;
    PART = V1_PART_FIRST * 512ull;
    guid("700f0c12-1515-4e4d-8d32-53f685bf44af", ent);
    guid("11111111-2222-3333-4444-555555555555", ent + 16);
    p64(ent + 32, V1_PART_FIRST);
    p64(ent + 40, last);
    memcpy(gh, "EFI PART", 8);
    p32(gh + 8, 0x00010000);
    p32(gh + 12, 92);
    p64(gh + 72, 2);
    p32(gh + 80, 4);
    p32(gh + 84, 128);
    p32(gh + 88, crc(ent, 4 * 128));
    p32(gh + 16, crc(gh, 92));
    size_t n = to16(json, m.p + PART + 2 * 512, 1);
    v1_header(m.p + PART, 3, 0, json_len16_override ? json_len16_override : n, 0);
    footer(&m);
    return m;
}

static char *slot_text(Mem *m, uint64_t *valid)   /* the current slot's UTF-16 as Latin-1-ish ASCII, for strstr */
{
    uint8_t *h0 = m->p + PART, *h1 = m->p + PART + 512;
    uint8_t *h = (int32_t)(g32(h1 + 16) - g32(h0 + 16)) > 0 ? h1 : h0;
    uint32_t a = g32(h + 28);
    uint64_t sec = h[32 + 32 * a] | (uint64_t)h[33 + 32 * a] << 8, n = g32(h + 48 + 32 * a);
    char *s = calloc(1, n / 2 + 1);
    for (uint64_t i = 0; i + 1 < n; i += 2) {
        unsigned c = m->p[PART + sec * 512 + i] | m->p[PART + sec * 512 + i + 1] << 8;
        s[i / 2] = c == 0 ? 0 : c < 0x80 ? (char)c : '~';
        if (!c) break;
    }
    *valid = n;
    return s;
}

static void test_v1(void)
{
    char err[400];
    Mem m = v1_build(V1_JSON, 0);
    VmgsIo io = mio(&m);
    UefiVars uv;
    CHECK(vmgs_encrypted(&io, err, sizeof err) == 0);
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    if (!uv.ops) { printf("  v1 open: %s\n", err); free(m.p); return; }
    CHECK(vmgs_version(uv.impl) == 1 && vmgs_count(uv.impl) == 5);
    CHECK(has_var(&uv, G_SHIM, "OddA\"name", NULL));   /* escapes in a name */
    uint32_t len;
    CHECK(has_var(&uv, G_GLOBAL, "Lang", &len) && len == 3);
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 1);
    int ch;
    CHECK(uefi_vars_commit(&uv, &ch, err, sizeof err) && ch == 1);
    uefi_vars_close(&uv);
    uint64_t valid;
    char *t = slot_text(&m, &valid);
    CHECK(strstr(t, "\"" G_GLOBAL "\":{\"Variables\":{\"BootOrder\":{\"Attributes\":7,\"Data\":[1,0]},"
                    "\"Lang\":{\"Attributes\":7,\"Data\":[101, 110, 103]}}}") != NULL);   /* kept byte for byte */
    CHECK(strstr(t, "\"other\":{\"keep\":\"caf\\u00e9 ~ ~~\",\"n\":[1.5e3,-2,true,false,null]}") != NULL);
    CHECK(strstr(t, "\"LastUpdateTime\":\"2026-12-29T10:00:00Z\"},\"SecureBootTemplate\":{\"Id\":\"272e7447\"}") != NULL);
    CHECK(strstr(t, "MokNew") == NULL && strstr(t, "MokAuth") == NULL && strstr(t, "\"MokList\":{\"Attributes\":3,\"Data\":[") != NULL);
    CHECK(strstr(t, "\"Odd\\u0041\\\"name\":{\"Attributes\":3,\"Data\":[]}") != NULL);
    free(t);
    CHECK(g32(m.p + PART + 512 + 16) == 4 && g32(m.p + PART + 512 + 28) == 1);   /* header 1, slot 1 */
    /* read back through the module */
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    const uint8_t *d;
    uint32_t attr;
    UefiGuid shim;
    guid(G_SHIM, shim.b);
    CHECK(uefi_vars_get(&uv, &shim, "MokList", &attr, &d, &len) && attr == 3 && uefi_siglist_has_x509(d, len, cert1, sizeof cert1) == 1);
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 2);
    CHECK(uefi_mok_add(&uv, cert2, sizeof cert2, err, sizeof err) == 1);
    CHECK(uefi_vars_commit(&uv, &ch, err, sizeof err) && ch == 1);
    CHECK(uefi_vars_get(&uv, &shim, "MokList", &attr, &d, &len) && uefi_siglist_has_x509(d, len, cert2, sizeof cert2) == 1 &&
          uefi_siglist_has_x509(d, len, cert1, sizeof cert1) == 1);
    CHECK(g32(m.p + PART + 16) == 5 && g32(m.p + PART + 28) == 0);
    uefi_vars_close(&uv);
    save("v1-after.vmgs", &m);
    free(m.p);

    /* no shim vendor yet: it is added */
    m = v1_build(V1_JSON_NOSHIM, 0);
    io = mio(&m);
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    CHECK(uefi_mok_add(&uv, cert2, sizeof cert2, err, sizeof err) == 1);
    CHECK(uefi_vars_commit(&uv, &ch, err, sizeof err) && ch == 1);
    CHECK(has_var(&uv, G_SHIM, "MokList", &len) && has_var(&uv, G_GLOBAL, "BootOrder", NULL));
    uefi_vars_close(&uv);
    t = slot_text(&m, &valid);
    CHECK(strstr(t, "\"" G_SHIM "\":{\"Variables\":{\"MokList\"") != NULL);
    free(t);
    free(m.p);

    /* a failed slot write leaves the old state */
    m = v1_build(V1_JSON, 0);
    io = mio(&m);
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    m.fail_at = 2;   /* the slot written, the header fails */
    CHECK(uefi_mok_add(&uv, cert1, sizeof cert1, err, sizeof err) == 1);
    CHECK(!uefi_vars_commit(&uv, &ch, err, sizeof err));
    uefi_vars_close(&uv);
    m.fail_at = 0;
    CHECK(uefi_vars_open_vmgs(&uv, &io, err, sizeof err));
    CHECK(has_var(&uv, G_SHIM, "MokNew", NULL) && !has_var(&uv, G_SHIM, "MokList", NULL));
    uefi_vars_close(&uv);
    free(m.p);
}

static int v1_refused(const char *json, void (*spoil)(Mem *), const char *want)
{
    char err[400] = "";
    Mem m = v1_build(json, 0);
    if (spoil) spoil(&m);
    Vmgs *v;
    VmgsIo io = mio(&m);
    int ok = vmgs_open(&v, &io, err, sizeof err);
    if (ok) vmgs_close(v);
    if (!ok && want && !strstr(err, want)) printf("  (refused as: %s)\n", err);
    free(m.p);
    return !ok && (!want || strstr(err, want));
}
static void sp_gptcrc(Mem *m) { m->p[512 + 20] ^= 1; }
static void sp_entcrc(Mem *m) { m->p[1024 + 40] ^= 1; }
static void sp_hdrcrc(Mem *m) { m->p[PART + 17] ^= 1; }
static void sp_slot(Mem *m) { p64(m->p + PART + 40, 0xFFFFFFFFull); p32(m->p + PART + 12, 0); p32(m->p + PART + 12, crc(m->p + PART, 0x60)); }
static void sp_overlap(Mem *m) { p64(m->p + PART + 64, 500); p32(m->p + PART + 12, 0); p32(m->p + PART + 12, crc(m->p + PART, 0x60)); }
static void sp_surrogate(Mem *m) { p16(m->p + PART + 1024 + 6, 0xDC00); }
static void sp_part(Mem *m) { p64(m->p + 1024 + 40, 1ull << 40); p32(m->p + 512 + 88, crc(m->p + 1024, 512)); p32(m->p + 512 + 16, 0); p32(m->p + 512 + 16, crc(m->p + 512, 92)); }
static void sp_valid(Mem *m) { p64(m->p + PART + 48, V1_SLOT_SECT * 512ull + 2); p32(m->p + PART + 12, 0); p32(m->p + PART + 12, crc(m->p + PART, 0x60)); }

static void test_v1_hostile(void)
{
    CHECK(v1_refused(V1_JSON, sp_gptcrc, "GPT header"));
    CHECK(v1_refused(V1_JSON, sp_entcrc, "GPT entries"));
    CHECK(v1_refused(V1_JSON, sp_hdrcrc, "no valid guest state header"));
    CHECK(v1_refused(V1_JSON, sp_slot, "outside"));
    CHECK(v1_refused(V1_JSON, sp_overlap, "overlap"));
    CHECK(v1_refused(V1_JSON, sp_part, "outside"));
    CHECK(v1_refused(V1_JSON, sp_valid, "outside"));
    CHECK(v1_refused(V1_JSON, sp_surrogate, "UTF-16"));
    /* JSON: trailing text, deep nesting, a byte past 255, no Data, a vendor that is not a GUID, a key twice */
    CHECK(v1_refused("{\"Devices\":{}} x", NULL, "JSON"));
    char deep[400];
    size_t k = 0;
    k += (size_t)snprintf(deep, sizeof deep, "{\"a\":");
    for (int i = 0; i < 80; i++) deep[k++] = '[';
    for (int i = 0; i < 80; i++) deep[k++] = ']';
    deep[k++] = '}';
    deep[k] = 0;
    CHECK(v1_refused(deep, NULL, "JSON"));
    CHECK(v1_refused("{\"Devices\":{\"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad\":{\"States\":{\"Nvram\":{\"Vendors\":{\""
                     G_GLOBAL "\":{\"Variables\":{\"X\":{\"Attributes\":7,\"Data\":[256]}}}}}}}}}", NULL, "Data"));
    CHECK(v1_refused("{\"Devices\":{\"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad\":{\"States\":{\"Nvram\":{\"Vendors\":{\""
                     G_GLOBAL "\":{\"Variables\":{\"X\":{\"Attributes\":7}}}}}}}}}", NULL, "Data"));
    CHECK(v1_refused("{\"Devices\":{\"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad\":{\"States\":{\"Nvram\":{\"Vendors\":{"
                     "\"not-a-guid\":{\"Variables\":{}}}}}}}}", NULL, "GUID"));
    CHECK(v1_refused("{\"Devices\":{\"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad\":{\"States\":{\"Nvram\":{\"Vendors\":{\""
                     G_GLOBAL "\":{\"Variables\":{\"X\":{\"Attributes\":7,\"Data\":[]},\"X\":{\"Attributes\":7,\"Data\":[]}}}}}}}}}",
                     NULL, "twice"));
    CHECK(v1_refused("{\"Devices\":{}}", NULL, "boot the VM once"));
    CHECK(v1_refused("{\"a\":\"\x01\"}", NULL, "JSON"));          /* a raw control character */
    CHECK(v1_refused("{\"a\":01}", NULL, "JSON"));                /* a leading zero */
    CHECK(v1_refused("{\"a\":1,}", NULL, "JSON"));                /* a trailing comma */
    /* not JSON at all: the query counts it as encrypted (fail closed) */
    char err[400];
    Mem m = v1_build(V1_JSON, 0);
    sp_surrogate(&m);
    VmgsIo io = mio(&m);
    CHECK(vmgs_encrypted(&io, err, sizeof err) == 1);
    free(m.p);
}

/* ---- the file by its path (host contract) ---- */
static void test_file(const char *dir)
{
    char path[512], bak[600], err[400];
    snprintf(path, sizeof path, "%s/g.vmgs", dir);
    snprintf(bak, sizeof bak, "%s.before-mok", path);
    remove(path);
    remove(bak);
    Mem m = v3_build(1);
    FILE *f = wopen(path);
    fwrite(m.p, 1, m.n, f);
    fclose(f);
    CHECK(uefi_vmgs_file_encrypted(path, err, sizeof err) == 0);
    CHECK(uefi_vmgs_mok_file(path, cert1, sizeof cert1, err, sizeof err) == 1);
    f = fopen(bak, "rb");
    CHECK(f != NULL);
    if (f) {
        uint8_t *b = malloc(m.n);
        CHECK(fread(b, 1, m.n, f) == m.n && !memcmp(b, m.p, m.n));   /* the original */
        free(b);
        fclose(f);
    }
    CHECK(uefi_vmgs_mok_file(path, cert1, sizeof cert1, err, sizeof err) == 2);
    CHECK(uefi_vmgs_mok_file(path, cert2, sizeof cert2, err, sizeof err) == 1);
    f = fopen(bak, "rb");   /* still the first original */
    if (f) {
        uint8_t *b = malloc(m.n);
        CHECK(fread(b, 1, m.n, f) == m.n && !memcmp(b, m.p, m.n));
        free(b);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/absent.vmgs", dir);
    CHECK(uefi_vmgs_mok_file(path, cert1, sizeof cert1, err, sizeof err) == 0);
    free(m.p);
}

int main(int argc, char **argv)
{
    make_certs();
    g_out = argc > 1 ? argv[1] : NULL;
    test_v3();
    test_v3_hostile();
    test_v1();
    test_v1_hostile();
    if (argc > 1) test_file(argv[1]);
    if (fails) { printf("FAIL: vmgs: %d of %d checks failed\n", fails, checks); return 1; }
    printf("PASS: vmgs: %d checks (v1 and v3: MokList added and read back, idempotent, a second certificate, "
           "the rest kept, a failed write, encryption, hostile files%s)\n", checks, argc > 1 ? ", the file by its path" : "");
    return 0;
}
