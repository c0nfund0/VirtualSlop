/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmlib_posix.h - the Linux build's side of "vslop list|show|start|stop|
 * snapshot" (src/ctl/vmlib.h): files, processes and the control socket.
 * Included by src/vslop_kvm.c and tests/test_vmlib.c.
 *
 *   library   $VSLOP_LIBRARY, else the "library" line of
 *             $XDG_CONFIG_HOME/vslop/manager.cfg (~/.config/...), else
 *             ~/vslop VMs
 *   start     fork + setsid + exec, input from /dev/null, output into the
 *             VM folder's console.log, running.pid = "PID START" (START:
 *             /proc/PID/stat's start time, so a reused PID is not taken
 *             for the VM)
 *   stop      the control socket -control pipe:ID makes
 *             ($XDG_RUNTIME_DIR/vslop-ID, else /tmp/vslop-UID/vslop-ID:
 *             host_local_listen() in src/host/host_posix.c), else SIGTERM
 *             and SIGKILL
 * No -attach and no services on Linux: open says so.
 */
#ifndef VSLOP_VMLIB_POSIX_H
#define VSLOP_VMLIB_POSIX_H
#include "ctl/vmlib.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void vlp_sleep_ms(int ms)
{
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}
static void vlp_home_join(const char *rel, char *out, size_t n)
{
    const char *home = getenv("HOME");
    if (!home || home[0] != '/') { out[0] = 0; return; }
    snprintf(out, n, "%s/%s", home, rel);
}
static void vlp_settings_file(char *out, size_t n)
{
    const char *x = getenv("XDG_CONFIG_HOME");
    if (x && x[0] == '/') snprintf(out, n, "%s/vslop/manager.cfg", x);
    else vlp_home_join(".config/vslop/manager.cfg", out, n);
}
static void vlp_default_library(char *out, size_t n) { vlp_home_join("vslop VMs", out, n); }

static char *vlp_read_file(const char *path, size_t max, size_t *n)
{
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return NULL;
    struct stat st;
    if (fstat(f, &st) != 0 || !S_ISREG(st.st_mode) || (unsigned long long)st.st_size > max) { close(f); return NULL; }
    size_t sz = (size_t)st.st_size, got = 0;
    char *b = (char *)malloc(sz + 2);
    while (b && got < sz) {
        ssize_t k = read(f, b + got, sz - got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
    }
    close(f);
    if (!b || got != sz) { free(b); return NULL; }
    b[got] = 0;
    *n = got;
    return b;
}
static int vlp_is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int vlp_is_file(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }
static int vlp_full_path(const char *p, char *out, size_t n)
{
    char r[PATH_MAX];
    if (realpath(p, r)) return snprintf(out, n, "%s", r) < (int)n;
    if (p[0] == '/') return snprintf(out, n, "%s", p) < (int)n;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) return 0;
    int w = snprintf(out, n, "%s/%s", cwd, p);
    return w > 0 && (size_t)w < n;
}
static int vlp_list_dirs(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char p[PATH_MAX];
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        int w = snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (w > 0 && (size_t)w < sizeof p && vlp_is_dir(p)) fn(ctx, e->d_name);
    }
    closedir(d);
    return 1;
}

/* PID's start time (/proc/PID/stat field 22) and whether it is a zombie */
static int vlp_proc_start(long pid, unsigned long long *start, int *zombie)
{
    char p[64], b[1024];
    snprintf(p, sizeof p, "/proc/%ld/stat", pid);
    int f = open(p, O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    ssize_t k = read(f, b, sizeof b - 1);
    close(f);
    if (k <= 0) return 0;
    b[k] = 0;
    char *s = strrchr(b, ')');
    if (!s || s[1] != ' ') return 0;
    *zombie = s[2] == 'Z' || s[2] == 'X';
    s += 2;
    for (int field = 3; field < 22; field++) {   /* s is at field 3 (state) */
        s = strchr(s, ' ');
        if (!s) return 0;
        s++;
    }
    *start = strtoull(s, NULL, 10);
    return 1;
}
static int vlp_running(const char *vmdir, long *pid)
{
    char p[PATH_MAX];
    size_t n;
    *pid = 0;
    if (snprintf(p, sizeof p, "%s/running.pid", vmdir) >= (int)sizeof p) return 0;
    char *b = vlp_read_file(p, 64, &n);
    if (!b) return 0;
    long id = 0;
    unsigned long long t = 0, now = 0;
    int got = sscanf(b, "%ld %llu", &id, &t), z = 0;
    free(b);
    if (got != 2 || id <= 0 || !vlp_proc_start(id, &now, &z) || now != t || z) return 0;
    *pid = id;
    return 1;
}

static int vlp_spawn(const char *vmdir, const char *const *args, int n, const char *debug, long *pidout, char *err, size_t errn)
{
    char logp[PATH_MAX], oldp[PATH_MAX], pidp[PATH_MAX];
    if (snprintf(logp, sizeof logp, "%s/console.log", vmdir) >= (int)sizeof logp ||
        snprintf(oldp, sizeof oldp, "%s/console.old.log", vmdir) >= (int)sizeof oldp ||
        snprintf(pidp, sizeof pidp, "%s/running.pid", vmdir) >= (int)sizeof pidp) { snprintf(err, errn, "the VM's folder path is too long"); return 0; }
    rename(logp, oldp);
    int log = open(logp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (log < 0) { snprintf(err, errn, "cannot create %s: %s", logp, strerror(errno)); return 0; }
    int nul = open("/dev/null", O_RDONLY | O_CLOEXEC), pp[2];
    char **argv = (char **)calloc((size_t)n + 1, sizeof *argv);
    if (nul < 0 || !argv || pipe2(pp, O_CLOEXEC) != 0) {
        snprintf(err, errn, "cannot start: %s", strerror(errno));
        close(log); if (nul >= 0) close(nul); free(argv);
        return 0;
    }
    for (int i = 0; i < n; i++) argv[i] = (char *)args[i];
    pid_t p = fork();
    if (p == 0) {   /* the VM's process: its own session, so the terminal's Ctrl-C and hangup do not reach it */
        int e = 0;
        setsid();
        if (chdir(vmdir) != 0 || dup2(nul, 0) < 0 || dup2(log, 1) < 0 || dup2(log, 2) < 0) e = errno;
        if (!e) {
            if (debug && *debug) setenv("VSLOP_DEBUG", debug, 1); else unsetenv("VSLOP_DEBUG");
            execv(argv[0], argv);
            e = errno;
        }
        if (write(pp[1], &e, sizeof e) < 0) {}
        _exit(127);
    }
    int e = p < 0 ? errno : 0;
    close(pp[1]); close(log); close(nul); free(argv);
    if (p > 0) {
        ssize_t k;
        while ((k = read(pp[0], &e, sizeof e)) < 0 && errno == EINTR) {}
        if (k != (ssize_t)sizeof e) e = 0;
        else waitpid(p, NULL, 0);
    }
    close(pp[0]);
    if (p < 0 || e) { snprintf(err, errn, "cannot run %s: %s", args[0], strerror(e)); return 0; }
    unsigned long long t = 0;
    int z;
    char b[64];
    if (vlp_proc_start((long)p, &t, &z)) {
        snprintf(b, sizeof b, "%ld %llu\n", (long)p, t);
        char tmp[PATH_MAX + 8];
        snprintf(tmp, sizeof tmp, "%s.new", pidp);
        int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (f >= 0) {
            int ok = write(f, b, strlen(b)) == (ssize_t)strlen(b);
            close(f);
            if (!ok || rename(tmp, pidp) != 0) unlink(tmp);
        }
    }
    *pidout = (long)p;
    return 1;
}

/* the socket -control pipe:ID listens on (host_local_listen()) */
static int vlp_ctl_path(const char *id, struct sockaddr_un *a)
{
    const char *x = getenv("XDG_RUNTIME_DIR");
    struct stat st;
    char dir[sizeof a->sun_path];
    if (x && x[0] == '/' && stat(x, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 077))
        snprintf(dir, sizeof dir, "%s", x);
    else snprintf(dir, sizeof dir, "/tmp/vslop-%u", (unsigned)getuid());
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    int w = snprintf(a->sun_path, sizeof a->sun_path, "%s/vslop-%s", dir, id);
    return w > 0 && (size_t)w < sizeof a->sun_path;
}
static int vlp_line(int s, char *b, size_t n)
{
    size_t o = 0;
    while (o + 1 < n) {
        char c;
        ssize_t k = recv(s, &c, 1, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k != 1) { b[o] = 0; return 0; }
        if (c == '\n') break;
        if (c != '\r') b[o++] = c;
    }
    b[o] = 0;
    return 1;
}
static int vlp_ctl(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn)
{
    struct sockaddr_un a;
    if (!vlp_ctl_path(id, &a)) { snprintf(err, errn, "the control socket's path is too long"); return 0; }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) { snprintf(err, errn, "no socket: %s", strerror(errno)); return 0; }
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = errno;
        close(s);
        if (e == ENOENT || e == ECONNREFUSED) return -1;
        snprintf(err, errn, "cannot connect to %s: %s", a.sun_path, strerror(e));
        return 0;
    }
    struct timeval tv = { 5, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char line[1400], c[4200];
    int ok = vlp_line(s, line, sizeof line) && !strncmp(line, "OK", 2);
    if (!ok) snprintf(err, errn, "the VM's control socket did not answer (%s)", line);
    int cl = snprintf(c, sizeof c, "%s\n", cmd);
    if (cl < 0 || (size_t)cl >= sizeof c) { ok = 0; snprintf(err, errn, "the command is too long"); }
    tv.tv_sec = VMLIB_CTL_WAIT_MS(cmd) / 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (ok && !(send(s, c, (size_t)cl, MSG_NOSIGNAL) == cl && vlp_line(s, line, sizeof line) && !strncmp(line, "OK", 2))) {
        ok = 0;
        snprintf(err, errn, "%s", !strncmp(line, "ERR", 3) ? line + (line[3] ? 4 : 3) : line);
    }
    if (ok && reply && replyn) snprintf(reply, replyn, "%s", line + (line[2] ? 3 : 2));
    if (ok && send(s, "quit\n", 5, MSG_NOSIGNAL) < 0) {}
    close(s);
    return ok;
}
static int vlp_kill(const char *vmdir, long pid)
{
    long p;
    if (!vlp_running(vmdir, &p) || p != pid) return 0;   /* the VM's process still, not a reused PID */
    kill((pid_t)pid, SIGTERM);
    for (int i = 0; i < 20; i++) { vlp_sleep_ms(100); if (!vlp_running(vmdir, &p)) return 1; }
    kill((pid_t)pid, SIGKILL);
    return 1;
}

static int vlp_snapshot_none(int argc, char **argv) { (void)argc; (void)argv; fprintf(stderr, "vslop: snapshots are not built in\n"); return 1; }

#ifndef VMLIB_NO_USBIP   /* tests/test_vmlib.c: no network code linked */
#include "net/usbip.h"
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* headers of static functions: part used here */
#endif
#include "manager_usb.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
/* usb_list: the device list of the USB/IP server on 127.0.0.1:port (Linux's
 * usbipd lists the devices it shares, with VID:PID; usbip.c checks the
 * reply), each device's serial from sysfs (this computer's devices: the
 * server is loopback). Count, or -1. */
static int vlp_usb_list(int port, struct MgrUsbHost *out, int max, char *err, size_t errn)
{
    static UsbipDev d[USBIP_MAX_DEVS];
    if (port < 1 || port > 65535) { snprintf(err, errn, "bad port"); return -1; }
    int n = usbip_devlist(0x7F000001u, (uint16_t)port, d, USBIP_MAX_DEVS, err, errn);
    if (n < 0) return -1;
    int k = 0;
    for (int i = 0; i < n && i < USBIP_MAX_DEVS && k < max; i++) {
        MgrUsbHost *h = &out[k];
        memset(h, 0, sizeof *h);
        if (!mgr_usb_busid_ok(d[i].busid) || d[i].busid[0] == '.') continue;
        mgr_copy(h->busid, sizeof h->busid, d[i].busid);
        snprintf(h->vid, sizeof h->vid, "%04x", d[i].vid);
        snprintf(h->pid, sizeof h->pid, "%04x", d[i].pid);
        h->shared = 1;              /* listed: exported and free */
        char p[96], s[MGR_USB_SERIAL + 2];
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/serial", h->busid);
        int fd = open(p, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        ssize_t got = fd >= 0 ? read(fd, s, sizeof s - 1) : -1;
        if (fd >= 0) close(fd);
        if (got > 0) {
            s[got] = 0;
            if (s[got - 1] == '\n') s[got - 1] = 0;
            if (mgr_usb_serial_ok(s)) mgr_copy(h->serial, sizeof h->serial, s);
        }
        k++;
    }
    return k;
}
#endif

/* The host for vmlib_main(); exe is this program's full path. */
static VmlibHost vlp_host(const char *exe, int (*snapshot)(int argc, char **argv))
{
    VmlibHost h;
    memset(&h, 0, sizeof h);
    h.has_attach = 0;
    h.exe = exe;
    h.platform = "Linux";
    h.settings_file = vlp_settings_file;
    h.default_library = vlp_default_library;
    h.read_file = vlp_read_file;
    h.is_dir = vlp_is_dir;
    h.is_file = vlp_is_file;
    h.full_path = vlp_full_path;
    h.list_dirs = vlp_list_dirs;
    h.running = vlp_running;
    h.spawn = vlp_spawn;
    h.ctl = vlp_ctl;
    h.kill = vlp_kill;
    h.snapshot = snapshot ? snapshot : vlp_snapshot_none;
    h.sleep_ms = vlp_sleep_ms;
#ifndef VMLIB_NO_USBIP
    h.usb_list = vlp_usb_list;
#endif
    return h;
}
/* this program's own path, for start */
static void vlp_self(char *out, size_t n)
{
    ssize_t k = readlink("/proc/self/exe", out, n - 1);
    out[k > 0 ? k : 0] = 0;
}
#endif /* VSLOP_VMLIB_POSIX_H */
