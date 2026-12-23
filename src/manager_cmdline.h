/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_cmdline.h - the command line vslop-manager starts a VM with, as
 * text to copy (0.6: the right-click menu's "Show command line...", the
 * details pane), so that the VM can be run or scripted by hand.
 *
 * The arguments are mgr_run_args()'s, the ones vm_start() passes to
 * CreateProcessW: nothing here builds a command line of its own. Two forms:
 *   - as run: vslop.exe -config "...\vm.cfg" -attach ID -control pipe:ID
 *     [extra options];
 *   - expanded: "-config FILE" replaced by the options vslop's cfg_parse()
 *     makes of vm.cfg, as vslop -config does (cfg_expand_argv()), for
 *     reading. Without -config vslop uses no disk snapshots or saved state
 *     (they hang on the VM folder's vm.cfg), so mgr_show_notes() says to run
 *     the first form.
 * Each is quoted for cmd.exe or PowerShell; what a shell could still
 * change (a % for cmd.exe, a double quote for Windows PowerShell 5.1) is
 * reported as a flag rather than guessed around.
 *
 * Credentials never appear: every argument goes through mgr_secret_hide()
 * (token=, password= and the like in an option's comma list become
 * <hidden>), the expanded form's -control/-serial/-vnc values included.
 * The usb-device lines' bus IDs are looked up at each start (they change
 * with the port): the text leaves them out and says so (MGR_SC_USB).
 *
 * Plain C, no Windows calls: tests/test_manager.c tests it on Linux.
 */
#ifndef MANAGER_CMDLINE_H
#define MANAGER_CMDLINE_H
#include "manager_core.h"

#define MGR_HIDDEN "<hidden>"

#define MGR_SC_HIDDEN   0x001   /* a credential was replaced by <hidden> */
#define MGR_SC_USB      0x002   /* usb-device lines: found at each start, not in the text */
#define MGR_SC_EXPANDED 0x004   /* the expanded form: for reading */
#define MGR_SC_PERCENT  0x008   /* cmd.exe: a % (expanded even in quotes) */
#define MGR_SC_BANG     0x010   /* cmd.exe: a ! (delayed expansion) */
#define MGR_SC_META     0x020   /* cmd.exe: & | < > ^ outside cmd's quotes (an argument holds a ") */
#define MGR_SC_LONG     0x040   /* cmd.exe: over its 8191 characters */
#define MGR_SC_PS51     0x080   /* PowerShell before 7.3 passes an argument on wrongly */
enum { MGR_SH_CMD, MGR_SH_PS };

/* the keys of a credential in an option's value: -control/-serial
 * token=, -vnc password= (a file; still not shown), and any later one */
static int mgr_secret_key(const char *s, size_t n)
{
    static const char *const keys[] = { "token", "password", "passwd", "pass", "pw", "secret", "key", "auth" };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        size_t k = strlen(keys[i]);
        if (n != k) continue;
        size_t j = 0;
        while (j < k && tolower((unsigned char)s[j]) == keys[i][j]) j++;
        if (j == k) return 1;
    }
    return 0;
}
/* in with the value of every KEY= of a credential replaced by <hidden>.
 * A KEY= starts the text or follows a comma; its value ends at the next
 * comma. text: in is a whole command line (manager.cfg's extra options),
 * so a space or a double quote also starts and ends one. 1 = something
 * hidden, 0 = nothing, -1 = out too small (out then holds "<hidden>"
 * only: never a cut-off secret). */
static int mgr_secret_hide_ex(const char *in, char *out, size_t outn, int text)
{
    size_t o = 0, hl = strlen(MGR_HIDDEN);
    int hid = 0, start = 1;
    const char *stop = text ? ", \t\"" : ",";
    if (!outn) return -1;
    for (const char *p = in; *p; ) {
        if (start) {
            size_t k = 0;
            while (p[k] && p[k] != '=' && !strchr(stop, p[k])) k++;
            if (p[k] == '=' && mgr_secret_key(p, k)) {
                size_t v = strcspn(p + k + 1, stop);
                if (o + k + 1 + hl >= outn) goto full;
                memcpy(out + o, p, k + 1); o += k + 1;
                memcpy(out + o, MGR_HIDDEN, hl); o += hl;
                p += k + 1 + v;
                hid = 1;
                start = 0;
                continue;
            }
        }
        start = strchr(stop, *p) != NULL;
        if (o + 1 >= outn) goto full;
        out[o++] = *p++;
    }
    out[o] = 0;
    return hid;
full:
    snprintf(out, outn, "%s", outn > hl ? MGR_HIDDEN : "");
    return -1;
}
static int mgr_secret_hide(const char *in, char *out, size_t outn) { return mgr_secret_hide_ex(in, out, outn, 0); }

/* PowerShell: an argument it passes on as it is, unquoted */
static int mgr_ps_plain(const char *a)
{
    if (!*a) return 0;
    for (const char *p = a; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || strchr("_-:\\/=+", c)) continue;
        if (c == '.' && a[0] != '-') continue;   /* -x.y: PowerShell 5.1 splits it at the dot */
        return 0;
    }
    return a[0] != '-' || a[1] != '-' || a[2];   /* "--" alone is PowerShell's own */
}
/* One argument for shell into out at *o. Its flags into *fl. 1 = ok. */
static int mgr_shell_arg(int shell, const char *a, char *out, size_t outn, size_t *o, unsigned *fl)
{
    if (shell == MGR_SH_CMD) {
        int force = strpbrk(a, "&|<>^()%!") != NULL;
        if (!mgr_quote_arg_q(a, out + *o, outn - *o, force)) return 0;
        *o += strlen(out + *o);
        return 1;
    }
    size_t l = strlen(a);
    if (!l || strchr(a, '"') || (strpbrk(a, " \t") && a[l - 1] == '\\')) *fl |= MGR_SC_PS51;
    if (mgr_ps_plain(a)) {
        if (*o + l + 1 > outn) return 0;
        memcpy(out + *o, a, l + 1);
        *o += l;
        return 1;
    }
    if (*o + 2 > outn) return 0;
    out[(*o)++] = '\'';
    for (const unsigned char *p = (const unsigned char *)a; *p; p++) {
        /* ' and the typographic single quotes U+2018-U+201B end a string: doubled */
        size_t ql = *p == '\'' ? 1 : (p[0] == 0xE2 && p[1] == 0x80 && p[2] >= 0x98 && p[2] <= 0x9B) ? 3 : 0;
        size_t cl = ql ? ql : 1;
        if (*o + cl * (ql ? 2 : 1) + 2 > outn) return 0;
        for (int r = 0; r < (ql ? 2 : 1); r++) { memcpy(out + *o, p, cl); *o += cl; }
        p += cl - 1;
    }
    out[(*o)++] = '\'';
    out[*o] = 0;
    return 1;
}
/* args[0..n) (args[0] the program) as one line for shell, credentials
 * hidden. Flags into *fl. 1 = ok, 0 = out too small. */
static int mgr_shell_line(int shell, const char *const *args, int n, char *out, size_t outn, unsigned *fl)
{
    static char h[4 * MGR_PATH];
    size_t o = 0;
    if (outn < 3) return 0;
    out[0] = 0;
    if (shell == MGR_SH_PS) { memcpy(out, "& ", 3); o = 2; }   /* a quoted program name needs the call operator */
    for (int i = 0; i < n; i++) {
        int r = mgr_secret_hide(args[i], h, sizeof h);
        if (r) *fl |= MGR_SC_HIDDEN;
        if (i) { if (o + 2 > outn) return 0; out[o++] = ' '; out[o] = 0; }
        if (!mgr_shell_arg(shell, h, out, outn, &o, fl)) return 0;
    }
    if (shell == MGR_SH_CMD) {   /* what cmd.exe itself would still change */
        int inq = 0;
        for (const char *p = out; *p; p++) {
            if (*p == '"') inq = !inq;
            else if (*p == '%') *fl |= MGR_SC_PERCENT;
            else if (*p == '!') *fl |= MGR_SC_BANG;
            else if (!inq && strchr("&|<>^", *p)) *fl |= MGR_SC_META;
        }
        if (o > 8191) *fl |= MGR_SC_LONG;
    }
    return 1;
}

/* What "Show command line..." shows for vm: the command the manager runs
 * (mgr_run_args() with exe, cfg - vm.cfg's full path - and fname, as
 * vm_start() calls it), for shell; expanded: -config CFG replaced by the
 * options cfg_parse() makes of cfgtext (vm.cfg's cfgn bytes, as read from
 * the file; copied). 1 = ok, *fl the flags; 0 = err says why. */
static int mgr_show_cmdline(const MgrVm *vm0, const char *fname, const char *exe, const char *cfg, const char *cfgtext, size_t cfgn,
                            int shell, int expanded, char *out, size_t outn, unsigned *fl, char *err, size_t errn)
{
    static MgrVm vm;
    static char store[MGR_RUN_ARGS][MGR_PATH];
    static const char *args[MGR_RUN_ARGS], *all[1 + 2 * CFG_MAX_ITEMS + MGR_RUN_ARGS];
    char why[300];
    *fl = 0;
    vm = *vm0;
    for (int i = 0; i < vm.nusb && i < MGR_USB; i++) {   /* bus IDs belong to one start: never shown */
        if (vm.usbd[i].vid[0]) *fl |= MGR_SC_USB;
        vm.usbd[i].at[0] = 0;
    }
    if (vm.extra[0] && !mgr_extra_ok(vm.extra, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    int na = mgr_run_args(&vm, fname, exe, cfg, args, store, MGR_RUN_ARGS);
    if (na < 3) { snprintf(err, errn, "Extra options: too many, or one is too long."); return 0; }
    if (!expanded) {
        if (!mgr_shell_line(shell, args, na, out, outn, fl)) { snprintf(err, errn, "The command line is too long."); return 0; }
        return 1;
    }
    if (cfgn > CFG_MAX_FILE) { snprintf(err, errn, "vm.cfg: larger than %d KB", CFG_MAX_FILE / 1024); return 0; }
    char *buf = (char *)malloc(cfgn + 1);
    if (!buf) { snprintf(err, errn, "out of memory"); return 0; }
    memcpy(buf, cfgtext, cfgn);
    int cnt = 0;
    char **opts = cfg_parse(cfg, buf, cfgn, &cnt, why, sizeof why);
    free(buf);
    if (!opts) { snprintf(err, errn, "vm.cfg: %s", why); return 0; }
    int n = 0, ok = cnt <= 2 * CFG_MAX_ITEMS;
    all[n++] = args[0];
    for (int i = 0; ok && i < cnt; i++) all[n++] = opts[i];
    for (int i = 3; ok && i < na; i++) all[n++] = args[i];   /* after "EXE -config CFG" */
    ok = ok && mgr_shell_line(shell, all, n, out, outn, fl);
    for (int i = 0; i < cnt; i++) free(opts[i]);
    free(opts);
    if (!ok) { snprintf(err, errn, "The command line is too long."); return 0; }
    *fl |= MGR_SC_EXPANDED;
    return 1;
}

/* The flags as sentences for the dialog, each on a line of its own (CRLF:
 * a Windows edit control). */
static void mgr_show_notes(unsigned fl, char *out, size_t outn)
{
    static const struct { unsigned f; const char *s; } t[] = {
        { MGR_SC_EXPANDED, "For reading: start the VM with -config. Without it vslop uses none of the VM's disk snapshots or a saved state, and writes to the disk files themselves." },
        { MGR_SC_HIDDEN, "A token or password is shown as " MGR_HIDDEN ": put in the value from vm.cfg or manager.cfg." },
        { MGR_SC_USB, "USB devices (Settings > USB devices) are looked up at each start and added as -usbdev BUSID; \"vslop start NAME\" does that too." },
        { MGR_SC_PERCENT, "cmd.exe replaces %NAME% even inside quotes; in a batch file write each % as %%." },
        { MGR_SC_BANG, "With delayed expansion on, cmd.exe also changes text between ! characters." },
        { MGR_SC_META, "An argument holds a double quote, which cmd.exe reads differently from Windows programs: check the line, or use PowerShell." },
        { MGR_SC_LONG, "Longer than cmd.exe's 8191 characters: use PowerShell." },
        { MGR_SC_PS51, "Windows PowerShell 5.1 passes an empty argument, one with a double quote, or one with a space that ends in \\ on wrongly; PowerShell 7.3 and later do not." },
    };
    size_t o = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        if (!(fl & t[i].f)) continue;
        int w = snprintf(out + o, outn - o, "%s%s", o ? "\r\n" : "", t[i].s);
        if (w < 0 || (size_t)w >= outn - o) return;
        o += (size_t)w;
    }
}

#endif /* MANAGER_CMDLINE_H */
