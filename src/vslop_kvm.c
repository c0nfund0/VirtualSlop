/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop - vslop for Linux/KVM, without a window.
 *
 * Linux platform layer for the same machine vslop.c runs on Windows: the
 * device bus, legacy device modules, built-in BIOS and boot logic all come
 * from vslop_core.h, unchanged. Only the hypervisor (KVM instead of WHP) and
 * the host side (a terminal or an SDL2 window instead of a Win32 window) differ. Its purpose is
 * testing the shared core on a machine without Windows; it is not a substitute
 * for running vslop.c itself on WHP (AGENTS.md rule 1), because the WHP run
 * loop, window, and input code in vslop.c are not exercised here at all.
 *
 * Two ways to run it:
 *   interactive  (stdin and stdout are a terminal, and no batch option given)
 *                The 80x25 text screen is drawn live in the terminal, typed
 *                keys go to the guest. Ctrl-] quits.
 *   batch        (-keys / -expect / -timeout / -batch, or not a terminal)
 *                Scripted keys are typed whenever the guest's screen has gone
 *                quiet; the run ends when the script is used up and the screen
 *                is stable (and -expect, if given, is on screen), or when the
 *                guest halts with interrupts off, or at -timeout. The final
 *                screen is printed and the exit status says whether -expect
 *                was found.
 *
 * The terminal has no mode 13h graphics, mouse input or F11 reset; for
 * those, a window: -display sdl (src/ui_sdl.h, builds with SDL2).
 * CPU 0 runs on the main thread: a one-shot timer interrupts KVM_RUN when
 * the guest's next timer interrupt is due and every 10 ms for the terminal,
 * so kick() is a no-op. Each extra CPU (-smp) and the control port, NAT
 * sender etc. have threads of their own; LOCK() is a recursive mutex.
 *
 * Build:  make                (output in build/)
 * Run:    build/vslop -fda tests/bootdemo.img
 *         build/vslop -fda tests/bootdemo.img -keys 'hi\e' -expect 'vslop test OK'
 * Requires read/write access to /dev/kvm and a CPU with VT-x/AMD-V.
 */
#define _GNU_SOURCE
#include <linux/kvm.h>
#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <linux/falloc.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/types.h>
#include <dirent.h>

/* ------------------------------------------- what the machine asks for */
/* One lock for all device state (src/plat.h: LOCK()). CPU 0's thread holds
 * it except while inside KVM_RUN; the other CPUs' threads take it to handle
 * an exit. Recursive, because machine_reset() and kbd_push() take it again. */
static pthread_mutex_t g_mtx;
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }

#include "core/vslop_core.h"   /* the machine: every module's interface */
#include "version.h"
#include "ui_close.h"           /* -close */
#ifdef HAVE_SDL2
#include "ui_sdl.h"
#endif
const int snap_plat_here = SNAP_PLAT_KVM;   /* src/core/vslop_snap.h: whose CPU-state encoding a snapshot holds */
static int g_sdl;      /* the screen is shown in an SDL window (-display sdl) */

/* --------------------------------------------------------------- terminal */
static int g_interactive;
static int g_serial;   /* -kernel: the terminal is the guest's serial port, not a drawing of its screen */
static struct termios g_tio_saved;
static int g_tio_active;

static void term_restore(void)
{
    if (!g_tio_active) return;
    g_tio_active = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &g_tio_saved);
    /* leave the alternate screen, show the cursor, reset colours */
    static const char s[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
    if (!g_serial && write(STDOUT_FILENO, s, sizeof s - 1) < 0) { /* nothing useful to do */ }
}
static void term_raw(void)
{
    if (tcgetattr(STDIN_FILENO, &g_tio_saved) < 0) return;
    struct termios t = g_tio_saved;
    cfmakeraw(&t);
    t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
    g_tio_active = 1;
    atexit(term_restore);
    static const char s[] = "\x1b[?1049h\x1b[2J";
    if (!g_serial && write(STDOUT_FILENO, s, sizeof s - 1) < 0) { /* ignore */ }
}

void die(const char *fmt, ...)
{
    term_restore();
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "vslop: ");
    vfprintf(stderr, fmt, a);
    fprintf(stderr, "\n");
    va_end(a);
    exit(2);
}
/* WP-G (SECURITY.md SEC-009): something during the run vslop cannot get
 * past - a KVM call failed, or the guest made an exit vslop does not
 * handle. -on-crash exit (and before the options are read): die() as
 * before. stop: the process stays; every CPU parks at its stopping point
 * (control.c's ctl_held()) and the control port and window stay up for the
 * owner to decide (src/core/vm_crash.h). The caller carries on as if the
 * call had worked and the CPU parks before its next guest entry. */
static void crash(const char *fmt, ...)
{
    char b[400];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (g_on_crash != VM_CRASH_STOP) die("%s", b);
    if (vm_crash_set(b))
        fprintf(stderr, "\nvslop: CRASHED: %s\nvslop: every CPU is stopped; the control port (stat, regs, read, screen,\n"
                        "  snapshot save, reset, poweroff) and the window stay up (-on-crash exit: end instead)\n", b);
    ctl_plat_kick(1);
}
void kick(void) { }  /* single-threaded: nothing to wake */

/* ------------------------------------------------------- host services */
uint64_t host_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
void host_time(HostTime *t)
{
    time_t now = time(NULL);
    struct tm tm;
    if (g_rtc_utc) gmtime_r(&now, &tm); else localtime_r(&now, &tm);
    t->year = tm.tm_year + 1900; t->month = tm.tm_mon + 1; t->day = tm.tm_mday; t->dow = tm.tm_wday;
    t->hour = tm.tm_hour; t->min = tm.tm_min; t->sec = tm.tm_sec;
}
void host_sleep_ms(uint32_t ms)
{
    uint64_t end = host_ns() + (uint64_t)ms * 1000000ULL;
    for (;;) {  /* the interval timer's signal cuts nanosleep short, so loop */
        uint64_t now = host_ns();
        if (now >= end) return;
        struct timespec ts = { (time_t)((end - now) / 1000000000ULL), (long)((end - now) % 1000000000ULL) };
        nanosleep(&ts, NULL);
    }
}
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd_ = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd_ < 0 && rw) { fd_ = open(path, O_RDONLY | O_CLOEXEC); *ro = 1; }   /* the caller says so */
    if (fd_ < 0) return 0;
    /* What Windows' share mode does there (base.h): readers share, a
     * writer is alone. A file system without flock (ENOLCK, EOPNOTSUPP)
     * opens unlocked as before. */
    if (flock(fd_, (rw && !*ro ? LOCK_EX : LOCK_SH) | LOCK_NB) < 0 && errno == EWOULDBLOCK) {
        close(fd_);
        *ro = HOST_OPEN_BUSY;
        return 0;
    }
    *f = fd_;
    return 1;
}
uint64_t host_size(HostFile f)
{
    struct stat st;
    if (fstat(f, &st) < 0) return 0;
    return (uint64_t)st.st_size;
}
int host_path_exists(const char *path) { struct stat st; return stat(path, &st) == 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t k = pread(f, p, n, (off_t)off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        p += k; off += (uint64_t)k; n -= (uint32_t)k;
    }
    return 1;
}
/* host_io_error(): the kind of the last failure on this thread (the device
 * lock serialises disk writes today, but the UEFI store and the snapshot
 * writer may run elsewhere) */
static __thread int host_ioerr;
static int host_ioerr_set(int e)
{
    host_ioerr = (e == ENOSPC || e == EDQUOT || e == EFBIG) ? HOST_IO_FULL : HOST_IO_OTHER;
    return 0;
}
int host_io_error(void) { int e = host_ioerr; host_ioerr = HOST_IO_OK; return e; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    const uint8_t *p = buf;
    while (n) {
        ssize_t k = pwrite(f, p, n, (off_t)off);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) return host_ioerr_set(errno);
        if (k == 0) return host_ioerr_set(ENOSPC);
        p += k; off += (uint64_t)k; n -= (uint32_t)k;
    }
    return 1;
}
uint64_t host_free_space(const char *path0, char *vol, size_t voln)
{
    struct statvfs sv;
    char path[4096];
    struct stat st0;
    /* a file not made yet (a snapshot): its folder */
    snprintf(path, sizeof path, "%s", path0);
    if (stat(path, &st0) != 0) {
        char *sl = strrchr(path, '/');
        if (!sl) snprintf(path, sizeof path, ".");
        else if (sl == path) path[1] = 0;
        else *sl = 0;
    }
    if (vol && voln) {
        /* the mount point: the highest folder above path on the same device */
        char cur[4096], up[4096];
        struct stat st, su;
        snprintf(vol, voln, "the drive holding %s", path0);
        if (realpath(path, cur) && stat(cur, &st) == 0) {
            for (int i = 0; i < 256 && strcmp(cur, "/"); i++) {
                snprintf(up, sizeof up, "%s", cur);
                char *sl = strrchr(up, '/');
                if (!sl) break;
                if (sl == up) sl[1] = 0; else *sl = 0;
                if (stat(up, &su) != 0 || su.st_dev != st.st_dev) break;
                snprintf(cur, sizeof cur, "%s", up);
            }
            snprintf(vol, voln, "%s", cur);
        }
    }
    if (statvfs(path, &sv) != 0) return UINT64_MAX;
    return (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
}
int host_punch(HostFile f, uint64_t off, uint64_t n)
{
    if (!n) return 1;
    if (fallocate(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)n) == 0) return 1;
    return host_ioerr_set(errno);
}
uint64_t host_alloc_size(HostFile f)
{
    struct stat st;
    return fstat(f, &st) == 0 ? (uint64_t)st.st_blocks * 512u : 0;
}
int host_truncate(HostFile f, uint64_t size) { return ftruncate(f, (off_t)size) == 0 ? 1 : host_ioerr_set(errno); }
int host_flush(HostFile f) { return fdatasync(f) == 0 ? 1 : host_ioerr_set(errno); }

void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *e;
    while ((e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && !fn(ctx, e->d_name)) break;
    closedir(dp);
    return 1;
}
int host_save_file(const char *path, const void *p, uint32_t n)
{
    char tmp[4096];
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp) return 0;
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (f < 0) return host_ioerr_set(errno);
    int ok = host_pwrite(f, 0, p, n) && (fsync(f) == 0 || host_ioerr_set(errno));
    if (close(f) != 0) ok = host_ioerr_set(errno);
    if (ok && rename(tmp, path) == 0) return 1;
    if (ok) host_ioerr_set(errno);
    unlink(tmp);
    return 0;
}

/* ------------------------------------------- host sockets (-net user) */
int host_net_init(void) { return 1; }
static int sock_nb(int s)
{
    if (s < 0) return -1;
    int fl = fcntl(s, F_GETFL);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0) { close(s); return -1; }
    return s;
}
static struct sockaddr_in sin_of(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    return a;
}
intptr_t host_tcp_connect(uint32_t ip, uint16_t port)
{
    int s = sock_nb(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)), one = 1;
    if (s < 0) return -1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct sockaddr_in a = sin_of(ip, port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(s); return -1; }
    return s;
}
intptr_t host_udp_open(void) { return sock_nb(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)); }
int host_sock_send(intptr_t s, const void *p, int n)
{
    ssize_t k = send((int)s, p, (size_t)n, MSG_NOSIGNAL);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
}
int host_sock_recv(intptr_t s, void *p, int n)
{
    ssize_t k = recv((int)s, p, (size_t)n, 0);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : -2;
}
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in a = sin_of(ip, port);
    return (int)sendto((int)s, p, (size_t)n, MSG_NOSIGNAL, (struct sockaddr *)&a, sizeof a);
}
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    ssize_t k = recvfrom((int)s, p, (size_t)n, 0, (struct sockaddr *)&a, &al);
    if (k < 0 || a.sin_family != AF_INET) return -1;
    *ip = ntohl(a.sin_addr.s_addr); *port = ntohs(a.sin_port);
    return (int)k;
}
/* Ping through a Linux "ping socket" (SOCK_DGRAM, IPPROTO_ICMP): no root
 * needed where net.ipv4.ping_group_range includes this user (the default on
 * most distributions). The kernel puts its own identifier in the request;
 * replies are matched by address and sequence to get the guest's back. */
#define PING_MAX 32
static int ping_fd = -1, ping_tried;
static struct { int used; uint32_t dst; uint8_t id[2], seq[2]; uint64_t t; } ping_out[PING_MAX];
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n)
{
    if (!ping_tried) {
        ping_tried = 1;
        ping_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMP);
    }
    if (ping_fd < 0) return -1;
    uint64_t now = host_ns();
    int at = 0;
    for (int i = 0; i < PING_MAX; i++) {
        if (!ping_out[i].used || now - ping_out[i].t > 10000000000ULL) { at = i; break; }
        if (ping_out[i].t < ping_out[at].t) at = i;   /* all busy: reuse the oldest */
    }
    ping_out[at].used = 1; ping_out[at].dst = ip; ping_out[at].t = now;
    memcpy(ping_out[at].id, icmp + 4, 2); memcpy(ping_out[at].seq, icmp + 6, 2);
    struct sockaddr_in a = sin_of(ip, 0);
    sendto(ping_fd, icmp, (size_t)n, MSG_NOSIGNAL, (struct sockaddr *)&a, sizeof a);
    return 0;
}
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max)
{
    if (ping_fd < 0) return -1;
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        ssize_t k = recvfrom(ping_fd, icmp, (size_t)max, 0, (struct sockaddr *)&a, &al);
        if (k < 0) return -1;
        if (k < 8 || icmp[0] != 0) continue;   /* echo replies only */
        uint32_t from = ntohl(a.sin_addr.s_addr);
        for (int i = 0; i < PING_MAX; i++)
            if (ping_out[i].used && ping_out[i].dst == from && !memcmp(ping_out[i].seq, icmp + 6, 2)) {
                memcpy(icmp + 4, ping_out[i].id, 2);
                ping_out[i].used = 0;
                *ip = from;
                return (int)k;
            }
    }
}
int host_ping_busy(void)
{
    uint64_t now = host_ns();
    for (int i = 0; i < PING_MAX; i++)
        if (ping_out[i].used && now - ping_out[i].t < 10000000000ULL) return 1;
    return 0;
}
void host_sock_shutdown(intptr_t s) { shutdown((int)s, SHUT_WR); }
void host_sock_close(intptr_t s) { close((int)s); }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    static struct pollfd *p;   /* grows to the most sockets asked about; the device lock serialises callers */
    static int cap;
    if (n > cap) {
        struct pollfd *q = (struct pollfd *)realloc(p, (size_t)n * sizeof *q);
        if (!q) { memset(got, 0, (size_t)n); return 0; }
        p = q; cap = n;
    }
    for (int i = 0; i < n; i++) {
        p[i].fd = (int)s[i]; p[i].revents = 0;
        p[i].events = (short)(((want[i] & 1) ? POLLIN : 0) | ((want[i] & 2) ? POLLOUT : 0));
    }
    int r = poll(p, (nfds_t)n, 0);
    for (int i = 0; i < n; i++) {
        short e = r > 0 ? p[i].revents : 0;
        got[i] = (uint8_t)(((e & (POLLIN | POLLHUP)) ? 1 : 0) | ((e & POLLOUT) ? 2 : 0) | ((e & (POLLERR | POLLNVAL)) ? 4 : 0));
    }
    return r;
}
/* The first IPv4 name server in /etc/resolv.conf (often 127.0.0.53, systemd's stub: fine). */
uint32_t host_dns_server(void)
{
    FILE *f = fopen("/etc/resolv.conf", "r");
    char line[256];
    uint32_t ip = 0;
    while (f && !ip && fgets(line, sizeof line, f)) {
        char addr[64];
        struct in_addr a;
        if (sscanf(line, " nameserver %63s", addr) == 1 && inet_pton(AF_INET, addr, &a) == 1) ip = ntohl(a.s_addr);
    }
    if (f) fclose(f);
    return ip;
}

/* listening ports (-control, -serial tcp:/pipe:): sockets, threads, randomness;
 * the NAT's sender thread and its event: src/host/host_posix.c.
 * Shared folders (-share), the host file system one checked name at a
 * time: src/host/host_fs_posix.c. */

/* -------------------------------------------------------------------- KVM */
static int kvm_fd = -1, vm_fd = -1, vcpu_fd = -1;
static struct kvm_run *volatile run;
static size_t run_size;
static struct kvm_regs  k_regs;    /* as of the last regs_get() */
static struct kvm_sregs k_sregs;
static int flags_stale;            /* regs_set() ran since the last exit: run->if_flag can't be trusted */

/* Every ioctl except KVM_RUN goes through this: the 5 ms interval timer's
 * signal can interrupt slow ones (KVM_CREATE_VM in particular, about 3% of
 * the time), and for these that just means "try again". */
static int kioctl(int f, unsigned long req, void *arg)
{
    int rc;
    do rc = ioctl(f, req, arg); while (rc < 0 && errno == EINTR);
    return rc;
}

/* KCHECK: setting the VM up (vm_create(), a CPU's start); a failure ends
 * vslop. KRUN: while it runs; a failure is a crash (crash() above). */
#define KCHECK(x, what) do { if ((x) < 0) die("%s: %s", what, strerror(errno)); } while (0)
#define KRUN(x, what) do { if ((x) < 0) crash("%s: %s", what, strerror(errno)); } while (0)

/* The host's CPUID, so CPU-detection code sees a real CPU, minus what this
 * machine lacks: KVM's paravirtual interfaces (WHP has none, and a guest
 * should take the same paths on both hosts, e.g. time the CPU with the PIT),
 * x2APIC and the TSC-deadline timer (WHP's xAPIC mode has neither), and
 * without g_apic the local APIC itself. Plus each CPU's APIC id and a
 * topology of g_ncpu cores in one package, one thread per core. VT-x /
 * AMD-V only with -nested, and then only if this host's KVM offers them to
 * its guests (kvm_intel or kvm_amd loaded with nested=1: the default for
 * kvm_intel since Linux 4.20, for kvm_amd much longer). */
static int g_nested;
static void cpuid_set(int fd, int id)
{
    static struct { struct kvm_cpuid2 h; struct kvm_cpuid_entry2 e[256]; } cp;
    memset(&cp, 0, sizeof cp);
    cp.h.nent = 256;
    if (kioctl(kvm_fd, KVM_GET_SUPPORTED_CPUID, &cp) != 0) return;
    uint32_t n = 0;
    int vmx = 0, svm = 0;
    for (uint32_t i = 0; i < cp.h.nent; i++) {
        struct kvm_cpuid_entry2 e = cp.e[i];
        if ((e.function & 0xFFFFFF00u) == 0x40000000u) continue;
        switch (e.function) {
        case 1:
            if (!g_apic) e.edx &= ~(1u << 9);
            e.ecx &= ~((1u << 21) | (1u << 24));
            break;
        case 0x80000001u:
            if (!g_apic) e.edx &= ~(1u << 9);
            break;
        }
        uint32_t r[4] = { e.eax, e.ebx, e.ecx, e.edx };
        cpuid_topology(e.function, e.index, (uint32_t)id, g_ncpu, r);   /* one package, -smp cores */
        cpuid_nested_filter(e.function, r, g_nested);
        e.eax = r[0]; e.ebx = r[1]; e.ecx = r[2]; e.edx = r[3];
        if (e.function == 1) vmx |= cpuid_has_virt(1, r);
        if (e.function == 0x80000001u) svm |= cpuid_has_virt(0x80000001u, r);
        cp.e[n++] = e;
    }
    if (g_nested && id == 0)
        fprintf(stderr, vmx || svm ? "vslop: nested virtualization: on (the guest sees %s)\n"
                : "vslop: -nested: this host's KVM offers no VMX/SVM to guests%s; see\n"
                  "  /sys/module/kvm_intel/parameters/nested or kvm_amd's (needs Y or 1)\n",
                vmx ? "VMX" : svm ? "SVM" : "");
    cp.h.nent = n;
    KCHECK(kioctl(fd, KVM_SET_CPUID2, &cp), "KVM_SET_CPUID2");
}

/* ------------------------------------------------- the other CPUs (SMP)
 * CPU 0 runs on the main thread (BIOS, PIC, timer, terminal). Each other CPU
 * has a thread that only runs the guest and hands port and memory accesses
 * to the devices under the lock. KVM's local APIC keeps it waiting for the
 * guest's INIT/startup IPIs, as on real hardware. */
typedef struct { int fd; struct kvm_run *run; pthread_t th; volatile atom_t stop; } ApCpu;
static ApCpu aps[64];
static void kvm_debug_exit(int fd, int cpu, const struct kvm_run *k);   /* GDB stub, below */
static __thread struct kvm_run *volatile my_run;   /* this thread's vCPU, for the signal handler */

/* Take the lock, unless told to stop while waiting (vm_destroy holds it). */
static int ap_lock(ApCpu *a)
{
    for (;;) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += 10000000;
        if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
        if (pthread_mutex_timedlock(&g_mtx, &t) == 0) return 1;
        if (a->stop) return 0;
    }
}
static void *ap_main(void *arg)
{
    ApCpu *a = arg;
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGALRM);
    pthread_sigmask(SIG_BLOCK, &ss, NULL);   /* the PIT timer is CPU 0's business */
    my_run = a->run;
    while (!a->stop && !g_quit) {
        ctl_ap_point((int)(a - aps), &a->stop);   /* control port: paused */
        if (a->stop || g_quit) break;
        int rc = ioctl(a->fd, KVM_RUN, 0);
        struct kvm_run *k = a->run;
        k->immediate_exit = 0;
        if (rc < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            crash("KVM_RUN (CPU %d): %s", (int)(a - aps), strerror(errno));
            continue;   /* parks at ctl_ap_point() */
        }
        if (k->exit_reason == KVM_EXIT_INTR || k->exit_reason == KVM_EXIT_IRQ_WINDOW_OPEN) continue;
        /* SECURITY.md SEC-009: a triple fault resets a real PC; exiting the
         * whole process over it is a guest-triggerable denial of service.
         * CPU 0's loop already resets on g_reset; this thread just needs to
         * stop touching its own (about to be destroyed) vCPU, same as it
         * already does for a->stop/g_quit. */
        if (k->exit_reason == KVM_EXIT_SHUTDOWN) { ATOM_XCHG(&g_reset, 1); break; }
        if (!ap_lock(a)) break;
        if (vm_crash_test()) {   /* VSLOP_DEBUG=crashtest */
            crash("Unhandled KVM exit reason %u on CPU %d (simulated: VSLOP_DEBUG=crashtest)", k->exit_reason, (int)(a - aps));
            UNLOCK();
            continue;
        }
        switch (k->exit_reason) {
        case KVM_EXIT_IO: {
            uint8_t *data = (uint8_t *)k + k->io.data_offset;
            int sz = k->io.size;
            /* x86 port I/O is 1, 2 or 4 bytes; anything else would overrun
             * v below (second review NEW-1: defensive, see handle_io) */
            if (sz != 1 && sz != 2 && sz != 4) break;
            for (uint32_t i = 0; i < k->io.count; i++, data += sz) {
                uint32_t v = 0;
                if (k->io.direction == KVM_EXIT_IO_OUT) { memcpy(&v, data, (size_t)sz); bus_out(k->io.port, sz, v); }
                else { v = bus_in(k->io.port, sz); memcpy(data, &v, (size_t)sz); }
            }
            break; }
        case KVM_EXIT_MMIO: {
            int n = (int)k->mmio.len;
            uint64_t v = 0;
            if (k->mmio.is_write) { memcpy(&v, k->mmio.data, (size_t)n); mmio_write(k->mmio.phys_addr, n, v); }
            else { v = mmio_read(k->mmio.phys_addr, n); memcpy(k->mmio.data, &v, (size_t)n); }
            break; }
        case KVM_EXIT_IOAPIC_EOI: ioapic_eoi(k->eoi.vector); break;
        case KVM_EXIT_DEBUG: kvm_debug_exit(a->fd, (int)(a - aps), k); break;
        case KVM_EXIT_FAIL_ENTRY:
            crash("KVM entry failed on CPU %d, hardware reason 0x%llX", (int)(a - aps),
                  (unsigned long long)k->fail_entry.hardware_entry_failure_reason);
            break;
        case KVM_EXIT_INTERNAL_ERROR: crash("KVM internal error on CPU %d, suberror %u", (int)(a - aps), k->internal.suberror); break;
        default: crash("Unhandled KVM exit reason %u on CPU %d", k->exit_reason, (int)(a - aps));
        }
        UNLOCK();
    }
    return NULL;
}
static void ap_start(int i)
{
    ApCpu *a = &aps[i];
    a->fd = kioctl(vm_fd, KVM_CREATE_VCPU, (void *)(uintptr_t)i);
    KCHECK(a->fd, "KVM_CREATE_VCPU");
    a->run = mmap(NULL, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, 0);
    if (a->run == MAP_FAILED) die("mmap kvm_run: %s", strerror(errno));
    cpuid_set(a->fd, i);
    a->stop = 0;
    if (pthread_create(&a->th, NULL, ap_main, a)) die("cannot start the thread for CPU %d", i);
}
static void ap_stop(int i)
{
    ApCpu *a = &aps[i];
    a->stop = 1;
    pthread_kill(a->th, SIGUSR1);   /* out of KVM_RUN */
    pthread_join(a->th, NULL);
    munmap(a->run, run_size);
    close(a->fd);
}

/* A device's MSI (PCI message-signalled interrupt), edge-triggered. */
void hv_msi(uint64_t addr, uint32_t data)
{
    if (!g_apic) return;
    struct kvm_msi m;
    memset(&m, 0, sizeof m);
    m.address_lo = (uint32_t)addr; m.address_hi = (uint32_t)(addr >> 32); m.data = data;
    /* The guest chooses the address and data: a refused one is dropped and
     * only the first few are shown (a log line per MSI would let a guest
     * fill the host's disk through stderr). */
    static int shown;
    if (kioctl(vm_fd, KVM_SIGNAL_MSI, &m) < 0 && shown++ < 8)
        fprintf(stderr, "vslop: KVM_SIGNAL_MSI (address 0x%llX data 0x%X): %s - dropped\n",
                (unsigned long long)addr, (unsigned)data, strerror(errno));
}

/* I/O APIC input n is KVM GSI n, routed as an MSI to the in-kernel local
 * APIC. KVM needs the routes (not just the message) to know which vectors
 * are level-triggered and must report their EOI (KVM_EXIT_IOAPIC_EOI). */
static int g_noapic;
static struct { uint64_t addr; uint32_t data; int set; } msi_route[IOAPIC_PINS];
void hv_msi_pin(int pin, uint64_t addr, uint32_t data)
{
    if (!msi_route[pin].set || msi_route[pin].addr != addr || msi_route[pin].data != data) {
        msi_route[pin].addr = addr; msi_route[pin].data = data; msi_route[pin].set = 1;
        static struct { struct kvm_irq_routing h; struct kvm_irq_routing_entry e[IOAPIC_PINS]; } rt;
        memset(&rt, 0, sizeof rt);
        for (int i = 0; i < IOAPIC_PINS; i++) {
            if (!msi_route[i].set) continue;
            struct kvm_irq_routing_entry *e = &rt.e[rt.h.nr++];
            e->gsi = (uint32_t)i;
            e->type = KVM_IRQ_ROUTING_MSI;
            e->u.msi.address_lo = (uint32_t)msi_route[i].addr;
            e->u.msi.address_hi = (uint32_t)(msi_route[i].addr >> 32);
            e->u.msi.data = msi_route[i].data;
        }
        /* the routes come from the guest's I/O APIC entries: a refusal
         * drops this interrupt instead of ending vslop (SEC-009) */
        static int shown;
        if (kioctl(vm_fd, KVM_SET_GSI_ROUTING, &rt) < 0) {
            if (shown++ < 8)
                fprintf(stderr, "vslop: KVM_SET_GSI_ROUTING (pin %d, address 0x%llX data 0x%X): %s - dropped\n",
                        pin, (unsigned long long)addr, (unsigned)data, strerror(errno));
            msi_route[pin].set = 0;
            return;
        }
    }
    struct kvm_irq_level l = { .irq = (uint32_t)pin, .level = 1 };
    KRUN(kioctl(vm_fd, KVM_IRQ_LINE, &l), "KVM_IRQ_LINE");
    l.level = 0;
    kioctl(vm_fd, KVM_IRQ_LINE, &l);
}

/* hv_map_ram(): device memory as RAM slots 8-11, kept here so that
 * vm_create() can put them back in a fresh VM. */
static struct { void *host; uint64_t gpa, size; } hv_maps[4];
static int hv_map_apply(int id, uint64_t size)
{
    struct kvm_userspace_memory_region m = {
        .slot = (uint32_t)(8 + id), .guest_phys_addr = hv_maps[id].gpa, .memory_size = size,
        .userspace_addr = (uint64_t)(uintptr_t)hv_maps[id].host };
    if (kioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &m) == 0) return 1;
    fprintf(stderr, "vslop: cannot map device memory at 0x%llX: %s\n", (unsigned long long)m.guest_phys_addr, strerror(errno));
    return 0;
}
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size)
{
    if (vm_fd >= 0 && hv_maps[id].size) hv_map_apply(id, 0);   /* remove the old place */
    hv_maps[id].host = host; hv_maps[id].gpa = gpa; hv_maps[id].size = size;
    if (vm_fd < 0 || !size) return 1;
    if (hv_map_apply(id, size)) return 1;
    hv_maps[id].size = 0;
    return 0;
}
void *host_ram_alloc(uint64_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) die("cannot allocate %llu MB of device memory", (unsigned long long)(size >> 20));
    return p;
}

void vm_create(void)
{
    vm_fd = kioctl(kvm_fd, KVM_CREATE_VM, NULL);
    KCHECK(vm_fd, "KVM_CREATE_VM");
    /* Local APIC in the kernel, I/O APIC and PIC in vslop ("split irqchip"):
     * the same division of work as WHP's local APIC emulation. */
    g_apic = 0;
    if (!g_noapic && kioctl(vm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_SPLIT_IRQCHIP) > 0) {
        struct kvm_enable_cap cap = { .cap = KVM_CAP_SPLIT_IRQCHIP, .args = { IOAPIC_PINS } };
        if (kioctl(vm_fd, KVM_ENABLE_CAP, &cap) == 0) g_apic = 1;
    }
    if (!g_apic && g_ncpu > 1) {
        fprintf(stderr, "vslop: more than one CPU needs the APIC; running with one\n");
        g_ncpu = 1;
    }
    memset(msi_route, 0, sizeof msi_route);
    /* Intel needs three pages for a real-mode TSS and one for an identity map,
     * somewhere the guest doesn't use: just under 4 GB, above the largest -m.
     * AMD ignores or rejects these; either is fine. */
    uint64_t idmap = 0xFFFBC000ULL;
    kioctl(vm_fd, KVM_SET_IDENTITY_MAP_ADDR, &idmap);
    kioctl(vm_fd, KVM_SET_TSS_ADDR, (void *)0xFFFBD000UL);

    struct kvm_userspace_memory_region reg = {
        .slot = 0, .guest_phys_addr = 0, .memory_size = ram_size, .userspace_addr = (uint64_t)(uintptr_t)ram };   /* guest-ram-setup */
    KCHECK(kioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &reg), "KVM_SET_USER_MEMORY_REGION");
    if (ram_high) {   /* the rest of RAM, from 4 GB up */
        struct kvm_userspace_memory_region hi = {
            .slot = 1, .guest_phys_addr = RAM_HIGH_BASE, .memory_size = ram_high,
            .userspace_addr = (uint64_t)(uintptr_t)(ram + ram_size) };   /* guest-ram-setup */
        KCHECK(kioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &hi), "KVM_SET_USER_MEMORY_REGION (above 4 GB)");
    }
    if (fw_size) {    /* firmware just below 4 GB; its flash part (-bios-vars) is a device */
        struct kvm_userspace_memory_region fw = {
            .slot = 2, .guest_phys_addr = FW_BASE + fw_flash_len, .memory_size = fw_size - fw_flash_len,
            .userspace_addr = (uint64_t)(uintptr_t)(fw_mem + fw_flash_len) };
        KCHECK(kioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &fw), "KVM_SET_USER_MEMORY_REGION (firmware)");
    }
    for (int i = 0; i < 4; i++)   /* device memory (hv_map_ram) */
        if (hv_maps[i].size && !hv_map_apply(i, hv_maps[i].size)) hv_maps[i].size = 0;

    vcpu_fd = kioctl(vm_fd, KVM_CREATE_VCPU, NULL);
    KCHECK(vcpu_fd, "KVM_CREATE_VCPU");
    int sz = kioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, NULL);
    KCHECK(sz, "KVM_GET_VCPU_MMAP_SIZE");
    run_size = (size_t)sz;
    struct kvm_run *r = mmap(NULL, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fd, 0);
    if (r == MAP_FAILED) die("mmap kvm_run: %s", strerror(errno));
    run = r;

    cpuid_set(vcpu_fd, 0);
    /* KVM derives CPUID's "has a local APIC" bit from the APIC base MSR's
     * enable bit rather than from what KVM_SET_CPUID2 was given, so turn
     * that off too. */
    if (!g_apic) {
        KCHECK(kioctl(vcpu_fd, KVM_GET_SREGS, &k_sregs), "KVM_GET_SREGS");
        k_sregs.apic_base &= ~(1ULL << 11);
        KCHECK(kioctl(vcpu_fd, KVM_SET_SREGS, &k_sregs), "KVM_SET_SREGS");
    }
    flags_stale = 1;
    gdb_vm_created();   /* new CPUs: no debug set-up yet */
    for (int i = 1; i < g_ncpu; i++) ap_start(i);
}
void vm_destroy(void)
{
    if (vcpu_fd < 0) return;
    for (int i = 1; i < g_ncpu; i++) ap_stop(i);
    struct kvm_run *r = run;
    run = NULL;
    munmap(r, run_size);
    close(vcpu_fd); close(vm_fd);
    vcpu_fd = vm_fd = -1;
}

static void seg_out(SegReg *d, const struct kvm_segment *s) { d->Selector = s->selector; d->Base = s->base; }
static int seg_in(struct kvm_segment *d, const SegReg *s)
{
    if (d->selector == s->Selector && d->base == s->Base) return 0;
    d->selector = s->Selector; d->base = s->Base;
    return 1;
}
void regs_get(struct Regs *r)
{
    KRUN(kioctl(vcpu_fd, KVM_GET_REGS, &k_regs), "KVM_GET_REGS");
    KRUN(kioctl(vcpu_fd, KVM_GET_SREGS, &k_sregs), "KVM_GET_SREGS");
    r->rax = k_regs.rax; r->rcx = k_regs.rcx; r->rdx = k_regs.rdx; r->rbx = k_regs.rbx;
    r->rsp = k_regs.rsp; r->rbp = k_regs.rbp; r->rsi = k_regs.rsi; r->rdi = k_regs.rdi;
    r->rip = k_regs.rip; r->rfl = k_regs.rflags;
    seg_out(&r->es, &k_sregs.es); seg_out(&r->cs, &k_sregs.cs);
    seg_out(&r->ss, &k_sregs.ss); seg_out(&r->ds, &k_sregs.ds);
}
void regs_set(const struct Regs *r)
{
    k_regs.rax = r->rax; k_regs.rcx = r->rcx; k_regs.rdx = r->rdx; k_regs.rbx = r->rbx;
    k_regs.rsp = r->rsp; k_regs.rbp = r->rbp; k_regs.rsi = r->rsi; k_regs.rdi = r->rdi;
    k_regs.rip = r->rip; k_regs.rflags = r->rfl | 2;
    KRUN(kioctl(vcpu_fd, KVM_SET_REGS, &k_regs), "KVM_SET_REGS");
    int ch = seg_in(&k_sregs.es, &r->es);
    ch |= seg_in(&k_sregs.cs, &r->cs);
    ch |= seg_in(&k_sregs.ss, &r->ss);
    ch |= seg_in(&k_sregs.ds, &r->ds);
    if (ch) KRUN(kioctl(vcpu_fd, KVM_SET_SREGS, &k_sregs), "KVM_SET_SREGS");
    flags_stale = 1;
}

/* With no in-kernel interrupt controller, KVM reports after every exit whether
 * an external interrupt could be taken right now, and KVM_INTERRUPT queues one
 * vector for the next entry. */
int hv_intr_ready(void)
{
    return !flags_stale && run->ready_for_interrupt_injection && run->if_flag;
}
void hv_intr_inject(uint8_t vec)
{
    struct kvm_interrupt irq = { .irq = vec };
    KRUN(kioctl(vcpu_fd, KVM_INTERRUPT, &irq), "KVM_INTERRUPT");
    flags_stale = 1;  /* one per entry */
}
void hv_intr_window(void) { run->request_interrupt_window = 1; }

/* ------------------------------------------- control port (control.h) */
static pthread_t main_th;   /* CPU 0's thread */
int ctl_plat_regs(CtlRegs *r)
{
    struct kvm_regs g;
    struct kvm_sregs sr;
    if (vcpu_fd < 0 || kioctl(vcpu_fd, KVM_GET_REGS, &g) < 0 || kioctl(vcpu_fd, KVM_GET_SREGS, &sr) < 0) return 0;
    const uint64_t q[16] = { g.rax, g.rcx, g.rdx, g.rbx, g.rsp, g.rbp, g.rsi, g.rdi,
                             g.r8, g.r9, g.r10, g.r11, g.r12, g.r13, g.r14, g.r15 };
    memcpy(r->gpr, q, sizeof q);
    r->rip = g.rip; r->rflags = g.rflags;
    r->cr0 = sr.cr0; r->cr2 = sr.cr2; r->cr3 = sr.cr3; r->cr4 = sr.cr4; r->efer = sr.efer;
    const struct kvm_segment *sg[6] = { &sr.cs, &sr.ss, &sr.ds, &sr.es, &sr.fs, &sr.gs };
    for (int i = 0; i < 6; i++) { r->sel[i] = sg[i]->selector; r->base[i] = sg[i]->base; }
    return 1;
}
/* guest virtual address -> bytes, through CPU 0's page tables; zeros where unmapped */
static void ctl_read_virt(uint64_t lin, uint8_t *b, unsigned n)
{
    memset(b, 0, n);
    for (unsigned i = 0; i < n; i++) {
        struct kvm_translation t;
        memset(&t, 0, sizeof t);
        t.linear_address = lin + i;
        if (kioctl(vcpu_fd, KVM_TRANSLATE, &t) < 0 || !t.valid) return;
        gpa_read(t.physical_address, b + i, 1);
    }
}
void ctl_plat_stat(CtlOut *o)
{
    CtlRegs r;
    if (!ctl_plat_regs(&r)) { co_printf(o, "cpu 0: cannot read its registers\n"); return; }
    struct kvm_mp_state mp;
    memset(&mp, 0, sizeof mp);
    kioctl(vcpu_fd, KVM_GET_MP_STATE, &mp);
    uint8_t code[12];
    ctl_read_virt(r.base[0] + r.rip, code, sizeof code);
    co_printf(o, "cpu 0: rip %04X:%llX if=%d halted %d | code", r.sel[0], (unsigned long long)r.rip,
              (int)((r.rflags >> 9) & 1), mp.mp_state == KVM_MP_STATE_HALTED);
    for (unsigned i = 0; i < sizeof code; i++) co_printf(o, " %02X", code[i]);
    co_printf(o, "\n      rax %llX rcx %llX rdx %llX rsp %llX cr0 %llX cr3 %llX\n",
              (unsigned long long)r.gpr[0], (unsigned long long)r.gpr[1], (unsigned long long)r.gpr[2],
              (unsigned long long)r.gpr[4], (unsigned long long)r.cr0, (unsigned long long)r.cr3);
}
void ctl_plat_kick(int all)
{
    LOCK();   /* the CPU threads exist as long as the VM, and machine_reset() holds the lock while it replaces them */
    if (vcpu_fd >= 0) {
        pthread_kill(main_th, SIGALRM);   /* on_alarm(): out of KVM_RUN, or straight out of the next one */
        if (all) for (int i = 1; i < g_ncpu; i++) pthread_kill(aps[i].th, SIGUSR1);
    }
    UNLOCK();
}

/* ------------------------------------------------- GDB stub (gdbstub.h)
 * Called on the CPU's own thread (vCPU ioctls belong there). */
static int gdb_fd(int cpu) { return cpu == 0 ? vcpu_fd : cpu > 0 && cpu < g_ncpu ? aps[cpu].fd : -1; }
int gdb_plat_get(int cpu, GdbRegs *r)
{
    int fd = gdb_fd(cpu);
    struct kvm_regs g;
    struct kvm_sregs sr;
    if (fd < 0 || kioctl(fd, KVM_GET_REGS, &g) < 0 || kioctl(fd, KVM_GET_SREGS, &sr) < 0) return 0;
    const uint64_t q[16] = { g.rax, g.rcx, g.rdx, g.rbx, g.rsp, g.rbp, g.rsi, g.rdi,
                             g.r8, g.r9, g.r10, g.r11, g.r12, g.r13, g.r14, g.r15 };
    memcpy(r->gpr, q, sizeof q);
    r->rip = g.rip; r->rflags = g.rflags;
    r->cr0 = sr.cr0; r->cr2 = sr.cr2; r->cr3 = sr.cr3; r->cr4 = sr.cr4; r->cr8 = sr.cr8; r->efer = sr.efer;
    const struct kvm_segment *sg[6] = { &sr.cs, &sr.ss, &sr.ds, &sr.es, &sr.fs, &sr.gs };
    for (int i = 0; i < 6; i++) { r->sel[i] = sg[i]->selector; r->base[i] = sg[i]->base; }
    r->bits = (sr.efer & 0x400) && sr.cs.l ? 64 : sr.cs.db ? 32 : 16;
    struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
    memset(&m, 0, sizeof m);
    m.h.nmsrs = 1; m.e.index = 0xC0000102u;   /* KERNEL_GS_BASE */
    if (kioctl(fd, KVM_GET_MSRS, &m) == 1) r->k_gs_base = m.e.data;
    return 1;
}
int gdb_plat_set(int cpu, const GdbRegs *r)
{
    int fd = gdb_fd(cpu);
    struct kvm_regs g;
    if (fd < 0 || kioctl(fd, KVM_GET_REGS, &g) < 0) return 0;
    g.rax = r->gpr[0]; g.rcx = r->gpr[1]; g.rdx = r->gpr[2]; g.rbx = r->gpr[3];
    g.rsp = r->gpr[4]; g.rbp = r->gpr[5]; g.rsi = r->gpr[6]; g.rdi = r->gpr[7];
    g.r8 = r->gpr[8]; g.r9 = r->gpr[9]; g.r10 = r->gpr[10]; g.r11 = r->gpr[11];
    g.r12 = r->gpr[12]; g.r13 = r->gpr[13]; g.r14 = r->gpr[14]; g.r15 = r->gpr[15];
    g.rip = r->rip; g.rflags = r->rflags | 2;
    if (kioctl(fd, KVM_SET_REGS, &g) < 0) return 0;
    if (cpu == 0) flags_stale = 1;
    return 1;
}

/* struct CpuState's SegState.attrib <-> struct kvm_segment's separate
 * type/s/dpl/present/avl/l/db/g bitfields (src/core/vslop_snap.c: the standard
 * hardware "access rights" encoding, bits 3:0 type, 4 S, 6:5 DPL, 7
 * present, 12 AVL, 13 L, 14 D/B, 15 G). unusable mirrors !present, the
 * usual convention for a null or not-present segment. */
static uint16_t kvm_seg_attrib(const struct kvm_segment *s)
{
    return (uint16_t)((s->type & 0xF) | (s->s ? 1u << 4 : 0) | ((s->dpl & 3u) << 5) |
                       (s->present ? 1u << 7 : 0) | (s->avl ? 1u << 12 : 0) | (s->l ? 1u << 13 : 0) |
                       (s->db ? 1u << 14 : 0) | (s->g ? 1u << 15 : 0));
}
static void kvm_seg_from(struct kvm_segment *s, uint16_t sel, uint16_t attrib, uint32_t limit, uint64_t base)
{
    memset(s, 0, sizeof *s);
    s->selector = sel; s->base = base; s->limit = limit;
    s->type = attrib & 0xF; s->s = (uint8_t)((attrib >> 4) & 1); s->dpl = (uint8_t)((attrib >> 5) & 3);
    s->present = (uint8_t)((attrib >> 7) & 1); s->avl = (uint8_t)((attrib >> 12) & 1);
    s->l = (uint8_t)((attrib >> 13) & 1); s->db = (uint8_t)((attrib >> 14) & 1); s->g = (uint8_t)((attrib >> 15) & 1);
    s->unusable = s->present ? 0 : 1;
}
/* Full per-vCPU state for snapshots (src/core/vslop_snap.c). Any CPU, via
 * gdb_fd() for the fd the way gdb_plat_get()/set() just above do (not the
 * cached CPU-0-only k_regs/k_sregs regs_get()/regs_set() use). */
int cpu_state_get(int cpu, struct CpuState *s)
{
    int fd = gdb_fd(cpu);
    struct kvm_regs g;
    struct kvm_sregs sr;
    struct kvm_debugregs dr;
    struct kvm_mp_state mp;
    if (fd < 0 || kioctl(fd, KVM_GET_REGS, &g) < 0 || kioctl(fd, KVM_GET_SREGS, &sr) < 0 ||
        kioctl(fd, KVM_GET_DEBUGREGS, &dr) < 0 || kioctl(fd, KVM_GET_MP_STATE, &mp) < 0)
        return 0;
    const uint64_t q[16] = { g.rax, g.rcx, g.rdx, g.rbx, g.rsp, g.rbp, g.rsi, g.rdi,
                             g.r8, g.r9, g.r10, g.r11, g.r12, g.r13, g.r14, g.r15 };
    memcpy(s->gpr, q, sizeof q);
    s->rip = g.rip; s->rflags = g.rflags;
    s->cr0 = sr.cr0; s->cr2 = sr.cr2; s->cr3 = sr.cr3; s->cr4 = sr.cr4; s->cr8 = sr.cr8; s->efer = sr.efer;
    const struct kvm_segment *sg[6] = { &sr.cs, &sr.ss, &sr.ds, &sr.es, &sr.fs, &sr.gs };
    for (int i = 0; i < 6; i++) {
        s->seg[i].selector = sg[i]->selector; s->seg[i].limit = sg[i]->limit;
        s->seg[i].base = sg[i]->base; s->seg[i].attrib = kvm_seg_attrib(sg[i]);
    }
    s->ldtr.selector = sr.ldt.selector; s->ldtr.limit = sr.ldt.limit;
    s->ldtr.base = sr.ldt.base; s->ldtr.attrib = kvm_seg_attrib(&sr.ldt);
    s->tr.selector = sr.tr.selector; s->tr.limit = sr.tr.limit;
    s->tr.base = sr.tr.base; s->tr.attrib = kvm_seg_attrib(&sr.tr);
    s->gdtr_base = sr.gdt.base; s->gdtr_limit = (uint16_t)sr.gdt.limit;
    s->idtr_base = sr.idt.base; s->idtr_limit = (uint16_t)sr.idt.limit;
    for (int i = 0; i < 4; i++) s->dr[i] = dr.db[i];
    s->dr6 = dr.dr6; s->dr7 = dr.dr7;
    s->halted = mp.mp_state == KVM_MP_STATE_HALTED;
    /* the rest (src/core/vslop_snap.c, third increment) */
    s->plat = SNAP_PLAT_KVM;
    s->nmsr = 0;
    for (int i = 0; i < SNAP_NMSRS; i++) {
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1; m.e.index = SNAP_MSRS[i];
        if (kioctl(fd, KVM_GET_MSRS, &m) == 1) snap_msr_add(s, m.e.index, m.e.data);
    }
    struct kvm_xsave *x = (struct kvm_xsave *)malloc(sizeof *x);
    if (!x) return 0;
    if (kioctl(fd, KVM_GET_XSAVE, x) < 0) { free(x); return 0; }
    memcpy(s->xsave, x->region, sizeof x->region);
    s->xsave_n = (uint32_t)sizeof x->region;
    free(x);
    struct kvm_xcrs xc;
    memset(&xc, 0, sizeof xc);
    if (kioctl(fd, KVM_GET_XCRS, &xc) == 0)
        for (uint32_t i = 0; i < xc.nr_xcrs && i < KVM_MAX_XCRS; i++) if (xc.xcrs[i].xcr == 0) s->xcr0 = xc.xcrs[i].value;
    s->lapic_n = 0;
    if (g_apic) {
        struct kvm_lapic_state la;
        if (kioctl(fd, KVM_GET_LAPIC, &la) < 0) return 0;
        memcpy(s->lapic, la.regs, sizeof la.regs);
        s->lapic_n = (uint32_t)sizeof la.regs;
    }
    struct kvm_vcpu_events ev;
    memset(&ev, 0, sizeof ev);
    if (kioctl(fd, KVM_GET_VCPU_EVENTS, &ev) < 0) return 0;
    s->ev_n = 0;   /* field by field, never the raw struct: see struct CpuState */
    snap_ev_put(s, mp.mp_state);
    snap_ev_put(s, ev.exception.injected); snap_ev_put(s, ev.exception.nr); snap_ev_put(s, ev.exception.has_error_code);
    snap_ev_put(s, ev.exception.pending); snap_ev_put(s, ev.exception.error_code);
    snap_ev_put(s, ev.interrupt.injected); snap_ev_put(s, ev.interrupt.nr); snap_ev_put(s, ev.interrupt.soft);
    snap_ev_put(s, ev.interrupt.shadow);
    snap_ev_put(s, ev.nmi.injected); snap_ev_put(s, ev.nmi.pending); snap_ev_put(s, ev.nmi.masked);
    snap_ev_put(s, ev.sipi_vector);
    snap_ev_put(s, ev.smi.smm); snap_ev_put(s, ev.smi.pending); snap_ev_put(s, ev.smi.smm_inside_nmi);
    snap_ev_put(s, ev.smi.latched_init);
    return 1;
}
int cpu_state_set(int cpu, const struct CpuState *s)
{
    int fd = gdb_fd(cpu);
    if (fd < 0) return 0;
    /* A test-stub state (plat 0) carries registers only; anything else must
     * be this platform's own encoding (snap_apply_ex() already refused a
     * WHP snapshot; this is the last line). Order as QEMU's: registers,
     * system registers with APIC_BASE, XSAVE + XCR0, the local APIC, then
     * MSRs (TSC first), events, run state, debug registers. */
    if (s->plat != SNAP_PLAT_NONE && s->plat != SNAP_PLAT_KVM) return 0;
    struct kvm_regs g;
    memset(&g, 0, sizeof g);
    g.rax = s->gpr[0]; g.rcx = s->gpr[1]; g.rdx = s->gpr[2]; g.rbx = s->gpr[3];
    g.rsp = s->gpr[4]; g.rbp = s->gpr[5]; g.rsi = s->gpr[6]; g.rdi = s->gpr[7];
    g.r8 = s->gpr[8]; g.r9 = s->gpr[9]; g.r10 = s->gpr[10]; g.r11 = s->gpr[11];
    g.r12 = s->gpr[12]; g.r13 = s->gpr[13]; g.r14 = s->gpr[14]; g.r15 = s->gpr[15];
    g.rip = s->rip; g.rflags = s->rflags | 2;
    if (kioctl(fd, KVM_SET_REGS, &g) < 0) return 0;
    struct kvm_sregs sr;
    if (kioctl(fd, KVM_GET_SREGS, &sr) < 0) return 0;
    sr.cr0 = s->cr0; sr.cr2 = s->cr2; sr.cr3 = s->cr3; sr.cr4 = s->cr4; sr.cr8 = s->cr8; sr.efer = s->efer;
    struct kvm_segment *sg[6] = { &sr.cs, &sr.ss, &sr.ds, &sr.es, &sr.fs, &sr.gs };
    for (int i = 0; i < 6; i++) kvm_seg_from(sg[i], s->seg[i].selector, s->seg[i].attrib, s->seg[i].limit, s->seg[i].base);
    kvm_seg_from(&sr.ldt, s->ldtr.selector, s->ldtr.attrib, s->ldtr.limit, s->ldtr.base);
    kvm_seg_from(&sr.tr, s->tr.selector, s->tr.attrib, s->tr.limit, s->tr.base);
    sr.gdt.base = s->gdtr_base; sr.gdt.limit = s->gdtr_limit;
    sr.idt.base = s->idtr_base; sr.idt.limit = s->idtr_limit;
    uint64_t abase;
    if (snap_msr_find(s, 0x1B, &abase)) sr.apic_base = abase;
    memset(sr.interrupt_bitmap, 0, sizeof sr.interrupt_bitmap);   /* events below say what is pending */
    if (kioctl(fd, KVM_SET_SREGS, &sr) < 0) return 0;
    if (s->plat == SNAP_PLAT_KVM) {
        if (s->xsave_n) {
            struct kvm_xsave *x = (struct kvm_xsave *)calloc(1, sizeof *x);
            if (!x || s->xsave_n > sizeof x->region) { free(x); return 0; }
            memcpy(x->region, s->xsave, s->xsave_n);
            int bad = kioctl(fd, KVM_SET_XSAVE, x) < 0;
            free(x);
            if (bad) return 0;
        }
        if (s->xcr0) {
            struct kvm_xcrs xc;
            memset(&xc, 0, sizeof xc);
            xc.nr_xcrs = 1; xc.xcrs[0].xcr = 0; xc.xcrs[0].value = s->xcr0;
            if (kioctl(fd, KVM_SET_XCRS, &xc) < 0) return 0;
        }
        if (s->lapic_n) {
            struct kvm_lapic_state la;
            if (!g_apic || s->lapic_n != sizeof la.regs) return 0;
            memcpy(la.regs, s->lapic, sizeof la.regs);
            if (kioctl(fd, KVM_SET_LAPIC, &la) < 0) return 0;
        }
        for (uint32_t i = 0; i < s->nmsr && i < SNAP_MSR_MAX; i++) {
            if (s->msr_idx[i] == 0x1B) continue;   /* with the system registers above */
            struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
            memset(&m, 0, sizeof m);
            m.h.nmsrs = 1; m.e.index = s->msr_idx[i]; m.e.data = s->msr_val[i];
            if (kioctl(fd, KVM_SET_MSRS, &m) != 1)
                fprintf(stderr, "vslop: snapshot: CPU %d: KVM refused MSR %08x\n", cpu, s->msr_idx[i]);
        }
        uint32_t at = 0;
        uint64_t v[18];
        for (int i = 0; i < 18; i++) v[i] = snap_ev_get(s, &at);
        if (at > s->ev_n) return 0;   /* short */
        struct kvm_vcpu_events ev;
        memset(&ev, 0, sizeof ev);
        ev.exception.injected = (uint8_t)v[1]; ev.exception.nr = (uint8_t)v[2]; ev.exception.has_error_code = (uint8_t)v[3];
        ev.exception.pending = (uint8_t)v[4]; ev.exception.error_code = (uint32_t)v[5];
        ev.interrupt.injected = (uint8_t)v[6]; ev.interrupt.nr = (uint8_t)v[7]; ev.interrupt.soft = (uint8_t)v[8];
        ev.interrupt.shadow = (uint8_t)v[9];
        ev.nmi.injected = (uint8_t)v[10]; ev.nmi.pending = (uint8_t)v[11]; ev.nmi.masked = (uint8_t)v[12];
        ev.sipi_vector = (uint32_t)v[13];
        ev.smi.smm = (uint8_t)v[14]; ev.smi.pending = (uint8_t)v[15]; ev.smi.smm_inside_nmi = (uint8_t)v[16];
        ev.smi.latched_init = (uint8_t)v[17];
        ev.flags = KVM_VCPUEVENT_VALID_NMI_PENDING | KVM_VCPUEVENT_VALID_SIPI_VECTOR | KVM_VCPUEVENT_VALID_SHADOW |
                   KVM_VCPUEVENT_VALID_SMM;
        if (kioctl(fd, KVM_SET_VCPU_EVENTS, &ev) < 0) return 0;
        struct kvm_mp_state mp = { .mp_state = (uint32_t)v[0] };
        if (kioctl(fd, KVM_SET_MP_STATE, &mp) < 0) return 0;
    }
    struct kvm_debugregs dr;
    memset(&dr, 0, sizeof dr);
    for (int i = 0; i < 4; i++) dr.db[i] = s->dr[i];
    dr.dr6 = s->dr6; dr.dr7 = s->dr7;
    kioctl(fd, KVM_SET_DEBUGREGS, &dr);
    if (s->plat != SNAP_PLAT_KVM) {   /* registers only: halted or not */
        struct kvm_mp_state mp = { .mp_state = s->halted ? KVM_MP_STATE_HALTED : KVM_MP_STATE_RUNNABLE };
        kioctl(fd, KVM_SET_MP_STATE, &mp);
    }
    if (cpu == 0) flags_stale = 1;
    return 1;
}
/* KVM_SET_GUEST_DEBUG: KVM sets TF for a step and loads our debug
 * registers itself, and gives #BP/#DB to us as KVM_EXIT_DEBUG. */
void gdb_plat_debug(int cpu, const GdbDebug *d)
{
    int fd = gdb_fd(cpu);
    if (fd < 0) return;
    struct kvm_guest_debug g;
    memset(&g, 0, sizeof g);
    if (d->sw || d->step || d->dr7) {
        g.control = KVM_GUESTDBG_ENABLE | (d->sw ? KVM_GUESTDBG_USE_SW_BP : 0) |
                    (d->step ? KVM_GUESTDBG_SINGLESTEP : 0) | (d->dr7 ? KVM_GUESTDBG_USE_HW_BP : 0);
        for (int i = 0; i < 4; i++) g.arch.debugreg[i] = d->dr[i];
        g.arch.debugreg[7] = d->dr7;
    }
    static int told;
    if (kioctl(fd, KVM_SET_GUEST_DEBUG, &g) < 0 && !told++)
        fprintf(stderr, "vslop: gdb: KVM_SET_GUEST_DEBUG failed: %s\n", strerror(errno));
    /* A step of a CPU that sits halted (its HLT already done, RIP past it)
     * would wait for its next interrupt, maybe for ever in an idle guest:
     * wake it, as an interrupt would, so the step runs now. */
    struct kvm_mp_state mp;
    if (d->step && kioctl(fd, KVM_GET_MP_STATE, &mp) == 0 && mp.mp_state == KVM_MP_STATE_HALTED) {
        mp.mp_state = KVM_MP_STATE_RUNNABLE;
        kioctl(fd, KVM_SET_MP_STATE, &mp);
    }
}
/* No partition-wide exception bitmap on KVM: KVM_SET_GUEST_DEBUG above is
 * entirely per-vcpu, so there is nothing here for this to do (the WHP
 * build needs it - see gdbstub.h's declaration). */
void gdb_plat_intercepts(int bp, int db) { (void)bp; (void)db; }
int gdb_plat_caps(void)
{
    static int caps = -1;
    if (caps < 0) caps = kvm_fd >= 0 && kioctl(kvm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_SET_GUEST_DEBUG) > 0 ? 7 : 0;
    return caps;
}
/* KVM_EXIT_DEBUG on CPU `cpu`, lock held. Not the debugger's: give the
 * exception back to the guest, as QEMU does (KVM re-delivers an injected
 * #BP as the software exception it was, RIP past the INT3). */
static void kvm_debug_exit(int fd, int cpu, const struct kvm_run *k)
{
    int at;
    uint32_t ex = k->debug.arch.exception;
    if (gdb_exit(cpu, (int)ex, k->debug.arch.dr6, &at)) return;
    if (ex != 1 && ex != 3) return;
    struct kvm_vcpu_events ev;
    memset(&ev, 0, sizeof ev);
    if (kioctl(fd, KVM_GET_VCPU_EVENTS, &ev) < 0) return;
    ev.exception.injected = 1;
    ev.exception.nr = (uint8_t)ex;
    ev.exception.has_error_code = 0;
    ev.exception.pending = 0;
    if (ex == 1) {
        struct kvm_debugregs dr;
        if (kioctl(fd, KVM_GET_DEBUGREGS, &dr) == 0) { dr.dr6 = k->debug.arch.dr6; kioctl(fd, KVM_SET_DEBUGREGS, &dr); }
    }
    kioctl(fd, KVM_SET_VCPU_EVENTS, &ev);
}

void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{
    KRUN(kioctl(vcpu_fd, KVM_GET_SREGS, &k_sregs), "KVM_GET_SREGS");
    struct kvm_segment s = { .base = 0, .limit = 0xFFFFFFFFu, .selector = 0x10, .type = 0xB,
                             .present = 1, .dpl = 0, .db = 1, .s = 1, .l = 0, .g = 1 };
    k_sregs.cs = s;
    s.selector = 0x18; s.type = 3;
    k_sregs.ds = k_sregs.es = k_sregs.ss = k_sregs.fs = k_sregs.gs = s;
    k_sregs.gdt.base = gdt_base; k_sregs.gdt.limit = gdt_limit;
    k_sregs.idt.base = 0; k_sregs.idt.limit = 0;
    k_sregs.cr0 = 0x11;  /* PE + ET */
    k_sregs.cr3 = 0; k_sregs.cr4 = 0; k_sregs.efer = 0;
    KRUN(kioctl(vcpu_fd, KVM_SET_SREGS, &k_sregs), "KVM_SET_SREGS");
    memset(&k_regs, 0, sizeof k_regs);
    k_regs.rip = eip; k_regs.rsi = esi; k_regs.rflags = 2;
    KRUN(kioctl(vcpu_fd, KVM_SET_REGS, &k_regs), "KVM_SET_REGS");
    flags_stale = 1;
}

static void handle_io(void)
{
    struct kvm_run *k = run;
    uint8_t *data = (uint8_t *)k + k->io.data_offset;
    int sz = k->io.size, out = k->io.direction == KVM_EXIT_IO_OUT;
    uint16_t port = k->io.port;

    if (port == 0xE0 && out && sz == 1 && k->io.count == 1) {
        Regs r;
        regs_get(&r);
        if (vm_crashed) return;   /* KVM would not give the registers: nothing to run the BIOS call on */
        if (r.cs.Base == 0xF0000 && r.rip >= 0x100 && r.rip < 0x900) {
            /* Built-in BIOS service. Where RIP points at this exit depends on
             * the KVM version and path: current kernels' fast-PIO path leaves
             * it AT the 2-byte OUT and skips it on the next KVM_RUN only if
             * RIP hasn't moved; the instruction-emulator path has already
             * advanced it to the IRET. Stubs are 8 bytes apart and both
             * candidates fall inside the same stub, so round down to find the
             * vector, then always write an explicit RIP: past the OUT, or
             * wherever the handler redirected to. */
            int vec = (int)(((uint32_t)r.rip - 0x100) / 8);
            r.rip = 0x100 + (uint64_t)vec * 8 + 2;
            bios_trap(&r, vec);
            regs_set(&r);
            return;
        }
    }
    /* KVM does the register and memory side of IN/OUT and REP INS/OUTS itself;
     * all it wants is the data for each of io.count transfers. Port I/O on
     * x86 is 1, 2 or 4 bytes (IN/OUT ignore REX.W); refuse any other size
     * rather than trust it, since v is 4 bytes (second review NEW-1). */
    if (sz != 1 && sz != 2 && sz != 4) return;
    for (uint32_t i = 0; i < k->io.count; i++, data += sz) {
        if (out) {
            uint32_t v = 0;
            memcpy(&v, data, (size_t)sz);
            bus_out(port, sz, v);
        } else {
            uint32_t v = bus_in(port, sz);
            memcpy(data, &v, (size_t)sz);
        }
    }
}

static void on_alarm(int sig)
{
    (void)sig;
    struct kvm_run *r = my_run ? my_run : run;
    if (r) r->immediate_exit = 1;  /* makes a KVM_RUN we are about to enter return at once, too */
}

/* The loop must get control exactly when the PIT's next interrupt is due,
 * and otherwise be left alone: a kernel measures
 * the CPU's clock rate by polling the PIT in a tight loop and rejects the
 * result if any one poll took much longer than the rest, which a fixed 1 ms
 * signal causes. So: one-shot timer, re-armed for the PIT deadline or 10 ms
 * of housekeeping, whichever is sooner - and housekeeping waits (60 ms, longer
 * than one such measurement) while the guest is polling port 61h. */
/* With the local APIC in the kernel, KVM handles HLT itself and the timer
 * signal is what brings control back here. A guest halted with interrupts
 * off can never wake: report it, as the KVM_EXIT_HLT case does without APIC. */
static int dead_halt_apic(void)
{
    struct kvm_mp_state mp;
    if (kioctl(vcpu_fd, KVM_GET_MP_STATE, &mp) < 0 || mp.mp_state != KVM_MP_STATE_HALTED) return 0;
    struct kvm_regs r;
    if (kioctl(vcpu_fd, KVM_GET_REGS, &r) < 0) return 0;
    return !(r.rflags & 0x200);
}

static timer_t wake_timer;
static uint64_t wake_at;

static void wake_arm(void)
{
    uint64_t now = host_ns(), pit = timer_next_at(), at = wake_at;
    if (at <= now) at = now + (now - port61_read_at < 1000000ULL ? 60000000ULL : net_active() ? 1000000ULL : 10000000ULL);
    if (pit && pit < at) at = pit > now ? pit : now + 1;
    if (at == wake_at) return;
    wake_at = at;
    struct itimerspec its = { { 0, 0 }, { (time_t)(at / 1000000000ULL), (long)(at % 1000000000ULL) } };
    timer_settime(wake_timer, TIMER_ABSTIME, &its, NULL);
}

/* -------------------------------------------------------- screen -> text */
static const uint16_t CP437_LO[32] = { 0x20,0x263A,0x263B,0x2665,0x2666,0x2663,0x2660,0x2022,0x25D8,0x25CB,
    0x25D9,0x2642,0x2640,0x266A,0x266B,0x263C,0x25BA,0x25C4,0x2195,0x203C,0xB6,0xA7,0x25AC,0x21A8,
    0x2191,0x2193,0x2192,0x2190,0x221F,0x2194,0x25B2,0x25BC };
static const uint16_t CP437_HI[128] = {
    0xC7,0xFC,0xE9,0xE2,0xE4,0xE0,0xE5,0xE7,0xEA,0xEB,0xE8,0xEF,0xEE,0xEC,0xC4,0xC5,
    0xC9,0xE6,0xC6,0xF4,0xF6,0xF2,0xFB,0xF9,0xFF,0xD6,0xDC,0xA2,0xA3,0xA5,0x20A7,0x192,
    0xE1,0xED,0xF3,0xFA,0xF1,0xD1,0xAA,0xBA,0xBF,0x2310,0xAC,0xBD,0xBC,0xA1,0xAB,0xBB,
    0x2591,0x2592,0x2593,0x2502,0x2524,0x2561,0x2562,0x2556,0x2555,0x2563,0x2551,0x2557,0x255D,0x255C,0x255B,0x2510,
    0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x255E,0x255F,0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x2567,
    0x2568,0x2564,0x2565,0x2559,0x2558,0x2552,0x2553,0x256B,0x256A,0x2518,0x250C,0x2588,0x2584,0x258C,0x2590,0x2580,
    0x3B1,0xDF,0x393,0x3C0,0x3A3,0x3C3,0xB5,0x3C4,0x3A6,0x398,0x3A9,0x3B4,0x221E,0x3C6,0x3B5,0x2229,
    0x2261,0xB1,0x2265,0x2264,0x2320,0x2321,0xF7,0x2248,0xB0,0x2219,0xB7,0x221A,0x207F,0xB2,0x25A0,0xA0 };

static char *utf8_put(char *o, uint8_t ch)
{
    uint32_t u = ch < 0x20 ? CP437_LO[ch] : ch == 0x7F ? 0x2302 : ch < 0x80 ? ch : CP437_HI[ch - 0x80];
    if (u < 0x80) *o++ = (char)u;
    else if (u < 0x800) { *o++ = (char)(0xC0 | (u >> 6)); *o++ = (char)(0x80 | (u & 0x3F)); }
    else { *o++ = (char)(0xE0 | (u >> 12)); *o++ = (char)(0x80 | ((u >> 6) & 0x3F)); *o++ = (char)(0x80 | (u & 0x3F)); }
    return o;
}

/* Live view: redraw only the cells that changed since the last call. */
static void term_draw(void)
{
    static uint16_t shown[2000];
    static int first = 1, shown_mode = 3;
    static char out[2000 * 40 + 256];
    static const uint8_t ansi[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };  /* IBM colour order -> ANSI */
    char *o = out;
    if (vga_mode != shown_mode) {
        shown_mode = vga_mode; first = 1;
        o += sprintf(o, "\x1b[0m\x1b[2J");
        if (vga_mode == 0x13) o += sprintf(o, "\x1b[12;12H[ guest is in graphics mode 13h - not shown in a terminal ]");
    }
    if (vga_mode == 0x13) {
        if (o != out && write(STDOUT_FILENO, out, (size_t)(o - out)) < 0) { }
        return;
    }
    int last_at = -1, cur = -1;
    for (int i = 0; i < 2000; i++) {
        uint16_t cell = disp_cell(i);
        if (!first && cell == shown[i]) continue;
        shown[i] = cell;
        if (cur != i) o += sprintf(o, "\x1b[%d;%dH", i / 80 + 1, i % 80 + 1);
        int at = cell >> 8;
        if (at != last_at) {
            o += sprintf(o, "\x1b[0;38;5;%d;48;5;%dm", ansi[at & 7] + ((at & 8) ? 8 : 0), ansi[(at >> 4) & 7]);
            last_at = at;
        }
        o = utf8_put(o, (uint8_t)cell);
        cur = (i % 80 == 79) ? -1 : i + 1;
    }
    first = 0;
    static int shown_row = -1, shown_col = -1;
    int row, col;
    disp_cursor(&row, &col);
    if (o != out || row != shown_row || col != shown_col) {
        shown_row = row; shown_col = col;
        if (row > 24) row = 24;
        if (col > 79) col = 79;
        o += sprintf(o, "\x1b[0m\x1b[%d;%dH", row + 1, col + 1);
        if (write(STDOUT_FILENO, out, (size_t)(o - out)) < 0) { }
    }
}

static void screen_row(int row, char *buf /* 81 bytes */)
{
    int end = -1;
    for (int col = 0; col < 80; col++) {
        uint8_t ch = (uint8_t)disp_cell(row * 80 + col);
        buf[col] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : ' ';
        if (buf[col] != ' ') end = col;
    }
    buf[end + 1] = 0;
}
static int screen_has(const char *s)
{
    char line[81];
    for (int row = 0; row < 25; row++) { screen_row(row, line); if (strstr(line, s)) return 1; }
    return 0;
}
static uint32_t screen_hash(void)
{
    uint32_t h = 2166136261u;
    for (int i = 0; i < 2000; i++) h = (h ^ disp_cell(i)) * 16777619u;
    return (h ^ rd16(0x450)) * 16777619u;
}

/* ------------------------------------------------------- keys -> BIOS codes
 * US layout: index = scan code, value = the character that key produces
 * (\1 marks scan codes with no character, so they never match). */
/* Decode terminal input into BIOS key words (scan code << 8 | ASCII). */
static void term_keys(void)
{
    uint8_t b[64];
    ssize_t n = read(STDIN_FILENO, b, sizeof b);
    for (ssize_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        if (c == 0x1D) { ATOM_XCHG(&g_quit, 1); return; }  /* Ctrl-] */
        if (c != 0x1B || i + 1 >= n) { kbd_push(key_from_char(c)); continue; }
        uint8_t d = b[++i];
        if (d != '[' && d != 'O') {  /* Alt+key: scan code only */
            kbd_push((uint16_t)(key_from_char(d) & 0xFF00));
            continue;
        }
        int num = 0;
        uint8_t fin = 0;
        while (++i < n) {
            if (b[i] >= '0' && b[i] <= '9') num = num * 10 + (b[i] - '0');
            else if (b[i] == ';') { /* modifier follows; keep the key number */ while (i + 1 < n && b[i + 1] >= '0' && b[i + 1] <= '9') i++; }
            else { fin = b[i]; break; }
        }
        uint16_t key = 0;
        switch (fin) {
        case 'A': key = 0x4800; break;  case 'B': key = 0x5000; break;
        case 'C': key = 0x4D00; break;  case 'D': key = 0x4B00; break;
        case 'H': key = 0x4700; break;  case 'F': key = 0x4F00; break;
        case 'P': key = 0x3B00; break;  case 'Q': key = 0x3C00; break;
        case 'R': key = 0x3D00; break;  case 'S': key = 0x3E00; break;
        case '~':
            switch (num) {
            case 1: case 7: key = 0x4700; break;  case 2: key = 0x5200; break;
            case 3: key = 0x5300; break;          case 4: case 8: key = 0x4F00; break;
            case 5: key = 0x4900; break;          case 6: key = 0x5100; break;
            case 11: key = 0x3B00; break; case 12: key = 0x3C00; break; case 13: key = 0x3D00; break;
            case 14: key = 0x3E00; break; case 15: key = 0x3F00; break; case 17: key = 0x4000; break;
            case 18: key = 0x4100; break; case 19: key = 0x4200; break; case 20: key = 0x4300; break;
            case 21: key = 0x4400; break; case 23: key = 0x8500; break; case 24: key = 0x8600; break;
            }
            break;
        }
        if (key) kbd_push(key);
    }
}

/* ------------------------------------------------------------ batch script */
static const char *g_keys = "";
static size_t g_keys_len, g_key_pos;
static const char *g_expect;
static const char *g_waitfor;   /* type nothing until this text has appeared */
static const char *g_failon;    /* stop at once, as a failure, when this text appears ('|' separates alternatives) */
static int g_failed;
/* Does any '|'-separated alternative of `alts` satisfy has()? */
static int has_any(const char *alts, int (*has)(const char *))
{
    char one[128];
    for (const char *p = alts; *p;) {
        size_t n = strcspn(p, "|");
        if (n && n < sizeof one) { memcpy(one, p, n); one[n] = 0; if (has(one)) return 1; }
        p += n + (p[n] == '|');
    }
    return 0;
}
static int serial_has(const char *t);
static double g_timeout = 20.0;
static int g_hold;   /* -control with no batch option: run until stopped, not until the screen is quiet */
static uint64_t g_settle_ns = 300000000ULL;
static int g_dead_halt, g_timed_out;

static char *unescape(const char *s, size_t *len)
{
    char *out = malloc(strlen(s) + 1), *o = out;
    if (!out) die("out of memory");
    for (const char *p = s; *p; p++) {
        if (*p != '\\' || !p[1]) { *o++ = *p; continue; }
        p++;
        switch (*p) {
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'e': *o++ = 0x1B; break;
        case 'x':
            if (p[1] && p[2]) { *o++ = (char)strtol((char[]){ p[1], p[2], 0 }, NULL, 16); p += 2; }
            break;
        /* script commands, kept as a 0 byte + letter (+ text up to ';'):
         * \U keys to the USB keyboard from here on, \S back to the usual
         * place, \pX,Y,B[,W]; a USB tablet event (-usb) */
        case 'U': case 'S': *o++ = 0; *o++ = *p; break;
        case 'p':
            *o++ = 0; *o++ = 'p';
            while (p[1] && p[1] != ';') *o++ = *++p;
            if (p[1]) *o++ = *++p;
            break;
        default: *o++ = *p; break;
        }
    }
    *o = 0;
    *len = (size_t)(o - out);
    return out;
}

/* keys typed but not yet taken by the guest's keyboard controller */
static int kbd_pending(void) { return kq_r != kq_w; }

/* Script commands (see unescape()) at the current position: carry them out.
 * Returns 1 if one was done. */
static int g_keys_usb;   /* \U: scripted keys go to the USB keyboard */
static int script_command(void)
{
    if (g_key_pos + 1 >= g_keys_len || g_keys[g_key_pos]) return 0;
    char c = g_keys[g_key_pos + 1];
    g_key_pos += 2;
    if (c == 'U') g_keys_usb = 1;
    else if (c == 'S') g_keys_usb = 0;
    else if (c == 'p') {
        int x = 0, y = 0, b = 0, w = 0;
        sscanf(g_keys + g_key_pos, "%d,%d,%d,%d", &x, &y, &b, &w);
        while (g_key_pos < g_keys_len && g_keys[g_key_pos++] != ';') { }
        if (input_tablet_present()) input_tablet_event(x, y, b, w);
    }
    return 1;
}

/* ------------------------------------------------------------- host poll
 * Runs between VM exits: BIOS timer tick, input, display, batch end test. */
static uint64_t t_start, t_slow, t_change;
static uint32_t last_hash;
static int wait_quiet = 1;  /* next scripted key waits for the screen to settle */

/* Serial console mode (-kernel): guest serial output goes to stdout and is
 * kept for -expect; the terminal's keys, or the -keys script, go in. */
static char serial_log[1 << 20];
static size_t serial_log_n;
static uint64_t t_serial_out;

static void serial_tx(uint8_t c)
{
    static int esc;   /* inside an escape sequence: 1 after ESC, 2 inside ESC [ ... */
    static TermFilter tf;   /* what the guest may send to this terminal (SEC-010) */
    uint8_t ob[TF_SEQ_MAX + 2];
    size_t on = term_filter(&tf, c, ob);
    if (on && write(STDOUT_FILENO, ob, on) < 0) { /* nowhere better to report it */ }
    /* The log that -expect/-waitfor/-failon search leaves out terminal
     * escape sequences (colours, cursor moves), as a reader sees the text. */
    if (c == 0x1B) esc = 1;
    else if (esc == 1) esc = c == '[' ? 2 : 0;
    else if (esc == 2) { if (c >= 0x40 && c <= 0x7E) esc = 0; }
    else if (serial_log_n < sizeof serial_log - 1) serial_log[serial_log_n++] = c ? (char)c : ' ';
    t_serial_out = host_ns();
}
static int serial_has(const char *t) { return strstr(serial_log, t) != NULL; }
static void serial_poll(uint64_t now)
{
    if (g_interactive) {
        uint8_t b[64];
        ssize_t n = read(STDIN_FILENO, b, sizeof b);
        for (ssize_t i = 0; i < n; i++) {
            if (b[i] == 0x1D) { ATOM_XCHG(&g_quit, 1); return; }  /* Ctrl-] */
            if (!stcp.on) com1_push(b[i]);   /* -serial tcp: COM1 is the socket's */
        }
        return;
    }
    if (g_hold) return;
    if (t_serial_out > t_change) t_change = t_serial_out;
    int quiet = now - t_change >= g_settle_ns;
    if (g_failon && has_any(g_failon, serial_has)) { g_failed = 1; ATOM_XCHG(&g_quit, 1); }
    if (g_waitfor && strstr(serial_log, g_waitfor)) g_waitfor = NULL;
    if (g_waitfor) quiet = 0;
    if (g_key_pos < g_keys_len && (!wait_quiet || quiet) && script_command()) {
        t_change = now;
    } else if (g_key_pos < g_keys_len) {
        if (!com1_rx_ready() && !(g_keys_usb && input_kbd_pending()) && (!wait_quiet || quiet)) {
            uint8_t c = (uint8_t)g_keys[g_key_pos++];
            if (g_keys_usb) input_kbd_keyword(key_from_char(c));
            else com1_push(c);
            wait_quiet = (c == '\r' || c == '\n');
            t_change = now;
        }
    } else if (quiet && (!g_expect || strstr(serial_log, g_expect))) {
        ATOM_XCHG(&g_quit, 1);
    }
    if ((double)(now - t_start) / 1e9 >= g_timeout) { g_timed_out = 1; ATOM_XCHG(&g_quit, 1); }
}

static void host_poll(void)
{
    uint64_t now = host_ns();
#ifdef HAVE_SDL2
    if (g_sdl) sdl_poll(now);   /* the window: its events and frames */
#endif
    if (g_serial) {
        if (now >= t_slow) { t_slow = now + 10000000ULL; serial_poll(now); }
        return;
    }
    if (now < t_slow) return;
    t_slow = now + 10000000ULL;
    mouse_flush();
    if (g_interactive) { term_keys(); term_draw(); return; }
    if (g_hold) return;

    uint32_t h = screen_hash();
    if (h != last_hash) { last_hash = h; t_change = now; }
    int quiet = now - t_change >= g_settle_ns;
    int buf_empty = rd16(0x41A) == rd16(0x41C) && !kbd_pending();
    if (g_failon && has_any(g_failon, screen_has)) { g_failed = 1; ATOM_XCHG(&g_quit, 1); }
    if (g_waitfor && screen_has(g_waitfor)) g_waitfor = NULL;
    if (g_waitfor) quiet = 0;
    if (g_key_pos < g_keys_len && (!wait_quiet || quiet) && script_command()) {
        t_change = now;
    } else if (g_key_pos < g_keys_len) {
        if (buf_empty && !(g_keys_usb && input_kbd_pending()) && (!wait_quiet || quiet)) {
            uint8_t c = (uint8_t)g_keys[g_key_pos++];
            if (g_keys_usb) input_kbd_keyword(key_from_char(c));
            else kbd_push(key_from_char(c));
            wait_quiet = (c == '\r' || c == '\n');  /* let a command run before typing on */
            t_change = now;
        }
    } else if (buf_empty && quiet && (!g_expect || screen_has(g_expect))) {
        ATOM_XCHG(&g_quit, 1);
    }
    if ((double)(now - t_start) / 1e9 >= g_timeout) { g_timed_out = 1; ATOM_XCHG(&g_quit, 1); }
}

/* ------------------------------------------------------------------ main */
/* -guest-tools without FILE: vslop-tools.iso in vslop's own folder. */
static const char *guest_tools_default(void)
{
    static char p[4096 + 32];
    ssize_t n = readlink("/proc/self/exe", p, 4096);
    if (n <= 0 || n >= 4096) return "vslop-tools.iso";
    p[n] = 0;
    char *s = strrchr(p, '/');
    strcpy(s ? s + 1 : p, "vslop-tools.iso");
    return p;
}

static void usage(void)
{
    puts("vslop " VSLOP_VERSION " - vslop's machine on Linux/KVM, in a terminal\n\n"
         "  vslop [-m MB] [-hda disk.img] [-fda floppy.img] [-cdrom disc.iso] [-boot cda]\n"
         "            [-keys STRING] [-expect STRING] [-timeout SEC] [-settle MS] [-batch] [-trace]\n"
         "  vslop -kernel bzImage [-initrd FILE] [-append \"CMDLINE\"] [-m MB]\n"
         "  vslop -config vm.cfg [more options]\n"
         "  vslop -version\n"
         "  vslop -create disk.img SIZE_MB\n"
         "  vslop -compact IMAGE      give an image's unused space back to the host (VM stopped)\n\n"
         "  -config F options from file F, one per line (\"m = 4096\", \"usb\"; see README.md);\n"
         "            options after it on the command line win\n"
         "  -kernel   start a Linux kernel directly; the terminal becomes its serial\n"
         "            console (default command line: console=ttyS0; default RAM 256 MB)\n"
         "  -boot     boot order letters: a=floppy c=hard disk d=cdrom (default cda)\n"
         "  Interactive in a terminal (Ctrl-] quits) unless a batch option is given:\n"
         "  -keys     keys to type once the screen is quiet; \\r \\n \\t \\e \\xHH escapes\n"
         "  -expect   text that must be on the final screen (exit 0 if found, 1 if not)\n"
         "  -waitfor  type no keys, and do not stop, until this text has appeared\n"
         "  -failon   stop at once and exit 1 when this text appears (a crash message, say);\n"
         "            'a|b' means either\n"
         "  -timeout  give up after SEC seconds (default 20)\n"
         "  -settle   how long the screen must be unchanged to count as quiet (default 300)\n"
         "  -batch    batch mode with no keys: run until quiet or timeout, print the screen\n"
         "  -screenshot F  when the run ends, save the screen (text, mode 13h or the\n"
         "            framebuffer) to F: PNG if F ends in .png, else PPM\n"
         "  -display sdl|term|none  show the screen in a window (SDL2; the default with\n"
         "            a graphical desktop and no batch option) or in this terminal (none: the same)\n"
         "            Window: F11 reset, F12 release mouse, Ctrl+Shift+V types the clipboard\n"
         "  -close C  the window's close button: ask (default: the first press is the guest's\n"
         "            power button, a second turns the VM off), shutdown (the power button\n"
         "            only) or poweroff (at once)\n"
         "  -trace    log every BIOS call the guest makes to stderr (implies -nofast)\n"
         "  -nofast   answer every BIOS call in the host (slower; for comparison)\n"
         "  -iotrace  log every port access to stderr\n"
         "  -noapic   no local or I/O APIC: interrupts through the PIC only\n"
         "  -smp N    N virtual CPUs (default 1; needs the APIC)\n"
         "  -nested   nested virtualization (experimental): the guest gets VT-x or AMD-V\n"
         "            if this host's kvm_intel/kvm_amd has nested=1\n"
         "  -bios F   start firmware image F (e.g. OVMF.fd, UEFI) instead of the built-in BIOS\n"
         "  -bios-vars F  UEFI variables (boot entries, Secure Boot keys) kept in F across runs:\n"
         "            the variable store becomes a flash chip, saved to F as OVMF writes it.\n"
         "            -bios OVMF.fd: F is created from its own store; -bios OVMF_CODE.fd:\n"
         "            copy the matching OVMF_VARS.fd to F first, or add -bios-vars-from\n"
         "  -bios-vars-from T  while F does not exist, create it from the store T (e.g.\n"
         "            OVMF_VARS_4M.ms.fd: Microsoft's Secure Boot keys enrolled); T is only read\n"
         "  -ahci     -hda and -cdrom on the AHCI (SATA) controller, ports 0 and 1\n"
         "  -hd-bus B  the hard disk alone on ide, ahci or virtio (virtio-blk, 00:07.0)\n"
         "  -virtio-blk-empty  an empty virtio-blk disk beside an AHCI/IDE hard disk, so\n"
         "           Windows installs viostor before -hd-bus virtio (README)\n"
         "  -guest-tools [FILE]  the guest tools disc (drivers, install scripts) as a\n"
         "           second, read-only CD drive beside -cdrom; FILE defaults to\n"
         "           vslop-tools.iso next to vslop. Build it: tools/make_guest_tools.py\n"
         "            (the default with -bios); -ide: on the IDE controller (default otherwise)\n"
         "  -accel    hypervisor to use: kvm (the only one on Linux; whp on Windows)\n"
         "  -net user network card (virtio-net) with user-mode NAT: the guest\n"
         "            gets 10.0.2.15 by DHCP; -net none: no card (default)\n"
         "  -net user,host  the same, and the guest may reach this host: 10.0.2.2 is its\n"
         "            127.0.0.1. Without ,host it cannot (not 10.0.2.2, not the host's own\n"
         "            addresses; DNS, the LAN and the internet work); ,nohost: the same\n"
         "  -net user,restrict=internet  public internet only: no LAN (10/8,\n"
         "            172.16/12, 192.168/16), link-local 169.254/16, CGNAT 100.64/10\n"
         "  -net user,model=e1000e  the Intel e1000e instead of virtio-net (the default:\n"
         "            fewer VM exits, 64 KB TCP packets); options combine: user,host,model=e1000e\n"
         "  -usb      USB 3 (xHCI) controller with a USB tablet and keyboard; in -keys,\n"
         "            \\U types on the USB keyboard, \\S back, \\pX,Y,B; moves the tablet\n"
         "            to X,Y (0-32767) with buttons B\n"
         "  -virtio-input  virtio keyboard and tablet (PCI 00:10.0, 00:11.0): used once\n"
         "            the guest's driver runs (Linux built in), before that USB or PS/2;\n"
         "            \\U and \\p in -keys go to them too\n"
         "  -profile secure  only paravirtual devices: needs -bios (OVMF); virtio-gpu,\n"
         "            virtio-input, virtio-net (internet only), AHCI only for -cdrom;\n"
         "            no IDE, e1000e, USB; refuses options that would add them\n"
         "  -kbd L    the guest's keyboard layout, for typing text (Ctrl+Shift+V, keys): us\n"
         "            (default) or fi (Finnish/Swedish)\n"
         "  -rtc R    the guest's hardware clock: local (default, as Windows expects) or\n"
         "            utc (as Linux normally expects; local time puts it hours off)\n"
         "  -vga V    display: virtio (default: virtio-vga, the standard VGA plus a virtio\n"
         "            GPU, 2D; Linux virtio_gpu, Windows viogpudo from -guest-tools; the\n"
         "            pointer is drawn by vslop) or std (the bochs/QEMU standard VGA only)\n"
         "  -uuid U   the machine's UUID in SMBIOS (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx;\n"
         "            default all zeros, \"not set\"); keep it the same for one VM\n"
         "  -tpm F    TPM 2.0 (CRB interface, for UEFI and the OS); its permanent state\n"
         "            (keys, NV memory) is kept in file F, created if missing\n"
         AGENT_USAGE
         VBLK_USAGE
         "  -share TAG=DIR[,ro][,reserve=MB]\n"
         "            shared folder (virtio-fs): host folder DIR, mounted in the\n"
         "            guest by TAG (Linux: mount -t virtiofs TAG /mnt);\n"
         "            ,ro = read-only; ,reserve=MB: guest writes fail (ENOSPC) while the\n"
         "            host drive has less than MB free; up to 8 shares\n"
         "  -control [ADDR:]PORT[,token=SECRET]  control port: another program types, clicks,\n"
         "            takes screenshots, reads registers and memory (tools/vslop_ctl.py);\n"
         "            127.0.0.1 unless ADDR given; a random token is printed if none is given.\n"
         "            Full control of this machine: see README.md. Without a batch option\n"
         "            and a terminal, runs until stopped\n"
         "  -control pipe:NAME[,token=SECRET]  the same on the AF_UNIX socket\n"
         "            $XDG_RUNTIME_DIR/vslop-NAME (NAME with a '/': that path), mode 0600,\n"
         "            this user only (no token needed); may be given besides a TCP port\n"
         "  -on-crash stop|exit  the hypervisor fails or the guest does what vslop cannot handle:\n"
         "            stop = every CPU stops, the control port and window stay (stat says why;\n"
         "            reset or poweroff), exit = vslop ends; default stop with -control or a\n"
         "            window, else exit\n"
         SANDBOX_HELP
         "  -werror stop|report  a disk write the host drive refuses (full): stop = pause the\n"
         "            machine and retry it (default), report = the guest gets a disk error\n"
         "  -disk-reserve MB  pause the machine while the drive holding a writable disk image\n"
         "            has less than MB free (default 2048, 0 = off); resumes by itself\n"
         "  -snapdir DIR  where the control port's \"snapshot save/load NAME\" files are (default: the\n"
         "            working folder); NAME is always a bare file name, never a path\n"
         "  -serial tcp:[ADDR:]PORT[,token=T]  COM1 on a TCP port (one client) instead of the\n"
         "            terminal; with token=, the client's first line must be T\n"
         "  -serial pipe:NAME[,token=T]  COM1 on the AF_UNIX socket $XDG_RUNTIME_DIR/vslop-NAME\n"
         "            (NAME with a '/': that path), mode 0600\n"
         "  -hda MyVM.vbox  a VirtualBox VM's disk in its current state (snapshots included);\n"
         "            -vbox-snapshot NAME: as in that snapshot instead, writes kept in memory only");
}

int main(int argc, char **argv)
{
    const char *hda = NULL, *fda = NULL, *iso = NULL, *kernel = NULL, *initrd = NULL, *append = NULL, *bios = NULL;
    const char *tools_iso = NULL;
    const char *screenshot = NULL, *display = NULL;
    int batch = 0, ram_given = 0;
    char cfg_err[400];
    if (!cfg_expand_argv(&argc, &argv, cfg_err, sizeof cfg_err)) die("%s", cfg_err);   /* -config FILE: its options, in place */
    signal(SIGXFSZ, SIG_IGN);   /* over a file-size limit: the write fails (EFBIG) and -werror decides */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == '-') a++;  /* accept --opt as well as -opt */
        if (!strcmp(a, "-version")) { printf("vslop %s (Linux/KVM)\n", VSLOP_VERSION); return 0; }
        if (!strcmp(a, "-create") && i + 2 < argc) {
            int f = open(argv[i + 1], O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (f < 0) die("cannot create %s: %s", argv[i + 1], strerror(errno));
            if (ftruncate(f, (off_t)atoll(argv[i + 2]) * 1024 * 1024) < 0) die("ftruncate: %s", strerror(errno));
            close(f);
            printf("created %s (%s MB)\n", argv[i + 1], argv[i + 2]);
            return 0;
        }
        else if (!strcmp(a, "-compact") && i + 1 < argc) return disk_compact(argv[i + 1]) ? 0 : 1;
        else if (disk_guard_option(argc, argv, &i)) { }   /* -werror, -disk-reserve */
        else if (vm_crash_option(argc, argv, &i)) { }     /* -on-crash */
        else if (sandbox_option(argc, argv, &i)) { }      /* -sandbox */
        else if (profile_option(argc, argv, &i)) { }      /* -profile, -virtio-input */
        else if (vblk_option(argc, argv, &i)) { }        /* -hd-bus */
        else if (!strcmp(a, "-m") && i + 1 < argc) { ram_set_mb(strtoull(argv[++i], NULL, 10)); ram_given = 1; }
        else if (!strcmp(a, "-kernel") && i + 1 < argc) kernel = argv[++i];
        else if (!strcmp(a, "-bios") && i + 1 < argc) bios = argv[++i];
        else if (!strcmp(a, "-bios-vars") && i + 1 < argc) g_bios_vars = argv[++i];
        else if (!strcmp(a, "-bios-vars-from") && i + 1 < argc) g_bios_vars_from = argv[++i];
        else if (!strcmp(a, "-initrd") && i + 1 < argc) initrd = argv[++i];
        else if (!strcmp(a, "-append") && i + 1 < argc) append = argv[++i];
        else if (!strcmp(a, "-hda") && i + 1 < argc) hda = argv[++i];
        else if (!strcmp(a, "-vbox-snapshot") && i + 1 < argc) vdi_snapshot = argv[++i];
        else if (!strcmp(a, "-fda") && i + 1 < argc) fda = argv[++i];
        else if (!strcmp(a, "-cdrom") && i + 1 < argc) iso = argv[++i];
        else if (agent_opt(argc, argv, &i)) {}
        else if (!strcmp(a, "-guest-tools")) {   /* FILE is optional: the next word unless it is an option */
            tools_iso = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : guest_tools_default();
        }
        else if (!strcmp(a, "-boot") && i + 1 < argc) boot_order = argv[++i];
        else if (!strcmp(a, "-keys") && i + 1 < argc) { g_keys = unescape(argv[++i], &g_keys_len); batch = 1; }
        else if (!strcmp(a, "-expect") && i + 1 < argc) { g_expect = argv[++i]; batch = 1; }
        else if (!strcmp(a, "-waitfor") && i + 1 < argc) { g_waitfor = argv[++i]; batch = 1; }
        else if (!strcmp(a, "-failon") && i + 1 < argc) { g_failon = argv[++i]; batch = 1; }
        else if (!strcmp(a, "-timeout") && i + 1 < argc) { g_timeout = atof(argv[++i]); batch = 1; }
        else if (!strcmp(a, "-settle") && i + 1 < argc) g_settle_ns = (uint64_t)atoi(argv[++i]) * 1000000ULL;
        else if (!strcmp(a, "-screenshot") && i + 1 < argc) screenshot = argv[++i];
        else if (!strcmp(a, "-display") && i + 1 < argc) {
            display = argv[++i];
            if (!strcmp(display, "none")) display = "term";   /* no window: as the Windows build's -display none */
            if (strcmp(display, "sdl") && strcmp(display, "term")) die("-display: sdl, term or none");
        }
        else if (!strcmp(a, "-close") && i + 1 < argc) {
            int c = close_parse(argv[++i]);
            if (c == CLOSE_BACKGROUND) die("-close background: the Linux window has no notification area to come back from; use -display none");
            if (c < 0) die("-close: ask, shutdown or poweroff (background: Windows only)");
#ifdef HAVE_SDL2
            sdl_close_mode = c;
#endif
        }
        else if (!strcmp(a, "-batch")) batch = 1;
        else if (!strcmp(a, "-trace")) { g_trace = 1; g_bios_fast = 0; }  /* a trace should show every call */
        else if (!strcmp(a, "-nofast")) g_bios_fast = 0;
        else if (!strcmp(a, "-iotrace")) g_iotrace = 1;
        else if (!strcmp(a, "-noapic")) g_noapic = 1;
        else if (!strcmp(a, "-nested")) g_nested = 1;
        else if (!strcmp(a, "-ahci")) g_ahci = 1;
        else if (!strcmp(a, "-ide")) g_ahci = 0;
        else if (!strcmp(a, "-net") && i + 1 < argc) {
            if (!net_option(argv[++i])) die("-net: none, or user with ,host (or ,nohost), ,restrict=internet and ,model=e1000e or ,model=virtio");
        }
        else if (!strcmp(a, "-usb")) g_usb = 1;
        else if (!strcmp(a, "-kbd") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "fi") || !strcmp(m, "se")) g_kbd_fi = 1; else if (!strcmp(m, "us")) g_kbd_fi = 0;
            else die("-kbd: us or fi (Finnish/Swedish)");
        }
        else if (!strcmp(a, "-vga") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "virtio")) g_vga_virtio = 1; else if (!strcmp(m, "std")) g_vga_virtio = 0;
            else die("-vga: std or virtio");
        }
        else if (!strcmp(a, "-uuid") && i + 1 < argc) {
            if (!smbios_uuid_parse(argv[++i], g_uuid)) die("-uuid: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits)");
        }
        else if (!strcmp(a, "-rtc") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "utc")) g_rtc_utc = 1; else if (!strcmp(m, "local") || !strcmp(m, "localtime")) g_rtc_utc = 0;
            else die("-rtc: utc or local");
        }
        else if (!strcmp(a, "-tpm") && i + 1 < argc) g_tpm_path = argv[++i];
        else if (!strcmp(a, "-snapdir") && i + 1 < argc) g_snapdir = argv[++i];
        else if (!strcmp(a, "-share") && i + 1 < argc) {
            char err[200];
            if (!vfs_parse_opt(argv[++i], err, sizeof err)) die("%s", err);
        }
        else if (!strcmp(a, "-control") && i + 1 < argc) {
            char err[200];
            if (!ctl_parse_opt(argv[++i], err, sizeof err)) die("%s", err);
        }
        else if (!strcmp(a, "-serial") && i + 1 < argc) {
            if (!stcp_parse_opt(argv[++i])) die("-serial: expected tcp:[ADDR:]PORT[,token=SECRET] or pipe:NAME[,token=SECRET]");
        }
        else if (!strcmp(a, "-smp") && i + 1 < argc) {
            g_ncpu = atoi(argv[++i]);
            if (g_ncpu < 1 || g_ncpu > 64) die("-smp must be between 1 and 64");
        }
        else if (!strcmp(a, "-accel") && i + 1 < argc) {
            if (strcmp(argv[++i], "kvm") && strcmp(argv[i], "auto"))
                die("-accel %s is not available in the Linux build (only kvm)", argv[i]);
        }
        else if (a[0] != '-' && !fda) fda = a;  /* bare image name = floppy, as the old harness took it */
        else { usage(); return 1; }
    }
    profile_finish(argc, argv);   /* -profile secure: checks the options, sets the devices */
    if (!hda && !fda && !iso && !kernel && !bios) { usage(); return 1; }
    if (kernel) { linux_setup(kernel, initrd, append, ram_given); g_serial = 1; com1_tx = serial_tx; }
    if (bios) { fw_load(bios); g_serial = 1; com1_tx = serial_tx; }   /* firmware console: serial for now */
    if (ram_size < (2u << 20)) die("-m must be at least 2 MB");
    kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0) die("open /dev/kvm: %s\n(needs KVM enabled and read/write access, e.g. membership of the kvm group)",
                        strerror(errno));
    if (ioctl(kvm_fd, KVM_GET_API_VERSION, 0) != 12) die("unexpected KVM API version");

    /* a window: when asked for, or by default when there is a desktop to put
     * it on and nothing is scripted (-kernel has no screen: serial only) */
    g_sdl = display ? !strcmp(display, "sdl")
                    : !batch && !kernel && ((getenv("DISPLAY") && *getenv("DISPLAY")) ||
                                            (getenv("WAYLAND_DISPLAY") && *getenv("WAYLAND_DISPLAY")));
#ifdef HAVE_SDL2
    if (g_sdl && !sdl_open()) {
        if (display) die("-display sdl: cannot open a window");
        g_sdl = 0;   /* the terminal, then */
    }
#else
    if (g_sdl && display) die("-display sdl: this vslop was built without SDL2 (see README.md)");
    g_sdl = 0;
#endif
    /* the terminal is interactive unless scripted; with a window it is only
     * the serial console (-bios), if anything */
    g_interactive = !batch && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) && (!g_sdl || g_serial);
    g_hold = (ctl_cfg.on || g_sdl) && !batch && !g_interactive;   /* run until stopped */
    vm_crash_policy(ctl_cfg.on || g_sdl);   /* -on-crash default: stop when the control port or a window can look */
    if (g_sdl && !batch && !g_serial) fprintf(stderr, "vslop: running in a window; close it to quit\n");

    ram = mmap(NULL, ram_size + ram_high + fw_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);   /* guest-ram-setup */
    if (ram == MAP_FAILED) die("cannot allocate %llu MB of guest RAM", (unsigned long long)((ram_size + ram_high) >> 20));   /* guest-ram-setup */
    fw_mem = fw_size ? ram + ram_size + ram_high : NULL;   /* guest-ram-setup */

    if (hda) { if (!disk_open(&hd, hda, 1, 512)) die("cannot open %s", hda); hd_geom(&hd); }
    disk_guard_start();   /* -disk-reserve: a note if the drive is already below it */
    if (fda) { if (!disk_open(&fd_user, fda, 1, 512)) die("cannot open %s", fda); fd_geom(&fd_user); }
    if (iso) { if (!disk_open(&cd, iso, 0, 2048)) die("cannot open %s", iso); }
    if (tools_iso && !disk_open(&tools_cd, tools_iso, 0, 2048))
        die("cannot open the guest tools disc %s (build it with tools/make_guest_tools.py, or give -guest-tools FILE)", tools_iso);
    if (vdi_snapshot && !vdi_snapshot_used) die("-vbox-snapshot needs the VM's .vbox file as the disk (-hda MyVM.vbox)");

    debugcon_register();
    agent_setup(tools_iso != NULL);
    /* -sandbox (core/sandbox.h): the Landlock rules are made before the
     * first thread (the TPM's worker starts in legacy_devices_register()) */
    if (g_sdl) g_sandbox_lite = "SDL window";
    if (g_sandbox) {
        char d[1024];
        sandbox_collect();
        if (ctl_cfg.on) sandbox_add(g_snapdir, SBX_READ | SBX_WRITE | SBX_CREATE | SBX_DIR);   /* snapshot save/load */
        if (screenshot) { sandbox_parent(screenshot, d, sizeof d); sandbox_add(d, SBX_WRITE | SBX_CREATE); }
    }
    host_sandbox_prepare();
    legacy_devices_register();

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;  /* no SA_RESTART: the point is to interrupt KVM_RUN */
    sigaction(SIGALRM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);   /* stops another CPU's thread */
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    struct sigevent sev;
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify = SIGEV_THREAD_ID; sev.sigev_signo = SIGALRM;   /* to this thread (CPU 0) only */
    sev._sigev_un._tid = (int)gettid();
    if (timer_create(CLOCK_MONOTONIC, &sev, &wake_timer) < 0) die("timer_create: %s", strerror(errno));
    main_th = pthread_self();
    ctl_start();    /* -control */
    stcp_start();   /* -serial tcp: */

    if (g_interactive) term_raw();
    if (g_sandbox) {   /* the local sockets' folder: removed at exit, by this thread (atexit) only */
        char d[1024];
        for (int i = 0; host_local_path(i); i++) { sandbox_parent(host_local_path(i), d, sizeof d); sandbox_add(d, SBX_SOCKDIR); }
    }
    host_sandbox_apply();
    LOCK();
    machine_reset();
    t_start = t_change = host_ns();

    while (!g_quit) {
        host_poll();
        ctl_cpu0_point(host_poll);   /* control port: requests; stay here while paused */
        if (g_quit) break;
        if (ATOM_XCHG(&g_reset, 0)) machine_reset();
        machine_poll();
        if (sandbox_escape_test()) host_sandbox_probe();   /* VSLOP_DEBUG=escapetest */
        inject();
        if (vm_crashed) continue;   /* a KVM call just failed: park (ctl_cpu0_point) before running */
        wake_arm();
        UNLOCK();                 /* the other CPUs may touch devices while this one runs */
        int rc = ioctl(vcpu_fd, KVM_RUN, 0);
        LOCK();
        struct kvm_run *k = run;
        k->immediate_exit = 0;
        k->request_interrupt_window = 0;
        if (rc < 0) {
            if (errno == EINTR && g_apic && (!g_interactive || g_serial) && !g_hold && dead_halt_apic()) {
                g_dead_halt = 1; ATOM_XCHG(&g_quit, 1);
            }
            if (errno == EINTR || errno == EAGAIN) continue;
            crash("KVM_RUN: %s", strerror(errno));
            continue;
        }
        flags_stale = 0;
        if (vm_crash_test()) {   /* VSLOP_DEBUG=crashtest */
            crash("Unhandled KVM exit reason %u (simulated: VSLOP_DEBUG=crashtest)", k->exit_reason);
            continue;
        }
        switch (k->exit_reason) {
        case KVM_EXIT_IO: handle_io(); break;
        case KVM_EXIT_HLT:
            /* Halted with interrupts off: nothing can ever wake this guest. */
            if (!k->if_flag && (!g_interactive || g_serial) && !g_hold) { g_dead_halt = 1; ATOM_XCHG(&g_quit, 1); break; }
            {
                /* Sleep until the next timer interrupt is due or input arrives
                 * (interactive), at most 10 ms. Halted with interrupts off
                 * (interactive only): nothing will come, just keep the
                 * terminal responsive. */
                uint64_t now = host_ns(), at = k->if_flag ? timer_next_at() : 0, ns = 10000000;
                if (k->if_flag && pic_pending()) break;
                if (at && at <= now) break;
                if (at && at - now < ns) ns = at - now;
                struct timespec ts = { 0, (long)ns };
                struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
                UNLOCK();   /* as in KVM_RUN: other threads (CPUs, the NAT's sender) may use the devices */
                ppoll(&p, g_interactive ? 1 : 0, &ts, NULL);
                LOCK();
            }
            break;
        case KVM_EXIT_IRQ_WINDOW_OPEN: case KVM_EXIT_INTR: break;
        case KVM_EXIT_IOAPIC_EOI: ioapic_eoi(k->eoi.vector); break;
        case KVM_EXIT_DEBUG: kvm_debug_exit(vcpu_fd, 0, k); break;
        case KVM_EXIT_MMIO: {   /* KVM has decoded the instruction; data is little-endian */
            int n = (int)k->mmio.len;
            uint64_t v = 0;
            if (k->mmio.is_write) { memcpy(&v, k->mmio.data, (size_t)n); mmio_write(k->mmio.phys_addr, n, v); }
            else { v = mmio_read(k->mmio.phys_addr, n); memcpy(k->mmio.data, &v, (size_t)n); }
            break; }
        /* SECURITY.md SEC-009: reset instead of exiting the process - a
         * triple fault resets a real PC, and g_reset is already checked at
         * the top of this same loop (line above), so this is a same-thread,
         * same-iteration reset request, not a new synchronization path. */
        case KVM_EXIT_SHUTDOWN: ATOM_XCHG(&g_reset, 1); break;
        case KVM_EXIT_FAIL_ENTRY:
            crash("KVM entry failed, hardware reason 0x%llX",
                  (unsigned long long)k->fail_entry.hardware_entry_failure_reason);
            break;
        case KVM_EXIT_INTERNAL_ERROR:   /* e.g. an instruction KVM cannot emulate on a device's memory */
            crash("KVM internal error, suberror %u%s", k->internal.suberror,
                  k->internal.suberror == KVM_INTERNAL_ERROR_EMULATION ? " (instruction emulation failed)" : "");
            break;
        default: crash("Unhandled KVM exit reason %u", k->exit_reason);
        }
    }

    machine_save_state();   /* -bios-vars: persist the firmware's NVRAM, if asked to */
    term_restore();
#ifdef HAVE_SDL2
    sdl_close();
#endif
    if (screenshot && vga_screenshot(screenshot)) fprintf(stderr, "vslop: screen saved to %s\n", screenshot);
    if (vm_crashed) fprintf(stderr, "%svslop: ended while crashed: %s\n", g_serial ? "\n" : "", vm_crash_reason());
#define END(rc) (vm_crashed ? 2 : (rc))   /* crashed: as the old exit (die()) */
    if (g_serial) {
        if (g_dead_halt) fprintf(stderr, "\nvslop: guest halted with interrupts disabled\n");
        if (g_poweroff) fprintf(stderr, "\nvslop: guest powered off\n");
        if (g_timed_out) fprintf(stderr, "\nvslop: stopped at the %.0f s timeout\n", g_timeout);
        if (g_failed) { printf("\nFAIL: guest printed \"%s\"\n", g_failon); return END(1); }
        if (g_interactive || !g_expect) return END(0);
        int found = strstr(serial_log, g_expect) != NULL;
        printf("\n%s: %s\n", found ? "PASS" : "FAIL", g_expect);
        return END(found ? 0 : 1);
    }
    if (g_interactive || (g_sdl && !batch)) return END(0);
    char line[81];
    printf("---- final screen ----\n");
    for (int row = 0; row < 25; row++) { screen_row(row, line); if (line[0]) printf("%s\n", line); }
    printf("-----------------------\n");
    if (vga_mode == 0x13) printf("(guest is in graphics mode 13h)\n");
    { int w, h; if (vga_fb_mode(&w, &h)) printf("(guest shows a %dx%d framebuffer: see -screenshot)\n", w, h); }
    if (g_dead_halt) printf("guest halted with interrupts disabled\n");
    if (g_poweroff) printf("guest powered off\n");
    if (g_timed_out) printf("stopped at the %.0f s timeout\n", g_timeout);
    if (g_failed) { printf("FAIL: guest printed \"%s\"\n", g_failon); return END(1); }
    if (!g_expect) return END(0);
    int found = screen_has(g_expect);
    printf("%s: %s\n", found ? "PASS" : "FAIL", g_expect);
    return END(found ? 0 : 1);
}
