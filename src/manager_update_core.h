/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_update_core.h - vslop-manager's update check without Windows:
 * the JSON reader for GitHub's release list, version numbers and their
 * order, which release a channel offers, and the small settings file.
 * The network part (WinHTTP), the dialogs and the Preferences controls are
 * in manager_update.h. Tested by tests/test_update.c, fuzzed by
 * tests/fuzz/fuzz_update.c.
 *
 * What GitHub answers is untrusted input (a proxy, a compromised account,
 * a bug): the reader takes at most UPD_MAX_REPLY bytes, accepts strict
 * JSON only (RFC 8259: no comments, no trailing commas, valid UTF-8, no
 * lone surrogates, nesting at most UPD_MAX_DEPTH) and keeps a handful of
 * fields of each release, each of bounded length. Release notes are shown
 * as plain text with control characters and bidirectional overrides
 * removed; a release page link is used only when it points into this
 * repository's releases on github.com.
 *
 * Channels (docs/RELEASING.md): Stable = vX.Y.Z tags published as normal
 * releases; Release candidates adds vX.Y.Z-rcN; Development builds adds the
 * "dev" pre-release, whose notes carry a "vslop-build: <git describe>" line
 * (written by .github/workflows/dev-build.yml). Versions compare as
 * MAJOR.MINOR.PATCH, then a release above its candidates (-rc1 < -rc2 <
 * final), then the commits since that tag (the -N- of git describe).
 */
#ifndef MANAGER_UPDATE_CORE_H
#define MANAGER_UPDATE_CORE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UPD_REPO        "c0nfund0/VirtualSlop"
#define UPD_HOST        "api.github.com"
#define UPD_PATH_LATEST "/repos/" UPD_REPO "/releases/latest"
#define UPD_PATH_LIST   "/repos/" UPD_REPO "/releases?per_page=20"
#define UPD_PAGE        "https://github.com/" UPD_REPO "/releases"
#define UPD_MAX_REPLY   (2u << 20)   /* bytes read from the server, at most */
#define UPD_MAX_DEPTH   32
#define UPD_MAX_REL     32           /* releases kept from one answer */
#define UPD_NOTES       16384        /* bytes of release notes kept */
#define UPD_DAY         86400

enum { UPD_STABLE, UPD_RC, UPD_DEV, UPD_NCHAN };
static const char *const upd_chan_ids[UPD_NCHAN] = { "stable", "rc", "dev" };

typedef struct {
    char tag[64];          /* tag_name: vX.Y.Z, vX.Y.Z-rcN or dev */
    char name[128];
    char url[256];         /* html_url when it is this repository's release page, else UPD_PAGE */
    char date[32];         /* published_at */
    char build[96];        /* the "vslop-build:" line of the notes (dev builds) */
    char notes[UPD_NOTES]; /* body, plain text */
    int draft, prerelease;
    int bad;               /* a field too long or of the wrong type: never offered */
} UpdRelease;

/* ------------------------------------------------------------ JSON */
typedef struct {
    const unsigned char *p, *end;
    int depth;
    const char *err;
} UpdJson;

static int upd_fail(UpdJson *j, const char *why) { if (!j->err) j->err = why; return 0; }
static void upd_ws(UpdJson *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}
/* Appends code point c as UTF-8 to out (NULL: nowhere). Once something did
 * not fit, nothing more is written, so out is always a valid prefix. */
static void upd_put(char *out, size_t outn, size_t *o, uint32_t c, int *trunc)
{
    unsigned char b[4];
    size_t k;
    if (!out || *trunc) return;
    if (c < 0x80) { b[0] = (unsigned char)c; k = 1; }
    else if (c < 0x800) { b[0] = (unsigned char)(0xC0 | (c >> 6)); b[1] = (unsigned char)(0x80 | (c & 0x3F)); k = 2; }
    else if (c < 0x10000) {
        b[0] = (unsigned char)(0xE0 | (c >> 12)); b[1] = (unsigned char)(0x80 | ((c >> 6) & 0x3F));
        b[2] = (unsigned char)(0x80 | (c & 0x3F)); k = 3;
    } else {
        b[0] = (unsigned char)(0xF0 | (c >> 18)); b[1] = (unsigned char)(0x80 | ((c >> 12) & 0x3F));
        b[2] = (unsigned char)(0x80 | ((c >> 6) & 0x3F)); b[3] = (unsigned char)(0x80 | (c & 0x3F)); k = 4;
    }
    if (*o + k >= outn) { *trunc = 1; return; }
    memcpy(out + *o, b, k);
    *o += k;
}
static int upd_hex4(UpdJson *j, uint32_t *v)
{
    if (j->end - j->p < 4) return upd_fail(j, "short \\u escape");
    *v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned c = *j->p++;
        uint32_t d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
        if (d > 15) return upd_fail(j, "bad \\u escape");
        *v = *v << 4 | d;
    }
    return 1;
}
/* One UTF-8 sequence starting at j->p (not ASCII): strict (no overlong
 * forms, no surrogates, nothing above U+10FFFF). */
static int upd_utf8(UpdJson *j, uint32_t *cp)
{
    unsigned c = *j->p;
    int n;
    uint32_t v, min;
    if (c >= 0xC2 && c <= 0xDF) { n = 1; v = c & 0x1F; min = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { n = 2; v = c & 0x0F; min = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 3; v = c & 0x07; min = 0x10000; }
    else return upd_fail(j, "invalid UTF-8");
    if (j->end - j->p <= n) return upd_fail(j, "invalid UTF-8");
    for (int i = 1; i <= n; i++) {
        unsigned b = j->p[i];
        if ((b & 0xC0) != 0x80) return upd_fail(j, "invalid UTF-8");
        v = v << 6 | (b & 0x3F);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return upd_fail(j, "invalid UTF-8");
    j->p += n + 1;
    *cp = v;
    return 1;
}
/* A string at j->p. out NULL: checked and skipped. *trunc: it did not fit. */
static int upd_str(UpdJson *j, char *out, size_t outn, int *trunc)
{
    size_t o = 0;
    *trunc = 0;
    if (j->p >= j->end || *j->p != '"') return upd_fail(j, "string expected");
    j->p++;
    for (;;) {
        if (j->p >= j->end) return upd_fail(j, "unterminated string");
        unsigned c = *j->p;
        uint32_t cp;
        if (c == '"') { j->p++; break; }
        if (c < 0x20) return upd_fail(j, "control character in a string");
        if (c == '\\') {
            j->p++;
            if (j->p >= j->end) return upd_fail(j, "unterminated string");
            switch (*j->p++) {
            case '"': cp = '"'; break;
            case '\\': cp = '\\'; break;
            case '/': cp = '/'; break;
            case 'b': cp = 8; break;
            case 'f': cp = 12; break;
            case 'n': cp = 10; break;
            case 'r': cp = 13; break;
            case 't': cp = 9; break;
            case 'u':
                if (!upd_hex4(j, &cp)) return 0;
                if (cp >= 0xDC00 && cp <= 0xDFFF) return upd_fail(j, "lone surrogate");
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    uint32_t lo;
                    if (j->end - j->p < 2 || j->p[0] != '\\' || j->p[1] != 'u') return upd_fail(j, "lone surrogate");
                    j->p += 2;
                    if (!upd_hex4(j, &lo)) return 0;
                    if (lo < 0xDC00 || lo > 0xDFFF) return upd_fail(j, "lone surrogate");
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                break;
            default: return upd_fail(j, "bad escape");
            }
        } else if (c < 0x80) { cp = c; j->p++; }
        else if (!upd_utf8(j, &cp)) return 0;
        upd_put(out, outn, &o, cp, trunc);
    }
    if (out && outn) out[o] = 0;
    return 1;
}
static int upd_digits(UpdJson *j)
{
    const unsigned char *s = j->p;
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    return j->p > s;
}
static int upd_number(UpdJson *j)
{
    if (j->p < j->end && *j->p == '-') j->p++;
    if (j->p < j->end && *j->p == '0') j->p++;
    else if (!(j->p < j->end && *j->p >= '1' && *j->p <= '9') || !upd_digits(j)) return upd_fail(j, "bad number");
    if (j->p < j->end && *j->p == '.') { j->p++; if (!upd_digits(j)) return upd_fail(j, "bad number"); }
    if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
        j->p++;
        if (j->p < j->end && (*j->p == '+' || *j->p == '-')) j->p++;
        if (!upd_digits(j)) return upd_fail(j, "bad number");
    }
    return 1;
}
static int upd_word(UpdJson *j, const char *w)
{
    size_t n = strlen(w);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, w, n)) return upd_fail(j, "unexpected character");
    j->p += n;
    return 1;
}
static int upd_value(UpdJson *j);
/* An object or array, checked and skipped. */
static int upd_container(UpdJson *j)
{
    unsigned char close = *j->p == '{' ? '}' : ']';
    int obj = close == '}', trunc;
    if (++j->depth > UPD_MAX_DEPTH) return upd_fail(j, "nested too deeply");
    j->p++;
    upd_ws(j);
    if (j->p < j->end && *j->p == close) { j->p++; j->depth--; return 1; }
    for (;;) {
        upd_ws(j);
        if (obj) {
            if (!upd_str(j, NULL, 0, &trunc)) return 0;
            upd_ws(j);
            if (j->p >= j->end || *j->p != ':') return upd_fail(j, "':' expected");
            j->p++;
            upd_ws(j);
        }
        if (!upd_value(j)) return 0;
        upd_ws(j);
        if (j->p >= j->end) return upd_fail(j, "unexpected end");
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == close) { j->p++; break; }
        return upd_fail(j, "',' expected");
    }
    j->depth--;
    return 1;
}
static int upd_value(UpdJson *j)
{
    int trunc;
    if (j->p >= j->end) return upd_fail(j, "value expected");
    switch (*j->p) {
    case '{': case '[': return upd_container(j);
    case '"': return upd_str(j, NULL, 0, &trunc);
    case 't': return upd_word(j, "true");
    case 'f': return upd_word(j, "false");
    case 'n': return upd_word(j, "null");
    default: return upd_number(j);
    }
}
/* A string field into out; null gives "". Too long or another type: *bad. */
static int upd_field_str(UpdJson *j, char *out, size_t outn, int may_cut, int *bad)
{
    int trunc;
    if (j->p < j->end && *j->p == 'n') { out[0] = 0; return upd_word(j, "null"); }
    if (j->p >= j->end || *j->p != '"') { *bad = 1; return upd_value(j); }
    if (!upd_str(j, out, outn, &trunc)) return 0;
    if (trunc && !may_cut) *bad = 1;
    return 1;
}
static int upd_field_bool(UpdJson *j, int *v, int *bad)
{
    if (j->p < j->end && *j->p == 't') { *v = 1; return upd_word(j, "true"); }
    if (j->p < j->end && *j->p == 'f') { *v = 0; return upd_word(j, "false"); }
    *bad = 1;
    return upd_value(j);
}
/* One release object; r NULL: checked and skipped. */
static int upd_release_obj(UpdJson *j, UpdRelease *r)
{
    if (!r) return upd_container(j);
    memset(r, 0, sizeof *r);
    if (++j->depth > UPD_MAX_DEPTH) return upd_fail(j, "nested too deeply");
    j->p++;
    upd_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; j->depth--; r->bad = 1; return 1; }
    for (;;) {
        char key[32];
        int trunc;
        upd_ws(j);
        if (!upd_str(j, key, sizeof key, &trunc)) return 0;
        if (trunc) key[0] = 0;
        upd_ws(j);
        if (j->p >= j->end || *j->p != ':') return upd_fail(j, "':' expected");
        j->p++;
        upd_ws(j);
        int ok;
        if (!strcmp(key, "tag_name")) ok = upd_field_str(j, r->tag, sizeof r->tag, 0, &r->bad);
        else if (!strcmp(key, "name")) ok = upd_field_str(j, r->name, sizeof r->name, 1, &r->bad);
        else if (!strcmp(key, "html_url")) ok = upd_field_str(j, r->url, sizeof r->url, 0, &r->bad);
        else if (!strcmp(key, "published_at")) ok = upd_field_str(j, r->date, sizeof r->date, 0, &r->bad);
        else if (!strcmp(key, "body")) ok = upd_field_str(j, r->notes, sizeof r->notes, 1, &r->bad);
        else if (!strcmp(key, "draft")) ok = upd_field_bool(j, &r->draft, &r->bad);
        else if (!strcmp(key, "prerelease")) ok = upd_field_bool(j, &r->prerelease, &r->bad);
        else ok = upd_value(j);
        if (!ok) return 0;
        upd_ws(j);
        if (j->p >= j->end) return upd_fail(j, "unexpected end");
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == '}') { j->p++; break; }
        return upd_fail(j, "',' expected");
    }
    j->depth--;
    return 1;
}

static int upd_safe_chars(const char *s, const char *extra)
{
    if (!*s) return 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr(extra, c))) return 0;
    }
    return 1;
}
/* Plain text: line feeds and tabs stay; CR, other control characters and
 * the bidirectional overrides/isolates (U+202A-202E, U+2066-2069) go. */
static void upd_plain(char *s)
{
    unsigned char *r = (unsigned char *)s, *w = (unsigned char *)s;
    while (*r) {
        if (r[0] == 0xE2 && r[1] == 0x80 && r[2] >= 0xAA && r[2] <= 0xAE) { r += 3; continue; }
        if (r[0] == 0xE2 && r[1] == 0x81 && r[2] >= 0xA6 && r[2] <= 0xA9) { r += 3; continue; }
        if (r[0] == 0xC2 && r[1] >= 0x80 && r[1] <= 0x9F) { r += 2; continue; }   /* C1 controls */
        if ((*r < 0x20 && *r != '\n' && *r != '\t') || *r == 0x7F) { r++; continue; }
        *w++ = *r++;
    }
    *w = 0;
}
/* After reading: check what will be used, find the dev build's line. */
static void upd_release_finish(UpdRelease *r)
{
    if (!upd_safe_chars(r->tag, "._-")) r->bad = 1;
    size_t pl = strlen(UPD_PAGE "/");
    if (strncmp(r->url, UPD_PAGE "/", pl) || !upd_safe_chars(r->url + pl, "._-/%~"))
        snprintf(r->url, sizeof r->url, "%s", UPD_PAGE);
    upd_plain(r->name);
    upd_plain(r->notes);
    if (!upd_safe_chars(r->date, "-:TZ.+")) r->date[0] = 0;
    r->build[0] = 0;
    for (const char *l = r->notes; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        if (strncmp(l, "vslop-build: ", 13)) continue;
        size_t n = strcspn(l + 13, " \t\n");
        if (n && n < sizeof r->build) {
            memcpy(r->build, l + 13, n);
            r->build[n] = 0;
            if (!upd_safe_chars(r->build, ".-")) r->build[0] = 0;
        }
        break;
    }
}
/* GitHub's answer: one release object (releases/latest) or an array of
 * them (releases). Up to max releases into out, *count of them. 0 and err
 * when the whole answer is not valid JSON of that shape. */
static int upd_parse_releases(const char *buf, size_t n, UpdRelease *out, int max, int *count, char *err, size_t errn)
{
    UpdJson j = { (const unsigned char *)buf, (const unsigned char *)buf + n, 0, NULL };
    *count = 0;
    if (n > UPD_MAX_REPLY) { snprintf(err, errn, "the answer is too long"); return 0; }
    upd_ws(&j);
    if (j.p < j.end && *j.p == '{') {
        if (max < 1) { if (!upd_container(&j)) goto bad; }
        else { if (!upd_release_obj(&j, &out[0])) goto bad; *count = 1; }
    } else if (j.p < j.end && *j.p == '[') {
        j.depth = 1;
        j.p++;
        upd_ws(&j);
        if (j.p < j.end && *j.p == ']') j.p++;
        else for (;;) {
            upd_ws(&j);
            if (j.p < j.end && *j.p == '{') {
                if (!upd_release_obj(&j, *count < max ? &out[*count] : NULL)) goto bad;
                if (*count < max) (*count)++;
            } else if (!upd_value(&j)) goto bad;
            upd_ws(&j);
            if (j.p >= j.end) { upd_fail(&j, "unexpected end"); goto bad; }
            if (*j.p == ',') { j.p++; continue; }
            if (*j.p == ']') { j.p++; break; }
            upd_fail(&j, "',' expected");
            goto bad;
        }
    } else { upd_fail(&j, "a release or a list of releases expected"); goto bad; }
    upd_ws(&j);
    if (j.p != j.end) { upd_fail(&j, "text after the JSON value"); goto bad; }
    for (int i = 0; i < *count; i++) upd_release_finish(&out[i]);
    return 1;
bad:
    snprintf(err, errn, "not a valid answer: %s at byte %ld", j.err ? j.err : "?", (long)(j.p - (const unsigned char *)buf));
    *count = 0;
    return 0;
}

/* ------------------------------------------------------------ versions */
typedef struct {
    unsigned maj, min, pat;
    unsigned rc;          /* N of -rcN; 0: not a release candidate */
    unsigned commits;     /* commits since the tag (git describe's -N-gHASH); 0: the tag itself */
    char hash[41];
} UpdVer;

static int upd_num(const char **s, unsigned *v)
{
    const char *p = *s;
    unsigned x = 0;
    int n = 0;
    while (*p >= '0' && *p <= '9') { if (++n > 6) return 0; x = x * 10 + (unsigned)(*p++ - '0'); }
    if (!n || (n > 1 && **s == '0')) return 0;
    *s = p;
    *v = x;
    return 1;
}
/* "v0.2.0", "0.2.0", "v0.2.0-rc1", "v0.2.0-5-gabcdef1234", "v0.2.0-rc2-3-gabc1234-dirty" */
static int upd_ver_parse(const char *s, UpdVer *v)
{
    memset(v, 0, sizeof *v);
    if (*s == 'v') s++;
    if (!upd_num(&s, &v->maj) || *s++ != '.' || !upd_num(&s, &v->min) || *s++ != '.' || !upd_num(&s, &v->pat)) return 0;
    if (!strncmp(s, "-rc", 3)) { s += 3; if (!upd_num(&s, &v->rc) || !v->rc) return 0; }
    if (*s == '-' && s[1] >= '0' && s[1] <= '9') {
        s++;
        if (!upd_num(&s, &v->commits) || strncmp(s, "-g", 2)) return 0;
        s += 2;
        size_t n = 0;
        while ((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'f')) n++;
        if (n < 4 || n > 40) return 0;
        memcpy(v->hash, s, n);
        v->hash[n] = 0;
        s += n;
    }
    if (!strcmp(s, "-dirty")) s += 6;
    return *s == 0;
}
/* <0, 0, >0 as a is older than, the same as, newer than b. */
static int upd_ver_cmp(const UpdVer *a, const UpdVer *b)
{
    unsigned ra = a->rc ? a->rc : 0xFFFFFFFFu, rb = b->rc ? b->rc : 0xFFFFFFFFu;
    if (a->maj != b->maj) return a->maj < b->maj ? -1 : 1;
    if (a->min != b->min) return a->min < b->min ? -1 : 1;
    if (a->pat != b->pat) return a->pat < b->pat ? -1 : 1;
    if (ra != rb) return ra < rb ? -1 : 1;
    if (a->commits != b->commits) return a->commits < b->commits ? -1 : 1;
    return 0;
}
/* What a release is offered as: the dev build's describe, else its tag. */
static const char *upd_release_id(const UpdRelease *r)
{
    return !strcmp(r->tag, "dev") ? r->build : r->tag;
}
/* The lowest channel that offers r, or -1 for never (drafts, odd tags). */
static int upd_release_channel(const UpdRelease *r, UpdVer *v)
{
    if (r->bad || r->draft) return -1;
    if (!strcmp(r->tag, "dev")) return r->build[0] && upd_ver_parse(r->build, v) ? UPD_DEV : -1;
    if (r->tag[0] != 'v' || !upd_ver_parse(r->tag, v) || v->commits || strstr(r->tag, "dirty")) return -1;
    return v->rc || r->prerelease ? UPD_RC : UPD_STABLE;
}
/* The newest release channel chan offers, if it is newer than running and
 * not the one the user skipped: its index, else -1. */
static int upd_pick(const UpdRelease *r, int n, int chan, const char *running, const char *skip)
{
    UpdVer run, best, v;
    int bi = -1;
    if (!upd_ver_parse(running, &run)) return -1;
    for (int i = 0; i < n; i++) {
        int c = upd_release_channel(&r[i], &v);
        if (c < 0 || c > chan) continue;
        if (bi < 0 || upd_ver_cmp(&v, &best) > 0) { bi = i; best = v; }
    }
    if (bi < 0 || upd_ver_cmp(&best, &run) <= 0) return -1;
    if (skip && *skip && !strcmp(skip, upd_release_id(&r[bi]))) return -1;
    return bi;
}

/* ------------------------------------------------------------ settings */
typedef struct {
    int asked;            /* the first-start question was answered */
    int enabled;          /* check once a day */
    int channel;          /* UPD_STABLE... */
    long long last;       /* time of the last automatic check (seconds since 1970) */
    char skip[96];        /* "Skip this version": its id (upd_release_id) */
} UpdSettings;

static int upd_due(const UpdSettings *s, long long now)
{
    return s->enabled && (now - s->last >= UPD_DAY || now < s->last);
}
/* "key = value" lines; unknown keys and bad values are left at what s had. */
static void upd_settings_parse(const char *b, size_t n, UpdSettings *s)
{
    size_t i = 0;
    while (i < n) {
        size_t e = i;
        while (e < n && b[e] != '\n') e++;
        char line[160];
        size_t l = e - i < sizeof line - 1 ? e - i : sizeof line - 1;
        memcpy(line, b + i, l);
        line[l] = 0;
        i = e + 1;
        char *eq = strchr(line, '='), *k = line, *v;
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        v = eq + 1;
        while (*k == ' ' || *k == '\t') k++;
        for (char *t = eq; t > k && (t[-1] == ' ' || t[-1] == '\t'); ) *--t = 0;
        while (*v == ' ' || *v == '\t') v++;
        for (char *t = v + strlen(v); t > v && (t[-1] == ' ' || t[-1] == '\t' || t[-1] == '\r'); ) *--t = 0;
        if (!strcmp(k, "asked")) { if (!strcmp(v, "1") || !strcmp(v, "0")) s->asked = *v == '1'; }
        else if (!strcmp(k, "check")) { if (!strcmp(v, "on")) s->enabled = 1; else if (!strcmp(v, "off")) s->enabled = 0; }
        else if (!strcmp(k, "channel")) { for (int c = 0; c < UPD_NCHAN; c++) if (!strcmp(v, upd_chan_ids[c])) s->channel = c; }
        else if (!strcmp(k, "last")) {
            char *end;
            long long t = strtoll(v, &end, 10);
            if (*v && !*end && t >= 0) s->last = t;
        } else if (!strcmp(k, "skip")) {
            if (!*v || (strlen(v) < sizeof s->skip && upd_safe_chars(v, "._-"))) snprintf(s->skip, sizeof s->skip, "%s", v);
        }
    }
}
static int upd_settings_write(const UpdSettings *s, char *out, size_t outn)
{
    int c = s->channel >= 0 && s->channel < UPD_NCHAN ? s->channel : UPD_STABLE;
    int w = snprintf(out, outn, "# vslop-manager: update check (Preferences > Updates)\n"
                     "asked = %d\ncheck = %s\nchannel = %s\nlast = %lld\nskip = %s\n",
                     s->asked ? 1 : 0, s->enabled ? "on" : "off", upd_chan_ids[c], s->last, s->skip);
    return w > 0 && (size_t)w < outn;
}
#endif
