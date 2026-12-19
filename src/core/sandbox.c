/* SPDX-License-Identifier: GPL-2.0-or-later */
/* sandbox.c - see sandbox.h. */
#include "core/sandbox.h"
#include <stdarg.h>
#include "dev/dev_fw.h"
#include "dev/dev_tpm.h"
#include "dev/dev_virtiofs.h"
#include "ctl/agent.h"

int g_sandbox = SANDBOX_DEFAULT;
const char *g_sandbox_lite;
SbxPath sbx_paths[SBX_MAX_PATHS];
int sbx_npaths;
static char sbx_status[512];

int sandbox_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-sandbox") || *i + 1 >= argc) return 0;
    const char *v = argv[++*i];
    if (!strcmp(v, "on")) g_sandbox = 1;
    else if (!strcmp(v, "off")) g_sandbox = 0;
    else die("-sandbox takes on or off, not %s", v);
    return 1;
}

void sandbox_add(const char *path, unsigned what)
{
    if (!path || !*path) return;
    for (int i = 0; i < sbx_npaths; i++)
        if (!strcmp(sbx_paths[i].path, path)) { sbx_paths[i].what |= what; return; }
    if (sbx_npaths == SBX_MAX_PATHS) {
        static int told;
        if (!told++) sandbox_note("more than %d paths: %s and later ones left out", SBX_MAX_PATHS, path);
        return;
    }
    char *p = strdup(path);
    if (!p) return;
    sbx_paths[sbx_npaths].path = p;
    sbx_paths[sbx_npaths++].what = what;
}

void sandbox_parent(const char *path, char *out, size_t n)
{
    size_t k = strlen(path);
    while (k && path[k - 1] != '/' && path[k - 1] != '\\' && path[k - 1] != ':') k--;
    if (!k) { snprintf(out, n, "."); return; }
    if (k > 1 && path[k - 1] != ':' && !(k == 3 && path[1] == ':')) k--;   /* drop the separator, but keep "/" and "C:\" */
    if (k >= n) k = n - 1;
    memcpy(out, path, k);
    out[k] = 0;
}

/* A file saved whole: NAME.new is written, then renamed over NAME. */
static void sandbox_add_saved(const char *file)
{
    char d[1024];
    if (!file) return;
    sandbox_parent(file, d, sizeof d);
    sandbox_add(d, SBX_READ | SBX_WRITE | SBX_CREATE);
}

void sandbox_collect(void)
{
    sandbox_add_saved(g_bios_vars);
    sandbox_add_saved(g_tpm_path);
    for (int i = 0; i < vfs_nshares; i++)
        if (vfs_shares[i] && vfs_shares[i]->path)
            sandbox_add(vfs_shares[i]->path, vfs_shares[i]->ro ? SBX_READ | SBX_DIR
                                                             : SBX_READ | SBX_DIR | SBX_WRITE | SBX_CREATE | SBX_TREE);
    int rw = 0;
    const char *ad = agent_sandbox_dir(&rw);
    if (ad) sandbox_add(ad, SBX_READ | SBX_DIR | (rw ? SBX_WRITE | SBX_CREATE : 0));
}

void sandbox_note(const char *fmt, ...)
{
    size_t n = strlen(sbx_status);
    if (n && n < sizeof sbx_status - 2) { sbx_status[n++] = ';'; sbx_status[n++] = ' '; sbx_status[n] = 0; }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(sbx_status + n, sizeof sbx_status - n, fmt, ap);
    va_end(ap);
}

const char *sandbox_status(void)
{
    if (!g_sandbox) return "off (-sandbox off)";
    return sbx_status[0] ? sbx_status : "on (not applied yet)";
}

void sandbox_report(void) { fprintf(stderr, "vslop: sandbox: %s\n", sandbox_status()); }

int sandbox_escape_test(void)
{
    static int seen, on, fired_gen;
    if (!debug_on("escapetest", &seen, &on) || fired_gen == dbg_gen) return 0;
    fired_gen = dbg_gen;
    return 1;
}
