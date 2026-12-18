/* SPDX-License-Identifier: GPL-2.0-or-later */
/* agent_proto.c - see agent_proto.h. */
#include "ctl/agent_proto.h"
#include <string.h>

const char *agp_err_text(uint32_t e)
{
    switch (e) {
    case AGP_E_OK: return "ok";
    case AGP_E_REFUSED: return "not allowed";
    case AGP_E_NAME: return "bad file name";
    case AGP_E_TOO_BIG: return "too big";
    case AGP_E_NOSPACE: return "not enough disk space";
    case AGP_E_IO: return "read or write error";
    case AGP_E_PROTO: return "protocol error";
    case AGP_E_BUSY: return "busy";
    case AGP_E_CANCELLED: return "cancelled";
    default: return "unknown error";
    }
}

void agp_put_hdr(uint8_t *out, uint16_t type, uint32_t len)
{
    agp_p16(out, AGP_MAGIC);
    agp_p16(out + 2, type);
    agp_p32(out + 4, len);
}

/* ------------------------------------------------------------ decoder */
void agp_dec_init(AgpDec *d, uint8_t *body)
{
    memset(d, 0, sizeof *d);
    d->body = body;
}

size_t agp_dec_feed(AgpDec *d, const uint8_t *p, size_t n)
{
    size_t used = 0;
    if (d->bad || d->ready) return 0;
    while (used < n) {
        if (d->hn < AGP_HDR) {
            size_t k = AGP_HDR - d->hn;
            if (k > n - used) k = n - used;
            memcpy(d->hdr + d->hn, p + used, k);
            d->hn += (uint32_t)k;
            used += k;
            if (d->hn < AGP_HDR) return used;
            d->type = agp_g16(d->hdr + 2);
            d->len = agp_g32(d->hdr + 4);
            d->got = 0;
            if (agp_g16(d->hdr) != AGP_MAGIC || d->len > AGP_BODY_MAX || d->type == 0) { d->bad = 1; return used; }
        }
        size_t k = d->len - d->got;
        if (k > n - used) k = n - used;
        if (k) memcpy(d->body + d->got, p + used, k);
        d->got += (uint32_t)k;
        used += k;
        if (d->got == d->len) { d->ready = 1; return used; }
    }
    return used;
}

void agp_dec_next(AgpDec *d)
{
    d->ready = 0;
    d->hn = 0;
    d->len = d->got = 0;
}

int agp_dec_busy(const AgpDec *d) { return d->hn != 0 || d->ready; }

/* ------------------------------------------------------------ bodies */
int agp_parse_hello(const uint8_t *b, uint32_t n, uint16_t *ver, uint32_t *caps, char name[AGP_AGENT_NAME_MAX + 1])
{
    if (n < 8) return 0;
    *ver = agp_g16(b);
    *caps = agp_g32(b + 4);
    uint32_t k = n - 8;
    if (k > AGP_AGENT_NAME_MAX) k = AGP_AGENT_NAME_MAX;
    /* the name is for display only: printable ASCII kept, the rest '?' */
    for (uint32_t i = 0; i < k; i++) name[i] = b[8 + i] >= 0x20 && b[8 + i] < 0x7F ? (char)b[8 + i] : '?';
    name[k] = 0;
    return 1;
}

int agp_parse_file_start(const uint8_t *b, uint32_t n, uint32_t *id, uint64_t *size,
                         const uint8_t **name, uint32_t *name_len)
{
    if (n < 16 + 1 || n - 16 > AGP_NAME_MAX) return 0;
    *id = agp_g32(b);
    *size = agp_g64(b + 8);
    *name = b + 16;
    *name_len = n - 16;
    return 1;
}

int agp_parse_id(const uint8_t *b, uint32_t n, uint32_t *id)
{
    if (n != 4) return 0;
    *id = agp_g32(b);
    return 1;
}

int agp_parse_done(const uint8_t *b, uint32_t n, uint32_t *id, uint32_t *status)
{
    if (n != 8) return 0;
    *id = agp_g32(b);
    *status = agp_g32(b + 4);
    return 1;
}

/* ------------------------------------------------------------ text */
/* The code point at p (n bytes left): its length, 0 = not valid UTF-8. */
static size_t agp_utf8_one(const uint8_t *p, size_t n, uint32_t *cp)
{
    uint8_t c = p[0];
    size_t len;
    uint32_t v, min;
    if (c < 0x80) { *cp = c; return 1; }
    if (c >= 0xC2 && c <= 0xDF) { len = 2; v = c & 0x1Fu; min = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; v = c & 0x0Fu; min = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; v = c & 0x07u; min = 0x10000; }
    else return 0;
    if (len > n) return 0;
    for (size_t i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        v = v << 6 | (p[i] & 0x3Fu);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 0;
    *cp = v;
    return len;
}

int agp_utf8_ok(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t k = agp_utf8_one(p + i, n - i, &cp);
        if (!k || cp == 0) return 0;
        i += k;
    }
    return 1;
}

/* Characters that become '_' in a file name. */
static int agp_name_bad_cp(uint32_t cp)
{
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0)) return 1;          /* control characters */
    if (cp < 0x80 && strchr("/\\:*?\"<>|", (int)cp)) return 1;                    /* separators, Windows' forbidden set */
    if (cp == 0x200E || cp == 0x200F || (cp >= 0x202A && cp <= 0x202E) ||          /* bidirectional controls: */
        (cp >= 0x2066 && cp <= 0x2069)) return 1;                                  /* "gpj.exe" shown as "exe.jpg" */
    if (cp == 0xFEFF) return 1;                                                   /* zero-width no-break space */
    return 0;
}

static int agp_upper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
/* Windows' reserved device names, with or without an extension. */
static int agp_name_reserved(const char *s, size_t n)
{
    static const char *const res[] = { "CON", "PRN", "AUX", "NUL" };
    size_t stem = 0;
    while (stem < n && s[stem] != '.') stem++;
    while (stem && s[stem - 1] == ' ') stem--;     /* "CON .txt" is CON too */
    for (size_t i = 0; i < 4; i++)
        if (stem == 3 && agp_upper(s[0]) == res[i][0] && agp_upper(s[1]) == res[i][1] && agp_upper(s[2]) == res[i][2])
            return 1;
    if (stem == 4 && ((agp_upper(s[0]) == 'C' && agp_upper(s[1]) == 'O' && agp_upper(s[2]) == 'M') ||
                      (agp_upper(s[0]) == 'L' && agp_upper(s[1]) == 'P' && agp_upper(s[2]) == 'T')) &&
        s[3] >= '0' && s[3] <= '9')
        return 1;
    /* COM and LPT with superscript digits (U+00B9, U+00B2, U+00B3) */
    if (stem == 5 && (uint8_t)s[3] == 0xC2 && ((uint8_t)s[4] == 0xB9 || (uint8_t)s[4] == 0xB2 || (uint8_t)s[4] == 0xB3) &&
        ((agp_upper(s[0]) == 'C' && agp_upper(s[1]) == 'O' && agp_upper(s[2]) == 'M') ||
         (agp_upper(s[0]) == 'L' && agp_upper(s[1]) == 'P' && agp_upper(s[2]) == 'T')))
        return 1;
    return 0;
}

size_t agp_name_clean(const uint8_t *in, size_t n, char out[AGP_NAME_OUT + 1])
{
    char tmp[AGP_NAME_MAX * 3 + 1];
    size_t o = 0;
    if (n == 0 || n > AGP_NAME_MAX) return 0;
    if (memchr(in, 0, n)) return 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t k = agp_utf8_one(in + i, n - i, &cp);
        if (!k) return 0;                                    /* not UTF-8: refused, not guessed */
        if (agp_name_bad_cp(cp)) tmp[o++] = '_';
        else { memcpy(tmp + o, in + i, k); o += k; }
        i += k;
    }
    /* leading spaces; trailing dots and spaces (Windows drops them, so
     * "a.exe." would become "a.exe" on disk) */
    size_t s = 0;
    while (s < o && tmp[s] == ' ') s++;
    while (o > s && (tmp[o - 1] == '.' || tmp[o - 1] == ' ')) o--;
    size_t len = o - s;
    if (len == 0) return 0;                                  /* also "." and ".." */
    int pre = agp_name_reserved(tmp + s, len);
    size_t room = AGP_NAME_OUT - (pre ? 1 : 0);
    if (len > room) {
        /* cut at a character boundary, keeping the extension when short */
        const char *dot = NULL;
        for (size_t i = len; i > 0; i--) if (tmp[s + i - 1] == '.') { dot = tmp + s + i - 1; break; }
        size_t ext = dot ? (size_t)(tmp + s + len - dot) : 0;
        if (ext > 16 || ext == len) ext = 0;
        size_t keep = room - ext;
        while (keep && ((uint8_t)tmp[s + keep] & 0xC0) == 0x80) keep--;
        memmove(tmp + s + keep, tmp + s + len - ext, ext);
        len = keep + ext;
        while (len && (tmp[s + len - 1] == '.' || tmp[s + len - 1] == ' ')) len--;
        if (!len) return 0;
    }
    size_t w = 0;
    if (pre) out[w++] = '_';
    memcpy(out + w, tmp + s, len);
    w += len;
    out[w] = 0;
    return w;
}

size_t agp_name_variant(const char *name, int k, char *out, size_t cap)
{
    size_t n = strlen(name), stem = n;
    if (k < 1 || k > 99) return 0;
    for (size_t i = n; i > 1; i--) if (name[i - 1] == '.') { stem = i - 1; break; }   /* ".bashrc": no extension */
    char num[8];
    size_t nn = 0;
    num[nn++] = ' '; num[nn++] = '(';
    if (k >= 10) num[nn++] = (char)('0' + k / 10);
    num[nn++] = (char)('0' + k % 10);
    num[nn++] = ')';
    if (n + nn + 1 > cap) return 0;
    memcpy(out, name, stem);
    memcpy(out + stem, num, nn);
    memcpy(out + stem + nn, name + stem, n - stem);
    out[n + nn] = 0;
    return n + nn;
}
