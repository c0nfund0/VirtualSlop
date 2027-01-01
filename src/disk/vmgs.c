/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmgs.c - see vmgs.h. Moved from tools/gpup-hcs/vmgs_mok.c
 * (research/gpup-hcs-linux 51ceb43, run u5 on the owner's host), there a
 * Windows tool with packed structures; here portable, every field read
 * little-endian by hand, the JSON parsed strictly, and the in-memory
 * variable list shared by both versions.
 */
#include "disk/vmgs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "disk/inflate.h"   /* infl_crc32(): IEEE CRC-32, the format's checksum */

#define SECT        512u
#define BLK         4096u
#define V3_HDR      168u
#define V3_NFILES   64u
#define V3_ENTRY    64u
#define V3_NVRAM    1u       /* file 1: BIOS_NVRAM */
#define V3_VAR_HDR  48u
#define V1_HDR      0x60u
#define V1_VENDORS_MAX 256u
#define GPT_ENTRIES_MAX (1u << 20)   /* bytes of partition entries */

static const char V1_PART_TYPE[] = "700f0c12-1515-4e4d-8d32-53f685bf44af";
static const char V1_BIOS_DEVICE[] = "ac6b8dc1-3257-4a70-b1b2-a9c9215659ad";

typedef struct {
    uint8_t guid[16];
    size_t member_start, member_end;    /* "guid":{...} */
    size_t vars_start, vars_end;        /* its Variables object */
    int dirty;                          /* a variable of it was deleted */
} V1Vendor;

struct Vmgs {
    VmgsIo io;
    int version;
    uint64_t data_size;                 /* without the VHD footer */
    VmgsVar *vars;
    size_t n, cap;
    int dirty;
    /* v3 */
    uint8_t hdr3[V3_HDR];
    int active3;                        /* header slot 0 or 1 */
    uint32_t blocks;
    uint8_t table[V3_NFILES * V3_ENTRY];
    /* v1 */
    uint64_t part, part_bytes;          /* the partition: byte offset, size */
    uint8_t hdr1[V1_HDR];
    int cur1;                           /* the current header's sector, 0 or 1 */
    char *json;                         /* the active slot as UTF-8 */
    size_t json_n;
    int json_nul;                       /* the slot's text ended with a NUL */
    size_t vendors_start, vendors_end;  /* the Vendors object */
    V1Vendor *ven;
    size_t nven;
};

/* ------------------------------------------------------------- helpers */
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static uint32_t crc_zeroed(const uint8_t *p, size_t n, size_t at)   /* CRC with the u32 at `at` zero */
{
    uint8_t z[4] = { 0, 0, 0, 0 };
    uint32_t c = infl_crc32(0, p, at);
    c = infl_crc32(c, z, 4);
    return infl_crc32(c, p + at + 4, n - at - 4);
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* "8-4-4-4-12" (either case) -> EFI_GUID bytes; 1 = ok */
static int guid_parse(const char *s, size_t n, uint8_t g[16])
{
    static const int pos[16] = { 6, 4, 2, 0, 11, 9, 16, 14, 19, 21, 24, 26, 28, 30, 32, 34 };
    if (n != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return 0;
    for (int i = 0; i < 16; i++) {
        int h = hexv(s[pos[i]]), l = hexv(s[pos[i] + 1]);
        if (h < 0 || l < 0) return 0;
        g[i] = (uint8_t)(h << 4 | l);
    }
    return 1;
}

static void guid_text(const uint8_t g[16], char out[37])
{
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* A UTF-16LE string (well formed) to UTF-8. Stops at a NUL when nul_stops
 * (*nul set to 1). 1 = ok; 0 = an unpaired surrogate, or out too small. */
static int u16_to_u8(const uint8_t *in, size_t bytes, int nul_stops, char *out, size_t cap, size_t *outn, int *nul)
{
    size_t k = 0;
    if (nul) *nul = 0;
    for (size_t i = 0; i + 1 < bytes; i += 2) {
        uint32_t c = le16(in + i);
        if (!c && nul_stops) { if (nul) *nul = 1; break; }
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 3 >= bytes) return 0;
            uint32_t d = le16(in + i + 2);
            if (d < 0xDC00 || d > 0xDFFF) return 0;
            c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
            i += 2;
        } else if (c >= 0xDC00 && c <= 0xDFFF) return 0;
        uint8_t b[4];
        size_t m;
        if (c < 0x80) { b[0] = (uint8_t)c; m = 1; }
        else if (c < 0x800) { b[0] = (uint8_t)(0xC0 | c >> 6); b[1] = (uint8_t)(0x80 | (c & 63)); m = 2; }
        else if (c < 0x10000) { b[0] = (uint8_t)(0xE0 | c >> 12); b[1] = (uint8_t)(0x80 | ((c >> 6) & 63)); b[2] = (uint8_t)(0x80 | (c & 63)); m = 3; }
        else { b[0] = (uint8_t)(0xF0 | c >> 18); b[1] = (uint8_t)(0x80 | ((c >> 12) & 63)); b[2] = (uint8_t)(0x80 | ((c >> 6) & 63)); b[3] = (uint8_t)(0x80 | (c & 63)); m = 4; }
        if (k + m >= cap) return 0;
        memcpy(out + k, b, m);
        k += m;
    }
    if (k >= cap) return 0;
    out[k] = 0;
    *outn = k;
    return 1;
}

/* UTF-8 (well formed, no NUL) to UTF-16LE, without a NUL. 1 = ok. */
static int u8_to_u16(const char *s, size_t n, uint8_t *out, size_t cap, size_t *outn)
{
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        uint8_t a = (uint8_t)s[i];
        uint32_t c;
        size_t m;
        if (a < 0x80) { c = a; m = 1; }
        else if ((a & 0xE0) == 0xC0) { c = a & 31u; m = 2; }
        else if ((a & 0xF0) == 0xE0) { c = a & 15u; m = 3; }
        else if ((a & 0xF8) == 0xF0) { c = a & 7u; m = 4; }
        else return 0;
        if (i + m > n) return 0;
        for (size_t j = 1; j < m; j++) {
            uint8_t b = (uint8_t)s[i + j];
            if ((b & 0xC0) != 0x80) return 0;
            c = c << 6 | (b & 63u);
        }
        if (!c || (m == 2 && c < 0x80) || (m == 3 && c < 0x800) || (m == 4 && (c < 0x10000 || c > 0x10FFFF)) ||
            (c >= 0xD800 && c <= 0xDFFF)) return 0;
        i += m;
        if (c >= 0x10000) {
            if (k + 4 > cap) return 0;
            c -= 0x10000;
            put16(out + k, 0xD800 + (c >> 10));
            put16(out + k + 2, 0xDC00 + (c & 0x3FF));
            k += 4;
        } else {
            if (k + 2 > cap) return 0;
            put16(out + k, c);
            k += 2;
        }
    }
    *outn = k;
    return 1;
}

/* a variable name: even, at least one character, one NUL at its end and
 * none before it, well-formed UTF-16 */
static int name_ok_full(const uint8_t *name, size_t nb)
{
    char tmp[VMGS_NAME_MAX * 2];
    size_t m;
    int nul;
    if (!name || nb < 4 || nb > VMGS_NAME_MAX || nb % 2 || le16(name + nb - 2)) return 0;
    for (size_t i = 0; i + 2 < nb; i += 2) if (!le16(name + i)) return 0;
    return u16_to_u8(name, nb, 1, tmp, sizeof tmp, &m, &nul) && nul;
}

/* ------------------------------------------------------------ the list */
static void vars_free(Vmgs *v)
{
    for (size_t i = 0; i < v->n; i++) { free(v->vars[i].name); free(v->vars[i].data); }
    free(v->vars);
    v->vars = NULL;
    v->n = v->cap = 0;
}

long vmgs_find(const Vmgs *v, const uint8_t vendor[16], const uint8_t *name, size_t nb)
{
    for (size_t i = 0; i < v->n; i++)
        if (!memcmp(v->vars[i].vendor, vendor, 16) && v->vars[i].name_bytes == nb && !memcmp(v->vars[i].name, name, nb))
            return (long)i;
    return -1;
}

/* appends a copy; 0 when full, a duplicate, or out of memory */
static int vars_add(Vmgs *v, const uint8_t vendor[16], const uint8_t *name, size_t nb, uint32_t attr,
                    const uint8_t ts[16], const uint8_t *data, uint32_t len)
{
    if (v->n >= VMGS_VARS_MAX || vmgs_find(v, vendor, name, nb) >= 0) return 0;
    if (v->n == v->cap) {
        size_t c = v->cap ? v->cap * 2 : 32;
        VmgsVar *q = realloc(v->vars, c * sizeof *q);
        if (!q) return 0;
        v->vars = q;
        v->cap = c;
    }
    VmgsVar *x = &v->vars[v->n];
    memset(x, 0, sizeof *x);
    x->name = malloc(nb);
    x->data = malloc(len ? len : 1);
    if (!x->name || !x->data) { free(x->name); free(x->data); return 0; }
    memcpy(x->vendor, vendor, 16);
    memcpy(x->name, name, nb);
    x->name_bytes = (uint16_t)nb;
    x->attr = attr;
    if (ts) memcpy(x->ts, ts, 16);
    if (len) memcpy(x->data, data, len);
    x->len = len;
    v->n++;
    return 1;
}

/* ---------------------------------------------------------------- JSON
 * A strict validator over UTF-8 text (RFC 8259: no comments, no trailing
 * commas, control characters escaped), with a depth limit; then members
 * are walked over the validated text. */
static size_t js_ws(const char *s, size_t i, size_t n)
{
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
    return i;
}

static size_t js_string(const char *s, size_t i, size_t n)   /* at '"'; 0 = bad */
{
    for (i++; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20) return 0;
        if (c == '"') return i + 1;
        if (c == '\\') {
            if (++i >= n) return 0;
            if (s[i] == 'u') {
                if (i + 4 >= n) return 0;
                for (int k = 1; k <= 4; k++) if (hexv(s[i + (size_t)k]) < 0) return 0;
                i += 4;
            } else if (!strchr("\"\\/bfnrt", s[i])) return 0;
        }
    }
    return 0;
}

static size_t js_digits(const char *s, size_t i, size_t n)
{
    size_t b = i;
    while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    return i > b ? i : 0;
}

static size_t js_number(const char *s, size_t i, size_t n)
{
    if (i < n && s[i] == '-') i++;
    if (i < n && s[i] == '0') i++;
    else if (!(i = js_digits(s, i, n))) return 0;
    if (i < n && s[i] == '.' && !(i = js_digits(s, i + 1, n))) return 0;
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (!(i = js_digits(s, i, n))) return 0;
    }
    return i;
}

static size_t js_value(const char *s, size_t i, size_t n, int depth)   /* the index after it; 0 = bad */
{
    i = js_ws(s, i, n);
    if (i >= n || depth > VMGS_JSON_DEPTH) return 0;
    char c = s[i];
    if (c == '"') return js_string(s, i, n);
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        i = js_ws(s, i + 1, n);
        if (i < n && s[i] == close) return i + 1;
        for (;;) {
            if (close == '}') {
                if (i >= n || s[i] != '"' || !(i = js_string(s, i, n))) return 0;
                i = js_ws(s, i, n);
                if (i >= n || s[i] != ':') return 0;
                i++;
            }
            if (!(i = js_value(s, i, n, depth + 1))) return 0;
            i = js_ws(s, i, n);
            if (i >= n) return 0;
            if (s[i] == close) return i + 1;
            if (s[i] != ',') return 0;
            i = js_ws(s, i + 1, n);
        }
    }
    if (c == '-' || (c >= '0' && c <= '9')) return js_number(s, i, n);
    if (n - i >= 4 && !memcmp(s + i, "true", 4)) return i + 4;
    if (n - i >= 5 && !memcmp(s + i, "false", 5)) return i + 5;
    if (n - i >= 4 && !memcmp(s + i, "null", 4)) return i + 4;
    return 0;
}

typedef struct {
    size_t start, key, key_end;         /* the opening quote, the text inside the quotes */
    size_t val, val_end;
} JsMember;

/* Members of a validated object: *it starts at the '{'. 1 = *m is the
 * next, 0 = no more. */
static int js_next(const char *s, size_t n, size_t *it, JsMember *m)
{
    size_t i = js_ws(s, *it, n);
    if (i >= n) return 0;
    if (s[i] == '{' || s[i] == ',') i = js_ws(s, i + 1, n);
    if (i >= n || s[i] != '"') return 0;
    m->start = i;
    m->key = i + 1;
    size_t e = js_string(s, i, n);
    if (!e) return 0;
    m->key_end = e - 1;
    i = js_ws(s, e, n);
    if (i >= n || s[i] != ':') return 0;
    m->val = js_ws(s, i + 1, n);
    m->val_end = js_value(s, m->val, n, 0);
    if (!m->val_end) return 0;
    *it = m->val_end;
    return 1;
}

/* A member's key, unescaped, as UTF-8 without NULs. -1 = too long or bad. */
static long js_key(const char *s, const JsMember *m, char *out, size_t cap)
{
    size_t k = 0;
    for (size_t i = m->key; i < m->key_end; i++) {
        uint32_t c = (unsigned char)s[i];
        if (c == '\\') {
            char e = s[++i];
            if (e == 'u') {
                c = 0;
                for (int j = 1; j <= 4; j++) c = c << 4 | (uint32_t)hexv(s[i + (size_t)j]);
                i += 4;
                if (c >= 0xD800 && c <= 0xDBFF) {
                    if (i + 6 >= m->key_end || s[i + 1] != '\\' || s[i + 2] != 'u') return -1;
                    uint32_t d = 0;
                    for (int j = 3; j <= 6; j++) d = d << 4 | (uint32_t)hexv(s[i + (size_t)j]);
                    if (d < 0xDC00 || d > 0xDFFF) return -1;
                    c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
                    i += 6;
                } else if (c >= 0xDC00 && c <= 0xDFFF) return -1;
                if (!c) return -1;
                uint8_t b[4];
                size_t mm;
                if (c < 0x80) { b[0] = (uint8_t)c; mm = 1; }
                else if (c < 0x800) { b[0] = (uint8_t)(0xC0 | c >> 6); b[1] = (uint8_t)(0x80 | (c & 63)); mm = 2; }
                else if (c < 0x10000) { b[0] = (uint8_t)(0xE0 | c >> 12); b[1] = (uint8_t)(0x80 | ((c >> 6) & 63)); b[2] = (uint8_t)(0x80 | (c & 63)); mm = 3; }
                else { b[0] = (uint8_t)(0xF0 | c >> 18); b[1] = (uint8_t)(0x80 | ((c >> 12) & 63)); b[2] = (uint8_t)(0x80 | ((c >> 6) & 63)); b[3] = (uint8_t)(0x80 | (c & 63)); mm = 4; }
                if (k + mm >= cap) return -1;
                memcpy(out + k, b, mm);
                k += mm;
                continue;
            }
            c = (uint32_t)(e == 'b' ? '\b' : e == 'f' ? '\f' : e == 'n' ? '\n' : e == 'r' ? '\r' : e == 't' ? '\t' : e);
        }
        if (k + 1 >= cap) return -1;
        out[k++] = (char)c;
    }
    out[k] = 0;
    return (long)k;
}

static int js_key_is(const char *s, const JsMember *m, const char *want, int nocase)
{
    char k[64];
    long l = js_key(s, m, k, sizeof k);
    if (l < 0 || (size_t)l != strlen(want)) return 0;
    for (long i = 0; i < l; i++) {
        char a = k[i], b = want[i];
        if (nocase) { if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a'); if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a'); }
        if (a != b) return 0;
    }
    return 1;
}

/* the value of key in the object at obj ('{'), or 0 */
static size_t js_get(const char *s, size_t n, size_t obj, const char *key, int nocase)
{
    if (obj >= n || s[obj] != '{') return 0;
    size_t it = obj;
    JsMember m;
    while (js_next(s, n, &it, &m))
        if (js_key_is(s, &m, key, nocase)) return m.val;
    return 0;
}

static int js_u32(const char *s, size_t n, size_t i, uint32_t *out)   /* an integer 0..4294967295 */
{
    uint64_t v = 0;
    size_t b = i;
    while (i < n && s[i] >= '0' && s[i] <= '9' && i - b < 11) v = v * 10 + (uint64_t)(s[i++] - '0');
    if (i == b || v > 0xFFFFFFFFu || (i - b > 1 && s[b] == '0')) return 0;
    if (i < n && (s[i] == '.' || s[i] == 'e' || s[i] == 'E')) return 0;
    *out = (uint32_t)v;
    return 1;
}

/* "Data":[bytes] -> out (cap VMGS_DATA_MAX); 1 = ok */
static int js_bytes(const char *s, size_t n, size_t i, uint8_t *out, uint32_t *len)
{
    uint32_t k = 0;
    if (i >= n || s[i] != '[') return 0;
    i = js_ws(s, i + 1, n);
    if (i < n && s[i] == ']') { *len = 0; return 1; }
    for (;;) {
        uint32_t b;
        if (!js_u32(s, n, i, &b) || b > 255 || k >= VMGS_DATA_MAX) return 0;
        out[k++] = (uint8_t)b;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
        i = js_ws(s, i, n);
        if (i >= n) return 0;
        if (s[i] == ']') break;
        if (s[i] != ',') return 0;
        i = js_ws(s, i + 1, n);
    }
    *len = k;
    return 1;
}

/* ----------------------------------------------------------- the file */
static int io_rd(const Vmgs *v, uint64_t off, void *p, size_t n)
{
    if (n > 0xFFFFFFFFu || off > v->io.size || n > v->io.size - off) return 0;
    return v->io.rd(v->io.ctx, off, p, (uint32_t)n);
}

static int io_wr(const Vmgs *v, uint64_t off, const void *p, size_t n)
{
    if (n > 0xFFFFFFFFu || off > v->data_size || n > v->data_size - off) return 0;   /* never the footer */
    return v->io.wr(v->io.ctx, off, p, (uint32_t)n);
}

static int footer_ok(const Vmgs *v)
{
    uint8_t f[SECT];
    return v->io.size >= 3ull * BLK + SECT && v->io.size <= VMGS_FILE_MAX &&
           io_rd(v, v->io.size - SECT, f, SECT) && !memcmp(f, "conectix", 8);
}

static const char ENC_MSG[] =
    "the guest state is encrypted (the VM has a vTPM, and Hyper-V protects the file with a key): MokList "
    "cannot be written into it. Turn the vTPM off for this VM, or let vslop write MokList before the VM's "
    "first boot with a vTPM";

/* ------------------------------------------------------------- version 3 */
static const char *v3_hdr_problem(const uint8_t *h)
{
    if (memcmp(h, "GUESTRTS", 8)) return "no GUESTRTS signature";
    if (le32(h + 8) != 0x00030000u) return "not version 3.0";
    if (le32(h + 20) != V3_HDR) return "a bad header size";
    if (le32(h + 24) < 2 || le32(h + 28) != 1) return "a bad file table place";
    if (le16(h + 32) > 1) return "an unknown encryption";
    if (crc_zeroed(h, V3_HDR, 12) != le32(h + 12)) return "a bad checksum";
    return NULL;
}

/* both headers read; which is active. 1 = ok */
static int v3_pick(const uint8_t h[2][V3_HDR], int *active, char *err, size_t errn)
{
    const char *bad0 = v3_hdr_problem(h[0]), *bad1 = v3_hdr_problem(h[1]);
    if (bad0 && bad1) {
        snprintf(err, errn, "no valid guest state header (%s; %s): an empty guest state? Boot the VM once first", bad0, bad1);
        return 0;
    }
    if (!bad0 && !bad1) {
        uint32_t s0 = le32(h[0] + 16), s1 = le32(h[1] + 16);
        if (s0 == s1 + 1) *active = 0;
        else if (s1 == s0 + 1) *active = 1;
        else { snprintf(err, errn, "the guest state's header sequences %u and %u are not one apart", s0, s1); return 0; }
    } else *active = bad0 ? 1 : 0;
    return 1;
}

static int v3_parse_vars(Vmgs *v, const uint8_t *b, uint32_t n, char *err, size_t errn)
{
    uint32_t at = 0;
    while (at < n) {
        if (n - at < V3_VAR_HDR) break;
        const uint8_t *h = b + at;
        uint32_t len = le32(h + 4);
        uint16_t nb = le16(h + 44), db = le16(h + 46);
        if (le32(h) != 0 || len != V3_VAR_HDR + (uint32_t)nb + db || len > n - at) {
            snprintf(err, errn, "the UEFI variables are damaged (at byte %u)", at);
            return 0;
        }
        if (!name_ok_full(h + V3_VAR_HDR, nb)) {
            snprintf(err, errn, "a UEFI variable's name is not well-formed UTF-16 (at byte %u)", at);
            return 0;
        }
        if (!vars_add(v, h + 28, h + V3_VAR_HDR, nb, le32(h + 8), h + 12, h + V3_VAR_HDR + nb, db)) {
            snprintf(err, errn, "too many UEFI variables, or one twice (at byte %u)", at);
            return 0;
        }
        at += len;
    }
    if (at != n) { snprintf(err, errn, "the UEFI variables end in the middle of one"); return 0; }
    return 1;
}

static int v3_load(Vmgs *v, char *err, size_t errn)
{
    uint8_t h[2][V3_HDR];
    if (!io_rd(v, 0, h[0], V3_HDR) || !io_rd(v, SECT, h[1], V3_HDR)) { snprintf(err, errn, "cannot read the guest state"); return 0; }
    if (!v3_pick((const uint8_t (*)[V3_HDR])h, &v->active3, err, errn)) return 0;
    memcpy(v->hdr3, h[v->active3], V3_HDR);
    if (le16(v->hdr3 + 32)) { snprintf(err, errn, "%s", ENC_MSG); return 0; }
    v->blocks = (uint32_t)(v->data_size / BLK);
    uint32_t ft = le32(v->hdr3 + 24);
    if ((uint64_t)ft + 1 > v->blocks || !io_rd(v, (uint64_t)ft * BLK, v->table, sizeof v->table)) {
        snprintf(err, errn, "cannot read the guest state's file table");
        return 0;
    }
    /* every file inside the data, after the headers' block pair, none overlapping */
    uint64_t r0[V3_NFILES + 1], r1[V3_NFILES + 1];
    unsigned nr = 0;
    r0[nr] = ft; r1[nr++] = (uint64_t)ft + 1;
    for (unsigned i = 1; i < V3_NFILES; i++) {
        const uint8_t *e = v->table + i * V3_ENTRY;
        uint32_t off = le32(e), alloc = le32(e + 4);
        uint64_t valid = le64(e + 8);
        if (!alloc) continue;
        if (off < 2 || (uint64_t)off + alloc > v->blocks || valid > (uint64_t)alloc * BLK) {
            snprintf(err, errn, "the guest state's file %u lies outside the file", i);
            return 0;
        }
        r0[nr] = off; r1[nr++] = (uint64_t)off + alloc;
    }
    for (unsigned i = 0; i < nr; i++)
        for (unsigned k = i + 1; k < nr; k++)
            if (r0[i] < r1[k] && r0[k] < r1[i]) { snprintf(err, errn, "the guest state's files overlap"); return 0; }
    const uint8_t *e = v->table + V3_NVRAM * V3_ENTRY;
    uint32_t alloc = le32(e + 4);
    uint64_t valid = le64(e + 8);
    if (!alloc) { snprintf(err, errn, "the guest state has no UEFI variables yet: boot the VM once first"); return 0; }
    if (le32(e + 44) & 1) { snprintf(err, errn, "%s", ENC_MSG); return 0; }
    if (valid > VMGS_NVRAM_MAX) { snprintf(err, errn, "the UEFI variables are larger than %u bytes", VMGS_NVRAM_MAX); return 0; }
    uint8_t *b = malloc(valid ? (size_t)valid : 1);
    if (!b) { snprintf(err, errn, "out of memory"); return 0; }
    int ok = io_rd(v, (uint64_t)le32(e) * BLK, b, (size_t)valid);
    if (!ok) snprintf(err, errn, "cannot read the UEFI variables");
    else ok = v3_parse_vars(v, b, (uint32_t)valid, err, errn);
    free(b);
    return ok;
}

/* the best-fitting gap of count blocks among the used ranges, or 0 */
static uint32_t v3_alloc(uint64_t *r0, uint64_t *r1, unsigned nr, uint32_t count, uint32_t blocks)
{
    for (unsigned i = 1; i < nr; i++)   /* sort by start */
        for (unsigned j = i; j > 0 && r0[j] < r0[j - 1]; j--) {
            uint64_t a = r0[j], b = r1[j];
            r0[j] = r0[j - 1]; r1[j] = r1[j - 1];
            r0[j - 1] = a; r1[j - 1] = b;
        }
    uint64_t end = 2, best = 0, best_free = 0;
    for (unsigned i = 0; i <= nr; i++) {
        uint64_t next = i < nr ? r0[i] : blocks;
        if (next > end) {
            uint64_t f = next - end;
            if (f >= count && (!best_free || f < best_free)) { best = end; best_free = f; }
        }
        if (i < nr && r1[i] > end) end = r1[i];
    }
    return (uint32_t)best;
}

static int v3_commit(Vmgs *v, char *err, size_t errn)
{
    uint64_t total = 0;
    for (size_t i = 0; i < v->n; i++) total += V3_VAR_HDR + (uint64_t)v->vars[i].name_bytes + v->vars[i].len;
    if (total > VMGS_NVRAM_MAX) { snprintf(err, errn, "the UEFI variables would be larger than %u bytes", VMGS_NVRAM_MAX); return 0; }
    uint32_t nblk = (uint32_t)((total + BLK - 1) / BLK);
    if (!nblk) nblk = 1;
    /* the blocks the current state uses stay untouched */
    uint64_t r0[V3_NFILES + 2], r1[V3_NFILES + 2];
    unsigned nr = 0;
    uint32_t ft = le32(v->hdr3 + 24);
    r0[nr] = ft; r1[nr++] = (uint64_t)ft + 1;
    for (unsigned i = 1; i < V3_NFILES; i++) {
        const uint8_t *e = v->table + i * V3_ENTRY;
        if (le32(e + 4)) { r0[nr] = le32(e); r1[nr++] = (uint64_t)le32(e) + le32(e + 4); }
    }
    uint32_t at_data = v3_alloc(r0, r1, nr, nblk, v->blocks);
    if (!at_data) { snprintf(err, errn, "no free space in the guest state file"); return 0; }
    r0[nr] = at_data; r1[nr++] = (uint64_t)at_data + nblk;
    uint32_t at_table = v3_alloc(r0, r1, nr, 1, v->blocks);
    if (!at_table) { snprintf(err, errn, "no free space in the guest state file"); return 0; }

    uint8_t *blob = calloc(nblk, BLK);
    if (!blob) { snprintf(err, errn, "out of memory"); return 0; }
    size_t o = 0;
    for (size_t i = 0; i < v->n; i++) {
        const VmgsVar *x = &v->vars[i];
        uint8_t *h = blob + o;
        put32(h, 0);
        put32(h + 4, V3_VAR_HDR + (uint32_t)x->name_bytes + x->len);
        put32(h + 8, x->attr);
        memcpy(h + 12, x->ts, 16);
        memcpy(h + 28, x->vendor, 16);
        put16(h + 44, x->name_bytes);
        put16(h + 46, x->len);
        memcpy(h + V3_VAR_HDR, x->name, x->name_bytes);
        memcpy(h + V3_VAR_HDR + x->name_bytes, x->data, x->len);
        o += V3_VAR_HDR + x->name_bytes + x->len;
    }
    uint8_t table[V3_NFILES * V3_ENTRY];
    memcpy(table, v->table, sizeof table);
    uint8_t *e = table + V3_NVRAM * V3_ENTRY;
    memset(e, 0, V3_ENTRY);
    put32(e, at_data); put32(e + 4, nblk); put64(e + 8, total);
    e = table;   /* file 0: the table itself */
    memset(e, 0, V3_ENTRY);
    put32(e, at_table); put32(e + 4, 1); put64(e + 8, sizeof table);
    int ok = io_wr(v, (uint64_t)at_data * BLK, blob, (size_t)nblk * BLK) &&
             io_wr(v, (uint64_t)at_table * BLK, table, sizeof table) && v->io.flush(v->io.ctx);
    free(blob);
    if (!ok) { snprintf(err, errn, "writing the new UEFI variables failed; the guest state is unchanged"); return 0; }
    uint8_t nh[V3_HDR];
    memcpy(nh, v->hdr3, V3_HDR);
    put32(nh + 16, le32(v->hdr3 + 16) + 1);
    put32(nh + 24, at_table);
    put32(nh + 28, 1);
    put32(nh + 12, crc_zeroed(nh, V3_HDR, 12));
    if (!io_wr(v, (uint64_t)(v->active3 ? 0 : 1) * SECT, nh, V3_HDR) || !v->io.flush(v->io.ctx)) {
        snprintf(err, errn, "writing the guest state's header failed");
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------- version 1 */
static int v1_hdr_ok(const uint8_t *h)
{
    return !memcmp(h, "GUESTRTS", 8) && le32(h + 8) == 0x00010000u && le32(h + 20) == V1_HDR &&
           le32(h + 24) == 0x20 && le32(h + 28) < 2 && crc_zeroed(h, V1_HDR, 12) == le32(h + 12);
}

static int v1_find_partition(Vmgs *v, char *err, size_t errn)
{
    uint8_t gh[SECT], type[16];
    guid_parse(V1_PART_TYPE, 36, type);
    if (!io_rd(v, SECT, gh, SECT) || memcmp(gh, "EFI PART", 8)) { snprintf(err, errn, "no GPT in the guest state"); return 0; }
    uint32_t hs = le32(gh + 12);
    if (hs < 92 || hs > SECT || crc_zeroed(gh, hs, 16) != le32(gh + 16)) { snprintf(err, errn, "the guest state's GPT header is damaged"); return 0; }
    uint64_t elba = le64(gh + 72);
    uint32_t count = le32(gh + 80), esize = le32(gh + 84);
    if (esize < 128 || esize % 8 || esize > 4096 || !count || (uint64_t)count * esize > GPT_ENTRIES_MAX ||
        elba > v->data_size / SECT || (uint64_t)count * esize > v->data_size - elba * SECT) {
        snprintf(err, errn, "the guest state's GPT entries lie outside the file");
        return 0;
    }
    size_t all = (size_t)count * esize;
    uint8_t *ent = malloc(all);
    if (!ent) { snprintf(err, errn, "out of memory"); return 0; }
    int ok = io_rd(v, elba * SECT, ent, all) && infl_crc32(0, ent, all) == le32(gh + 88);
    if (!ok) { free(ent); snprintf(err, errn, "the guest state's GPT entries are damaged"); return 0; }
    v->part = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = ent + (size_t)i * esize;
        uint64_t fl = le64(e + 32), ll = le64(e + 40);
        if (memcmp(e, type, 16)) continue;
        if (ll < fl + 2 || ll >= v->data_size / SECT) { free(ent); snprintf(err, errn, "the guest state partition lies outside the file"); return 0; }
        v->part = fl * SECT;
        v->part_bytes = (ll - fl + 1) * SECT;
        break;
    }
    free(ent);
    if (!v->part) { snprintf(err, errn, "no guest runtime state partition in the GPT"); return 0; }
    return 1;
}

/* the variables of one vendor's "Variables" object */
static int v1_vendor_vars(Vmgs *v, const uint8_t guid[16], size_t vars, uint8_t *buf, char *err, size_t errn)
{
    const char *s = v->json;
    size_t n = v->json_n, it = vars;
    JsMember m;
    if (s[vars] != '{') { snprintf(err, errn, "a vendor's Variables is not an object"); return 0; }
    while (js_next(s, n, &it, &m)) {
        char name8[VMGS_NAME_MAX * 2];
        uint8_t name16[VMGS_NAME_MAX];
        size_t nb;
        uint32_t attr, len;
        long kl = js_key(s, &m, name8, sizeof name8);
        size_t at = js_get(s, n, m.val, "Attributes", 0), da = js_get(s, n, m.val, "Data", 0);
        if (kl <= 0 || !u8_to_u16(name8, (size_t)kl, name16, sizeof name16 - 2, &nb)) {
            snprintf(err, errn, "a UEFI variable's name is too long or not well formed");
            return 0;
        }
        name16[nb] = name16[nb + 1] = 0;
        nb += 2;
        if (!at || !da || !js_u32(s, n, at, &attr) || !js_bytes(s, n, da, buf, &len)) {
            snprintf(err, errn, "a UEFI variable has no Attributes number or no Data bytes");
            return 0;
        }
        if (!vars_add(v, guid, name16, nb, attr, NULL, buf, len)) {
            snprintf(err, errn, "too many UEFI variables, or one twice");
            return 0;
        }
        v->vars[v->n - 1].src_start = m.start;
        v->vars[v->n - 1].src_end = m.val_end;
    }
    return 1;
}

static int v1_parse(Vmgs *v, char *err, size_t errn)
{
    const char *s = v->json;
    size_t n = v->json_n, x;
    size_t end = js_value(s, 0, n, 0);
    if (!end || js_ws(s, end, n) != n || s[js_ws(s, 0, n)] != '{') {
        snprintf(err, errn, "the guest state is not JSON vslop can read: %s", "encrypted (a VM with a vTPM?) or damaged");
        return 0;
    }
    x = js_ws(s, 0, n);
    if (!(x = js_get(s, n, x, "Devices", 0)) || !(x = js_get(s, n, x, V1_BIOS_DEVICE, 1)) ||
        !(x = js_get(s, n, x, "States", 0)) || !(x = js_get(s, n, x, "Nvram", 0)) ||
        !(x = js_get(s, n, x, "Vendors", 0)) || s[x] != '{') {
        snprintf(err, errn, "the guest state has no UEFI variables yet: boot the VM once first");
        return 0;
    }
    v->vendors_start = x;
    v->vendors_end = js_value(s, x, n, 0);
    uint8_t *buf = malloc(VMGS_DATA_MAX);
    v->ven = calloc(V1_VENDORS_MAX, sizeof *v->ven);
    if (!buf || !v->ven) { free(buf); snprintf(err, errn, "out of memory"); return 0; }
    size_t it = x;
    JsMember m;
    int ok = 1;
    while (ok && js_next(s, n, &it, &m)) {
        char k[64];
        long kl = js_key(s, &m, k, sizeof k);
        V1Vendor *vd = &v->ven[v->nven];
        if (v->nven >= V1_VENDORS_MAX || kl < 0 || !guid_parse(k, (size_t)kl, vd->guid) || s[m.val] != '{') {
            snprintf(err, errn, "a UEFI vendor is not a GUID with an object, or too many vendors");
            ok = 0;
            break;
        }
        for (size_t i = 0; i < v->nven; i++)
            if (!memcmp(v->ven[i].guid, vd->guid, 16)) { snprintf(err, errn, "a UEFI vendor appears twice"); ok = 0; }
        size_t vars = js_get(s, n, m.val, "Variables", 0);
        if (ok && !vars) { snprintf(err, errn, "a UEFI vendor has no Variables"); ok = 0; }
        if (!ok) break;
        vd->member_start = m.start;
        vd->member_end = m.val_end;
        vd->vars_start = vars;
        vd->vars_end = js_value(s, vars, n, 0);
        v->nven++;
        ok = v1_vendor_vars(v, vd->guid, vars, buf, err, errn);
    }
    free(buf);
    return ok;
}

static int v1_load(Vmgs *v, char *err, size_t errn)
{
    if (!v1_find_partition(v, err, errn)) return 0;
    uint8_t h[2][V1_HDR];
    int ok[2];
    for (int i = 0; i < 2; i++) ok[i] = io_rd(v, v->part + (uint64_t)SECT * (unsigned)i, h[i], V1_HDR) && v1_hdr_ok(h[i]);
    if (!ok[0] && !ok[1]) { snprintf(err, errn, "no valid guest state header"); return 0; }
    v->cur1 = !ok[0] ? 1 : !ok[1] ? 0 : (int32_t)(le32(h[1] + 16) - le32(h[0] + 16)) > 0 ? 1 : 0;
    memcpy(v->hdr1, h[v->cur1], V1_HDR);
    uint64_t sec[2], cnt[2], val[2];
    for (int i = 0; i < 2; i++) {
        sec[i] = le64(v->hdr1 + 32 + 32 * i);
        cnt[i] = le64(v->hdr1 + 40 + 32 * i);
        val[i] = le64(v->hdr1 + 48 + 32 * i);
        if (sec[i] < 2 || !cnt[i] || cnt[i] > v->part_bytes / SECT || sec[i] > v->part_bytes / SECT - cnt[i] ||
            val[i] > cnt[i] * SECT) {
            snprintf(err, errn, "the guest state's slot %d lies outside its partition", i);
            return 0;
        }
    }
    if (sec[0] < sec[1] + cnt[1] && sec[1] < sec[0] + cnt[0]) { snprintf(err, errn, "the guest state's slots overlap"); return 0; }
    uint32_t a = le32(v->hdr1 + 28);
    uint64_t nb = val[a];
    if (nb < 4 || nb % 2 || nb > VMGS_V1_SLOT_MAX) { snprintf(err, errn, "the guest state's slot has a bad size"); return 0; }
    uint8_t *u = malloc((size_t)nb);
    size_t cap = (size_t)nb / 2 * 3 + 1;
    v->json = malloc(cap);
    if (!u || !v->json) { free(u); snprintf(err, errn, "out of memory"); return 0; }
    int r = io_rd(v, v->part + sec[a] * SECT, u, (size_t)nb);
    if (!r) snprintf(err, errn, "cannot read the guest state's slot");
    else if (!(r = u16_to_u8(u, (size_t)nb, 1, v->json, cap, &v->json_n, &v->json_nul)))
        snprintf(err, errn, "the guest state is not well-formed UTF-16 (encrypted, a VM with a vTPM? or damaged)");
    free(u);
    return r && v1_parse(v, err, errn);
}

/* text buffer for the new JSON */
typedef struct { char *p; size_t n, cap; int bad; } Sb;

static void sb_put(Sb *b, const char *s, size_t n)
{
    if (b->bad) return;
    if (n > VMGS_V1_SLOT_MAX || b->n + n + 1 > VMGS_V1_SLOT_MAX) { b->bad = 1; return; }
    if (b->n + n + 1 > b->cap) {
        size_t c = (b->n + n + 1) * 2;
        char *q = realloc(b->p, c);
        if (!q) { b->bad = 1; return; }
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
}
static void sb_puts(Sb *b, const char *s) { sb_put(b, s, strlen(s)); }

static void sb_var(Sb *b, const VmgsVar *x)
{
    char name[VMGS_NAME_MAX * 2], t[16];
    size_t nl;
    int nul;
    if (!u16_to_u8(x->name, x->name_bytes, 1, name, sizeof name, &nl, &nul)) { b->bad = 1; return; }
    sb_put(b, "\"", 1);
    for (size_t i = 0; i < nl; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '"' || c == '\\') { t[0] = '\\'; t[1] = (char)c; sb_put(b, t, 2); }
        else if (c < 0x20) { snprintf(t, sizeof t, "\\u%04x", c); sb_puts(b, t); }
        else sb_put(b, name + i, 1);
    }
    snprintf(t, sizeof t, "%u", x->attr);
    sb_puts(b, "\":{\"Attributes\":");
    sb_puts(b, t);
    sb_puts(b, ",\"Data\":[");
    for (uint32_t i = 0; i < x->len; i++) {
        snprintf(t, sizeof t, i ? ",%u" : "%u", x->data[i]);
        sb_puts(b, t);
    }
    sb_puts(b, "]}");
}

/* a vendor's new Variables object */
static void sb_vars(Sb *b, const Vmgs *v, const uint8_t guid[16])
{
    int first = 1;
    sb_put(b, "{", 1);
    for (size_t i = 0; i < v->n; i++) {
        const VmgsVar *x = &v->vars[i];
        if (memcmp(x->vendor, guid, 16)) continue;
        if (!first) sb_put(b, ",", 1);
        first = 0;
        if (!x->changed && x->src_end) sb_put(b, v->json + x->src_start, x->src_end - x->src_start);
        else sb_var(b, x);
    }
    sb_put(b, "}", 1);
}

static int v1_vendor_changed(const Vmgs *v, const V1Vendor *vd)
{
    if (vd->dirty) return 1;
    for (size_t i = 0; i < v->n; i++)
        if (v->vars[i].changed && !memcmp(v->vars[i].vendor, vd->guid, 16)) return 1;
    return 0;
}

static int v1_commit(Vmgs *v, char *err, size_t errn)
{
    const char *s = v->json;
    Sb b = { NULL, 0, 0, 0 };
    sb_put(&b, s, v->vendors_start);
    sb_put(&b, "{", 1);
    int first = 1;
    for (size_t k = 0; k < v->nven; k++) {
        const V1Vendor *vd = &v->ven[k];
        if (!first) sb_put(&b, ",", 1);
        first = 0;
        if (!v1_vendor_changed(v, vd)) { sb_put(&b, s + vd->member_start, vd->member_end - vd->member_start); continue; }
        sb_put(&b, s + vd->member_start, vd->vars_start - vd->member_start);
        sb_vars(&b, v, vd->guid);
        sb_put(&b, s + vd->vars_end, vd->member_end - vd->vars_end);
    }
    for (size_t i = 0; i < v->n; i++) {   /* vendors new in this state, each once */
        const uint8_t *g = v->vars[i].vendor;
        int known = 0;
        for (size_t k = 0; k < v->nven && !known; k++) known = !memcmp(v->ven[k].guid, g, 16);
        for (size_t j = 0; j < i && !known; j++) known = !memcmp(v->vars[j].vendor, g, 16);
        if (known) continue;
        char gt[37];
        guid_text(g, gt);
        if (!first) sb_put(&b, ",", 1);
        first = 0;
        sb_puts(&b, "\"");
        sb_puts(&b, gt);
        sb_puts(&b, "\":{\"Variables\":");
        sb_vars(&b, v, g);
        sb_puts(&b, "}");
    }
    sb_put(&b, "}", 1);
    sb_put(&b, s + v->vendors_end, v->json_n - v->vendors_end);
    if (b.bad || !b.p) { free(b.p); snprintf(err, errn, "the new guest state is too large"); return 0; }
    size_t end = js_value(b.p, 0, b.n, 0);
    if (!end || js_ws(b.p, end, b.n) != b.n) { free(b.p); snprintf(err, errn, "internal: the new guest state does not parse"); return 0; }

    uint32_t to = le32(v->hdr1 + 28) ^ 1u;
    uint64_t sec = le64(v->hdr1 + 32 + 32 * to), cap = le64(v->hdr1 + 40 + 32 * to) * SECT;
    uint8_t *u = cap <= VMGS_V1_SLOT_MAX ? calloc(1, (size_t)cap) : NULL;
    size_t un = 0;
    if (!u || !u8_to_u16(b.p, b.n, u, (size_t)cap, &un) || (v->json_nul && un + 2 > cap)) {
        free(u); free(b.p);
        snprintf(err, errn, "the new guest state does not fit its slot (%llu bytes)", (unsigned long long)cap);
        return 0;
    }
    free(b.p);
    if (v->json_nul) un += 2;   /* the NUL: calloc's zeros */
    if (!io_wr(v, v->part + sec * SECT, u, (size_t)cap) || !v->io.flush(v->io.ctx)) {
        free(u);
        snprintf(err, errn, "writing the guest state's slot failed; the current state is unchanged");
        return 0;
    }
    free(u);
    uint8_t nh[V1_HDR];
    memcpy(nh, v->hdr1, V1_HDR);
    put32(nh + 16, le32(v->hdr1 + 16) + 1);
    put32(nh + 28, to);
    put64(nh + 48 + 32 * to, un);
    put32(nh + 12, crc_zeroed(nh, V1_HDR, 12));
    if (!io_wr(v, v->part + (uint64_t)SECT * (unsigned)(v->cur1 ^ 1), nh, V1_HDR) || !v->io.flush(v->io.ctx)) {
        snprintf(err, errn, "writing the guest state's header failed");
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------- the API */
static void state_free(Vmgs *v)
{
    vars_free(v);
    free(v->json);
    free(v->ven);
    v->json = NULL;
    v->ven = NULL;
    v->json_n = v->nven = 0;
    v->dirty = 0;
}

/* 1 = v1 (GPT inside), 3 = v3, 0 = neither (err) */
static int detect(const Vmgs *v, char *err, size_t errn)
{
    uint8_t first[2 * SECT];
    if (!footer_ok(v)) { snprintf(err, errn, "not a guest state file (no fixed-VHD footer)"); return 0; }
    if (!io_rd(v, 0, first, sizeof first)) { snprintf(err, errn, "cannot read the guest state"); return 0; }
    if (!memcmp(first + SECT, "EFI PART", 8)) return 1;
    if (!memcmp(first, "GUESTRTS", 8) || !memcmp(first + SECT, "GUESTRTS", 8)) return 3;
    snprintf(err, errn, "not a guest state file (no GUESTRTS header): an empty guest state? Boot the VM once first");
    return 0;
}

static int load(Vmgs *v, char *err, size_t errn)
{
    v->version = detect(v, err, errn);
    if (!v->version) return 0;
    v->data_size = v->io.size - SECT;
    return v->version == 1 ? v1_load(v, err, errn) : v3_load(v, err, errn);
}

int vmgs_encrypted(const VmgsIo *io, char *err, size_t errn)
{
    Vmgs v;
    memset(&v, 0, sizeof v);
    v.io = *io;
    v.version = detect(&v, err, errn);
    v.data_size = io->size - SECT;
    if (v.version == 3) {
        uint8_t h[2][V3_HDR];
        int a;
        if (!io_rd(&v, 0, h[0], V3_HDR) || !io_rd(&v, SECT, h[1], V3_HDR) || !v3_pick((const uint8_t (*)[V3_HDR])h, &a, err, errn))
            return -1;
        if (le16(h[a] + 32)) return 1;
        v.blocks = (uint32_t)(v.data_size / BLK);
        uint32_t ft = le32(h[a] + 24);
        if ((uint64_t)ft + 1 > v.blocks || !io_rd(&v, (uint64_t)ft * BLK, v.table, sizeof v.table)) {
            snprintf(err, errn, "cannot read the guest state's file table");
            return -1;
        }
        return (le32(v.table + V3_NVRAM * V3_ENTRY + 44) & 1) ? 1 : 0;
    }
    if (v.version == 1) {
        /* Hyper-V's v1 format has no encryption field vslop knows: a slot
         * that is not UTF-16 JSON counts as encrypted (fail closed) */
        char e2[256];
        int r = v1_load(&v, e2, sizeof e2);
        if (!r && (strstr(e2, "encrypted") || strstr(e2, "UTF-16"))) { state_free(&v); return 1; }
        state_free(&v);
        if (!r) { snprintf(err, errn, "%s", e2); return -1; }
        return 0;
    }
    return -1;
}

int vmgs_open(Vmgs **out, const VmgsIo *io, char *err, size_t errn)
{
    *out = NULL;
    if (!io || !io->rd || (io->wr && !io->flush)) { snprintf(err, errn, "internal: no reader"); return 0; }
    Vmgs *v = calloc(1, sizeof *v);
    if (!v) { snprintf(err, errn, "out of memory"); return 0; }
    v->io = *io;
    if (!load(v, err, errn)) { state_free(v); free(v); return 0; }
    *out = v;
    return 1;
}

int vmgs_version(const Vmgs *v) { return v->version; }
size_t vmgs_count(const Vmgs *v) { return v->n; }
const VmgsVar *vmgs_at(const Vmgs *v, size_t i) { return i < v->n ? &v->vars[i] : NULL; }

int vmgs_set(Vmgs *v, const uint8_t vendor[16], const uint8_t *name, size_t nb, uint32_t attr,
             const uint8_t *data, uint32_t len, char *err, size_t errn)
{
    if (!name_ok_full(name, nb)) { snprintf(err, errn, "a UEFI variable name must be UTF-16 with one NUL at its end, at most %u bytes", VMGS_NAME_MAX); return 0; }
    if (data && len > VMGS_DATA_MAX) { snprintf(err, errn, "a UEFI variable holds at most %u bytes", VMGS_DATA_MAX); return 0; }
    long i = vmgs_find(v, vendor, name, nb);
    if (!data) {
        if (i < 0) return 1;
        VmgsVar *x = &v->vars[i];
        for (size_t k = 0; k < v->nven; k++) if (!memcmp(v->ven[k].guid, vendor, 16)) v->ven[k].dirty = 1;
        free(x->name);
        free(x->data);
        memmove(x, x + 1, (v->n - (size_t)i - 1) * sizeof *x);
        v->n--;
        v->dirty = 1;
        return 1;
    }
    if (i >= 0) {
        VmgsVar *x = &v->vars[i];
        if (x->attr == attr && x->len == len && !memcmp(x->data, data, len)) return 1;
        uint8_t *d = malloc(len ? len : 1);
        if (!d) { snprintf(err, errn, "out of memory"); return 0; }
        memcpy(d, data, len);
        free(x->data);
        x->data = d;
        x->len = len;
        x->attr = attr;
        x->changed = 1;
        v->dirty = 1;
        return 1;
    }
    if (!vars_add(v, vendor, name, nb, attr, NULL, data, len)) { snprintf(err, errn, "too many UEFI variables (or out of memory)"); return 0; }
    v->vars[v->n - 1].changed = 1;
    v->dirty = 1;
    return 1;
}

int vmgs_commit(Vmgs *v, int *changed, char *err, size_t errn)
{
    *changed = 0;
    if (!v->dirty) return 1;
    if (!v->io.wr) { snprintf(err, errn, "internal: the guest state was opened read-only"); return 0; }
    int ok = v->version == 1 ? v1_commit(v, err, errn) : v3_commit(v, err, errn);
    if (!ok) return 0;
    *changed = 1;
    state_free(v);
    char e2[256];
    if (!load(v, e2, sizeof e2)) {   /* read back what was written */
        snprintf(err, errn, "the guest state does not read back after writing: %s", e2);
        return 0;
    }
    return 1;
}

void vmgs_close(Vmgs *v)
{
    if (!v) return;
    state_free(v);
    free(v);
}
