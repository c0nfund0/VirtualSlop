/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_import.h - vslop-manager's "Import command line": a vslop
 * command line (pasted, or a .bat/.cmd file) made into a VM folder.
 *
 *   1. imp_split(): the text as cmd.exe would run it - the line that starts
 *      vslop.exe (other lines: cd/pushd give the working folder, set
 *      VSLOP_DEBUG the debug flags, the rest is ignored with a note),
 *      ^ / ` / \ line continuations, %~dp0 and %VAR%, ^ escapes, the
 *      command cut at an unquoted & | < >, then the C runtime's argument
 *      rules (backslashes before quotes).
 *   2. vslop.exe -check-args OPTIONS (core/options.h): vslop's own option
 *      table checks every option and value and says which are a VM's
 *      settings and which belong to one run; imp_check_parse() reads the
 *      answer. There is no second list of options here.
 *   3. imp_build(): the options as a MgrVm (vm.cfg through mgr_vm_item(),
 *      the same code that reads vm.cfg), paths made absolute (images: and
 *      disks: are tools/vslop_mgr.py's folders, not paths), what is left
 *      out and why, files that do not exist, defaults that changed.
 *   4. imp_plan(): the disks used where they are, moved (a rename on the
 *      same drive) or copied into the VM's folder; TPM state and UEFI
 *      variables follow the disk.
 *
 * Plain C on UTF-8, no Windows calls: tests/test_import.c runs it on Linux
 * against the real option table. manager_win.c is the dialog around it.
 */
#ifndef MANAGER_IMPORT_H
#define MANAGER_IMPORT_H
#include "manager_core.h"
#include <stdarg.h>

#define IMP_ARGS  160             /* words in the command */
#define IMP_MSGS  64
#define IMP_TEXT  65536           /* bytes of pasted text or .bat file */
#define IMP_FILES (2 + MGR_DISKS + 2)

enum { IMP_ERROR, IMP_DROP, IMP_WARN, IMP_NOTE };
typedef struct { int sev; char text[600]; } ImpMsg;
typedef struct { ImpMsg m[IMP_MSGS]; int n; } ImpMsgs;

static void imp_say(ImpMsgs *l, int sev, const char *fmt, ...)
{
    if (l->n >= IMP_MSGS) {   /* full: the last one says so (an error stays an error) */
        ImpMsg *m = &l->m[IMP_MSGS - 1];
        if (sev < m->sev) m->sev = sev;
        snprintf(m->text, sizeof m->text, "... and more (only the first %d are shown)", IMP_MSGS - 1);
        return;
    }
    ImpMsg *m = &l->m[l->n++];
    m->sev = sev;
    va_list a;
    va_start(a, fmt);
    vsnprintf(m->text, sizeof m->text, fmt, a);
    va_end(a);
}
static int imp_count(const ImpMsgs *l, int sev)
{
    int n = 0;
    for (int i = 0; i < l->n; i++) n += l->m[i].sev == sev;
    return n;
}
/* All of them as text, one a line, each with its kind in front (CRLF for an edit control) */
static void imp_msgs_text(const ImpMsgs *l, const char *nl, char *out, size_t outn)
{
    static const char *const kind[] = { "Error: ", "Left out: ", "Warning: ", "Note: " };
    size_t o = 0;
    out[0] = 0;
    for (int s = IMP_ERROR; s <= IMP_NOTE; s++)
        for (int i = 0; i < l->n; i++) {
            if (l->m[i].sev != s) continue;
            int w = snprintf(out + o, outn - o, "%s%s%s", kind[s], l->m[i].text, nl);
            if (w < 0 || (size_t)w >= outn - o) return;
            o += (size_t)w;
        }
}

/* the file name in a path (after the last / or \) */
static const char *imp_base(const char *p)
{
    const char *b = p;
    for (const char *s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}
static int imp_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return !*a && !*b;
}
static int imp_istr(const char *hay, const char *needle)   /* ASCII, case ignored */
{
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t k = 0;
        while (k < n && hay[k] && tolower((unsigned char)hay[k]) == tolower((unsigned char)needle[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ 1. split */
typedef struct {
    char prog[MGR_PATH];          /* the program word; "" when the text was options only */
    int argc;                     /* the options: argv[0..argc-1], without the program */
    char argv[IMP_ARGS][MGR_PATH];
    char cwd[MGR_PATH];           /* a cd / pushd / start /d line's folder; "" none */
    char debug[128];              /* "set VSLOP_DEBUG=..." */
    int found;                    /* a command was found */
    ImpMsgs msgs;
} ImpCmd;
/* the value of an environment variable, or NULL (manager_win.c: the manager's own) */
typedef const char *(*imp_env_fn)(void *ctx, const char *name);

typedef struct { char name[64]; char val[MGR_PATH]; } ImpSet;
typedef struct {
    const char *batdir;           /* the .bat file's folder ("" pasted text): %~dp0 */
    imp_env_fn env; void *ctx;
    ImpSet set[16]; int nset;     /* "set NAME=VALUE" lines so far */
} ImpSplitCtx;

/* %~dp0, %NAME% and %% in line (as cmd.exe does before anything else) into
 * out. 0 = too long. */
static int imp_expand(ImpSplitCtx *x, ImpCmd *c, const char *line, char *out, size_t outn)
{
    size_t o = 0;
#define EOUT(s, n) do { if (o + (n) >= outn) return 0; memcpy(out + o, (s), (n)); o += (n); } while (0)
    for (const char *p = line; *p; ) {
        if (*p != '%') { EOUT(p, 1); p++; continue; }
        if (p[1] == '%') { EOUT("%", 1); p += 2; continue; }
        if (!strncmp(p, "%~dp0", 5)) {
            if (!x->batdir[0]) {
                imp_say(&c->msgs, IMP_ERROR, "%%~dp0 is the .bat file's folder, which pasted text does not say: open the .bat file with Open... instead, or write the folder out");
                EOUT("%~dp0", 5);
            } else {
                size_t bl = strlen(x->batdir);
                EOUT(x->batdir, bl);
                if (bl && x->batdir[bl - 1] != '\\' && x->batdir[bl - 1] != '/') EOUT(cfg_win_paths ? "\\" : "/", 1);
            }
            p += 5;
            continue;
        }
        const char *e = strchr(p + 1, '%');
        size_t nl = e ? (size_t)(e - p - 1) : 0;
        int name_ok = e && nl && nl < 64;
        for (size_t k = 0; name_ok && k < nl; k++) if (p[1 + k] == ' ' || p[1 + k] == '"') name_ok = 0;
        if (!name_ok) { EOUT(p, 1); p++; continue; }   /* a lone %: as it is */
        char name[64];
        memcpy(name, p + 1, nl); name[nl] = 0;
        const char *v = NULL;
        for (int i = x->nset - 1; i >= 0 && !v; i--) if (imp_ieq(x->set[i].name, name)) v = x->set[i].val;
        if (!v && x->env) v = x->env(x->ctx, name);
        if (v) EOUT(v, strlen(v));
        else {
            imp_say(&c->msgs, IMP_ERROR, "%%%s%% is not set here: write its value out", name);
            EOUT(p, nl + 2);
        }
        p = e + 1;
    }
#undef EOUT
    out[o] = 0;
    return 1;
}

/* cmd.exe's own part: ^ escapes outside quotes go, an unquoted & | < >
 * ends the command (2>, 1> lose their digit too). In place. */
static void imp_cmd_meta(ImpCmd *c, char *s, int lineno)
{
    int q = 0;
    char *o = s;
    for (char *p = s; *p; p++) {
        if (*p == '"') { q = !q; *o++ = *p; continue; }
        if (!q && *p == '^') { if (p[1]) *o++ = *++p; continue; }
        if (!q && (*p == '&' || *p == '|' || *p == '<' || *p == '>')) {
            if ((*p == '>' || *p == '<') && o > s && o[-1] >= '0' && o[-1] <= '9' && (o - 1 == s || o[-2] == ' ' || o[-2] == '\t')) o--;
            while (o > s && (o[-1] == ' ' || o[-1] == '\t')) o--;
            char rest[80];
            snprintf(rest, sizeof rest, "%.79s", p);
            imp_say(&c->msgs, IMP_NOTE, "line %d: \"%s%s\" is the shell's (a redirection or another command), not vslop's: left out",
                    lineno, rest, strlen(p) >= sizeof rest ? "..." : "");
            break;
        }
        *o++ = *p;
    }
    *o = 0;
}

/* the first word of a command (the program: quotes only group, no
 * backslash rules, as the C runtime reads argv[0]); *rest after it */
static int imp_prog_word(const char *s, char *out, size_t outn, const char **rest)
{
    size_t o = 0;
    int q = 0;
    while (*s == ' ' || *s == '\t') s++;
    for (; *s && (q || (*s != ' ' && *s != '\t')); s++) {
        if (*s == '"') { q = !q; continue; }
        if (o + 1 >= outn) return 0;
        out[o++] = *s;
    }
    out[o] = 0;
    *rest = s;
    return 1;
}
static int imp_is_vslop(const char *prog)
{
    const char *b = imp_base(prog);
    if (!strncmp(b, "%~dp0", 5)) b += 5;   /* not expanded (pasted text): said already */
    return imp_ieq(b, "vslop") || imp_ieq(b, "vslop.exe");
}
/* a word of a cd / pushd / start /d line, quotes off, made absolute against batdir */
static void imp_folder_word(ImpSplitCtx *x, const char *w, char *out, size_t outn)
{
    char t[MGR_PATH];
    size_t o = 0;
    for (; *w && o + 1 < sizeof t; w++) if (*w != '"') t[o++] = *w;
    while (o && (t[o - 1] == ' ' || t[o - 1] == '\t')) o--;
    t[o] = 0;
    if (!cfg_is_abs(t) && x->batdir[0]) mgr_join(x->batdir, t, out, outn);
    else snprintf(out, outn, "%s", t);
}

/* text (UTF-8) -> c. batdir: the .bat's folder, "" for pasted text. 1 = a
 * command was found (c->msgs may still hold errors). */
static int imp_split(const char *text, const char *batdir, imp_env_fn env, void *ctx, ImpCmd *c)
{
    static char buf[IMP_TEXT + 1], line[IMP_TEXT + 1], exp[IMP_TEXT + 1];
    static char words[IMP_ARGS + 1][MGR_PATH];
    static ImpSplitCtx x;
    memset(c, 0, sizeof *c);
    memset(&x, 0, sizeof x);
    x.batdir = batdir ? batdir : "";
    x.env = env; x.ctx = ctx;
    size_t n = strlen(text);
    if (n > IMP_TEXT) { imp_say(&c->msgs, IMP_ERROR, "the text is longer than %d KB", IMP_TEXT / 1024); return 0; }
    const char *p = text;
    if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    /* line continuations joined, CR gone; UTF-8 and no control characters */
    size_t o = 0;
    int q = 0;
    for (; *p; ) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '\r') { p++; continue; }
        if (ch == '\n') { q = 0; buf[o++] = '\n'; p++; continue; }
        if ((ch < 0x20 && ch != '\t') || ch == 0x7F) { imp_say(&c->msgs, IMP_ERROR, "the text has a control character (byte %u)", ch); return 0; }
        size_t l = cfg_utf8_len((const unsigned char *)p, strlen(p));
        if (!l) { imp_say(&c->msgs, IMP_ERROR, "the text is not valid UTF-8"); return 0; }
        if (ch == '"') q = !q;
        if (!q && (ch == '^' || ch == '`' || ch == '\\')) {   /* cmd ^, PowerShell `, sh \ at a line's end */
            const char *e = p + 1;
            while (*e == ' ' || *e == '\t' || *e == '\r') e++;
            int space_before = o == 0 || buf[o - 1] == ' ' || buf[o - 1] == '\t';
            if (*e == '\n' && (ch != '\\' || space_before)) { buf[o++] = ' '; p = e + 1; continue; }
        }
        memcpy(buf + o, p, l); o += l; p += l;
    }
    buf[o] = 0;
    /* Pasted text with no batch line in it is one command that the copy
     * wrapped (a terminal or a chat breaks long lines, even inside a word):
     * its line breaks go. A break before a dash or next to a space becomes
     * a space; any other one was inside a word and joins it. */
    if (!x.batdir[0] && strchr(buf, '\n')) {
        static const char *const batch[] = { "cd", "chdir", "pushd", "popd", "set", "setlocal", "endlocal", "start", "rem", "echo",
                                             "echo.", "pause", "exit", "title", "chcp", "cls", "goto", "call", "if", "for" };
        int script = 0, lines = 0;
        for (const char *ln = buf; ln && !script; lines++) {
            while (*ln == ' ' || *ln == '\t' || *ln == '@') ln++;
            size_t wl = strcspn(ln, " \t\n");
            char w0[16];
            size_t k = 0;
            for (; k < wl && k + 1 < sizeof w0; k++) w0[k] = (char)tolower((unsigned char)ln[k]);
            w0[k] = 0;
            if (*ln == ':' || *ln == '#') script = 1;
            for (size_t b = 0; b < sizeof batch / sizeof batch[0] && !script; b++)
                if (wl < sizeof w0 && !strcmp(w0, batch[b])) script = 1;
            if (lines && !script) {   /* a second line that starts a program: two commands, not one wrapped */
                char pw[MGR_PATH], one[MGR_PATH];
                const char *r2;
                snprintf(one, sizeof one, "%.*s", (int)strcspn(ln, "\n"), ln);
                if (imp_prog_word(one, pw, sizeof pw, &r2) && imp_is_vslop(pw)) script = 1;
            }
            ln = strchr(ln, '\n');
            if (ln) ln++;
        }
        if (!script) {
            size_t w = 0;
            for (size_t r = 0; buf[r]; r++) {
                if (buf[r] != '\n') { buf[w++] = buf[r]; continue; }
                size_t nx = r + 1;
                int ws_after = buf[nx] == ' ' || buf[nx] == '\t' || buf[nx] == '\n' || !buf[nx];
                int ws_before = w == 0 || buf[w - 1] == ' ' || buf[w - 1] == '\t';
                if (!ws_before && !ws_after && buf[nx] == '-') buf[w++] = ' ';
                else if (!ws_before && ws_after) buf[w++] = ' ';
            }
            buf[w] = 0;
            imp_say(&c->msgs, IMP_NOTE, "the line breaks of the pasted command were taken out (check the command below)");
        }
    }
    int lineno = 0, nfound = 0;
    for (char *s = buf; s; ) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        lineno++;
        snprintf(line, sizeof line, "%s", s);
        s = e ? e + 1 : NULL;
        char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        while (*t == '@') t++;
        size_t tl = strlen(t);
        while (tl && (t[tl - 1] == ' ' || t[tl - 1] == '\t')) t[--tl] = 0;
        if (!*t || *t == ':' || *t == '#') continue;   /* empty, :label, ::comment, # comment */
        char first[64];
        size_t fl = strcspn(t, " \t");
        snprintf(first, sizeof first, "%.*s", (int)(fl < 63 ? fl : 63), t);
        for (char *k = first; *k; k++) *k = (char)tolower((unsigned char)*k);
        const char *arg = t + fl;
        while (*arg == ' ' || *arg == '\t') arg++;
        if (!strcmp(first, "rem") || !strcmp(first, "echo") || !strcmp(first, "echo.") || !strcmp(first, "setlocal") || !strcmp(first, "endlocal") ||
            !strcmp(first, "pause") || !strcmp(first, "exit") || !strcmp(first, "title") || !strcmp(first, "chcp") || !strcmp(first, "cls") ||
            !strcmp(first, "goto") || !strcmp(first, "popd")) continue;
        if (nfound) {   /* after the vslop command: only another one matters */
            char pw[MGR_PATH];
            const char *r2;
            if (imp_prog_word(t, pw, sizeof pw, &r2) && imp_is_vslop(pw))
                imp_say(&c->msgs, IMP_WARN, "line %d: another vslop command: only the first one (line %d) is imported", lineno, nfound);
            continue;
        }
        if (!imp_expand(&x, c, t, exp, sizeof exp)) { imp_say(&c->msgs, IMP_ERROR, "line %d: too long", lineno); return 0; }
        if (!strcmp(first, "cd") || !strcmp(first, "chdir") || !strcmp(first, "pushd")) {
            const char *a = exp + fl;
            while (*a == ' ' || *a == '\t') a++;
            if (!strncmp(a, "/d", 2) || !strncmp(a, "/D", 2)) { a += 2; while (*a == ' ' || *a == '\t') a++; }
            if (*a) imp_folder_word(&x, a, c->cwd, sizeof c->cwd);
            continue;
        }
        if (!strcmp(first, "set")) {
            char sv[MGR_PATH];
            const char *a = exp + fl;
            while (*a == ' ' || *a == '\t') a++;
            if (!strncmp(a, "/a", 2) || !strncmp(a, "/p", 2)) continue;
            size_t k = 0;
            for (; *a && k + 1 < sizeof sv; a++) if (*a != '"') sv[k++] = *a;
            sv[k] = 0;
            char *eq = strchr(sv, '=');
            if (!eq || eq == sv) continue;
            *eq = 0;
            if (imp_ieq(sv, "VSLOP_DEBUG")) snprintf(c->debug, sizeof c->debug, "%s", eq + 1);
            else if (x.nset < 16) {
                snprintf(x.set[x.nset].name, sizeof x.set[0].name, "%.63s", sv);
                snprintf(x.set[x.nset].val, sizeof x.set[0].val, "%s", eq + 1);
                x.nset++;
            }
            continue;
        }
        char *cmd = exp;
        if (!strcmp(first, "start")) {   /* start ["title"] [/b /min /wait /d DIR ...] PROGRAM ... */
            cmd = exp + fl;
            while (*cmd == ' ' || *cmd == '\t') cmd++;
            if (*cmd == '"') { char *qe = strchr(cmd + 1, '"'); if (qe) cmd = qe + 1; while (*cmd == ' ' || *cmd == '\t') cmd++; }
            while (*cmd == '/') {
                size_t sl = strcspn(cmd, " \t");
                int with_value = (sl == 2 && (cmd[1] == 'd' || cmd[1] == 'D'));
                if (sl > 2 && (cmd[1] == 'd' || cmd[1] == 'D')) imp_folder_word(&x, cmd + 2, c->cwd, sizeof c->cwd);   /* /dDIR */
                cmd += sl;
                while (*cmd == ' ' || *cmd == '\t') cmd++;
                if (with_value) {
                    char dw[MGR_PATH];
                    const char *r2;
                    if (!imp_prog_word(cmd, dw, sizeof dw, &r2)) break;
                    imp_folder_word(&x, dw, c->cwd, sizeof c->cwd);
                    cmd = (char *)r2;
                    while (*cmd == ' ' || *cmd == '\t') cmd++;
                }
            }
        }
        imp_cmd_meta(c, cmd, lineno);
        char prog[MGR_PATH];
        const char *rest;
        if (!imp_prog_word(cmd, prog, sizeof prog, &rest)) { imp_say(&c->msgs, IMP_ERROR, "line %d: the program's name is too long", lineno); return 0; }
        const char *opts = NULL;
        if (imp_is_vslop(prog)) opts = rest;
        else if (prog[0] == '-' && !c->found) { prog[0] = 0; opts = cmd; }   /* options alone */
        else {   /* vslop_mgrctl.py ... -- OPTIONS: what follows a lone -- */
            const char *dd = strstr(rest, " -- ");
            if (dd || ((dd = strstr(rest, "\t-- ")) != NULL)) opts = dd + 4;
            else { imp_say(&c->msgs, IMP_NOTE, "line %d: not a vslop command (%s): ignored", lineno, imp_base(prog)); continue; }
            imp_say(&c->msgs, IMP_NOTE, "line %d: the options after \"--\" are taken (the program is %s)", lineno, imp_base(prog));
        }
        int nw = mgr_split_args(opts, words, IMP_ARGS + 1);
        if (nw < 0 || nw > IMP_ARGS) {
            imp_say(&c->msgs, IMP_ERROR, "line %d: more than %d words, or one longer than %d bytes", lineno, IMP_ARGS, MGR_PATH - 1);
            return 0;
        }
        snprintf(c->prog, sizeof c->prog, "%s", prog);
        for (int i = 0; i < nw; i++) memcpy(c->argv[i], words[i], MGR_PATH);
        c->argc = nw;
        c->found = 1;
        nfound = lineno;
    }
    if (!c->found) { imp_say(&c->msgs, IMP_ERROR, "no vslop command in the text: paste the line that starts vslop.exe (or just its options)"); return 0; }
    if (!c->argc) imp_say(&c->msgs, IMP_ERROR, "the command has no options");
    return 1;
}

/* ------------------------------------------------- 2. vslop's answer */
typedef struct { char st; int i, n; char cls[8]; char name[40]; char why[400]; } ImpItem;
typedef struct {
    int ok;                       /* the header was there */
    int ended;                    /* "end" was there */
    char version[160];
    ImpItem it[IMP_ARGS];
    int nit;
    char err[8][400];
    int nerr;
    char said[8][300];            /* vslop's own notes (stderr), shown as notes */
    int nsaid;
} ImpCheck;

/* vslop -check-args's output (core/options.h) into k; argc: words given */
static void imp_check_parse(const char *out, int argc, ImpCheck *k)
{
    memset(k, 0, sizeof *k);
    for (const char *p = out; *p; ) {
        const char *e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        char ln[1200];
        if (l >= sizeof ln) l = sizeof ln - 1;
        memcpy(ln, p, l); ln[l] = 0;
        if (l && ln[l - 1] == '\r') ln[--l] = 0;
        p = e ? e + 1 : p + strlen(p);
        char *f[6] = { ln };
        int nf = 1;
        for (char *t = ln; *t && nf < 6; t++) if (*t == '\t') { *t = 0; f[nf++] = t + 1; }
        if (!strncmp(ln, "vslop-check 1 ", 14)) { k->ok = 1; snprintf(k->version, sizeof k->version, "%.159s", ln + 14); continue; }
        if (!k->ok) continue;
        if (!strcmp(f[0], "end")) { k->ended = 1; continue; }
        if (!strcmp(f[0], "error") && nf >= 2) { if (k->nerr < 8) snprintf(k->err[k->nerr++], sizeof k->err[0], "%s", f[1]); continue; }
        int isok = !strcmp(f[0], "ok") && nf >= 5, isbad = !strcmp(f[0], "bad") && nf >= 6, isunk = !strcmp(f[0], "unknown") && nf >= 2;
        if ((isok || isbad || isunk) && k->nit < IMP_ARGS) {
            ImpItem *t = &k->it[k->nit];
            memset(t, 0, sizeof *t);
            t->st = isok ? 'o' : isbad ? 'b' : 'u';
            t->i = atoi(f[1]);
            t->n = isunk ? 1 : atoi(f[2]);
            if (t->i < 1 || t->n < 1 || t->i + t->n - 1 > argc) continue;   /* not ours: ignored */
            if (!isunk) {
                snprintf(t->cls, sizeof t->cls, "%s", f[3]);
                snprintf(t->name, sizeof t->name, "%s", f[4]);
                if (isbad) snprintf(t->why, sizeof t->why, "%s", f[5]);
            }
            k->nit++;
            continue;
        }
        if (l && k->nsaid < 8 && !k->ended) {   /* vslop's notes: "vslop: ..." */
            const char *s = !strncmp(ln, "vslop: ", 7) ? ln + 7 : ln;
            snprintf(k->said[k->nsaid++], sizeof k->said[0], "%.299s", s);
        }
    }
}

/* ------------------------------------------------------------ 3. build */
typedef struct {
    char name[MGR_NAME];          /* the VM's name; "" = imp_build's choice */
    char cwd[MGR_PATH];           /* relative paths are from here; "" = not known */
    char images[MGR_PATH];        /* what images: and disks: (tools/vslop_mgr.py) are; "" = not known */
    char disks[MGR_PATH];
    int rtc_local;                /* 1: no -rtc in the command: write rtc = local */
    int (*exists)(void *ctx, const char *path);   /* 0 no, 1 a file, 2 a folder; NULL: not checked */
    void *ctx;
} ImpEnv;

typedef struct {
    MgrVm vm;
    ImpMsgs msgs;
    int windows;                  /* looks like a Windows guest */
    int has_rtc;                  /* the command has -rtc */
    int need_images, need_disks;  /* images: / disks: used */
    int need_cwd;                 /* relative paths used */
    char name[MGR_NAME];          /* the name it chose (env->name, or from the disk) */
} ImpResult;

/* path with "." and ".." taken out (after a join) */
static void imp_norm(char *path)
{
    char sep = cfg_win_paths ? '\\' : '/';
    char out[MGR_PATH];
    size_t o = 0, root = 0;
    const char *p = path;
    if (cfg_win_paths && (p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/')) { out[o++] = sep; out[o++] = sep; p += 2; root = 2; }
    else if (cfg_win_paths && isalpha((unsigned char)p[0]) && p[1] == ':') {
        out[o++] = p[0]; out[o++] = ':'; p += 2;
        if (*p == '\\' || *p == '/') { out[o++] = sep; p++; }
        root = o;
    } else if (*p == '/' || (cfg_win_paths && *p == '\\')) { out[o++] = sep; p++; root = 1; }
    size_t mark[MGR_PATH / 2];   /* o before each component kept */
    int ns = 0;
    while (*p) {
        size_t l = 0;
        while (p[l] && p[l] != '/' && !(cfg_win_paths && p[l] == '\\')) l++;
        if (l == 0 || (l == 1 && p[0] == '.')) { /* nothing */ }
        else if (l == 2 && p[0] == '.' && p[1] == '.' && (ns || root)) { if (ns) o = mark[--ns]; }   /* above the root: stays there */
        else if (o + l + 1 < sizeof out) {
            int up = l == 2 && p[0] == '.' && p[1] == '.';   /* a relative path's leading .. stays */
            if (!up) mark[ns++] = o;
            if (o > root) out[o++] = sep;
            memcpy(out + o, p, l); o += l;
        }
        p += l;
        if (*p) p++;
    }
    out[o] = 0;
    memcpy(path, out, o + 1);
}

/* One path in an option's value: images:/disks: resolved, made absolute,
 * checked. create: a file vslop makes itself (no warning when missing);
 * dir: a folder. Into out; 0 = cannot (an error is said). */
static int imp_path(const ImpEnv *env, ImpResult *r, const char *opt, const char *in, int create, int dir, char *out, size_t outn)
{
    const char *base = NULL, *rel = in;
    if (!strncmp(in, "images:", 7)) { base = env->images; rel = in + 7; r->need_images = 1; }
    else if (!strncmp(in, "disks:", 6)) { base = env->disks; rel = in + 6; r->need_disks = 1; }
    if (base) {
        if (!base[0]) {
            imp_say(&r->msgs, IMP_ERROR, "%s %s: \"%.*s\" is a folder name of tools/vslop_mgr.py, not a real path: say below which folder it is",
                    opt, in, (int)(rel - in), in);
            snprintf(out, outn, "%s", in);
            return 0;
        }
        if (!mgr_join(base, rel, out, outn)) goto long_;
    } else if (cfg_is_abs(in)) {
        if (!mgr_copy(out, outn, in)) goto long_;
    } else {
        r->need_cwd = 1;
        if (!env->cwd[0]) {
            imp_say(&r->msgs, IMP_ERROR, "%s %s: a relative path: say below which folder the command was run in", opt, in);
            snprintf(out, outn, "%s", in);
            return 0;
        }
        if (!mgr_join(env->cwd, in, out, outn)) goto long_;
    }
    imp_norm(out);
    if (env->exists) {
        int e = env->exists(env->ctx, out);
        if (!e && !create) imp_say(&r->msgs, IMP_WARN, "%s %s: %s does not exist", opt, in, out);
        else if (e && dir != (e == 2)) imp_say(&r->msgs, IMP_WARN, "%s %s: %s is a %s", opt, in, out, e == 2 ? "folder, not a file" : "file, not a folder");
    }
    return 1;
long_:
    imp_say(&r->msgs, IMP_ERROR, "%s %s: the path is too long", opt, in);
    return 0;
}

/* why an option of one run is left out */
static const char *imp_why_run(const char *name)
{
    static const struct { const char *n, *why; } w[] = {
        { "-control", "the manager gives each VM a control pipe of its own (Reset, Shut down, Screenshot); a TCP port can be set in Settings" },
        { "-serial", "COM1 on a port or pipe is for one run (put it in Settings, Extra options, to have it every time)" },
        { "-record", "recording is for one run: the manager's Record button starts it" },
        { "-attach", "the manager sets it itself" }, { "-attach-owner", "the manager sets it itself" },
        { "-service", "the manager's Service button installs a service" }, { "-service-timeout", "the manager's Service button installs a service" },
        { "-create", "a tool, not a VM setting (make the disk first)" }, { "-compact", "a tool, not a VM setting" },
        { "-version", "a tool, not a VM setting" }, { "-help", "a tool, not a VM setting" }, { "-config", "" },
    };
    for (size_t i = 0; i < sizeof w / sizeof w[0]; i++) if (!strcmp(w[i].n, name)) return w[i].why;
    return "it belongs to one run (a test's or a script's), not to the VM";
}

/* key "drive", "share", "audio", "vnc" or a CFG_PATH key: the paths in val
 * resolved into out. 0 = an error was said. */
static int imp_fix_value(const ImpEnv *env, ImpResult *r, const char *name, const char *key, const char *val, char *out, size_t outn)
{
    const CfgOpt *o = cfg_find_opt(key);
    char p[MGR_PATH];
    if (!o) return mgr_copy(out, outn, val);
    if (o->kind == CFG_DRIVE) {
        MgrDisk d;
        if (!mgr_disk_parse(val, &d)) { imp_say(&r->msgs, IMP_ERROR, "%s %s: vm.cfg cannot hold this disk (FILE[,bus=ide|ahci|virtio][,media=disk|cdrom][,ro])", name, val); return 0; }
        if (!imp_path(env, r, name, d.file, 0, 0, p, sizeof p)) return 0;
        snprintf(d.file, sizeof d.file, "%s", p);
        return mgr_disk_format(&d, out, outn);
    }
    if (o->kind == CFG_SHARE) {
        MgrShare s;
        if (!mgr_share_parse(val, &s)) { imp_say(&r->msgs, IMP_ERROR, "%s %s: vm.cfg cannot hold this shared folder (TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N])", name, val); return 0; }
        if (!imp_path(env, r, name, s.dir, 0, 1, p, sizeof p)) return 0;
        snprintf(s.dir, sizeof s.dir, "%s", p);
        return mgr_share_format(&s, out, outn);
    }
    if (o->kind == CFG_AUDIO && !strncmp(val, "wav:", 4) && val[4]) {
        /* vm.cfg's files vslop writes stay in the VM's folder (cfg_path_inside()): the name only */
        const char *b = imp_base(val + 4), *c = strrchr(b, ':');
        if (c) b = c + 1;   /* "C:x.wav" */
        if (!*b || !strcmp(b, "..") || !strcmp(b, ".")) { imp_say(&r->msgs, IMP_ERROR, "%s %s: no file name", name, val); return 0; }
        if (b != val + 4) imp_say(&r->msgs, IMP_NOTE, "%s %s: written into the VM's folder as %s (a VM file names files inside its folder only)", name, val, b);
        int w = snprintf(out, outn, "wav:%s", b);
        return w > 0 && (size_t)w < outn;
    }
    if (o->kind == CFG_NET) {   /* capture=, dns-log=, dns-hosts=FILE: the name only, in the VM's folder (as wav: above) */
        static const char *const fk[3] = { "capture=", "dns-log=", "dns-hosts=" };
        size_t on = 0;
        for (const char *q = val; ; ) {
            size_t pl = strcspn(q, ",");
            const char *part = q;
            size_t partl = pl;
            char nm[MGR_PATH];
            int f = -1;
            for (int i = 0; i < 3; i++) if (pl > strlen(fk[i]) && !strncmp(q, fk[i], strlen(fk[i]))) f = i;
            size_t kl = f >= 0 ? strlen(fk[f]) : 0;
            if (f >= 0 && pl - kl < sizeof nm) {
                memcpy(nm, q + kl, pl - kl); nm[pl - kl] = 0;
                const char *b = imp_base(nm), *c = strrchr(b, ':');
                if (c) b = c + 1;
                if (!*b || !strcmp(b, "..") || !strcmp(b, ".")) { imp_say(&r->msgs, IMP_ERROR, "%s %s: %s has no file name", name, val, fk[f]); return 0; }
                if (b != nm && f < 2) imp_say(&r->msgs, IMP_NOTE, "%s %s: the %s is written into the VM's folder as %s (a VM file names files inside its folder only)", name, val, f ? "DNS log" : "capture", b);
                if (b != nm && f == 2) imp_say(&r->msgs, IMP_WARN, "%s %s: copy %s into the VM's folder: the VM reads its hosts file %s from there (a VM file names files inside its folder only)", name, val, nm, b);
                if (on + kl + strlen(b) + 2 > outn) return 0;
                memcpy(out + on, fk[f], kl); on += kl;
                part = b; partl = strlen(b);
            }
            if (on + partl + 2 > outn) return 0;
            memcpy(out + on, part, partl); on += partl;
            q += pl;
            if (!*q) break;
            out[on++] = *q++;
        }
        out[on] = 0;
        return 1;
    }
    if (!strcmp(key, "vnc")) {
        MgrVnc x;
        if (!mgr_vnc_parse(val, &x) || !x.password[0]) return mgr_copy(out, outn, val);
        if (!imp_path(env, r, name, x.password, 0, 0, p, sizeof p)) return 0;
        snprintf(x.password, sizeof x.password, "%s", p);
        return mgr_vnc_format(&x, out, outn);
    }
    if (o->kind == CFG_PATH && !(!strcmp(key, "tpm") && !strcmp(val, "none"))) {
        static const char *const made[] = { "tpm", "bios-vars", "capture-dir", "snapdir", "agent-dir" };
        static const char *const dirs[] = { "capture-dir", "snapdir", "agent-dir" };
        int create = 0, dir = 0;
        for (size_t i = 0; i < sizeof made / sizeof made[0]; i++) if (!strcmp(key, made[i])) create = 1;
        for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) if (!strcmp(key, dirs[i])) dir = 1;
        return imp_path(env, r, name, val, create, dir, out, outn);
    }
    return mgr_copy(out, outn, val);
}

/* one argument appended to the extra options, quoted */
static int imp_extra_add(MgrVm *vm, const char *w)
{
    char q[MGR_PATH * 2 + 4];
    size_t l = strlen(vm->extra);
    if (!mgr_quote_arg(w, q, sizeof q)) return 0;
    int n = snprintf(vm->extra + l, sizeof vm->extra - l, "%s%s", l ? " " : "", q);
    return n > 0 && (size_t)n < sizeof vm->extra - l;
}

/* the name for a VM made from this command: the boot disk's (or CD's,
 * kernel's) file name without its extension */
static void imp_default_name(const MgrVm *vm, char *out, size_t outn)
{
    const char *f = vm->hda[0] ? vm->hda : NULL;
    for (int i = 0; !f && i < vm->ndisk; i++) if (!vm->disk[i].cdrom) f = vm->disk[i].file;
    if (!f && vm->cdrom[0]) f = vm->cdrom;
    if (!f) f = mgr_other_get(vm, "kernel");
    char t[MGR_NAME];
    snprintf(t, sizeof t, "%s", f && *f ? imp_base(f) : "Imported VM");
    char *dot = strrchr(t, '.');
    if (dot && dot != t) *dot = 0;
    for (char *k = t; *k; k++) if (strchr("\\/:*?\"<>|", *k)) *k = '_';
    size_t l = strlen(t);
    while (l && (t[l - 1] == '.' || t[l - 1] == ' ')) t[--l] = 0;
    char why[200];
    if (!mgr_name_ok(t, why, sizeof why)) snprintf(t, sizeof t, "Imported VM");
    snprintf(out, outn, "%s", t);
}

/* c (split) + k (vslop's check) + env -> r. 1 = it can be imported (no
 * errors); the messages say what was done, left out or is wrong. */
static int imp_build(const ImpCmd *c, const ImpCheck *k, const ImpEnv *env, ImpResult *r)
{
    memset(r, 0, sizeof *r);
    MgrVm *vm = &r->vm;
    for (int i = 0; i < c->msgs.n; i++) imp_say(&r->msgs, c->msgs.m[i].sev, "%s", c->msgs.m[i].text);
    if (!c->found) return 0;
    if (!k->ok || !k->ended) {
        imp_say(&r->msgs, IMP_ERROR, "vslop.exe did not check the options (-check-args): it is missing, or older than this manager");
        return 0;
    }
    char covered[IMP_ARGS];
    memset(covered, 0, sizeof covered);
    int seen_rtc = 0, seen_nested = 0, seen_agent = 0, seen_kbd = 0, seen_tpm = 0, prof_secure = 0;
    for (int t = 0; t < k->nit; t++) {
        const ImpItem *it = &k->it[t];
        int a = it->i - 1;   /* index into c->argv */
        for (int j = 0; j < it->n; j++) covered[a + j] = 1;
        const char *word = c->argv[a];
        char val[MGR_PATH * 2];   /* the option's words after its name */
        val[0] = 0;
        for (int j = 1; j < it->n; j++) {
            size_t l = strlen(val);
            snprintf(val + l, sizeof val - l, "%s%s", j > 1 ? " " : "", c->argv[a + j]);
        }
        if (it->st == 'u') {
            if (word[0] == '-') imp_say(&r->msgs, IMP_ERROR, "%s: not a vslop option (this vslop.exe does not know it)", word);
            else imp_say(&r->msgs, IMP_ERROR, "\"%s\": a word without an option before it", word);
            continue;
        }
        if (!strcmp(it->cls, "run")) {
            if (strcmp(it->name, "-config")) {
                if (it->st == 'b') imp_say(&r->msgs, IMP_DROP, "%s%s%s: %s (its value is not valid either: %s)", it->name, val[0] ? " " : "", val, imp_why_run(it->name), it->why);
                else imp_say(&r->msgs, IMP_DROP, "%s%s%s: %s", it->name, val[0] ? " " : "", val, imp_why_run(it->name));
            } else imp_say(&r->msgs, IMP_ERROR, "%s %s: %s", it->name, val, it->why);
            continue;
        }
        if (it->st == 'b') { imp_say(&r->msgs, IMP_ERROR, "%s%s%s: %s", it->name, val[0] ? " " : "", val, it->why); continue; }
        const char *key = it->name + 1;
        if (!strcmp(key, "rtc")) seen_rtc = 1;
        if (!strcmp(key, "nested")) seen_nested = 1;
        if (!strcmp(key, "agent") || !strcmp(key, "noagent")) seen_agent = 1;
        if (!strcmp(key, "kbd")) seen_kbd = 1;
        if (!strcmp(key, "tpm")) seen_tpm = 1;
        if (!strcmp(key, "profile") && it->n == 2 && !strcmp(c->argv[a + 1], "secure")) prof_secure = 1;
        if (!strcmp(it->cls, "extra")) {
            int ok = 1;
            for (int j = 0; j < it->n; j++) ok = ok && imp_extra_add(vm, j ? c->argv[a + j] : it->name);
            if (!ok) imp_say(&r->msgs, IMP_ERROR, "%s %s: too long for the extra options", it->name, val);
            else imp_say(&r->msgs, IMP_NOTE, "%s%s%s: kept as an extra option (Settings, Extra options): vm.cfg has no line for it", it->name, val[0] ? " " : "", val);
            continue;
        }
        /* a VM setting: through vm.cfg's own reader */
        if (it->n > 2) { imp_say(&r->msgs, IMP_ERROR, "%s %s: more than one value", it->name, val); continue; }
        char fixed[MGR_PATH * 2];
        const char *v = NULL;
        if (it->n == 2) {
            if (!imp_fix_value(env, r, it->name, key, c->argv[a + 1], fixed, sizeof fixed)) continue;
            v = fixed;
        }
        if (!strcmp(key, "net") && v && (vm->net[0] || vm->nnic)) {   /* vslop: a second -net replaces card 0, -net none drops them all */
            if (!strcmp(v, "none")) { vm->net[0] = 0; vm->nnic = 0; }
            else if (mgr_copy(vm->net, sizeof vm->net, v)) continue;
            else { imp_say(&r->msgs, IMP_ERROR, "%s %s: too long for vm.cfg", it->name, v); continue; }
            imp_say(&r->msgs, IMP_NOTE, "%s %s: replaces the network card%s before it, as in vslop (the last -net wins)", it->name, v, vm->nnic ? "s" : "");
        }
        char err[300];
        if (!mgr_vm_item(vm, 0, key, v, err, sizeof err)) {
            const char *e = !strncmp(err, "line 0: ", 8) ? err + 8 : err;
            imp_say(&r->msgs, IMP_ERROR, "%s%s%s: cannot go into vm.cfg: %s", it->name, val[0] ? " " : "", val, e);
        }
    }
    for (int i = 0; i < c->argc; i++)
        if (!covered[i]) imp_say(&r->msgs, IMP_ERROR, "%s: vslop.exe did not say what it is", c->argv[i]);
    for (int i = 0; i < k->nerr; i++) imp_say(&r->msgs, IMP_ERROR, "%s", k->err[i]);
    for (int i = 0; i < k->nsaid; i++) imp_say(&r->msgs, IMP_NOTE, "vslop says: %s", k->said[i]);
    if (c->debug[0]) snprintf(vm->debug, sizeof vm->debug, "%s", c->debug);

    /* the name */
    if (env->name[0]) snprintf(r->name, sizeof r->name, "%s", env->name);
    else imp_default_name(vm, r->name, sizeof r->name);
    char why[200];
    if (!mgr_name_ok(r->name, why, sizeof why)) imp_say(&r->msgs, IMP_ERROR, "Name: %s", why);
    snprintf(vm->name, sizeof vm->name, "%s", r->name);

    /* a Windows guest? (its name or a disk's says so) */
    r->windows = imp_istr(r->name, "win") || imp_istr(imp_base(vm->hda), "win");
    for (int i = 0; i < vm->ndisk; i++) if (!vm->disk[i].cdrom && imp_istr(imp_base(vm->disk[i].file), "win")) r->windows = 1;
    if (vm->cdrom[0] && imp_istr(imp_base(vm->cdrom), "win")) r->windows = 1;
    snprintf(vm->os, sizeof vm->os, "%s", r->windows ? "windows11" : vm->bios[0] ? "linux" : "other");
    r->has_rtc = seen_rtc;

    /* defaults that changed: said where they matter */
    if (!seen_rtc && env->rtc_local) {
        mgr_other_set(vm, "rtc", "local");
        imp_say(&r->msgs, IMP_NOTE, "rtc = local added: the guest's clock in local time, as Windows keeps it");
    } else if (!seen_rtc && r->windows)
        imp_say(&r->msgs, IMP_WARN, "no -rtc: the hardware clock is UTC, vslop's default since 2026-12-19 (before: local time). Windows guests want rtc = local (the box below), or their clock is hours off");
    if (!seen_nested)
        imp_say(&r->msgs, IMP_NOTE, "nested virtualization is off (vslop's default since 2026-12-19; older builds gave the guest VT-x/AMD-V). Settings, \"Nested virtualization\", if the guest runs Hyper-V, WSL2 or Docker");
    if (!seen_agent && !prof_secure)
        imp_say(&r->msgs, IMP_NOTE, "the guest agent's port is on (vslop's default since 2026-12-19; -agent off leaves it out)");
    if (!seen_kbd)
        imp_say(&r->msgs, IMP_NOTE, "keyboard layout for typed text: fi, vslop's default (kbd = us for a US layout)");
    if (!seen_tpm && vm->bios[0] && vm->hda[0] && !prof_secure)
        imp_say(&r->msgs, IMP_NOTE, "TPM: vslop's default with UEFI and a disk, its state in %s.tpm next to the disk (tpm = none: no TPM)", imp_base(vm->hda));
    if (r->windows && vm->net[0] && strcmp(vm->net, "none") && !strstr(vm->net, "model=e1000e"))
        imp_say(&r->msgs, IMP_NOTE, "the network card is virtio-net (vslop's default): Windows needs NetKVM from the guest tools disc; model=e1000e is a card Windows has a driver for");
    return imp_count(&r->msgs, IMP_ERROR) == 0;
}

/* ------------------------------------------------------------ 4. files */
enum { IMP_INPLACE, IMP_MOVE, IMP_COPY };
typedef struct {
    char src[MGR_PATH];           /* where it is now (absolute) */
    char rel[MGR_PATH];           /* its name in the VM's folder */
    int exists;                   /* 0: not there yet (vslop makes it): only the path changes */
    int disk;                     /* a disk (else a file that follows one: TPM state, UEFI variables) */
} ImpFile;
typedef struct { ImpFile f[IMP_FILES]; int n; } ImpPlan;

/* the drive of an absolute path: "C:" or "\\server\share" (or "/" on POSIX) */
static size_t imp_drive(const char *p)
{
    if (!cfg_win_paths) return p[0] == '/' ? 1 : 0;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') return 2;
    if ((p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/')) {
        const char *s = p + 2;
        int parts = 0;
        while (*s && parts < 2) { if (*s == '\\' || *s == '/') parts++; if (parts < 2) s++; }
        return (size_t)(s - p);
    }
    return 0;
}
static int imp_same_drive(const char *a, const char *b)
{
    size_t la = imp_drive(a), lb = imp_drive(b);
    if (!la || la != lb) return 0;
    for (size_t i = 0; i < la; i++) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x == '/') x = '\\';
        if (y == '/') y = '\\';
        if (x != y) return 0;
    }
    return 1;
}
static int imp_plan_add(ImpPlan *p, const char *src, int exists, int disk, const char *want, const char *const *extra)
{
    /* the manager's own files in a VM folder: a moved-in file must never
     * take one of these names. `extra` (NULL for the Import plans) adds
     * caller-specific reserved names - the New VM flow passes its config
     * writers' temporary names (PATH.new, nv_reserved_names in manager_win.c) */
    static const char *const ours[] = { "vm.cfg", "vm.cfg.bak", "manager.cfg", "console.log", "console.old.log", "running.pid", MGR_LABELS_FILE };
    if (p->n >= IMP_FILES) return -1;
    ImpFile *f = &p->f[p->n];
    snprintf(f->src, sizeof f->src, "%s", src);
    const char *bn = want ? want : imp_base(src);
    snprintf(f->rel, sizeof f->rel, "%s", bn);
    for (int k = 2; k < 100; k++) {
        int clash = 0;
        for (size_t i = 0; i < sizeof ours / sizeof ours[0]; i++) if (imp_ieq(f->rel, ours[i])) clash = 1;
        for (int i = 0; extra && extra[i]; i++) if (imp_ieq(f->rel, extra[i])) clash = 1;
        for (int i = 0; i < p->n; i++) if (imp_ieq(p->f[i].rel, f->rel)) clash = 1;
        if (!clash) break;
        snprintf(f->rel, sizeof f->rel, "%d-%s", k, bn);
    }
    f->exists = exists;
    f->disk = disk;
    return p->n++;
}

/* The VM as it will be written for mode (IMP_INPLACE, IMP_MOVE, IMP_COPY):
 * in out, its files in p. lib: the library folder (absolute). extra: extra
 * reserved destination names (NULL-terminated; NULL = none). 0 = the mode
 * cannot be used here; why says so. */
static int imp_plan(const MgrVm *in, int mode, const char *lib, int (*exists)(void *, const char *), void *ctx,
                    const char *const *extra, MgrVm *out, ImpPlan *p, char *why, size_t whyn)
{
    *out = *in;
    memset(p, 0, sizeof *p);
    why[0] = 0;
    if (mode == IMP_INPLACE) return 1;
#define EX(f) (exists ? exists(ctx, f) == 1 : 1)
    int nd = 0;
    if (out->hda[0]) {
        size_t l = strlen(out->hda);
        if (l > 5 && imp_ieq(out->hda + l - 5, ".vbox")) {
            snprintf(why, whyn, "the disk is a VirtualBox .vbox (a disk with snapshots): it is used where it is");
            return 0;
        }
        char old[MGR_PATH];
        snprintf(old, sizeof old, "%s", out->hda);
        int k = imp_plan_add(p, old, EX(old), 1, NULL, extra);
        if (k < 0) goto full;
        snprintf(out->hda, sizeof out->hda, "%s", p->f[k].rel);
        nd++;
        /* vslop's default TPM file, DISK.tpm, follows its disk under the new name */
        char tb[MGR_PATH], tn[MGR_PATH];
        const char *tf = mgr_tpm_file(in, tb, sizeof tb);
        if (tf && !in->tpm[0] && EX(tb)) {
            snprintf(tn, sizeof tn, "%s.tpm", p->f[k].rel);
            if (imp_plan_add(p, tb, 1, 0, tn, extra) < 0) goto full;
            if (strcmp(p->f[p->n - 1].rel, tn)) { snprintf(why, whyn, "%s is taken in the VM's folder", tn); return 0; }
        }
    }
    for (int i = 0; i < out->ndisk; i++) {
        MgrDisk *d = &out->disk[i];
        if (d->cdrom || d->ro) continue;   /* CDs and read-only disks may be shared: they stay */
        int k = imp_plan_add(p, d->file, EX(d->file), 1, NULL, extra);
        if (k < 0) goto full;
        snprintf(d->file, sizeof d->file, "%s", p->f[k].rel);
        nd++;
    }
    if (!nd) { snprintf(why, whyn, "there is no writable disk to %s", mode == IMP_MOVE ? "move" : "copy"); return 0; }
    if (out->tpm[0] && strcmp(out->tpm, "none")) {   /* the TPM state and UEFI variables follow the disk */
        int k = imp_plan_add(p, out->tpm, EX(out->tpm), 0, NULL, extra);
        if (k < 0) goto full;
        snprintf(out->tpm, sizeof out->tpm, "%s", p->f[k].rel);
    }
    for (int i = 0; i < out->nother; i++) {
        if (strcmp(out->other[i].key, "bios-vars") || !out->other[i].has_val) continue;
        int k = imp_plan_add(p, out->other[i].val, EX(out->other[i].val), 0, NULL, extra);
        if (k < 0) goto full;
        snprintf(out->other[i].val, sizeof out->other[i].val, "%s", p->f[k].rel);
    }
    if (mode == IMP_MOVE)
        for (int i = 0; i < p->n; i++)
            if (p->f[i].exists && !imp_same_drive(p->f[i].src, lib)) {
                snprintf(why, whyn, "%s is on another drive than the library (%s): moving is only a rename on one drive; copy it instead", p->f[i].src, lib);
                return 0;
            }
#undef EX
    return 1;
full:
    snprintf(why, whyn, "too many files");
    return 0;
}

#endif /* MANAGER_IMPORT_H */
