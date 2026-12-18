/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_config.h - "-config FILE": a VM's settings in a text file.
 *
 * One option per line, in the command line's own words without the dash:
 *
 *     # Windows 11
 *     m      = 8192
 *     smp    = 2
 *     bios   = C:\vslop\OVMF.fd
 *     hda    = win11.img            relative: to this file's folder
 *     cdrom  = D:\iso\Win11 23H2.iso
 *     tpm    = win11.tpm
 *     usb
 *     net    = user
 *
 * A line is "key = value", "key value", or a bare "key" for a switch; a key
 * may keep its dash ("-usb", "--usb"). "#" starts a comment, but only at the
 * start of a line, so values (paths) may hold "#", spaces and any UTF-8.
 * A value in double quotes keeps leading and trailing spaces; there are no
 * escapes. A switch may say "= on" / "= off" (also yes/no, true/false, 1/0).
 * "name" and "os" describe the VM for the manager and are ignored here.
 *
 * cfg_expand_argv() replaces "-config FILE" in argv with the options the file
 * holds, so main()'s ordinary parser reads them and nothing is parsed twice;
 * options after -config on the command line win over the file's (the parser
 * takes the last value). Paths that are not absolute are made relative to
 * the file's folder.
 *
 * The file is untrusted input: at most CFG_MAX_FILE bytes, CFG_MAX_LINE per
 * line, CFG_MAX_ITEMS options, valid UTF-8 with no control characters, and
 * only the keys in cfg_opts[] - each one an option the command line already
 * has, so a config can do nothing a command line could not. -config itself
 * and -create are not keys: no recursion, no file creation.
 *
 * Windows: vslop.exe's manifest sets the process code page to UTF-8, so the
 * UTF-8 paths read here reach CreateFileA() as they are.
 *
 * Included by src/vslop.c and src/vslop_kvm.c (and the manager, for the
 * lexer); tests/test_config.c tests it.
 */
#ifndef VSLOP_CONFIG_H
#define VSLOP_CONFIG_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CFG_MAX_FILE  65536
#define CFG_MAX_LINE  4096
#define CFG_MAX_ITEMS 256
#define CFG_MAX_KEY   31

enum { CFG_FLAG, CFG_VALUE, CFG_PATH, CFG_SHARE, CFG_INFO };
typedef struct { const char *key; int kind; } CfgOpt;
static const CfgOpt cfg_opts[] = {
    { "m", CFG_VALUE },      { "smp", CFG_VALUE },    { "bios", CFG_PATH },    { "bios-vars", CFG_PATH },  { "bios-vars-from", CFG_PATH },
    { "kernel", CFG_PATH },  { "initrd", CFG_PATH },  { "append", CFG_VALUE },
    { "hda", CFG_PATH },     { "fda", CFG_PATH },     { "cdrom", CFG_PATH },
    { "boot", CFG_VALUE },   { "tpm", CFG_PATH },     { "net", CFG_VALUE },
    { "kbd", CFG_VALUE },    { "rtc", CFG_VALUE },    { "vga", CFG_VALUE },    { "uuid", CFG_VALUE },
    { "control", CFG_VALUE },{ "serial", CFG_VALUE },
    { "accel", CFG_VALUE },  { "display", CFG_VALUE },{ "share", CFG_SHARE },
    { "usb", CFG_FLAG },     { "nested", CFG_FLAG },  { "ahci", CFG_FLAG },
    { "ide", CFG_FLAG },     { "noapic", CFG_FLAG },  { "nofast", CFG_FLAG },
    { "gditext", CFG_FLAG }, { "guest-tools", CFG_PATH },
    { "name", CFG_INFO },    { "os", CFG_INFO },
};

static const CfgOpt *cfg_find_opt(const char *key)
{
    for (size_t i = 0; i < sizeof cfg_opts / sizeof cfg_opts[0]; i++)
        if (!strcmp(cfg_opts[i].key, key)) return &cfg_opts[i];
    return NULL;
}

/* Paths follow Windows' rules in the Windows build (the unit test switches) */
#ifdef _WIN32
static int cfg_win_paths = 1;
#else
static int cfg_win_paths = 0;
#endif

/* Length of the valid UTF-8 sequence at s (n bytes left), 0 if invalid:
 * no overlong forms, no surrogates, nothing above U+10FFFF. */
static size_t cfg_utf8_len(const unsigned char *s, size_t n)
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

/* Called for each option line: key (lower case, no dash) and value (NULL
 * when the line has none). Return 0 with err set to stop. */
typedef int (*cfg_item_fn)(void *ctx, int line, const char *key, const char *val, char *err, size_t errn);

/* Split buf (n bytes; buf[n] must be writable: the lexer writes NULs into
 * the buffer) into option lines. 1 = ok, 0 = err holds "line N: why". */
static int cfg_lex(char *buf, size_t n, cfg_item_fn fn, void *ctx, char *err, size_t errn)
{
    if (n > CFG_MAX_FILE) { snprintf(err, errn, "larger than %d KB", CFG_MAX_FILE / 1024); return 0; }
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
        if (++items > CFG_MAX_ITEMS) { snprintf(err, errn, "line %d: more than %d options", line, CFG_MAX_ITEMS); return 0; }
        if (!fn(ctx, line, key, val, err, errn)) return 0;
        p = next;
    }
    return 1;
}

/* ------------------------------------------------------- to an argv */
typedef struct {
    char **v; int n, cap;
    const char *dir; size_t dirlen;   /* the config file's folder, with its separator */
} CfgArgs;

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
    char *d = (char *)malloc(n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}

static int cfg_is_abs(const char *p)
{
    if (p[0] == '/') return 1;
    if (cfg_win_paths) {
        if (p[0] == '\\') return 1;
        if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':') return 1;
    }
    return 0;
}
/* path (n bytes) made relative to the config's folder unless absolute. A
 * result that would start with '-' gets "./" in front: main() would read it
 * as the next option otherwise (-guest-tools takes its FILE only when the
 * next word is not an option). */
static char *cfg_resolve(const CfgArgs *a, const char *path, size_t n)
{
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
    if (o->kind == CFG_FLAG) {
        if (val) {
            if (!strcmp(val, "off") || !strcmp(val, "no") || !strcmp(val, "false") || !strcmp(val, "0")) return 1;
            if (strcmp(val, "on") && strcmp(val, "yes") && strcmp(val, "true") && strcmp(val, "1")) {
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
    if (o->kind == CFG_FLAG) return 1;
    size_t vl = strlen(val);
    char *out;
    if (o->kind == CFG_PATH) out = cfg_resolve(a, val, vl);
    else if (o->kind == CFG_SHARE) {           /* TAG=DIR[,ro]: DIR is a path */
        const char *eq = strchr(val, '=');
        if (!eq || eq == val || !eq[1]) { snprintf(err, errn, "line %d: share: expected TAG=DIR[,ro]", line); return 0; }
        size_t dl = strlen(eq + 1);
        int ro = dl > 3 && !strcmp(eq + 1 + dl - 3, ",ro");
        if (ro) dl -= 3;
        char *dir = cfg_resolve(a, eq + 1, dl);
        if (!dir) goto oom;
        size_t tl = (size_t)(eq + 1 - val), n2 = tl + strlen(dir) + 4;
        out = (char *)malloc(n2);
        if (out) snprintf(out, n2, "%.*s%s%s", (int)tl, val, dir, ro ? ",ro" : "");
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
static char **cfg_parse(const char *path, char *buf, size_t n, int *count, char *err, size_t errn)
{
    CfgArgs a;
    memset(&a, 0, sizeof a);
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
#ifdef __GNUC__
__attribute__((unused))
#endif
static int cfg_expand_argv(int *argc, char ***argv, char *err, size_t errn)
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
    char why[200];
    size_t n = 0;
    char *buf = cfg_read_file(path, &n, why, sizeof why);
    int cnt = 0;
    char **opts = buf ? cfg_parse(path, buf, n, &cnt, why, sizeof why) : NULL;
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

#endif /* VSLOP_CONFIG_H */
