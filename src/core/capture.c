/* SPDX-License-Identifier: GPL-3.0-or-later */
/* capture.c - see capture.h. */
#include "core/capture.h"
#include <stdlib.h>
#include <string.h>
#include "core/vslop_config.h"
#include "core/vslop_snap.h"

const char *g_record_spec;
const char *g_capture_dir;

static int spec_num(const char *v, size_t n, int lo, int hi, int *out)
{
    if (!n || n > 6) return 0;
    int x = 0;
    for (size_t i = 0; i < n; i++) {
        if (v[i] < '0' || v[i] > '9') return 0;
        x = x * 10 + (v[i] - '0');
    }
    if (x < lo || x > hi) return 0;
    *out = x;
    return 1;
}

/* One "key=value" word of a spec. */
static int spec_word(const char *w, size_t n, RecSpec *r, char *err, size_t errn)
{
    if (n > 4 && !memcmp(w, "fps=", 4)) {
        if (spec_num(w + 4, n - 4, 1, REC_FPS_MAX, &r->fps)) return 1;
        snprintf(err, errn, "fps: 1 to %d", REC_FPS_MAX);
        return 0;
    }
    if (n > 5 && !memcmp(w, "size=", 5)) {
        const char *v = w + 5, *x = memchr(v, 'x', n - 5);
        if (x && spec_num(v, (size_t)(x - v), REC_W_MIN, 7680, &r->w) &&
            spec_num(x + 1, (size_t)(w + n - x - 1), REC_H_MIN, 4320, &r->h)) {
            r->w &= ~1; r->h &= ~1;   /* H.264 and 4:2:0 chroma want even sizes */
            return 1;
        }
        snprintf(err, errn, "size=WxH: %d to 7680 by %d to 4320", REC_W_MIN, REC_H_MIN);
        return 0;
    }
    snprintf(err, errn, "unknown setting %.*s (fps=N, size=WxH)", (int)(n > 40 ? 40 : n), w);
    return 0;
}

int rec_spec_parse(const char *s, char sep, int name_optional, RecSpec *r, char *err, size_t errn)
{
    memset(r, 0, sizeof *r);
    r->fps = REC_FPS_DEFAULT;
    int first = 1;
    while (*s) {
        while (*s == sep) s++;
        if (!*s) break;
        const char *e = strchr(s, sep);
        size_t n = e ? (size_t)(e - s) : strlen(s);
        int kv = memchr(s, '=', n) != NULL && (!first || name_optional);
        if (first && !kv) {
            if (n >= sizeof r->name) { snprintf(err, errn, "the file name is too long"); return 0; }
            memcpy(r->name, s, n);
            r->name[n] = 0;
        } else if (!spec_word(s, n, r, err, errn)) return 0;
        first = 0;
        s += n;
    }
    if (!r->name[0] && !name_optional) { snprintf(err, errn, "no file name"); return 0; }
    return 1;
}

/* ---- the folder */
static char cap_dir[1024];
static int cap_dir_default;
const char *capture_dir(void)
{
    if (cap_dir[0]) return cap_dir;
    if (g_capture_dir && *g_capture_dir) {
        snprintf(cap_dir, sizeof cap_dir, "%s", g_capture_dir);
        return cap_dir;
    }
    cap_dir_default = 1;
    if (cfg_file) {
        size_t k = strlen(cfg_file);
        while (k && cfg_file[k - 1] != '/' && cfg_file[k - 1] != '\\') k--;
        if (k >= sizeof cap_dir - 16) k = 0;
        memcpy(cap_dir, cfg_file, k);
        snprintf(cap_dir + k, sizeof cap_dir - k, "screenshots");
        return cap_dir;
    }
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (home && *home && strlen(home) < sizeof cap_dir - 32) {
        snprintf(cap_dir, sizeof cap_dir, "%s\\Pictures\\vslop", home);
        return cap_dir;
    }
#endif
    cap_dir_default = 0;   /* the working folder: there already, nothing to make */
    snprintf(cap_dir, sizeof cap_dir, ".");
    return cap_dir;
}
int capture_dir_is_default(void) { capture_dir(); return cap_dir_default; }

int capture_path(const char *name, char *out, size_t outn)
{
    size_t n = strlen(name);
    if (!snap_name_ok(name, n)) return 0;
    const char *d = capture_dir();
#ifdef _WIN32
    const char *sep = "\\";
#else
    const char *sep = "/";
#endif
    size_t dl = strlen(d);
    if (dl && (d[dl - 1] == '/' || d[dl - 1] == '\\')) sep = "";
    int k = snprintf(out, outn, "%s%s%s", d, sep, name);
    return k > 0 && (size_t)k < outn;
}

int capture_new_path(const HostTime *t, const char *ext, char *out, size_t outn)
{
    char base[64];
    snprintf(base, sizeof base, "vslop-%04d%02d%02d-%02d%02d%02d", t->year % 10000, t->month % 100, t->day % 100,
             t->hour % 100, t->min % 100, t->sec % 100);
    for (int k = 1; k < 1000; k++) {
        char name[96];
        if (k == 1) snprintf(name, sizeof name, "%s%s", base, ext);
        else snprintf(name, sizeof name, "%s-%d%s", base, k, ext);
        if (!capture_path(name, out, outn)) return 0;
        if (!host_path_exists(out)) return 1;
    }
    return 0;
}

int capture_option(int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (strcmp(a, "-record") && strcmp(a, "-capture-dir")) return 0;
    if (*i + 1 >= argc) die("%s needs a value", a);
    const char *v = argv[++*i];
    if (!strcmp(a, "-capture-dir")) { g_capture_dir = v; return 1; }
    RecSpec r;
    char err[160];
    if (!rec_spec_parse(v, ',', 0, &r, err, sizeof err)) die("-record %s: %s", v, err);
    g_record_spec = v;
    return 1;
}
