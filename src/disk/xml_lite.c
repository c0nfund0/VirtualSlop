/* SPDX-License-Identifier: GPL-3.0-or-later */
/* xml_lite.c - see xml_lite.h. */
#include "disk/xml_lite.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p, *end, *start;
    char *err; size_t errn;
    char stack[XML_DEPTH][XML_NAME];
    char text[XML_DEPTH][XML_TEXT + 1];
    size_t tlen[XML_DEPTH];
    int cut[XML_DEPTH];
    int depth, roots;
    XmlAttr attrs[XML_ATTRS];
} XmlCtx;

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 2, 3)))
#elif defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static int xl_fail(XmlCtx *x, const char *fmt, ...);
static int xl_fail(XmlCtx *x, const char *fmt, ...)
{
    int line = 1;
    for (const char *q = x->start; q < x->p && q < x->end; q++) line += *q == '\n';
    char m[300];
    va_list a;
    va_start(a, fmt);
    vsnprintf(m, sizeof m, fmt, a);
    va_end(a);
    snprintf(x->err, x->errn, "line %d: %s", line, m);
    return 0;
}

const char *xml_local(const char *name)
{
    const char *c = strrchr(name, ':');
    return c ? c + 1 : name;
}
const char *xml_attr(const XmlAttr *a, int na, const char *local)
{
    for (int i = 0; i < na; i++) if (!strcmp(xml_local(a[i].name), local)) return a[i].val;
    return NULL;
}

/* bytes of one UTF-8 character at s (at most n), 0 = not UTF-8 (overlong,
 * surrogate, past U+10FFFF, or cut) */
static size_t xl_utf8(const unsigned char *s, size_t n)
{
    if (s[0] < 0x80) return 1;
    size_t k = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : s[0] >= 0xC2 ? 2 : 0;
    if (!k || s[0] > 0xF4 || k > n) return 0;
    for (size_t i = 1; i < k; i++) if ((s[i] & 0xC0) != 0x80) return 0;
    if (k == 3 && ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] >= 0xA0))) return 0;
    if (k == 4 && ((s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] >= 0x90))) return 0;
    return k;
}
static int xl_name_ch(char c, int first)
{
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == ':') return 1;
    return !first && ((c >= '0' && c <= '9') || c == '-' || c == '.');
}
static int xl_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* [s, e) with entities decoded, appended to out (o of outn used; at most
 * outn - 1 kept, *cut set when more came). attr: white space becomes a
 * space. 1 = ok. */
static int xl_decode(XmlCtx *x, const char *s, const char *e, char *out, size_t outn, size_t *o, int *cut, int attr)
{
    while (s < e) {
        unsigned long c;
        char u[4];
        size_t ul;
        if (*s == '&') {
            const char *semi = memchr(s, ';', (size_t)(e - s));
            if (!semi || semi - s > 12) return xl_fail(x, "a bad '&' (write &amp;)");
            size_t l = (size_t)(semi - s - 1);
            const char *nm = s + 1;
            if (l == 3 && !memcmp(nm, "amp", 3)) c = '&';
            else if (l == 2 && !memcmp(nm, "lt", 2)) c = '<';
            else if (l == 2 && !memcmp(nm, "gt", 2)) c = '>';
            else if (l == 4 && !memcmp(nm, "quot", 4)) c = '"';
            else if (l == 4 && !memcmp(nm, "apos", 4)) c = '\'';
            else if (l >= 2 && nm[0] == '#') {
                int hex = nm[1] == 'x';
                if (l < (size_t)(2 + hex)) return xl_fail(x, "a bad character reference");
                c = 0;
                for (size_t i = 1 + (size_t)hex; i < l; i++) {
                    char d = nm[i];
                    int v = d >= '0' && d <= '9' ? d - '0' : hex && d >= 'a' && d <= 'f' ? d - 'a' + 10 : hex && d >= 'A' && d <= 'F' ? d - 'A' + 10 : -1;
                    if (v < 0) return xl_fail(x, "a bad character reference");
                    c = c * (hex ? 16u : 10u) + (unsigned)v;
                    if (c > 0x10FFFF) return xl_fail(x, "a character reference past U+10FFFF");
                }
                if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r') || (c >= 0xD800 && c <= 0xDFFF) || c == 0xFFFE || c == 0xFFFF)
                    return xl_fail(x, "a character reference to a character XML does not allow");
            } else return xl_fail(x, "an entity other than &amp; &lt; &gt; &quot; &apos; (none can be defined)");
            s = semi + 1;
            if (c < 0x80) { u[0] = (char)c; ul = 1; }
            else if (c < 0x800) { u[0] = (char)(0xC0 | c >> 6); u[1] = (char)(0x80 | (c & 63)); ul = 2; }
            else if (c < 0x10000) { u[0] = (char)(0xE0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 63)); u[2] = (char)(0x80 | (c & 63)); ul = 3; }
            else { u[0] = (char)(0xF0 | c >> 18); u[1] = (char)(0x80 | (c >> 12 & 63)); u[2] = (char)(0x80 | (c >> 6 & 63)); u[3] = (char)(0x80 | (c & 63)); ul = 4; }
        } else {
            ul = xl_utf8((const unsigned char *)s, (size_t)(e - s));
            if (!ul) return xl_fail(x, "bytes that are not UTF-8");
            if ((unsigned char)*s < 0x20 && !xl_space(*s)) return xl_fail(x, "a control character");
            memcpy(u, s, ul);
            s += ul;
        }
        if (attr && ul == 1 && xl_space(u[0])) u[0] = ' ';
        if (*o + ul >= outn) { *cut = 1; continue; }   /* whole characters only */
        memcpy(out + *o, u, ul);
        *o += ul;
    }
    out[*o] = 0;
    return 1;
}

/* past "<?...?>", "<!--...-->" or "<![CDATA[...]]>" (p at the '<');
 * 0 = none of them, -1 = error */
static int xl_skip_special(XmlCtx *x)
{
    const char *p = x->p, *end = x->end;
    const char *close = NULL;
    size_t skip = 0, cl = 0;
    if (end - p >= 2 && p[1] == '?') { close = "?>"; skip = 2; cl = 2; }
    else if (end - p >= 4 && !memcmp(p, "<!--", 4)) { close = "-->"; skip = 4; cl = 3; }
    else if (end - p >= 9 && !memcmp(p, "<![CDATA[", 9)) { close = "]]>"; skip = 9; cl = 3; }
    else if (end - p >= 2 && p[1] == '!') { xl_fail(x, "DOCTYPE and other declarations are not accepted (no entities can be defined)"); return -1; }
    else return 0;
    const char *q = p + skip;
    while ((size_t)(end - q) >= cl && memcmp(q, close, cl)) q++;   /* lengths, not q + cl: that may lie past the buffer */
    if ((size_t)(end - q) < cl) { xl_fail(x, "a '%s' that is not closed", close); return -1; }
    if (cl == 3 && close[0] == ']') {   /* CDATA: text of the element */
        if (!x->depth) { xl_fail(x, "text outside the root element"); return -1; }
        int d = x->depth - 1;
        for (const char *t = p + 9; t < q; ) {
            size_t ul = xl_utf8((const unsigned char *)t, (size_t)(q - t));
            if (!ul || ((unsigned char)*t < 0x20 && !xl_space(*t))) { xl_fail(x, "bytes that are not UTF-8 text"); return -1; }
            if (x->tlen[d] + ul <= XML_TEXT) { memcpy(x->text[d] + x->tlen[d], t, ul); x->tlen[d] += ul; x->text[d][x->tlen[d]] = 0; }
            else x->cut[d] = 1;
            t += ul;
        }
    } else if (skip == 4) {
        for (const char *t = p + 4; t < q; t++) if (!*t) { xl_fail(x, "a NUL byte"); return -1; }
    } else if (q - p >= 5 && !memcmp(p, "<?xml", 5) && xl_space(p[5])) {   /* the declaration: UTF-8 only */
        const char *enc = NULL;
        for (const char *t = p; t + 8 < q; t++) if (!memcmp(t, "encoding", 8)) { enc = t + 8; break; }
        if (enc) {
            while (enc < q && (xl_space(*enc) || *enc == '=')) enc++;
            if (enc < q && (*enc == '"' || *enc == '\'')) enc++;
            if (q - enc < 5 || ((enc[0] | 0x20) != 'u' || (enc[1] | 0x20) != 't' || (enc[2] | 0x20) != 'f' || enc[3] != '-' || enc[4] != '8')) {
                xl_fail(x, "an encoding other than UTF-8");
                return -1;
            }
        }
    }
    x->p = q + cl;
    return 1;
}

static int xl_name(XmlCtx *x, char *out)
{
    size_t k = 0;
    if (x->p >= x->end || !xl_name_ch(*x->p, 1)) return xl_fail(x, "a name expected");
    while (x->p < x->end && xl_name_ch(*x->p, 0)) {
        if (k + 1 >= XML_NAME) return xl_fail(x, "a name longer than %d characters", XML_NAME - 1);
        out[k++] = *x->p++;
    }
    out[k] = 0;
    return 1;
}
static void xl_ws(XmlCtx *x) { while (x->p < x->end && xl_space(*x->p)) x->p++; }

static int xl_end_tag(XmlCtx *x, const XmlCb *cb)
{
    char nm[XML_NAME];
    x->p += 2;
    if (!xl_name(x, nm)) return 0;
    xl_ws(x);
    if (x->p >= x->end || *x->p != '>') return xl_fail(x, "a bad end tag </%s", nm);
    x->p++;
    if (!x->depth || strcmp(x->stack[x->depth - 1], nm)) return xl_fail(x, "</%s> does not match <%s>", nm, x->depth ? x->stack[x->depth - 1] : "");
    int d = --x->depth;
    char *t = x->text[d];
    size_t n = x->tlen[d];
    while (n && xl_space(t[n - 1])) n--;
    t[n] = 0;
    while (*t && xl_space(*t)) t++;
    return !cb->end || cb->end(cb->ctx, nm, t, x->cut[d], d, x->err, x->errn) || (x->err[0] ? 0 : xl_fail(x, "refused"));
}

static int xl_start_tag(XmlCtx *x, const XmlCb *cb)
{
    char nm[XML_NAME];
    int na = 0, self = 0;
    x->p++;
    if (!xl_name(x, nm)) return 0;
    for (;;) {
        int sp = x->p < x->end && xl_space(*x->p);
        xl_ws(x);
        if (x->p >= x->end) return xl_fail(x, "<%s is not closed", nm);
        if (*x->p == '>') { x->p++; break; }
        if (*x->p == '/' && x->p + 1 < x->end && x->p[1] == '>') { x->p += 2; self = 1; break; }
        if (!sp) return xl_fail(x, "no space before an attribute of <%s>", nm);
        if (na >= XML_ATTRS) return xl_fail(x, "more than %d attributes in <%s>", XML_ATTRS, nm);
        XmlAttr *a = &x->attrs[na];
        if (!xl_name(x, a->name)) return 0;
        for (int i = 0; i < na; i++) if (!strcmp(x->attrs[i].name, a->name)) return xl_fail(x, "attribute %s twice in <%s>", a->name, nm);
        xl_ws(x);
        if (x->p >= x->end || *x->p != '=') return xl_fail(x, "attribute %s of <%s> has no value", a->name, nm);
        x->p++;
        xl_ws(x);
        if (x->p >= x->end || (*x->p != '"' && *x->p != '\'')) return xl_fail(x, "attribute %s of <%s> is not quoted", a->name, nm);
        char q = *x->p++;
        const char *vs = x->p, *ve = memchr(vs, q, (size_t)(x->end - vs));
        if (!ve) return xl_fail(x, "attribute %s of <%s> is not closed", a->name, nm);
        if (memchr(vs, '<', (size_t)(ve - vs))) return xl_fail(x, "a '<' in attribute %s of <%s>", a->name, nm);
        if (ve - vs > XML_ATTR_VAL) return xl_fail(x, "attribute %s of <%s> is longer than %d bytes", a->name, nm, XML_ATTR_VAL);
        size_t o = 0;
        int cut = 0;
        if (!xl_decode(x, vs, ve, a->val, sizeof a->val, &o, &cut, 1)) return 0;
        x->p = ve + 1;
        na++;
    }
    if (!x->depth && x->roots++) return xl_fail(x, "a second root element <%s>", nm);
    if (x->depth >= XML_DEPTH) return xl_fail(x, "nested deeper than %d", XML_DEPTH);
    if (cb->start && !cb->start(cb->ctx, nm, x->attrs, na, x->depth, x->err, x->errn)) return x->err[0] ? 0 : xl_fail(x, "refused");
    int d = x->depth;
    if (self) return !cb->end || cb->end(cb->ctx, nm, "", 0, d, x->err, x->errn) || (x->err[0] ? 0 : xl_fail(x, "refused"));
    memcpy(x->stack[d], nm, sizeof nm);
    x->tlen[d] = 0;
    x->text[d][0] = 0;
    x->cut[d] = 0;
    x->depth++;
    return 1;
}

int xml_parse(const char *buf, size_t n, const XmlCb *cb, char *err, size_t errn)
{
    XmlCtx *x = (XmlCtx *)malloc(sizeof *x);
    char dummy[8];
    if (!err || !errn) { err = dummy; errn = sizeof dummy; }
    err[0] = 0;
    if (!x) { snprintf(err, errn, "out of memory"); return 0; }
    x->start = x->p = buf;
    x->end = buf + n;
    x->err = err; x->errn = errn;
    x->depth = x->roots = 0;
    int ok = 1;
    if (n >= 3 && !memcmp(buf, "\xEF\xBB\xBF", 3)) x->p += 3;
    else if (n >= 2 && ((unsigned char)buf[0] == 0xFF || (unsigned char)buf[0] == 0xFE)) ok = xl_fail(x, "UTF-16: only UTF-8 is read");
    while (ok && x->p < x->end) {
        const char *lt = memchr(x->p, '<', (size_t)(x->end - x->p));
        const char *te = lt ? lt : x->end;
        if (te > x->p) {   /* text */
            if (memchr(x->p, 0, (size_t)(te - x->p))) { ok = xl_fail(x, "a NUL byte"); break; }
            if (!x->depth) {
                for (const char *t = x->p; t < te; t++) if (!xl_space(*t)) { ok = xl_fail(x, "text outside the root element"); break; }
                if (!ok) break;
            } else {
                int d = x->depth - 1;
                if (!xl_decode(x, x->p, te, x->text[d], XML_TEXT + 1, &x->tlen[d], &x->cut[d], 0)) { ok = 0; break; }
            }
            x->p = te;
            continue;
        }
        int s = xl_skip_special(x);
        if (s < 0) { ok = 0; break; }
        if (s) continue;
        if (x->p + 1 < x->end && x->p[1] == '/') ok = xl_end_tag(x, cb);
        else ok = xl_start_tag(x, cb);
    }
    if (ok && x->depth) ok = xl_fail(x, "<%s> is not closed", x->stack[x->depth - 1]);
    if (ok && !x->roots) ok = xl_fail(x, "no XML element");
    free(x);
    return ok;
}
