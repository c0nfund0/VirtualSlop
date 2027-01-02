/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_sandbox_thread.c - which threads are inside the Landlock rules
 * (src/host/sandbox_posix.c, host_sandbox_thread_parent()/_child()): a
 * thread that never entered them makes another one after the main thread
 * has. The new one must enter them by itself; it used to take the main
 * thread's word for it and stayed outside (security review R3). Checked by
 * what a thread can open, not by what it says. Skipped without Landlock.
 */
#define _GNU_SOURCE
#include "core/sandbox.c"
#include "host/sandbox_posix.c"
#include <pthread.h>
#include <sys/wait.h>
#include <semaphore.h>

char g_debug[128];
volatile int dbg_gen = 1;
int debug_on(const char *name, int *seen, int *on) { (void)name; (void)seen; *on = 0; return 0; }
void die(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); exit(1); }
const char *g_bios_vars, *g_tpm_path;
VfsShare *vfs_shares[VFS_MAX_SHARES];
int vfs_nshares;
const char *agent_sandbox_dir(int *rw) { *rw = 0; return NULL; }
Disk cd, tools_cd;
VmOpts vm_opts;
int host_path_exists(const char *path) { struct stat st; return path && stat(path, &st) == 0; }
const char *host_local_path(int i) { (void)i; return NULL; }
void ndc_sandbox(void) { }

typedef struct { int token, opened; } Child;
static int can_open(void) { int f = open("/etc/passwd", O_RDONLY | O_CLOEXEC); if (f >= 0) close(f); return f >= 0; }
static void *child(void *p)   /* as host_thread_main() */
{
    Child *c = p;
    host_sandbox_thread_child(c->token);
    c->opened = can_open();
    return NULL;
}
static Child make_child(void)   /* as host_thread() */
{
    Child c = { host_sandbox_thread_parent(), -1 };
    pthread_t t;
    if (pthread_create(&t, NULL, child, &c)) die("FAIL: no thread\n");
    pthread_join(t, NULL);
    return c;
}
static sem_t applied;
static int outside_opened;
static Child from_outside;
static void *outside(void *p)   /* a worker that failed to enter the rules */
{
    (void)p;
    sem_wait(&applied);
    outside_opened = can_open();
    from_outside = make_child();
    return NULL;
}

/* A rule set the kernel refuses (no rule set at all): vslop must end, and
 * the thread's work must not begin. In a process of its own. */
static int refused_ends(int whole)
{
    fflush(stdout);
    pid_t p = fork();
    if (!p) {
        if (!freopen("/dev/null", "w", stdout)) _exit(0);
        ll_fd = open("/dev/null", O_RDONLY);
        if (whole) host_sandbox_apply(); else make_child();
        _exit(0);   /* went on */
    }
    int st = 0;
    return p > 0 && waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 1;
}

int main(void)
{
    pthread_t t;
    sem_init(&applied, 0, 0);
    host_sandbox_prepare();
    if (ll_fd < 0) { printf("threads and Landlock: skipped (no Landlock here)\n"); return 0; }
    if (!refused_ends(0)) die("FAIL: a thread the kernel refuses runs on outside the rules\n");
    if (!refused_ends(1)) die("FAIL: vslop runs on when its main thread is refused\n");
    if (pthread_create(&t, NULL, outside, NULL)) die("FAIL: no thread\n");
    Child early = make_child();
    prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    /* host_sandbox_apply() without seccomp, which would stop this test */
    if (syscall(SYS_landlock_restrict_self, ll_fd, 0)) { printf("threads and Landlock: skipped (refused)\n"); return 0; }
    sbx_locked = 1;
    Child late = make_child();
    sem_post(&applied);
    pthread_join(t, NULL);
    int bad = 0;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); bad = 1; } } while (0)
    CHECK(!early.opened, "a thread made before the main thread entered is inside");
    CHECK(!late.opened && late.token == 2, "a thread made afterwards inherits them");
    CHECK(outside_opened, "the worker of this test is outside (else it shows nothing)");
    CHECK(!from_outside.opened, "a thread made by one outside enters by itself");
    if (!bad) printf("threads and Landlock: each new thread is inside the rules, whoever makes it; a refused one stops vslop\n");
    return bad;
}
