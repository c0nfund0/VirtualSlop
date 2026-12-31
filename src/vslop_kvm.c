/* SPDX-License-Identifier: GPL-3.0-or-later */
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
 * The terminal has no mode 13h graphics, mouse input or reset key; for
 * those, a window: -display sdl (src/ui_sdl.h, builds with SDL2).
 * CPU 0 runs on the main thread: a one-shot timer interrupts KVM_RUN when
 * the guest's next timer interrupt is due and every 10 ms for the terminal,
 * so kick() is a no-op (the NAT wakes CPU 0 itself: net_watch_thread()). Each extra CPU (-smp) and the control port, NAT
 * sender etc. have threads of their own; LOCK() is a recursive mutex.
 *
 * Build:  make                (output in build/)
 * Run:    build/vslop -fda tests/bootdemo.img
 *         build/vslop -fda tests/bootdemo.img -keys 'hi\e' -expect 'vslop test OK'
 * Requires read/write access to /dev/kvm and a CPU with VT-x/AMD-V.
 */
#define _GNU_SOURCE
#include <linux/kvm.h>
#include <cpuid.h>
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
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <dirent.h>

/* ------------------------------------------- what the machine asks for */
/* One lock for all device state (src/plat.h: LOCK()). CPU 0's thread holds
 * it except while inside KVM_RUN; the other CPUs' threads take it to handle
 * an exit. Recursive, because machine_reset() and kbd_push() take it again. */
/* recursive from the start: devices take it while they register (-usbdev's
 * imports), before threads_setup() */
static pthread_mutex_t g_mtx = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }

#include "core/vslop_core.h"   /* the machine: every module's interface */
#include "core/cpu_hyperv.h"   /* -hyperv */
#include "core/cpu_prio.h"     /* -priority: Windows only */
#include "core/doorbell.h"     /* queue notifies through ioeventfd */
#include "core/exit_stats.h"   /* VSLOP_DEBUG=exits */
#include "core/tsc_sync.h"     /* snapshots: every TSC as of the devices' moment */
#include "disk/disk_snap.h"     /* -snapshot, host_dsnap */
#include "disk/vdi_diff.h"      /* -create NAME.vdi */
#include "disk/disk_vhdx_host.h" /* -create NAME.vhdx */
#include "vmlib_posix.h"        /* vslop list|show|start|stop|snapshot (ctl/vmlib.h) */
#include "host/host_record.h"  /* screenshots, recording */
#include "net/net_pcap.h"        /* capture= */
#include "net/net_dnsctl.h"      /* dns-hosts= */
#include "net/net_inet.h"        /* -net internal= */
#include "net/net_bridge.h"      /* -net bridge,ifname= */
#include "version.h"
#include "ui_close.h"           /* -close */
#include "ui_vmwin.h"           /* -host-key (SDL2 builds use it; the others accept it) */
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
    char b[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    opts_check_die(b);   /* -check-args: reported, and the check goes on */
    term_restore();
    fprintf(stderr, "vslop: %s\n", b);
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
/* kick(): defined after the doorbells (it wakes CPU 0 only for their thread) */
/* control.h: a snapshot's moment (control.c ctl_snap_moment()), host_ns().
 * KVM keeps the CPUs' TSCs together itself - a TSC write within a second
 * of another CPU's, at the value that one's would have by now, gets the
 * same offset (the kernel's kvm_synchronize_tsc()) - but each read, and
 * the first write, is as of its own CPU's turn; a load's moment is before
 * the devices are set, and every section applied after it, so each TSC is
 * moved by the time since the moment (core/tsc_sync.h), in the guest's TSC
 * ticks (KVM_GET_TSC_KHZ): the TSCs stand where the devices' clocks do. */
static int kioctl(int f, unsigned long req, void *arg);
static volatile uint64_t kvm_tsc_ref_ns;   /* 0 = no moment; set before any CPU's turn (control.c) */
void ctl_plat_snap_cpus(int begin, int load)
{
    (void)load;
    uint64_t t = begin ? host_ns() : 0;
    __atomic_store_n(&kvm_tsc_ref_ns, begin && !t ? 1 : t, __ATOMIC_SEQ_CST);
}
/* guest TSC ticks since the moment on CPU fd's TSC, 0 outside one */
static uint64_t kvm_tsc_since(int fd)
{
    uint64_t ref = __atomic_load_n(&kvm_tsc_ref_ns, __ATOMIC_SEQ_CST);
    if (!ref) return 0;
    int khz = kioctl(fd, KVM_GET_TSC_KHZ, NULL);
    return khz > 0 ? tsc_sync_ns_ticks(tsc_sync_since(ref, host_ns()), (uint32_t)khz) : 0;
}

/* ------------------------------------------------------- host services */
uint64_t host_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
/* UTC ns since 1970, for the guest agent's time sync (agent_set_clock()) */
static uint64_t host_utc_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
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
static int host_ioerr_set(int e);
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t k = pread(f, p, n, (off_t)off);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) return host_ioerr_set(errno);
        if (k == 0) return host_ioerr_set(0);   /* past the end */
        p += k; off += (uint64_t)k; n -= (uint32_t)k;
    }
    return 1;
}
/* host_io_error(): the kind of the last failure on this thread (the device
 * lock serialises disk writes today, but the UEFI store and the snapshot
 * writer may run elsewhere). EIO, ENODEV, ENXIO, ESTALE, ENOTCONN: the
 * drive or share went away (a pulled USB disk gives EIO). */
static __thread int host_ioerr;
static int host_ioerr_set(int e)
{
    host_ioerr = (e == ENOSPC || e == EDQUOT || e == EFBIG) ? HOST_IO_FULL
               : (e == EIO || e == ENODEV || e == ENXIO || e == ESTALE || e == ENOTCONN) ? HOST_IO_GONE : HOST_IO_OTHER;
    return 0;
}
int host_file_id(HostFile f, uint64_t id[2])
{
    struct stat st;
    if (fstat(f, &st) != 0) return 0;
    id[0] = 0;   /* st_dev can change when the drive comes back */
    id[1] = (uint64_t)st.st_ino;
    return 1;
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
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    /* AUD-13: a random, exclusive, no-follow temp name: a pre-planted
     * NAME.new symlink must never be written through (like vlp_spawn's
     * pid file and rec_create's captures). */
    char tmp[4096];
    uint8_t rnd[4];
    int f = -1;
    for (int i = 0; i < 16 && f < 0; i++) {
        if (!host_random(rnd, sizeof rnd)) return 0;
        if (snprintf(tmp, sizeof tmp, "%s.%02x%02x%02x%02x.new", path, rnd[0], rnd[1], rnd[2], rnd[3]) >= (int)sizeof tmp) return 0;
        f = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    }
    if (f < 0) return host_ioerr_set(errno);
    int ok = 1;
    uint64_t off = 0;
    for (int i = 0; ok && i < nv; i++)
        for (size_t at = 0; ok && at < v[i].n; ) {   /* host_pwrite() takes 32 bits at a time */
            uint32_t step = cb ? HOST_SAVE_STEP : HOST_SAVE_CHUNK;
            uint32_t k = v[i].n - at < step ? (uint32_t)(v[i].n - at) : step;
            ok = host_pwrite(f, off, (const uint8_t *)v[i].p + at, k);
            at += k; off += k;
            if (ok && cb) cb(ctx, k);
        }
    ok = ok && (fsync(f) == 0 || host_ioerr_set(errno));
    if (close(f) != 0) ok = host_ioerr_set(errno);
    if (ok && rename(tmp, path) == 0) return 1;
    if (ok) host_ioerr_set(errno);
    unlink(tmp);
    return 0;
}

/* ------------------------------------------- host sockets (-net user) */
/* As vslop.c's: every NAT socket and the ping socket are in one epoll set
 * (edge-triggered: news, not "still unread"), and net_watch_thread() kicks
 * CPU 0 when one has news, as the NAT's token bucket allows
 * (net_watch_news(), net_user.h NU_POLL_GAP). So CPU 0 is not woken
 * every millisecond while connections are open; the NAT's timers come
 * through net_next_at() (wake_arm()). A socket the set does not take
 * brings the 1 ms polling back (net_watch_lost()). close() takes a socket
 * out of the set. */
static int net_ep = -1;
static void net_wake_cpu0(void) { ctl_plat_kick(0); }
static void net_watch_thread(void *unused)
{
    (void)unused;
    struct epoll_event ev[64];
    while (!g_quit) {
        if (epoll_wait(net_ep, ev, 64, 200) <= 0) continue;   /* (EINTR too) */
        uint64_t ns;
        while (!g_quit && (ns = net_watch_news(host_ns())) != 0) {   /* a flood: the bucket's rate */
            struct timespec ts = { 0, (long)ns };   /* (ns <= NU_POLL_GAP) */
            nanosleep(&ts, NULL);
        }
        ctl_plat_kick(0);
    }
}
int host_net_init(void)
{
    static int done;   /* once for every card's NAT: one set, one watching thread */
    if (done) return 1;
    done = 1;
    net_ep = epoll_create1(EPOLL_CLOEXEC);
    if (net_ep >= 0 && host_thread(net_watch_thread, NULL)) net_watch_set(net_wake_cpu0);
    else if (net_ep >= 0) { close(net_ep); net_ep = -1; }   /* polled every millisecond, as before */
    return 1;
}
static void net_watch(int s, uint32_t what)
{
    if (net_ep < 0 || s < 0) return;
    struct epoll_event e;
    memset(&e, 0, sizeof e);
    e.events = what | EPOLLET;
    e.data.fd = s;
    if (epoll_ctl(net_ep, EPOLL_CTL_ADD, s, &e) != 0) net_watch_lost();
}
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
    net_watch(s, EPOLLIN | EPOLLOUT | EPOLLRDHUP);
    struct sockaddr_in a = sin_of(ip, port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(s); return -1; }
    return s;
}
intptr_t host_udp_open(void)
{
    int s = sock_nb(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    net_watch(s, EPOLLIN);
    return s;
}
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
/* IPv6 (net_ip6.h): the same, with AF_INET6 sockets that carry IPv6
 * only (no IPv4-mapped addresses: those are refused before they get here). */
static struct sockaddr_in6 sin6_of(const uint8_t ip[16], uint16_t port)
{
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6; memcpy(&a.sin6_addr, ip, 16); a.sin6_port = htons(port);
    return a;
}
static int sock6_nb(int type)
{
    int s = socket(AF_INET6, type | SOCK_CLOEXEC, 0), one = 1;
    if (s < 0) return -1;
    if (setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof one) < 0) { close(s); return -1; }
    return sock_nb(s);
}
intptr_t host_tcp_connect6(const uint8_t ip[16], uint16_t port)
{
    int s = sock6_nb(SOCK_STREAM), one = 1;
    if (s < 0) return -1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    net_watch(s, EPOLLIN | EPOLLOUT | EPOLLRDHUP);
    struct sockaddr_in6 a = sin6_of(ip, port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) {
        int e = errno;
        close(s);
        return e == ENETUNREACH || e == EHOSTUNREACH ? -2 : -1;
    }
    return s;
}
intptr_t host_udp_open6(void)
{
    int s = sock6_nb(SOCK_DGRAM);
    net_watch(s, EPOLLIN);
    return s;
}
int host_sock_sendto6(intptr_t s, const void *p, int n, const uint8_t ip[16], uint16_t port)
{
    struct sockaddr_in6 a = sin6_of(ip, port);
    ssize_t k = sendto((int)s, p, (size_t)n, MSG_NOSIGNAL, (struct sockaddr *)&a, sizeof a);
    return k >= 0 ? (int)k : errno == ENETUNREACH || errno == EHOSTUNREACH ? -2 : -1;
}
int host_sock_recvfrom6(intptr_t s, void *p, int n, uint8_t ip[16], uint16_t *port)
{
    struct sockaddr_in6 a;
    socklen_t al = sizeof a;
    ssize_t k = recvfrom((int)s, p, (size_t)n, 0, (struct sockaddr *)&a, &al);
    if (k < 0 || a.sin6_family != AF_INET6) return -1;
    memcpy(ip, &a.sin6_addr, 16); *port = ntohs(a.sin6_port);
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
        net_watch(ping_fd, EPOLLIN);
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

/* VSLOP_DEBUG=exits: the kind of a KVM exit (exit_stats.h) */
static int kvm_xs_kind(const struct kvm_run *k)
{
    switch (k->exit_reason) {
    case KVM_EXIT_IO: return k->io.port == 0xE0 ? XS_IO_BIOS : XS_IO_FAST;
    case KVM_EXIT_MMIO: return XS_MMIO_FAST;
    case KVM_EXIT_HLT: return XS_HALT;
    case KVM_EXIT_IRQ_WINDOW_OPEN: return XS_IRQWIN;
    case KVM_EXIT_INTR: return XS_CANCEL;
    case KVM_EXIT_IOAPIC_EOI: return XS_EOI;
    default: return XS_OTHER;
    }
}
/* A single IN/OUT that machine_quick_io() answers without the device lock:
 * the data goes into the run page and the next KVM_RUN finishes the
 * instruction, with no lock, no polls and no injection in between. At most
 * QUICK_RUNS in a row, then the exit takes the normal way, so the loop's
 * control point, polls and injection still run often. 1 = answered. */
#define QUICK_RUNS 16
static int kvm_quick_io(struct kvm_run *k, XsCpu *xc)
{
    if (k->exit_reason != KVM_EXIT_IO || k->io.count != 1) return 0;
    int sz = k->io.size;
    if (sz != 1 && sz != 2 && sz != 4) return 0;
    uint64_t h0 = xs_start();
    uint8_t *data = (uint8_t *)k + k->io.data_offset;
    uint32_t v = 0;
    if (k->io.direction == KVM_EXIT_IO_OUT) {
        memcpy(&v, data, (size_t)sz);
        if (!machine_quick_io(k->io.port, sz, 1, &v)) return 0;
    } else {
        if (!machine_quick_io(k->io.port, sz, 0, &v)) return 0;
        memcpy(data, &v, (size_t)sz);
    }
    xs_quick_done(xc, h0, 0);
    return 1;
}
/* KCHECK: setting the VM up (vm_create(), a CPU's start); a failure ends
 * vslop. KRUN: while it runs; a failure is a crash (crash() above). */
#define KCHECK(x, what) do { if ((x) < 0) die("%s: %s", what, strerror(errno)); } while (0)
#define KRUN(x, what) do { if ((x) < 0) crash("%s: %s", what, strerror(errno)); } while (0)

/* The host's CPUID, so CPU-detection code sees a real CPU, minus what this
 * machine lacks: KVM's paravirtual interfaces (WHP has none, and a guest
 * should take the same paths on both hosts, e.g. time the CPU with the PIT),
 * x2APIC (with -x2apic off) and the TSC-deadline timer (WHP's local APIC has none), and
 * without g_apic the local APIC itself. Plus each CPU's APIC id and a
 * topology of g_ncpu cores in one package, one thread per core. VT-x /
 * AMD-V only with -nested (off by default), and then only if this host's KVM offers them to
 * its guests (kvm_intel or kvm_amd loaded with nested=1: the default for
 * kvm_intel since Linux 4.20, for kvm_amd much longer). */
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
            if (vm_opts.x2apic && g_apic) e.ecx |= 1u << 21;   /* x2APIC on (default): KVM's local APIC does x2APIC */
            break;
        case 0x80000001u:
            if (!g_apic) e.edx &= ~(1u << 9);
            break;
        }
        uint32_t r[4] = { e.eax, e.ebx, e.ecx, e.edx };
        cpuid_topology(e.function, e.index, (uint32_t)id, cpu_topo_cores(), r);   /* one package, -smp cores (-max-cpus: a package each) */
        cpuid_nested_filter(e.function, r, vm_opts.nested);
        e.eax = r[0]; e.ebx = r[1]; e.ecx = r[2]; e.edx = r[3];
        if (e.function == 1) vmx |= cpuid_has_virt(1, r);
        if (e.function == 0x80000001u) svm |= cpuid_has_virt(0x80000001u, r);
        cp.e[n++] = e;
    }
    if (vm_opts.hyperv) {   /* -hyperv: Microsoft's leaves, which KVM reads to offer the enlightenments */
        for (uint32_t leaf = 0x40000000u; leaf <= HV_CPUID_MAX_LEAF && n < 256; leaf++) {
            struct kvm_cpuid_entry2 e;
            uint32_t r[4];
            memset(&e, 0, sizeof e);
            hv_cpuid(leaf, vm_opts.hyperv, g_ncpu, r);
            e.function = leaf; e.eax = r[0]; e.ebx = r[1]; e.ecx = r[2]; e.edx = r[3];
            cp.e[n++] = e;
        }
        for (uint32_t i = 0; i < n; i++)
            if (cp.e[i].function == 1) cp.e[i].ecx |= 1u << 31;   /* "a hypervisor is present" */
    }
    if (vm_opts.nested && id == 0) {
        if (vmx || svm) fprintf(stderr, "vslop: nested virtualization: on (the guest sees %s)\n", vmx ? "VMX" : "SVM");
        else fprintf(stderr, "vslop: nested virtualization: off: this host's KVM offers no VMX/SVM to guests (see\n"
                             "  /sys/module/kvm_intel/parameters/nested or kvm_amd's: needs Y or 1)\n");
    }
    cp.h.nent = n;
    KCHECK(kioctl(fd, KVM_SET_CPUID2, &cp), "KVM_SET_CPUID2");
}

/* -hyperv on KVM (core/cpu_hyperv.h): the kernel implements the
 * enlightenments once CPUID names them (cpuid_set()); SynIC is switched on
 * per CPU. What this KVM offers: KVM_GET_SUPPORTED_HV_CPUID on the first
 * CPU (Linux 5.4 and later); SynIC also needs the in-kernel local APIC.
 * A named list that cannot be given whole refuses to start; "on" leaves
 * the rest out with a note. Narrows vm_opts.hyperv to what the guest gets. */
static void hyperv_settle(int fd)
{
    static int told;
    if (!vm_opts.hyperv) return;
    static struct { struct kvm_cpuid2 h; struct kvm_cpuid_entry2 e[64]; } hv;
    memset(&hv, 0, sizeof hv);
    hv.h.nent = 64;
    uint32_t c3a = 0, c3d = 0, c4a = 0, avail = 0;
    if (kioctl(vm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_HYPERV_CPUID) > 0 &&
        kioctl(fd, KVM_GET_SUPPORTED_HV_CPUID, &hv) == 0) {
        for (uint32_t i = 0; i < hv.h.nent && i < 64; i++) {
            if (hv.e[i].function == 0x40000003u) { c3a = hv.e[i].eax; c3d = hv.e[i].edx; }
            if (hv.e[i].function == 0x40000004u) c4a = hv.e[i].eax;
        }
        avail = hv_from_cpuid(c3a, c3d, c4a);
    }
    if (kioctl(vm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_HYPERV_SYNIC2) <= 0)
        avail &= ~(uint32_t)HVF_SYNIC;
    uint32_t got = 0, dropped = 0;
    char err[300], n1[160], n2[160];
    if (!hv_settle(vm_opts.hyperv, vm_opts.hyperv_named, avail, g_apic, &got, &dropped, err, sizeof err))
        die("%s (this KVM offers: %s)", err, hv_names(avail, n1, sizeof n1));
    vm_opts.hyperv = got;
    if (!told++) {
        if (got) vlog(LOG_NOTE, "Hyper-V enlightenments: %s", hv_names(got, n1, sizeof n1));
        if (dropped) vlog(LOG_NOTE, "note: -hyperv: left out %s (%s)", hv_names(dropped, n2, sizeof n2),
                          !g_apic ? "no APIC, or not offered by this KVM" : "not offered by this KVM");
    }
}
/* After cpuid_set(): SynIC on for this CPU (its message and event pages,
 * SINTs and the synthetic timers live in KVM). */
static void hyperv_vcpu(int fd)
{
    if (!(vm_opts.hyperv & HVF_SYNIC)) return;
    struct kvm_enable_cap cap;
    memset(&cap, 0, sizeof cap);
    cap.cap = KVM_CAP_HYPERV_SYNIC2;
    KCHECK(kioctl(fd, KVM_ENABLE_CAP, &cap), "KVM_ENABLE_CAP (Hyper-V SynIC)");
}
/* -hyperv's snapshots (format 6, core/snap_fmt.h SnapHvOps). KVM keeps
 * the enlightenments' state in MSRs (hyperv_msrs_get()/_set(), what QEMU's
 * kvm_get_msrs()/kvm_put_msrs() carry: core/cpu_hyperv.h HV_SNAP_MSRS),
 * the SynIC pages in guest RAM, and the reference counter and TSC page
 * follow the VM's kvmclock: KVM_GET_CLOCK at save, KVM_SET_CLOCK at load,
 * before the CPUs' TSCs and timers are set, so the guest's Hyper-V clock
 * goes on from where it was saved rather than from this process's start. */
static int hyperv_snap_get(SnapHvPart *p)
{
    struct kvm_clock_data c;
    memset(&c, 0, sizeof c);
    if (kioctl(vm_fd, KVM_GET_CLOCK, &c) < 0) {
        fprintf(stderr, "vslop: snapshot: KVM_GET_CLOCK failed: %s\n", strerror(errno));
        return 0;
    }
    p->plat = SNAP_PLAT_KVM; p->has_time = 1; p->time = c.clock;
    return 1;
}
static int hyperv_snap_set(const SnapHvPart *p)
{
    if (!p->has_time) return 1;
    struct kvm_clock_data c;
    memset(&c, 0, sizeof c);
    c.clock = p->time;
    if (kioctl(vm_fd, KVM_SET_CLOCK, &c) < 0) {
        fprintf(stderr, "vslop: snapshot: KVM_SET_CLOCK failed: %s\n", strerror(errno));
        return 0;
    }
    return 1;
}
static const SnapHvOps hyperv_snap_ops = { NULL, hyperv_snap_get, hyperv_snap_set, NULL, NULL };
static void kvm_nest_init(int fd);              /* -nested's snapshots: below, with cpu_state_get() */
static const SnapNestOps kvm_nest_ops;
/* This CPU's synthetic MSRs into s (the features' own, HV_SNAP_MSRS'
 * order). A refused read fails the save: a snapshot without it would
 * lose the guest's timers or pages. */
static int hyperv_msrs_get(int cpu, int fd, struct CpuState *s)
{
    s->hv_n = 0;
    memset(s->hv_blob_n, 0, sizeof s->hv_blob_n);
    if (!vm_opts.hyperv) return 1;
    for (int i = 0; i < HV_SNAP_NMSRS; i++) {
        if (!hv_snap_msr_known(HV_SNAP_MSRS[i].idx, vm_opts.hyperv)) continue;
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1; m.e.index = HV_SNAP_MSRS[i].idx;
        if (kioctl(fd, KVM_GET_MSRS, &m) != 1) {
            fprintf(stderr, "vslop: snapshot: CPU %d: KVM cannot read Hyper-V MSR %08X\n", cpu, HV_SNAP_MSRS[i].idx);
            return 0;
        }
        snap_hv_put(s, m.e.index, m.e.data);
    }
    return 1;
}
/* Back in HV_SNAP_MSRS' order (guest OS id before the hypercall page,
 * SynIC before the timers, each timer's config before its count), after
 * the TSC. snap_apply_ex() checked every value (hv_snap_msr_ok()). */
static int hyperv_msrs_set(int cpu, int fd, const struct CpuState *s)
{
    for (int i = 0; i < HV_SNAP_NMSRS; i++) {
        uint64_t v;
        if (!snap_hv_find(s, HV_SNAP_MSRS[i].idx, &v)) continue;
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1; m.e.index = HV_SNAP_MSRS[i].idx; m.e.data = v;
        if (kioctl(fd, KVM_SET_MSRS, &m) != 1) {
            fprintf(stderr, "vslop: snapshot: CPU %d: KVM refused Hyper-V MSR %08X = %016llX\n", cpu,
                    HV_SNAP_MSRS[i].idx, (unsigned long long)v);
            return 0;
        }
    }
    return 1;
}
/* KVM_EXIT_HYPERV: the guest's doing, so never a crash. SynIC's MSRs were
 * written (KVM keeps them; nothing to do), or a hypercall KVM leaves to
 * user space (HvPostMessage, HvSignalEvent: there is no VMBus here, so
 * "invalid hypercall code", as Hyper-V answers what it does not know). */
static void hyperv_exit(struct kvm_run *k)
{
    if (k->hyperv.type == KVM_EXIT_HYPERV_HCALL) {
        k->hyperv.u.hcall.result = 2;   /* HV_STATUS_INVALID_HYPERCALL_CODE */
        log_limit(5, LOG_NOTE, "Hyper-V hypercall 0x%llX from the guest: not implemented",
                  (unsigned long long)(k->hyperv.u.hcall.input & 0xFFFF));
    }
}

/* ------------------------------------------------- the other CPUs (SMP)
 * CPU 0 runs on the main thread (BIOS, PIC, timer, terminal). Each other CPU
 * has a thread that only runs the guest and hands port and memory accesses
 * to the devices under the lock. KVM's local APIC keeps it waiting for the
 * guest's INIT/startup IPIs, as on real hardware. */
typedef struct { int fd; struct kvm_run *run; pthread_t th; volatile atom_t stop; XsCpu xc; int made; CpuState *fresh; } ApCpu;
static ApCpu aps[64];
static void kvm_debug_exit(int fd, int cpu, const struct kvm_run *k);   /* GDB stub, below */
static __thread struct kvm_run *volatile my_run;   /* this thread's vCPU, for the signal handler */

/* core/cpu_throttle.h: what a CPU used is its thread's CPU time (KVM runs
 * the guest on it, a halted CPU sleeps in it). The thread names its own
 * clock, so a reader needs no lock and a thread that ended reads as 0. */
static volatile clockid_t vcpu_clock[64];
static volatile atom_t vcpu_clock_set[64];
static void vcpu_clock_on(int cpu)
{
    clockid_t c;
    if (pthread_getcpuclockid(pthread_self(), &c)) return;
    vcpu_clock[cpu] = c;
    ATOM_XCHG(&vcpu_clock_set[cpu], 1);
}
static void vcpu_clock_off(int cpu) { ATOM_XCHG(&vcpu_clock_set[cpu], 0); }
static uint64_t vcpu_used_ns(int cpu)
{
    struct timespec t;
    if (cpu < 0 || cpu >= 64 || !ATOM_LOAD(&vcpu_clock_set[cpu]) || clock_gettime(vcpu_clock[cpu], &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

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
    /* the stop signal: a snapshot load adds CPUs on the control server's
     * thread, which blocks it, and a new thread has its maker's mask */
    sigemptyset(&ss);
    sigaddset(&ss, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &ss, NULL);
    vcpu_clock_on((int)(a - aps));
    while (!a->stop && !g_quit) {
        ctl_ap_point((int)(a - aps), &a->stop);   /* control port: paused */
        if (a->stop || g_quit) break;
        if (cpu_throttle_held()) { cpu_throttle_wait((int)(a - aps), 10); continue; }   /* the CPU limit */
        struct kvm_run *k = a->run;
        int rc;
        for (int q = 0; ; q++) {   /* quick port answers go straight back in (kvm_quick_io()) */
            xs_run_enter(&a->xc);
            rc = ioctl(a->fd, KVM_RUN, 0);
            xs_run_exit(&a->xc);
            if (rc < 0 || q >= QUICK_RUNS || a->stop || !kvm_quick_io(k, &a->xc)) break;
        }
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
        uint64_t xe = xs_start();
        if (!ap_lock(a)) break;
        xs_add(XS_LOCK, xe);
        xe = xs_handler_begin();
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
        case KVM_EXIT_HYPERV: hyperv_exit(k); break;
        case KVM_EXIT_DEBUG: kvm_debug_exit(a->fd, (int)(a - aps), k); break;
        case KVM_EXIT_FAIL_ENTRY:
            crash("KVM entry failed on CPU %d, hardware reason 0x%llX", (int)(a - aps),
                  (unsigned long long)k->fail_entry.hardware_entry_failure_reason);
            break;
        case KVM_EXIT_INTERNAL_ERROR: crash("KVM internal error on CPU %d, suberror %u", (int)(a - aps), k->internal.suberror); break;
        default: crash("Unhandled KVM exit reason %u on CPU %d", k->exit_reason, (int)(a - aps));
        }
        xs_exit_done(&a->xc, kvm_xs_kind(k), xe);
        UNLOCK();
    }
    vcpu_clock_off((int)(a - aps));
    return NULL;
}
static void ap_keep_fresh(int i);
static void ap_make(int i)
{
    ApCpu *a = &aps[i];
    a->fd = kioctl(vm_fd, KVM_CREATE_VCPU, (void *)(uintptr_t)i);
    KCHECK(a->fd, "KVM_CREATE_VCPU");
    a->run = mmap(NULL, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, a->fd, 0);
    if (a->run == MAP_FAILED) die("mmap kvm_run: %s", strerror(errno));
    a->made = 1;
    cpuid_set(a->fd, i);
    hyperv_vcpu(a->fd);
}
static int ap_run_thread(int i)
{
    ApCpu *a = &aps[i];
    a->stop = 0;
    xs_cpu_init(&a->xc);
    return pthread_create(&a->th, NULL, ap_main, a) == 0;
}
static void ap_start(int i)
{
    ap_make(i);
    ap_keep_fresh(i);
    if (!ap_run_thread(i)) die("cannot start the thread for CPU %d", i);
}
static void ap_stop(int i)
{
    ApCpu *a = &aps[i];
    a->stop = 1;
    pthread_kill(a->th, SIGUSR1);   /* out of KVM_RUN */
    ctl_park_wake();                /* or out of its parked wait */
    pthread_join(a->th, NULL);
}
static void ap_free(int i)
{
    ApCpu *a = &aps[i];
    if (!a->made) return;
    munmap(a->run, run_size);
    close(a->fd);
    a->made = 0;
}

/* dev_cpuhp.h: a CPU added or taken off while the guest runs. KVM makes a
 * vCPU at any time but never destroys one before its VM. So one taken off
 * keeps its descriptor, without a thread and with its local APIC switched
 * off, and comes back in the state it was made with (a->fresh). Its TSC is
 * not part of that: KVM gives a new vCPU the others' TSC, and it runs on. */
static int hp_plat_add(int cpu, char *why, size_t n)
{
    ApCpu *a = &aps[cpu];
    if (vcpu_fd < 0) return snprintf(why, n, "no machine"), 0;
    if (a->made) {
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1;
        m.e.index = 0x10;
        if (!a->fresh || kioctl(a->fd, KVM_GET_MSRS, &m) != 1) return snprintf(why, n, "KVM: its state cannot be read"), 0;
        for (uint32_t i = 0; i < a->fresh->nmsr; i++) if (a->fresh->msr_idx[i] == 0x10) a->fresh->msr_val[i] = m.e.data;
        if (!cpu_state_set(cpu, a->fresh)) return snprintf(why, n, "KVM refused a new CPU's state"), 0;
    } else {
        /* what ap_make() dies on at the start is an answer here */
        int fd = kioctl(vm_fd, KVM_CREATE_VCPU, (void *)(uintptr_t)cpu);
        if (fd < 0) return snprintf(why, n, "KVM_CREATE_VCPU: %s", strerror(errno)), 0;
        struct kvm_run *r = mmap(NULL, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (r == MAP_FAILED) { close(fd); return snprintf(why, n, "mmap: %s", strerror(errno)), 0; }
        a->fd = fd; a->run = r; a->made = 1;
        cpuid_set(fd, cpu);
        hyperv_vcpu(fd);
        ap_keep_fresh(cpu);
    }
    if (!ap_run_thread(cpu)) return snprintf(why, n, "no thread for it"), 0;
    return 1;
}
static void hp_plat_remove(int cpu)
{
    struct kvm_sregs s;
    ap_stop(cpu);
    if (kioctl(aps[cpu].fd, KVM_GET_SREGS, &s) == 0) { s.apic_base &= ~(1ULL << 11); kioctl(aps[cpu].fd, KVM_SET_SREGS, &s); }
}
static const CpuhpOps kvm_cpuhp = { hp_plat_add, hp_plat_remove, gdb_session_on };
/* With -max-cpus, before the CPU first runs: its state as made. */
static void ap_keep_fresh(int i)
{
    ApCpu *a = &aps[i];
    if (!cpuhp_on()) return;
    if (!a->fresh) a->fresh = (CpuState *)calloc(1, sizeof *a->fresh);
    if (a->fresh && !cpu_state_get(i, a->fresh)) { free(a->fresh); a->fresh = NULL; }
    /* SPEC_CTRL 0: some hosts refuse to write it back, and it is what the
     * guest sets for itself when it starts the CPU */
    uint32_t n = 0;
    for (uint32_t k = 0; a->fresh && k < a->fresh->nmsr; k++) {
        if (a->fresh->msr_idx[k] == 0x48 && !a->fresh->msr_val[k]) continue;
        a->fresh->msr_idx[n] = a->fresh->msr_idx[k];
        a->fresh->msr_val[n++] = a->fresh->msr_val[k];
    }
    if (a->fresh) a->fresh->nmsr = n;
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
 * vm_create() can put them back in a fresh VM. A read-only one
 * (HV_MAP_READONLY) is a KVM_MEM_READONLY slot: the guest's writes to it
 * come back as KVM_EXIT_MMIO, to the bus. */
static struct { void *host; uint64_t gpa, size; int ro; } hv_maps[4];
static int kvm_readonly_mem(void)
{
    static int has = -1;
    int fd = vm_fd >= 0 ? vm_fd : kvm_fd;
    if (has < 0 && fd >= 0) has = kioctl(fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_READONLY_MEM) > 0;
    return has > 0;
}
static int hv_map_apply(int id, uint64_t size)
{
    struct kvm_userspace_memory_region m = {
        .slot = (uint32_t)(8 + id), .flags = hv_maps[id].ro ? KVM_MEM_READONLY : 0,
        .guest_phys_addr = hv_maps[id].gpa, .memory_size = size,
        .userspace_addr = (uint64_t)(uintptr_t)hv_maps[id].host };
    if (kioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &m) == 0) return 1;
    fprintf(stderr, "vslop: cannot map device memory at 0x%llX: %s\n", (unsigned long long)m.guest_phys_addr, strerror(errno));
    return 0;
}
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size)
{
    int ro = (id & HV_MAP_READONLY) != 0;
    id &= ~HV_MAP_READONLY;
    if (id < 0 || id >= 4) return 0;
    if (vm_fd >= 0 && hv_maps[id].size) hv_map_apply(id, 0);   /* remove the old place */
    hv_maps[id].host = host; hv_maps[id].gpa = gpa; hv_maps[id].size = size; hv_maps[id].ro = ro;
    if (!size) return 1;
    if (ro && (vm_fd >= 0 || kvm_fd >= 0) && !kvm_readonly_mem()) { hv_maps[id].size = 0; return 0; }
    if (vm_fd < 0) return 1;
    if (hv_map_apply(id, size)) return 1;
    hv_maps[id].size = 0;
    return 0;
}
/* Memory added while the guest runs (-mem-max, dev/dev_virtio_mem.h): one
 * RAM slot for each block that is there, KVM_HOT_SLOT + its number. KVM
 * takes slots in and out while vCPUs run (it waits until none uses the old
 * set). The host range is reserved whole without memory; pages appear as
 * the guest touches them and go back with MADV_DONTNEED, which also makes
 * them read as zeroes next time. */
#define KVM_HOT_SLOT 64u
static int meminfo_fd = -1;
static uint8_t *kvm_hot_reserve(uint64_t bytes, uint64_t end, uint32_t blocks, char *why, size_t whyn)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    unsigned bits = __get_cpuid(0x80000008u, &a, &b, &c, &d) ? a & 0xFF : 36;
    if (bits < 52 && end > 1ull << bits)
        return snprintf(why, whyn, "the processor's %u address bits do not reach that far", bits), NULL;
    int slots = kioctl(kvm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_NR_MEMSLOTS);
    if (slots < (int)(KVM_HOT_SLOT + blocks)) return snprintf(why, whyn, "this KVM has too few memory slots (%d)", slots), NULL;
    const uint64_t pg = 2ull << 20;
    uint8_t *p = mmap(NULL, bytes + pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return snprintf(why, whyn, "no address space for it: %s", strerror(errno)), NULL;
    p = (uint8_t *)(uintptr_t)mp_align_up((uintptr_t)p, pg);
    if (mem_pages.large) madvise(p, bytes, MADV_HUGEPAGE);
    meminfo_fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);   /* before the sandbox */
    return p;
}
static int kvm_hot_set(uint32_t idx, uint8_t *host, uint64_t gpa, uint64_t size)
{
    struct kvm_userspace_memory_region m = {
        .slot = KVM_HOT_SLOT + idx, .guest_phys_addr = gpa, .memory_size = size, .userspace_addr = (uint64_t)(uintptr_t)host };
    if (kioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &m) == 0) return 1;
    vlog(LOG_WARN, "KVM: guest memory at 0x%llX %s: %s", (unsigned long long)gpa, size ? "not added" : "not removed", strerror(errno));
    return 0;
}
static int kvm_hot_plug(uint32_t idx, uint8_t *host, uint64_t gpa, uint64_t n) { return kvm_hot_set(idx, host, gpa, n); }
static int kvm_hot_unmap(uint32_t idx, uint64_t gpa, uint64_t n) { (void)n; return vm_fd < 0 || kvm_hot_set(idx, NULL, gpa, 0); }
static void kvm_hot_release(uint8_t *host, uint64_t n)
{
    if (madvise(host, n, MADV_DONTNEED) == 0) return;
    log_once(LOG_WARN, "madvise(MADV_DONTNEED): %s: memory taken from the guest is cleared, not given back", strerror(errno));
    memset(host, 0, n);   /* the next plug must not show it */
}
static uint64_t kvm_hot_avail(void)
{
    char b[512];
    ssize_t n = meminfo_fd < 0 ? -1 : pread(meminfo_fd, b, sizeof b - 1, 0);
    if (n <= 0) return 0;
    b[n] = 0;
    const char *p = strstr(b, "MemAvailable:");
    return p ? (uint64_t)strtoull(p + 13, NULL, 10) << 10 : 0;
}
static const VmemPlat kvm_vmem = { kvm_hot_reserve, kvm_hot_plug, kvm_hot_unmap, kvm_hot_release, kvm_hot_avail };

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
    if (!vm_opts.noapic && kioctl(vm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_SPLIT_IRQCHIP) > 0) {
        struct kvm_enable_cap cap = { .cap = KVM_CAP_SPLIT_IRQCHIP, .args = { IOAPIC_PINS } };
        if (kioctl(vm_fd, KVM_ENABLE_CAP, &cap) == 0) g_apic = 1;
    }
    if (!g_apic && g_ncpu > 1) {
        fprintf(stderr, "vslop: more than one CPU needs the APIC; running with one\n");
        g_ncpu = 1;
        g_cpu_max = 0;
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

    hyperv_settle(vcpu_fd);   /* before any CPU's CPUID: what -hyperv gives */
    if (vm_opts.hyperv) snap_hv_ops = &hyperv_snap_ops;
    cpuid_set(vcpu_fd, 0);
    hyperv_vcpu(vcpu_fd);
    kvm_nest_init(vcpu_fd);   /* after CPUID: VMX/SVM known */
    if (vm_opts.nested) snap_nest_ops = &kvm_nest_ops;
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
    doorbell_vm_ready();   /* ioeventfds for the queue notify registers placed so far */
    for (int i = 1; i < g_ncpu; i++) if (cpu_on(i)) ap_start(i);
}
void vm_destroy(void)
{
    if (vcpu_fd < 0) return;
    for (int i = 1; i < g_ncpu; i++) if (cpu_on(i)) ap_stop(i);
    for (int i = 1; i < 64; i++) ap_free(i);
    doorbell_vm_gone();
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
static volatile int main_th_set;   /* main_th holds it (gpu3d_kick() may run before) */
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
/* Queued 3D work has run (host_gpu3d.c's thread): CPU 0 out of KVM_RUN, so
 * machine_poll() hands the fenced answers back. Without it they waited for
 * CPU 0's next wake: 9 ms on average for each fence (vslbench64's
 * gpu3d_submit_rt under KVM, 2026-12-26). No lock: the renderer's thread
 * must not wait for a CPU thread that may be waiting for it (vslop.c's
 * kick_try() on Windows). */
static void gpu3d_kick(void)
{
    if (main_th_set) pthread_kill(main_th, SIGALRM);
}
void ctl_plat_kick(int all)
{
    LOCK();   /* the CPU threads exist as long as the VM, and machine_reset() holds the lock while it replaces them */
    if (vcpu_fd >= 0) {
        pthread_kill(main_th, SIGALRM);   /* on_alarm(): out of KVM_RUN, or straight out of the next one */
        if (all) for (int i = 1; i < g_ncpu; i++) if (cpu_on(i)) pthread_kill(aps[i].th, SIGUSR1);
    }
    UNLOCK();
}

/* ------------------------------------------------- GDB stub (gdbstub.h)
 * Called on the CPU's own thread (vCPU ioctls belong there). */
static int gdb_fd(int cpu) { return cpu == 0 ? vcpu_fd : cpu > 0 && cpu < g_ncpu && aps[cpu].made ? aps[cpu].fd : -1; }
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
/* -nested's snapshots (format 7, core/snap_fmt.h): the state of a
 * hypervisor running in the guest. KVM keeps it apart from the registers -
 * VMX: the VMXON region and the current VMCS (vmcs12), SVM: GIF and, with a
 * nested guest running, its VMCB and the guest hypervisor's own registers
 * (vmcb01's save area) - and hands it over as struct kvm_nested_state
 * (KVM_GET_NESTED_STATE / KVM_SET_NESTED_STATE, KVM_CAP_NESTED_STATE: the
 * largest size; Linux 4.19 for VMX, 5.10 for SVM). Besides it the MSRs
 * SNAP_NEST_MSRS (FEATURE_CONTROL; VM_CR, VM_HSAVE_PA), which QEMU keeps
 * with the other MSRs. Order on a set, as QEMU's kvm_arch_put_registers():
 * FEATURE_CONTROL first, the system registers (EFER.SVME on: KVM requires
 * it for SVM state), the nested state, then the general registers (a
 * nested guest's RIP/RSP come from its VMCS when VMX state is set) and
 * the rest. Before that the CPU leaves VMX operation and any nested guest
 * (an "off" state: VMX vmxon_pa = -1, SVM only GIF set), so the system
 * registers of any snapshot can be set whatever the CPU did before. */
static int kvm_nest_max;            /* KVM_CAP_NESTED_STATE with -nested; 0: none (or no -nested) */
static int kvm_nest_fmt = -1;       /* this host's format: KVM_STATE_NESTED_FORMAT_VMX or _SVM */
static char kvm_nest_why[160];      /* why the last read failed (snapshot refusal) */
static void kvm_nest_init(int fd)
{
    if (!vm_opts.nested) return;
    int m = kioctl(kvm_fd, KVM_CHECK_EXTENSION, (void *)(uintptr_t)KVM_CAP_NESTED_STATE);
    if (m < (int)sizeof(struct kvm_nested_state)) return;
    struct kvm_nested_state h;
    memset(&h, 0, sizeof h);
    h.size = sizeof h;
    /* header only: E2BIG when the state is bigger, which still fills in the format */
    if (kioctl(fd, KVM_GET_NESTED_STATE, &h) < 0 && errno != E2BIG) return;
    kvm_nest_fmt = h.format;
    kvm_nest_max = m;
}
static int kvm_nest_can(char *why, size_t n)
{
    if (kvm_nest_max > 0 && !kvm_nest_why[0]) return 1;
    snprintf(why, n, "%s", kvm_nest_why[0] ? kvm_nest_why
                                         : "this KVM cannot save its state (KVM_CAP_NESTED_STATE: Linux 4.19 or later "
                                           "with Intel, 5.10 with AMD)");
    return 0;
}
/* The nested state as KVM gives it, into buf (cap bytes). 1 = read. */
static int kvm_nest_raw_get(int fd, uint8_t *buf, uint32_t cap, uint32_t *len)
{
    struct kvm_nested_state *ns = (struct kvm_nested_state *)buf;
    memset(buf, 0, cap);
    ns->size = cap;
    if (kioctl(fd, KVM_GET_NESTED_STATE, ns) < 0 || ns->size > cap || ns->size < sizeof *ns) return 0;
    *len = ns->size;
    return 1;
}
/* KVM_SET_NESTED_STATE: the state in buf, or with buf NULL the "off" one
 * of this host's format. 1 = taken. */
static int kvm_nest_raw_set(int fd, const uint8_t *buf, uint32_t len)
{
    struct kvm_nested_state off;
    if (!buf) {
        memset(&off, 0, sizeof off);
        off.format = (uint16_t)kvm_nest_fmt;
        off.size = sizeof off;
        if (kvm_nest_fmt == KVM_STATE_NESTED_FORMAT_VMX) off.hdr.vmx.vmxon_pa = off.hdr.vmx.vmcs12_pa = ~0ull;
        else off.flags = KVM_STATE_NESTED_GIF_SET;
        buf = (const uint8_t *)&off;
        len = sizeof off;
    }
    uint8_t *a = (uint8_t *)malloc(len);   /* aligned for the struct (the snapshot's copy need not be) */
    if (!a) return 0;
    memcpy(a, buf, len);
    int ok = kioctl(fd, KVM_SET_NESTED_STATE, a) == 0;
    free(a);
    return ok;
}
/* This CPU's nested MSRs and, when its hypervisor holds state (VMX on, SVM
 * on, a nested guest running), the nested state into s; s's registers
 * are already read. A failed read leaves it out and says why: the save is
 * then refused if the CPU has VMX or SVM on (snap_virt_refused()). */
static void kvm_nest_get(int cpu, int fd, struct CpuState *s)
{
    s->nx_n = 0; s->nest_n = 0;
    if (kvm_nest_max <= 0) return;
    for (int i = 0; i < SNAP_NEST_NMSRS; i++) {
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1; m.e.index = SNAP_NEST_MSRS[i];
        if (kioctl(fd, KVM_GET_MSRS, &m) == 1) snap_nx_put(s, m.e.index, m.e.data);   /* the other vendor's: not there */
    }
    uint32_t cap = kvm_nest_max < SNAP_NEST_MAX ? (uint32_t)kvm_nest_max : SNAP_NEST_MAX, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf || !kvm_nest_raw_get(fd, buf, cap, &len)) {
        snprintf(kvm_nest_why, sizeof kvm_nest_why, "KVM did not give its state (CPU %d, KVM_GET_NESTED_STATE: %s)", cpu,
                 buf ? strerror(errno) : "out of memory");
        free(buf);
        return;
    }
    const struct kvm_nested_state *ns = (const struct kvm_nested_state *)buf;
    int held = (ns->flags & KVM_STATE_NESTED_GUEST_MODE) || (s->cr4 & (1ull << 13)) || (s->efer & (1ull << 12)) ||
               (ns->format == KVM_STATE_NESTED_FORMAT_VMX && ns->hdr.vmx.vmxon_pa != ~0ull);
    if (held) { memcpy(s->nest, buf, len); s->nest_n = len; }
    kvm_nest_why[0] = 0;
    free(buf);
}
/* The nested MSRs in s, in SNAP_NEST_MSRS' order. 1 = all taken. */
static int kvm_nest_msrs_set(int cpu, int fd, const struct CpuState *s)
{
    for (int i = 0; i < SNAP_NEST_NMSRS; i++) {
        uint64_t v;
        if (!snap_nx_find(s, SNAP_NEST_MSRS[i], &v)) continue;
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1; m.e.index = SNAP_NEST_MSRS[i]; m.e.data = v;
        if (kioctl(fd, KVM_SET_MSRS, &m) != 1) {
            fprintf(stderr, "vslop: snapshot: CPU %d: KVM refused MSR %08X = %016llX\n", cpu, SNAP_NEST_MSRS[i], (unsigned long long)v);
            return 0;
        }
    }
    return 1;
}
/* s's system registers over sr (which keeps its APIC base and CR8 unless
 * told otherwise). */
static void kvm_sregs_from(struct kvm_sregs *sr, const struct CpuState *s, int with_apic)
{
    sr->cr0 = s->cr0; sr->cr2 = s->cr2; sr->cr3 = s->cr3; sr->cr4 = s->cr4; sr->efer = s->efer;
    if (with_apic) sr->cr8 = s->cr8;
    struct kvm_segment *sg[6] = { &sr->cs, &sr->ss, &sr->ds, &sr->es, &sr->fs, &sr->gs };
    for (int i = 0; i < 6; i++) kvm_seg_from(sg[i], s->seg[i].selector, s->seg[i].attrib, s->seg[i].limit, s->seg[i].base);
    kvm_seg_from(&sr->ldt, s->ldtr.selector, s->ldtr.attrib, s->ldtr.limit, s->ldtr.base);
    kvm_seg_from(&sr->tr, s->tr.selector, s->tr.attrib, s->tr.limit, s->tr.base);
    sr->gdt.base = s->gdtr_base; sr->gdt.limit = s->gdtr_limit;
    sr->idt.base = s->idtr_base; sr->idt.limit = s->idtr_limit;
    uint64_t abase;
    if (with_apic && snap_msr_find(s, 0x1B, &abase)) sr->apic_base = abase;
    memset(sr->interrupt_bitmap, 0, sizeof sr->interrupt_bitmap);   /* the events say what is pending */
}
static void kvm_regs_from(struct kvm_regs *g, const struct CpuState *s)
{
    memset(g, 0, sizeof *g);
    g->rax = s->gpr[0]; g->rcx = s->gpr[1]; g->rdx = s->gpr[2]; g->rbx = s->gpr[3];
    g->rsp = s->gpr[4]; g->rbp = s->gpr[5]; g->rsi = s->gpr[6]; g->rdi = s->gpr[7];
    g->r8 = s->gpr[8]; g->r9 = s->gpr[9]; g->r10 = s->gpr[10]; g->r11 = s->gpr[11];
    g->r12 = s->gpr[12]; g->r13 = s->gpr[13]; g->r14 = s->gpr[14]; g->r15 = s->gpr[15];
    g->rip = s->rip; g->rflags = s->rflags | 2;
}
/* The part of a set that the nested state depends on, in the order above:
 * nested MSRs, "off", the general and system registers, the nested state,
 * the general registers again. sr: the CPU's system registers now, which
 * s's are written over (with_apic 0: its APIC base and CR8 kept - the
 * trial below, which must not touch the local APIC). 1 = KVM took it all. */
static int kvm_nest_core_set(int cpu, int fd, const struct CpuState *s, struct kvm_sregs sr, int with_apic)
{
    struct kvm_regs g;
    kvm_regs_from(&g, s);
    kvm_sregs_from(&sr, s, with_apic);
    if (!kvm_nest_msrs_set(cpu, fd, s) || !kvm_nest_raw_set(fd, NULL, 0)) return 0;
    if (kioctl(fd, KVM_SET_REGS, &g) < 0 || kioctl(fd, KVM_SET_SREGS, &sr) < 0) return 0;
    if (s->nest_n && (!kvm_nest_raw_set(fd, s->nest, s->nest_n) || kioctl(fd, KVM_SET_REGS, &g) < 0)) return 0;
    return 1;
}
/* snap_nest_ops->try_set: a load, before anything changes. The CPU's state
 * now - registers, nested MSRs and nested state, events, run state - is
 * read; s's nested state set the way a load sets it (but leaving the
 * local APIC alone); then the state read put back the same way. KVM
 * changes no guest RAM for any of it but one thing: leaving a VMX
 * operation writes the guest hypervisor's current VMCS back to its own
 * page, as the processor may at any time. If putting it back fails, the
 * machine is marked crashed (reset it). */
static int kvm_nest_try(int cpu, const struct CpuState *s, char *why, size_t n)
{
    int fd = gdb_fd(cpu);
    if (!s->nest_n) return 1;
    if (fd < 0 || kvm_nest_max <= 0) {
        snprintf(why, n, "this KVM cannot set the state of a hypervisor in the guest (KVM_CAP_NESTED_STATE)");
        return 0;
    }
    struct CpuState *cur = (struct CpuState *)calloc(1, sizeof *cur);
    struct kvm_regs g;
    struct kvm_sregs sr;
    struct kvm_vcpu_events ev;
    struct kvm_mp_state mp;
    uint32_t cap = kvm_nest_max < SNAP_NEST_MAX ? (uint32_t)kvm_nest_max : SNAP_NEST_MAX, len = 0;
    memset(&ev, 0, sizeof ev);
    if (!cur || kioctl(fd, KVM_GET_REGS, &g) < 0 || kioctl(fd, KVM_GET_SREGS, &sr) < 0 ||
        kioctl(fd, KVM_GET_VCPU_EVENTS, &ev) < 0 || kioctl(fd, KVM_GET_MP_STATE, &mp) < 0 ||
        !kvm_nest_raw_get(fd, cur->nest, cap, &len)) {
        snprintf(why, n, "CPU %d's state could not be read to try the snapshot's (%s)", cpu, strerror(errno));
        free(cur);
        return 0;
    }
    cur->nest_n = len;
    const uint64_t q[16] = { g.rax, g.rcx, g.rdx, g.rbx, g.rsp, g.rbp, g.rsi, g.rdi,
                             g.r8, g.r9, g.r10, g.r11, g.r12, g.r13, g.r14, g.r15 };
    memcpy(cur->gpr, q, sizeof q);
    cur->rip = g.rip; cur->rflags = g.rflags;
    cur->cr0 = sr.cr0; cur->cr2 = sr.cr2; cur->cr3 = sr.cr3; cur->cr4 = sr.cr4; cur->efer = sr.efer;
    const struct kvm_segment *sg[6] = { &sr.cs, &sr.ss, &sr.ds, &sr.es, &sr.fs, &sr.gs };
    for (int i = 0; i < 6; i++) {
        cur->seg[i].selector = sg[i]->selector; cur->seg[i].limit = sg[i]->limit;
        cur->seg[i].base = sg[i]->base; cur->seg[i].attrib = kvm_seg_attrib(sg[i]);
    }
    cur->ldtr.selector = sr.ldt.selector; cur->ldtr.limit = sr.ldt.limit; cur->ldtr.base = sr.ldt.base; cur->ldtr.attrib = kvm_seg_attrib(&sr.ldt);
    cur->tr.selector = sr.tr.selector; cur->tr.limit = sr.tr.limit; cur->tr.base = sr.tr.base; cur->tr.attrib = kvm_seg_attrib(&sr.tr);
    cur->gdtr_base = sr.gdt.base; cur->gdtr_limit = (uint16_t)sr.gdt.limit;
    cur->idtr_base = sr.idt.base; cur->idtr_limit = (uint16_t)sr.idt.limit;
    for (int i = 0; i < SNAP_NEST_NMSRS; i++) {
        struct { struct kvm_msrs h; struct kvm_msr_entry e; } m;
        memset(&m, 0, sizeof m);
        m.h.nmsrs = 1; m.e.index = SNAP_NEST_MSRS[i];
        if (kioctl(fd, KVM_GET_MSRS, &m) == 1) snap_nx_put(cur, m.e.index, m.e.data);
    }
    int ok = kvm_nest_core_set(cpu, fd, s, sr, 0);
    int err = errno;
    int back = kvm_nest_core_set(cpu, fd, cur, sr, 0) && kioctl(fd, KVM_SET_VCPU_EVENTS, &ev) == 0 &&
               kioctl(fd, KVM_SET_MP_STATE, &mp) == 0;
    free(cur);
    if (cpu == 0) flags_stale = 1;
    if (!ok) snprintf(why, n, "KVM refused the state of the hypervisor that ran in the guest (CPU %d: %s)", cpu, strerror(err));
    if (!back) {
        crash("snapshot load: CPU %d could not be put back after trying the snapshot's nested state", cpu);
        return 0;
    }
    return ok;
}
static const SnapNestOps kvm_nest_ops = { kvm_nest_can, kvm_nest_try };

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
        if (kioctl(fd, KVM_GET_MSRS, &m) == 1)
            snap_msr_add(s, m.e.index, m.e.index == 0x10 ? m.e.data - kvm_tsc_since(fd) : m.e.data);   /* as of the moment */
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
    if (!hyperv_msrs_get(cpu, fd, s)) return 0;
    kvm_nest_get(cpu, fd, s);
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
    struct kvm_sregs sr;
    if (kioctl(fd, KVM_GET_SREGS, &sr) < 0) return 0;
    if (s->plat == SNAP_PLAT_KVM && kvm_nest_max > 0) {   /* -nested: the order above (nested MSRs, off, registers, nested state) */
        if (!kvm_nest_core_set(cpu, fd, s, sr, 1)) {
            fprintf(stderr, "vslop: snapshot: CPU %d: KVM refused the nested state: %s\n", cpu, strerror(errno));
            return 0;
        }
    } else {
        struct kvm_regs g;
        kvm_regs_from(&g, s);
        if (kioctl(fd, KVM_SET_REGS, &g) < 0) return 0;
        kvm_sregs_from(&sr, s, 1);
        if (kioctl(fd, KVM_SET_SREGS, &sr) < 0) return 0;
    }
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
            if (m.e.index == 0x10) m.e.data += kvm_tsc_since(fd);   /* to stand as of the moment */
            if (kioctl(fd, KVM_SET_MSRS, &m) != 1)
                fprintf(stderr, "vslop: snapshot: CPU %d: KVM refused MSR %08x\n", cpu, s->msr_idx[i]);
        }
        if (!hyperv_msrs_set(cpu, fd, s)) return 0;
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
    if (kioctl(fd, KVM_SET_GUEST_DEBUG, &g) < 0)
        log_once(LOG_ERR, "gdb: KVM_SET_GUEST_DEBUG failed: %s", strerror(errno));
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
        if (machine_bios_trap_ok(k_sregs.cr0, k_sregs.cs.base) && r.rip >= 0x100 && r.rip < 0x900) {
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

/* Where CPU 0's loop is, for the -timeout watchdog (timeout_watchdog()):
 * written by CPU 0 only, read by the watchdog without the lock (a stale
 * value just makes the report a moment old). */
enum { LP_POLL, LP_CTL, LP_MACHINE, LP_INJECT, LP_RUN, LP_EXIT, LP_END };
static const char *const lp_names[] = { "host_poll", "control point", "machine_poll", "inject", "KVM_RUN", "exit handler", "ended" };
static volatile int lp_phase;
static volatile uint64_t lp_poll_ns, lp_passes, lp_runs, lp_eintr;

static void wake_arm(void)
{
    uint64_t now = host_ns(), pit = timer_next_at(), at = wake_at;
    if (at <= now) at = now + (now - port61_read_at < 1000000ULL ? 60000000ULL : net_active() || usb_pass_active() ? 1000000ULL : 10000000ULL);
    if (pit && pit < at) at = pit > now ? pit : now + 1;
    uint64_t nat = net_next_at();   /* a NAT timer (net_user.h) */
    if (nat && nat < at) at = nat > now ? nat : now + 1;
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
    lp_poll_ns = now;   /* the watchdog: the loop reached the timeout check */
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

/* ------------------------------------------------ the -timeout watchdog
 * host_poll() ends the run at -timeout, but only if CPU 0's loop gets
 * there: a loop stuck elsewhere (KVM_RUN never woken, a device waiting
 * forever) would run on with no end (2026-12-19: 27 minutes in a test).
 * This thread does not rely on the loop: 5 s after the timeout it says
 * where the loop is and wakes CPU 0 once (a lost wake-up then ends the run
 * at the timeout as usual); 10 s after it (2 minutes while a control
 * request such as snapshot save runs) it ends vslop with exit code 3.
 * VSLOP_DEBUG=loop: the same line once a second. No lock: CPU 0 may hold
 * it for good. */
static volatile atom_t lp_done;   /* CPU 0's loop has ended: nothing to watch */
static void lp_report(const char *what, uint64_t now)
{
    struct itimerspec its;
    double left = -1;
    if (timer_gettime(wake_timer, &its) == 0)
        left = (double)its.it_value.tv_sec * 1e3 + (double)its.it_value.tv_nsec / 1e6;
    struct kvm_run *r = run;
    uint64_t pn = lp_poll_ns, wa = wake_at;
    fprintf(stderr, "\nvslop: %s: %.1f s run; CPU 0 in %s, last at the timeout check %.2f s ago; "
            "%llu passes, %llu KVM_RUN (%llu interrupted); wake timer due in %.1f ms (0: not armed; wake_at %+.1f ms), "
            "immediate_exit %d, exit reason %u; keys typed %zu of %zu\n",
            what, (double)(now - t_start) / 1e9, lp_names[lp_phase < LP_END ? lp_phase : LP_END],
            pn ? (double)(now - pn) / 1e9 : -1.0, (unsigned long long)lp_passes, (unsigned long long)lp_runs,
            (unsigned long long)lp_eintr, left,
            wa ? ((double)wa - (double)now) / 1e6 : 0.0, r ? r->immediate_exit : -1, r ? r->exit_reason : 0u,
            g_key_pos, g_keys_len);
}
static void timeout_watchdog(void *arg)
{
    (void)arg;
    int seen = 0, dbg = 0, kicked = 0;
    for (;;) {
        host_sleep_ms(1000);
        if (lp_done) return;
        uint64_t t0 = t_start, now = host_ns();
        if (!t0) continue;
        double over = (double)(now - t0) / 1e9 - g_timeout;
        if (debug_on("loop", &seen, &dbg)) lp_report("VSLOP_DEBUG=loop", now);
        if (over >= 5 && !kicked) {
            kicked = 1;
            lp_report("-timeout: the run did not stop at the timeout (watchdog); waking CPU 0", now);
            pthread_kill(main_th, SIGALRM);
        }
        if (over >= (lp_phase == LP_CTL ? 120 : 10)) {
            lp_report("-timeout: the run still did not stop (watchdog); ending vslop", now);
            _exit(3);
        }
    }
}

/* ------------------------------------------------------------------ main */
/* vslop's own folder, or NULL */
static const char *exe_dir(void)
{
    static char p[4096 + 32];
    ssize_t n = readlink("/proc/self/exe", p, 4096);
    if (n <= 0 || n >= 4096) return NULL;
    p[n] = 0;
    char *s = strrchr(p, '/');
    if (!s) return NULL;
    *s = 0;
    return p;
}
/* -guest-tools without FILE: vslop-tools.iso in vslop's own folder. */
static const char *guest_tools_default(void)
{
    static char p[4096 + 32];
    const char *d = exe_dir();
    if (!d) return "vslop-tools.iso";
    snprintf(p, sizeof p, "%s/vslop-tools.iso", d);
    return p;
}

/* The options only this build has (core/options.h has the shared ones). */
static int batch;
static const char *screenshot, *display;

static int kvm_option(int argc, char **argv, int *i, int *rc)
{
    const char *a = argv[*i];
    const char *v = *i + 1 < argc ? argv[*i + 1] : NULL;   /* the value, for options that take one */
    if (!strcmp(a, "-create") && *i + 2 < argc) {   /* NAME.vdi: a growing VDI, as the Windows build */
        long long mb = atoll(argv[*i + 2]);
        if (mb <= 0 || mb > (1ll << 40)) die("-create: size in MB must be a positive number, not \"%s\"", argv[*i + 2]);
        if (vhdx_is_name(argv[*i + 1])) {
            char err[600];
            if (!vhdx_create_file(argv[*i + 1], (uint64_t)mb << 20, err, sizeof err)) die("-create: %s", err);
            printf("created %s (%lld MB, a growing VHDX image)\n", argv[*i + 1], mb);
        } else if (vdi_is_name(argv[*i + 1])) {
            char err[600];
            if (!vdi_create_blank(argv[*i + 1], mb, err, sizeof err)) die("-create: %s", err);
            printf("created %s (%lld MB, a growing VDI image)\n", argv[*i + 1], mb);
        } else {
            int f = open(argv[*i + 1], O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (f < 0) die("cannot create %s: %s", argv[*i + 1], strerror(errno));
            if (ftruncate(f, (off_t)mb * 1024 * 1024) < 0) { int e = errno; close(f); unlink(argv[*i + 1]); die("ftruncate: %s", strerror(e)); }
            close(f);
            printf("created %s (%lld MB)\n", argv[*i + 1], mb);
        }
        *rc = 0;
        return 1;
    }
    if (!strcmp(a, "-batch")) { batch = 1; return 1; }
    if (!strcmp(a, "-trace")) { g_trace = 1; g_bios_fast = 0; return 1; }  /* a trace should show every call */
    if (!strcmp(a, "-iotrace")) { g_iotrace = 1; return 1; }
    if (a[0] != '-' && !vm_opts.fda) { vm_opts.fda = a; return 1; }  /* bare image name = floppy, as the old harness took it */
    if (!v) return 0;   /* the rest take a value */
    if (!strcmp(a, "-keys")) { g_keys = unescape(v, &g_keys_len); batch = 1; }
    else if (!strcmp(a, "-expect")) { g_expect = v; batch = 1; }
    else if (!strcmp(a, "-waitfor")) { g_waitfor = v; batch = 1; }
    else if (!strcmp(a, "-failon")) { g_failon = v; batch = 1; }
    else if (!strcmp(a, "-timeout")) { g_timeout = atof(v); batch = 1; }
    else if (!strcmp(a, "-settle")) g_settle_ns = (uint64_t)atoi(v) * 1000000ULL;
    else if (!strcmp(a, "-screenshot")) screenshot = v;
    else if (!strcmp(a, "-display")) {
        display = v;
        if (!strcmp(display, "none")) display = "term";   /* no window: as the Windows build's -display none */
        if (strcmp(display, "sdl") && strcmp(display, "term")) die("-display: sdl, term or none");
    }
    else if (!strcmp(a, "-close")) {
        int c = close_parse(v);
        if (c == CLOSE_BACKGROUND) die("-close background: the Linux window has no notification area to come back from; use -display none");
        if (c < 0) die("-close: ask, shutdown or poweroff (background: Windows only)");
#ifdef HAVE_SDL2
        sdl_close_mode = c;
#endif
    }
    else if (!strcmp(a, "-menu")) {   /* the Windows window's menu bar; the SDL window has none (vm.cfg's "menu" is shared) */
        if (strcmp(v, "auto") && strcmp(v, "always")) die("-menu: auto or always");
    }
    else if (!strcmp(a, "-host-key")) {   /* the SDL window's host key (ui_vmwin.h) */
        if (ui_hostkey_set(v) < 0) die("-host-key %s: one of %s", v, ui_hostkey_choices());
        if (ui_hostkey_warning()) fprintf(stderr, "vslop: warning: host key %s\n", ui_hostkey_warning());
    }
    else if (!strcmp(a, "-accel")) {
        if (strcmp(v, "kvm") && strcmp(v, "auto")) die("-accel %s is not available in the Linux build (only kvm)", v);
    }
    else return 0;
    ++*i;   /* past the value */
    return 1;
}

static const OptDef *const kvm_tables[] = { opts_machine, opts_ctl, NULL };
/* What this build was linked with (-version's "features:" line). */
#ifdef VSLOP_TPM
#define FEAT_TPM " tpm"
#else
#define FEAT_TPM ""
#endif
#ifdef HAVE_SDL2
#define FEAT_SDL " sdl"
#else
#define FEAT_SDL ""
#endif
#ifdef SANDBOX_DEBUG
#define FEAT_SBXDBG " sandbox-debug"   /* make SANDBOX_DEBUG=1: the sandbox's log mode is built in */
#else
#define FEAT_SBXDBG ""
#endif
/* the Windows build's own options (vslop.c win_option()) */
static const char *const kvm_other_opts[] = { "-attach", "-attach-owner", "-gditext", "-service", "-service-timeout", "-hcs-cert", NULL };
static const OptPlat kvm_plat = {
    .other_opts = kvm_other_opts,
    .other_name = "vslop's Windows build",
    .version = "vslop " VSLOP_VERSION " (Linux/KVM)",
    .built = VSLOP_BUILD_DATE,
    .features = FEAT_TPM FEAT_SDL FEAT_SBXDBG,
    .head = "vslop " VSLOP_VERSION " - vslop's machine on Linux/KVM, in a terminal\n\n"
            "  vslop [-m MB] [-hda disk.img] [-fda floppy.img] [-cdrom disc.iso] [-boot cda]\n"
            "            [-keys STRING] [-expect STRING] [-timeout SEC] [-settle MS] [-batch] [-trace]\n"
            "  vslop -kernel bzImage [-initrd FILE] [-append \"CMDLINE\"] [-m MB]\n",
    .help = "  -accel    hypervisor to use: kvm (the only one on Linux; whp on Windows)\n"
            "  -trace    log every BIOS call the guest makes to stderr (implies -nofast)\n"
            "  -iotrace  log every port access to stderr\n"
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
            "            Window: the host key (Right Ctrl) + R reset (twice), P pause, V types the\n"
            "            clipboard, F full screen, Home lists the rest; alone: release the mouse\n"
            "  -close C  the window's close button: ask (default: the first press is the guest's\n"
            "            power button, a second turns the VM off), shutdown (the power button\n"
            "            only) or poweroff (at once)\n"
            "  -menu M   auto or always: the Windows window's menu bar (accepted here: no menu bar)\n"
            "  -host-key K  the window's host key instead of Right Ctrl: rctrl, win (the Windows\n"
            "            key), ralt+rshift (both held), ralt, menu (the context-menu key),\n"
            "            scrolllock, rshift (not advised: capitals run shortcuts), lctrl or lalt\n",
    .tables = kvm_tables,
    .option = kvm_option,
    .guest_tools_default = guest_tools_default,
    .exe_dir = exe_dir,
};

/* main()'s steps, in order. */

/* -kernel/-bios: load it; their console is COM1 on this terminal. */
static void boot_setup(void)
{
    if (vm_opts.kernel) {
        linux_setup(vm_opts.kernel, vm_opts.initrd, vm_opts.append, vm_opts.ram_given);
        g_serial = 1; com1_tx = serial_tx;
    }
    if (vm_opts.bios) { fw_load(vm_opts.bios); g_serial = 1; com1_tx = serial_tx; }   /* firmware console: serial for now */
    if (ram_size < (2u << 20)) die("-m must be at least 2 MB");
}

/* ------------------------------------------- doorbells (core/doorbell.h)
 * Each virtio queue's notify register is a KVM ioeventfd: the guest's
 * write completes inside KVM, which signals an eventfd, and the vCPU goes
 * on without an exit to vslop. kdb_thread() waits on them all and runs the
 * notifications under the device lock. The eventfds and the thread are
 * made before the sandbox applies (no eventfd2 later); KVM_IOEVENTFD is a
 * KVM ioctl the sandbox allows. Any write size matches where KVM can
 * (KVM_CAP_IOEVENTFD_ANY_LENGTH), else 2 bytes (what Linux, OVMF and
 * virtio-win write); other sizes exit as before. VSLOP_DEBUG=nofast at
 * start: none armed. */
static int kdb_efd[DOORBELL_MAX];
static int kdb_wake_fd = -1;
static __thread int kdb_self;   /* this is the doorbell thread */
static int kdb_any_len;
static int kdb_have;     /* KVM has ioeventfds: the doorbell platform is set */
static int kdb_sealed;   /* the thread's set of eventfds is fixed: no more slots */
static int kdb_nofast(void)
{
    static int seen, on;
    return debug_on("nofast", &seen, &on);
}
static int kdb_create(int slot)
{
    if (kdb_sealed) return 0;
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return 0;
    kdb_efd[slot] = fd;
    return 1;
}
static int kdb_ioeventfd(int slot, uint64_t gpa, int deassign)
{
    struct kvm_ioeventfd e;
    memset(&e, 0, sizeof e);
    e.addr = gpa;
    e.len = kdb_any_len ? 0 : 2;
    e.fd = kdb_efd[slot];
    e.flags = deassign ? KVM_IOEVENTFD_FLAG_DEASSIGN : 0;
    return kioctl(vm_fd, KVM_IOEVENTFD, &e) == 0;
}
static int kdb_arm(int slot, uint64_t gpa)
{
    if (vm_fd < 0 || kdb_nofast()) return 0;
    if (kdb_ioeventfd(slot, gpa, 0)) return 1;
    /* refused (another one there): this queue exits as before; doorbell_stat() counts them */
    log_limit(8, LOG_NOTE, "doorbell %d at 0x%llX: KVM refused the ioeventfd (%s): that queue's notifies exit as before",
              slot, (unsigned long long)gpa, strerror(errno));
    return 0;
}
static void kdb_disarm(int slot, uint64_t gpa)
{
    if (vm_fd >= 0 && !kdb_ioeventfd(slot, gpa, 1))
        log_limit(4, LOG_WARN, "doorbell %d: KVM would not remove the ioeventfd at 0x%llX: %s", slot,
                  (unsigned long long)gpa, strerror(errno));
}
static int kdb_pending(int slot)
{
    uint64_t n = 0;
    return read(kdb_efd[slot], &n, sizeof n) == (ssize_t)sizeof n && n;
}
static void kdb_wake(void)
{
    uint64_t one = 1;
    if (write(kdb_wake_fd, &one, sizeof one) < 0) { /* already signalled (counter full): it wakes anyway */ }
}
static void *kdb_thread(void *arg)
{
    (void)arg;
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGALRM);
    sigaddset(&ss, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &ss, NULL);   /* CPU 0's timer and the CPUs' stop signal are not ours */
    kdb_self = 1;
    int n = doorbell_count();
    uint64_t spin = doorbell_spin_ns(), until = 0;
    struct pollfd p[DOORBELL_MAX + 1];
    p[0].fd = kdb_wake_fd; p[0].events = POLLIN;
    for (int i = 0; i < n; i++) { p[i + 1].fd = kdb_efd[i]; p[i + 1].events = POLLIN; }
    while (!g_quit) {
        /* asleep, or looking without sleeping until `until` (doorbell.h: the spin) */
        int r = poll(p, (nfds_t)n + 1, until ? 0 : -1);
        if (r < 0) {
            if (errno == EINTR) continue;
            vlog(LOG_WARN, "doorbells: poll: %s; queue notifies exit to vslop again", strerror(errno));
            doorbell_shutdown();
            break;
        }
        if (!r) {   /* nothing yet: spin on, or sleep */
            if (host_ns() >= until) until = 0;
            else __builtin_ia32_pause();
            continue;
        }
        uint64_t v;
        if (p[0].revents & POLLIN) { if (read(kdb_wake_fd, &v, sizeof v) < 0) { /* drained already */ } }
        for (int i = 0; i < n; i++)
            if ((p[i + 1].revents & POLLIN) && kdb_pending(i)) doorbell_signal(i);
        doorbell_run(!until);
        until = spin ? host_ns() + spin : 0;
    }
    return NULL;
}
static const DoorbellPlat kdb_plat = { kdb_create, kdb_arm, kdb_disarm, kdb_pending, kdb_wake };
/* A device wants CPU 0 in machine_poll() soon (work left for the poll).
 * On CPU threads that comes anyway: the exit being handled ends with CPU
 * 0's loop, or its timer within milliseconds. The doorbell thread's
 * notifications have no exit behind them: without the signal a device
 * that continues from the poll (virtio-net's transmit, virtio-blk past
 * its budget, virtio-rng) waited for CPU 0's next timer. */
void kick(void)
{
    if (kdb_self && main_th_set) pthread_kill(main_th, SIGALRM);
}
/* threads_setup(): the thread, once the devices have taken their slots. */
static void kdb_start(void)
{
    kdb_sealed = 1;
    doorbell_platform_note(!kdb_have ? "none (this KVM has no ioeventfd)"
                           : kdb_any_len ? "KVM ioeventfd (any write size)" : "KVM ioeventfd (2-byte writes)");
    if (!doorbell_count()) return;
    pthread_t th;
    kdb_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (kdb_wake_fd < 0 || pthread_create(&th, NULL, kdb_thread, NULL)) {
        /* no thread: nothing may be armed, or notifies would wait forever */
        vlog(LOG_WARN, "doorbells: cannot start their thread; queue notifies exit to vslop as before");
        doorbell_shutdown();   /* disarms whatever vm_create() armed */
        return;
    }
    pthread_detach(th);
}

static void kvm_open(void)
{
    kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0) die("open /dev/kvm: %s\n(needs KVM enabled and read/write access, e.g. membership of the kvm group)",
                        strerror(errno));
    if (ioctl(kvm_fd, KVM_GET_API_VERSION, 0) != 12) die("unexpected KVM API version");
    if (ioctl(kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_IOEVENTFD) > 0) {
        kdb_any_len = ioctl(kvm_fd, KVM_CHECK_EXTENSION, KVM_CAP_IOEVENTFD_ANY_LENGTH) > 0;
        kdb_have = 1;
        doorbell_platform(&kdb_plat);   /* before the devices register */
    }
}

/* Window or terminal, and how long to run. */
static void display_setup(void)
{
    /* a window: when asked for, or by default when there is a desktop to put
     * it on and nothing is scripted (-kernel has no screen: serial only) */
    g_sdl = display ? !strcmp(display, "sdl")
                    : !batch && !vm_opts.kernel && ((getenv("DISPLAY") && *getenv("DISPLAY")) ||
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
}

/* -mem-pages (core/mem_pages.h): transparent huge pages. /proc/self/smaps
 * is opened here, before the sandbox; `stat` reads it again through this
 * descriptor to count what is huge now. */
static int smaps_fd = -1;
static int kvm_ram_probe(uint64_t *huge)
{
    size_t cap = 1 << 16, n = 0;
    char *b = malloc(cap);
    if (!b || smaps_fd < 0 || lseek(smaps_fd, 0, SEEK_SET) != 0) { free(b); return 0; }
    for (;;) {
        if (cap - n < 4096) {
            char *nb = cap < (16u << 20) ? realloc(b, cap * 2) : NULL;
            if (!nb) break;
            b = nb; cap *= 2;
        }
        ssize_t r = read(smaps_fd, b + n, cap - n - 1);
        if (r <= 0) break;
        n += (size_t)r;
    }
    b[n] = 0;
    int ok = mp_smaps_huge(b, mem_pages.start, (uint64_t)ram_size + ram_high, huge);
    free(b);
    return ok;
}
/* The buffer on a 2 MB boundary with MADV_HUGEPAGE; NULL (and
 * mem_pages.why, *explain) when THP cannot be had. */
static uint8_t *ram_alloc_huge(uint64_t want, const char **explain)
{
    char thp[160] = "";
    FILE *f = fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r");
    if (!f) { *explain = mem_pages_explain(MP_WHY_UNSUPPORTED, want, "this kernel has no transparent huge pages"); return NULL; }
    if (!fgets(thp, sizeof thp, f)) thp[0] = 0;
    fclose(f);
    thp[strcspn(thp, "\n")] = 0;
    if (strstr(thp, "[never]")) { *explain = mem_pages_explain(MP_WHY_THP_NEVER, want, thp); return NULL; }
    uint64_t pg = MP_LARGE_PAGE, len = mp_align_up(want, pg);
    uint8_t *p = mmap(NULL, len + pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return NULL;   /* the plain mmap() below says it */
    uint8_t *a = (uint8_t *)(uintptr_t)mp_align_up((uintptr_t)p, pg);
    if (a > p) munmap(p, (size_t)(a - p));                 /* the slack before and after */
    if (p + len + pg > a + len) munmap(a + len, (size_t)(p + len + pg - (a + len)));
    if (madvise(a, len, MADV_HUGEPAGE) != 0) {
        char d[120];
        snprintf(d, sizeof d, "madvise(MADV_HUGEPAGE): %s", strerror(errno));
        *explain = mem_pages_explain(errno == EINVAL ? MP_WHY_UNSUPPORTED : MP_WHY_OTHER, want, d);
        munmap(a, len);
        return NULL;
    }
    mem_pages.large = 1; mem_pages.page = pg; mem_pages.start = (uintptr_t)a; mem_pages.bytes = len;
    smaps_fd = open("/proc/self/smaps", O_RDONLY | O_CLOEXEC);
    mem_pages_probe = kvm_ram_probe;
    return a;
}

static void guest_ram_alloc(void)
{
    uint64_t want = (uint64_t)ram_size + ram_high + fw_size;
    const char *explain = NULL;
    uint8_t *p = g_mem_pages != MP_SMALL ? ram_alloc_huge(want, &explain) : NULL;
    if (mp_decide(g_mem_pages, p != NULL) == MP_DO_REFUSE)
        die("%s", explain ? explain : mem_pages_explain(MP_WHY_OTHER, want, "cannot allocate the memory"));
    if (!p) {
        p = mmap(NULL, want, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) die("cannot allocate %llu MB of guest RAM", (unsigned long long)((ram_size + ram_high) >> 20));
        mem_pages.start = (uintptr_t)p; mem_pages.bytes = want;
    }
    ram = p;   /* guest-ram-setup */
    fw_mem = fw_size ? ram + ram_size + ram_high : NULL;   /* guest-ram-setup */
    mem_pages_report();
}

/* The devices, after the sandbox's path list (core/sandbox.h): the Landlock
 * rules are made before the first thread (the TPM's worker starts in
 * legacy_devices_register()). */
static void devices_setup(void)
{
    debugcon_register();
    agent_setup(vm_opts.tools_iso != NULL);
    agent_set_clock(host_utc_ns);
    if (g_sdl) g_sandbox_lite = "SDL window";
    if (g_audio && host_audio_lite(g_audio_sink)) g_sandbox_lite = host_audio_lite(g_audio_sink);
    /* -gpu3d: the renderer's thread opens the GPU driver (or JITs llvmpipe's
     * shaders) after start-up; Landlock is per thread, so decide before
     * host_sandbox_prepare() (host/host_gpu3d.c) */
    if (g_gpu3d) g_sandbox_lite = "-gpu3d (the host GPU driver)";
    char d[1024];
    sandbox_collect();
    if (ctl_cfg.on) sandbox_add(g_snapdir, SBX_READ | SBX_WRITE | SBX_CREATE | SBX_DIR);   /* snapshot save/load */
    if (ctl_cfg.on && cfg_file) {
        /* the VM folder: `disk attach NAME` (ctl/control.c, 0.6) opens an
         * image there while the guest runs and replaces vm.cfg; live
         * snapshots (disk/disk_snap.h dsnap_live()) need its snapshots.cfg
         * and Snapshots folder - made now, as the rules let vslop make
         * files there but not folders */
        sandbox_parent(cfg_file, d, sizeof d);
        if (drive_writable(0)) {
            char s[1100];
            snprintf(s, sizeof s, "%s/%s", d, DSNAP_DIR);
            host_dsnap.mkdir(s);
        }
        sandbox_add(d, SBX_READ | SBX_WRITE | SBX_CREATE | SBX_DIR);
    }
    if (screenshot) { sandbox_parent(screenshot, d, sizeof d); sandbox_add(d, SBX_WRITE | SBX_CREATE); }
    /* -audio wav:FILE needs no rule: audio_start() opens it before the sandbox applies (AUD-23) */
    host_record_sandbox(ctl_cfg.on);   /* the capture folder, -record's */
    host_sandbox_prepare();
    gpu3d_host_init();     /* -gpu3d: the host 3D backend, before the device registers */
    gpu3d_notify = gpu3d_kick;
    vmem_plat = &kvm_vmem;
    legacy_devices_register();
}

/* -audio: the sound card's host side; without it the card still works
 * and the sound is dropped. */
static void audio_start(void)
{
    char err[300];
    if (g_audio && !host_audio_start(g_audio_sink, err, sizeof err)) {
        vlog(LOG_WARN, "-audio %s: %s; the sound card runs without sound", g_audio_sink, err);
        if (!host_audio_start("none", err, sizeof err)) vlog(LOG_WARN, "-audio: %s", err);
    }
}

/* Signals, CPU 0's wake-up timer (the device lock is ready from the start); then the control port
 * and COM1's listener. */
static void threads_setup(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;  /* no SA_RESTART: the point is to interrupt KVM_RUN */
    sigaction(SIGALRM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);   /* stops another CPU's thread */
    struct sigevent sev;
    memset(&sev, 0, sizeof sev);
    sev.sigev_notify = SIGEV_THREAD_ID; sev.sigev_signo = SIGALRM;   /* to this thread (CPU 0) only */
    sev._sigev_un._tid = (int)gettid();
    if (timer_create(CLOCK_MONOTONIC, &sev, &wake_timer) < 0) die("timer_create: %s", strerror(errno));
    main_th = pthread_self();
    main_th_set = 1;
    ctl_start();    /* -control */
    stcp_start();   /* -serial tcp: */
    vnc_start();    /* -vnc: listening before the sandbox applies */
    net_cap_create = host_capture_create;   /* capture=: its file, before the sandbox */
    ndc_confined_read = host_confined_read;
    char cerr[1500];
    if (!net_cap_start(cerr, sizeof cerr)) die("-net %s", cerr);
    if (!ndc_start(cerr, sizeof cerr)) die("-net %s", cerr);   /* dns-hosts=: read before the sandbox too */
    inet_host = &host_inet;   /* internal networks: their sockets bound before the sandbox */
    if (!inet_start(cerr, sizeof cerr)) die("-net %s", cerr);
    bridge_host = &host_bridge;   /* bridged cards: their adapters opened before the sandbox */
    if (!bridge_start(cerr, sizeof cerr)) die("-net %s", cerr);
    audio_start();  /* -audio: the host sink's thread */
    kdb_start();    /* doorbells: their thread */
    vcpu_clock_on(0);
    static const CpuThrottleOps kvm_throttle = { vcpu_used_ns, NULL, ctl_plat_kick };
    cpu_throttle_init((int)sysconf(_SC_NPROCESSORS_ONLN), &kvm_throttle);   /* -cpu-limit */
    if (!g_interactive && !g_hold && !host_thread(timeout_watchdog, NULL))   /* -timeout applies */
        vlog(LOG_WARN, "cannot start the -timeout watchdog's thread");
}

static void sandbox_apply(void)
{
    char d[1024];   /* the local sockets' folder: removed at exit, by this thread (atexit) only */
    for (int i = 0; host_local_path(i); i++) { sandbox_parent(host_local_path(i), d, sizeof d); sandbox_add(d, SBX_SOCKDIR); }
    host_sandbox_apply();
}

/* KVM_EXIT_HLT: halted with interrupts off and nothing to wait for ends the
 * run; else sleep until the next timer interrupt is due or input arrives. */
static void cpu0_halt(const struct kvm_run *k)
{
    /* Halted with interrupts off: nothing can ever wake this guest. */
    if (!k->if_flag && (!g_interactive || g_serial) && !g_hold) { g_dead_halt = 1; ATOM_XCHG(&g_quit, 1); return; }
    /* Sleep until the next timer interrupt is due or input arrives
     * (interactive), at most 10 ms. Halted with interrupts off
     * (interactive only): nothing will come, just keep the
     * terminal responsive. */
    uint64_t now = host_ns(), at = k->if_flag ? timer_next_at() : 0, ns = 10000000;
    if (k->if_flag && pic_pending()) return;
    if (at && at <= now) return;
    if (at && at - now < ns) ns = at - now;
    struct timespec ts = { 0, (long)ns };
    struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
    UNLOCK();   /* as in KVM_RUN: other threads (CPUs, the NAT's sender) may use the devices */
    ppoll(&p, g_interactive ? 1 : 0, &ts, NULL);
    LOCK();
}

/* One exit of CPU 0's KVM_RUN (the device lock held). */
static void cpu0_exit(struct kvm_run *k)
{
    switch (k->exit_reason) {
    case KVM_EXIT_IO: handle_io(); break;
    case KVM_EXIT_HLT: cpu0_halt(k); break;
    case KVM_EXIT_IRQ_WINDOW_OPEN: case KVM_EXIT_INTR: break;
    case KVM_EXIT_IOAPIC_EOI: ioapic_eoi(k->eoi.vector); break;
    case KVM_EXIT_HYPERV: hyperv_exit(k); break;
    case KVM_EXIT_DEBUG: kvm_debug_exit(vcpu_fd, 0, k); break;
    case KVM_EXIT_MMIO: {   /* KVM has decoded the instruction; data is little-endian */
        int n = (int)k->mmio.len;
        uint64_t v = 0;
        if (k->mmio.is_write) { memcpy(&v, k->mmio.data, (size_t)n); mmio_write(k->mmio.phys_addr, n, v); }
        else { v = mmio_read(k->mmio.phys_addr, n); memcpy(k->mmio.data, &v, (size_t)n); }
        break; }
    /* SECURITY.md SEC-009: reset instead of exiting the process - a
     * triple fault resets a real PC, and g_reset is checked at the top of
     * cpu0_loop(), so this is a same-thread reset request, not a new
     * synchronization path. */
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

/* CPU 0 on the main thread, until the run ends (the device lock held). */
static void cpu0_loop(void)
{
    static XsCpu xc0;
    xs_cpu_init(&xc0);
    while (!g_quit) {
        uint64_t xl = xs_start(), xp;
        lp_passes++;
        lp_phase = LP_POLL;
        host_poll();
        lp_phase = LP_CTL;
        xp = xs_start();
        ctl_cpu0_point(host_poll);   /* control port: requests; stay here while paused */
        xs_add(XS_LOOP_CTL, xp);
        if (g_quit) break;
        lp_phase = LP_MACHINE;
        if (ATOM_XCHG(&g_reset, 0)) machine_reset();
        xp = xs_start();
        machine_poll();
        xs_add(XS_LOOP_POLL, xp);
        if (sandbox_escape_test()) host_sandbox_probe();   /* VSLOP_DEBUG=escapetest */
        static int hang_seen, hang_on;   /* VSLOP_DEBUG=hangtest: CPU 0 stuck for good, lock held (the watchdog's test) */
        while (debug_on("hangtest", &hang_seen, &hang_on)) host_sleep_ms(1000);
        lp_phase = LP_INJECT;
        if (cpu_throttle_held()) {   /* the CPU limit: not into the guest now; the devices and timers go on */
            UNLOCK();
            cpu_throttle_wait(0, 1);
            LOCK();
            continue;
        }
        xp = xs_start();
        inject();
        xs_add(XS_LOOP_INJECT, xp);
        if (vm_crashed) continue;   /* a KVM call just failed: park (ctl_cpu0_point) before running */
        wake_arm();
        lp_phase = LP_RUN;
        lp_runs++;
        xs_add(XS_LOOP, xl);
        xs_tick();
        UNLOCK();                 /* the other CPUs may touch devices while this one runs */
        int rc;
        for (int q = 0; ; q++) {  /* quick port answers go straight back in (kvm_quick_io()) */
            xs_run_enter(&xc0);
            rc = ioctl(vcpu_fd, KVM_RUN, 0);
            xs_run_exit(&xc0);
            if (rc < 0 || q >= QUICK_RUNS || g_quit || !kvm_quick_io(run, &xc0)) break;
        }
        uint64_t xe = xs_start();
        LOCK();
        xs_add(XS_LOCK, xe);
        xe = xs_handler_begin();
        struct kvm_run *k = run;
        k->immediate_exit = 0;
        k->request_interrupt_window = 0;
        lp_phase = LP_EXIT;
        if (rc < 0) {
            if (errno == EINTR) lp_eintr++;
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
        cpu0_exit(k);
        xs_exit_done(&xc0, kvm_xs_kind(k), xe);
    }
    xs_report();
}

/* After the run: save what must be saved, say why it ended and how the
 * script fared; the exit code. */
static int run_end(void)
{
    machine_save_state();   /* -bios-vars: persist the firmware's NVRAM, if asked to */
    host_record_stop();     /* a recording's file finished while the screen is still there */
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
#undef END
}

/* bios_disk.h disk_snap_owner: a read-only disk frozen by a library VM's snapshots */
static int kvm_disk_snap_owner(const char *path, char *vm, size_t vmn)
{
    VmlibHost vh = vlp_host("", NULL);
    return vmlib_disk_owner(&vh, path, dsnap_frozen_in, vm, vmn);
}
/* vslop set (ctl/vmlib.h): vslop's own check of a vm.cfg value, and the write */
static int kvm_check_opt(int argc, char **argv, char *why, size_t whyn) { return opts_check_words(argc, argv, &kvm_plat, why, whyn); }
static int kvm_save_file(const char *path, const void *p, size_t n) { return host_save_file(path, p, n); }
static int kvm_random(void *p, size_t n) { return host_random(p, n); }

int main(int argc, char **argv)
{
    signal(SIGXFSZ, SIG_IGN);   /* over a file-size limit: the write fails (EFBIG) and -werror decides */
    dsnap_host = &host_dsnap;   /* disk snapshots' file operations (disk/disk_snap.h, host_*.c) */
    disk_snap_owner = kvm_disk_snap_owner;
    if (argc > 1 && argv[1][0] && argv[1][0] != '-') {   /* a command on the VM library: before any VM is made */
        static char self[PATH_MAX];
        vlp_self(self, sizeof self);
        VmlibHost vh = vlp_host(self, dsnap_main);
        vh.check_opt = kvm_check_opt;
        vh.save_file = kvm_save_file;
        vh.clone = dcopy_clone;
        vh.random = kvm_random;
        vh.linked_image = dcopy_linked_image;
        vh.ova_read = ova_read;
        vh.ova_import = ova_import;
        vh.ova_export = ova_export;
        return vmlib_main(argc, argv, &vh);
    }
#ifdef HAVE_SDL2
    for (int i = 1; i + 1 < argc; i++)   /* the VM's name for the window's title: -config's (expanded below) */
        if (!strcmp(argv[i], "-config")) { sdl_cfg_path = argv[i + 1]; break; }
#endif
    if (argc > 1 && !strcmp(argv[1], "-check-args")) return opts_check(argc - 1, argv + 1, &kvm_plat);   /* vslop-manager's import */
    int rc = opts_parse(&argc, &argv, &kvm_plat);   /* -config, every option, -profile's checks */
    if (rc >= 0) return rc;
    if (g_cpu_prio_given && g_cpu_prio != PRIO_NORMAL)   /* no new system calls for it (the seccomp list stays) */
        vlog(LOG_NOTE, "-priority %s is Windows only: the guest CPUs' threads stay at normal priority", cpu_prio_name(g_cpu_prio));
    cpuhp_ops = &kvm_cpuhp;
    boot_setup();
    kvm_open();
    display_setup();
    guest_ram_alloc();
    machine_open_disks();
    devices_setup();
    threads_setup();
    if (g_interactive) term_raw();
    sandbox_apply();
    host_record_begin();   /* -record FILE: its threads after the sandbox, so they are in it */
    LOCK();
    machine_reset();
    t_start = t_change = host_ns();
    cpu0_loop();
    ATOM_XCHG(&lp_done, 1);
    lp_phase = LP_END;
    return run_end();
}
