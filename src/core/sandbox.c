/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sandbox.c - see sandbox.h. */
#include "core/sandbox.h"
#include <stdarg.h>
#include "dev/dev_fw.h"
#include "dev/dev_tpm.h"
#include "dev/dev_virtiofs.h"
#include "ctl/agent.h"
#include "net/net_dnsctl.h"
#include "core/options.h"     /* vm_opts.tools_default */
#include "bios/bios_disk.h"   /* the CD drives */
#include "core/vslop_config.h"  /* cfg_file: disk attach */
#include "ctl/control.h"        /* ctl_cfg.on: disk attach */

const char *g_sandbox_lite;
SbxPath *sbx_paths;
int sbx_npaths;
static int sbx_cap;
static char sbx_status[512];

void sandbox_add(const char *path, unsigned what)
{
    if (!path || !*path) return;
    for (int i = 0; i < sbx_npaths; i++)
        if (!strcmp(sbx_paths[i].path, path)) { sbx_paths[i].what |= what; return; }
    /* AUD-23: no fixed limit, nothing left out. A path that cannot be
     * kept would be a file vslop needs and Landlock then refuses, found
     * only when it is used: stop now instead (fail closed). */
    if (sbx_npaths == sbx_cap) {
        int nc = sbx_cap ? sbx_cap * 2 : 32;
        SbxPath *np = realloc(sbx_paths, (size_t)nc * sizeof *np);
        if (!np) die("sandbox: no memory for the list of allowed paths (%s)", path);
        sbx_paths = np;
        sbx_cap = nc;
    }
    char *p = strdup(path);
    if (!p) die("sandbox: no memory for the list of allowed paths (%s)", path);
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

/* A file saved whole: a new NAME.RANDOM.new is written, then renamed over
 * NAME (host_save_file()). That needs the folder: Landlock has no rule for
 * a file that does not exist yet. Write and create only (AUD-23): the file
 * is read once at start-up, before the rules apply (-bios-vars, -tpm), so
 * the other files in that folder stay unreadable. */
static void sandbox_add_saved(const char *file)
{
    char d[1024];
    if (!file) return;
    sandbox_parent(file, d, sizeof d);
    sandbox_add(d, SBX_WRITE | SBX_CREATE);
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
    ndc_sandbox();   /* dns-hosts= files, read again by `dns reload` */
    /* `cdrom insert tools` (control.c): the bundled guest tools disc, if there is one */
    if ((cd.drive || tools_cd.drive) && vm_opts.tools_default && host_path_exists(vm_opts.tools_default))
        sandbox_add(vm_opts.tools_default, SBX_READ);
    /* `disk attach NAME` (control.c, 0.6): a disk image in the VM's folder,
     * opened for writing while the machine runs, and vm.cfg replaced to
     * keep it (Landlock has no rule for a file added later: the folder).
     * Without -config the -snapdir folder, which the platform adds. */
    if (ctl_cfg.on && cfg_file) {
        char d[1024];
        sandbox_parent(cfg_file, d, sizeof d);
        sandbox_add(d, SBX_READ | SBX_WRITE | SBX_CREATE | SBX_DIR);
    }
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
