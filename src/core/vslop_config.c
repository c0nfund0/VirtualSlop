/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslop_config.c - see vslop_config.h. */
#include "core/vslop_config.h"
#include "core/sandbox.h"   /* SANDBOX_GONE */

const CfgOpt *cfg_find_opt(const char *key)
{
    for (size_t i = 0; i < sizeof cfg_opts / sizeof cfg_opts[0]; i++)
        if (!strcmp(cfg_opts[i].key, key)) return &cfg_opts[i];
    return NULL;
}

/* Paths follow Windows' rules in the Windows build (the unit test switches) */

#ifdef _WIN32
int cfg_win_paths = 1;

#else
int cfg_win_paths = 0;

#endif

/* Length of the valid UTF-8 sequence at s (n bytes left), 0 if invalid:
 * no overlong forms, no surrogates, nothing above U+10FFFF. */
size_t cfg_utf8_len(const unsigned char *s, size_t n)
{
    unsigned c = s[0];
    if (c < 0x80) return 1;
    size_t len; unsigned min, v;
    if ((c & 0xE0) == 0xC0) { len = 2; v = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { len = 3; v = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { len = 4; v = c & 0x07; min = 0x10000; }
    else return 0;
    if (len > n) return 0;
    for (size_t i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
        v = v << 6 | (s[i] & 0x3F);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 0;
    return len;
}

/* Split buf (n bytes; buf[n] must be writable: the lexer writes NULs into
 * the buffer) into option lines. 1 = ok, 0 = err holds "line N: why". */
int cfg_lex(char *buf, size_t n, cfg_item_fn fn, void *ctx, char *err, size_t errn)
{
    return cfg_lex_lim(buf, n, CFG_MAX_FILE, CFG_MAX_ITEMS, fn, ctx, err, errn);
}
int cfg_lex_lim(char *buf, size_t n, size_t max_file, int max_items, cfg_item_fn fn, void *ctx, char *err, size_t errn)
{
    if (n > max_file) { snprintf(err, errn, "larger than %u KB", (unsigned)(max_file / 1024)); return 0; }
    buf[n] = 0;
    char *p = buf, *end = buf + n;
    if (n >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    int line = 0, items = 0;
    while (p < end) {
        line++;
        char *e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        char *next = e < end ? e + 1 : end;
        if (e - p > CFG_MAX_LINE) { snprintf(err, errn, "line %d: longer than %d bytes", line, CFG_MAX_LINE); return 0; }
        if (e > p && e[-1] == '\r') e--;
        *e = 0;
        for (char *q = p; q < e; ) {
            unsigned char c = (unsigned char)*q;
            if ((c < 0x20 && c != '\t') || c == 0x7F) { snprintf(err, errn, "line %d: control character (byte %u)", line, c); return 0; }
            size_t l = cfg_utf8_len((const unsigned char *)q, (size_t)(e - q));
            if (!l) { snprintf(err, errn, "line %d: not valid UTF-8 (save the file as UTF-8)", line); return 0; }
            q += l;
        }
        while (*p == ' ' || *p == '\t') p++;
        while (e > p && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        if (!*p || *p == '#') { p = next; continue; }
        if (p[0] == '-') p += p[1] == '-' ? 2 : 1;
        char key[CFG_MAX_KEY + 1];
        size_t k = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '=') {
            char c = *p++;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') || k >= CFG_MAX_KEY) {
                snprintf(err, errn, "line %d: expected an option name (letters, digits)", line);
                return 0;
            }
            key[k++] = c;
        }
        key[k] = 0;
        if (!k) { snprintf(err, errn, "line %d: expected an option name before '='", line); return 0; }
        while (*p == ' ' || *p == '\t') p++;
        int had_eq = *p == '=';
        if (had_eq) { p++; while (*p == ' ' || *p == '\t') p++; }
        char *val = p;
        size_t vl = strlen(val);
        if (vl && val[0] == '"') {                          /* "quoted value" */
            if (vl < 2 || val[vl - 1] != '"') { snprintf(err, errn, "line %d: unmatched '\"'", line); return 0; }
            val[vl - 1] = 0;
            val++;
            if (!*val) { snprintf(err, errn, "line %d: '%s' needs a value", line, key); return 0; }
        } else if (!vl) {
            if (had_eq) { snprintf(err, errn, "line %d: '%s =' needs a value", line, key); return 0; }
            val = NULL;                                      /* a bare switch */
        }
        if (++items > max_items) { snprintf(err, errn, "line %d: more than %d options", line, max_items); return 0; }
        if (!fn(ctx, line, key, val, err, errn)) return 0;
        p = next;
    }
    return 1;
}

/* ------------------------------------------------------- to an argv */
typedef struct {
    char **v; int n, cap;
    const char *dir; size_t dirlen;   /* the config file's folder, with its separator */
    int nnet;                         /* "net" lines so far: the first is -net, the rest -nic */
    int run;                          /* cfg_expand_argv(): these options run a VM here (cfg_confined()) */
} CfgArgs;

/* cfg_confined()'s list; made at start-up by the one thread there is */
static char *cfg_conf[CFG_MAX_ITEMS];
static size_t cfg_conf_dir[CFG_MAX_ITEMS];
static int cfg_nconf;
int cfg_confined(const char *path, size_t *dirlen)
{
    for (int i = 0; i < cfg_nconf; i++)
        if (!strcmp(cfg_conf[i], path)) { if (dirlen) *dirlen = cfg_conf_dir[i]; return 1; }
    return 0;
}

static int cfg_push(CfgArgs *a, char *s)
{
    if (!s) return 0;
    if (a->n + 1 >= a->cap) {
        int cap = a->cap ? a->cap * 2 : 32;
        char **v = (char **)realloc(a->v, (size_t)cap * sizeof *v);
        if (!v) { free(s); return 0; }
        a->v = v; a->cap = cap;
    }
    a->v[a->n++] = s;
    a->v[a->n] = NULL;
    return 1;
}
static char *cfg_strdup(const char *s, size_t n)
{
    /* every caller passes a piece of one lexed line, and cfg_lex_lim()
     * refuses lines longer than CFG_MAX_LINE; anything longer cannot come
     * from a config file - fail closed instead of allocating it
     * (AGENTS.md rule 8; CodeQL cpp/uncontrolled-allocation-size) */
    if (n > CFG_MAX_LINE) return NULL;
    char *d = (char *)malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}

/* one of our own strings, any length (the folder's part is the user's) */
static char *cfg_strdup_any(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

int cfg_is_abs(const char *p)
{
    if (p[0] == '/') return 1;
    if (cfg_win_paths) {
        if (p[0] == '\\') return 1;
        if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') return 1;
    }
    return 0;
}
/* A file vslop writes, named in the VM file: it stays inside the VM's
 * folder (AGENTS.md security rules 1 and 4: a path found in a file).
 * dsnap_path_inside()'s rule for a file not there yet, kept here as text
 * so the config reader links alone: relative, no drive or stream (':'),
 * no ".." part, both separators on every platform. 1 = inside. */
int cfg_path_inside(const char *path, size_t n)
{
    if (!n || path[0] == '/' || path[0] == '\\' || memchr(path, ':', n)) return 0;
    for (size_t i = 0; i < n; ) {
        size_t k = i;
        while (k < n && path[k] != '/' && path[k] != '\\') k++;
        if (k - i == 2 && path[i] == '.' && path[i + 1] == '.') return 0;
        i = k + 1;
    }
    return 1;
}
/* path (n bytes) made relative to the config's folder unless absolute. A
 * result that would start with '-' gets "./" in front: main() would read it
 * as the next option otherwise (-guest-tools takes its FILE only when the
 * next word is not an option). */
static char *cfg_resolve(const CfgArgs *a, const char *path, size_t n)
{
    /* as in cfg_strdup(): n is a piece of one line (at most CFG_MAX_LINE,
     * checked by cfg_lex_lim()); refuse anything longer - the copy into
     * tmp[] below and the allocation both assume it */
    if (n > CFG_MAX_LINE) return NULL;
    char tmp[CFG_MAX_LINE + 1];
    memcpy(tmp, path, n); tmp[n] = 0;
    if (!a->dirlen && tmp[0] == '-') {
        char *d = (char *)malloc(n + 3);
        if (d) { memcpy(d, "./", 2); memcpy(d + 2, tmp, n + 1); }
        return d;
    }
    if (cfg_is_abs(tmp) || !a->dirlen) return cfg_strdup(tmp, n);
    char *d = (char *)malloc(a->dirlen + n + 1);
    if (!d) return NULL;
    memcpy(d, a->dir, a->dirlen);
    memcpy(d + a->dirlen, tmp, n + 1);
    return d;
}

/* cfg_resolve() for a file that has to stay inside the folder: kept for
 * cfg_confined(). NULL with err set: out of memory, or too many. */
static char *cfg_resolve_inside(const CfgArgs *a, int line, const char *path, size_t n, char *err, size_t errn)
{
    char *f = cfg_resolve(a, path, n), *k;
    if (f && (!a->run || cfg_confined(f, NULL))) return f;
    if (f && cfg_nconf == CFG_MAX_ITEMS) {
        snprintf(err, errn, "line %d: too many files named in the VM's folder", line);
    } else if (f && (k = cfg_strdup_any(f)) != NULL) {
        cfg_conf[cfg_nconf] = k;
        cfg_conf_dir[cfg_nconf++] = a->dirlen;
        return f;
    } else snprintf(err, errn, "out of memory");
    free(f);
    return NULL;
}

/* A net line's part that names a file (capture=, dns-hosts=, dns-log=):
 * the length of its "KEY=", 0 = none (or no FILE after it). */
static size_t cfg_net_file_key(const char *q, size_t pl)
{
    static const char *const keys[] = { "capture=", "dns-hosts=", "dns-log=" };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        size_t kl = strlen(keys[i]);
        if (pl > kl && !strncmp(q, keys[i], kl)) return kl;
    }
    return 0;
}
/* A switch's word: 1 on, 0 off, -1 neither. */
static int cfg_switch(const char *v)
{
    if (!strcmp(v, "on") || !strcmp(v, "yes") || !strcmp(v, "true") || !strcmp(v, "1")) return 1;
    return !strcmp(v, "off") || !strcmp(v, "no") || !strcmp(v, "false") || !strcmp(v, "0") ? 0 : -1;
}

static int cfg_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    CfgArgs *a = (CfgArgs *)ctx;
    const CfgOpt *o = cfg_find_opt(key);
    if (!o) {
        if (!strcmp(key, "config")) snprintf(err, errn, "line %d: a config file cannot load another one", line);
        else snprintf(err, errn, "line %d: unknown option '%s'", line, key);
        return 0;
    }
    if (o->kind == CFG_INFO) return 1;
    if (o->kind == CFG_FORMAT) {
        long f = 0;
        for (const char *p = val ? val : ""; *p; p++) {
            if (*p < '0' || *p > '9' || f > 1000) { f = -1; break; }
            f = f * 10 + (*p - '0');
        }
        if (!val || f < 1) { snprintf(err, errn, "line %d: format: a number (1 or 2)", line); return 0; }
        if (f > CFG_FORMAT_MAX) {
            snprintf(err, errn, "line %d: this VM is in format %ld, written by a newer vslop; this one reads formats 1-%d",
                     line, f, CFG_FORMAT_MAX);
            return 0;
        }
        return 1;
    }
    if (o->kind == CFG_NET) {
        if (!val || !*val) { snprintf(err, errn, "line %d: 'net' needs a value", line); return 0; }
        const char *opt = !strcmp(val, "none") ? "-net" : a->nnet++ ? "-nic" : "-net";
        if (!strcmp(val, "none") && a->nnet) { snprintf(err, errn, "line %d: net = none after a network card", line); return 0; }
        /* every capture=FILE, dns-hosts=FILE and dns-log=FILE: inside the VM's
         * folder (as audio = wav:, SEC-014), made absolute */
        size_t cap = strlen(val) + 1 + a->dirlen + 2, o = 0;   /* each part grows by the folder (or "./") at most */
        for (const char *q = val; *q; q++) if (*q == ',') cap += a->dirlen + 2;
        char *out = (char *)malloc(cap);
        if (!out) goto oom;
        for (const char *q = val; ; ) {
            size_t pl = strcspn(q, ","), kl = cfg_net_file_key(q, pl);
            if (kl) {
                if (!cfg_path_inside(q + kl, pl - kl)) {
                    free(out);
                    snprintf(err, errn, "line %d: net = ...,%.*sFILE: FILE must be inside the VM's folder (a name relative to it, no '..')", line, (int)kl, q);
                    return 0;
                }
                if (memchr(a->dir, ',', a->dirlen)) {   /* it would end the FILE there: another file, or an option */
                    free(out);
                    snprintf(err, errn, "line %d: net = ...,%.*sFILE: the path of the VM's folder has a comma; rename the folder", line, (int)kl, q);
                    return 0;
                }
                char *f = cfg_resolve_inside(a, line, q + kl, pl - kl, err, errn);
                if (!f) { free(out); return 0; }
                size_t fl = strlen(f);
                if (o + kl + fl + 1 > cap) { free(f); free(out); goto oom; }   /* cannot happen: cap counts it */
                memcpy(out + o, q, kl); memcpy(out + o + kl, f, fl); o += kl + fl;
                free(f);
            } else {
                memcpy(out + o, q, pl); o += pl;
            }
            q += pl;
            if (!*q) break;
            out[o++] = *q++;   /* the comma */
        }
        out[o] = 0;
        if (!cfg_push(a, cfg_strdup(opt, strlen(opt)))) { free(out); goto oom; }
        if (!cfg_push(a, out)) goto oom;
        return 1;
    }
    if (o->kind == CFG_DRIVE) {   /* [opts,]file=PATH[,opts] or PATH[,opts]: out as opts,file=RESOLVED */
        if (!val || !*val) { snprintf(err, errn, "line %d: '%s' needs a value: FILE[,bus=...][,media=...][,ro]", line, key); return 0; }
        static const char *const dopt[] = { "ro", "bus=", "media=" };
        char opts[CFG_MAX_LINE + 1];
        size_t on = 0, vl = strlen(val);
        const char *f = NULL, *p = val;
        size_t fl = 0;
        for (;;) {   /* leading options up to file= */
            if (!strncmp(p, "file=", 5)) { f = p + 5; fl = strlen(f); break; }
            size_t n = strcspn(p, ",");
            int known = 0;
            for (int k = 0; k < 3; k++) {
                size_t kl = strlen(dopt[k]);
                if (k ? (n > kl && !strncmp(p, dopt[k], kl)) : (n == 2 && !strncmp(p, "ro", 2))) known = 1;
            }
            if (known && !p[n]) { snprintf(err, errn, "line %d: %s: no file", line, key); return 0; }
            if (!known) break;
            memcpy(opts + on, p, n + 1); on += n + 1;   /* with its comma */
            p += n + 1;
        }
        if (!f) { f = p; fl = vl - (size_t)(p - val); }
        {   /* known options off the path's end (also after file=, as -drive takes them) */
            for (;;) {
                const char *c = NULL;
                for (size_t k = fl; k-- > 0; ) if (f[k] == ',') { c = f + k; break; }
                if (!c) break;
                size_t n = fl - (size_t)(c - f) - 1;
                int known = 0;
                for (int k = 0; k < 3; k++) {
                    size_t kl = strlen(dopt[k]);
                    if (k ? (n > kl && !strncmp(c + 1, dopt[k], kl)) : (n == 2 && !strncmp(c + 1, "ro", 2))) known = 1;
                }
                if (!known) break;
                memcpy(opts + on, c + 1, n); on += n; opts[on++] = ',';
                fl = (size_t)(c - f);
            }
        }
        if (!fl) { snprintf(err, errn, "line %d: %s: no file", line, key); return 0; }
        char *path = cfg_resolve(a, f, fl);
        if (!path) goto oom;
        size_t n2 = on + 5 + strlen(path) + 1;
        char *out = (char *)malloc(n2);
        if (out) snprintf(out, n2, "%.*sfile=%s", (int)on, opts, path);
        free(path);
        if (!cfg_push(a, cfg_strdup("-drive", 6)) || !cfg_push(a, out)) goto oom;
        return 1;
    }
    if (o->kind == CFG_GONE) {   /* only "sandbox" so far */
        fprintf(stderr, "vslop: " SANDBOX_GONE "; '%s' in %s ignored\n", key, a->dir);
        return 1;
    }
    if (o->kind == CFG_AUDIO) {
        if (val && !strcmp(val, "off")) return 1;
        if (val && (!*val || !strcmp(val, "on"))) val = NULL;
        if (val && val[0] == '-') { snprintf(err, errn, "line %d: audio: host, none or wav:FILE", line); return 0; }
        if (!cfg_push(a, cfg_strdup("-audio", 6))) goto oom;
        if (!val) return 1;
        char *out = NULL;
        if (!strncmp(val, "wav:", 4) && val[4]) {
            if (!cfg_path_inside(val + 4, strlen(val + 4))) {
                snprintf(err, errn, "line %d: audio = wav:FILE: FILE must be inside the VM's folder (a name relative to it, no '..')", line);
                return 0;
            }
            char *f = cfg_resolve_inside(a, line, val + 4, strlen(val + 4), err, errn);
            if (!f) return 0;
            size_t n2 = strlen(f) + 5;
            out = (char *)malloc(n2);
            if (out) snprintf(out, n2, "wav:%s", f);
            free(f);
        } else out = cfg_strdup(val, strlen(val));
        if (!cfg_push(a, out)) goto oom;
        return 1;
    }
    if (!strcmp(key, "hyperv") && (!val || !*val)) val = "on";   /* "hyperv" alone, as "-hyperv" alone */
    if (!strcmp(key, "guest-tools") && val) {   /* always the disc next to vslop: an older file's path is read as "on" */
        int sw = cfg_switch(val);
        if (sw == 0) return 1;
        if (sw < 0) fprintf(stderr, "vslop: guest-tools in the VM's file names a disc; vslop uses the one that came with it (guest-tools = on)\n");
        val = NULL;
    }
    int onoff_off = 0;   /* CFG_ONOFF = off: "-key off" */
    if (o->kind == CFG_FLAG || o->kind == CFG_ONOFF) {
        if (val) {
            if (!strcmp(val, "off") || !strcmp(val, "no") || !strcmp(val, "false") || !strcmp(val, "0")) {
                if (o->kind == CFG_FLAG) return 1;
                onoff_off = 1;
            } else if (strcmp(val, "on") && strcmp(val, "yes") && strcmp(val, "true") && strcmp(val, "1")) {
                snprintf(err, errn, "line %d: '%s' is a switch: no value, or on/off", line, key);
                return 0;
            }
        }
    } else if (!val || !*val) {
        snprintf(err, errn, "line %d: '%s' needs a value", line, key);
        return 0;
    }
    char opt[CFG_MAX_KEY + 2];
    snprintf(opt, sizeof opt, "-%s", key);
    if (!cfg_push(a, cfg_strdup(opt, strlen(opt)))) goto oom;
    if (onoff_off && !cfg_push(a, cfg_strdup("off", 3))) goto oom;
    if (o->kind == CFG_FLAG || o->kind == CFG_ONOFF) return 1;
    if (o->kind == CFG_PATH && !strcmp(key, "tpm") && !strcmp(val, "none")) {   /* -tpm none: a word, not a file */
        if (!cfg_push(a, cfg_strdup(val, 4))) goto oom;
        return 1;
    }
    if (o->kind == CFG_PATH && (!strcmp(key, "bios") || !strcmp(key, "bios-vars-from")) &&
        !strncmp(val, "bundled:", 8)) {   /* the firmware next to vslop (core/fw_bundled.h): a word, not a path */
        if (!cfg_push(a, cfg_strdup(val, strlen(val)))) goto oom;
        return 1;
    }
    size_t vl = strlen(val);
    char *out;
    if (o->kind == CFG_PATH) out = cfg_resolve(a, val, vl);
    else if (o->kind == CFG_SHARE) {           /* TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]: DIR is a path */
        const char *eq = strchr(val, '=');
        if (!eq || eq == val || !eq[1]) { snprintf(err, errn, "line %d: share: expected TAG=DIR[,ro]", line); return 0; }
        size_t dl = strlen(eq + 1);
        /* the options at the end (dev_virtiofs.c's vfs_parse_opt() checks them) */
        for (;;) {
            const char *d = eq + 1, *c = NULL;
            for (size_t k = dl; k-- > 0; ) if (d[k] == ',') { c = d + k; break; }
            if (!c) break;
            size_t ol = dl - (size_t)(c - d) - 1;
            if (!(ol == 2 && !memcmp(c + 1, "ro", 2)) && !(ol > 8 && !memcmp(c + 1, "reserve=", 8)) &&
                !(ol > 4 && (!memcmp(c + 1, "uid=", 4) || !memcmp(c + 1, "gid=", 4)))) break;
            dl = (size_t)(c - d);
        }
        if (!dl) { snprintf(err, errn, "line %d: share: expected TAG=DIR[,ro]", line); return 0; }
        const char *opts = eq + 1 + dl;
        char *dir = cfg_resolve(a, eq + 1, dl);
        if (!dir) goto oom;
        size_t tl = (size_t)(eq + 1 - val), n2 = tl + strlen(dir) + strlen(opts) + 1;
        out = (char *)malloc(n2);
        if (out) snprintf(out, n2, "%.*s%s%s", (int)tl, val, dir, opts);
        free(dir);
    } else out = cfg_strdup(val, vl);
    if (!cfg_push(a, out)) goto oom;
    return 1;
oom:
    snprintf(err, errn, "out of memory");
    return 0;
}

/* The options in buf (a config file's n bytes; buf[n] writable) as a NULL-
 * terminated array of malloc'ed strings, *count of them; path is the file's
 * name, for its folder. NULL with err set on failure. */
static char **cfg_parse_for(int run, const char *path, char *buf, size_t n, int *count, char *err, size_t errn)
{
    CfgArgs a;
    memset(&a, 0, sizeof a);
    a.run = run;
    a.dir = path;
    for (const char *s = path; *s; s++)
        if (*s == '/' || (cfg_win_paths && (*s == '\\' || (s == path + 1 && *s == ':')))) a.dirlen = (size_t)(s - path) + 1;
    if (!cfg_push(&a, cfg_strdup("", 0))) { snprintf(err, errn, "out of memory"); return NULL; }   /* placeholder, dropped */
    if (!cfg_lex(buf, n, cfg_item, &a, err, errn)) {
        for (int i = 0; i < a.n; i++) free(a.v[i]);
        free(a.v);
        return NULL;
    }
    free(a.v[0]);
    memmove(a.v, a.v + 1, (size_t)a.n * sizeof *a.v);   /* the NULL moves too */
    *count = a.n - 1;
    return a.v;
}
char **cfg_parse(const char *path, char *buf, size_t n, int *count, char *err, size_t errn)
{
    return cfg_parse_for(0, path, buf, n, count, err, errn);
}

/* ------------------------------------------------ disk lines (0.6 hot-plug) */
typedef struct { CfgArgs a; const char *file; int line; } CfgFind;
static int cfg_find_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    CfgFind *f = (CfgFind *)ctx;
    const CfgOpt *o = cfg_find_opt(key);
    if (!o || o->kind != CFG_DRIVE || f->line) return 1;   /* every other line: not ours to check here */
    int n0 = f->a.n;
    if (!cfg_item(&f->a, line, key, val, err, errn)) return 1;   /* a bad disk line is not the one */
    const char *v = f->a.n == n0 + 2 ? f->a.v[n0 + 1] : NULL, *fp = v ? strstr(v, "file=") : NULL;
    if (fp && (fp == v || fp[-1] == ',') && !strcmp(fp + 5, f->file)) f->line = line;
    while (f->a.n > n0) free(f->a.v[--f->a.n]);
    return 1;
}
int cfg_disk_line(const char *path, const char *txt, size_t n, const char *file)
{
    if (n > CFG_MAX_FILE) return 0;
    char *buf = (char *)malloc(n + 1), err[200];
    if (!buf) return 0;
    memcpy(buf, txt, n);
    CfgFind f;
    memset(&f, 0, sizeof f);
    f.a.dir = path;
    for (const char *s = path; *s; s++)
        if (*s == '/' || (cfg_win_paths && (*s == '\\' || (s == path + 1 && *s == ':')))) f.a.dirlen = (size_t)(s - path) + 1;
    f.file = file;
    if (!cfg_lex(buf, n, cfg_find_item, &f, err, sizeof err)) f.line = 0;
    free(f.a.v);
    free(buf);
    return f.line;
}
size_t cfg_disk_edit(const char *txt, size_t n, int drop_line, const char *add, char *out, size_t cap)
{
    size_t o = 0, i = 0;
    int line = 0;
    if (n >= 3 && (unsigned char)txt[0] == 0xEF && (unsigned char)txt[1] == 0xBB && (unsigned char)txt[2] == 0xBF) {
        if (cap < 3) return 0;
        memcpy(out, txt, 3); o = i = 3;
    }
    while (i < n) {
        const char *e = (const char *)memchr(txt + i, '\n', n - i);
        size_t end = e ? (size_t)(e - txt) + 1 : n;
        if (++line != drop_line) {
            if (end - i > cap - o) return 0;
            memcpy(out + o, txt + i, end - i);
            o += end - i;
        }
        i = end;
    }
    if (add) {
        size_t al = strlen(add);
        int nl = o && out[o - 1] != '\n';
        if (al + 7 + 2 + (size_t)nl > cap - o) return 0;
        if (nl) out[o++] = '\n';
        o += (size_t)snprintf(out + o, cap - o, "disk = %s\n", add);
    }
    return o;
}

typedef struct { const char *key; int line[CFG_MAX_ITEMS], n; } CfgKeyLines;
static int cfg_key_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    CfgKeyLines *k = (CfgKeyLines *)ctx;
    (void)val; (void)err; (void)errn;
    if (!strcmp(key, k->key) && k->n < CFG_MAX_ITEMS) k->line[k->n++] = line;
    return 1;
}
int cfg_key_edit(const char *txt, size_t n, const char *key, const char *val, char *out, size_t cap, size_t *outn)
{
    char err[200], add[CFG_MAX_KEY + 64];
    CfgKeyLines k = { key, { 0 }, 0 };
    if (n > CFG_MAX_FILE) return 0;
    char *copy = (char *)malloc(n + 1);   /* the lexer writes into it */
    if (!copy) return 0;
    memcpy(copy, txt, n);
    int ok = cfg_lex(copy, n, cfg_key_item, &k, err, sizeof err), line = 0, seen = 0;
    free(copy);
    int al = val ? snprintf(add, sizeof add, "%s = %s\n", key, val) : 0;
    if (!ok || al < 0 || (size_t)al >= sizeof add) return 0;
    size_t o = 0;
    for (size_t i = 0, end; i < n; i = end) {
        const char *e = (const char *)memchr(txt + i, '\n', n - i);
        end = e ? (size_t)(e - txt) + 1 : n;
        line++;
        const char *from = txt + i;
        size_t len = end - i;
        if (seen < k.n && k.line[seen] == line) {   /* the line keeps its ending, the file its byte order mark */
            size_t bom = !i && n >= 3 && !memcmp(txt, "\xEF\xBB\xBF", 3) ? 3 : 0;
            int cr = len > 1 && from[len - 1] == '\n' && from[len - 2] == '\r';
            if (bom > cap - o) return 0;
            memcpy(out + o, txt, bom);
            o += bom;
            from = add;
            len = seen++ ? 0 : (size_t)al;
            if (len && cr) {
                if (len + 1 > cap - o) return 0;
                memcpy(out + o, add, len - 1);
                o += len - 1;
                from = "\r\n";
                len = 2;
            }
        }
        if (len > cap - o) return 0;
        memcpy(out + o, from, len);
        o += len;
    }
    if (val && !k.n) {
        int nl = o && out[o - 1] != '\n';
        if ((size_t)al + (size_t)nl > cap - o) return 0;
        if (nl) out[o++] = '\n';
        memcpy(out + o, add, (size_t)al);
        o += (size_t)al;
    }
    *outn = o;
    return 1;
}

/* Read a config file whole: malloc'ed, *n bytes plus a NUL. NULL with err. */
static char *cfg_read_file(const char *path, size_t *n, char *err, size_t errn)
{
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errn, "cannot open it"); return NULL; }
    char *buf = (char *)malloc(CFG_MAX_FILE + 2);
    size_t got = buf ? fread(buf, 1, CFG_MAX_FILE + 1, f) : 0;
    int bad = !buf || ferror(f);
    fclose(f);
    if (bad) { free(buf); snprintf(err, errn, "cannot read it"); return NULL; }
    if (got > CFG_MAX_FILE) { free(buf); snprintf(err, errn, "larger than %d KB", CFG_MAX_FILE / 1024); return NULL; }
    buf[got] = 0;
    *n = got;
    return buf;
}

/* Replace "-config FILE" (or "--config FILE") in *argv by the file's options.
 * Nothing to do without one. 1 = ok, 0 = err says why. The new argv and its
 * strings live as long as the process. */
const char *cfg_file;

int cfg_expand_argv(int *argc, char ***argv, char *err, size_t errn)
{
    int at = -1;
    for (int i = 1; i < *argc; i++) {
        const char *s = (*argv)[i];
        if (strcmp(s, "-config") && strcmp(s, "--config")) continue;
        if (at >= 0) { snprintf(err, errn, "-config: only one config file"); return 0; }
        if (i + 1 >= *argc) { snprintf(err, errn, "-config needs a file name"); return 0; }
        at = i++;
    }
    if (at < 0) return 1;
    const char *path = (*argv)[at + 1];
    cfg_file = path;
    char why[200];
    size_t n = 0;
    char *buf = cfg_read_file(path, &n, why, sizeof why);
    int cnt = 0;
    char **opts = buf ? cfg_parse_for(1, path, buf, n, &cnt, why, sizeof why) : NULL;
    free(buf);
    if (!opts) { snprintf(err, errn, "-config %s: %s", path, why); return 0; }
    int nn = *argc - 2 + cnt;
    char **v = (char **)malloc((size_t)(nn + 1) * sizeof *v);
    if (!v) { snprintf(err, errn, "out of memory"); return 0; }
    int j = 0;
    for (int i = 0; i < at; i++) v[j++] = (*argv)[i];
    for (int i = 0; i < cnt; i++) v[j++] = opts[i];
    for (int i = at + 2; i < *argc; i++) v[j++] = (*argv)[i];
    v[j] = NULL;
    free(opts);
    *argc = nn;
    *argv = v;
    return 1;
}
