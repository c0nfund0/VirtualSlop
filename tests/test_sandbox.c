/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_sandbox.c - src/core/sandbox.c without a hypervisor: -sandbox's
 * parsing, sandbox_parent(), the paths sandbox_collect() takes from the
 * options. Built for Windows (with src/host/sandbox_win.c) it also runs
 * host_sandbox_apply() and the escape probe under Wine, where most of the
 * calls are refused or missing: every step must fail soft (a note, no
 * exit), and with the job object in place cmd.exe must not start.
 */
#include "core/sandbox.h"
#include "dev/dev_fw.h"
#include "dev/dev_tpm.h"
#include "dev/dev_virtiofs.h"
#include "ctl/agent.h"
#include <stdarg.h>

/* what sandbox.c reads from the rest of the machine */
char g_debug[128];
volatile int dbg_gen = 1;
int debug_on(const char *name, int *seen, int *on) { (void)seen; *on = strstr(g_debug, name) != NULL; return *on; }
static int died;
void die(const char *fmt, ...) { (void)fmt; died++; }
const char *g_bios_vars, *g_tpm_path;
VfsShare *vfs_shares[VFS_MAX_SHARES];
int vfs_nshares;
static const char *agent_dir_v; static int agent_rw;
const char *agent_sandbox_dir(int *rw) { *rw = agent_rw; return agent_dir_v; }

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static unsigned what_of(const char *p)
{
    for (int i = 0; i < sbx_npaths; i++) if (!strcmp(sbx_paths[i].path, p)) return sbx_paths[i].what;
    return 0;
}

int main(void)
{
    char a0[] = "vslop", a1[] = "-sandbox", on[] = "on", off[] = "off", bad[] = "maybe";
    char *av[] = { a0, a1, off };
    int i = 1;
    CHECK(sandbox_option(3, av, &i) && i == 2 && g_sandbox == 0, "-sandbox off");
    av[2] = on; i = 1;
    CHECK(sandbox_option(3, av, &i) && i == 2 && g_sandbox == 1, "-sandbox on");
    i = 1;
    CHECK(!sandbox_option(2, av, &i) && i == 1, "-sandbox without a value is not taken");
    av[2] = bad; i = 1; died = 0;
    sandbox_option(3, av, &i);
    CHECK(died == 1, "-sandbox maybe refused");
    g_sandbox = 1;

    char d[64];
    sandbox_parent("a/b/c.vars", d, sizeof d); CHECK(!strcmp(d, "a/b"), "parent a/b/c.vars");
    sandbox_parent("c.vars", d, sizeof d);     CHECK(!strcmp(d, "."), "parent of a bare name");
    sandbox_parent("/c.vars", d, sizeof d);    CHECK(!strcmp(d, "/"), "parent /c.vars");
    sandbox_parent("C:\\vm\\t.tpm", d, sizeof d); CHECK(!strcmp(d, "C:\\vm"), "parent C:\\vm\\t.tpm");
    sandbox_parent("C:\\t.tpm", d, sizeof d);  CHECK(!strcmp(d, "C:\\"), "parent C:\\t.tpm");

    VfsShare s1, s2;
    memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
    s1.path = "share-rw"; s2.path = "share-ro"; s2.ro = 1;
    vfs_shares[0] = &s1; vfs_shares[1] = &s2; vfs_nshares = 2;
    g_bios_vars = "vm/OVMF_VARS.fd"; g_tpm_path = "vm/t.tpm";
    agent_dir_v = "xfer"; agent_rw = 0;
    sandbox_collect();
    CHECK(what_of("vm") == (SBX_READ | SBX_WRITE | SBX_CREATE), "-bios-vars and -tpm: their folder, once, read/write/create");
    CHECK(what_of("share-rw") == (SBX_READ | SBX_DIR | SBX_WRITE | SBX_CREATE | SBX_TREE), "a read-write share");
    CHECK(what_of("share-ro") == (SBX_READ | SBX_DIR), "a read-only share: read only");
    CHECK(what_of("xfer") == (SBX_READ | SBX_DIR), "agent folder, files only to the guest: read only");
    CHECK(sbx_npaths == 4, "four paths");
    for (int k = 0; k < SBX_MAX_PATHS + 4; k++) { char p[32]; snprintf(p, sizeof p, "p%d", k); sandbox_add(p, SBX_READ); }
    CHECK(sbx_npaths == SBX_MAX_PATHS, "the list stops at its size");
    CHECK(strstr(sandbox_status(), "left out") != NULL, "and says what it left out");

#ifdef _WIN32
    host_sandbox_apply();   /* under Wine: refusals become notes */
    printf("status: %s\n", sandbox_status());
    host_sandbox_probe();
#endif
    if (fails) { printf("FAIL: %d checks\n", fails); return 1; }
    printf("PASS: sandbox unit checks\n");
    return 0;
}
