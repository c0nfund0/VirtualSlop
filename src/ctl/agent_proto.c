/* SPDX-License-Identifier: GPL-3.0-or-later */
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
    case AGP_E_LIMIT: return "too many files";
    case AGP_E_SAVING: return "stopped: the receiving VM is being saved";
    case AGP_E_GONE: return "that VM is not available";
    case AGP_E_OFF: return "sending to other VMs is off for this VM";
    case AGP_E_STALLED: return "no progress, given up";
    case AGP_E_NOAGENT: return "the guest tools are not running in that VM";
    case AGP_E_OLD: return "the guest tools in that VM are too old";
    case AGP_E_PAUSED: return "that VM is paused";
    case AGP_E_RATE: return "too many transfers in a short time";
    default: return "unknown error";
    }
}

const char *agp_reply_text(uint32_t r)
{
    switch (r) {
    case AGP_R_OK: return "done";
    case AGP_R_UNKNOWN: return "the guest agent does not know this request (update the guest tools)";
    case AGP_R_DENIED: return "the guest agent is not allowed to do this";
    case AGP_R_FAILED: return "it failed in the guest";
    case AGP_R_BAD: return "the guest agent refused the request as malformed";
    default: return "unknown answer";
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

int agp_parse_drop(uint16_t type, const uint8_t *b, uint32_t n, uint32_t *batch, uint32_t *files)
{
    if (n != 8 || (type != AGP_DROP_BEGIN && type != AGP_DROP_END)) return 0;
    *batch = agp_g32(b);
    *files = agp_g32(b + 4);
    if (!*batch || *files > AGP_DROP_FILES_MAX || (type == AGP_DROP_BEGIN && !*files)) return 0;
    return 1;
}

/* ------------------------------------------------------------ the guest's windows */
int agp_parse_winlist(const uint8_t *b, uint32_t n, AgpWinList *out)
{
    if (n < 12 || n > AGP_WINLIST_MAX) return 0;
    uint32_t cnt = agp_g16(b + 8);
    out->seq = agp_g32(b);
    out->sw = agp_g16(b + 4); out->sh = agp_g16(b + 6);
    if (cnt > AGP_WIN_MAX || n != 12 + 16 * cnt || agp_g16(b + 10) != 0) return 0;
    if (!out->sw || !out->sh || out->sw > AGP_WIN_SCREEN_MAX || out->sh > AGP_WIN_SCREEN_MAX) return 0;
    out->n = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *p = b + 12 + 16 * i;
        /* 64-bit edges: x + w cannot wrap */
        int64_t x0 = (int32_t)agp_g32(p), y0 = (int32_t)agp_g32(p + 4);
        int64_t x1 = x0 + (int64_t)agp_g32(p + 8), y1 = y0 + (int64_t)agp_g32(p + 12);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > out->sw) x1 = out->sw;
        if (y1 > out->sh) y1 = out->sh;
        if (x1 <= x0 || y1 <= y0) continue;                 /* empty or off the screen */
        AgpRect *r = &out->r[out->n++];
        r->x = (int32_t)x0; r->y = (int32_t)y0; r->w = (uint32_t)(x1 - x0); r->h = (uint32_t)(y1 - y0);
    }
    return 1;
}
uint32_t agp_put_winlist(uint8_t *out, uint32_t cap, const AgpWinList *l)
{
    uint32_t cnt = l->n > AGP_WIN_MAX ? AGP_WIN_MAX : l->n, len = 12 + 16 * cnt;
    if (cap < len) return 0;
    agp_p32(out, l->seq); agp_p16(out + 4, l->sw); agp_p16(out + 6, l->sh); agp_p16(out + 8, cnt); agp_p16(out + 10, 0);
    for (uint32_t i = 0; i < cnt; i++) {
        uint8_t *p = out + 12 + 16 * i;
        agp_p32(p, (uint32_t)l->r[i].x); agp_p32(p + 4, (uint32_t)l->r[i].y); agp_p32(p + 8, l->r[i].w); agp_p32(p + 12, l->r[i].h);
    }
    return len;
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

static int agp_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (agp_upper((uint8_t)*a) != agp_upper((uint8_t)*b)) return 0;
    return !*a && !*b;
}
size_t agp_name_defuse(char *name, size_t cap)
{
    /* the types Explorer parses for an icon or a target while listing a
     * folder, or runs from a folder's own settings */
    static const char *const ext[] = { "lnk", "url", "scf", "library-ms", "searchConnector-ms", "website",
                                       "appref-ms", "theme", "themepack", "pif", "desklink", "mapimail", NULL };
    static const char *const whole[] = { "desktop.ini", "autorun.inf", "folder.htt", NULL };
    size_t n = strlen(name);
    const char *dot = strrchr(name, '.');
    int bad = 0;
    for (int i = 0; whole[i] && !bad; i++) bad = agp_ieq(name, whole[i]);
    for (int i = 0; ext[i] && dot && !bad; i++) bad = agp_ieq(dot + 1, ext[i]);
    if (!bad) return n;
    if (n + 2 > cap) return 0;
    name[n] = '_'; name[n + 1] = 0;
    return n + 1;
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

/* ------------------------------------------------------------ trees */
size_t agp_path_clean(const uint8_t *in, size_t n, char out[AGP_PATH_MAX + 1])
{
    size_t o = 0, i = 0;
    if (n == 0 || n > AGP_PATH_MAX) return 0;
    for (uint32_t depth = 0; ; depth++) {
        size_t e = i;
        while (e < n && in[e] != '/') e++;
        char part[AGP_NAME_OUT + 2];
        if (depth == AGP_PATH_DEPTH || !agp_name_clean(in + i, e - i, part)) return 0;   /* also an empty part, "." and ".." */
        size_t k = agp_name_defuse(part, sizeof part);
        if (k > AGP_NAME_OUT) {                                  /* the '_' made it one too long: drop the character before */
            char *dot = strrchr(part, '.');                      /* the ending, so that the '_' always stays */
            size_t at = dot ? (size_t)(dot - part) : 0, c = at;
            if (!at) return 0;
            do c--; while (c && ((uint8_t)part[c] & 0xC0) == 0x80);
            memmove(part + c, dot, k - at + 1);
            k -= at - c;
        }
        if (!k || o + (o ? 1 : 0) + k > AGP_PATH_MAX) return 0;
        if (o) out[o++] = '/';
        memcpy(out + o, part, k);
        o += k;
        if (e == n) break;
        i = e + 1;
    }
    out[o] = 0;
    return o;
}

size_t agp_label_clean(const uint8_t *in, size_t n, char out[AGP_LABEL_MAX + 1])
{
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        uint32_t cp = 0;
        size_t k = agp_utf8_one(in + i, n - i, &cp);
        /* of ASCII only the control characters: ':' or '*' may be in a name to show */
        int bad = !k || cp < 0x20 || (cp < 0x80 ? cp == 0x7F : agp_name_bad_cp(cp)) || cp == 0x2028 || cp == 0x2029;
        size_t w = bad ? 1 : k;
        if (!o && cp == ' ') { i++; continue; }
        if (o + w > AGP_LABEL_MAX) break;
        if (bad) out[o] = '_';
        else memcpy(out + o, in + i, k);
        o += w;
        i += k ? k : 1;
    }
    while (o && out[o - 1] == ' ') o--;
    out[o] = 0;
    return o;
}

int agp_parse_xfer_begin(const uint8_t *b, uint32_t n, AgpXferBegin *out)
{
    if (n < 24 || n - 24 > AGP_LABEL_MAX || agp_g32(b + 12) != 0) return 0;
    out->id = agp_g32(b);
    out->target = agp_g32(b + 4);
    out->entries = agp_g32(b + 8);
    out->bytes = agp_g64(b + 16);
    agp_label_clean(b + 24, n - 24, out->name);
    return out->id && out->entries && out->entries <= AGP_XFER_ENTRIES_MAX && out->bytes <= AGP_XFER_BYTES_MAX;
}
uint32_t agp_put_xfer_begin(uint8_t *out, uint32_t cap, const AgpXferBegin *b)
{
    uint32_t k = (uint32_t)strlen(b->name);
    if (k > AGP_LABEL_MAX || cap < 24 + k) return 0;
    agp_p32(out, b->id); agp_p32(out + 4, b->target); agp_p32(out + 8, b->entries); agp_p32(out + 12, 0);
    agp_p64(out + 16, b->bytes);
    memcpy(out + 24, b->name, k);
    return 24 + k;
}

int agp_parse_xfer_entry(const uint8_t *b, uint32_t n, AgpXferEntry *out)
{
    if (n < 16 + 1 || n - 16 > AGP_PATH_MAX || b[5] || b[6] || b[7]) return 0;
    out->id = agp_g32(b);
    out->kind = b[4];
    out->size = agp_g64(b + 8);
    out->path = b + 16;
    out->path_len = n - 16;
    if (out->kind != AGP_KIND_FILE && !(out->kind == AGP_KIND_DIR && out->size == 0)) return 0;
    return out->size <= AGP_XFER_BYTES_MAX;
}
uint32_t agp_put_xfer_entry(uint8_t *out, uint32_t cap, uint32_t id, uint32_t kind, uint64_t size, const char *path)
{
    size_t k = strlen(path);
    if (!k || k > AGP_PATH_MAX || cap < 16 + k) return 0;
    agp_p32(out, id); agp_p32(out + 4, kind); agp_p64(out + 8, size);
    memcpy(out + 16, path, k);
    return 16 + (uint32_t)k;
}

int agp_parse_xfer_data(const uint8_t *b, uint32_t n, uint32_t *id, const uint8_t **data, uint32_t *len)
{
    if (n < 4 + 1 || n - 4 > AGP_CHUNK) return 0;
    *id = agp_g32(b);
    *data = b + 4;
    *len = n - 4;
    return 1;
}
int agp_parse_xfer_end(const uint8_t *b, uint32_t n, uint32_t *id, uint32_t *cancelled)
{
    return agp_parse_done(b, n, id, cancelled) && *cancelled <= 1;
}
int agp_parse_xfer_credit(const uint8_t *b, uint32_t n, uint32_t *id, uint32_t *bytes)
{
    return agp_parse_done(b, n, id, bytes) && *bytes && *bytes <= AGP_XFER_WINDOW;
}
int agp_parse_xfer_status(const uint8_t *b, uint32_t n, uint32_t *id, uint32_t *status, uint32_t *files)
{
    if (n != 12) return 0;
    *id = agp_g32(b);
    *status = agp_g32(b + 4);
    *files = agp_g32(b + 8);
    return *files <= AGP_XFER_ENTRIES_MAX;
}

uint32_t agp_xfer_cost(uint16_t type, uint32_t body_len)
{
    return type == AGP_XFER_ENTRY ? AGP_XFER_ENTRY_COST : type == AGP_XFER_DATA ? AGP_HDR + body_len : 0;
}
void agp_xfer_start(AgpXferIn *x, const AgpXferBegin *b)
{
    memset(x, 0, sizeof *x);
    x->id = b->id;
    x->entries = b->entries;
    x->bytes = b->bytes;
}
uint32_t agp_xfer_grant(AgpXferIn *x, uint32_t more)
{
    if (more > AGP_XFER_WINDOW - x->credit) more = AGP_XFER_WINDOW - x->credit;
    x->credit += more;
    return more;
}
static int agp_xfer_pay(AgpXferIn *x, uint32_t cost)
{
    if (cost > x->credit) return 0;
    x->credit -= cost;
    return 1;
}
uint32_t agp_xfer_take_entry(AgpXferIn *x, uint32_t body_len, const AgpXferEntry *e)
{
    if (!agp_xfer_pay(x, agp_xfer_cost(AGP_XFER_ENTRY, body_len))) return AGP_E_PROTO;
    if (x->left || x->entries_got == x->entries || e->size > x->bytes - x->bytes_got) return AGP_E_PROTO;
    x->entries_got++;
    x->left = e->size;
    if (e->kind == AGP_KIND_FILE && !e->size) x->files++;
    return AGP_E_OK;
}
uint32_t agp_xfer_take_data(AgpXferIn *x, uint32_t body_len, uint32_t len)
{
    if (!agp_xfer_pay(x, agp_xfer_cost(AGP_XFER_DATA, body_len))) return AGP_E_PROTO;
    if (!len || len > x->left) return AGP_E_PROTO;
    x->left -= len;
    x->bytes_got += len;
    if (!x->left) x->files++;
    return AGP_E_OK;
}
uint32_t agp_xfer_take_end(const AgpXferIn *x)
{
    return !x->left && x->entries_got == x->entries && x->bytes_got == x->bytes ? AGP_E_OK : AGP_E_PROTO;
}

int agp_parse_targets(const uint8_t *b, uint32_t n, uint32_t *id, uint32_t *status, AgpTargets *out)
{
    if (n < 8 || n > AGP_TARGETS_BODY_MAX) return 0;
    *id = agp_g32(b);
    *status = agp_g16(b + 4);
    uint32_t cnt = agp_g16(b + 6), i = 8;
    if (cnt > AGP_TARGETS_MAX) return 0;
    for (uint32_t k = 0; k < cnt; k++) {
        if (n - i < 6) return 0;
        uint32_t len = b[i + 5];
        AgpTarget *t = &out->t[k];
        t->target = agp_g32(b + i);
        t->state = b[i + 4];
        i += 6;
        if (!t->target || !len || len > AGP_LABEL_MAX || len > n - i) return 0;
        if (!agp_label_clean(b + i, len, t->name)) memcpy(t->name, "?", 2);
        i += len;
    }
    out->n = cnt;
    return i == n;
}
uint32_t agp_put_targets(uint8_t *out, uint32_t cap, uint32_t id, uint32_t status, const AgpTargets *l)
{
    uint32_t cnt = l->n > AGP_TARGETS_MAX ? AGP_TARGETS_MAX : l->n, i = 8;
    if (cap < 8) return 0;
    agp_p32(out, id); agp_p16(out + 4, status); agp_p16(out + 6, cnt);
    for (uint32_t k = 0; k < cnt; k++) {
        const AgpTarget *t = &l->t[k];
        uint32_t len = (uint32_t)strlen(t->name);
        if (!len || len > AGP_LABEL_MAX || cap - i < 6 + len) return 0;
        agp_p32(out + i, t->target); out[i + 4] = (uint8_t)t->state; out[i + 5] = (uint8_t)len;
        memcpy(out + i + 6, t->name, len);
        i += 6 + len;
    }
    return i;
}

/* ------------------------------------------------------------ interfaces */
static char agp_name_char(uint8_t c) { return c > 0x20 && c < 0x7F && c != ';' ? (char)c : '_'; }

int agp_parse_info(const uint8_t *b, uint32_t n, uint32_t *id, AgpIfList *out)
{
    uint32_t i = 5;
    if (n < 5 || n > AGP_INFO_MAX || b[4] > AGP_IFS) return 0;
    memset(out, 0, sizeof *out);
    *id = agp_g32(b);
    out->n = b[4];
    for (uint32_t k = 0; k < out->n; k++) {
        AgpIf *f = &out->ifs[k];
        if (n - i < 1) return 0;
        uint32_t nl = b[i++];
        if (nl < 1 || nl > AGP_IFNAME_MAX || n - i < nl + 1u) return 0;
        for (uint32_t j = 0; j < nl; j++) f->name[j] = agp_name_char(b[i + j]);
        f->name[nl] = 0;
        i += nl;
        uint32_t ml = b[i++];
        if ((ml != 0 && ml != 6) || n - i < ml + 1u) return 0;
        if (ml) { memcpy(f->mac, b + i, 6); f->has_mac = 1; }
        i += ml;
        f->naddr = b[i++];
        if (f->naddr > AGP_IF_ADDRS) return 0;
        for (uint32_t j = 0; j < f->naddr; j++) {
            AgpAddr *a = &f->addr[j];
            if (n - i < 2) return 0;
            a->family = b[i]; a->prefix = b[i + 1];
            uint32_t al = a->family == 4 ? 4u : a->family == 6 ? 16u : 0u;
            if (!al || a->prefix > al * 8u || n - i - 2u < al) return 0;
            memcpy(a->a, b + i + 2, al);
            i += 2u + al;
        }
    }
    return i == n;
}

uint32_t agp_put_info(uint8_t *out, uint32_t cap, uint32_t id, const AgpIfList *l)
{
    uint32_t cnt = l->n > AGP_IFS ? AGP_IFS : l->n, o = 5;
    if (cap < 5) return 0;
    agp_p32(out, id);
    out[4] = (uint8_t)cnt;
    for (uint32_t k = 0; k < cnt; k++) {
        const AgpIf *f = &l->ifs[k];
        size_t nl = strnlen(f->name, AGP_IFNAME_MAX);
        uint32_t na = f->naddr > AGP_IF_ADDRS ? AGP_IF_ADDRS : f->naddr;
        if (!nl) { nl = 1; }
        if (cap - o < 1u + nl + 7u + 1u) return 0;
        out[o++] = (uint8_t)nl;
        if (f->name[0]) memcpy(out + o, f->name, nl); else out[o] = '?';
        o += (uint32_t)nl;
        out[o++] = f->has_mac ? 6 : 0;
        if (f->has_mac) { memcpy(out + o, f->mac, 6); o += 6; }
        out[o++] = (uint8_t)na;
        for (uint32_t j = 0; j < na; j++) {
            const AgpAddr *a = &f->addr[j];
            uint32_t al = a->family == 6 ? 16u : 4u;
            if (cap - o < 2u + al) return 0;
            out[o++] = a->family == 6 ? 6 : 4;
            out[o++] = a->prefix;
            memcpy(out + o, a->a, al);
            o += al;
        }
    }
    return o;
}

size_t agp_fmt_addr(const AgpAddr *a, char *out, size_t cap)
{
    static const char hx[] = "0123456789abcdef";
    char t[64];
    size_t o = 0;
    if (a->family == 4) {
        for (int i = 0; i < 4; i++) {
            unsigned v = a->a[i];
            if (i) t[o++] = '.';
            if (v >= 100) t[o++] = (char)('0' + v / 100);
            if (v >= 10) t[o++] = (char)('0' + v / 10 % 10);
            t[o++] = (char)('0' + v % 10);
        }
    } else {
        uint16_t g[8];
        for (int i = 0; i < 8; i++) g[i] = (uint16_t)(a->a[2 * i] << 8 | a->a[2 * i + 1]);
        int best = -1, bestn = 1;            /* the longest run of zero groups, at least two */
        for (int i = 0; i < 8;) {
            if (g[i]) { i++; continue; }
            int j = i;
            while (j < 8 && !g[j]) j++;
            if (j - i > bestn) { best = i; bestn = j - i; }
            i = j;
        }
        for (int i = 0; i < 8; i++) {
            if (i == best) { t[o++] = ':'; t[o++] = ':'; i += bestn - 1; continue; }
            if (i && !(best >= 0 && i == best + bestn)) t[o++] = ':';
            int started = 0;
            for (int s = 12; s >= 0; s -= 4) {
                unsigned d = g[i] >> s & 15u;
                if (d || started || s == 0) { t[o++] = hx[d]; started = 1; }
            }
        }
    }
    t[o++] = '/';
    unsigned p = a->prefix;
    if (p >= 100) t[o++] = (char)('0' + p / 100);
    if (p >= 10) t[o++] = (char)('0' + p / 10 % 10);
    t[o++] = (char)('0' + p % 10);
    if (!cap) return 0;
    if (o >= cap) o = cap - 1;
    memcpy(out, t, o);
    out[o] = 0;
    return o;
}

size_t agp_fmt_ifs(const AgpIfList *l, char *out, size_t cap)
{
    static const char hx[] = "0123456789abcdef";
    size_t o = 0;
    if (!cap) return 0;
    out[0] = 0;
    if (!l->n) { if (cap > 4) { memcpy(out, "none", 5); return 4; } return 0; }
    for (uint32_t k = 0; k < l->n && k < AGP_IFS; k++) {
        const AgpIf *f = &l->ifs[k];
        char t[AGP_IFNAME_MAX + 24 + AGP_IF_ADDRS * 48];
        size_t n = 0, nl = strnlen(f->name, AGP_IFNAME_MAX);
        if (k) { t[n++] = ';'; t[n++] = ' '; }
        for (size_t j = 0; j < nl; j++) t[n++] = agp_name_char((uint8_t)f->name[j]);
        t[n++] = ' ';
        if (f->has_mac) {
            for (int j = 0; j < 6; j++) { if (j) t[n++] = ':'; t[n++] = hx[f->mac[j] >> 4]; t[n++] = hx[f->mac[j] & 15]; }
        } else t[n++] = '-';
        for (uint32_t j = 0; j < f->naddr && j < AGP_IF_ADDRS; j++) {
            t[n++] = ' ';
            n += agp_fmt_addr(&f->addr[j], t + n, sizeof t - n);
        }
        if (o + n + 5 > cap) {                 /* room for " ..." and the NUL */
            if (o + 5 <= cap) { memcpy(out + o, " ...", 4); o += 4; }
            break;
        }
        memcpy(out + o, t, n);
        o += n;
    }
    out[o] = 0;
    return o;
}

int agp_parse_reply(const uint8_t *b, uint32_t n, uint32_t *id, uint16_t *type, uint16_t *status)
{
    if (n != 8) return 0;
    *id = agp_g32(b);
    *type = agp_g16(b + 4);
    *status = agp_g16(b + 6);
    return 1;
}
