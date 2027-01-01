/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ova.c - see ova.h. */
#include "disk/ova.h"
#include "core/base.h"
#include "disk/disk_copy.h"
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "core/vslop_config.h"
#include "disk/img_read.h"
#include "disk/inflate.h"

#define OVA_CHUNK     (1u << 20)
#define OVA_PAX_MAX   (64u << 10)
#define OVA_CHUNKS    4096          /* pieces of one chunked file */
#define OVA_OUTSIDE   "%s beside the descriptor leads out of its folder (a link): refused"

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int ova_fail(char *err, size_t errn, const char *fmt, ...);
static int ova_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}

/* ------------------------------------------------------------ SHA-1, SHA-512
 * (SHA-256 is disk_snap.h's). FIPS 180-4. */
typedef struct { uint32_t h[5]; uint64_t len; uint8_t buf[64]; size_t n; } OvaSha1;
static uint32_t rol32(uint32_t x, int k) { return x << k | x >> (32 - k); }
static void sha1_block(OvaSha1 *c, const uint8_t *p)
{
    uint32_t w[80], a = c->h[0], b = c->h[1], d = c->h[3], e = c->h[4], cc = c->h[2];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & cc) | (~b & d); k = 0x5A827999u; }
        else if (i < 40) { f = b ^ cc ^ d; k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDCu; }
        else { f = b ^ cc ^ d; k = 0xCA62C1D6u; }
        uint32_t t = rol32(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol32(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}
static void sha1_init(OvaSha1 *c)
{
    static const uint32_t iv[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    memset(c, 0, sizeof *c);
    memcpy(c->h, iv, sizeof iv);
}
static void sha1_update(OvaSha1 *c, const uint8_t *p, size_t n)
{
    c->len += n;
    while (n) {
        size_t k = 64 - c->n < n ? 64 - c->n : n;
        memcpy(c->buf + c->n, p, k);
        c->n += k; p += k; n -= k;
        if (c->n == 64) { sha1_block(c, c->buf); c->n = 0; }
    }
}
static void sha1_final(OvaSha1 *c, uint8_t out[20])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80, z = 0, lb[8];
    sha1_update(c, &pad, 1);
    while (c->n != 56) sha1_update(c, &z, 1);
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha1_update(c, lb, 8);
    for (int i = 0; i < 5; i++) for (int k = 0; k < 4; k++) out[4 * i + k] = (uint8_t)(c->h[i] >> (24 - 8 * k));
}

typedef struct { uint64_t h[8]; uint64_t len; uint8_t buf[128]; size_t n; } OvaSha512;
static const uint64_t sha512_k[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull, 0x3956c25bf348b538ull,
    0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull, 0xd807aa98a3030242ull, 0x12835b0145706fbeull,
    0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull, 0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull,
    0xc19bf174cf692694ull, 0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull, 0x983e5152ee66dfabull,
    0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull, 0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull,
    0x06ca6351e003826full, 0x142929670a0e6e70ull, 0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull,
    0x53380d139d95b3dfull, 0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull, 0xd192e819d6ef5218ull,
    0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull, 0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull,
    0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull, 0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull,
    0x682e6ff3d6b2b8a3ull, 0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull, 0xca273eceea26619cull,
    0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull, 0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull,
    0x113f9804bef90daeull, 0x1b710b35131c471bull, 0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull,
    0x431d67c49c100d4cull, 0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull };
static uint64_t ror64(uint64_t x, int k) { return x >> k | x << (64 - k); }
static void sha512_block(OvaSha512 *c, const uint8_t *p)
{
    uint64_t w[80], v[8];
    for (int i = 0; i < 16; i++) { w[i] = 0; for (int k = 0; k < 8; k++) w[i] = w[i] << 8 | p[8 * i + k]; }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(v, c->h, sizeof v);
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = ror64(v[4], 14) ^ ror64(v[4], 18) ^ ror64(v[4], 41), ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
        uint64_t t1 = v[7] + S1 + ch + sha512_k[i] + w[i];
        uint64_t S0 = ror64(v[0], 28) ^ ror64(v[0], 34) ^ ror64(v[0], 39), mj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        memmove(v + 1, v, 7 * sizeof v[0]);
        v[4] += t1;
        v[0] = t1 + S0 + mj;
    }
    for (int i = 0; i < 8; i++) c->h[i] += v[i];
}
static void sha512_init(OvaSha512 *c)
{
    static const uint64_t iv[8] = { 0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
                                    0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull };
    memset(c, 0, sizeof *c);
    memcpy(c->h, iv, sizeof iv);
}
static void sha512_update(OvaSha512 *c, const uint8_t *p, size_t n)
{
    c->len += n;
    while (n) {
        size_t k = 128 - c->n < n ? 128 - c->n : n;
        memcpy(c->buf + c->n, p, k);
        c->n += k; p += k; n -= k;
        if (c->n == 128) { sha512_block(c, c->buf); c->n = 0; }
    }
}
static void sha512_final(OvaSha512 *c, uint8_t out[64])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80, z = 0, lb[16];
    sha512_update(c, &pad, 1);
    while (c->n != 112) sha512_update(c, &z, 1);
    memset(lb, 0, 8);
    for (int i = 0; i < 8; i++) lb[8 + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha512_update(c, lb, 16);
    for (int i = 0; i < 8; i++) for (int k = 0; k < 8; k++) out[8 * i + k] = (uint8_t)(c->h[i] >> (56 - 8 * k));
}

typedef struct { int alg; OvaSha1 s1; DsSha256 s256; OvaSha512 s512; } OvaHash;
static const char *const ova_alg_name[] = { "", "SHA1", "SHA256", "SHA512" };
static const int ova_alg_len[] = { 0, 20, 32, 64 };
static void hash_init(OvaHash *h, int alg)
{
    h->alg = alg;
    if (alg == OVA_SHA1) sha1_init(&h->s1);
    else if (alg == OVA_SHA256) dsnap_sha256_init(&h->s256);
    else sha512_init(&h->s512);
}
static void hash_update(OvaHash *h, const uint8_t *p, size_t n)
{
    if (h->alg == OVA_SHA1) sha1_update(&h->s1, p, n);
    else if (h->alg == OVA_SHA256) dsnap_sha256_update(&h->s256, p, n);
    else sha512_update(&h->s512, p, n);
}
static void hash_final(OvaHash *h, uint8_t out[64])
{
    if (h->alg == OVA_SHA1) sha1_final(&h->s1, out);
    else if (h->alg == OVA_SHA256) dsnap_sha256_final(&h->s256, out);
    else sha512_final(&h->s512, out);
}

/* ------------------------------------------------------------ the manifest */
static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
int ova_mf_parse(const char *b, size_t n, OvaDigest *d, int max, int *nd, char *err, size_t errn)
{
    *nd = 0;
    if (n > OVA_MF_MAX) return ova_fail(err, errn, "the manifest is larger than %u KB", OVA_MF_MAX >> 10);
    size_t at = 0;
    int line = 0;
    while (at < n) {
        size_t e = at;
        while (e < n && b[e] != '\n') e++;
        size_t len = e - at;
        const char *l = b + at;
        at = e + 1;
        line++;
        while (len && (l[len - 1] == '\r' || l[len - 1] == ' ' || l[len - 1] == '\t')) len--;
        if (!len) continue;
        char t[OVF_HREF + 200];
        if (len >= sizeof t) return ova_fail(err, errn, "manifest line %d is too long", line);
        memcpy(t, l, len);
        t[len] = 0;
        if (memchr(t, 0, len)) return ova_fail(err, errn, "manifest line %d holds a NUL byte", line);
        char *open = strchr(t, '('), *close = strrchr(t, ')');
        if (!open || !close || close < open) return ova_fail(err, errn, "manifest line %d is not \"ALGORITHM(file)= digest\"", line);
        char *alg_end = open;
        while (alg_end > t && alg_end[-1] == ' ') alg_end--;
        *alg_end = 0;
        int alg = !strcmp(t, "SHA1") ? OVA_SHA1 : !strcmp(t, "SHA256") ? OVA_SHA256 : !strcmp(t, "SHA512") ? OVA_SHA512 : 0;
        if (!alg) return ova_fail(err, errn, "the manifest uses %.20s digests, which vslop cannot check (SHA1, SHA256 and SHA512 only): refused", t);
        *close = 0;
        const char *name = open + 1, *v = close + 1;
        while (*v == ' ') v++;
        if (*v++ != '=') return ova_fail(err, errn, "manifest line %d is not \"ALGORITHM(file)= digest\"", line);
        while (*v == ' ') v++;
        if (!ovf_plain_name(name)) return ova_fail(err, errn, "manifest line %d names \"%.80s\", not a plain file name", line, name);
        if ((int)strlen(v) != 2 * ova_alg_len[alg]) return ova_fail(err, errn, "manifest line %d: a %s digest has %d hex digits", line, ova_alg_name[alg], 2 * ova_alg_len[alg]);
        if (*nd >= max) return ova_fail(err, errn, "the manifest lists more than %d files", max);
        for (int i = 0; i < *nd; i++) if (!strcmp(d[i].name, name)) return ova_fail(err, errn, "the manifest lists %.80s twice", name);
        OvaDigest *o = &d[*nd];
        memset(o, 0, sizeof *o);
        snprintf(o->name, sizeof o->name, "%s", name);
        o->alg = alg;
        for (int i = 0; i < ova_alg_len[alg]; i++) {
            int hi = hexval(v[2 * i]), lo = hexval(v[2 * i + 1]);
            if (hi < 0 || lo < 0) return ova_fail(err, errn, "manifest line %d: the digest is not hex", line);
            o->dig[i] = (uint8_t)(hi << 4 | lo);
        }
        (*nd)++;
    }
    return 1;
}

/* ------------------------------------------------------------ the package */
typedef struct { char name[OVF_HREF]; uint64_t off, size; HostFile h; int open, verified; } OvaEntry;
typedef struct {
    int tar;
    HostFile h; int have_h;      /* the .ova */
    uint64_t size;
    char *dir;                   /* the .ovf's folder (malloc'ed) */
    OvaEntry e[OVA_ENTRIES]; int n;
    char ovf[OVF_HREF];          /* the descriptor's name */
    OvaDigest mf[OVA_ENTRIES]; int nmf, have_mf;
    char cert[OVF_HREF];
    char outside[OVF_HREF];      /* .ovf: a file beside it that leads out of its folder (refused) */
} OvaPkg;

static void pkg_close(OvaPkg *p)
{
    if (!p) return;
    for (int i = 0; i < p->n; i++) if (p->e[i].open) host_close(p->e[i].h);
    if (p->have_h) host_close(p->h);
    free(p->dir);
    free(p);
}
static int ends_with(const char *s, const char *e)
{
    size_t n = strlen(s), m = strlen(e);
    if (n <= m) return 0;
    for (size_t i = 0; i < m; i++) if ((s[n - m + i] | 0x20) != (e[i] | 0x20)) return 0;
    return 1;
}
static OvaEntry *pkg_find(OvaPkg *p, const char *name);
/* a tar header's number: octal, or GNU's base-256 */
static int tar_num(const uint8_t *f, int n, uint64_t *out)
{
    uint64_t v = 0;
    if (f[0] & 0x80) {
        if (f[0] != 0x80) return 0;   /* negative, or too large */
        for (int i = 1; i < n; i++) { if (v >> 55) return 0; v = v << 8 | f[i]; }
        *out = v;
        return 1;
    }
    int i = 0, digits = 0;
    while (i < n && (f[i] == ' ' || f[i] == 0) && !digits) { if (!f[i] && i) break; i++; }
    for (; i < n && f[i] >= '0' && f[i] <= '7'; i++, digits++) { if (v >> 60) return 0; v = v << 3 | (uint64_t)(f[i] - '0'); }
    for (; i < n; i++) if (f[i] != ' ' && f[i]) return 0;
    *out = v;
    return 1;
}
/* "N key=value\n" records: path and size for the next member */
static int tar_pax(const char *b, size_t n, char *path, size_t pathn, uint64_t *size, int *have_size, char *err, size_t errn)
{
    size_t at = 0;
    while (at < n) {
        size_t len = 0, k = at;
        while (k < n && b[k] >= '0' && b[k] <= '9' && k - at < 8) len = len * 10 + (size_t)(b[k++] - '0');
        if (k >= n || b[k] != ' ' || len < 5 || len > n - at || b[at + len - 1] != '\n') return ova_fail(err, errn, "a bad pax header in the .ova");
        const char *kv = b + k + 1, *eq = memchr(kv, '=', (size_t)(b + at + len - 1 - kv));
        if (!eq) return ova_fail(err, errn, "a bad pax header in the .ova");
        size_t vl = (size_t)(b + at + len - 1 - (eq + 1));
        if (eq - kv == 4 && !memcmp(kv, "path", 4)) {
            if (vl >= pathn || memchr(eq + 1, 0, vl)) return ova_fail(err, errn, "a member name in the .ova is too long");
            memcpy(path, eq + 1, vl);
            path[vl] = 0;
        } else if (eq - kv == 4 && !memcmp(kv, "size", 4)) {
            uint64_t v = 0;
            if (!vl || vl > 19) return ova_fail(err, errn, "a bad pax size in the .ova");
            for (size_t i = 0; i < vl; i++) { char c = eq[1 + i]; if (c < '0' || c > '9') return ova_fail(err, errn, "a bad pax size in the .ova"); v = v * 10 + (uint64_t)(c - '0'); }
            *size = v;
            *have_size = 1;
        } else if (eq - kv == 8 && !memcmp(kv, "linkpath", 8)) {
            return ova_fail(err, errn, "the .ova holds a link: refused");
        }
        at += len;
    }
    return 1;
}
static int tar_index(OvaPkg *p, char *err, size_t errn)
{
    uint64_t off = 0;
    char longname[OVF_HREF + 64] = "";
    uint64_t pax_size = 0;
    int have_pax_size = 0, ended = 0;
    while (off + 512 <= p->size) {
        uint8_t h[512];
        if (!host_pread(p->h, off, h, 512)) return ova_fail(err, errn, "cannot read the .ova at %llu", (unsigned long long)off);
        int zero = 1;
        for (int i = 0; i < 512 && zero; i++) zero = !h[i];
        if (zero) { ended = 1; break; }
        uint64_t sum = 0, want;
        for (int i = 0; i < 512; i++) sum += i >= 148 && i < 156 ? ' ' : h[i];
        if (!tar_num(h + 148, 8, &want) || want != sum) return ova_fail(err, errn, "the .ova is not a tar file, or is damaged (a header's checksum at %llu)", (unsigned long long)off);
        uint64_t size;
        if (!tar_num(h + 124, 12, &size)) return ova_fail(err, errn, "a bad size in the .ova at %llu", (unsigned long long)off);
        if (have_pax_size) size = pax_size;
        uint64_t data = off + 512, next = size > p->size ? 0 : data + (size + 511) / 512 * 512;
        if (!next || next > p->size + 511 || data + size > p->size) return ova_fail(err, errn, "the .ova is cut short (a member ends past its end)");
        char type = (char)h[156];
        if (type == 'x' || type == 'g' || type == 'L') {
            if (size > OVA_PAX_MAX) return ova_fail(err, errn, "a tar extension header in the .ova is too large");
            char *b = (char *)malloc((size_t)size + 1);
            if (!b) return ova_fail(err, errn, "out of memory");
            int ok = !size || host_pread(p->h, data, b, (uint32_t)size);
            if (!ok) ova_fail(err, errn, "cannot read the .ova");
            else if (type == 'x') ok = tar_pax(b, (size_t)size, longname, sizeof longname, &pax_size, &have_pax_size, err, errn);
            else if (type == 'L') {
                size_t l = strnlen(b, (size_t)size);
                if (l >= sizeof longname) ok = ova_fail(err, errn, "a member name in the .ova is too long");
                else { memcpy(longname, b, l); longname[l] = 0; }
            }
            free(b);
            if (!ok) return 0;
            off = next;
            continue;
        }
        char name[OVF_HREF + 200];
        if (longname[0]) snprintf(name, sizeof name, "%s", longname);
        else {
            char nm[101], pre[156];
            memcpy(nm, h, 100); nm[100] = 0;
            memcpy(pre, h + 345, 155); pre[155] = 0;
            /* POSIX ustar's prefix; GNU's "ustar  " header keeps times there */
            if (!memcmp(h + 257, "ustar\0", 6) && pre[0]) snprintf(name, sizeof name, "%s/%s", pre, nm);
            else snprintf(name, sizeof name, "%s", nm);
        }
        longname[0] = 0;
        have_pax_size = 0;
        const char *nm = name;
        while (nm[0] == '.' && nm[1] == '/') nm += 2;
        if (type != '0' && type != 0) {
            return ova_fail(err, errn, "the .ova member \"%.80s\" is %s: only plain files are read, refused", nm,
                            type == '1' ? "a hard link" : type == '2' ? "a symbolic link" : type == '5' ? "a folder" : "not a plain file");
        }
        if (!ovf_plain_name(nm)) return ova_fail(err, errn, "the .ova member \"%.80s\" has a folder, \"..\" or an absolute path in its name: refused", nm);
        if (pkg_find(p, nm)) return ova_fail(err, errn, "the .ova holds two members named %.80s: refused", nm);
        if (p->n >= OVA_ENTRIES) return ova_fail(err, errn, "the .ova holds more than %d files", OVA_ENTRIES);
        OvaEntry *e = &p->e[p->n++];
        memset(e, 0, sizeof *e);
        snprintf(e->name, sizeof e->name, "%.*s", OVF_HREF - 1, nm);   /* ovf_plain_name(): shorter */
        e->off = data;
        e->size = size;
        off = next;
    }
    (void)ended;
    if (longname[0] || have_pax_size) return ova_fail(err, errn, "the .ova ends after an extension header");
    return 1;
}
/* the entry for name: in the tar, or (an .ovf) the file of that name beside it, opened once */
static OvaEntry *pkg_find(OvaPkg *p, const char *name)
{
    for (int i = 0; i < p->n; i++) if (!strcmp(p->e[i].name, name)) return &p->e[i];
    if (p->tar || !ovf_plain_name(name) || p->n >= OVA_ENTRIES) return NULL;
    char *path = dsnap_resolve(p->dir, name);
    if (path && strcmp(name, p->ovf) && host_path_exists(path) && !dsnap_path_inside(p->dir, name)) {   /* a link out of the folder (the descriptor is the user's) */
        snprintf(p->outside, sizeof p->outside, "%s", name);
        free(path);
        return NULL;
    }
    int ro = 0;
    OvaEntry *e = &p->e[p->n];
    memset(e, 0, sizeof *e);
    int ok = path && host_open(&e->h, path, 0, &ro);
    free(path);
    if (!ok) return NULL;
    e->open = 1;
    e->size = host_size(e->h);
    snprintf(e->name, sizeof e->name, "%s", name);
    p->n++;
    return e;
}
static int pkg_pread(OvaPkg *p, const OvaEntry *e, uint64_t off, void *buf, uint32_t n)
{
    if (off > e->size || n > e->size - off) return 0;
    return host_pread(e->open ? e->h : p->h, e->off + off, buf, n);
}
static int pkg_open(const char *path, OvaPkg **out, char *err, size_t errn)
{
    OvaPkg *p = (OvaPkg *)calloc(1, sizeof *p);
    if (!p) return ova_fail(err, errn, "out of memory");
    int ro = 0;
    *out = NULL;
    if (ends_with(path, ".ovf")) {
        const char *b = path;
        for (const char *q = path; *q; q++) if (*q == '/' || (cfg_win_paths && *q == '\\')) b = q + 1;
        size_t dl = (size_t)(b - path);
        p->dir = (char *)malloc(dl + 2);
        if (!p->dir) { pkg_close(p); return ova_fail(err, errn, "out of memory"); }
        if (dl) memcpy(p->dir, path, dl); else { p->dir[0] = '.'; dl = 1; }
        p->dir[dl] = 0;
        if (strlen(b) >= sizeof p->ovf) { pkg_close(p); return ova_fail(err, errn, "the descriptor's name is too long"); }
        snprintf(p->ovf, sizeof p->ovf, "%s", b);
        if (!pkg_find(p, p->ovf)) { pkg_close(p); return ova_fail(err, errn, "cannot open %s", path); }
        char mf[OVF_HREF + 8];
        snprintf(mf, sizeof mf, "%.*s.mf", (int)(strlen(b) - 4), b);
        if (ovf_plain_name(mf) && pkg_find(p, mf)) p->have_mf = 1;
        snprintf(mf, sizeof mf, "%.*s.cert", (int)(strlen(b) - 4), b);
        if (ovf_plain_name(mf) && pkg_find(p, mf)) snprintf(p->cert, sizeof p->cert, "%.*s", OVF_HREF - 1, mf);
        if (p->outside[0]) { ova_fail(err, errn, OVA_OUTSIDE, p->outside); pkg_close(p); return 0; }
    } else {
        p->tar = 1;
        if (!host_open(&p->h, path, 0, &ro)) { pkg_close(p); return ova_fail(err, errn, "cannot open %s%s", path, host_open_why(ro)); }
        p->have_h = 1;
        p->size = host_size(p->h);
        if (!tar_index(p, err, errn)) { pkg_close(p); return 0; }
        int novf = 0, nmf = 0;
        for (int i = 0; i < p->n; i++) {
            const char *nm = p->e[i].name;
            if (ends_with(nm, ".ovf")) { if (!novf++) snprintf(p->ovf, sizeof p->ovf, "%s", nm); }
            else if (ends_with(nm, ".mf")) nmf++;
            else if (ends_with(nm, ".cert")) snprintf(p->cert, sizeof p->cert, "%s", nm);
        }
        if (!novf) { pkg_close(p); return ova_fail(err, errn, "the .ova holds no descriptor (.ovf): is it an appliance?"); }
        if (novf > 1) { pkg_close(p); return ova_fail(err, errn, "the .ova holds %d descriptors (.ovf): which one is meant?", novf); }
        if (nmf > 1) { pkg_close(p); return ova_fail(err, errn, "the .ova holds more than one manifest (.mf)"); }
        p->have_mf = nmf;
    }
    if (p->have_mf) {   /* read it: the .mf next to the descriptor */
        const OvaEntry *m = NULL;
        for (int i = 0; i < p->n; i++) if (ends_with(p->e[i].name, ".mf")) m = &p->e[i];
        if (!m || m->size > OVA_MF_MAX) { pkg_close(p); return ova_fail(err, errn, "the manifest is larger than %u KB", OVA_MF_MAX >> 10); }
        char *b = (char *)malloc((size_t)m->size + 1);
        int ok = b && (!m->size || pkg_pread(p, m, 0, b, (uint32_t)m->size));
        if (!ok) { free(b); pkg_close(p); return ova_fail(err, errn, "cannot read the manifest"); }
        char me[300];
        ok = ova_mf_parse(b, (size_t)m->size, p->mf, OVA_ENTRIES, &p->nmf, me, sizeof me);
        free(b);
        if (!ok) { pkg_close(p); return ova_fail(err, errn, "%s", me); }
    }
    *out = p;
    return 1;
}
static const OvaDigest *pkg_digest(const OvaPkg *p, const char *name)
{
    for (int i = 0; i < p->nmf; i++) if (!strcmp(p->mf[i].name, name)) return &p->mf[i];
    return NULL;
}
/* the descriptor, malloc'ed; its digest checked when there is a manifest */
static char *pkg_descriptor(OvaPkg *p, size_t *n, uint8_t hash[32], char *err, size_t errn)
{
    OvaEntry *e = pkg_find(p, p->ovf);
    if (!e) { ova_fail(err, errn, "cannot open the descriptor %s", p->ovf); return NULL; }
    if (e->size > OVF_MAX_FILE) { ova_fail(err, errn, "the descriptor is larger than %u MB", OVF_MAX_FILE >> 20); return NULL; }
    char *b = (char *)malloc((size_t)e->size + 1);
    if (!b || (e->size && !pkg_pread(p, e, 0, b, (uint32_t)e->size))) { free(b); ova_fail(err, errn, "cannot read the descriptor %s", p->ovf); return NULL; }
    b[e->size] = 0;
    *n = (size_t)e->size;
    DsSha256 s;
    dsnap_sha256_init(&s);
    dsnap_sha256_update(&s, b, *n);
    dsnap_sha256_final(&s, hash);
    if (p->have_mf) {
        const OvaDigest *d = pkg_digest(p, p->ovf);
        if (!d) { free(b); ova_fail(err, errn, "the manifest does not list the descriptor %s: refused", p->ovf); return NULL; }
        OvaHash h;
        uint8_t got[64];
        hash_init(&h, d->alg);
        hash_update(&h, (const uint8_t *)b, *n);
        hash_final(&h, got);
        if (memcmp(got, d->dig, (size_t)ova_alg_len[d->alg])) {
            free(b);
            ova_fail(err, errn, "the descriptor %s does not match its %s digest in the manifest: the package is damaged or was changed, refused", p->ovf, ova_alg_name[d->alg]);
            return NULL;
        }
    }
    return b;
}
/* the physical files disk d is read from: href, or its chunks */
static int disk_files(OvaPkg *p, const OvfDisk *d, OvaEntry **out, int max, int *n, char *err, size_t errn)
{
    *n = 0;
    if (!d->href[0]) return 1;
    if (!d->chunk) {
        if (!(out[0] = pkg_find(p, d->href))) return ova_fail(err, errn, "the package has no file %s, which the descriptor names", d->href);
        *n = 1;
        return 1;
    }
    for (int i = 0; ; i++) {
        char nm[OVF_HREF + 16];
        snprintf(nm, sizeof nm, "%s.%09d", d->href, i);
        OvaEntry *e = ovf_plain_name(nm) ? pkg_find(p, nm) : NULL;
        if (!e) break;
        if (i >= max || i >= OVA_CHUNKS) return ova_fail(err, errn, "%s is in more than %d pieces", d->href, max);
        out[i] = e;
        *n = i + 1;
        if (e->size != d->chunk) { if (e->size > d->chunk) return ova_fail(err, errn, "a piece of %s is larger than its chunkSize", d->href); i++; break; }
    }
    if (!*n) return ova_fail(err, errn, "the package has no file %s.000000000 (the first piece of %s)", d->href, d->href);
    char nm[OVF_HREF + 16];
    snprintf(nm, sizeof nm, "%s.%09d", d->href, *n);
    if (ovf_plain_name(nm) && pkg_find(p, nm)) return ova_fail(err, errn, "a piece of %s other than the last is shorter than its chunkSize", d->href);
    return 1;
}

int ova_read(const char *path, OvfVm *vm, uint8_t hash[32], char *info, size_t infon, char *err, size_t errn)
{
    OvaPkg *p;
    if (infon) info[0] = 0;
    if (!pkg_open(path, &p, err, errn)) return 0;
    size_t n;
    char *b = pkg_descriptor(p, &n, hash, err, errn);
    int ok = b && ovf_parse(b, n, vm, err, errn);
    free(b);
    for (int i = 0; ok && i < vm->ndisk; i++) {
        OvaEntry *f[1];
        int nf;
        OvfDisk *d = &vm->disk[i];
        if (d->chunk && d->href[0]) {   /* only check the first piece here; ova_import() reads them all */
            char nm[OVF_HREF + 16];
            snprintf(nm, sizeof nm, "%s.%09d", d->href, 0);
            if (!ovf_plain_name(nm) || !pkg_find(p, nm)) ok = ova_fail(err, errn, "the package has no file %s (the first piece of %s)", nm, d->href);
        } else ok = disk_files(p, d, f, 1, &nf, err, errn);
        if (ok && d->href[0] && p->have_mf && !d->chunk && !pkg_digest(p, d->href))
            ok = ova_fail(err, errn, "the manifest does not list %s: refused", d->href);
    }
    if (!ok && p->outside[0]) ova_fail(err, errn, OVA_OUTSIDE, p->outside);
    if (ok && infon) {
        size_t o = 0;
        if (p->have_mf) o += (size_t)snprintf(info + o, infon - o, "The manifest's digests are checked for every file before anything is written.\n");
        else o += (size_t)snprintf(info + o, infon - o, "The package has no manifest (.mf): its files cannot be checked for damage or changes.\n");
        if (p->cert[0] && o < infon) snprintf(info + o, infon - o, "The package is signed (%s): vslop does not check the signature, only the manifest.\n", p->cert);
    }
    pkg_close(p);
    return ok;
}

/* ------------------------------------------------------------ reading a disk */
/* the bytes of a disk's file: its pieces one after the other */
typedef struct { OvaPkg *p; OvaEntry *f[OVA_CHUNKS]; int nf; uint64_t chunk; } OvaCat;
static int cat_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    OvaCat *c = (OvaCat *)ctx;
    uint8_t *b = (uint8_t *)buf;
    while (n) {
        uint64_t i = c->chunk ? off / c->chunk : 0, in = c->chunk ? off % c->chunk : off;
        if (i >= (uint64_t)c->nf) return 0;
        OvaEntry *e = c->f[i];
        if (in >= e->size) return 0;
        uint32_t k = e->size - in < n ? (uint32_t)(e->size - in) : n;
        if (!pkg_pread(c->p, e, in, b, k)) return 0;
        off += k; b += k; n -= k;
    }
    return 1;
}
static uint64_t cat_size(const OvaCat *c)
{
    uint64_t s = 0;
    for (int i = 0; i < c->nf; i++) s += c->f[i]->size;
    return s;
}
/* a file in the temporary folder (an unpacked .gz) */
typedef struct { HostFile h; uint64_t size; } OvaTmp;
static int tmp_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    OvaTmp *t = (OvaTmp *)ctx;
    return off <= t->size && n <= t->size - off && host_pread(t->h, off, buf, n);
}
/* a VMDK descriptor's extent: a file of the package */
static int ova_extent(void *ctx, const char *name, ImgSrc *out, char *err, size_t errn)
{
    OvaCat *c = (OvaCat *)ctx;   /* the descriptor's own; its package */
    if (!ovf_plain_name(name)) return ova_fail(err, errn, "the VMDK names the extent \"%.80s\", not a plain file name in the package: refused", name);
    OvaEntry *e = pkg_find(c->p, name);
    if (!e) return ova_fail(err, errn, "the package has no extent file %.80s", name);
    if (c->p->have_mf && !pkg_digest(c->p, name)) return ova_fail(err, errn, "the manifest does not list %.80s: refused", name);
    OvaCat *x = (OvaCat *)calloc(1, sizeof *x);   /* freed with the job (ext_keep) */
    if (!x) return ova_fail(err, errn, "out of memory");
    x->p = c->p; x->f[0] = e; x->nf = 1;
    out->pread = cat_pread; out->ctx = x; out->size = e->size;
    return 1;
}

typedef struct { Img *im; uint64_t isize; } OvaRd;
static int ova_rd(void *ctx, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn)
{
    OvaRd *r = (OvaRd *)ctx;
    uint32_t k = off >= r->isize ? 0 : r->isize - off < n ? (uint32_t)(r->isize - off) : n;
    if (!k || img_hole(r->im, off, k)) return 2;   /* zeros: skipped without reading (disk_copy.h) */
    if (k && !img_read(r->im, off, buf, k, err, errn)) return 0;
    memset(buf + k, 0, n - k);   /* past the image, up to the declared capacity */
    return 1;
}

/* ------------------------------------------------------------ checking */
static int verify_file(OvaPkg *p, OvaEntry *e, DcProg *pg, uint8_t *buf, char *err, size_t errn)
{
    const OvaDigest *d = pkg_digest(p, e->name);
    if (!d) return ova_fail(err, errn, "the manifest does not list %s: refused", e->name);
    OvaHash h;
    uint8_t got[64];
    hash_init(&h, d->alg);
    pg->name = e->name;
    for (uint64_t off = 0; off < e->size; ) {
        uint32_t k = e->size - off < OVA_CHUNK ? (uint32_t)(e->size - off) : OVA_CHUNK;
        if (!pkg_pread(p, e, off, buf, k)) return ova_fail(err, errn, "cannot read %s at %llu", e->name, (unsigned long long)off);
        hash_update(&h, buf, k);
        off += k;
        dcopy_progress(pg, k);
    }
    hash_final(&h, got);
    if (memcmp(got, d->dig, (size_t)ova_alg_len[d->alg]))
        return ova_fail(err, errn, "%s does not match its %s digest in the manifest: the package is damaged or was changed, refused", e->name, ova_alg_name[d->alg]);
    e->verified = 1;
    return 1;
}

/* ------------------------------------------------------------ unpacking */
typedef struct { OvaCat *src; uint64_t at; HostFile o; uint64_t wrote; } OvaGz;
static int gz_read(void *ctx, uint8_t *buf, size_t max, size_t *got)
{
    OvaGz *g = (OvaGz *)ctx;
    uint64_t left = cat_size(g->src) - g->at;
    size_t k = left < max ? (size_t)left : max;
    if (k && !cat_pread(g->src, g->at, buf, (uint32_t)k)) return 0;
    g->at += k;
    *got = k;
    return 1;
}
static int gz_write(void *ctx, const uint8_t *p, size_t n)
{
    OvaGz *g = (OvaGz *)ctx;
    if (!host_pwrite(g->o, g->wrote, p, (uint32_t)n)) return 0;
    g->wrote += n;
    return 1;
}
/* src gunzipped into path: at most max bytes, and no more than the drive
 * can take while keeping DC_SPARE_BYTES free (a bomb ends with an error,
 * not a full drive) */
static int gunzip_to(OvaCat *src, const char *path, uint64_t max, const char *name, char *err, size_t errn)
{
    char vol[300] = "";
    int by_space = 0;
    OvaGz g;
    int ro = 0;
    memset(&g, 0, sizeof g);
    g.src = src;
    if (!host_save_file(path, "", 0) || !host_open(&g.o, path, 1, &ro) || ro) return ova_fail(err, errn, "cannot create %s", path);
    uint64_t fr = host_free_space(path, vol, sizeof vol);
    if (fr != UINT64_MAX) {
        if (fr <= DC_SPARE_BYTES) { host_close(g.o); return ova_fail(err, errn, "no free space on %s to unpack %s", vol[0] ? vol : "the drive", name); }
        if (fr - DC_SPARE_BYTES < max) { max = fr - DC_SPARE_BYTES; by_space = 1; }
    }
    InflIo io;
    memset(&io, 0, sizeof io);
    io.read = gz_read; io.rctx = &g;
    io.write = gz_write; io.wctx = &g;
    io.out_max = max;
    char ie[300];
    int ok = infl_run(&io, INFL_GZIP, ie, sizeof ie);
    if (!ok && by_space && g.wrote >= max)
        ova_fail(err, errn, "%s unpacks to more than the %llu MB free on %s (keeping 256 MB to spare)", name, (unsigned long long)(max >> 20), vol[0] ? vol : "the drive");
    else if (!ok) ova_fail(err, errn, "%s: %s%s", name, ie, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "");
    if (ok && !host_flush(g.o)) ok = ova_fail(err, errn, "cannot write %s", path);
    host_close(g.o);
    return ok;
}

/* ------------------------------------------------------------ the import */
typedef struct {
    int idx;                 /* vm.disk[] */
    char *dst;               /* in the temporary folder */
    OvaCat *cat;
    char *unpacked;          /* the .gz's contents in the temporary folder; NULL */
    OvaTmp tmp;
    int tmp_open;
    Img *im;
    uint64_t size;           /* of the copy */
    OvaCat *ext_keep[IMG_EXTENTS];
} OvaJob;

static void job_free(OvaJob *j)
{
    img_close(j->im);
    if (j->tmp_open) host_close(j->tmp.h);
    if (j->unpacked && dsnap_host && dsnap_host->remove) dsnap_host->remove(j->unpacked);
    free(j->unpacked);
    free(j->dst);
    free(j->cat);
    memset(j, 0, sizeof *j);
}

/* ova_extent's allocations, kept with the job */
typedef struct { OvaCat base; OvaJob *job; } OvaExtCtx;
static int ova_extent_job(void *ctx, const char *name, ImgSrc *out, char *err, size_t errn)
{
    OvaExtCtx *x;
    memcpy(&x, ctx, sizeof x);   /* ctx: the address of job_open()'s pointer to it */
    if (!ova_extent(&x->base, name, out, err, errn)) return 0;
    for (int i = 0; i < IMG_EXTENTS; i++) if (!x->job->ext_keep[i]) { x->job->ext_keep[i] = (OvaCat *)out->ctx; return 1; }
    free(out->ctx);
    return ova_fail(err, errn, "the VMDK has more than %d extents", IMG_EXTENTS);
}

/* open job j's image (unpacking a .gz into the temporary folder first) */
static int job_open(OvaPkg *p, const OvaPlan *pl, const OvfVm *vm, OvaJob *j, char *err, size_t errn)
{
    const OvfDisk *d = &vm->disk[j->idx];
    ImgSrc src;
    memset(&src, 0, sizeof src);
    j->cat = (OvaCat *)calloc(1, sizeof *j->cat);
    if (!j->cat) return ova_fail(err, errn, "out of memory");
    j->cat->p = p;
    j->cat->chunk = d->chunk;
    if (!disk_files(p, d, j->cat->f, OVA_CHUNKS, &j->cat->nf, err, errn)) return 0;
    uint64_t max = d->capacity ? (d->capacity + 511) / 512 * 512 : OVF_CAP_MAX;
    if (d->gzip) {
        if (!d->capacity) return ova_fail(err, errn, "%s is compressed but the descriptor gives no capacity to bound it: refused", d->href);
        char nm[48];
        snprintf(nm, sizeof nm, ".unpack-%d.tmp", j->idx);
        if (!(j->unpacked = dsnap_resolve(pl->tmp_dir, nm))) return ova_fail(err, errn, "out of memory");
        /* an image of capacity C: its data, grain tables and markers stay under C + C/8 + 64 MB */
        if (!gunzip_to(j->cat, j->unpacked, max + max / 8 + (64u << 20), d->href, err, errn)) return 0;
        int ro = 0;
        if (!host_open(&j->tmp.h, j->unpacked, 0, &ro)) return ova_fail(err, errn, "cannot open %s", j->unpacked);
        j->tmp_open = 1;
        j->tmp.size = host_size(j->tmp.h);
        src.pread = tmp_pread; src.ctx = &j->tmp; src.size = j->tmp.size;
    } else {
        src.pread = cat_pread; src.ctx = j->cat; src.size = cat_size(j->cat);
    }
    if (d->cdrom) { j->size = (src.size + 511) / 512 * 512; }
    OvaExtCtx x, *px = &x;
    x.base = *j->cat;
    x.job = j;
    char ie[400];
    ie[0] = 0;
    if (d->cdrom) {   /* an ISO: its bytes as they are */
        if (!src.size) return ova_fail(err, errn, "%s is empty", d->href);
        j->im = img_open(&src, (src.size + 511) / 512 * 512, 1, NULL, NULL, ie, sizeof ie);
        if (j->im && img_kind(j->im) != IMG_RAW) { img_close(j->im); j->im = NULL; snprintf(ie, sizeof ie, "the CD image is a disk image, not an ISO"); }
    } else {
        int raw_ok = d->fmt == OVF_FMT_RAW || d->fmt == OVF_FMT_NONE;
        j->im = img_open(&src, max, raw_ok, ova_extent_job, &px, ie, sizeof ie);
    }
    if (!j->im) return ova_fail(err, errn, "%s: %s", d->href, ie);
    for (int i = 0; p->have_mf && i < IMG_EXTENTS && j->ext_keep[i]; i++) {   /* a descriptor's extent files: checked before they are copied */
        OvaEntry *e = j->ext_keep[i]->f[0];
        if (e->verified) continue;
        DcProg pg = { 0, e->size, -5, pl->quiet, "", "checking" };
        uint8_t *vb = (uint8_t *)malloc(OVA_CHUNK);
        int vok = vb && verify_file(p, e, &pg, vb, err, errn);
        free(vb);
        if (!vok) return err[0] ? 0 : ova_fail(err, errn, "out of memory");
    }
    uint64_t is = img_size(j->im);
    int k = img_kind(j->im);
    if (!d->cdrom && d->fmt == OVF_FMT_VMDK && k != IMG_VMDK_SPARSE && k != IMG_VMDK_STREAM && k != IMG_VMDK_DESC)
        return ova_fail(err, errn, "%s: the descriptor says VMDK, the file is %s: refused", d->href, img_kind_name(k));
    if (!d->cdrom && d->fmt == OVF_FMT_VHD && k != IMG_VHD_FIXED && k != IMG_VHD_DYNAMIC)
        return ova_fail(err, errn, "%s: the descriptor says VHD, the file is %s: refused", d->href, img_kind_name(k));
    if (!d->cdrom && d->fmt == OVF_FMT_VDI && k != IMG_VDI)
        return ova_fail(err, errn, "%s: the descriptor says VDI, the file is %s: refused", d->href, img_kind_name(k));
    if (d->capacity && is > max) return ova_fail(err, errn, "%s holds a disk of %llu bytes, larger than the %llu the descriptor says: refused",
                                                 d->href, (unsigned long long)is, (unsigned long long)d->capacity);
    if (!d->cdrom) j->size = d->capacity ? max : is;
    return 1;
}
/* bytes job j's copy can take */
static uint64_t job_need(OvaJob *j, const OvfVm *vm)
{
    if (!j->im) return (j->size / OVA_CHUNK + 1) * 4 + 4096;   /* an empty disk: its block map */
    if (vm->disk[j->idx].cdrom) return j->size;
    return img_allocated(j->im, OVA_CHUNK) + (j->size / OVA_CHUNK + 1) * 4 + 4096;
}

int ova_import(const OvaPlan *pl, char *err, size_t errn)
{
    if (!dsnap_host || !dsnap_host->mkdir || !dsnap_host->rename_dir || !dsnap_host->rmdir || !dsnap_host->remove)
        return ova_fail(err, errn, "importing is not built in");
    if (host_path_exists(pl->dst_dir)) return ova_fail(err, errn, "%s exists already", pl->dst_dir);
    if (pl->lib_dir && !host_path_exists(pl->lib_dir) && !dsnap_host->mkdir(pl->lib_dir)) return ova_fail(err, errn, "cannot create the library folder %s", pl->lib_dir);
    OvaPkg *p;
    if (!pkg_open(pl->path, &p, err, errn)) return 0;
    static OvfVm vm;
    static OvaJob job[OVF_DISKS];
    memset(job, 0, sizeof job);
    int nj = 0, ok = 1, made = 0;
    size_t n;
    uint8_t hash[32];
    char *b = pkg_descriptor(p, &n, hash, err, errn);
    if (!b) ok = 0;
    else if (memcmp(hash, pl->hash, 32)) ok = ova_fail(err, errn, "the package changed since it was read; start the import again");
    else ok = ovf_parse(b, n, &vm, err, errn);
    free(b);
    /* 1: the jobs, and every file they read checked against the manifest */
    for (int i = 0; ok && i < vm.ndisk; i++) {
        if (!pl->out[i]) continue;
        if (!ovf_plain_name(pl->out[i]) || !strcmp(pl->out[i], "vm.cfg")) { ok = ova_fail(err, errn, "a bad file name for the copy: %s", pl->out[i]); break; }
        job[nj].idx = i;
        if (!(job[nj].dst = dsnap_resolve(pl->tmp_dir, pl->out[i]))) { ok = ova_fail(err, errn, "out of memory"); break; }
        nj++;
    }
    uint8_t *buf = ok ? (uint8_t *)malloc(OVA_CHUNK) : NULL;
    if (ok && !buf) ok = ova_fail(err, errn, "out of memory");
    if (ok && p->have_mf) {   /* every file the copies read, once each */
        static OvaEntry *seen[OVA_ENTRIES], *fl[OVA_CHUNKS];
        int nseen = 0;
        uint64_t total = 0;
        for (int k = 0; ok && k < nj; k++) {
            int nf;
            if (!disk_files(p, &vm.disk[job[k].idx], fl, OVA_CHUNKS, &nf, err, errn)) { ok = 0; break; }
            for (int q = 0; q < nf; q++) {
                int dup = 0;
                for (int s = 0; s < nseen; s++) dup |= seen[s] == fl[q];
                if (!dup && nseen < OVA_ENTRIES) { seen[nseen++] = fl[q]; total += fl[q]->size; }
            }
        }
        DcProg pg = { 0, total, -5, pl->quiet, "", "checking" };
        for (int s = 0; ok && s < nseen; s++) ok = verify_file(p, seen[s], &pg, buf, err, errn);
    }
    /* 2: the temporary folder; .gz files unpacked into it; the images opened */
    if (ok && !dcopy_rm_tmp(pl->tmp_dir)) ok = ova_fail(err, errn, "an interrupted import left %s, which cannot be removed; delete it", pl->tmp_dir);
    if (ok && (!dsnap_host->mkdir(pl->tmp_dir) || host_path_exists(pl->dst_dir))) ok = ova_fail(err, errn, "cannot create the folder %s", pl->tmp_dir);
    made = ok;
    for (int k = 0; ok && k < nj; k++) {
        const OvfDisk *d = &vm.disk[job[k].idx];
        if (!d->href[0]) { job[k].size = (d->capacity + 511) / 512 * 512; continue; }   /* a new, empty disk */
        ok = job_open(p, pl, &vm, &job[k], err, errn);
    }
    /* 3: the space */
    uint64_t need = DC_SPARE_BYTES + pl->ncfg, total = 0;
    for (int k = 0; ok && k < nj; k++) { need += job_need(&job[k], &vm); total += job[k].size; }
    char vol[300] = "";
    uint64_t fr = ok ? host_free_space(pl->tmp_dir, vol, sizeof vol) : 0;
    if (ok && fr != UINT64_MAX && fr < need)
        ok = ova_fail(err, errn, "the import needs up to %llu MB on %s (%llu MB for the disks' data and 256 MB to spare); %llu MB are free",
                      (unsigned long long)(need >> 20), vol[0] ? vol : "the drive", (unsigned long long)((need - DC_SPARE_BYTES) >> 20),
                      (unsigned long long)(fr >> 20));
    /* 4: the copies */
    DcProg pg = { 0, total, -5, pl->quiet, "", "copying" };
    for (int k = 0; ok && k < nj; k++) {
        OvaJob *j = &job[k];
        pg.name = pl->out[j->idx];
        if (!j->im) {
            uint8_t u[16];
            if (!vdi_uuid_new(u)) ok = ova_fail(err, errn, "no random numbers from the host");
            else ok = vdi_create_dynamic(j->dst, j->size, u, err, errn);
            dcopy_progress(&pg, j->size);
            continue;
        }
        OvaRd r = { j->im, img_size(j->im) };
        ok = dcopy_write_image(ova_rd, &r, j->size, j->dst, &pg, err, errn);
        img_close(j->im);
        j->im = NULL;
        if (j->tmp_open) { host_close(j->tmp.h); j->tmp_open = 0; }
        if (j->unpacked) { dsnap_host->remove(j->unpacked); free(j->unpacked); j->unpacked = NULL; }
    }
    /* 5: vm.cfg, and the folder under its name */
    char *cfg = ok ? dsnap_resolve(pl->tmp_dir, "vm.cfg") : NULL;
    if (ok && (!cfg || !host_save_file(cfg, pl->cfg, pl->ncfg))) ok = ova_fail(err, errn, "cannot write the new vm.cfg");
    free(cfg);
    for (int k = 0; k < nj; k++) {
        for (int e = 0; e < IMG_EXTENTS; e++) free(job[k].ext_keep[e]);
        job_free(&job[k]);
    }
    free(buf);
    if (!ok && p->outside[0]) ova_fail(err, errn, OVA_OUTSIDE, p->outside);
    pkg_close(p);
    if (ok && !dsnap_host->rename_dir(pl->tmp_dir, pl->dst_dir)) ok = ova_fail(err, errn, "cannot rename %s to %s", pl->tmp_dir, pl->dst_dir);
    if (!ok && made && !dcopy_rm_tmp(pl->tmp_dir)) fprintf(stderr, "vslop: note: could not remove %s; delete it\n", pl->tmp_dir);
    return ok;
}
