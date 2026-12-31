/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ova_export.c - see ova_export.h. */
#include "disk/ova_export.h"
#include <time.h>
#include "core/base.h"
#include "core/vslop_config.h"
#include "disk/disk_copy.h"
#include "disk/disk_snap.h"
#include "disk/vmdk_write.h"

#define OX_BUF    (1u << 20)   /* bytes gathered before a write */
#define OX_CHUNK  (1u << 20)   /* bytes of disk read at once (16 grains) */
#define OX_HEX    64           /* a SHA-256 in hex */

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int ox_fail(char *err, size_t errn, const char *fmt, ...);
static int ox_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}
static int ox_sep(char c) { return c == '/' || (cfg_win_paths && c == '\\'); }
static int ox_ends(const char *s, const char *e)
{
    size_t n = strlen(s), m = strlen(e);
    if (n <= m) return 0;
    for (size_t i = 0; i < m; i++) if ((s[n - m + i] | 0x20) != (e[i] | 0x20)) return 0;
    return 1;
}

/* ------------------------------------------------------------ the output */
typedef struct {
    HostFile h;
    uint64_t off;          /* where the buffer goes */
    uint8_t *buf;
    size_t nb;
    DsSha256 sha;          /* of the member being written */
    uint64_t member;       /* its bytes so far */
} OxOut;
static int ox_flush(OxOut *o)
{
    if (o->nb && !host_pwrite(o->h, o->off, o->buf, (uint32_t)o->nb)) return 0;
    o->off += o->nb;
    o->nb = 0;
    return 1;
}
static uint64_t ox_pos(const OxOut *o) { return o->off + o->nb; }
static int ox_raw(OxOut *o, const void *p, size_t n)   /* archive bytes: headers, padding */
{
    const uint8_t *s = (const uint8_t *)p;
    while (n) {
        size_t k = OX_BUF - o->nb < n ? OX_BUF - o->nb : n;
        if (s) memcpy(o->buf + o->nb, s, k); else memset(o->buf + o->nb, 0, k);
        o->nb += k;
        n -= k;
        if (s) s += k;
        if (o->nb == OX_BUF && !ox_flush(o)) return 0;
    }
    return 1;
}
static int ox_data(void *ctx, const void *p, size_t n)   /* a member's bytes: hashed (VmdkOut) */
{
    OxOut *o = (OxOut *)ctx;
    dsnap_sha256_update(&o->sha, p, n);
    o->member += n;
    return ox_raw(o, p, n);
}
static int ox_pad(OxOut *o) { return ox_raw(o, NULL, (size_t)((512 - ox_pos(o) % 512) % 512)); }
/* a ustar header: a plain file, size in octal (base-256 from 8 GB, as GNU tar) */
static void ox_tar_header(uint8_t h[512], const char *name, uint64_t size, uint64_t mtime)
{
    memset(h, 0, 512);
    snprintf((char *)h, 100, "%s", name);
    memcpy(h + 100, "0000644", 7);
    memcpy(h + 108, "0000000", 7);
    memcpy(h + 116, "0000000", 7);
    if (size < (1ull << 33)) {
        char t[16];
        snprintf(t, sizeof t, "%011llo", (unsigned long long)size);
        memcpy(h + 124, t, 11);
    } else {
        h[124] = 0x80;
        for (int i = 0; i < 8; i++) h[135 - i] = (uint8_t)(size >> (8 * i));
    }
    char t[16];
    snprintf(t, sizeof t, "%011llo", (unsigned long long)(mtime & 077777777777ull));
    memcpy(h + 136, t, 11);
    h[156] = '0';
    memcpy(h + 257, "ustar\0" "00", 8);
    memcpy(h + 265, "root", 4);
    memcpy(h + 297, "root", 4);
    memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++) sum += h[i];
    snprintf(t, sizeof t, "%06o", sum & 0777777u);
    memcpy(h + 148, t, 7);   /* six digits, NUL, the space stays */
}
static void ox_hex(const uint8_t d[32], char out[OX_HEX + 1])
{
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

/* ------------------------------------------------------------ progress */
typedef struct { uint64_t done, total; int pct; int quiet; const char *name; } OxProg;
static void ox_amount(uint64_t v, int gb, char *out, size_t n)
{
    if (gb) snprintf(out, n, "%.1f GB", (double)v / 1073741824.0);
    else snprintf(out, n, "%llu MB", (unsigned long long)(v >> 20));
}
static void ox_progress(OxProg *pg, uint64_t n)
{
    pg->done += n;
    int pct = pg->total ? (int)(pg->done * 100 / pg->total) : 100;
    if (pct > 100) pct = 100;
    if (pg->quiet || pct == pg->pct) return;
    pg->pct = pct;
    char a[32], b[32];
    int gb = pg->total >= (1ull << 30);
    ox_amount(pg->done, gb, a, sizeof a);
    ox_amount(pg->total, gb, b, sizeof b);
    printf("exporting %s: %s of %s (%d%%)\n", pg->name, a, b, pct);   /* name: ovx_stem()'s characters only */
    fflush(stdout);
}

/* ------------------------------------------------------------ one disk */
static int ox_disk(OxOut *o, const OvaExport *x, int i, uint32_t cid, OxProg *pg, uint8_t *chunk, char hex[OX_HEX + 1],
                   uint64_t mtime, char *err, size_t errn)
{
    const OvfDisk *d = &x->vm.disk[i];
    DcSrc *s = dcopy_src_open(x->src_dir, x->src[i], err, errn);
    if (!s) return 0;
    int ok = 1;
    uint64_t size = dcopy_src_size(s);
    if (size != d->capacity) ok = ox_fail(err, errn, "%s changed its size while it was exported", x->src[i]);
    if (ok && !ox_flush(o)) ok = ox_fail(err, errn, "cannot write the appliance");
    uint64_t hdr_at = ox_pos(o);
    ok = ok && ox_raw(o, NULL, 512);   /* the header, written when the size is known */
    dsnap_sha256_init(&o->sha);
    o->member = 0;
    VmdkW *w = ok ? vmdkw_open(size, d->href, !strcmp(d->bus, "ide"), cid, ox_data, o, err, errn) : NULL;
    if (ok && !w) ok = 0;
    pg->name = d->href;
    for (uint64_t off = 0; ok && off < size; ) {
        uint32_t n = size - off < OX_CHUNK ? (uint32_t)(size - off) : OX_CHUNK;
        int got = dcopy_src_read(s, off, chunk, n, err, errn);
        if (!got) { ok = 0; break; }
        uint32_t whole = (n + VMDK_GRAIN - 1) / VMDK_GRAIN * VMDK_GRAIN;
        if (got != 2 && whole > n) memset(chunk + n, 0, whole - n);   /* the last grain past the disk's end */
        for (uint32_t g = 0; ok && g < whole; g += VMDK_GRAIN) ok = vmdkw_grain(w, got == 2 ? NULL : chunk + g, err, errn);
        off += n;
        ox_progress(pg, n);
    }
    if (w) {
        if (ok) ok = vmdkw_close(w, err, errn);
        else vmdkw_free(w);
    }
    dcopy_src_close(s);
    if (!ok) return 0;
    uint8_t dig[32], h[512];
    dsnap_sha256_final(&o->sha, dig);
    ox_hex(dig, hex);
    ox_tar_header(h, d->href, o->member, mtime);
    if (!ox_pad(o) || !ox_flush(o) || !host_pwrite(o->h, hdr_at, h, 512)) return ox_fail(err, errn, "cannot write the appliance");
    return 1;
}

/* ------------------------------------------------------------ the export */
/* the temporary file's path: ".NAME.part" beside out (malloc'ed) */
static char *ox_tmp_path(const char *out)
{
    const char *b = out;
    for (const char *p = out; *p; p++) if (ox_sep(*p)) b = p + 1;
    size_t dl = (size_t)(b - out), n = strlen(out) + 8;
    char *t = (char *)malloc(n);
    if (t) snprintf(t, n, "%.*s.%s.part", (int)dl, out, b);
    return t;
}
/* the descriptor's disk names and sizes; the disks checked */
static int ox_plan(OvaExport *x, const char *stem, char *err, size_t errn)
{
    OvfVm *vm = &x->vm;
    if (vm->ndisk > OVF_DISKS) return ox_fail(err, errn, "more than %d drives", OVF_DISKS);
    int nd = 0;
    for (int i = 0; i < vm->ndisk; i++) {
        OvfDisk *d = &vm->disk[i];
        if (d->cdrom) { d->href[0] = 0; d->capacity = 0; continue; }
        if (!x->src[i]) return ox_fail(err, errn, "disk %d has no file", i + 1);
        if (dsnap_same_path(x->src[i], x->out)) return ox_fail(err, errn, "the appliance would overwrite the VM's disk %s", x->src[i]);
        DcSrc *s = dcopy_src_open(x->src_dir, x->src[i], err, errn);
        if (!s) return 0;
        uint64_t size = dcopy_src_size(s);
        int same = dsnap_same_path(dcopy_src_image(s), x->out);
        dcopy_src_close(s);
        if (same) return ox_fail(err, errn, "the appliance would overwrite the VM's disk %s", x->src[i]);
        if (!size) return ox_fail(err, errn, "%s is empty", x->src[i]);
        if (size > VMDK_MAX_BYTES) return ox_fail(err, errn, "%s is larger than 16 TB", x->src[i]);
        snprintf(d->href, sizeof d->href, "%s-disk%d.vmdk", stem, ++nd);
        d->capacity = size;
        d->fmt = OVF_FMT_VMDK;
        d->stream = 1;
    }
    return 1;
}

/* the manifest's text: a SHA256 line for the descriptor and each disk */
static size_t ox_manifest(const OvaExport *x, const char *ovfname, char hex[][OX_HEX + 1], char *out, size_t n)
{
    size_t at = 0;
    for (int i = -1; i < x->vm.ndisk; i++) {
        if (i >= 0 && !x->vm.disk[i].href[0]) continue;
        int w = snprintf(out + at, n - at, "SHA256(%s)= %s\n", i < 0 ? ovfname : x->vm.disk[i].href, hex[i < 0 ? OVF_DISKS : i]);
        if (w < 0 || (size_t)w >= n - at) return 0;
        at += (size_t)w;
    }
    return at;
}

int ova_export(OvaExport *x, char *err, size_t errn)
{
    if (!dsnap_host || !dsnap_host->rename_dir || !dsnap_host->remove) return ox_fail(err, errn, "exporting is not built in");
    if (!ox_ends(x->out, ".ova")) return ox_fail(err, errn, "the appliance's name must end in .ova");
    if (host_path_exists(x->out) && !x->force) return ox_fail(err, errn, "%s exists already (--force replaces it)", x->out);
    char stem[OVX_STEM + 1], ovfname[OVX_STEM + 8], mfname[OVX_STEM + 8];
    ovx_stem(x->out, stem, sizeof stem);
    snprintf(ovfname, sizeof ovfname, "%s.ovf", stem);
    snprintf(mfname, sizeof mfname, "%s.mf", stem);
    if (!ox_plan(x, stem, err, errn)) return 0;
    static char hex[OVF_DISKS + 1][OX_HEX + 1];   /* the disks', then the descriptor's */
    for (int i = 0; i <= OVF_DISKS; i++) { memset(hex[i], '0', OX_HEX); hex[i][OX_HEX] = 0; }
    char *desc = (char *)malloc(OVX_DESC_MAX), *mf = (char *)malloc(OVX_DESC_MAX), *tmp = ox_tmp_path(x->out);
    uint8_t *chunk = (uint8_t *)malloc(OX_CHUNK);
    OxOut o;
    memset(&o, 0, sizeof o);
    o.buf = (uint8_t *)malloc(OX_BUF);
    int ok = 1, have_h = 0, made = 0, ro = 0;
    size_t nd = 0, nmf = 0;
    if (!desc || !mf || !tmp || !chunk || !o.buf) ok = ox_fail(err, errn, "out of memory");
    if (ok && !(nd = ovx_descriptor(&x->vm, desc, OVX_DESC_MAX))) ok = ox_fail(err, errn, "the descriptor is too long");
    if (ok && !(nmf = ox_manifest(x, ovfname, hex, mf, OVX_DESC_MAX))) ok = ox_fail(err, errn, "the manifest is too long");
    uint64_t mtime = (uint64_t)time(NULL), mf_at = 0, total = 0;
    for (int i = 0; i < x->vm.ndisk; i++) total += x->vm.disk[i].capacity;
    /* the temporary file: made new (no link followed), then written in place */
    if (ok && !host_save_file(tmp, "", 0)) ok = ox_fail(err, errn, "cannot create %s", tmp);
    made = ok;
    if (ok && !(have_h = host_open(&o.h, tmp, 1, &ro))) ok = ox_fail(err, errn, "cannot open %s%s", tmp, host_open_why(ro));
    if (ok && ro) ok = ox_fail(err, errn, "cannot write %s", tmp);
    uint8_t h[512];
    if (ok) {   /* 1: the descriptor */
        DsSha256 sh;
        uint8_t dig[32];
        dsnap_sha256_init(&sh);
        dsnap_sha256_update(&sh, desc, nd);
        dsnap_sha256_final(&sh, dig);
        ox_hex(dig, hex[OVF_DISKS]);
        ox_tar_header(h, ovfname, nd, mtime);
        ok = ox_raw(&o, h, 512) && ox_raw(&o, desc, nd) && ox_pad(&o);
        if (!ok) ox_fail(err, errn, "cannot write %s%s", tmp, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    }
    if (ok) {   /* 2: the manifest's place */
        ox_tar_header(h, mfname, nmf, mtime);
        ok = ox_raw(&o, h, 512);
        mf_at = ox_pos(&o);
        ok = ok && ox_raw(&o, NULL, nmf) && ox_pad(&o);
        if (!ok) ox_fail(err, errn, "cannot write %s%s", tmp, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    }
    /* 3: the disks */
    OxProg pg = { 0, total, -1, x->quiet, "" };
    for (int i = 0; ok && i < x->vm.ndisk; i++) {
        if (!x->vm.disk[i].href[0]) continue;
        ok = ox_disk(&o, x, i, x->cid_seed + (uint32_t)i * 0x9E3779B9u, &pg, chunk, hex[i], mtime, err, errn);
        if (!ok && host_io_error() == HOST_IO_FULL) ox_fail(err, errn, "cannot write %s: the drive is full", tmp);
    }
    /* 4: the archive's end, the manifest */
    if (ok && (!ox_raw(&o, NULL, 1024) || !ox_flush(&o))) ok = ox_fail(err, errn, "cannot write %s%s", tmp, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    if (ok && ox_manifest(x, ovfname, hex, mf, OVX_DESC_MAX) != nmf) ok = ox_fail(err, errn, "the manifest changed its length");
    if (ok && !host_pwrite(o.h, mf_at, mf, (uint32_t)nmf)) ok = ox_fail(err, errn, "cannot write %s", tmp);
    if (ok && !host_flush(o.h)) ok = ox_fail(err, errn, "cannot write %s to the drive%s", tmp, host_io_error() == HOST_IO_FULL ? ": it is full" : "");
    if (have_h) host_close(o.h);
    /* 5: under its name */
    if (ok && host_path_exists(x->out)) {
        if (!x->force) ok = ox_fail(err, errn, "%s appeared while the appliance was written; it is kept", x->out);
        else if (!dsnap_host->remove(x->out)) ok = ox_fail(err, errn, "cannot replace %s", x->out);
    }
    if (ok && !dsnap_host->rename_dir(tmp, x->out)) ok = ox_fail(err, errn, "cannot rename %s to %s", tmp, x->out);
    if (!ok && made && host_path_exists(tmp) && !dsnap_host->remove(tmp)) {   /* said in err: the caller filters it for the terminal */
        size_t l = strlen(err);
        if (l < errn) snprintf(err + l, errn - l, " (and %s is left: delete it)", tmp);
    }
    free(desc); free(mf); free(tmp); free(chunk); free(o.buf);
    return ok;
}
