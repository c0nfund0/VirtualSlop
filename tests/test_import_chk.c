/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_import_chk.c - the machine's half of tests/test_import.c: vslop's
 * real option table (src/core/options.c, src/ctl/ctl_options.c) on the
 * stub platform, so the import test checks command lines with the code
 * vslop -check-args runs. A separate file because the machine's headers and
 * the manager's are not meant to meet in one translation unit.
 */
#define STUB_CHECK_DIE
#include <sys/wait.h>
#include <unistd.h>
#include "control_stub.h"

/* the platform options of both builds that vm.cfg has keys for (accel,
 * display, close, menu, host-key, gditext), and two that it has not (-keys, -attach) */
static int plat_option(int argc, char **argv, int *i, int *rc)
{
    (void)rc;
    const char *a = argv[*i];
    if (!strcmp(a, "-gditext")) return 1;
    if (*i + 1 >= argc) return 0;
    if (!strcmp(a, "-accel") || !strcmp(a, "-keys") || !strcmp(a, "-attach")) { ++*i; return 1; }
    if (!strcmp(a, "-display")) { if (strcmp(argv[*i + 1], "none") && strcmp(argv[*i + 1], "window")) die("-display: window or none"); ++*i; return 1; }
    if (!strcmp(a, "-host-key")) { if (strcmp(argv[*i + 1], "ralt") && strcmp(argv[*i + 1], "rctrl")) die("-host-key: rctrl, ralt..."); ++*i; return 1; }
    if (!strcmp(a, "-menu")) { if (strcmp(argv[*i + 1], "always") && strcmp(argv[*i + 1], "auto")) die("-menu: always or auto"); ++*i; return 1; }
    if (!strcmp(a, "-close")) { if (strcmp(argv[*i + 1], "ask") && strcmp(argv[*i + 1], "poweroff")) die("-close: ask..."); ++*i; return 1; }
    return 0;
}
static const char *tools_default(void) { return "vslop-tools.iso"; }
static const OptDef *const tables[] = { opts_machine, opts_ctl, NULL };
static const OptPlat plat = {
    .version = "vslop test (stub)", .head = "", .tables = tables, .option = plat_option, .guest_tools_default = tools_default,
};

/* vslop -check-args WORDS... in a child (each check starts from vslop's
 * defaults, as a new process would): its stdout into out. 1 = ran. */
int chk_run(int argc, const char *const *words, char *out, size_t outn)
{
    int fd[2];
    if (pipe(fd)) return 0;
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) {
        close(fd[0]);
        dup2(fd[1], 1);
        if (!freopen("/dev/null", "w", stderr)) _exit(3);
        static char *av[200];
        int n = 0;
        av[n++] = (char *)"-check-args";
        for (int i = 0; i < argc && n < 199; i++) av[n++] = strdup(words[i]);
        av[n] = NULL;
        int r = opts_check(n, av, &plat);
        fflush(stdout);
        _exit(r);
    }
    close(fd[1]);
    size_t o = 0;
    for (;;) {
        ssize_t k = read(fd[0], out + o, outn - 1 - o);
        if (k <= 0) break;
        o += (size_t)k;
        if (o + 1 >= outn) break;
    }
    out[o] = 0;
    close(fd[0]);
    int st = 0;
    waitpid(p, &st, 0);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* every option name in the tables (with its run flag): n, or the count */
int chk_names(const char **names, int *run, int max)
{
    int n = 0;
    for (const OptDef *const *t = tables; *t; t++)
        for (const OptDef *o = *t; o->kind >= 0; o++) {
            if (!o->name) continue;
            if (n < max) { names[n] = o->name; run[n] = o->run; }
            n++;
        }
    return n;
}
