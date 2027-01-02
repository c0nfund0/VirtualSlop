/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sandbox_posix.c - the Linux side of the process sandbox (core/sandbox.h).
 *
 * 1. PR_SET_NO_NEW_PRIVS: no set-uid/file-capability gains through exec
 *    (and the precondition of the other two for an unprivileged process).
 * 2. Landlock (Linux 5.13+; ABI probed, newer rights used when present):
 *    file access only beneath the paths sandbox_collect() and the platform
 *    listed, with the rights they need; files vslop opened before (disk
 *    images, /dev/kvm, firmware, kernel) keep working, as Landlock checks at
 *    open. ABI 4+: no TCP listening socket can be bound (the control port
 *    and -serial tcp: bind theirs first); seccomp refuses bind() and
 *    listen() on every ABI anyway. Rules are per folder where a file is
 *    made new (saved as NAME.RANDOM.new + rename), with only the rights
 *    that use needs; a path that is a file gets file rights only.
 *    Landlock is per thread: the rule
 *    set is made before the first thread starts, threads started before
 *    the main thread enforces it enforce it themselves (host_thread()), and
 *    later threads inherit it.
 * 3. seccomp-bpf (x86-64): an allow-list of the system calls vslop uses
 *    after start-up, found by running the guest tests under strace -f and
 *    with VSLOP_DEBUG=sandbox in a SANDBOX_DEBUG build. Arguments are checked where that is cheap:
 *    no PROT_EXEC in mmap/mprotect (no new code), ioctl only KVM's
 *    (type 0xAE) and a few terminal/socket ones, clone only for threads
 *    (clone3 answers ENOSYS so glibc falls back to clone), socket only
 *    AF_INET and AF_INET6, tgkill only to this process, rt_sigaction never for SIGSYS
 *    (the handler below cannot be replaced). Anything else raises SIGSYS:
 *    the handler names the call and ends vslop (exit 159). Only in a build
 *    made with -DSANDBOX_DEBUG (make SANDBOX_DEBUG=1, for developers):
 *    with VSLOP_DEBUG=sandbox at start, the handler logs each call once
 *    and makes it itself (from one fixed instruction the filter lets
 *    through), so a missing entry can be found without stopping - not a
 *    sandbox then, which is why a default build has no such mode.
 *
 * Raw kernel interfaces only (linux/seccomp.h, linux/filter.h; Landlock's
 * constants are written out below because older headers lack the newer
 * ABIs); no libseccomp.
 */
#define _GNU_SOURCE
#include "core/sandbox.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>

/* ------------------------------------------------------------ Landlock */
#define LL_EXECUTE     (1ULL << 0)
#define LL_WRITE_FILE  (1ULL << 1)
#define LL_READ_FILE   (1ULL << 2)
#define LL_READ_DIR    (1ULL << 3)
#define LL_REMOVE_DIR  (1ULL << 4)
#define LL_REMOVE_FILE (1ULL << 5)
#define LL_MAKE_CHAR   (1ULL << 6)
#define LL_MAKE_DIR    (1ULL << 7)
#define LL_MAKE_REG    (1ULL << 8)
#define LL_MAKE_SOCK   (1ULL << 9)
#define LL_MAKE_FIFO   (1ULL << 10)
#define LL_MAKE_BLOCK  (1ULL << 11)
#define LL_MAKE_SYM    (1ULL << 12)
#define LL_REFER       (1ULL << 13)   /* ABI 2 */
#define LL_TRUNCATE    (1ULL << 14)   /* ABI 3 */
#define LL_IOCTL_DEV   (1ULL << 15)   /* ABI 5 */
#define LL_NET_BIND_TCP (1ULL << 0)   /* ABI 4 */
#define LL_FILE_RIGHTS (LL_EXECUTE | LL_WRITE_FILE | LL_READ_FILE | LL_TRUNCATE | LL_IOCTL_DEV)
#define LL_RULE_PATH 1
#define LL_VERSION   1u
struct ll_attr { uint64_t fs, net; };
struct ll_path { uint64_t allowed; int32_t fd; } __attribute__((packed));
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#define SYS_landlock_add_rule 445
#define SYS_landlock_restrict_self 446
#endif

static int ll_fd = -1, ll_abi, ll_rules, ll_done;
static uint64_t ll_handled;
static __thread int sbx_locked;   /* this thread is in the Landlock domain */

static void ll_add(const char *path, unsigned what)
{
    int fd = open(path, O_PATH | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        if (fd >= 0) close(fd);
        sandbox_note("%s: not there, no access", path);
        return;
    }
    uint64_t a = 0;
    if (what & SBX_READ) a |= LL_READ_FILE;
    if (what & SBX_DIR) a |= LL_READ_DIR;
    if (what & SBX_WRITE) a |= LL_WRITE_FILE | LL_TRUNCATE;
    if (what & SBX_CREATE) a |= LL_MAKE_REG | LL_REMOVE_FILE | LL_WRITE_FILE | LL_TRUNCATE;
    if (what & SBX_TREE) a |= LL_MAKE_DIR | LL_REMOVE_DIR | LL_REFER;
    if (what & SBX_SOCKDIR) a |= LL_REMOVE_FILE;
    if (!S_ISDIR(st.st_mode)) a &= LL_FILE_RIGHTS;
    a &= ll_handled;
    struct ll_path r = { a, fd };
    if (a && syscall(SYS_landlock_add_rule, ll_fd, LL_RULE_PATH, &r, 0) == 0) ll_rules++;
    else if (a) sandbox_note("Landlock rule for %s refused (%s)", path, strerror(errno));
    close(fd);
}
static void ll_add_pending(void)
{
    for (; ll_done < sbx_npaths; ll_done++) ll_add(sbx_paths[ll_done].path, sbx_paths[ll_done].what);
}

void host_sandbox_prepare(void)
{
    if (g_sandbox_lite) return;
    ll_abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0, LL_VERSION);
    if (ll_abi < 1) {
        sandbox_note("Landlock not available (%s): files are not restricted", strerror(errno));
        return;
    }
    ll_handled = (LL_MAKE_SYM << 1) - 1;
    if (ll_abi >= 2) ll_handled |= LL_REFER;
    if (ll_abi >= 3) ll_handled |= LL_TRUNCATE;
    if (ll_abi >= 5) ll_handled |= LL_IOCTL_DEV;
    struct ll_attr at = { ll_handled, ll_abi >= 4 ? LL_NET_BIND_TCP : 0 };
    ll_fd = (int)syscall(SYS_landlock_create_ruleset, &at, ll_abi >= 4 ? sizeof at : sizeof at.fs, 0);
    if (ll_fd < 0) { sandbox_note("Landlock refused the rule set (%s): files are not restricted", strerror(errno)); return; }
    fcntl(ll_fd, F_SETFD, FD_CLOEXEC);
    /* what any run reads: the resolver (NAT DNS), the time zone, randomness */
    sandbox_add("/etc/resolv.conf", SBX_READ);
    sandbox_add("/etc/localtime", SBX_READ);
    sandbox_add("/dev/urandom", SBX_READ);
    ll_add_pending();
}

/* host_thread(): 1 = the new thread must enforce the rule set itself (its
 * creator has not), 2 = it inherits it, 0 = nothing to do. Only what this
 * very thread has done counts: a creator that is outside the rules makes
 * threads outside them, whatever the main thread has entered since.
 * A kernel that made the rule set and then refuses a thread stops vslop
 * (owner, 2027-01-02): the VM would run on with a thread that may open
 * every file of the user's. A kernel without Landlock is only noted. */
int host_sandbox_thread_parent(void) { return ll_fd < 0 ? 0 : sbx_locked ? 2 : 1; }
void host_sandbox_thread_child(int token)
{
    if (token == 2) { sbx_locked = 1; return; }
    if (token != 1) return;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && syscall(SYS_landlock_restrict_self, ll_fd, 0) == 0) sbx_locked = 1;
    else die("sandbox: a thread could not enter the Landlock file rules (%s): the VM is stopped", strerror(errno));
}

/* ------------------------------------------------------------ seccomp */
#if defined(__x86_64__)
#ifdef SANDBOX_DEBUG
static int sbx_log_mode;
static int sbx_log_fd = -1;   /* VSLOP_SANDBOX_LOG=FILE (log mode): the lines go there too, for test runs */
#else
enum { sbx_log_mode = 0, sbx_log_fd = -1 };   /* a default build always enforces */
#endif
static pid_t sbx_pid;
static unsigned char sbx_logged[1024];

#ifdef SANDBOX_DEBUG
/* The one syscall instruction the filter lets through in log mode: the
 * SIGSYS handler makes the blocked call from here. Not in a default build. */
long sbx_passthru(long nr, long a1, long a2, long a3, long a4, long a5, long a6);
extern const char sbx_passthru_ret[];
__asm__(".text\n"
        ".globl sbx_passthru\n.hidden sbx_passthru\n.type sbx_passthru,@function\n"
        "sbx_passthru:\n"
        "  endbr64\n"
        "  mov %rdi, %rax\n  mov %rsi, %rdi\n  mov %rdx, %rsi\n  mov %rcx, %rdx\n"
        "  mov %r8, %r10\n  mov %r9, %r8\n  mov 8(%rsp), %r9\n"
        "  syscall\n"
        ".globl sbx_passthru_ret\n.hidden sbx_passthru_ret\n"
        "sbx_passthru_ret:\n"
        "  ret\n"
        ".size sbx_passthru, .-sbx_passthru\n");
#endif

static const struct { int nr; const char *name; } sbx_names[] = {
    { SYS_execve, "execve" }, { SYS_execveat, "execveat" }, { SYS_fork, "fork" }, { SYS_vfork, "vfork" },
    { SYS_clone, "clone (not a thread)" }, { SYS_ptrace, "ptrace" }, { SYS_socket, "socket (not AF_INET/AF_INET6)" },
    { SYS_mmap, "mmap (executable)" }, { SYS_mprotect, "mprotect (executable)" }, { SYS_ioctl, "ioctl (not KVM)" },
    { SYS_open, "open" }, { SYS_kill, "kill" }, { SYS_tgkill, "tgkill (another process)" }, { SYS_prctl, "prctl" },
    { SYS_socketpair, "socketpair" }, { SYS_memfd_create, "memfd_create" }, { SYS_mknodat, "mknodat" },
    { SYS_symlinkat, "symlinkat" }, { SYS_linkat, "linkat" }, { SYS_process_vm_readv, "process_vm_readv" },
    { SYS_process_vm_writev, "process_vm_writev" }, { SYS_bpf, "bpf" }, { SYS_unshare, "unshare" },
    { SYS_bind, "bind" }, { SYS_listen, "listen" },
};
static void sbx_put(char **o, const char *s) { while (*s) *(*o)++ = *s++; }
static void sbx_put_num(char **o, unsigned long v)
{
    char b[24]; int n = 0;
    do b[n++] = (char)('0' + v % 10); while ((v /= 10) && n < 23);
    while (n) *(*o)++ = b[--n];
}
static void sbx_sigsys(int sig, siginfo_t *si, void *ctx)
{
    (void)sig;
    ucontext_t *uc = ctx;
    int nr = si->si_syscall;
    char msg[256], *o = msg;
    const char *name = NULL;
    for (size_t i = 0; i < sizeof sbx_names / sizeof sbx_names[0]; i++) if (sbx_names[i].nr == nr) name = sbx_names[i].name;
    int first = nr < 0 || nr >= (int)sizeof sbx_logged || !sbx_logged[nr];
    if (nr >= 0 && nr < (int)sizeof sbx_logged) sbx_logged[nr] = 1;
    if (first || !sbx_log_mode) {
        sbx_put(&o, sbx_log_mode ? "vslop: sandbox: would block system call " : "vslop: sandbox: blocked system call ");
        sbx_put_num(&o, (unsigned long)nr);
        if (name) { sbx_put(&o, " ("); sbx_put(&o, name); sbx_put(&o, ")"); }
        sbx_put(&o, sbx_log_mode ? " (VSLOP_DEBUG=sandbox: allowed)\n"
                                 : "; vslop stops (the sandbox is always on)\n");
        if (write(2, msg, (size_t)(o - msg)) < 0) { }
        if (sbx_log_fd >= 0 && write(sbx_log_fd, msg, (size_t)(o - msg)) < 0) { }
    }
    if (!sbx_log_mode) syscall(SYS_exit_group, 128 + SIGSYS);
#ifdef SANDBOX_DEBUG
    greg_t *g = uc->uc_mcontext.gregs;
    g[REG_RAX] = sbx_passthru(nr, g[REG_RDI], g[REG_RSI], g[REG_RDX], g[REG_R10], g[REG_R8], g[REG_R9]);
#else
    (void)uc;
#endif
}

/* The filter, built in place. */
#define SBX_MAXI 400
static struct sock_filter sf[SBX_MAXI];
static int sfn;
static void emit(uint16_t code, uint32_t k, uint8_t jt, uint8_t jf)
{
    if (sfn < SBX_MAXI) sf[sfn] = (struct sock_filter)BPF_JUMP(code, k, jt, jf);
    sfn++;
}
#define LD(off)   emit(BPF_LD | BPF_W | BPF_ABS, (uint32_t)(off), 0, 0)
#define RET(v)    emit(BPF_RET | BPF_K, (v), 0, 0)
#define NR_OFF    offsetof(struct seccomp_data, nr)
#define ARG_LO(n) (offsetof(struct seccomp_data, args) + 8 * (n))
#define ALLOW     SECCOMP_RET_ALLOW
#define TRAP      SECCOMP_RET_TRAP
static void allow(int nr) { emit(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 1); RET(ALLOW); }
/* nr with its argument n's low 32 bits equal to v: ALLOW (else TRAP) */
static void allow_if_arg(int nr, int n, uint32_t v)
{
    emit(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 4);
    LD(ARG_LO(n));
    emit(BPF_JMP | BPF_JEQ | BPF_K, v, 0, 1);
    RET(ALLOW);
    RET(TRAP);
}
/* nr allowed when argument n is a or b */
static void allow_if_arg2(int nr, int n, uint32_t a, uint32_t b)
{
    emit(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 5);
    LD(ARG_LO(n));
    emit(BPF_JMP | BPF_JEQ | BPF_K, a, 1, 0);
    emit(BPF_JMP | BPF_JEQ | BPF_K, b, 0, 1);
    RET(ALLOW);
    RET(TRAP);
}
/* nr allowed unless argument n has one of the bits in m */
static void allow_unless_bits(int nr, int n, uint32_t m)
{
    emit(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)nr, 0, 4);
    LD(ARG_LO(n));
    emit(BPF_JMP | BPF_JSET | BPF_K, m, 1, 0);
    RET(ALLOW);
    RET(TRAP);
}

static const int sbx_plain[] = {
    /* files (Landlock decides which) */
    SYS_read, SYS_write, SYS_readv, SYS_writev, SYS_pread64, SYS_pwrite64, SYS_preadv, SYS_pwritev,
    SYS_preadv2, SYS_pwritev2, SYS_lseek, SYS_close, SYS_fstat, SYS_stat, SYS_lstat, SYS_newfstatat,
    SYS_statx, SYS_fsync, SYS_fdatasync, SYS_ftruncate, SYS_fallocate, SYS_openat, SYS_getdents64,
    SYS_readlink, SYS_readlinkat, SYS_mkdirat, SYS_unlinkat, SYS_unlink, SYS_renameat, SYS_renameat2, SYS_rename,
    SYS_fchmod, SYS_fchmodat, SYS_utimensat, SYS_fcntl, SYS_flock, SYS_dup, SYS_dup3, SYS_statfs,
    SYS_fstatfs, SYS_faccessat, SYS_faccessat2, SYS_access, SYS_getcwd, SYS_close_range,
    /* memory (mmap/mprotect below) */
    SYS_munmap, SYS_madvise, SYS_mremap, SYS_brk,
    /* threads, signals, time */
    SYS_futex, SYS_set_robust_list, SYS_get_robust_list, SYS_rseq, SYS_exit, SYS_exit_group,
    SYS_gettid, SYS_getpid, SYS_sched_yield, SYS_sched_getaffinity, SYS_rt_sigprocmask,
    SYS_rt_sigreturn, SYS_sigaltstack, SYS_restart_syscall, SYS_nanosleep, SYS_clock_nanosleep,
    SYS_clock_gettime, SYS_clock_getres, SYS_gettimeofday, SYS_time, SYS_timer_settime,
    SYS_timer_gettime, SYS_getuid, SYS_geteuid, SYS_getgid, SYS_getegid, SYS_getrandom,
    SYS_poll, SYS_ppoll, SYS_select, SYS_pselect6, SYS_uname, SYS_sysinfo,
    SYS_epoll_create1, SYS_epoll_ctl, SYS_epoll_wait, SYS_epoll_pwait,   /* the NAT's watching thread (vslop_kvm.c) */
    /* sockets: the NAT, the control port, -serial tcp: (socket() below);
     * no listen() and no bind() (AUD-23): every listener (-control,
     * -serial tcp:/pipe:, -vnc) is made before the rules apply, nothing
     * opens one later, and host_addr_is_local() asks with connect(). So
     * an escaped guest cannot take a port even where Landlock has no
     * network rules (ABI < 4). */
    SYS_connect, SYS_accept, SYS_accept4, SYS_sendto, SYS_recvfrom,
    SYS_sendmsg, SYS_recvmsg, SYS_sendmmsg, SYS_recvmmsg, SYS_shutdown, SYS_getsockopt,
    SYS_setsockopt, SYS_getsockname, SYS_getpeername,
};
static const uint32_t sbx_ioctls[] = { TCGETS, TCSETS, TCSETSW, TCSETSF, TIOCGWINSZ, FIONBIO, FIONREAD, TIOCOUTQ, FIOCLEX };

static int sbx_build(void)
{
    sfn = 0;
    LD(offsetof(struct seccomp_data, arch));
    emit(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
    RET(SECCOMP_RET_KILL_PROCESS);
    LD(NR_OFF);
    emit(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1);   /* x32 system calls */
    RET(SECCOMP_RET_KILL_PROCESS);
#ifdef SANDBOX_DEBUG
    if (sbx_log_mode) {   /* the handler's own call goes through */
        uint64_t ip = (uint64_t)(uintptr_t)sbx_passthru_ret;
        LD(offsetof(struct seccomp_data, instruction_pointer));
        emit(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)ip, 0, 3);
        LD(offsetof(struct seccomp_data, instruction_pointer) + 4);
        emit(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(ip >> 32), 0, 1);
        RET(ALLOW);
        LD(NR_OFF);
    }
#endif
    for (size_t i = 0; i < sizeof sbx_plain / sizeof sbx_plain[0]; i++) allow(sbx_plain[i]);
    allow_unless_bits(SYS_mmap, 2, PROT_EXEC);
    allow_unless_bits(SYS_mprotect, 2, PROT_EXEC);
    emit(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 4);   /* threads only */
    LD(ARG_LO(0));
    emit(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 0, 1);
    RET(ALLOW);
    RET(TRAP);
    LD(NR_OFF);   /* not needed after a block that always returns, but cheap to keep the pattern obvious */
    emit(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1);
    RET(SECCOMP_RET_ERRNO | ENOSYS);
    allow_if_arg2(SYS_socket, 0, AF_INET, AF_INET6);   /* AF_INET6: the NAT's IPv6 (net_ip6.h) */
    allow_if_arg(SYS_tgkill, 0, (uint32_t)sbx_pid);
    allow_if_arg(SYS_prlimit64, 0, 0);
    /* a thread made just before the rules applied enters them itself
     * (host_sandbox_thread_child()); both calls only ever restrict more */
    allow_if_arg(SYS_prctl, 0, PR_SET_NO_NEW_PRIVS);
    allow(SYS_landlock_restrict_self);
    LD(NR_OFF);
    emit(BPF_JMP | BPF_JEQ | BPF_K, SYS_rt_sigaction, 0, 4);
    LD(ARG_LO(0));
    emit(BPF_JMP | BPF_JEQ | BPF_K, SIGSYS, 0, 1);
    RET(SECCOMP_RET_KILL_PROCESS);
    RET(ALLOW);
    LD(NR_OFF);
    int n = (int)(sizeof sbx_ioctls / sizeof sbx_ioctls[0]);
    emit(BPF_JMP | BPF_JEQ | BPF_K, SYS_ioctl, 0, (uint8_t)(6 + 2 * n));
    LD(ARG_LO(1));
    emit(BPF_ALU | BPF_AND | BPF_K, 0xFF00u, 0, 0);
    emit(BPF_JMP | BPF_JEQ | BPF_K, 0xAE00u, 0, 1);   /* KVM's ioctls: _IO*(0xAE, ...) */
    RET(ALLOW);
    LD(ARG_LO(1));
    for (int i = 0; i < n; i++) { emit(BPF_JMP | BPF_JEQ | BPF_K, sbx_ioctls[i], 0, 1); RET(ALLOW); }
    RET(TRAP);
    RET(TRAP);   /* everything else */
    return sfn <= SBX_MAXI;
}

static void sbx_log_open(void)   /* before Landlock */
{
#ifdef SANDBOX_DEBUG
    static int seen, on;
    sbx_log_mode = debug_on("sandbox", &seen, &on);
    const char *lf = getenv("VSLOP_SANDBOX_LOG");
    if (sbx_log_mode && lf && *lf) sbx_log_fd = open(lf, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
#endif
}
static void sbx_seccomp(void)
{
    sbx_pid = getpid();
    if (!sbx_build()) { sandbox_note("seccomp: filter too long, not applied"); return; }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = sbx_sigsys;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, NULL)) { sandbox_note("seccomp: no SIGSYS handler (%s), not applied", strerror(errno)); return; }
    struct sock_fprog prog = { (unsigned short)sfn, sf };
    long r = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (r != 0) { sandbox_note("seccomp refused (%s), not applied", r > 0 ? "a thread could not be synchronised" : strerror(errno)); return; }
    sandbox_note(sbx_log_mode ? "seccomp allow-list in LOG mode (SANDBOX_DEBUG build, VSLOP_DEBUG=sandbox: blocked calls are logged and allowed)"
                              : "seccomp allow-list");
}
#else
static void sbx_log_open(void) { }
static void sbx_seccomp(void) { sandbox_note("seccomp: only built for x86-64"); }
#endif

void host_sandbox_apply(void)
{
    tzset();   /* the time zone file, read now */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0) sandbox_note("no new privileges");
    else sandbox_note("no_new_privs refused (%s)", strerror(errno));
    if (g_sandbox_lite) {
        sandbox_note("%s: Landlock and seccomp not applied", g_sandbox_lite);
        sandbox_report();
        return;
    }
    sbx_log_open();
    if (ll_fd >= 0) {
        ll_add_pending();
        if (syscall(SYS_landlock_restrict_self, ll_fd, 0) == 0) {
            sbx_locked = 1;
            sandbox_note("Landlock ABI %d (%d paths%s)", ll_abi, ll_rules, ll_abi >= 4 ? ", no TCP listening" : "");
        } else die("sandbox: the main thread could not enter the Landlock file rules (%s): the VM is not started", strerror(errno));
    }
    sbx_seccomp();
    sandbox_report();
}

/* VSLOP_DEBUG=escapetest: what an escaped guest would try first. */
void host_sandbox_probe(void)
{
    int f = open("/etc/passwd", O_RDONLY | O_CLOEXEC);
    fprintf(stderr, "vslop: escapetest: open /etc/passwd: %s\n", f >= 0 ? "allowed" : strerror(errno));
    if (f >= 0) close(f);
    static int bseen, bon;
    if (debug_on("escapebind", &bseen, &bon)) {   /* VSLOP_DEBUG=escapetest,escapebind: take a TCP port (AUD-23) */
        int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7F000001u);
        fprintf(stderr, "vslop: escapetest: bind a TCP port ...\n");
        int r = s < 0 ? -1 : bind(s, (struct sockaddr *)&a, sizeof a);
        fprintf(stderr, "vslop: escapetest: bind: %s\n", r == 0 ? "allowed" : strerror(errno));
        if (s >= 0) close(s);
    }
    fprintf(stderr, "vslop: escapetest: execve /nonexistent-vslop-escapetest ...\n");
    char *argv[] = { (char *)"x", NULL };
    int r = (int)syscall(SYS_execve, "/nonexistent-vslop-escapetest", argv, argv + 1);
    fprintf(stderr, "vslop: escapetest: execve: %s\n", r == 0 ? "ran" : strerror(errno));
}
