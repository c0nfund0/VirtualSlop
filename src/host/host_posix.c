/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
/*
 * host_posix.c - control.h's host contract on Linux (and other POSIX
 * systems): blocking listening sockets, a thread, secure random bytes. For
 * the control port and COM1 over TCP or an AF_UNIX socket (pipe:NAME,
 * serial_tcp.h), the host-address
 * test of -net user,nohost (net_nohost.h), and a thread and an event for the NAT's sender thread (net_user.h). Included by
 * vslop_kvm.c, and by tests/test_control_net.c so the same code is tested
 * without a hypervisor.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/random.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include "core/vslop_core.h"
#include "core/vslop_config.h"   /* cfg_confined() */
#include "net/net_dnsctl.h"

intptr_t host_listen(uint32_t ip, uint16_t port)
{
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    if (s < 0) return -1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 1) < 0) { close(s); return -1; }
    return s;
}
intptr_t host_accept(intptr_t ls)
{
    int s, one = 1;
    do s = accept4((int)ls, NULL, NULL, SOCK_CLOEXEC); while (s < 0 && errno == EINTR);
    if (s >= 0) setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}
int host_peer_addr(intptr_t s, uint32_t *ip)   /* control.h's contract */
{
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    if (getpeername((int)s, (struct sockaddr *)&a, &l) < 0 || l < sizeof a || a.sin_family != AF_INET) return 0;
    *ip = ntohl(a.sin_addr.s_addr);
    return 1;
}
int host_recv_wait(intptr_t s, void *p, int n, int ms)
{
    struct pollfd pf = { (int)s, POLLIN, 0 };
    int r = poll(&pf, 1, ms);
    if (r < 0 && errno == EINTR) return -1;
    if (r == 0) return -1;
    if (r < 0) return 0;
    ssize_t k;
    do k = recv((int)s, p, (size_t)n, 0); while (k < 0 && errno == EINTR);
    return k > 0 ? (int)k : 0;
}
/* net/usbip.h: a blocking TCP connection, made within ms (a non-blocking
 * connect() and poll(), then back to blocking). */
intptr_t host_tcp_connect_wait(uint32_t ip, uint16_t port, int ms)
{
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1, fl;
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    if ((fl = fcntl(s, F_GETFL)) < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0) { close(s); return -1; }
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        struct pollfd pf = { s, POLLOUT, 0 };
        int err = 0;
        socklen_t el = sizeof err;
        if (errno != EINPROGRESS || poll(&pf, 1, ms) != 1 || getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) < 0 || err) {
            close(s); return -1;
        }
    }
    if (fcntl(s, F_SETFL, fl) < 0) { close(s); return -1; }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}
int host_send_all(intptr_t s, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n) {
        ssize_t k = send((int)s, b, n, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}
/* ---- pipe:NAME (control.h): an AF_UNIX stream socket only this user can
 * reach. A plain NAME is $XDG_RUNTIME_DIR/vslop-NAME (that folder is the
 * user's own, mode 0700, by the XDG rules), else /tmp/vslop-UID/vslop-NAME
 * with the folder made 0700 here (refused if it exists with another owner
 * or other modes). A NAME with a '/' is that path. The socket file is made
 * 0600 (umask while binding, then chmod), and a client of another user is
 * refused (SO_PEERCRED) in case the folder is more open than it should be.
 * A socket file left by a vslop that is gone (connect refused) is replaced;
 * one that answers is in use: refused. Removed again at exit. */
typedef char HostLocalPath[sizeof(((struct sockaddr_un *)0)->sun_path)];
static HostLocalPath *host_local_paths;   /* every one made, however many (AUD-25: was 4, the rest left behind) */
static int host_local_npaths, host_local_cap;
static void host_local_cleanup(void)
{
    for (int i = 0; i < host_local_npaths; i++) unlink(host_local_paths[i]);
}
static int host_local_dir(char *dir, size_t dn, char *err, size_t errn)
{
    const char *x = getenv("XDG_RUNTIME_DIR");
    struct stat st;
    if (x && x[0] == '/' && stat(x, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 077)) {
        snprintf(dir, dn, "%s", x);
        return 1;
    }
    snprintf(dir, dn, "/tmp/vslop-%u", (unsigned)getuid());
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) { snprintf(err, errn, "cannot make %s: %s", dir, strerror(errno)); return 0; }
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) {
        snprintf(err, errn, "%s is not a folder of this user's with mode 0700; set XDG_RUNTIME_DIR or give a path", dir);
        return 0;
    }
    return 1;
}
intptr_t host_local_listen(const char *name, char *where, size_t wn, char *err, size_t errn)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    char dir[sizeof a.sun_path];
    int n;
    if (strchr(name, '/')) n = snprintf(a.sun_path, sizeof a.sun_path, "%s", name);
    else {
        if (!host_local_dir(dir, sizeof dir, err, errn)) return -1;
        n = snprintf(a.sun_path, sizeof a.sun_path, "%s/vslop-%s", dir, name);
    }
    if (n < 0 || (size_t)n >= sizeof a.sun_path) { snprintf(err, errn, "the socket's path is too long"); return -1; }
    snprintf(where, wn, "unix %s", a.sun_path);
    struct stat st;
    if (lstat(a.sun_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) { snprintf(err, errn, "%s exists and is not a socket", a.sun_path); return -1; }
        int t = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int live = t >= 0 && connect(t, (struct sockaddr *)&a, sizeof a) == 0;
        int refused = t >= 0 && !live && errno == ECONNREFUSED;
        if (t >= 0) close(t);
        if (live) { snprintf(err, errn, "%s is in use by another process", a.sun_path); return -1; }
        if (!refused || st.st_uid != getuid()) { snprintf(err, errn, "%s exists (not ours, or cannot tell whether in use)", a.sun_path); return -1; }
        unlink(a.sun_path);   /* left by a vslop that is gone */
    }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) { snprintf(err, errn, "no socket: %s", strerror(errno)); return -1; }
    mode_t old = umask(0177);
    int ok = bind(s, (struct sockaddr *)&a, sizeof a) == 0;
    int e = errno;
    umask(old);
    if (!ok) { close(s); snprintf(err, errn, "cannot make %s: %s", a.sun_path, strerror(e)); return -1; }
    if (host_local_npaths == host_local_cap) {   /* room to remember it for the clean-up at exit, or no listener */
        int nc = host_local_cap ? host_local_cap * 2 : 4;
        HostLocalPath *np = realloc(host_local_paths, (size_t)nc * sizeof *np);
        if (!np) { unlink(a.sun_path); close(s); snprintf(err, errn, "no memory to note %s for removal at exit", a.sun_path); return -1; }
        host_local_paths = np;
        host_local_cap = nc;
    }
    if (chmod(a.sun_path, 0600) != 0 || listen(s, 1) != 0) {
        e = errno;
        unlink(a.sun_path); close(s);
        snprintf(err, errn, "cannot listen on %s: %s", a.sun_path, strerror(e));
        return -1;
    }
    if (!host_local_npaths) atexit(host_local_cleanup);
    memcpy(host_local_paths[host_local_npaths++], a.sun_path, sizeof a.sun_path);
    return s;
}
const char *host_local_path(int i) { return i >= 0 && i < host_local_npaths ? host_local_paths[i] : NULL; }
intptr_t host_local_accept(intptr_t ls)
{
    for (;;) {
        int s;
        do s = accept4((int)ls, NULL, NULL, SOCK_CLOEXEC); while (s < 0 && errno == EINTR);
        if (s < 0) return -1;
#ifdef SO_PEERCRED
        struct ucred cr;
        socklen_t cl = sizeof cr;
        if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &cl) != 0 || (cr.uid != getuid() && cr.uid != 0)) {
            close(s);   /* another user: never ours to serve */
            continue;
        }
#endif
        return s;
    }
}
int host_local_recv_wait(intptr_t c, void *p, int n, int ms) { return host_recv_wait(c, p, n, ms); }
int host_local_send_all(intptr_t c, const void *p, size_t n) { return host_send_all(c, p, n); }
void host_local_close(intptr_t c) { close((int)c); }
typedef struct { void (*fn)(void *); void *arg; int sbx; } HostThread;
static void *host_thread_main(void *p)
{
    HostThread t = *(HostThread *)p;
    free(p);
    host_sandbox_thread_child(t.sbx);   /* Landlock is per thread (core/sandbox.h) */
    t.fn(t.arg);
    return NULL;
}
int host_thread(void (*fn)(void *), void *arg)
{
    HostThread *t = malloc(sizeof *t);
    if (!t) return 0;
    t->fn = fn; t->arg = arg; t->sbx = host_sandbox_thread_parent();
    sigset_t ss, old;   /* the new thread must not take CPU 0's timer or the CPUs' stop signal */
    sigemptyset(&ss); sigaddset(&ss, SIGALRM); sigaddset(&ss, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &ss, &old);
    pthread_t th;
    int ok = pthread_create(&th, NULL, host_thread_main, t) == 0;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (!ok) { free(t); return 0; }
    pthread_detach(th);
    return 1;
}
/* An event for the NAT's sender thread (vslop_core.h's contract): a flag
 * under a mutex, a condition variable on the monotonic clock. */
typedef struct { pthread_mutex_t m; pthread_cond_t c; int set; } HostEvent;
void *host_event_new(void)
{
    HostEvent *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    pthread_condattr_t a;
    int ok = pthread_condattr_init(&a) == 0;
    if (ok && (pthread_condattr_setclock(&a, CLOCK_MONOTONIC) != 0 || pthread_cond_init(&e->c, &a) != 0)) ok = 0;
    if (ok && pthread_mutex_init(&e->m, NULL) != 0) { pthread_cond_destroy(&e->c); ok = 0; }
    if (!ok) { free(e); return NULL; }
    return e;
}
void host_event_set(void *p)
{
    HostEvent *e = p;
    pthread_mutex_lock(&e->m);
    e->set = 1;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}
void host_event_wait(void *p, uint32_t ms)
{
    HostEvent *e = p;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000; t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&e->m);
    while (!e->set && pthread_cond_timedwait(&e->c, &e->m, &t) == 0) { }
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}
int host_random(void *p, size_t n)
{
    if (getrandom(p, n, 0) == (ssize_t)n) return 1;   /* no file to open (the sandbox) */
    int f = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    int ok = read(f, p, n) == (ssize_t)n;
    close(f);
    return ok;
}
/* Files named in vm.cfg (cfg_confined(), core/vslop_config.h), SEC-015:
 * the VM's folder is opened once (it may be reached through links, the
 * user named it), the file's folder from its handle, and the file itself
 * from that one's, so what was checked is what is used. */

/* Is folder d the folder base, or in it? Upwards by ".." from the handle
 * itself: the kernel's own idea of where d is, no names compared. */
static int hcf_inside(int base, int d)
{
    struct stat b, s, last = { 0 };
    int cur = d, in = 0;
    if (fstat(base, &b)) return 0;
    for (int i = 0; i < 4096 && !fstat(cur, &s); i++) {
        if (s.st_dev == b.st_dev && s.st_ino == b.st_ino) { in = 1; break; }
        if (i && s.st_dev == last.st_dev && s.st_ino == last.st_ino) break;   /* "/" is its own parent */
        last = s;
        int up = openat(cur, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (cur != d) close(cur);
        cur = up;
        if (cur < 0) return 0;
    }
    if (cur != d) close(cur);
    return in;
}
/* The folder of such a file (dl: cfg_confined()'s), *leaf its bare name.
 * -1 with err: there is none, or a link leads out of the VM's folder. */
static int hcf_folder(const char *path, size_t dl, const char **leaf, char *err, size_t errn)
{
    const char *rel = path + dl, *sl = strrchr(rel, '/');
    *leaf = sl ? sl + 1 : rel;
    if (!**leaf || !strcmp(*leaf, ".") || !strcmp(*leaf, "..")) { snprintf(err, errn, "%s: not a file's name", path); return -1; }
    char *vm = dl ? strndup(path, dl) : strdup("."), *in = sl ? strndup(rel, (size_t)(sl - rel) + 1) : NULL;
    int base = vm && (in || !sl) ? open(vm, O_PATH | O_DIRECTORY | O_CLOEXEC) : -1, d = base;
    if (base >= 0 && sl) d = openat(base, in, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (d < 0) snprintf(err, errn, "%s: its folder: %s", path, strerror(errno));
    else if (d != base && !hcf_inside(base, d)) {
        snprintf(err, errn, "%s: a link in the VM's folder leads out of it; a VM file names only files in its own folder", path);
        close(d);
        d = -1;
    }
    if (base >= 0 && d != base) close(base);
    free(vm); free(in);
    return d;
}
int host_confined_read(const char *path, HostFile *f, char *err, size_t errn)
{
    size_t dl = 0;
    const char *leaf;
    if (!cfg_confined(path, &dl)) { snprintf(err, errn, "%s: not a file of the VM's folder", path); return 0; }
    int d = hcf_folder(path, dl, &leaf, err, errn);
    if (d < 0) return 0;
    int fd = openat(d, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC), e = errno;   /* a FIFO must not block this */
    close(d);
    struct stat st;
    if (fd < 0) snprintf(err, errn, "%s: %s", path, e == ELOOP ? "is a link; not followed" : strerror(e));
    else if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        close(fd);
        fd = -1;
        snprintf(err, errn, "%s: not a plain file", path);
    }
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}

/* capture= (net/net_pcap.h net_cap_create): a new file, mode 0600, a link
 * never followed; with reuse, an existing one only if it is a regular
 * file of this user's with one link, then emptied. One named in vm.cfg is
 * made in the VM's folder (above). 1 = ok. */
int host_capture_create(const char *path, int reuse, HostFile *f, uint64_t *epoch_us, char *err, size_t errn)
{
    size_t dl = 0;
    const char *name = path;
    int dir = AT_FDCWD;
    if (cfg_confined(path, &dl) && (dir = hcf_folder(path, dl, &name, err, errn)) < 0) return 0;
    int fd = openat(dir, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0 && errno == EEXIST && reuse)
        fd = openat(dir, name, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);   /* a FIFO must not block this */
    else reuse = 0;
    int e = errno;
    if (dir != AT_FDCWD) close(dir);
    errno = e;
    if (reuse) {
        struct stat st;
        if (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid())) {
            close(fd);
            snprintf(err, errn, "%s: exists and is not a plain file of yours; not overwritten", path);
            return 0;
        }
        if (fd >= 0 && (ftruncate(fd, 0) || fcntl(fd, F_SETFL, O_RDWR) < 0)) { close(fd); fd = -1; }
    }
    if (fd < 0) {
        snprintf(err, errn, "%s: %s", path, errno == EEXIST ? "exists already" : errno == ELOOP ? "is a link; not followed" : strerror(errno));
        return 0;
    }
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    *epoch_us = (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
    *f = fd;
    return 1;
}

/* -net user,nohost (net_nohost.h): is ip one of this host's own addresses?
 * The kernel answers: a UDP socket connected to a local address gets that
 * address as its source (the "local" routing table), any other address a
 * source of its own. connect() rather than bind() (AUD-23): the sandbox's
 * seccomp filter refuses bind() once the guest runs, so an escaped guest
 * cannot take a port. 1 = local, 0 = not, -1 = cannot tell. 127/8 never
 * gets here (net_nohost.c refuses it first). */
int host_addr_is_local(uint32_t ip)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_in a, me;
    socklen_t ml = sizeof me;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(9);   /* nothing is sent */
    int r;
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) r = errno == ENETUNREACH || errno == EHOSTUNREACH ? 0 : -1;
    else if (getsockname(s, (struct sockaddr *)&me, &ml) != 0 || me.sin_family != AF_INET) r = -1;
    else r = me.sin_addr.s_addr == a.sin_addr.s_addr;
    close(s);
    return r;
}

/* IPv6 (base.h): the same question of the routing table, and whether
 * the source the host would use shares ip's /64 (its LAN). */
int host_addr6_check(const uint8_t ip[16])
{
    int s = socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_in6 a, me;
    socklen_t ml = sizeof me;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6; memcpy(&a.sin6_addr, ip, 16); a.sin6_port = htons(9);   /* nothing is sent */
    int r;
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0)
        r = errno == ENETUNREACH || errno == EHOSTUNREACH || errno == EADDRNOTAVAIL ? NH6_NOROUTE : -1;
    else if (getsockname(s, (struct sockaddr *)&me, &ml) != 0 || me.sin6_family != AF_INET6) r = -1;
    else if (!memcmp(&me.sin6_addr, ip, 16)) r = NH6_LOCAL;
    else r = !memcmp(&me.sin6_addr, ip, 8) ? NH6_LAN : 0;
    close(s);
    return r;
}

/* The -tpm state file (review D24): read and write for this user only, as
 * host_save_file() creates every file it writes. 1 = done. */
int host_file_private(const char *path)
{
    return chmod(path, 0600) == 0;
}

/* ------------------------------------- internal networks (net/net_inet.h)
 * The network's folder: <host_local_dir()>/vslop-net/NAME, each level made
 * 0700 if missing and then checked with lstat: a folder (not a link) of
 * this user's with no rights for anyone else, else refused. */
#include "net/net_inet.h"
static int hin_dir1(const char *d, char *err, size_t errn)
{
    struct stat st;
    if (mkdir(d, 0700) != 0 && errno != EEXIST) { snprintf(err, errn, "cannot make %s: %s", d, strerror(errno)); return 0; }
    if (lstat(d, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) {
        snprintf(err, errn, "%s is not a folder of this user's with mode 0700", d);
        return 0;
    }
    return 1;
}
static int hin_dir(const char *name, char *out, size_t outn, char *err, size_t errn)
{
    char base[sizeof(((struct sockaddr_un *)0)->sun_path) + 64];
    if (!host_local_dir(base, sizeof base, err, errn)) return 0;
    int n = snprintf(out, outn, "%s/vslop-net", base);
    if (n < 0 || (size_t)n >= outn) { snprintf(err, errn, "the folder's path is too long"); return 0; }
    if (!hin_dir1(out, err, errn)) return 0;
    n = snprintf(out, outn, "%s/vslop-net/%s", base, name);
    if (n < 0 || (size_t)n >= outn) { snprintf(err, errn, "the folder's path is too long"); return 0; }
    return hin_dir1(out, err, errn);
}
/* 127.0.0.1:port, no SO_REUSEADDR/SO_REUSEPORT: no other socket can bind
 * it while this one is open (which is also how a stale member file is
 * told: its port binds). Buffers of 1 MB, so a burst between two guests
 * is not lost at the default size. */
static intptr_t hin_bind(uint16_t port, uint16_t *got)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7F000001u); a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || getsockname(s, (struct sockaddr *)&a, &al) != 0) { close(s); return -1; }
    int b = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &b, sizeof b);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &b, sizeof b);
    *got = ntohs(a.sin_port);
    return s;
}
static int hin_remove(const char *path) { return unlink(path) == 0 || errno == ENOENT; }
const InetHost host_inet = { hin_dir, hin_bind, hin_remove, host_file_private };

/* ------------------------------------------- bridged networking (net/net_bridge.h)
 * An existing TAP device, attached with TUNSETIFF (IFF_TAP | IFF_NO_PI: one
 * Ethernet frame per read() and write(), no header). The kernel lets the
 * tap's owner (ip tuntap add ... user $USER) attach without a capability;
 * anyone else needs CAP_NET_ADMIN. A NAME that is no device yet is
 * refused here, before TUNSETIFF, which would make a new one. */
#include <linux/if.h>
#include <linux/if_tun.h>
#include <sys/ioctl.h>
#include "net/net_bridge.h"
static intptr_t hbr_open(const char *name, char *err, size_t errn)
{
    struct ifreq r;
    if (strlen(name) >= sizeof r.ifr_name) { snprintf(err, errn, "a Linux interface name has at most %d characters", (int)sizeof r.ifr_name - 1); return -1; }
    int q = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), idx = -1;
    if (q >= 0) {
        memset(&r, 0, sizeof r);
        snprintf(r.ifr_name, sizeof r.ifr_name, "%s", name);
        idx = ioctl(q, SIOCGIFINDEX, &r);
        close(q);
    }
    if (idx < 0) {
        snprintf(err, errn, "no such network interface; make the TAP device first: sudo ip tuntap add dev %s mode tap user $USER (docs/BRIDGED_NET.md)", name);
        return -1;
    }
    int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { snprintf(err, errn, "cannot open /dev/net/tun: %s", strerror(errno)); return -1; }
    memset(&r, 0, sizeof r);
    snprintf(r.ifr_name, sizeof r.ifr_name, "%s", name);
    r.ifr_flags = IFF_TAP | IFF_NO_PI;
    if (ioctl(fd, TUNSETIFF, &r) < 0) {
        int e = errno;
        close(fd);
        if (e == EPERM || e == EACCES)
            snprintf(err, errn, "not allowed to attach to it: give the tap to this user (sudo ip tuntap add dev %s mode tap user $USER)", name);
        else if (e == EINVAL)
            snprintf(err, errn, "not a TAP device (a tun device, or another kind of interface)");
        else if (e == EBUSY)
            snprintf(err, errn, "in use by another program (another vslop?)");
        else
            snprintf(err, errn, "TUNSETIFF: %s", strerror(e));
        return -1;
    }
    return fd;
}
static int hbr_read(intptr_t h, uint8_t *buf, uint32_t n)
{
    for (;;) {
        ssize_t k = read((int)h, buf, n);
        if (k >= 0) return (int)k;
        if (errno == EINTR) continue;
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    }
}
static int hbr_write(intptr_t h, const uint8_t *f, uint32_t n)
{
    for (;;) {
        ssize_t k = write((int)h, f, n);
        if (k >= 0) return 1;
        if (errno == EINTR) continue;
        /* full; or this one frame the interface will not take (longer than
         * its MTU; the interface down): dropped, the link stays */
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS || errno == EINVAL || errno == EMSGSIZE || errno == EIO ? 0 : -1;
    }
}
static void hbr_close(intptr_t h) { close((int)h); }
const BridgeHost host_bridge = { hbr_open, hbr_read, hbr_write, hbr_close };

/* ------------------------------------------- disk snapshots (disk/disk_snap.h) */
#include "disk/disk_snap.h"
static int hds_mkdir(const char *path) { return mkdirat(AT_FDCWD, path, 0700) == 0 || errno == EEXIST; }   /* mkdirat: the sandbox's allow-list */
static int hds_remove(const char *path) { return unlink(path) == 0 || errno == ENOENT; }
static int hds_set_readonly(const char *path, int ro)
{
    /* one open file for the look and the change: the mode set is the mode
     * of the file looked at, even if the name is swapped in between (CQL-63) */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat st;
    int ok = fstat(fd, &st) == 0;
    if (ok) {
        mode_t m = ro ? st.st_mode & ~(mode_t)0222 : st.st_mode | S_IWUSR;
        ok = (m & 07777) == (st.st_mode & 07777) || fchmod(fd, m & 07777) == 0;
    }
    close(fd);
    return ok;
}
static int hds_stamp(const char *path, uint64_t *mtime)
{
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    *mtime = (uint64_t)st.st_mtim.tv_sec * 1000000000u + (uint64_t)st.st_mtim.tv_nsec + 1;   /* never 0 */
    return 1;
}
static int hds_canon(const char *path, char *out, size_t n)
{
    char *r = realpath(path, NULL);
    int ok = r && strlen(r) < n;
    if (ok) memcpy(out, r, strlen(r) + 1);
    free(r);
    return ok;
}
static int hds_rename_dir(const char *from, const char *to) { return renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0; }
static int hds_rmdir(const char *path) { return rmdir(path) == 0; }
/* rename() over `to` (atomic), then the folder flushed so the new name
 * survives a power failure */
static int hds_replace(const char *from, const char *to)
{
    if (rename(from, to) != 0) return 0;
    char dir[4096];
    const char *sl = strrchr(to, '/');
    if (!sl) snprintf(dir, sizeof dir, ".");
    else if (snprintf(dir, sizeof dir, "%.*s", sl == to ? 1 : (int)(sl - to), to) >= (int)sizeof dir) return 1;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) { fsync(fd); close(fd); }
    return 1;
}
const DsnapHost host_dsnap = { hds_mkdir, hds_remove, hds_set_readonly, hds_stamp, hds_canon, hds_rename_dir, hds_rmdir, hds_replace };
