/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_sandbox.c - src/core/sandbox.c without a hypervisor:
 * sandbox_parent(), the paths sandbox_collect() takes from the
 * options. Built for Windows (with src/host/sandbox_win.c) it also runs
 * host_sandbox_apply() and the escape probe under Wine, where most of the
 * calls are refused or missing: every step must fail soft (a note, no
 * exit), and with the job object in place cmd.exe must not start; and
 * -tpm-protect user's DPAPI calls (src/host/tpm_dpapi_win.c) work after
 * it, as the TPM state's saves under the sandbox need: tpm_register()'s
 * check before, a seal and unseal after (Wine enforces little of the
 * sandbox: the real test is on Windows).
 */
#include "core/sandbox.h"
#include "dev/dev_fw.h"
#include "dev/dev_tpm.h"
#include "dev/dev_virtiofs.h"
#include "ctl/agent.h"
#include "bios/bios_disk.h"
#include "core/options.h"
#ifdef _WIN32
#include "dev/tpm_file.h"
#endif
#include <sys/stat.h>
#include <stdarg.h>

/* what sandbox.c reads from the rest of the machine */
char g_debug[128];
volatile int dbg_gen = 1;
int debug_on(const char *name, int *seen, int *on) { (void)seen; *on = strstr(g_debug, name) != NULL; return *on; }
/* die() never returns (base.h): a call here is a failed check, so say so and stop */
void die(const char *fmt, ...)
{
    va_list a; va_start(a, fmt);
    printf("FAIL: die() reached: "); vprintf(fmt, a); printf("\n");
    va_end(a);
    exit(1);
}
const char *g_bios_vars, *g_tpm_path;
VfsShare *vfs_shares[VFS_MAX_SHARES];
int vfs_nshares;
static const char *agent_dir_v; static int agent_rw;
const char *agent_sandbox_dir(int *rw) { *rw = agent_rw; return agent_dir_v; }
Disk cd, tools_cd;   /* the CD drives: with one, `cdrom insert tools` may read the bundled disc */
VmOpts vm_opts;
int host_path_exists(const char *path) { struct stat st; return path && stat(path, &st) == 0; }
static const char *dns_hosts_v;   /* net_dnsctl.c's part: a card's dns-hosts= file, read on `dns reload` */
void ndc_sandbox(void) { if (dns_hosts_v) sandbox_add(dns_hosts_v, SBX_READ); }

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static unsigned what_of(const char *p)
{
    for (int i = 0; i < sbx_npaths; i++) if (!strcmp(sbx_paths[i].path, p)) return sbx_paths[i].what;
    return 0;
}

#ifdef _WIN32
#include <windows.h>
/* 1 if this process's token holds privilege name (enabled or not) */
static int has_priv(const char *name)
{
    HANDLE t;
    LUID l;
    if (!LookupPrivilegeValueA(NULL, name, &l) || !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return 0;
    DWORD n = 0;
    GetTokenInformation(t, TokenPrivileges, NULL, 0, &n);
    TOKEN_PRIVILEGES *tp = n ? (TOKEN_PRIVILEGES *)malloc(n) : NULL;
    int found = 0;
    if (tp && GetTokenInformation(t, TokenPrivileges, tp, n, &n))
        for (DWORD i = 0; i < tp->PrivilegeCount; i++)
            if (tp->Privileges[i].Luid.LowPart == l.LowPart && tp->Privileges[i].Luid.HighPart == l.HighPart) found = 1;
    free(tp);
    CloseHandle(t);
    return found;
}
#endif

int main(void)
{
    CHECK(!strcmp(sandbox_status(), "on (not applied yet)"), "status before apply");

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
    dns_hosts_v = "lab/hosts.txt";
    sandbox_collect();
    CHECK(what_of("vm") == (SBX_WRITE | SBX_CREATE), "-bios-vars and -tpm: their folder, once, write/create, not read (AUD-23)");
    CHECK(what_of("share-rw") == (SBX_READ | SBX_DIR | SBX_WRITE | SBX_CREATE | SBX_TREE), "a read-write share");
    CHECK(what_of("share-ro") == (SBX_READ | SBX_DIR), "a read-only share: read only");
    CHECK(what_of("xfer") == (SBX_READ | SBX_DIR), "agent folder, files only to the guest: read only");
    CHECK(what_of("lab/hosts.txt") == SBX_READ, "a dns-hosts= file: read only");
    CHECK(sbx_npaths == 5, "five paths");
    /* AUD-23: no limit (it was 48, the rest silently dropped) */
    for (int k = 0; k < 300; k++) { char p[32]; snprintf(p, sizeof p, "p%d", k); sandbox_add(p, SBX_READ); }
    CHECK(sbx_npaths == 305, "every path kept, past the old limit of 48");
    CHECK(what_of("p299") == SBX_READ, "the last one too");
    CHECK(!strstr(sandbox_status(), "left out"), "nothing left out, no stop (a die() would have exited)");

#ifdef _WIN32
    static const uint8_t uuid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    char err[600];
    err[0] = 0;
    CHECK(tpmf_check(&host_tpm_dpapi, uuid, err, sizeof err), "DPAPI before the sandbox");
    if (err[0]) printf("  %s\n", err);
    /* -mem-pages: SeLockMemoryPrivilege stays for vslop.c's large-page
     * allocation; every other privilege but SeChangeNotify goes */
    int lock0 = has_priv("SeLockMemoryPrivilege"), dbg0 = has_priv("SeDebugPrivilege");
    g_sandbox_keep_lockmem = 1;
    host_sandbox_apply();   /* under Wine: refusals become notes */
    if (lock0) CHECK(has_priv("SeLockMemoryPrivilege"), "-mem-pages: SeLockMemoryPrivilege kept for the allocation");
    if (dbg0) CHECK(!has_priv("SeDebugPrivilege"), "SeDebugPrivilege removed");
    printf("privileges before: lock memory %d, debug %d; after: %d, %d\n", lock0, dbg0,
           has_priv("SeLockMemoryPrivilege"), has_priv("SeDebugPrivilege"));
    printf("status: %s\n", sandbox_status());
    host_sandbox_probe();
    {   /* the TPM state's save and a load under the sandbox */
        static const uint8_t st[64] = "TPM state under the sandbox";
        uint8_t *f, *back; size_t fn, bn;
        int ok = tpmf_seal(&host_tpm_dpapi, uuid, st, sizeof st, &f, &fn, err, sizeof err);
        CHECK(ok, "DPAPI encryption under the sandbox");
        if (ok) {
            CHECK(tpmf_unseal(&host_tpm_dpapi, uuid, f, fn, &back, &bn, err, sizeof err) && bn == sizeof st && !memcmp(back, st, bn),
                  "DPAPI decryption under the sandbox");
            if (bn == sizeof st) tpmf_free(back, bn);
            free(f);
        }
        printf("DPAPI under the sandbox: %s\n", fails ? err : "encrypt and decrypt work");
    }
#endif
    if (fails) { printf("FAIL: %d checks\n", fails); return 1; }
    printf("PASS: sandbox unit checks\n");
    return 0;
}
