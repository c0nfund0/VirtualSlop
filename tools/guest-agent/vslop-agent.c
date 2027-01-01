/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vslop-agent - the guest side of vslop's shared clipboard and file
 * transfer, and (protocol 2) the guest's addresses, a clean shutdown or
 * restart, and setting the clock for the host; (protocol 3) the folder
 * shown once a batch of files dropped on the host's window is in, and
 * the top-level windows' rectangles for seamless mode while the host asks
 * (docs/GUEST_AGENT.md, docs/SEAMLESS_DESIGN.md). One source for Windows (MinGW, a GUI
 * program with no window shown) and Linux (static), linked with
 * src/ctl/agent_proto.c.
 *
 *   vslop-agent [options]          run: talk to vslop over the virtio-serial
 *                                  port "org.virtualslop.agent.0", or where
 *                                  there is none (vslop's HCS engine) over
 *                                  the Hyper-V socket AGP_HVSOCK_PORT
 *                                  (Windows AF_HYPERV to the parent, Linux
 *                                  AF_VSOCK to CID 2); reconnects with a
 *                                  backoff of 1 to 16 s
 *   vslop-agent send FILE...       hand files to the running agent, which
 *                                  sends them to the host's -agent-dir folder
 *                                  (Linux: --wait, --notify, --uri first,
 *                                  see send_mode())
 *   vslop-agent status             (Linux) ask the running agent whether it
 *                                  talks to the host: exit 0 connected,
 *                                  3 running but not connected (the reason
 *                                  printed), 1 not running
 *   vslop-agent --clock-service    (Linux, root: the vslop-clock systemd
 *                                  service) keep the clock with the RTC
 *                                  after the guest stood still, and set it
 *                                  for the desktop agent (near the RTC's
 *                                  time only); see clock_service()
 *   vslop-agent clock-ask SEC [NS] (Linux) ask that service to set SEC
 * Windows modes (one binary, chosen by flag - docs/GUEST_AGENT.md "Service
 * mode"):
 *   --interactive    the default: the desktop agent. With the vslop-agent-svc
 *                    service installed and running it does NOT open the port
 *                    itself: it connects to the service's local named pipe
 *                    and only clipboard/file frames cross the pipe. Without
 *                    the service it opens the port directly (standalone).
 *   --service        the Windows service (SCM entry point): owns the port,
 *                    answers the host's INFO/POWER/TIME itself (off/restart
 *                    and a bounded clock set only) and relays clipboard/file
 *                    frames to the interactive agent over the pipe.
 *   --standalone     always open the port directly, even if the service runs
 *   --selftest       (Windows) run the pipe/relay policy checks and exit
 * Options (both):
 *   --dir DIR        where files from the host land (default: Downloads\vslop
 *                    on Windows, ~/Downloads/vslop on Linux)
 *   --no-files / --no-clip   do not take part in that
 *   --no-power       do not shut down or restart when the host asks
 *   --no-time        do not set the clock when the host asks
 *   --no-open        do not open the folder when files arrive (Linux: it
 *                    is opened with xdg-open on a desktop, after a drop)
 * Linux only:
 *   --port PATH      the port device (default: found by name in sysfs)
 *   --vsock CID:PORT only the Hyper-V socket, as vsock CID:PORT (tests:
 *                    CID 1 is this machine); default without a port 2:50126
 *   --clip x11|wayland|none|file:PATH   clipboard backend (default: wayland
 *                    when WAYLAND_DISPLAY is set and wl-copy/wl-paste exist,
 *                    else x11 when DISPLAY is set and xclip exists, else
 *                    none); wayland on a desktop without the data-control
 *                    protocol (GNOME): through XWayland, told when something
 *                    was copied (clip_x11.h), as wl-paste would open a
 *                    window each time; file: a plain file, for tests
 *   --no-resize      do not switch the screen to the size the VM's window asks
 *                    for (an X11 desktop that does not do so itself, as Xfce)
 *   --drm DIR        instead of /sys/class/drm (tests)
 *   --once-hello     exit 0 as soon as the host answered hello (tests)
 *
 * What the host sends is untrusted like any input: names are cleaned with
 * agp_name_clean() again here, files are written under the folder only
 * (created new, never replacing one: "name (1).ext"), nothing received is
 * run or opened, sizes are checked against what was announced. A
 * shutdown is only ever off or restart (no command from the host is run);
 * a time outside AGP_TIME_MIN..AGP_TIME_MAX is refused. Setting the clock
 * needs the right to (Linux: root or CAP_SYS_TIME, else the clock
 * service; Windows: the "change the system time" privilege): without it
 * the host is told "denied".
 */
#ifdef _WIN32
#ifndef UNICODE
#define UNICODE
#endif
#define _WIN32_WINNT 0x0601
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <winsvc.h>
#include <wtsapi32.h>
#ifndef WTSLogonId
#define WTSLogonId ((WTS_INFO_CLASS)26)   /* not in older MinGW headers; the SDK value */
#endif
/* wtsapi32.dll's two functions, looked up at run time from System32 only:
 * every build line (Makefile, build.bat, CI) links the agent the same way
 * without naming the library. Not found: the query fails, and its callers
 * fail closed (no console session). */
typedef BOOL (WINAPI *va_wtsq_fn)(HANDLE, DWORD, WTS_INFO_CLASS, LPWSTR *, DWORD *);
typedef void (WINAPI *va_wtsf_fn)(PVOID);
static HMODULE va_wts_dll(void)
{
    static HMODULE m;
    static int tried;
    if (!tried) { tried = 1; m = LoadLibraryExW(L"wtsapi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); }
    return m;
}
static BOOL va_wts_query(HANDLE srv, DWORD s, WTS_INFO_CLASS c, LPWSTR *buf, DWORD *n)
{
    HMODULE m = va_wts_dll();
    va_wtsq_fn f = m ? (va_wtsq_fn)(void (*)(void))GetProcAddress(m, "WTSQuerySessionInformationW") : NULL;
    if (buf) *buf = NULL;
    return f ? f(srv, s, c, buf, n) : FALSE;
}
static void va_wts_free(PVOID p)
{
    HMODULE m = va_wts_dll();
    va_wtsf_fn f = m ? (va_wtsf_fn)(void (*)(void))GetProcAddress(m, "WTSFreeMemory") : NULL;
    if (f && p) f(p);
}
#define WTSQuerySessionInformationW va_wts_query
#define WTSFreeMemory va_wts_free
#include <sddl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <objbase.h>
#include <shobjidl.h>
#include <knownfolders.h>
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <linux/rtc.h>
#include <sys/ioctl.h>
#include <sys/timex.h>
#if defined(__has_include)
#if __has_include(<linux/vm_sockets.h>)
#include <linux/vm_sockets.h>
#define VA_HAVE_VM_SOCKETS 1
#endif
#endif
#ifndef VA_HAVE_VM_SOCKETS   /* the kernel's struct sockaddr_vm, for a system without its header */
struct sockaddr_vm { unsigned short svm_family, svm_reserved1; unsigned int svm_port, svm_cid; unsigned char svm_zero[4]; };
#endif
#ifndef AF_VSOCK
#define AF_VSOCK 40
#endif
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ctl/agent_proto.h"
#include "version.h"

#define AGENT_NAME "vslop-agent 3"
#define SEND_QUEUE 256
#define TEXT_MAX AGP_CLIP_MAX

#ifdef _WIN32
/* run modes (see the top comment) */
#define MODE_INTERACTIVE 0
#define MODE_SERVICE     1
#define MODE_STANDALONE  2
/* the pipe between the service and the interactive agent carries only
 * clipboard/file frames plus HELLO (the host's hello is forwarded so the
 * client knows the caps); everything else is dropped, never dispatched */
static int pipe_frame_allowed(uint16_t t)
{
    switch (t) {
    case AGP_HELLO: case AGP_CLIP_TEXT:
    case AGP_FILE_START: case AGP_FILE_DATA: case AGP_FILE_END:
    case AGP_FILE_DONE: case AGP_FILE_CANCEL:
    case AGP_DROP_BEGIN: case AGP_DROP_END:     /* protocol 3: the host's batch, for the desktop agent */
    case AGP_WIN_WATCH: case AGP_WIN_LIST:      /* seamless: the desktop agent lists the windows */
        return 1;
    default:
        return 0;   /* INFO/POWER/TIME_SET/REPLY/INFO and unknowns: never relayed */
    }
}
/* relay caps: one frame is at most AGP_BODY_MAX; a direction may have at
 * most RELAY_FRAMES frames / RELAY_BYTES bytes in flight; overflow cancels
 * the in-flight transfer toward that peer and is counted */
#define RELAY_FRAMES 64u
#define RELAY_BYTES  (16u << 20)
#define PIPE_NAME    L"\\\\.\\pipe\\vslop-agent"
#define SVC_NAME     L"vslop-agent-svc"
#define AGP_HELLO_PIPE 2u     /* HELLO flag: this hello came over the pipe */
static int g_mode = MODE_INTERACTIVE;
static HANDLE g_pipe = INVALID_HANDLE_VALUE;   /* interactive: our pipe to the service; service: the connected client */
static int g_pipe_bad;         /* service: this pipe is finished; the loop makes a new one (never inside a callback) */
static void svc_on_msg(uint16_t type, const uint8_t *b, uint32_t n);
#endif

static uint64_t hash64(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull ^ n;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

/* ------------------------------------------------------------ shared state */
static struct {
    int no_files, no_clip, once_hello, no_open, no_power, no_time;
    int connected;                 /* the port is open */
    int hello;                     /* the host answered */
    uint32_t hcaps;
    AgpDec dec;
    uint8_t *body;
    uint64_t clip_set_hash;        /* text we put on the clipboard (from the host) */
    uint64_t clip_sent_hash;       /* text we last sent */
    /* a file from the host */
    struct { int active; uint32_t id; uint64_t size, got; char name[AGP_NAME_OUT + 1]; } in;
    /* files to the host */
    char *q[SEND_QUEUE];
    int qtag[SEND_QUEUE];          /* who waits for it: send_over() (0: no one) */
    int qn;
    struct { int active, ended, tag; uint32_t id; uint64_t size, sent; char name[AGP_NAME_OUT + 1]; } out;
    uint32_t next_id;
    uint32_t received_batch;       /* files received since the folder was last shown */
    struct { uint32_t batch, files, got; } drop;   /* protocol 3: the host's batch (0: none) */
    struct { int watching; uint32_t seq; uint64_t hash; } win;   /* seamless: the host watches */
#ifdef _WIN32
    uint8_t *body2;                /* service mode: the pipe input decoder's buffer */
#endif
} ag;

/* Reconnecting (both transports): each attempt waits g_retry_ms after the
 * one before, doubled up to RETRY_MAX_MS while no host answers; back to
 * RETRY_MIN_MS once the host said hello, so a host that accepts and drops
 * the connection does not make a tight loop either. */
#define RETRY_MIN_MS 1000u
#define RETRY_MAX_MS 16000u
static uint32_t g_retry_ms = RETRY_MIN_MS;
static uint64_t g_retry_at;           /* ms on the loop's clock: the next attempt not before */
static int retry_due(uint64_t now) { return now >= g_retry_at; }
static void retry_tried(uint64_t now)
{
    g_retry_at = now + g_retry_ms;
    g_retry_ms = g_retry_ms >= RETRY_MAX_MS / 2 ? RETRY_MAX_MS : g_retry_ms * 2;
}

#if defined(__MINGW32__)
#define AGENT_PRINTF __attribute__((format(__MINGW_PRINTF_FORMAT, 1, 2)))
#elif defined(__GNUC__)
#define AGENT_PRINTF __attribute__((format(printf, 1, 2)))
#else
#define AGENT_PRINTF
#endif
static void say(const char *fmt, ...) AGENT_PRINTF;

/* platform: the port, the clipboard, files */
static int port_write(const void *p, size_t n);        /* all of it, 1 = ok */
static void clip_set(const char *t, size_t n);
static int in_create(uint32_t id);                       /* the partial file; 1 = ok */
static int in_write(const void *p, uint32_t n);
static int in_finish(const char *name, char *final, size_t cap);  /* 1 = renamed */
static void in_abort(void);
static int out_open(const char *path, uint64_t *size, const char **base);
static int out_read(uint64_t off, void *p, uint32_t n);
static void out_close(void);
static void send_over(int tag, const char *why);         /* a file to the host is over; why NULL: it arrived */
static void files_arrived(void);                         /* a file came outside a batch */
static void folder_show(void);                           /* the folder the files went to, on the desktop */
static int win_can(void);                                /* this desktop can list its windows (seamless) */
static int win_get(AgpWinList *l);                       /* the top-level windows now; 1 = ok */
static void win_watch_changed(void);                     /* start or stop the platform's polling */
static int ifs_get(AgpIfList *l);                        /* 1 = ok */
static int power_check(uint32_t action);                 /* AGP_R_OK, or why it cannot */
static int power_do(uint32_t action);                    /* AGP_R_*: started, or why not */
static int clock_set(uint64_t sec, uint32_t nsec);       /* AGP_R_* */

/* ------------------------------------------------------------ protocol */
static int send_msg(uint16_t type, const void *a, uint32_t an, const void *b, uint32_t bn)
{
    uint8_t h[AGP_HDR];
    agp_put_hdr(h, type, an + bn);
    if (!port_write(h, AGP_HDR)) return 0;
    if (an && !port_write(a, an)) return 0;
    if (bn && !port_write(b, bn)) return 0;
    return 1;
}
static void send_hello(void)
{
    uint8_t b[8];
    uint32_t caps = 0;
    if (!ag.no_clip) caps |= AGP_CAP_CLIP_TO_GUEST | AGP_CAP_CLIP_FROM_GUEST;
    if (!ag.no_files) caps |= AGP_CAP_FILES_TO_GUEST | AGP_CAP_FILES_FROM_GUEST | AGP_CAP_DROP;
    caps |= AGP_CAP_INFO;
    if (!ag.no_power) caps |= AGP_CAP_POWER;
    if (!ag.no_time) caps |= AGP_CAP_TIME;
    if (win_can()) caps |= AGP_CAP_WINDOWS;
    agp_p16(b, AGP_VERSION);
#ifdef _WIN32
    agp_p16(b + 2, (g_mode == MODE_INTERACTIVE && g_pipe != INVALID_HANDLE_VALUE) ? AGP_HELLO_PIPE : 0);
#else
    agp_p16(b + 2, 0);
#endif
    agp_p32(b + 4, caps);
    send_msg(AGP_HELLO, b, 8, AGENT_NAME, (uint32_t)strlen(AGENT_NAME));
}
static void send_done(uint32_t id, uint32_t st)
{
    uint8_t b[8];
    agp_p32(b, id); agp_p32(b + 4, st);
    send_msg(AGP_FILE_DONE, b, 8, NULL, 0);
}

static void send_reply(uint32_t id, uint16_t type, uint16_t st)
{
    uint8_t b[8];
    agp_p32(b, id); agp_p16(b + 4, type); agp_p16(b + 6, st);
    send_msg(AGP_REPLY, b, 8, NULL, 0);
}
/* ---- seamless mode: the window list when it changed (at once when the
 * host starts watching); the platform polls win_send() */
static void win_send(int force)
{
    static AgpWinList l;
    static uint8_t out[AGP_WINLIST_MAX];
    if (!ag.win.watching || !ag.hello) return;
    memset(&l, 0, sizeof l);
    if (!win_get(&l)) return;
    uint32_t k = agp_put_winlist(out, sizeof out, &l);   /* seq 0 here: the hash covers the rest */
    uint64_t h = hash64(out, k);
    if (!k || (!force && h == ag.win.hash)) return;
    agp_p32(out, ++ag.win.seq);
    if (send_msg(AGP_WIN_LIST, out, k, NULL, 0)) ag.win.hash = h;
}
static void on_win_watch(const uint8_t *b, uint32_t n)
{
    if (n != 4 || !win_can()) return;
    int on = agp_g32(b) != 0;
    if (on == ag.win.watching) { if (on) win_send(1); return; }
    ag.win.watching = on;
    say("seamless mode %s by the host", on ? "started" : "ended");
    win_watch_changed();
    if (on) win_send(1);
}

/* ---- protocol 2: the host's requests */
static void on_info_req(const uint8_t *b, uint32_t n)
{
    static AgpIfList l;
    static uint8_t out[AGP_INFO_MAX];
    if (n != 4) return;
    memset(&l, 0, sizeof l);
    if (!ifs_get(&l)) { send_reply(agp_g32(b), AGP_INFO_REQ, AGP_R_FAILED); return; }
    uint32_t k = agp_put_info(out, sizeof out, agp_g32(b), &l);
    if (k) send_msg(AGP_INFO, out, k, NULL, 0);
    else send_reply(agp_g32(b), AGP_INFO_REQ, AGP_R_FAILED);
}
static void on_power(const uint8_t *b, uint32_t n)
{
    if (n != 8) return;
    uint32_t id = agp_g32(b), act = agp_g32(b + 4);
    if (act != AGP_POWER_OFF && act != AGP_POWER_REBOOT) { send_reply(id, AGP_POWER, AGP_R_BAD); return; }
    if (ag.no_power) { send_reply(id, AGP_POWER, AGP_R_DENIED); return; }
    int r = power_check(act);
    if (r != AGP_R_OK) { say("cannot %s: %s", act == AGP_POWER_OFF ? "shut down" : "restart", agp_reply_text((uint32_t)r)); send_reply(id, AGP_POWER, (uint16_t)r); return; }
    say("the host asks to %s", act == AGP_POWER_OFF ? "shut down" : "restart");
    send_reply(id, AGP_POWER, AGP_R_OK);              /* first: the shutdown may end this program */
    r = power_do(act);
    if (r != AGP_R_OK) { say("%s failed", act == AGP_POWER_OFF ? "shutting down" : "restarting"); send_reply(id, AGP_POWER, (uint16_t)r); }
}
static void on_time_set(const uint8_t *b, uint32_t n)
{
    if (n != 16) return;
    uint32_t id = agp_g32(b), ns = agp_g32(b + 4);
    uint64_t sec = agp_g64(b + 8);
    int r;
    if (sec < AGP_TIME_MIN || sec > AGP_TIME_MAX || ns >= 1000000000u) r = AGP_R_BAD;
    else if (ag.no_time) r = AGP_R_DENIED;
    else r = clock_set(sec, ns);
    static int told;
    if (r != AGP_R_OK && !told) { told = 1; say("cannot set the clock: %s", agp_reply_text((uint32_t)r)); }
    send_reply(id, AGP_TIME_SET, (uint16_t)r);
}

/* The clipboard changed here: text in UTF-8 with LF line ends. */
static void clip_changed(const char *t, size_t n)
{
    if (!ag.hello || ag.no_clip || !(ag.hcaps & AGP_CAP_CLIP_FROM_GUEST) || n > AGP_CLIP_MAX || !n) return;
    if (!agp_utf8_ok((const uint8_t *)t, n)) return;
    uint64_t h = hash64(t, n);
    if (h == ag.clip_set_hash || h == ag.clip_sent_hash) return;   /* the host's own text, or already sent */
    if (send_msg(AGP_CLIP_TEXT, t, (uint32_t)n, NULL, 0)) {
        ag.clip_sent_hash = h;
        ag.clip_set_hash = 0;   /* the host's text is gone from here: copied again, it is news */
    }
}

static void in_drop(void)
{
    if (ag.in.active) in_abort();
    ag.in.active = 0;
}
static void on_file_start(const uint8_t *b, uint32_t n)
{
    uint32_t id, nl;
    uint64_t size;
    const uint8_t *nm;
    if (!agp_parse_file_start(b, n, &id, &size, &nm, &nl)) return;
    if (ag.in.active) { send_done(ag.in.id, AGP_E_PROTO); in_drop(); }
    if (ag.no_files) { send_done(id, AGP_E_REFUSED); return; }
    if (!agp_name_clean(nm, nl, ag.in.name)) { send_done(id, AGP_E_NAME); return; }
    if (!in_create(id)) { send_done(id, AGP_E_IO); return; }
    ag.in.active = 1; ag.in.id = id; ag.in.size = size; ag.in.got = 0;
}
static void on_file_data(const uint8_t *b, uint32_t n)
{
    if (n < 4 || !ag.in.active || agp_g32(b) != ag.in.id) return;
    uint32_t k = n - 4;
    if (k > ag.in.size - ag.in.got) { send_done(ag.in.id, AGP_E_PROTO); in_drop(); return; }
    if (k && !in_write(b + 4, k)) { send_done(ag.in.id, AGP_E_IO); in_drop(); return; }
    ag.in.got += k;
}
static void on_file_end(uint32_t id)
{
    if (!ag.in.active || id != ag.in.id) return;
    if (ag.in.got != ag.in.size) { send_done(id, AGP_E_PROTO); in_drop(); return; }
    char final[AGP_NAME_OUT + 16];
    ag.in.active = 0;
    if (!in_finish(ag.in.name, final, sizeof final)) { send_done(id, AGP_E_IO); return; }
    say("received %s (%llu bytes)", final, (unsigned long long)ag.in.size);
    send_done(id, AGP_E_OK);
    ag.received_batch++;
    if (ag.drop.batch) say("file %u of %u from the host", (unsigned)++ag.drop.got, (unsigned)ag.drop.files);
    else files_arrived();
}
/* Protocol 3: the host says a batch begins and ends; the folder is shown
 * once at its end if anything came. Nothing in it is opened or run. */
static void on_drop(uint16_t type, const uint8_t *b, uint32_t n)
{
    uint32_t bt, nf;
    if (ag.no_files || !agp_parse_drop(type, b, n, &bt, &nf)) return;
    if (type == AGP_DROP_BEGIN) {
        ag.drop.batch = bt; ag.drop.files = nf; ag.drop.got = 0;
        say("receiving %u file(s) from the host", (unsigned)nf);
        return;
    }
    if (bt != ag.drop.batch) return;
    say("drop done: %u of %u file(s) from the host in the folder", (unsigned)ag.drop.got, (unsigned)ag.drop.files);
    int show = ag.drop.got && !ag.no_open;
    ag.drop.batch = 0;
    ag.received_batch = 0;
    if (show) folder_show();
}

#define FILES_OFF "file transfer to the host is off for this VM (in vslop-manager: Settings, Shared folders, Drag and drop; or vslop -agent-files both)"
/* The file being sent is over (NULL: the host has it). */
static void out_over(const char *why)
{
    int tag = ag.out.tag;
    ag.out.tag = 0; ag.out.active = 0;
    out_close();
    send_over(tag, why);
}
static void out_next(void)
{
    while (!ag.out.active && ag.qn && ag.hello) {
        char *path = ag.q[0];
        int tag = ag.qtag[0];
        ag.qn--;
        memmove(ag.q, ag.q + 1, (size_t)ag.qn * sizeof ag.q[0]);
        memmove(ag.qtag, ag.qtag + 1, (size_t)ag.qn * sizeof ag.qtag[0]);
        uint64_t size;
        const char *base;
        if (!(ag.hcaps & AGP_CAP_FILES_FROM_GUEST)) { say("the host takes no files (vslop -agent-files)"); free(path); send_over(tag, FILES_OFF); continue; }
        if (!out_open(path, &size, &base)) { say("cannot send %s", path); free(path); send_over(tag, "it cannot be read"); continue; }
        if (!agp_name_clean((const uint8_t *)base, strlen(base), ag.out.name)) { say("cannot send %s: its name", path); out_close(); free(path); send_over(tag, "bad file name"); continue; }
        free(path);
        ag.out.tag = tag;
        ag.out.active = 1; ag.out.ended = 0; ag.out.id = ++ag.next_id; ag.out.size = size; ag.out.sent = 0;
        uint8_t h[16];
        agp_p32(h, ag.out.id); agp_p32(h + 4, 0); agp_p64(h + 8, size);
        send_msg(AGP_FILE_START, h, 16, ag.out.name, (uint32_t)strlen(ag.out.name));
    }
}
/* One chunk of the file being sent; 1 = more to do. */
static int out_step(void)
{
    static uint8_t chunk[AGP_CHUNK + 4];
    out_next();
    if (!ag.out.active || ag.out.ended) return 0;
    uint64_t left = ag.out.size - ag.out.sent;
    uint32_t k = left < AGP_CHUNK ? (uint32_t)left : AGP_CHUNK;
    agp_p32(chunk, ag.out.id);
    if (k && !out_read(ag.out.sent, chunk + 4, k)) {
        send_msg(AGP_FILE_CANCEL, chunk, 4, NULL, 0);
        say("sending %s stopped: read error", ag.out.name);
        out_over("read error");
        return ag.qn != 0;
    }
    if (k) send_msg(AGP_FILE_DATA, chunk, 4 + k, NULL, 0);
    ag.out.sent += k;
    if (ag.out.sent == ag.out.size) { send_msg(AGP_FILE_END, chunk, 4, NULL, 0); ag.out.ended = 1; }
    return !ag.out.ended;
}
static void queue_send(const char *path, int tag)
{
    char *c = ag.qn < SEND_QUEUE ? strdup(path) : NULL;
    if (!c) { say("too many files waiting; %s not sent", path); send_over(tag, "too many files waiting"); return; }
    ag.q[ag.qn] = c;
    ag.qtag[ag.qn++] = tag;
}

static void on_msg(uint16_t type, const uint8_t *b, uint32_t n)
{
    uint32_t id, st;
#ifdef _WIN32
    if (g_mode == MODE_SERVICE) { svc_on_msg(type, b, n); return; }   /* the service dispatches INFO/POWER/TIME itself, relays the rest */
#endif
    switch (type) {
    case AGP_HELLO: {
        uint16_t ver; uint32_t caps; char nm[AGP_AGENT_NAME_MAX + 1];
        if (!agp_parse_hello(b, n, &ver, &caps, nm)) return;
        if (!ag.hello) say("connected to %s (protocol %u, caps %u)", nm, ver, (unsigned)caps);
        ag.hello = 1; ag.hcaps = caps;
        /* Only a hello that asks for one is answered (the host started
         * again: a snapshot load). Answering every hello made a loop with
         * hosts that answer every hello too (0.5.1, Linux agent). Over the
         * pipe the service answers the host's request itself. */
        if ((agp_g16(b + 2) & AGP_HELLO_REQUEST)
#ifdef _WIN32
            && !(g_mode == MODE_INTERACTIVE && g_pipe != INVALID_HANDLE_VALUE)
#endif
            )
            send_hello();
        break; }
    case AGP_CLIP_TEXT:
        if (ag.no_clip || n > AGP_CLIP_MAX || !agp_utf8_ok(b, n)) return;
        ag.clip_set_hash = hash64(b, n);
#ifdef _WIN32
        ag.clip_sent_hash = 0;   /* ours is replaced: copied again, it is news (elsewhere the
                                  * clipboard is polled, and a late read of the old text would go back) */
#endif
        clip_set((const char *)b, n);
        break;
    case AGP_FILE_START: on_file_start(b, n); break;
    case AGP_FILE_DATA: on_file_data(b, n); break;
    case AGP_FILE_END: if (agp_parse_id(b, n, &id)) on_file_end(id); break;
    case AGP_FILE_CANCEL: if (agp_parse_id(b, n, &id) && ag.in.active && id == ag.in.id) in_drop(); break;
    case AGP_FILE_DONE:
        if (!agp_parse_done(b, n, &id, &st) || !ag.out.active || id != ag.out.id) return;
        if (st == AGP_E_OK) say("sent %s to the host", ag.out.name);
        else say("the host refused %s: %s", ag.out.name, agp_err_text(st));
        out_over(st == AGP_E_OK ? NULL : agp_err_text(st));
        break;
    case AGP_INFO_REQ: on_info_req(b, n); break;
    case AGP_POWER: on_power(b, n); break;
    case AGP_TIME_SET: on_time_set(b, n); break;
    case AGP_DROP_BEGIN: case AGP_DROP_END: on_drop(type, b, n); break;
    case AGP_WIN_WATCH: on_win_watch(b, n); break;
    case AGP_WIN_LIST: break;                       /* ours to send */
    case AGP_INFO: case AGP_REPLY: break;           /* ours to send, not to take */
    default:   /* a later protocol's request: say so, so the host can tell the user to update */
        send_reply(n >= 4 ? agp_g32(b) : 0, type, AGP_R_UNKNOWN);
        break;
    }
}
/* Bytes from the port. 0 = the stream is broken: reconnect. */
static int on_bytes(const uint8_t *p, size_t n)
{
    while (n) {
        size_t k = agp_dec_feed(&ag.dec, p, n);
        p += k; n -= k;
        if (ag.dec.bad) { say("the host's stream is broken; reconnecting"); return 0; }
        if (ag.dec.ready) { on_msg(ag.dec.type, ag.dec.body, ag.dec.len); agp_dec_next(&ag.dec); }
    }
    if (ag.hello) g_retry_ms = RETRY_MIN_MS;   /* the host answered: reconnect quickly next time */
    return 1;
}
static void session_start(void)
{
    agp_dec_init(&ag.dec, ag.body);
    ag.hello = 0; ag.hcaps = 0;
    ag.clip_sent_hash = 0;
    send_hello();
}
static void session_end(void)
{
    in_drop();
    ag.drop.batch = 0;
    if (ag.win.watching) { ag.win.watching = 0; win_watch_changed(); }   /* the host asks again in its next session */
    ag.hello = 0;
    if (ag.out.active) out_over("the connection to the host ended");
    int k = 0;   /* files someone waits for end here, the others wait for the next session */
    for (int i = 0; i < ag.qn; i++) {
        if (ag.qtag[i]) { free(ag.q[i]); send_over(ag.qtag[i], "the connection to the host ended"); }
        else { ag.q[k] = ag.q[i]; ag.qtag[k++] = 0; }
    }
    ag.qn = k;
}

/* Text with CR LF line ends to LF (in place); returns the new length. */
static size_t crlf_to_lf(char *t, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) if (!(t[i] == '\r' && i + 1 < n && t[i + 1] == '\n')) t[o++] = t[i];
    return o;
}

#ifdef _WIN32
/* ================================================================ Windows */
static void send_over(int tag, const char *why) { (void)tag; (void)why; }   /* "send" only queues here */
static HWND g_wnd;
static HANDLE g_port = INVALID_HANDLE_VALUE, g_rd_ev, g_wr_ev;   /* the port, or the Hyper-V socket (g_hv) */
static OVERLAPPED g_rd_ov;
static uint8_t g_rd_buf[65536];
static int g_rd_pending;
static int g_hv;                  /* g_port is a SOCKET: the Hyper-V socket */

/* ---- the Hyper-V socket (docs/GUEST_AGENT.md "Transports"): without
 * the virtio-serial port (vslop's HCS engine) the agent connects to the
 * parent partition's service AGP_HVSOCK_PORT. ws2_32.dll's functions are
 * looked up at run time from System32, as wtsapi32's: every build line
 * links the agent the same way without naming the library. */
#define VA_AF_HYPERV 34
#define VA_HV_PROTOCOL_RAW 1
#define VA_HVSOCKET_CONNECT_TIMEOUT 1
#define VA_CONNECT_MS 2000u
typedef struct { ADDRESS_FAMILY Family; USHORT Reserved; GUID VmId; GUID ServiceId; } VaSockaddrHv;
static const GUID va_hv_parent = { 0xa42e7cda, 0xd03f, 0x480c, { 0x9c, 0xc2, 0xa4, 0xde, 0x20, 0xab, 0xb8, 0x78 } };   /* HV_GUID_PARENT */
static struct {
    int tried, ok;
    int (WSAAPI *startup)(WORD, LPWSADATA);
    SOCKET (WSAAPI *socket_w)(int, int, int, LPWSAPROTOCOL_INFOW, GROUP, DWORD);
    int (WSAAPI *setopt)(SOCKET, int, int, const char *, int);
    int (WSAAPI *conn)(SOCKET, const struct sockaddr *, int);
    int (WSAAPI *recv_ov)(SOCKET, LPWSABUF, DWORD, LPDWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
    int (WSAAPI *send_ov)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
    BOOL (WSAAPI *ov_result)(SOCKET, LPWSAOVERLAPPED, LPDWORD, BOOL, LPDWORD);
    int (WSAAPI *close)(SOCKET);
    int (WSAAPI *lasterr)(void);
} va_ws;
static int va_ws_get(HMODULE m, const char *name, void *dst, size_t n)
{
    FARPROC f = GetProcAddress(m, name);
    if (!f || n != sizeof f) return 0;
    memcpy(dst, &f, n);   /* a function pointer of the field's own type */
    return 1;
}
#define VA_WS_FN(field, name) va_ws_get(m, name, &va_ws.field, sizeof va_ws.field)
static int va_ws_load(void)
{
    if (va_ws.tried) return va_ws.ok;
    va_ws.tried = 1;
    HMODULE m = LoadLibraryExW(L"ws2_32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    WSADATA wd;
    va_ws.ok = m && VA_WS_FN(startup, "WSAStartup") && VA_WS_FN(socket_w, "WSASocketW") && VA_WS_FN(setopt, "setsockopt") &&
               VA_WS_FN(conn, "connect") && VA_WS_FN(recv_ov, "WSARecv") && VA_WS_FN(send_ov, "WSASend") &&
               VA_WS_FN(ov_result, "WSAGetOverlappedResult") && VA_WS_FN(close, "closesocket") &&
               VA_WS_FN(lasterr, "WSAGetLastError") && va_ws.startup(MAKEWORD(2, 2), &wd) == 0;
    return va_ws.ok;
}
/* Connect to the host: 1 = g_port is the socket; 0 = *err says why. */
static int hv_open(DWORD *err)
{
    if (!va_ws_load()) { *err = ERROR_MOD_NOT_FOUND; return 0; }
    SOCKET s = va_ws.socket_w(VA_AF_HYPERV, SOCK_STREAM, VA_HV_PROTOCOL_RAW, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (s == INVALID_SOCKET) { *err = (DWORD)va_ws.lasterr(); return 0; }   /* WSAEAFNOSUPPORT: not a Hyper-V guest */
    DWORD to = VA_CONNECT_MS;
    va_ws.setopt(s, VA_HV_PROTOCOL_RAW, VA_HVSOCKET_CONNECT_TIMEOUT, (const char *)&to, sizeof to);
    VaSockaddrHv a;
    memset(&a, 0, sizeof a);
    a.Family = VA_AF_HYPERV;
    a.VmId = va_hv_parent;
    a.ServiceId.Data1 = AGP_HVSOCK_PORT;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const BYTE d4[8] = { 0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3 };
    memcpy(a.ServiceId.Data4, d4, 8);
    if (va_ws.conn(s, (const struct sockaddr *)&a, sizeof a)) {
        *err = (DWORD)va_ws.lasterr();
        va_ws.close(s);
        return 0;
    }
    g_port = (HANDLE)s;
    g_hv = 1;
    return 1;
}
static WCHAR g_dir[MAX_PATH], g_logpath[MAX_PATH];
static HANDLE g_in_h = INVALID_HANDLE_VALUE, g_out_h = INVALID_HANDLE_VALUE;
static WCHAR g_in_part[MAX_PATH + 64];
static DWORD g_last_open_tick;
#define WM_SENDQ (WM_APP + 1)
#define TIMER_PORT 1
#define TIMER_OPEN 2
static int svc_running(void);
static int pipe_connect(void);
static void pipe_close(void);

static void say(const char *fmt, ...)
{
    char b[1024];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(b, sizeof b - 2, fmt, a);
    va_end(a);
    if (n < 0) return;
    if ((size_t)n > sizeof b - 3) n = (int)sizeof b - 3;
    b[n++] = '\r'; b[n++] = '\n';
    HANDLE f = CreateFileW(g_logpath, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > (1 << 20)) {   /* keep it small: start again */
        CloseHandle(f);
        f = CreateFileW(g_logpath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f == INVALID_HANDLE_VALUE) return;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    char ts[32];
    int tn = snprintf(ts, sizeof ts, "%04u-%02u-%02u %02u:%02u:%02u ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    DWORD w;
    WriteFile(f, ts, (DWORD)tn, &w, NULL);
    WriteFile(f, b, (DWORD)n, &w, NULL);
    CloseHandle(f);
}

static char *w2u(const WCHAR *w, int wn, size_t *n)
{
    int k = WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL);
    if (k <= 0 && wn) return NULL;
    char *s = (char *)malloc((size_t)k + 1);
    if (!s) return NULL;
    if (k) WideCharToMultiByte(CP_UTF8, 0, w, wn, s, k, NULL, NULL);
    s[k] = 0;
    if (n) *n = (size_t)k;
    return s;
}
static WCHAR *u2w(const char *s, size_t n)
{
    int k = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, NULL, 0);
    if (k <= 0 && n) return NULL;
    WCHAR *w = (WCHAR *)malloc(((size_t)k + 1) * sizeof(WCHAR));
    if (!w) return NULL;
    if (k) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, w, k);
    w[k] = 0;
    return w;
}

/* ---- the port */
static void port_close(void)
{
    if (g_port == INVALID_HANDLE_VALUE) return;
    if (g_hv) {   /* closing the socket ends a pending read (its event is set) */
        va_ws.close((SOCKET)g_port);
        if (g_rd_pending) WaitForSingleObject(g_rd_ev, 2000);
        g_hv = 0;
    } else {
        CancelIo(g_port);
        if (g_rd_pending) { DWORD got; GetOverlappedResult(g_port, &g_rd_ov, &got, TRUE); }
        CloseHandle(g_port);
    }
    ResetEvent(g_rd_ev);   /* the ended read's: the loops wait on it only for the next one */
    g_port = INVALID_HANDLE_VALUE;
    g_rd_pending = 0;
    if (ag.connected) say("port closed");
    ag.connected = 0;
    session_end();
    /* the interactive agent cannot see that the host is gone: a file it was
     * sending would wait for its answer for good. A new pipe tells it */
    if (g_mode == MODE_SERVICE && g_pipe != INVALID_HANDLE_VALUE) g_pipe_bad = 1;
}
static void read_start(void)
{
    while (g_port != INVALID_HANDLE_VALUE && !g_rd_pending) {
        memset(&g_rd_ov, 0, sizeof g_rd_ov);
        g_rd_ov.hEvent = g_rd_ev;
        DWORD got = 0, e = 0;
        int done;
        if (g_hv) {
            WSABUF wb = { sizeof g_rd_buf, (char *)g_rd_buf };
            DWORD fl = 0;
            done = va_ws.recv_ov((SOCKET)g_port, &wb, 1, &got, &fl, &g_rd_ov, NULL) == 0;
            if (!done) e = (DWORD)va_ws.lasterr();
            if (done && !got) { say("the host closed the Hyper-V socket"); port_close(); return; }
        } else {
            done = ReadFile(g_port, g_rd_buf, sizeof g_rd_buf, &got, &g_rd_ov) != 0;
            if (!done) e = GetLastError();
        }
        if (done) {   /* done at once */
            if (got && !on_bytes(g_rd_buf, got)) { port_close(); return; }
            continue;
        }
        if (e == (g_hv ? (DWORD)WSA_IO_PENDING : ERROR_IO_PENDING)) { g_rd_pending = 1; return; }
        say("reading the %s failed (%lu)", g_hv ? "Hyper-V socket" : "port", e);
        port_close();
    }
}
static void read_done(void)
{
    DWORD got = 0;
    g_rd_pending = 0;
    if (g_hv) {
        DWORD fl = 0;
        if (!va_ws.ov_result((SOCKET)g_port, &g_rd_ov, &got, FALSE, &fl)) {
            say("reading the Hyper-V socket failed (%d)", va_ws.lasterr());
            port_close();
            return;
        }
        if (!got) { say("the host closed the Hyper-V socket"); port_close(); return; }
    } else if (!GetOverlappedResult(g_port, &g_rd_ov, &got, FALSE)) { say("reading the port failed (%lu)", GetLastError()); port_close(); return; }
    if (got && !on_bytes(g_rd_buf, got)) { port_close(); return; }
    read_start();
}
static DWORD g_open_err, g_hv_err;   /* the last reasons opening the port / the Hyper-V socket failed, said once */
/* The virtio-serial port when it is there, else the Hyper-V socket. */
static int port_open(void)
{
    if (g_port != INVALID_HANDLE_VALUE) return 1;
    g_port = CreateFileW(L"\\\\.\\Global\\" TEXT(AGP_PORT_NAME), GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED, NULL);
    DWORD e = g_port == INVALID_HANDLE_VALUE ? GetLastError() : 0, he = 0;
    /* no port (2, 3): vslop's HCS engine, or vslop without -agent */
    if ((e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) && hv_open(&he)) e = 0;
    if (g_port == INVALID_HANDLE_VALUE) {
        /* retried with a backoff: say why once per new reason (5: the
         * port's access list lets only administrators in - install.ps1
         * opens it to the desktop user; 2: no port and no host on the
         * Hyper-V socket) */
        if (e != g_open_err || he != g_hv_err) {
            g_open_err = e; g_hv_err = he;
            if (he) say("cannot reach the host: no agent port (is vslop running with -agent?) and no Hyper-V socket (error %lu%s)",
                        he, he == WSAEAFNOSUPPORT ? ": not a Hyper-V guest"
                          : he == WSAEACCES ? " WSAEACCES: access denied - this account may not open the Hyper-V socket"
                          : he == WSAECONNREFUSED ? " WSAECONNREFUSED: nothing listens on the host (vslop not running, or its "
                                                    "guest agent listener failed: see console.log)"
                          : he == WSAETIMEDOUT ? " WSAETIMEDOUT: the host did not answer" : "");
            else say("cannot open the port (error %lu%s)", e,
                     e == ERROR_ACCESS_DENIED ? ": access denied - run the guest tools' install.cmd again" :
                     e == ERROR_FILE_NOT_FOUND ? ": not there - is vslop running with -agent?" : "");
        }
        return 0;
    }
    g_open_err = 0; g_hv_err = 0;
    ag.connected = 1;
    if (g_hv) say("connected to the host's Hyper-V socket (port %u)", AGP_HVSOCK_PORT);
    else say("port open");
    session_start();
    read_start();
    return g_port != INVALID_HANDLE_VALUE;
}
/* port_open() when the backoff allows (the timers: every second) */
static void port_try(void)
{
    ULONGLONG now = GetTickCount64();
    if (g_port != INVALID_HANDLE_VALUE || !retry_due(now)) return;
    retry_tried(now);
    port_open();
}
static int pipe_write_raw(const void *p, size_t n);   /* below */
/* Wait for a write that is under way, but not for good: the other end may
 * have stopped reading (or be writing to us just now). */
#define PORT_WAIT_MS 30000u
#define PIPE_WAIT_MS (g_mode == MODE_SERVICE ? 10000u : 40000u)   /* ours outlasts the service's wait for the host */
static void write_wait(HANDLE h, OVERLAPPED *ov, DWORD ms)
{
    if (WaitForSingleObject(ov->hEvent, ms) == WAIT_TIMEOUT) { say("a write took over %lu s: given up", (unsigned long)(ms / 1000)); CancelIoEx(h, ov); }
}
static int port_write_raw(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n && g_port != INVALID_HANDLE_VALUE) {
        DWORD k = n > 32768 ? 32768 : (DWORD)n, put = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.hEvent = g_wr_ev;
        if (g_hv) {
            WSABUF wb = { k, (char *)b };
            DWORD fl = 0;
            int bad = va_ws.send_ov((SOCKET)g_port, &wb, 1, &put, 0, &ov, NULL) != 0;
            if (bad && va_ws.lasterr() == WSA_IO_PENDING) {
                write_wait(g_port, &ov, PORT_WAIT_MS);
                bad = !va_ws.ov_result((SOCKET)g_port, &ov, &put, TRUE, &fl);
            }
            if (bad) {
                say("writing the Hyper-V socket failed (%d)", va_ws.lasterr());
                port_close();
                return 0;
            }
        } else if (!WriteFile(g_port, b, k, &put, &ov)) {
            DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING) {
                write_wait(g_port, &ov, PORT_WAIT_MS);
                e = GetOverlappedResult(g_port, &ov, &put, TRUE) ? 0 : GetLastError();
            }
            if (e) {
                say("writing the port failed (%lu%s)", e, e == 554 /* ERROR_CANT_WAIT */ ? ": the host end is not open" : "");
                port_close();
                return 0;
            }
        }
        if (!put) { port_close(); return 0; }
        b += put; n -= put;
    }
    return n == 0;
}
static int port_write(const void *p, size_t n)
{
    /* interactive mode with the service connected: our transport is the
     * pipe (the service owns the port). Service and standalone write to
     * the port itself */
    if (g_mode == MODE_INTERACTIVE && g_pipe != INVALID_HANDLE_VALUE) return pipe_write_raw(p, n);
    return port_write_raw(p, n);
}

/* ---- the clipboard */
static void clip_set(const char *t, size_t n)
{
    /* LF -> CR LF for Windows programs */
    size_t extra = 0;
    for (size_t i = 0; i < n; i++) if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r')) extra++;
    char *c = (char *)malloc(n + extra + 1);
    if (!c) return;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) { if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r')) c[o++] = '\r'; c[o++] = t[i]; }
    WCHAR *w = u2w(c, o);
    free(c);
    if (!w) return;
    size_t wl = wcslen(w);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (wl + 1) * sizeof(WCHAR));
    if (g) {
        WCHAR *d = (WCHAR *)GlobalLock(g);
        memcpy(d, w, (wl + 1) * sizeof(WCHAR));
        GlobalUnlock(g);
        int ok = 0;
        for (int tries = 0; tries < 10 && !ok; tries++) {   /* another program may hold it for a moment */
            if (OpenClipboard(g_wnd)) {
                EmptyClipboard();
                ok = SetClipboardData(CF_UNICODETEXT, g) != NULL;
                CloseClipboard();
            } else Sleep(20);
        }
        if (!ok) { GlobalFree(g); say("could not set the clipboard"); }
    }
    free(w);
}
static void clip_read(void)
{
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(g_wnd)) return;
    HANDLE d = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *w = d ? (const WCHAR *)GlobalLock(d) : NULL;
    char *s = NULL;
    size_t n = 0;
    if (w) {
        size_t wl = 0, cap = GlobalSize(d) / sizeof(WCHAR);
        while (wl < cap && w[wl]) wl++;
        if (wl <= TEXT_MAX) s = w2u(w, (int)wl, &n);
        GlobalUnlock(d);
    }
    CloseClipboard();
    if (s) { n = crlf_to_lf(s, n); clip_changed(s, n); free(s); }
}

/* ---- files */
static int in_create(uint32_t id)
{
    CreateDirectoryW(g_dir, NULL);
    swprintf(g_in_part, sizeof g_in_part / sizeof g_in_part[0], L"%ls\\.vslop-partial-%u", g_dir, (unsigned)id);
    DeleteFileW(g_in_part);
    g_in_h = CreateFileW(g_in_part, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, NULL);
    return g_in_h != INVALID_HANDLE_VALUE;
}
static int in_write(const void *p, uint32_t n)
{
    DWORD w = 0;
    return WriteFile(g_in_h, p, n, &w, NULL) && w == n;
}
static void in_abort(void)
{
    if (g_in_h != INVALID_HANDLE_VALUE) CloseHandle(g_in_h);
    g_in_h = INVALID_HANDLE_VALUE;
    DeleteFileW(g_in_part);
}
static int in_finish(const char *name, char *final, size_t cap)
{
    CloseHandle(g_in_h);
    g_in_h = INVALID_HANDLE_VALUE;
    SetFileAttributesW(g_in_part, FILE_ATTRIBUTE_NORMAL);
    for (int k = 0; k < 100; k++) {
        char nm[AGP_NAME_OUT + 16];
        if (k == 0) snprintf(nm, sizeof nm, "%s", name);
        else if (!agp_name_variant(name, k, nm, sizeof nm)) break;
        WCHAR *w = u2w(nm, strlen(nm));
        if (!w) break;
        WCHAR dst[MAX_PATH + 300];
        swprintf(dst, sizeof dst / sizeof dst[0], L"%ls\\%ls", g_dir, w);
        free(w);
        if (MoveFileExW(g_in_part, dst, 0)) { snprintf(final, cap, "%s", nm); return 1; }   /* no REPLACE_EXISTING */
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) break;
    }
    DeleteFileW(g_in_part);
    return 0;
}
static int out_open(const char *path, uint64_t *size, const char **base)
{
    WCHAR *w = u2w(path, strlen(path));
    if (!w) return 0;
    g_out_h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (g_out_h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(g_out_h, &bi) || (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { out_close(); return 0; }
    *size = (uint64_t)bi.nFileSizeHigh << 32 | bi.nFileSizeLow;
    const char *b = path;
    for (const char *s = path; *s; s++) if (*s == '\\' || *s == '/') b = s + 1;
    *base = b;
    return 1;
}
static int out_read(uint64_t off, void *p, uint32_t n)
{
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(g_out_h, p, n, &got, &ov) && got == n;
}
static void out_close(void)
{
    if (g_out_h != INVALID_HANDLE_VALUE) CloseHandle(g_out_h);
    g_out_h = INVALID_HANDLE_VALUE;
}
static void files_arrived(void)
{
    /* show the folder once per batch (no file for 10 s before this one);
     * never anything that was received */
    DWORD now = GetTickCount();
    if (!ag.no_open && (ag.received_batch == 1 || now - g_last_open_tick > 10000)) folder_show();
    g_last_open_tick = now;
    ag.received_batch = 0;
}
static void folder_show(void) { ShellExecuteW(NULL, L"open", g_dir, NULL, NULL, SW_SHOWNORMAL); }

/* ---- seamless: the top-level windows (docs/SEAMLESS_DESIGN.md). DWM
 * through LoadLibrary (no import of dwmapi.dll). The service has no
 * desktop: it names the cap and relays WIN_WATCH/WIN_LIST to the desktop
 * agent behind its pipe, which lists. */
#define TIMER_WIN 3
#define VA_DWMWA_EXTENDED_FRAME_BOUNDS 9
#define VA_DWMWA_CLOAKED 14
typedef HRESULT (WINAPI *va_dwmattr_fn)(HWND, DWORD, PVOID, DWORD);
static va_dwmattr_fn va_dwm_attr(void)
{
    static va_dwmattr_fn f;
    static int tried;
    if (!tried) {
        tried = 1;
        HMODULE m = LoadLibraryExW(L"dwmapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (m) f = (va_dwmattr_fn)(void (*)(void))GetProcAddress(m, "DwmGetWindowAttribute");
    }
    return f;
}
static int win_can(void) { return 1; }
static BOOL CALLBACK win_enum_one(HWND w, LPARAM p)
{
    AgpWinList *l = (AgpWinList *)p;
    if (l->n >= AGP_WIN_MAX) return FALSE;
    if (w == g_wnd || !IsWindowVisible(w) || IsIconic(w)) return TRUE;
    WCHAR cls[32];
    if (GetClassNameW(w, cls, 32) && (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW"))) return TRUE;   /* the desktop */
    va_dwmattr_fn da = va_dwm_attr();
    DWORD cloaked = 0;
    if (da && SUCCEEDED(da(w, VA_DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;   /* another virtual desktop, a suspended app */
    RECT r;
    if (!(da && SUCCEEDED(da(w, VA_DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) && !GetWindowRect(w, &r)) return TRUE;
    if (r.right <= r.left || r.bottom <= r.top) return TRUE;
    AgpRect *o = &l->r[l->n++];
    o->x = r.left; o->y = r.top; o->w = (uint32_t)(r.right - r.left); o->h = (uint32_t)(r.bottom - r.top);
    return TRUE;
}
static int win_get(AgpWinList *l)
{
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw < 1 || sh < 1 || sw > (int)AGP_WIN_SCREEN_MAX || sh > (int)AGP_WIN_SCREEN_MAX) return 0;
    l->sw = (uint16_t)sw; l->sh = (uint16_t)sh; l->n = 0;
    EnumWindows(win_enum_one, (LPARAM)l);   /* top to bottom; the host needs only the union */
    return 1;
}
static void win_watch_changed(void)
{
    if (g_mode == MODE_SERVICE || !g_wnd) return;
    if (ag.win.watching) SetTimer(g_wnd, TIMER_WIN, 200, NULL);
    else KillTimer(g_wnd, TIMER_WIN);
}


/* ---- protocol 2: interfaces, power, clock */
static int prefix_ok(unsigned p, int fam) { return p <= (fam == 4 ? 32u : 128u); }
static int ifs_get(AgpIfList *l)
{
    ULONG sz = 32768;
    IP_ADAPTER_ADDRESSES *aa = NULL;
    ULONG r = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 3 && r == ERROR_BUFFER_OVERFLOW; tries++) {
        free(aa);
        aa = (IP_ADAPTER_ADDRESSES *)malloc(sz);
        if (!aa) return 0;
        r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, aa, &sz);
    }
    if (r != NO_ERROR) { free(aa); return 0; }
    for (IP_ADAPTER_ADDRESSES *a = aa; a && l->n < AGP_IFS; a = a->Next) {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->OperStatus != IfOperStatusUp) continue;
        AgpIf *f = &l->ifs[l->n];
        memset(f, 0, sizeof *f);
        size_t un = 0;
        char *u = a->FriendlyName ? w2u(a->FriendlyName, (int)wcslen(a->FriendlyName), &un) : NULL;
        snprintf(f->name, sizeof f->name, "%s", u && un ? u : "?");
        free(u);
        if (a->PhysicalAddressLength == 6) { memcpy(f->mac, a->PhysicalAddress, 6); f->has_mac = 1; }
        for (IP_ADAPTER_UNICAST_ADDRESS *ua = a->FirstUnicastAddress; ua && f->naddr < AGP_IF_ADDRS; ua = ua->Next) {
            const struct sockaddr *sa = ua->Address.lpSockaddr;
            AgpAddr *ad = &f->addr[f->naddr];
            if (!sa) continue;
            if (sa->sa_family == AF_INET) {
                const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
                memcpy(ad->a, &s4->sin_addr, 4);
                if (ad->a[0] == 127) continue;
                ad->family = 4;
            } else if (sa->sa_family == AF_INET6) {
                const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
                memcpy(ad->a, &s6->sin6_addr, 16);
                static const uint8_t lo6[16] = { [15] = 1 };
                if (!memcmp(ad->a, lo6, 16)) continue;
                ad->family = 6;
            } else continue;
            if (!prefix_ok(ua->OnLinkPrefixLength, ad->family)) continue;
            ad->prefix = ua->OnLinkPrefixLength;
            f->naddr++;
        }
        if (f->naddr || f->has_mac) l->n++;
    }
    free(aa);
    return 1;
}
/* A privilege of this program's token switched on: 1 = held and on. */
static int priv_on(const WCHAR *name)
{
    HANDLE t;
    TOKEN_PRIVILEGES tp;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return 0;
    memset(&tp, 0, sizeof tp);
    int ok = LookupPrivilegeValueW(NULL, name, &tp.Privileges[0].Luid);
    if (ok) {
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;   /* not ERROR_NOT_ALL_ASSIGNED */
    }
    CloseHandle(t);
    return ok;
}
static int power_check(uint32_t action)
{
    (void)action;
    /* the AGP_REPLY status is numeric only; the privilege name goes to the log */
    if (!priv_on(L"SeShutdownPrivilege")) { say("SeShutdownPrivilege is not held: shutdown denied"); return AGP_R_DENIED; }
    return AGP_R_OK;
}
static int power_do(uint32_t action)
{
    UINT how = (action == AGP_POWER_REBOOT ? EWX_REBOOT : EWX_POWEROFF) | EWX_FORCEIFHUNG;
    if (ExitWindowsEx(how, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED)) return AGP_R_OK;
    return GetLastError() == ERROR_PRIVILEGE_NOT_HELD ? AGP_R_DENIED : AGP_R_FAILED;
}
static int clock_set(uint64_t sec, uint32_t nsec)
{
    if (!priv_on(L"SeSystemtimePrivilege")) { say("SeSystemtimePrivilege is not held: clock set denied"); return AGP_R_DENIED; }
    uint64_t ft = (sec * 10000000ull + nsec / 100u) + 116444736000000000ull;   /* 100 ns since 1601 */
    FILETIME f;
    SYSTEMTIME st;
    f.dwLowDateTime = (DWORD)ft; f.dwHighDateTime = (DWORD)(ft >> 32);
    if (!FileTimeToSystemTime(&f, &st)) return AGP_R_BAD;
    if (SetSystemTime(&st)) return AGP_R_OK;
    return GetLastError() == ERROR_PRIVILEGE_NOT_HELD ? AGP_R_DENIED : AGP_R_FAILED;
}

/* "Send to > VirtualSlop host" for this user: a shortcut to this program
 * with "send", and this program's icon. One that is there already only gets
 * the icon if it has none (made by an agent before 0.7, whose program had
 * no icon to show). */
static void sendto_shortcut(void)
{
    WCHAR *st = NULL, exe[MAX_PATH], lnk[MAX_PATH + 64];
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_SendTo, 0, NULL, &st))) return;
    swprintf(lnk, sizeof lnk / sizeof lnk[0], L"%ls\\VirtualSlop host.lnk", st);
    CoTaskMemFree(st);
    int there = GetFileAttributesW(lnk) != INVALID_FILE_ATTRIBUTES;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return;
    IShellLinkW *sl = NULL;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) return;
    IPersistFile *pf = NULL;
    if (SUCCEEDED(sl->lpVtbl->QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
        WCHAR ico[MAX_PATH] = L"";
        int k = 0, ok = 1;
        if (there) ok = SUCCEEDED(pf->lpVtbl->Load(pf, lnk, STGM_READWRITE)) &&
                        SUCCEEDED(sl->lpVtbl->GetIconLocation(sl, ico, MAX_PATH, &k)) && !ico[0];
        else {
            sl->lpVtbl->SetPath(sl, exe);
            sl->lpVtbl->SetArguments(sl, L"send");
            sl->lpVtbl->SetDescription(sl, L"Send to the vslop host's transfer folder");
        }
        if (ok) {
            sl->lpVtbl->SetIconLocation(sl, exe, 0);
            if (SUCCEEDED(pf->lpVtbl->Save(pf, lnk, TRUE)))
                SHChangeNotify(there ? SHCNE_UPDATEITEM : SHCNE_CREATE, SHCNF_PATHW, lnk, NULL);
        }
        pf->lpVtbl->Release(pf);
    }
    sl->lpVtbl->Release(sl);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CLIPBOARDUPDATE: if (ag.connected) clip_read(); return 0;
    case WM_TIMER:
        if (w == TIMER_PORT) {
            /* with the service installed and running, it owns the port: we
             * use the pipe; without it (or --standalone) we open the port */
            if (g_mode != MODE_STANDALONE && svc_running()) {
                if (g_port != INVALID_HANDLE_VALUE) port_close();
                if (g_pipe == INVALID_HANDLE_VALUE) pipe_connect();
            } else if (g_pipe != INVALID_HANDLE_VALUE) {
                pipe_close();
                port_try();
            } else port_try();
        }
        return 0;
    case WM_COPYDATA: {   /* "vslop-agent send FILE...": UTF-16 paths, NUL-separated */
        const COPYDATASTRUCT *cd = (const COPYDATASTRUCT *)l;
        if (cd->dwData != 0x56534E44u || cd->cbData > (1u << 20) || cd->cbData % 2) return FALSE;
        const WCHAR *p = (const WCHAR *)cd->lpData;
        size_t nw = cd->cbData / 2, i = 0;
        while (i < nw) {
            size_t k = 0;
            while (i + k < nw && p[i + k]) k++;
            if (k) { char *u = w2u(p + i, (int)k, NULL); if (u) { queue_send(u, 0); free(u); } }
            i += k + 1;
        }
        PostMessageW(h, WM_SENDQ, 0, 0);
        return TRUE; }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int send_mode(int argc, WCHAR **argv)
{
    HWND h = FindWindowW(L"VslopAgentWnd", NULL);
    if (!h) { MessageBoxW(NULL, L"The vslop agent is not running (it starts at logon).", L"vslop", MB_ICONWARNING); return 1; }
    size_t cap = 0, n = 0;
    WCHAR *buf = NULL;
    for (int i = 2; i < argc; i++) {
        WCHAR full[MAX_PATH * 4];
        DWORD k = GetFullPathNameW(argv[i], sizeof full / sizeof full[0], full, NULL);
        if (!k || k >= sizeof full / sizeof full[0]) continue;
        if (n + k + 1 > cap) {
            cap = (n + k + 1) * 2;
            WCHAR *nb = (WCHAR *)realloc(buf, cap * sizeof(WCHAR));
            if (!nb) break;
            buf = nb;
        }
        memcpy(buf + n, full, k * sizeof(WCHAR));
        n += k;
        buf[n++] = 0;
    }
    if (!n) { free(buf); return 1; }
    COPYDATASTRUCT cd = { 0x56534E44u, (DWORD)(n * sizeof(WCHAR)), buf };
    DWORD_PTR r = 0;
    SendMessageTimeoutW(h, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &r);
    free(buf);
    return r ? 0 : 1;
}

/* ================================================================ service mode
 * One binary, explicit modes: --service runs as the Windows service
 * vslop-agent-svc (its own virtual account NT SERVICE\vslop-agent-svc) and
 * owns the virtio-serial port; it answers the host's INFO/POWER/TIME_SET
 * itself and relays only clipboard/file frames to the interactive agent
 * over the local named pipe \\.\pipe\vslop-agent. The pipe's DACL grants
 * only the service SID and the active console session's user SID, and no
 * client may create pipe instances. See docs/GUEST_AGENT.md "Service mode". */
static HANDLE g_pipe_srv = INVALID_HANDLE_VALUE;   /* the listening instance (service) */
static HANDLE g_pipe_ev, g_svc_ev, g_sess_timer;
static OVERLAPPED g_pipe_ov;
static int g_pipe_pending, g_pipe_connect_pending, g_pipe_hello;
static AgpDec g_pdec;
static DWORD g_sess_cur = 0xFFFFFFFF;
static WCHAR g_logon_cur[64] = L"";   /* the logon SID the pipe DACL was built for */
static uint32_t g_relay[2];       /* bytes in flight per direction (port->pipe, pipe->port) */
static uint32_t g_relay_drops;
static uint32_t g_in_id, g_out_id;   /* the FILE_START last forwarded per direction, for cancellation */
static SERVICE_STATUS g_svc_st;
static SERVICE_STATUS_HANDLE g_svc_h;
static void pipe_on_msg(uint16_t type, const uint8_t *b, uint32_t n);

/* ---- relay accounting: a direction may have RELAY_BYTES in flight; over
 * the cap the frame is dropped and counted (the in-flight file transfer
 * toward that peer is cancelled by the session reset on disconnect) */
static int relay_note(int dir, uint32_t n)
{
    if (g_relay[dir] + n > RELAY_BYTES) { g_relay_drops++; say("relay dir %d over the %u-byte cap: dropped (%u)", dir, RELAY_BYTES, g_relay_drops); return 0; }
    g_relay[dir] += n;
    return 1;
}
static void relay_done(int dir, uint32_t n)
{
    if (g_relay[dir] >= n) g_relay[dir] -= n; else g_relay[dir] = 0;
}

/* ---- the pipe write (both roles) */
static void pipe_close(void)
{
    if (g_pipe == INVALID_HANDLE_VALUE) return;
    CancelIo(g_pipe);
    CloseHandle(g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
    g_pipe_pending = 0;
    if (ag.connected) say("pipe closed");
    ag.connected = 0;
    session_end();
}
/* The pipe failed: the interactive agent connects again (its timer), the
 * service's loop makes a new pipe. */
static void pipe_drop(void)
{
    if (g_mode == MODE_SERVICE) g_pipe_bad = 1;
    else pipe_close();
}
static int pipe_write_raw(const void *p, size_t n)
{
    if (g_pipe == INVALID_HANDLE_VALUE || g_pipe_bad) return 0;
    const uint8_t *b = (const uint8_t *)p;
    while (n) {
        DWORD k = n > 32768 ? 32768 : (DWORD)n, put = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.hEvent = g_wr_ev;
        if (!WriteFile(g_pipe, b, k, &put, &ov)) {
            DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING) {
                write_wait(g_pipe, &ov, PIPE_WAIT_MS);
                e = GetOverlappedResult(g_pipe, &ov, &put, TRUE) ? 0 : GetLastError();
            }
            if (e) {
                say("writing the pipe failed (%lu)", e);
                pipe_drop();
                return 0;
            }
        }
        if (!put) { pipe_drop(); return 0; }
        b += put; n -= put;
    }
    return 1;
}

/* ---- session and identity (no SeTcb needed from session 0) */
static int sid_str_of(const WCHAR *account, WCHAR *out, size_t cap)
{
    DWORD sz = 0, dn = 256;
    WCHAR dom[256];
    SID_NAME_USE nu;
    LookupAccountNameW(NULL, account, NULL, &sz, dom, &dn, &nu);
    if (!sz) return 0;
    PSID sid = (PSID)malloc(sz);
    if (!sid) return 0;
    int ok = LookupAccountNameW(NULL, account, sid, &sz, dom, &dn, &nu) != 0;
    LPWSTR s = NULL;
    if (ok) ok = ConvertSidToStringSidW(sid, &s) != 0 && s && wcslen(s) < cap;
    if (ok) wcscpy_s(out, cap, s);
    if (s) LocalFree(s);
    free(sid);
    return ok;
}
/* A logon LUID to its SID string (S-1-5-5-<LUID>). Pure; 0 = invalid: a NULL
 * LUID (WTSLogonId failed) or an all-zero LUID never names a logon session. */
static int logon_sid_of(const LUID *luid, WCHAR *out, size_t cap)
{
    if (!luid || (luid->LowPart == 0 && luid->HighPart == 0)) return 0;
    swprintf(out, cap, L"S-1-5-5-%lu-%lu", (unsigned long)luid->HighPart, (unsigned long)luid->LowPart);
    return 1;
}
/* The active console session's user account SID and its logon SID
 * (S-1-5-5-<LUID>, which binds the pipe to THIS logon session, not just the
 * account - the same account in a second session gets a different logon
 * SID and is refused). Remote sessions (protocol type != console) are
 * refused. 1 = ok (sidout filled when given; logon_out filled when given).
 * FAIL CLOSED: when logon_out is requested, a WTSLogonId lookup failure or
 * an invalid LUID fails the whole call - there is never an empty logon SID. */
static int session_user(WCHAR *sidout, size_t cap, DWORD *sess_out, WCHAR *logon_out, size_t lcap)
{
    DWORD s = WTSGetActiveConsoleSessionId();
    if (s == 0xFFFFFFFF) return 0;   /* no console session: fail closed */
    DWORD *proto = NULL, n = 0;
    if (!WTSQuerySessionInformationW(NULL, s, WTSClientProtocolType, (LPWSTR *)&proto, &n) || !proto) return 0;
    int ok = (*proto == 0);   /* 0 = console; ICA/RDP refused */
    WTSFreeMemory(proto);
    LPWSTR user = NULL;
    n = 0;
    if (ok && (!WTSQuerySessionInformationW(NULL, s, WTSUserName, &user, &n) || !user || !*user)) ok = 0;
    if (ok && sidout) ok = sid_str_of(user, sidout, cap);
    if (user) WTSFreeMemory(user);
    if (ok && logon_out) {
        LUID *luid = NULL;
        n = 0;
        if (WTSQuerySessionInformationW(NULL, s, WTSLogonId, (LPWSTR *)&luid, &n) && n >= sizeof(LUID) &&
            logon_sid_of(luid, logon_out, lcap))
            ok = 1;
        else
            ok = 0;   /* WTSLogonId failed or returned an invalid LUID: fail closed */
        if (luid) WTSFreeMemory(luid);
    }
    if (ok && sess_out) *sess_out = s;
    return ok;
}
/* Pure: the pipe's DACL as SDDL from the service SID and the logon SID.
 * The desktop client is bound to the logon SID ONLY - the account SID is
 * never an ACE (the same account in another logon session is refused), and
 * without a valid logon SID the pipe is service-only (fail closed). Never
 * the interactive-users group; clients get no FILE_CREATE_PIPE_INSTANCE
 * (the DACL grants GA only). */
static int pipe_sddl_from(WCHAR *out, size_t cap, const WCHAR *svc, const WCHAR *logon)
{
    if (!svc || !svc[0]) return 0;
    if (logon && logon[0])
        swprintf(out, cap, L"D:P(A;;GA;;;%ls)(A;;GA;;;%ls)", svc, logon);
    else
        swprintf(out, cap, L"D:P(A;;GA;;;%ls)", svc);
    return 1;
}
static int build_pipe_sddl(WCHAR *out, size_t cap)
{
    WCHAR svc[300] = L"", logon[64] = L"";
    if (!sid_str_of(L"NT SERVICE\\" SVC_NAME, svc, 300) && !sid_str_of(NULL, svc, 300)) return 0;
    if (!session_user(NULL, 0, NULL, logon, 64)) logon[0] = 0;   /* fail closed: no valid logon SID */
    return pipe_sddl_from(out, cap, svc, logon);
}
/* Pure: did the active session identity change? The numeric session ID alone
 * is not enough: WTS can reuse it across logoff/logon, so the logon SID is
 * compared too (empty string = no usable session, fail closed). */
static int identity_differs(DWORD sess_a, const WCHAR *logon_a, DWORD sess_b, const WCHAR *logon_b)
{
    if (sess_a != sess_b) return 1;
    const WCHAR *x = logon_a ? logon_a : L"", *y = logon_b ? logon_b : L"";
    return wcscmp(x, y) != 0;
}
/* Is the pipe client the interactive agent in the active console session?
 * Image under Program Files (Administrators-only writes) or the guest
 * tools disc's agent folder, and its session id = the active console
 * session. The pipe DACL already limits who can connect at all. */
static int path_eq_ci(const WCHAR *a, const WCHAR *b) { return !_wcsicmp(a, b); }
static int client_image_ok(const WCHAR *img)
{
    WCHAR pf[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROGRAM_FILES, NULL, 0, pf))) {
        WCHAR want[MAX_PATH + 40];
        swprintf(want, sizeof want / sizeof want[0], L"%ls\\vslop-tools\\agent\\vslop-agent.exe", pf);
        if (path_eq_ci(img, want)) return 1;
    }
    static const WCHAR disc_suf[] = L"\\agent\\vslop-agent.exe";   /* the tools disc: <drive>:\agent\vslop-agent.exe */
    size_t l = wcslen(img), sl = wcslen(disc_suf);
    if (l >= sl && img[1] == L':' && img[2] == L'\\' && !_wcsicmp(img + l - sl, disc_suf)) return 1;
    return 0;
}
static int g_selftest;   /* --selftest: its own pipe name, any client */
static const WCHAR *g_pipe_name = PIPE_NAME;
static int client_ok(void)
{
    if (g_selftest) return 1;
    DWORD pid = 0;
    if (g_pipe == INVALID_HANDLE_VALUE || !GetNamedPipeClientProcessId(g_pipe, &pid)) return 0;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return 0;
    WCHAR img[1024];
    DWORD sz = 1024;
    int ok = QueryFullProcessImageNameW(p, 0, img, &sz) && client_image_ok(img);
    if (ok) {
        DWORD sess = 0xFFFFFFFF;
        if (!ProcessIdToSessionId(pid, &sess)) ok = 0;
        else if (sess != WTSGetActiveConsoleSessionId()) ok = 0;
    }
    CloseHandle(p);
    if (!ok) say("pipe client pid %lu refused (image or session)", pid);
    return ok;
}

/* ---- the pipe server (service) */
/* g_pipe is g_pipe_srv once a client is there: one handle, closed once. A
 * read or connect under way is ended first: both use g_pipe_ov, and a
 * g_pipe_pending left behind meant the next client was never read. */
static void pipe_server_close(void)
{
    if (g_pipe_srv != INVALID_HANDLE_VALUE) {
        if (g_pipe_pending || g_pipe_connect_pending == 1) {
            DWORD got;
            CancelIoEx(g_pipe_srv, &g_pipe_ov);
            GetOverlappedResult(g_pipe_srv, &g_pipe_ov, &got, TRUE);
        }
        if (g_pipe != INVALID_HANDLE_VALUE) DisconnectNamedPipe(g_pipe);
        CloseHandle(g_pipe_srv);
    }
    g_pipe = g_pipe_srv = INVALID_HANDLE_VALUE;
    g_pipe_pending = g_pipe_connect_pending = g_pipe_hello = g_pipe_bad = 0;
    agp_dec_init(&g_pdec, ag.body2);   /* not the rest of the last client's frame */
    ResetEvent(g_pipe_ev);
}
static void pipe_server_restart(void)
{
    pipe_server_close();
    WCHAR sddl[700];
    if (!build_pipe_sddl(sddl, 700)) { say("no service SID: the pipe is not recreated"); return; }
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) { say("pipe SDDL refused (%lu)", GetLastError()); return; }
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof sa; sa.lpSecurityDescriptor = sd; sa.bInheritHandle = FALSE;
    HANDLE h = CreateNamedPipeW(g_pipe_name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                                1, 65536, 65536, 0, &sa);
    LocalFree(sd);
    if (h == INVALID_HANDLE_VALUE) { say("cannot make the pipe (%lu)", GetLastError()); return; }
    g_pipe_srv = h;
    memset(&g_pipe_ov, 0, sizeof g_pipe_ov);
    g_pipe_ov.hEvent = g_pipe_ev;
    if (!ConnectNamedPipe(h, &g_pipe_ov)) {
        DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) g_pipe_connect_pending = 1;
        else if (e == ERROR_PIPE_CONNECTED) { g_pipe_connect_pending = 2; SetEvent(g_pipe_ev); }   /* came in between: taken by the loop */
        else { say("ConnectNamedPipe failed (%lu)", e); CloseHandle(h); g_pipe_srv = INVALID_HANDLE_VALUE; }
    }
}

/* ---- pipe reads (both roles; the dispatcher differs by mode). Their own
 * buffer: the service has a read under way on the port at the same time */
static uint8_t g_pipe_buf[65536];
static int pipe_on_bytes(const uint8_t *p, size_t n)
{
    while (n) {
        size_t k = agp_dec_feed(&g_pdec, p, n);
        p += k; n -= k;
        if (g_pdec.bad) { say("the pipe stream is broken"); return 0; }
        if (g_pdec.ready) { pipe_on_msg(g_pdec.type, g_pdec.body, g_pdec.len); agp_dec_next(&g_pdec); }
        if (g_pipe_bad) return 0;
    }
    return 1;
}
static void pipe_read_start(void)
{
    while (g_pipe != INVALID_HANDLE_VALUE && !g_pipe_pending && !g_pipe_bad) {
        memset(&g_pipe_ov, 0, sizeof g_pipe_ov);
        g_pipe_ov.hEvent = g_pipe_ev;
        DWORD got = 0;
        if (ReadFile(g_pipe, g_pipe_buf, sizeof g_pipe_buf, &got, &g_pipe_ov)) {
            if (got && !(g_mode == MODE_SERVICE ? pipe_on_bytes(g_pipe_buf, got) : on_bytes(g_pipe_buf, got))) { pipe_drop(); return; }
            continue;
        }
        if (GetLastError() == ERROR_IO_PENDING) { g_pipe_pending = 1; return; }
        say("reading the pipe failed (%lu)", GetLastError());
        pipe_drop();
        return;
    }
}
static void pipe_read_done(void)
{
    DWORD got = 0;
    g_pipe_pending = 0;
    if (!GetOverlappedResult(g_pipe, &g_pipe_ov, &got, FALSE)) {
        pipe_drop();
        return;
    }
    if (got && !(g_mode == MODE_SERVICE ? pipe_on_bytes(g_pipe_buf, got) : on_bytes(g_pipe_buf, got))) { pipe_drop(); return; }
    pipe_read_start();
}
/* The pipe server must be the exact SCM service: the SCM's own record
 * (vslop-agent-svc RUNNING with THIS pid, from QueryServiceStatusEx) must
 * match the pipe's server pid, and the image must be the installed agent in
 * session 0. The pipe name or an image path alone prove nothing - any local
 * process could squat them; no shared secret is used. */
static int server_ok(void)
{
    DWORD pid = 0;
    if (g_pipe == INVALID_HANDLE_VALUE || !GetNamedPipeServerProcessId(g_pipe, &pid)) return 0;
    int scm_ok = 0;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE sv = OpenServiceW(scm, SVC_NAME, SERVICE_QUERY_STATUS);
        if (sv) {
            SERVICE_STATUS_PROCESS st;
            DWORD need = 0;
            if (QueryServiceStatusEx(sv, SC_STATUS_PROCESS_INFO, (LPBYTE)&st, sizeof st, &need))
                scm_ok = (st.dwCurrentState == SERVICE_RUNNING && st.dwProcessId != 0 && st.dwProcessId == pid);
            if (!scm_ok) say("SCM does not confirm %ls running as pid %lu", SVC_NAME, (unsigned long)pid);
            CloseServiceHandle(sv);
        }
        CloseServiceHandle(scm);
    }
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return 0;
    WCHAR img[1024];
    DWORD sz = 1024;
    int ok = QueryFullProcessImageNameW(p, 0, img, &sz) && client_image_ok(img);
    if (ok) {
        DWORD sess = 0xFFFFFFFF;
        if (!ProcessIdToSessionId(pid, &sess) || sess != 0) ok = 0;   /* session 0: the service */
    }
    CloseHandle(p);
    if (!ok) say("pipe server pid %lu refused (image or session)", pid);
    return scm_ok && ok;
}
/* The interactive client connecting to the service's pipe */
static int svc_running(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return 0;
    SC_HANDLE s = OpenServiceW(scm, SVC_NAME, SERVICE_QUERY_STATUS);
    int r = 0;
    if (s) {
        SERVICE_STATUS st;
        if (QueryServiceStatus(s, &st)) r = (st.dwCurrentState == SERVICE_RUNNING);
        CloseServiceHandle(s);
    }
    CloseServiceHandle(scm);
    return r;
}
static int pipe_connect(void)
{
    if (g_pipe != INVALID_HANDLE_VALUE) return 1;
    HANDLE h = CreateFileW(PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    g_pipe = h;
    if (!server_ok()) {   /* not our service: refuse, never fall back silently */
        say("the pipe's server is not the vslop agent service; not connecting");
        pipe_close();
        return 0;
    }
    ag.connected = 1;
    say("connected to the agent service's pipe");
    session_start();
    pipe_read_start();
    return 1;
}

/* ---- service-side dispatch: port input. INFO/POWER/TIME are answered here;
 * clip/file (and the host's HELLO, so the client learns the caps) are
 * relayed to the pipe client */
/* Relay failure keeps the wire contract: a host->guest transfer is ended
 * toward the host with FILE_DONE(id, AGP_E_CANCELLED) (the receiver's
 * terminal response); a guest->host transfer is cancelled toward the host
 * with FILE_CANCEL(id) (the sender's). AGP_R_* stays on AGP_REPLY only. */
static void relay_cancel_to_port(int incoming)
{
    uint32_t id = incoming ? g_in_id : g_out_id;
    if (!id) return;
    uint8_t h[AGP_HDR], b[8];
    if (incoming) {   /* host->guest: the receiver's terminal response to the host */
        agp_put_hdr(h, AGP_FILE_DONE, 8);
        agp_p32(b, id); agp_p32(b + 4, AGP_E_CANCELLED);
        port_write_raw(h, AGP_HDR);
        port_write_raw(b, 8);
    } else {          /* guest->host: the sender's cancellation to the host */
        agp_put_hdr(h, AGP_FILE_CANCEL, 4);
        agp_p32(b, id);
        port_write_raw(h, AGP_HDR);
        port_write_raw(b, 4);
    }
    /* a failed port is itself the host-visible signal; this is best effort */
}
static void pipe_forward(uint16_t type, const uint8_t *b, uint32_t n)
{
    if (g_pipe == INVALID_HANDLE_VALUE || !g_pipe_hello || g_pipe_bad) return;   /* no session: dropped; clock/power are answered directly, never via the pipe */
    if (type == AGP_FILE_START && n >= 4) g_in_id = agp_g32(b);
    if (!relay_note(0, AGP_HDR + n)) return;
    uint8_t h[AGP_HDR];
    agp_put_hdr(h, type, n);
    int ok = pipe_write_raw(h, AGP_HDR) && (!n || pipe_write_raw(b, n));
    relay_done(0, AGP_HDR + n);
    if (!ok) { say("relay to the pipe failed; telling the host the transfer is cancelled"); relay_cancel_to_port(1); }
}
static uint8_t g_host_hello[256];   /* the host's last hello, for an interactive agent that starts later */
static uint32_t g_host_hello_n;
static void svc_on_msg(uint16_t type, const uint8_t *b, uint32_t n)
{
    switch (type) {
    case AGP_HELLO: {
        uint16_t ver; uint32_t caps; char nm[AGP_AGENT_NAME_MAX + 1];
        if (!agp_parse_hello(b, n, &ver, &caps, nm)) return;
        ag.hello = 1; ag.hcaps = caps;
        g_host_hello_n = n <= sizeof g_host_hello ? n : 0;
        memcpy(g_host_hello, b, g_host_hello_n);
        if (agp_g16(b + 2) & AGP_HELLO_REQUEST) send_hello();   /* answered here, on the port */
        pipe_forward(type, b, n);
        break; }
    case AGP_INFO_REQ: on_info_req(b, n); break;
    case AGP_POWER: on_power(b, n); break;
    case AGP_TIME_SET: on_time_set(b, n); break;
    default:
        if (pipe_frame_allowed(type)) pipe_forward(type, b, n);
        else send_reply(n >= 4 ? agp_g32(b) : 0, type, AGP_R_UNKNOWN);
        break;
    }
}
/* ---- service-side pipe input: only the relay allow-list crosses, and only
 * toward the port; a privileged frame from the pipe is dropped, never
 * dispatched (unit-tested by --selftest via pipe_frame_allowed) */
static void pipe_on_msg(uint16_t type, const uint8_t *b, uint32_t n)
{
    if (type == AGP_HELLO && n >= 4 && (agp_g16(b + 2) & AGP_HELLO_PIPE)) {
        if (agp_g16(b) != AGP_VERSION) { say("pipe client protocol %u refused", agp_g16(b)); g_pipe_bad = 1; return; }
        g_pipe_hello = 1;
        /* the host said hello before this client came: without it the client
         * sends nothing (no files, no clipboard) */
        if (ag.hello && g_host_hello_n) pipe_forward(AGP_HELLO, g_host_hello, g_host_hello_n);
        return;
    }
    if (!g_pipe_hello || type == AGP_HELLO) return;
    if (!pipe_frame_allowed(type)) { g_relay_drops++; say("dropped frame type %u from the pipe (never relayed)", type); return; }
    if (type == AGP_FILE_START && n >= 4) g_out_id = agp_g32(b);
    if (!relay_note(1, AGP_HDR + n)) return;
    uint8_t h[AGP_HDR];
    agp_put_hdr(h, type, n);
    int ok = port_write_raw(h, AGP_HDR) && (!n || port_write_raw(b, n));
    relay_done(1, AGP_HDR + n);
    if (!ok) { say("relay to the port failed; cancelling the guest->host transfer"); relay_cancel_to_port(0); }
}

/* ---- the service loop */
static int events_make(void)   /* both modes use all three */
{
    g_rd_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_wr_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_pipe_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    return g_rd_ev && g_wr_ev && g_pipe_ev;
}
static void svc_pipe_event(void)   /* g_pipe_ev: a client came, or its bytes */
{
    ResetEvent(g_pipe_ev);
    if (g_pipe_connect_pending) {
        DWORD got = 0;
        int ok = g_pipe_connect_pending == 2 || GetOverlappedResult(g_pipe_srv, &g_pipe_ov, &got, FALSE) || GetLastError() == ERROR_PIPE_CONNECTED;
        g_pipe_connect_pending = 0;
        g_pipe = g_pipe_srv;
        if (ok && client_ok()) { say("pipe client accepted"); pipe_read_start(); }
        else g_pipe_bad = 1;
    } else if (g_pipe_pending) pipe_read_done();
}
static void svc_set(DWORD st, DWORD wait)
{
    g_svc_st.dwCurrentState = st;
    g_svc_st.dwWaitHint = wait;
    if (g_svc_h) SetServiceStatus(g_svc_h, &g_svc_st);
}
static VOID WINAPI svc_ctrl(DWORD c)
{
    if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) { svc_set(SERVICE_STOP_PENDING, 5000); SetEvent(g_svc_ev); }
}
static int svc_loop(void)
{
    WCHAR *pd = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_ProgramData, 0, NULL, &pd))) {
        swprintf(g_logpath, MAX_PATH, L"%ls\\vslop-agent-svc.log", pd);
        CoTaskMemFree(pd);
    } else swprintf(g_logpath, MAX_PATH, L"C:\\vslop-agent-svc.log");
    ag.body = (uint8_t *)malloc(AGP_BODY_MAX);
    ag.body2 = (uint8_t *)malloc(AGP_BODY_MAX);
    int evs = events_make();
    g_svc_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_sess_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!ag.body || !ag.body2 || !evs || !g_svc_ev || !g_sess_timer) return 1;
    agp_dec_init(&g_pdec, ag.body2);
    LARGE_INTEGER due;
    due.QuadPart = -5000000ll;   /* 5 s */
    SetWaitableTimer(g_sess_timer, &due, 5000, NULL, NULL, FALSE);
    say("service loop starting");
    pipe_server_restart();
    port_try();
    for (;;) {
        if (g_pipe_bad) pipe_server_restart();
        HANDLE hs[4] = { g_rd_ev, g_pipe_ev, g_svc_ev, g_sess_timer };
        DWORD r = WaitForMultipleObjects(4, hs, FALSE, 1000);
        if (r == WAIT_OBJECT_0 + 2 || r == WAIT_FAILED) break;
        if (r == WAIT_TIMEOUT) { port_try(); continue; }
        if (r == WAIT_OBJECT_0 && g_rd_pending) { read_done(); continue; }
        if (r == WAIT_OBJECT_0 + 1) { svc_pipe_event(); continue; }
        if (r == WAIT_OBJECT_0 + 3) {
            port_try();
            WCHAR usr[300] = L"", logon[64] = L"";
            DWORD sess = 0xFFFFFFFF;
            if (session_user(usr, 300, &sess, logon, 64)) {
                /* rebuild the pipe when the session id OR the logon SID
                 * changed - WTS can reuse the numeric id across
                 * logoff/logon, and the old logon SID must not keep access */
                if (identity_differs(sess, logon, g_sess_cur, g_logon_cur)) {
                    g_sess_cur = sess;
                    wcscpy_s(g_logon_cur, 64, logon);
                    say("active console session %lu (%ls, logon %ls)", sess, usr, logon);
                    pipe_server_restart();   /* new logon SID in the DACL; the stale client is disconnected and fails client_ok */
                }
            } else if (g_sess_cur != 0xFFFFFFFF || g_logon_cur[0]) {
                /* WTS lookup failed / no console session (locked-away or
                 * disconnected console): fail closed - service-only DACL,
                 * any connected client is dropped; clock/power keep working */
                g_sess_cur = 0xFFFFFFFF;
                g_logon_cur[0] = 0;
                say("no usable console session (WTS failed): pipe restricted to the service, client dropped");
                pipe_server_restart();
            }
            if (g_pipe_srv == INVALID_HANDLE_VALUE) g_pipe_bad = 1;   /* making it failed: again */
            continue;
        }
    }
    say("service loop ending");
    port_close();
    pipe_server_close();
    return 0;
}
static void WINAPI svc_main(DWORD argc, LPWSTR *argv)
{
    (void)argc; (void)argv;
    g_svc_h = RegisterServiceCtrlHandlerW(SVC_NAME, svc_ctrl);
    if (!g_svc_h) return;
    memset(&g_svc_st, 0, sizeof g_svc_st);
    g_svc_st.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_st.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    svc_set(SERVICE_RUNNING, 0);
    svc_loop();
    svc_set(SERVICE_STOPPED, 0);
}

/* ---- the relay's selftest: a service and its clients in this process, on a
 * pipe of its own; what went wrong in 0.6/0.7's first tests */
static void st_pump(DWORD ms)
{
    for (ULONGLONG end = GetTickCount64() + ms; GetTickCount64() < end;) {
        if (g_pipe_bad) pipe_server_restart();
        if (WaitForSingleObject(g_pipe_ev, 20) == WAIT_OBJECT_0) svc_pipe_event();
    }
}
static HANDLE st_client(int hello)
{
    HANDLE c = CreateFileW(g_pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    uint8_t b[AGP_HDR + 9];
    DWORD w;
    if (c == INVALID_HANDLE_VALUE || !hello) return c;
    agp_put_hdr(b, AGP_HELLO, 9);
    agp_p16(b + AGP_HDR, AGP_VERSION); agp_p16(b + AGP_HDR + 2, AGP_HELLO_PIPE); agp_p32(b + AGP_HDR + 4, 0);
    b[AGP_HDR + 8] = 't';
    WriteFile(c, b, sizeof b, &w, NULL);
    return c;
}
static DWORD st_waiting(HANDLE c)   /* bytes for the client; ~0: the pipe is closed */
{
    DWORD n = 0;
    return PeekNamedPipe(c, NULL, 0, NULL, &n, NULL) ? n : 0xFFFFFFFFu;
}
static int relay_selftest(void)
{
    int fails = 0;
#define CK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } } while (0)
    uint8_t hh[9] = { 0 };
    DWORD w;
    HANDLE c;
    agp_p16(hh, AGP_VERSION); hh[8] = 'h';
    g_mode = MODE_SERVICE; g_selftest = 1; g_pipe_name = L"\\\\.\\pipe\\vslop-agent-selftest";
    ag.body = (uint8_t *)malloc(AGP_BODY_MAX); ag.body2 = (uint8_t *)malloc(AGP_BODY_MAX);
    CK(ag.body && ag.body2 && events_make(), "the events of both modes");
    if (fails) return fails;
    pipe_server_restart();
    svc_on_msg(AGP_HELLO, hh, 9);   /* nobody is logged on yet */
    c = st_client(1); st_pump(200);
    CK(st_waiting(c) == AGP_HDR + 9, "a client that comes late gets the host's hello");
    CK(g_pipe_pending, "a read is under way on the pipe");
    pipe_server_restart();          /* the logon session changed */
    CK(st_waiting(c) == 0xFFFFFFFFu, "the old client is dropped");
    CloseHandle(c);
    c = st_client(1); st_pump(200);
    CK(st_waiting(c) == AGP_HDR + 9, "the next client is read after a restart with a read under way");
    CloseHandle(c); st_pump(200);
    c = st_client(0);               /* half a frame, then it is ended */
    WriteFile(c, "\0\0\0", 3, &w, NULL); st_pump(100); CloseHandle(c); st_pump(200);
    c = st_client(1); st_pump(200);
    CK(st_waiting(c) == AGP_HDR + 9, "the rest of a dead client's frame is forgotten");
    CloseHandle(c);
    svc_on_msg(AGP_CLIP_TEXT, (const uint8_t *)"x", 1);   /* written to a client that is gone */
    st_pump(200);
    c = st_client(1); st_pump(200);
    CK(st_waiting(c) == AGP_HDR + 9, "a new pipe after a failed write");
    g_port = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    port_close(); st_pump(100);     /* the host went away */
    CK(st_waiting(c) == 0xFFFFFFFFu, "the client hears that the host is gone");
    CloseHandle(c);
    c = st_client(1); st_pump(200);
    CK(st_waiting(c) == 0, "no hello while there is no host");
    svc_on_msg(AGP_HELLO, hh, 9);
    CK(st_waiting(c) == AGP_HDR + 9, "and the host's hello when it is back");
    CloseHandle(c);
    pipe_server_close();
#undef CK
    return fails;
}

/* ---- Windows selftest: the pipe/relay policy (no port, no SCM; Wine ok) */
static int selftest(void)
{
    int fails = 0;
#define CK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } } while (0)
    CK(pipe_frame_allowed(AGP_HELLO) && pipe_frame_allowed(AGP_CLIP_TEXT) &&
       pipe_frame_allowed(AGP_FILE_START) && pipe_frame_allowed(AGP_FILE_DATA) &&
       pipe_frame_allowed(AGP_FILE_END) && pipe_frame_allowed(AGP_FILE_DONE) &&
       pipe_frame_allowed(AGP_FILE_CANCEL) && pipe_frame_allowed(AGP_DROP_BEGIN) &&
       pipe_frame_allowed(AGP_DROP_END) && pipe_frame_allowed(AGP_WIN_WATCH) && pipe_frame_allowed(AGP_WIN_LIST),
       "clip/file/drop/window frames allowed over the pipe");
    CK(!pipe_frame_allowed(AGP_INFO_REQ) && !pipe_frame_allowed(AGP_POWER) &&
       !pipe_frame_allowed(AGP_TIME_SET) && !pipe_frame_allowed(AGP_REPLY) &&
       !pipe_frame_allowed(AGP_INFO) && !pipe_frame_allowed(99), "privileged/unknown frames refused over the pipe");
    WCHAR sddl[700] = L"";
    CK(build_pipe_sddl(sddl, 700), "pipe SDDL builds");
    CK(wcsstr(sddl, L"(A;;GA;;;") != NULL && !wcsstr(sddl, L"IU"), "pipe SDDL: service(+user) ACEs only, no interactive users");
    /* task #11 follow-up: fail closed on logon-SID lookup, logon-SID-only DACL */
    CK(!wcsstr(sddl, L"S-1-5-5-"), "no console session here (Wine): no logon SID in the DACL (fail closed)");
    {
        /* count ACEs: exactly one (service only) without a session */
        int aces = 0; const WCHAR *p = sddl;
        while ((p = wcsstr(p, L"(A;;GA;;;"))) { aces++; p += 9; }
        CK(aces == 1, "fail-closed DACL has exactly the service ACE");
    }
    {
        WCHAR o[700] = L"";
        CK(pipe_sddl_from(o, 700, L"S-1-5-80-123", L"S-1-5-5-0-999") &&
           wcsstr(o, L"S-1-5-80-123") && wcsstr(o, L"S-1-5-5-0-999"), "DACL with a logon SID: service + logon ACEs");
        CK(pipe_sddl_from(o, 700, L"S-1-5-80-123", L"") && !wcsstr(o, L"S-1-5-5-"),
           "empty logon SID: service-only DACL (no account-SID fallback)");
        CK(pipe_sddl_from(o, 700, L"S-1-5-80-123", NULL) && !wcsstr(o, L"S-1-5-5-"),
           "NULL logon SID: service-only DACL");
        CK(!pipe_sddl_from(o, 700, L"", L"S-1-5-5-0-999"), "empty service SID refused");
        /* the account SID must never appear as an ACE: S-1-5-21-... style */
        CK(pipe_sddl_from(o, 700, L"S-1-5-80-123", L"S-1-5-5-0-999") && !wcsstr(o, L"S-1-5-21-"),
           "account SID never in the pipe DACL");
    }
    {
        LUID z = { 0, 0 }, v = { 999, 0 };
        WCHAR ls[64] = L"";
        CK(!logon_sid_of(NULL, ls, 64), "WTSLogonId failure (NULL LUID) refused");
        CK(!logon_sid_of(&z, ls, 64), "all-zero LUID refused");
        CK(logon_sid_of(&v, ls, 64) && !wcscmp(ls, L"S-1-5-5-0-999"), "valid LUID formats S-1-5-5-<luid>");
    }
    {
        /* same numeric session id, new logon SID (WTS reuse) must rebuild */
        CK(identity_differs(2, L"S-1-5-5-0-111", 2, L"S-1-5-5-0-222"), "same session id, changed logon SID: rebuild");
        CK(!identity_differs(2, L"S-1-5-5-0-111", 2, L"S-1-5-5-0-111"), "same session id and logon SID: no rebuild");
        CK(identity_differs(2, L"S-1-5-5-0-111", 3, L"S-1-5-5-0-111"), "changed session id: rebuild");
        CK(identity_differs(0xFFFFFFFF, L"", 2, L"S-1-5-5-0-111"), "session gone (fail closed): rebuild");
        CK(!identity_differs(0xFFFFFFFF, L"", 0xFFFFFFFF, L""), "still no session: no rebuild");
    }
    g_relay[0] = 0; g_relay_drops = 0;
    CK(relay_note(0, RELAY_BYTES), "relay at the cap allowed");
    CK(!relay_note(0, 1) && g_relay_drops == 1, "relay over the cap refused and counted");
    relay_done(0, RELAY_BYTES);
    CK(relay_note(0, 1024), "relay after release allowed");
    CK(client_image_ok(L"C:\\Program Files\\vslop-tools\\agent\\vslop-agent.exe"), "Program Files image accepted");
    CK(client_image_ok(L"D:\\agent\\vslop-agent.exe"), "tools-disc image accepted");
    CK(!client_image_ok(L"C:\\Users\\x\\Downloads\\vslop-agent.exe"), "Downloads image refused");
    CK(!client_image_ok(L"C:\\Windows\\System32\\evil.exe"), "System32 image refused");
#undef CK
    fails += relay_selftest();
    if (fails) { printf("FAIL: agent service selftest: %d\n", fails); return 1; }
    printf("PASS: agent service selftest (pipe allow-list, SDDL, fail-closed logon SID, relay caps, client image paths)\n");
    return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    if (argc >= 2 && !wcscmp(argv[1], L"send")) return send_mode(argc, argv);
    if (argc >= 2 && !wcscmp(argv[1], L"--selftest")) return selftest();
    if (argc >= 2 && !wcscmp(argv[1], L"--service")) {
        /* the SCM entry point; without an SCM (tests, Wine) run the loop */
        SERVICE_TABLE_ENTRYW t[] = { { (LPWSTR)SVC_NAME, svc_main }, { NULL, NULL } };
        if (StartServiceCtrlDispatcherW(t)) return 0;
        if (GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) return svc_loop();
        return 1;
    }
    WCHAR *dl = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Downloads, 0, NULL, &dl))) {
        swprintf(g_dir, MAX_PATH, L"%ls\\vslop", dl);
        CoTaskMemFree(dl);
    } else swprintf(g_dir, MAX_PATH, L"C:\\vslop-received");
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--no-files")) ag.no_files = 1;
        else if (!wcscmp(argv[i], L"--no-clip")) ag.no_clip = 1;
        else if (!wcscmp(argv[i], L"--no-open")) ag.no_open = 1;
        else if (!wcscmp(argv[i], L"--no-power")) ag.no_power = 1;
        else if (!wcscmp(argv[i], L"--no-time")) ag.no_time = 1;
        else if (!wcscmp(argv[i], L"--standalone")) g_mode = MODE_STANDALONE;
        else if (!wcscmp(argv[i], L"--interactive")) g_mode = MODE_INTERACTIVE;
        else if (!wcscmp(argv[i], L"--dir") && i + 1 < argc) swprintf(g_dir, MAX_PATH, L"%ls", argv[++i]);
    }
    WCHAR *la = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &la))) {
        swprintf(g_logpath, MAX_PATH, L"%ls\\vslop-agent.log", la);
        CoTaskMemFree(la);
    }
    HANDLE mx = CreateMutexW(NULL, TRUE, L"Local\\VslopAgent");
    if (mx && GetLastError() == ERROR_ALREADY_EXISTS) return 0;   /* already running in this session */
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    sendto_shortcut();
    ag.body = (uint8_t *)malloc(AGP_BODY_MAX);
    if (!events_make() || !ag.body) return 1;

    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = L"VslopAgentWnd";
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, L"VslopAgentWnd", L"vslop agent", 0, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (!g_wnd) return 1;
    ChangeWindowMessageFilterEx(g_wnd, WM_COPYDATA, MSGFLT_ALLOW, NULL);   /* Send To from a non-elevated Explorer */
    AddClipboardFormatListener(g_wnd);
    say("started; files from the host go to %ls", g_dir);
    if (g_mode != MODE_STANDALONE && svc_running()) pipe_connect();
    else port_try();
    SetTimer(g_wnd, TIMER_PORT, 1000, NULL);   /* the port or the Hyper-V socket, with port_try()'s backoff */

    for (;;) {
        int busy = ag.connected && ag.hello && (ag.qn || (ag.out.active && !ag.out.ended));
        HANDLE hs[2];
        int nh = 0;
        if (g_rd_pending) hs[nh++] = g_rd_ev;
        if (g_pipe_pending) hs[nh++] = g_pipe_ev;
        DWORD r = MsgWaitForMultipleObjects(nh, hs, FALSE, busy ? 0 : INFINITE, QS_ALLINPUT);
        if (r != WAIT_FAILED && r - WAIT_OBJECT_0 < (DWORD)nh) {
            HANDLE h = hs[r - WAIT_OBJECT_0];
            if (h == g_rd_ev && g_rd_pending) { read_done(); continue; }
            if (h == g_pipe_ev && g_pipe_pending) { pipe_read_done(); continue; }
        }
        if (r == WAIT_FAILED) Sleep(50);   /* never a busy loop */
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { port_close(); if (g_pipe != INVALID_HANDLE_VALUE) pipe_close(); return 0; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (busy) out_step();
    }
}

#else
/* ================================================================ Linux */
#include "winlist_x11.h"
#include "clip_x11.h"
static int g_port = -1, g_lsock = -1;   /* the port, or the vsock connection (g_vsock) */
static int g_vsock;                       /* g_port is the Hyper-V socket, as AF_VSOCK */
static unsigned g_vs_cid = 2, g_vs_port = AGP_HVSOCK_PORT;   /* the host (VMADDR_CID_HOST); --vsock CID:PORT */
static int g_vs_only;                     /* --vsock given: no port search (tests) */
static char g_dir[4096], g_port_path[512], g_sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static enum { CLIP_NONE, CLIP_X11, CLIP_WAYLAND, CLIP_FILE } g_clip;
static char g_clip_file[4096];
static int g_in_fd = -1, g_out_fd = -1;
static char g_in_part[64];
static char g_port_why[640];          /* why there is no port now, for "status" */
static int g_dirfd = -1;
/* SIGTERM/SIGINT: leave the loop, close the port, exit 0. Installed
 * without SA_RESTART (stop_signals()), so a read or wait that blocks
 * (a clipboard helper that hangs) returns EINTR and sees this. */
static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }
static void stop_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

static void say(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "vslop-agent: ");
    vfprintf(stderr, fmt, a);
    fprintf(stderr, "\n");
    va_end(a);
}

static int find_port(char *out, size_t cap)
{
    struct stat st;
    snprintf(out, cap, "/dev/virtio-ports/%s", AGP_PORT_NAME);
    if (!stat(out, &st)) return 1;
    DIR *d = opendir("/sys/class/virtio-ports");
    struct dirent *e;
    int found = 0;
    while (d && !found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[512], name[128];
        snprintf(p, sizeof p, "/sys/class/virtio-ports/%s/name", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (fgets(name, sizeof name, f)) {
            name[strcspn(name, "\n")] = 0;
            if (!strcmp(name, AGP_PORT_NAME)) { snprintf(out, cap, "/dev/%s", e->d_name); found = 1; }
        }
        fclose(f);
    }
    if (d) closedir(d);
    return found;
}
static void port_close(void)
{
    if (g_port >= 0) { close(g_port); say("%s closed", g_vsock ? "Hyper-V socket" : "port"); }
    g_port = -1;
    g_vsock = 0;
    ag.connected = 0;
    session_end();
}
/* The Hyper-V socket (docs/GUEST_AGENT.md "Transports"): vslop's HCS
 * engine listens on AGP_HVSOCK_PORT; in a Hyper-V VM the kernel's hv_sock
 * reaches it as AF_VSOCK, CID 2. Connects within VA_CONNECT_MS. 1 = g_port
 * is the socket; 0 = why says why. */
#define VA_CONNECT_MS 2000
static int vsock_open(char *why, size_t n)
{
    int s = socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0) { snprintf(why, n, "%s", strerror(errno)); return 0; }
    struct sockaddr_vm a;
    memset(&a, 0, sizeof a);
    a.svm_family = AF_VSOCK;
    a.svm_cid = g_vs_cid;
    a.svm_port = g_vs_port;
    int r = connect(s, (struct sockaddr *)&a, sizeof a), e = r ? errno : 0;
    if (r && e == EINPROGRESS) {
        struct pollfd pf = { s, POLLOUT, 0 };
        socklen_t el = sizeof e;
        r = poll(&pf, 1, VA_CONNECT_MS);
        if (r == 0) e = ETIMEDOUT;
        else if (r < 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el)) e = errno;
    }
    if (e || fcntl(s, F_SETFL, fcntl(s, F_GETFL) & ~O_NONBLOCK)) {
        snprintf(why, n, "%s", strerror(e ? e : errno));
        close(s);
        return 0;
    }
    g_port = s;
    g_vsock = 1;
    return 1;
}
static int port_open(void)
{
    char p[512];
    if (g_port >= 0) return 1;
    char why[sizeof g_port_why];
    if (g_port_path[0]) snprintf(p, sizeof p, "%s", g_port_path);
    else if (g_vs_only || !find_port(p, sizeof p)) {   /* no port: the Hyper-V socket (vslop's HCS engine) */
        char e[200];
        if (!vsock_open(e, sizeof e)) {
            snprintf(why, sizeof why, "no agent port in this VM (start vslop with -agent, or -guest-tools) and no host on "
                     "the Hyper-V socket (vsock CID %u port %u: %s)", g_vs_cid, g_vs_port, e);
            if (strcmp(why, g_port_why)) say("%s", why);   /* once per reason */
            memcpy(g_port_why, why, sizeof why);
            return 0;
        }
        g_port_why[0] = 0;
        ag.connected = 1;
        say("connected to the host's Hyper-V socket (vsock CID %u port %u)", g_vs_cid, g_vs_port);
        session_start();
        return 1;
    }
    g_port = open(p, O_RDWR | O_CLOEXEC | O_NOCTTY);
    if (g_port < 0) {
        int e = errno;
        snprintf(why, sizeof why, "cannot open %.500s: %s%s", p, strerror(e),
                 e == EACCES ? " (the udev rule from linux/install.sh gives the desktop user access)" :
                 e == EBUSY ? " (another vslop-agent has it open)" : "");
        if (strcmp(why, g_port_why)) say("%s", why);   /* once per reason, not every 2 s */
        memcpy(g_port_why, why, sizeof why);
        return 0;
    }
    g_port_why[0] = 0;
    ag.connected = 1;
    say("port %s open", p);
    session_start();
    return 1;
}
static int port_write(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n && g_port >= 0) {
        ssize_t k = write(g_port, b, n > 32768 ? 32768 : n);
        if (k < 0 && errno == EINTR && !g_stop) continue;
        if (k <= 0) { say("writing the port failed: %s", k < 0 ? strerror(errno) : "closed"); port_close(); return 0; }
        b += k; n -= (size_t)k;
    }
    return n == 0;
}

/* ---- the clipboard: helper programs, run without a shell */
static int run_io(char *const argv[], const char *in, size_t in_n, char **out, size_t *out_n)
{
    int pin[2] = { -1, -1 }, pout[2] = { -1, -1 };
    if ((in && pipe(pin)) || (out && pipe(pout))) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        dup2(in ? pin[0] : nul, 0);
        dup2(out ? pout[1] : nul, 1);
        dup2(nul, 2);
        if (in) { close(pin[0]); close(pin[1]); }
        if (out) { close(pout[0]); close(pout[1]); }
        execvp(argv[0], argv);
        _exit(127);
    }
    if (in) {
        close(pin[0]);
        size_t o = 0;
        while (o < in_n) { ssize_t k = write(pin[1], in + o, in_n - o); if (k <= 0) break; o += (size_t)k; }
        close(pin[1]);
    }
    if (out) {
        close(pout[1]);
        size_t cap = 65536, n = 0;
        char *b = (char *)malloc(cap + 1);
        for (;;) {
            if (!b) break;
            if (n == cap) {
                if (cap > TEXT_MAX) { free(b); b = NULL; break; }   /* too big: not taken */
                char *nb = (char *)realloc(b, cap * 2 + 1);
                if (!nb) { free(b); b = NULL; break; }
                b = nb; cap *= 2;
            }
            ssize_t k = read(pout[0], b + n, cap - n);
            if (k < 0 && errno == EINTR && !g_stop) continue;
            if (k <= 0) break;
            n += (size_t)k;
        }
        close(pout[0]);
        if (b) b[n] = 0;
        *out = b; *out_n = n;
    }
    int st = 0;
    /* xclip -i and wl-copy stay behind to serve the text: they fork first */
    /* stopping: our own helper; do not wait on one that hangs */
    if (g_stop) kill(pid, SIGKILL);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        if (g_stop) kill(pid, SIGKILL);
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static int have_prog(const char *p)
{
    const char *path = getenv("PATH");
    char b[4096];
    if (!path) path = "/usr/bin:/bin";
    while (*path) {
        size_t k = strcspn(path, ":");
        snprintf(b, sizeof b, "%.*s/%s", (int)k, path, p);
        if (!access(b, X_OK)) return 1;
        path += k + (path[k] == ':');
    }
    return 0;
}
/* The clipboard on Wayland. With data-control wl-paste is run once a second;
 * without it (GNOME) that would open a window and take the focus each time,
 * so there the text goes through XWayland (clip_x11.h), which says when it
 * changed, and wl-paste is never run. */
static int g_wl_dc = -1;                  /* the compositor has data-control: 1/0; -1: not known */
static XClip g_xc = { .fd = -1 };
static uint32_t g_xc_wait = RETRY_MIN_MS; /* the next attempt: 1, 2, 4 ... 16 s after one that failed */
static uint64_t g_xc_at;
static char g_xc_why[160];
static void xc_text(char *t, size_t n) { n = crlf_to_lf(t, n); clip_changed(t, n); }
static void xc_failed(uint64_t now, const char *why)
{
    g_xc_at = now + g_xc_wait;
    if (g_xc_wait < RETRY_MAX_MS) g_xc_wait *= 2;
    if (strcmp(why, g_xc_why)) say("clipboard: not shared until XWayland, which this desktop needs for it, is there: %s", why);
    snprintf(g_xc_why, sizeof g_xc_why, "%s", why);   /* once per reason */
}
static void clip_xwayland(uint64_t now)
{
    static int had_hello, ready;
    int want = g_port >= 0 && ag.hello && !ag.no_clip;
    if (want && !had_hello) g_xc.changed = 1;   /* a new session: the host gets what is on the clipboard */
    had_hello = want;
    if (g_xc.fd < 0) {
        char why[sizeof g_xc_why];
        if (!want || now < g_xc_at) return;
        if (g_wl_dc < 0) g_wl_dc = wl_data_control(getenv("WAYLAND_DISPLAY"), getenv("XDG_RUNTIME_DIR"));
        if (g_wl_dc > 0) return;
        ready = 0;
        if (!xc_open(&g_xc, getenv("DISPLAY"), getenv("XAUTHORITY"), now, xc_text, why, sizeof why)) { xc_failed(now, why); return; }
    }
    xc_tick(&g_xc, now, want);
    if (g_xc.phase == XC_READY && !ready && !g_xc.dead) {
        ready = 1;
        g_xc_why[0] = 0;
        say("clipboard: through XWayland");
    }
    if (ready && now - g_xc.t0 > RETRY_MAX_MS) g_xc_wait = RETRY_MIN_MS;   /* it stayed: reconnect quickly next time */
    if (g_xc.dead) {
        xc_close(&g_xc);
        xc_failed(now, ready ? "XWayland ended" : "XWayland refused the connection");
    }
}
static void clip_set(const char *t, size_t n)
{
    if (g_clip == CLIP_FILE) {
        char tmp[4200];
        snprintf(tmp, sizeof tmp, "%s.tmp", g_clip_file);
        /* the host's clipboard may hold a password: only this user reads it
         * (0600), and a file or link someone else put at the .tmp name is
         * neither followed nor written into (CQL-35) */
        unlink(tmp);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return;
        FILE *f = fdopen(fd, "wb");
        if (!f) { close(fd); unlink(tmp); return; }
        fwrite(t, 1, n, f);
        if (fclose(f) == 0) rename(tmp, g_clip_file);
    } else if (g_clip == CLIP_X11) {
        char *a[] = { "xclip", "-selection", "clipboard", "-i", NULL };
        run_io(a, t, n, NULL, NULL);
    } else if (g_clip == CLIP_WAYLAND) {
        if (xc_set(&g_xc, t, n)) return;   /* no window; else wl-copy, on GNOME one short one */
        char *a[] = { "wl-copy", NULL };
        run_io(a, t, n, NULL, NULL);
    }
}
static void clip_poll(void)
{
    char *t = NULL;
    size_t n = 0;
    if (g_clip == CLIP_FILE) {
        FILE *f = fopen(g_clip_file, "rb");
        if (!f) return;
        t = (char *)malloc(TEXT_MAX + 1);
        if (t) { n = fread(t, 1, TEXT_MAX + 1, f); if (n > TEXT_MAX) { free(t); t = NULL; } }
        fclose(f);
    } else if (g_clip == CLIP_X11) {
        char *a[] = { "xclip", "-selection", "clipboard", "-o", "-t", "UTF8_STRING", NULL };
        if (run_io(a, NULL, 0, &t, &n) != 0) { free(t); t = NULL; }
    } else if (g_clip == CLIP_WAYLAND && g_wl_dc > 0) {
        char *a[] = { "wl-paste", "-n", "-t", "text/plain;charset=utf-8", NULL };
        if (run_io(a, NULL, 0, &t, &n) != 0) { free(t); t = NULL; }
    }
    if (t) { n = crlf_to_lf(t, n); clip_changed(t, n); free(t); }
}


/* ---- protocol 2: interfaces, power, clock */
static int ifs_get(AgpIfList *l)
{
    struct ifaddrs *ia = NULL;
    if (getifaddrs(&ia)) return 0;
    for (struct ifaddrs *e = ia; e; e = e->ifa_next) {
        if (!e->ifa_name || !e->ifa_addr || !(e->ifa_flags & IFF_UP)) continue;
        AgpIf *f = NULL;
        for (uint32_t k = 0; k < l->n; k++) if (!strncmp(l->ifs[k].name, e->ifa_name, AGP_IFNAME_MAX)) f = &l->ifs[k];
        int fam = e->ifa_addr->sa_family;
        if (fam != AF_PACKET && fam != AF_INET && fam != AF_INET6) continue;
        if (!f) {
            if (l->n == AGP_IFS) continue;
            f = &l->ifs[l->n++];
            memset(f, 0, sizeof *f);
            snprintf(f->name, sizeof f->name, "%s", e->ifa_name);
        }
        if (fam == AF_PACKET) {
            const struct sockaddr_ll *ll = (const struct sockaddr_ll *)e->ifa_addr;
            static const uint8_t zero[6];
            if (ll->sll_halen == 6 && memcmp(ll->sll_addr, zero, 6)) { memcpy(f->mac, ll->sll_addr, 6); f->has_mac = 1; }
            continue;
        }
        if (f->naddr == AGP_IF_ADDRS) continue;
        AgpAddr *a = &f->addr[f->naddr];
        const uint8_t *m;
        unsigned bits = 0, len;
        if (fam == AF_INET) {
            memcpy(a->a, &((const struct sockaddr_in *)e->ifa_addr)->sin_addr, 4);
            if (a->a[0] == 127) continue;
            a->family = 4; len = 4;
            m = e->ifa_netmask ? (const uint8_t *)&((const struct sockaddr_in *)e->ifa_netmask)->sin_addr : NULL;
        } else {
            static const uint8_t lo6[16] = { [15] = 1 };
            memcpy(a->a, &((const struct sockaddr_in6 *)e->ifa_addr)->sin6_addr, 16);
            if (!memcmp(a->a, lo6, 16)) continue;
            a->family = 6; len = 16;
            m = e->ifa_netmask ? (const uint8_t *)&((const struct sockaddr_in6 *)e->ifa_netmask)->sin6_addr : NULL;
        }
        for (unsigned i = 0; m && i < len; i++) for (int b = 7; b >= 0 && (m[i] >> b & 1); b--) bits++;
        a->prefix = (uint8_t)bits;
        f->naddr++;
    }
    freeifaddrs(ia);
    /* interfaces with nothing to show (lo: no MAC, only loopback addresses) go */
    uint32_t w = 0;
    for (uint32_t k = 0; k < l->n; k++) if (l->ifs[k].naddr || l->ifs[k].has_mac) l->ifs[w++] = l->ifs[k];
    l->n = w;
    return 1;
}
static int power_check(uint32_t action) { (void)action; return AGP_R_OK; }
/* systemctl where there is one (logind lets the desktop user without a
 * password), else the classic poweroff/reboot (root). The tool is waited
 * for 10 s at most: still running then means it is under way. */
static int power_do(uint32_t action)
{
    int off = action == AGP_POWER_OFF;
    char *sys[] = { "systemctl", "--no-ask-password", off ? "poweroff" : "reboot", NULL };
    char *classic[] = { off ? "poweroff" : "reboot", NULL };
    char **argv = have_prog("systemctl") ? sys : classic;
    pid_t pid = fork();
    if (pid < 0) return AGP_R_FAILED;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); }
        execvp(argv[0], argv);
        _exit(127);
    }
    for (int i = 0; i < 200; i++) {
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? AGP_R_OK : AGP_R_FAILED;
        if (r < 0 && errno != EINTR) return AGP_R_FAILED;
        struct timespec ts = { 0, 50000000 };
        nanosleep(&ts, NULL);
    }
    return AGP_R_OK;
}
static volatile sig_atomic_t g_stop_sig;
static void on_sig_stop(int s) { (void)s; g_stop_sig = 1; }
static int clock_ask(uint64_t sec, uint32_t nsec);   /* the clock service, below */
static int clock_set(uint64_t sec, uint32_t nsec)
{
    struct timespec ts;
    ts.tv_sec = (time_t)sec; ts.tv_nsec = (long)nsec;
    if (clock_settime(CLOCK_REALTIME, &ts) == 0) return AGP_R_OK;
    if (errno != EPERM) return AGP_R_FAILED;
    return clock_ask(sec, nsec);   /* no right here: the root service, if installed, may */
}

/* ---- the clock service: vslop-agent --clock-service, root (systemd unit
 * vslop-clock.service from linux/install.sh; docs/GUEST_AGENT.md "Clock
 * service (Linux)"). Opens no port and takes no command. Two jobs:
 * 1. Every CLOCK_CHECK_S it compares the RTC (the host's clock: vslop's
 *    CMOS computes it from the host's wall clock) with this guest's
 *    CLOCK_MONOTONIC. When the RTC moved CLOCK_LOST_S more than the
 *    monotonic clock, the guest stood still (a pause, the host asleep, a
 *    snapshot load) and the system clock is moved on by what was lost.
 *    Works with no one logged in, whatever the RTC's time zone, and leaves
 *    NTP's corrections alone (they move the system clock, not the RTC).
 * 2. On CLOCK_SOCK (mode 0600, owned by --clock-user: the desktop user
 *    install.sh was run by; without it only root) a request of 12 bytes,
 *    u64 seconds + u32 nanoseconds UTC (what the host sent the desktop
 *    agent), sets the clock to it only when it is within CLOCK_GATE_S of
 *    the RTC (UTC, or local time when /etc/adjtime says LOCAL): a user can
 *    set no time the hardware clock does not already say. Answer: 1 byte,
 *    an AGP_R_* status. */
#define CLOCK_SOCK      "/run/vslop-agent/clock.sock"
#define CLOCK_CHECK_S   10
#define CLOCK_LOST_S    3
#define CLOCK_GATE_S    3
static const char *g_rtc_path = "/dev/rtc0", *g_clock_sock = CLOCK_SOCK;
static long g_clock_uid = -1;   /* --clock-user UID: who may ask (the socket's owner); -1 root only */

static int64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
/* /etc/adjtime's third line: LOCAL when the RTC keeps local time */
static int rtc_is_local(void)
{
    FILE *f = fopen("/etc/adjtime", "r");
    char l[64] = "";
    for (int i = 0; f && i < 3 && fgets(l, sizeof l, f); i++) {}
    if (f) fclose(f);
    return !strncmp(l, "LOCAL", 5);
}
/* The RTC: its seconds as read (as_utc: converted to UTC seconds since 1970
 * by /etc/adjtime, else in UTC terms whatever its zone), and the
 * CLOCK_MONOTONIC instant. edge: wait (at most 1.2 s) for its next second to
 * begin, so the instant is that second's start within ~10 ms. 1 = ok. */
static int rtc_read(int edge, int as_utc, int64_t *sec, int64_t *mono)
{
    int fd = open(g_rtc_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;   /* EBUSY: hwclock has it; the next round */
    struct rtc_time t, u;
    int ok = ioctl(fd, RTC_RD_TIME, &t) == 0;
    *mono = mono_ns();
    for (int i = 0; ok && edge && i < 120; i++) {
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
        if (ioctl(fd, RTC_RD_TIME, &u)) { ok = 0; break; }
        if (u.tm_sec != t.tm_sec) { t = u; *mono = mono_ns(); edge = 0; }
    }
    close(fd);
    if (!ok || edge) return 0;   /* no second boundary seen: the RTC is not running */
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_sec = t.tm_sec; tm.tm_min = t.tm_min; tm.tm_hour = t.tm_hour;
    tm.tm_mday = t.tm_mday; tm.tm_mon = t.tm_mon; tm.tm_year = t.tm_year; tm.tm_isdst = -1;
    time_t s = as_utc && rtc_is_local() ? mktime(&tm) : timegm(&tm);
    if (s == (time_t)-1) return 0;
    *sec = (int64_t)s;
    return 1;
}
static void clock_sock_take(int ls, int64_t *base_s, int64_t *base_m)
{
    int c = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) return;
    struct ucred cr;
    socklen_t cl = sizeof cr;
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl)) cr.uid = (uid_t)-1;
    struct timeval tv = { 1, 0 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t b[13];
    size_t n = 0;
    while (n < sizeof b) {   /* exactly 12 bytes, then the end */
        ssize_t k = read(c, b + n, sizeof b - n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        n += (size_t)k;
    }
    uint8_t st = AGP_R_BAD;
    int64_t r, m;
    if (n == 12) {
        uint64_t sec = agp_g64(b);
        uint32_t ns = agp_g32(b + 8);
        int64_t d;
        if (sec < AGP_TIME_MIN || sec > AGP_TIME_MAX || ns >= 1000000000u) st = AGP_R_BAD;
        else if (!rtc_read(0, 1, &r, &m)) st = AGP_R_FAILED;
        else if ((d = (int64_t)sec - r) < -CLOCK_GATE_S || d > CLOCK_GATE_S) {
            st = AGP_R_DENIED;
            say("refused a clock request from uid %d: %lld s from the RTC", (int)cr.uid, (long long)d);
        } else {
            struct timespec ts = { (time_t)sec, (long)ns };
            st = clock_settime(CLOCK_REALTIME, &ts) == 0 ? AGP_R_OK : AGP_R_FAILED;
            if (st != AGP_R_OK) say("setting the clock failed: %s", strerror(errno));
        }
    }
    if (write(c, &st, 1) < 0) {}
    close(c);
    if (st == AGP_R_OK && rtc_read(1, 0, &r, &m)) { *base_s = r; *base_m = m; }   /* after the answer: this takes up to 1.2 s */
}
static int clock_service(void)
{
    if (geteuid() != 0) { say("--clock-service runs as root (the vslop-clock systemd service)"); return 1; }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sig_stop);
    signal(SIGINT, on_sig_stop);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (strlen(g_clock_sock) >= sizeof a.sun_path) { say("socket path too long"); return 1; }
    snprintf(a.sun_path, sizeof a.sun_path, "%s", g_clock_sock);
    unlink(g_clock_sock);
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    mode_t um = umask(0177);   /* the socket is made 0600: no moment with more */
    int bad = ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a);
    umask(um);
    if (!bad && g_clock_uid >= 0 && chown(g_clock_sock, (uid_t)g_clock_uid, (gid_t)-1)) bad = 1;
    if (bad || listen(ls, 4)) {
        say("cannot listen on %s: %s (clock requests from the desktop agent will not work)", g_clock_sock, strerror(errno));
        if (ls >= 0) close(ls);
        ls = -1;
    }
    int64_t base_s = 0, base_m = 0;
    int have = 0, told = 0;
    say("clock service: watching %s every %d s", g_rtc_path, CLOCK_CHECK_S);
    int64_t next = mono_ns();
    while (!g_stop_sig) {
        int64_t now = mono_ns();
        if (now >= next) {
            next = now + (int64_t)CLOCK_CHECK_S * 1000000000;
            int64_t r, m;
            if (!have) { have = rtc_read(1, 0, &base_s, &base_m); if (!have && !told) { told = 1; say("cannot read %s", g_rtc_path); } }
            else if (rtc_read(0, 0, &r, &m)) {
                int64_t lost = (r - base_s) * 1000000000 - (m - base_m);   /* coarse: within a second */
                if (lost > (int64_t)CLOCK_LOST_S * 1000000000 && rtc_read(1, 0, &r, &m)) {
                    lost = (r - base_s) * 1000000000 - (m - base_m);
                    struct timex tx;
                    memset(&tx, 0, sizeof tx);
                    tx.modes = ADJ_SETOFFSET | ADJ_NANO;
                    tx.time.tv_sec = (time_t)(lost / 1000000000);
                    tx.time.tv_usec = (long)(lost % 1000000000);   /* nanoseconds with ADJ_NANO */
                    if (clock_adjtime(CLOCK_REALTIME, &tx) >= 0)
                        say("the guest stood still for %lld.%03lld s: system clock moved on", (long long)(lost / 1000000000), (long long)(lost % 1000000000 / 1000000));
                    else say("moving the clock on failed: %s", strerror(errno));
                    base_s = r; base_m = m;
                } else if (lost < -(int64_t)CLOCK_LOST_S * 1000000000) {
                    base_s = r; base_m = m;   /* the RTC went back (the host's clock set back): follow it from here, change nothing */
                }
            }
        }
        struct pollfd pf = { ls, POLLIN, 0 };
        int wait = (int)((next - mono_ns()) / 1000000);
        if (wait < 0) wait = 0;
        int k = poll(&pf, ls >= 0 ? 1 : 0, wait);
        if (k > 0 && (pf.revents & POLLIN)) clock_sock_take(ls, &base_s, &base_m);
    }
    if (ls >= 0) unlink(g_clock_sock);
    return 0;
}
/* The desktop agent's side: AGP_R_* (DENIED when there is no service). */
static int clock_ask(uint64_t sec, uint32_t nsec)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", g_clock_sock);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return AGP_R_DENIED;
    if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); return AGP_R_DENIED; }
    struct ucred cr;
    socklen_t cl = sizeof cr;
    if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cr, &cl) || cr.uid != 0) { close(s); return AGP_R_DENIED; }   /* not the root service */
    struct timeval tv = { 3, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t b[12], st = AGP_R_FAILED;
    agp_p64(b, sec); agp_p32(b + 8, nsec);
    if (write(s, b, sizeof b) != (ssize_t)sizeof b || shutdown(s, SHUT_WR) || read(s, &st, 1) != 1) st = AGP_R_FAILED;
    close(s);
    return st <= AGP_R_BAD ? st : AGP_R_FAILED;
}

/* ---- files */
static int in_create(uint32_t id)
{
    if (g_dirfd < 0) {
        mkdir(g_dir, 0700);
        g_dirfd = open(g_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (g_dirfd < 0) { say("cannot open %s: %s", g_dir, strerror(errno)); return 0; }
    }
    snprintf(g_in_part, sizeof g_in_part, ".vslop-partial-%u", (unsigned)id);
    unlinkat(g_dirfd, g_in_part, 0);
    g_in_fd = openat(g_dirfd, g_in_part, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    return g_in_fd >= 0;
}
static int in_write(const void *p, uint32_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n) {
        ssize_t k = write(g_in_fd, b, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        b += k; n -= (uint32_t)k;
    }
    return 1;
}
static void in_abort(void)
{
    if (g_in_fd >= 0) close(g_in_fd);
    g_in_fd = -1;
    if (g_dirfd >= 0) unlinkat(g_dirfd, g_in_part, 0);
}
static int in_finish(const char *name, char *final, size_t cap)
{
    int ok = close(g_in_fd) == 0;
    g_in_fd = -1;
    if (fchmodat(g_dirfd, g_in_part, 0644, 0)) {}   /* 0600 while partial; the default afterwards */
    for (int k = 0; ok && k < 100; k++) {
        char nm[AGP_NAME_OUT + 16];
        if (k == 0) snprintf(nm, sizeof nm, "%s", name);
        else if (!agp_name_variant(name, k, nm, sizeof nm)) break;
        /* link() never replaces: the atomic "create if absent" */
        if (!linkat(g_dirfd, g_in_part, g_dirfd, nm, 0)) {
            unlinkat(g_dirfd, g_in_part, 0);
            snprintf(final, cap, "%s", nm);
            return 1;
        }
        if (errno != EEXIST) break;
    }
    unlinkat(g_dirfd, g_in_part, 0);
    return 0;
}
static int out_open(const char *path, uint64_t *size, const char **base)
{
    g_out_fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (g_out_fd < 0) return 0;
    struct stat st;
    if (fstat(g_out_fd, &st) || !S_ISREG(st.st_mode)) { out_close(); return 0; }
    *size = (uint64_t)st.st_size;
    const char *b = strrchr(path, '/');
    *base = b ? b + 1 : path;
    return 1;
}
static int out_read(uint64_t off, void *p, uint32_t n)
{
    return pread(g_out_fd, p, n, (off_t)off) == (ssize_t)n;
}
static void out_close(void)
{
    if (g_out_fd >= 0) close(g_out_fd);
    g_out_fd = -1;
}
static void files_arrived(void) { ag.received_batch = 0; }
/* xdg-open on the folder, on a desktop only, not waited for (a second fork:
 * no zombie); the folder is ours, nothing received is opened. */
static void folder_show(void)
{
    const char *d = getenv("DISPLAY"), *w = getenv("WAYLAND_DISPLAY");
    if (!((d && *d) || (w && *w)) || !have_prog("xdg-open")) return;
    pid_t p = fork();
    if (p < 0) return;
    if (p == 0) {
        if (fork() == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
            char *const av[] = { (char *)"xdg-open", g_dir, NULL };
            execvp(av[0], av);
        }
        _exit(0);
    }
    while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {}
}

/* ---- seamless: the windows of an X11 desktop through wmctrl, xwininfo
 * and xprop (winlist_x11.h parses their text). A Wayland session cannot
 * list other programs' windows: no cap there (docs/SEAMLESS_DESIGN.md). */
static int win_can(void)
{
    static int can = -1;
    if (can < 0) {
        const char *d = getenv("DISPLAY"), *w = getenv("WAYLAND_DISPLAY"), *st = getenv("XDG_SESSION_TYPE");
        can = d && *d && !(w && *w) && !(st && !strcmp(st, "wayland")) && have_prog("wmctrl") && have_prog("xwininfo");
    }
    return can;
}
static void win_props(const WlWin *v, WlProp *p)
{
    char id[16], *o = NULL;
    size_t n = 0;
    snprintf(id, sizeof id, "0x%x", (unsigned)v->id);
    char *const a[] = { (char *)"xprop", (char *)"-id", id, (char *)"_NET_WM_WINDOW_TYPE", (char *)"_NET_WM_STATE",
                        (char *)"_NET_FRAME_EXTENTS", (char *)"_GTK_FRAME_EXTENTS", NULL };
    int r = run_io(a, NULL, 0, &o, &n);
    p->id = v->id; p->w = v->w; p->h = v->h;
    wl_parse_xprop(r == 0 ? o : NULL, p);   /* no xprop: a window without a frame */
    free(o);
}
static int win_get(AgpWinList *l)
{
    static int sw, sh;
    static unsigned polls;
    char *o = NULL, *d = NULL;
    size_t on = 0, dn = 0;
    if (!sw || !(++polls % 10)) {   /* the screen's size: every 10th poll */
        char *const av[] = { (char *)"xwininfo", (char *)"-root", NULL };
        if (run_io(av, NULL, 0, &o, &on) != 0 || !o || !wl_root_size(o, &sw, &sh)) sw = sh = 0;
        free(o); o = NULL;
    }
    if (!sw) return 0;
    char *const ad[] = { (char *)"wmctrl", (char *)"-d", NULL };
    char *const al[] = { (char *)"wmctrl", (char *)"-lG", NULL };
    char *const at[] = { (char *)"xwininfo", (char *)"-root", (char *)"-tree", NULL };
    static WlWin v[AGP_WIN_MAX];
    static WlProp prop[AGP_WIN_MAX], old[AGP_WIN_MAX];
    static uint32_t nold;
    long cur = -2;
    if (run_io(ad, NULL, 0, &d, &dn) == 0 && d) cur = wl_cur_desktop(d);
    free(d); d = NULL;
    int ok = cur >= 0 && run_io(al, NULL, 0, &o, &on) == 0 && o;   /* no current desktop: the last list stays */
    uint32_t n = ok ? wl_parse_wmctrl(o, cur, v) : 0;
    free(o);
    if (!ok || run_io(at, NULL, 0, &d, &dn) != 0 || !d) { free(d); return 0; }
    wl_parse_tree(d, v, n);
    free(d);
    /* xprop: a new window, one with a new size (maximized: another frame),
     * one that was minimized (restored: it must show at once), and one
     * more each poll in turn (minimized: its size stays) */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t k = 0;
        while (k < nold && old[k].id != v[i].id) k++;
        if (k < nold && !old[k].hidden && old[k].w == v[i].w && old[k].h == v[i].h && i != (uint32_t)polls % n) { prop[i] = old[k]; continue; }
        win_props(&v[i], &prop[i]);
    }
    memcpy(old, prop, n * sizeof *old);
    nold = n;
    wl_list(v, prop, n, sw, sh, l);
    return 1;
}
static void win_watch_changed(void) {}   /* main()'s loop polls while watching */

/* ---- "vslop-agent send": a socket only this user can reach. The client
 * writes NUL-ended absolute paths, at most SEND_GROUP of them, and ends its
 * side; "wait" before them asks for the outcome. The agent answers
 * "refused WHY" (nothing queued), "queued..." or, to "wait", one line per
 * file when it is over: "INDEX ok" or "INDEX no WHY". */
#define SEND_GROUP 15                     /* paths of PATH_MAX: they fit listen_take()'s buffer */
#define SEND_WAITERS 16
static struct { int fd, left; } g_waiter[SEND_WAITERS];   /* left: files not over yet; 0: free */
static void send_over(int tag, const char *why)
{
    if (!tag) return;
    int w = (tag - 1) / SEND_GROUP;
    char b[256];
    int n = why ? snprintf(b, sizeof b, "%d no %s\n", (tag - 1) % SEND_GROUP, why) : snprintf(b, sizeof b, "%d ok\n", (tag - 1) % SEND_GROUP);
    /* never waits for the client; one that is gone changes nothing */
    if (send(g_waiter[w].fd, b, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {}
    if (--g_waiter[w].left == 0) close(g_waiter[w].fd);
}
static void sock_path(void)
{
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) snprintf(g_sock_path, sizeof g_sock_path, "%s/vslop-agent.sock", rt);
    else {
        char d[64];
        snprintf(d, sizeof d, "/tmp/vslop-agent-%u", (unsigned)getuid());
        mkdir(d, 0700);
        struct stat st;
        if (lstat(d, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077)) { g_sock_path[0] = 0; return; }
        snprintf(g_sock_path, sizeof g_sock_path, "%s/sock", d);
    }
}
static void listen_start(void)
{
    sock_path();
    if (!g_sock_path[0]) return;
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", g_sock_path);
    unlink(g_sock_path);
    g_lsock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    mode_t old = umask(077);
    if (g_lsock < 0 || bind(g_lsock, (struct sockaddr *)&a, sizeof a) || listen(g_lsock, 4)) {
        say("cannot listen on %s: %s (\"vslop-agent send\" will not work)", g_sock_path, strerror(errno));
        if (g_lsock >= 0) close(g_lsock);
        g_lsock = -1;
    }
    umask(old);
}
static void listen_take(void)
{
    int c = accept4(g_lsock, NULL, NULL, SOCK_CLOEXEC);
    if (c < 0) return;
    struct ucred cr;
    socklen_t cl = sizeof cr;
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &cl) || cr.uid != getuid()) { close(c); return; }
    struct timeval tv = { 2, 0 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    static char buf[65536];
    size_t n = 0;
    for (;;) {
        ssize_t k = read(c, buf + n, sizeof buf - 1 - n);
        if (k <= 0) break;
        n += (size_t)k;
        if (n == sizeof buf - 1) break;
    }
    buf[n] = 0;
    char r[800];
    const char *path[SEND_QUEUE];
    int queued = 0, wait = !strcmp(buf, "wait"), w = 0, most = wait ? SEND_GROUP : SEND_QUEUE;   /* an older "send" writes all at once */
    for (size_t i = 0; i < n && queued < most; i += strlen(buf + i) + 1)
        if (buf[i] == '/') path[queued++] = buf + i;
    while (wait && w < SEND_WAITERS && g_waiter[w].left) w++;
    r[0] = 0;
    if (queued && ag.hello && !(ag.hcaps & AGP_CAP_FILES_FROM_GUEST)) snprintf(r, sizeof r, "refused %s\n", FILES_OFF);
    else if (queued && wait && !ag.hello)
        snprintf(r, sizeof r, "refused no connection to vslop on the host (%s)\n", g_port >= 0 ? "it has not answered" : g_port_why[0] ? g_port_why : "no port yet");
    else if (queued && (w == SEND_WAITERS || ag.qn + queued > SEND_QUEUE)) snprintf(r, sizeof r, "refused too many files waiting\n");
    else if (queued) {
        if (wait) { g_waiter[w].fd = c; g_waiter[w].left = queued; }
        for (int i = 0; i < queued; i++) queue_send(path[i], wait ? 1 + w * SEND_GROUP + i : 0);
        if (wait) return;   /* send_over() answers and closes */
    }
    if (r[0]) {}
    else if (queued) snprintf(r, sizeof r, "%s", !ag.hello ? "not connected to the host now; queued\n" : "queued\n");
    else if (ag.hello) snprintf(r, sizeof r, "connected to the host (clipboard: %s)\n",
                                ag.no_clip ? "off" : g_clip == CLIP_WAYLAND ? "wayland" : g_clip == CLIP_X11 ? "x11" :
                                g_clip == CLIP_FILE ? "file" : "none: no xclip or wl-clipboard");
    else if (g_port >= 0) snprintf(r, sizeof r, "not connected: port open, the host has not answered\n");
    else snprintf(r, sizeof r, "not connected: %s\n", g_port_why[0] ? g_port_why : "no port yet");
    if (write(c, r, strlen(r)) < 0) {}
    close(c);
}
/* Connected to the running agent, or -1. */
static int send_connect(void)
{
    sock_path();
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", g_sock_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s >= 0 && g_sock_path[0] && !connect(s, (struct sockaddr *)&a, sizeof a)) return s;
    if (s >= 0) close(s);
    return -1;
}
static int status_mode(void)
{
    int s = send_connect();
    if (s < 0) { fprintf(stderr, "vslop-agent status: the agent is not running (no %s)\n", g_sock_path); return 1; }
    shutdown(s, SHUT_WR);
    char r[1024];
    size_t got = 0;
    for (ssize_t k; got < sizeof r - 1 && (k = read(s, r + got, sizeof r - 1 - got)) > 0;) got += (size_t)k;
    r[got] = 0;
    fputs(r, stdout);
    close(s);
    return !strncmp(r, "connected", 9) ? 0 : 3;
}
/* file:///a%20b -> /a b, in a new string; NULL: not a file here */
static char *uri_path(const char *u)
{
    if (strncmp(u, "file://", 7)) return NULL;
    u += 7;
    if (!strncmp(u, "localhost/", 10)) u += 9;
    if (*u != '/') return NULL;
    char *p = strdup(u), *o = p;
    for (const char *q = u; p && *q; q++) {
        unsigned v = (unsigned char)*q;
        if (*q == '%') {
            char h[3] = { q[1], q[1] ? q[2] : 0, 0 };
            if (strspn(h, "0123456789abcdefABCDEF") != 2 || !(v = (unsigned)strtoul(h, NULL, 16))) { free(p); return NULL; }
            q += 2;
        }
        *o++ = (char)v;
    }
    if (p) *o = 0;
    return p;
}
typedef struct { const char *arg; char *path, *why; } SendFile;   /* why: not sent; NULL: sent (or queued) */
/* At most SEND_GROUP files to the agent; fills in why. 1 = queued only: the
 * outcome is not known (not asked for, or an agent from before "wait"). */
static int send_group(SendFile **f, int n, int wait)
{
    char r[8192], *l = r;
    size_t got = 0;
    int s = send_connect(), ok = s >= 0, over[SEND_GROUP] = { 0 };
    const char *all = "the guest agent is not running for this user (log in again, or run install.sh from the guest tools disc)";
    if (ok && wait) ok = send(s, "wait", 5, MSG_NOSIGNAL) == 5;
    for (int i = 0; i < n && ok; i++) {
        size_t k = strlen(f[i]->path) + 1;
        ok = send(s, f[i]->path, k, MSG_NOSIGNAL) == (ssize_t)k;
    }
    if (s >= 0) {
        shutdown(s, SHUT_WR);
        for (ssize_t k; got < sizeof r - 1 && ((k = read(s, r + got, sizeof r - 1 - got)) > 0 || (k < 0 && errno == EINTR));) if (k > 0) got += (size_t)k;
        close(s);
        all = "the guest agent stopped";
    }
    r[got] = 0;
    if (got && !strncmp(r, "refused ", 8)) { r[strcspn(r, "\n")] = 0; all = r + 8; l = r + got; }
    else if (got && (!wait || strstr(r, "queued\n"))) { fputs(r, stdout); return 1; }
    while (*l) {
        char *e = l + strcspn(l, "\n"), *t;
        int more = *e != 0;
        *e = 0;
        long i = strtol(l, &t, 10);
        if (t != l && i >= 0 && i < n && !over[i]) {
            if (!strcmp(t, " ok")) over[i] = 1;
            else if (!strncmp(t, " no ", 4)) { over[i] = 1; f[i]->why = strdup(t + 4); }
        }
        l = e + more;
    }
    for (int i = 0; i < n; i++) if (!over[i]) f[i]->why = strdup(all);
    return 0;
}
/* A file's name fit to show: agp_name_clean()'s (no control characters,
 * none of a notification's markup). */
static void send_shown(const SendFile *f, char out[AGP_NAME_OUT + 1])
{
    const char *p = f->path ? f->path : f->arg, *b = strrchr(p, '/');
    if (b && b[1]) p = b + 1;
    if (!agp_name_clean((const uint8_t *)p, strlen(p), out)) snprintf(out, AGP_NAME_OUT + 1, "(a file)");
    for (char *c = out; *c; c++) if (*c == '&') *c = '+';
}
/* The outcome as a desktop notification, by a program that is there; none
 * of them is given to a shell. */
static void send_notify(const SendFile *f, int n, int bad, int queued)
{
    char sum[AGP_NAME_OUT + 80], body[AGP_NAME_OUT + 400] = "", nm[AGP_NAME_OUT + 1], one[sizeof sum + sizeof body + 2];
    const char *did = queued ? "Queued for" : "Sent to";
    int i = 0;
    while (bad && i < n && !f[i].why) i++;
    if (n) send_shown(&f[i], nm);
    if (!n) { snprintf(sum, sizeof sum, "Nothing sent to the VirtualSlop host"); snprintf(body, sizeof body, "No file was chosen."); }
    else if (n == 1) snprintf(sum, sizeof sum, "%s the VirtualSlop host: %s", bad ? "Not sent to" : did, nm);
    else if (!bad) snprintf(sum, sizeof sum, "%s the VirtualSlop host: %d files", did, n);
    else snprintf(sum, sizeof sum, "%s the VirtualSlop host: %d of %d files", did, n - bad, n);
    if (bad && n == 1) snprintf(body, sizeof body, "%s", f[i].why);
    else if (bad == 1) snprintf(body, sizeof body, "Not sent: %s: %s", nm, f[i].why);
    else if (bad) snprintf(body, sizeof body, "Not sent: %s and %d more: %s", nm, bad - 1, f[i].why);
    char *ns[] = { "notify-send", "-a", "VirtualSlop", "-i", bad || !n ? "dialog-warning" : "dialog-information", sum, body, NULL };
    if (!run_io(ns, NULL, 0, NULL, NULL)) return;
    snprintf(one, sizeof one, "%s%s%s", sum, body[0] ? "\n" : "", body);
    char *kd[] = { "kdialog", "--title", "VirtualSlop", "--passivepopup", one, "10", NULL };
    run_io(kd, NULL, 0, NULL, NULL);
}
/* vslop-agent send [--wait] [--notify] [--uri] [--] FILE...
 *   --wait    until the host has every file, each outcome printed; not
 *             connected: nothing is queued
 *   --notify  --wait, and the outcome as a desktop notification (the file
 *             managers' entries, tools/guest-tools/linux/file-manager)
 *   --uri     each FILE is a file:// URI
 * Exit status: 0 all sent (without --wait: queued), 1 not. */
static int send_mode(int argc, char **argv)
{
    int wait = 0, notify = 0, uri = 0, queued = 0, n = 0, bad = 0, i = 2;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--wait")) wait = 1;
        else if (!strcmp(argv[i], "--notify")) wait = notify = 1;
        else if (!strcmp(argv[i], "--uri")) uri = 1;
        else { if (!strcmp(argv[i], "--")) i++; break; }
    }
    SendFile *f = (SendFile *)calloc((size_t)(argc - i) + 1, sizeof *f), *g[SEND_GROUP];
    if (!f) return 1;
    for (; i < argc; i++, n++) {
        struct stat st;
        char *p = uri ? uri_path(argv[i]) : NULL;
        f[n].arg = argv[i];
        if (!uri || p) f[n].path = realpath(p ? p : argv[i], NULL);
        if (uri && !p) f[n].why = strdup("not a file on this computer");
        else if (!f[n].path || stat(f[n].path, &st)) f[n].why = strdup(strerror(errno));
        else if (S_ISDIR(st.st_mode)) f[n].why = strdup("a folder; zip it first");
        else if (!S_ISREG(st.st_mode)) f[n].why = strdup("not a file");
        free(p);
    }
    for (int k = 0, m = 0; k <= n; k++) {
        if (k < n && !f[k].why) g[m++] = &f[k];
        if (m && (k == n || m == SEND_GROUP)) { queued |= send_group(g, m, wait); m = 0; }
    }
    for (int k = 0; k < n; k++) {
        if (f[k].why) { bad++; fprintf(stderr, "vslop-agent send: %s: %s\n", f[k].arg, f[k].why); }
        else if (wait && !queued) printf("sent %s\n", f[k].arg);
    }
    if (!n) fprintf(stderr, "vslop-agent send: no file given\n");
    if (notify) send_notify(f, n, bad, queued);
    for (int k = 0; k < n; k++) { free(f[k].path); free(f[k].why); }
    free(f);
    return bad || !n;
}

/* ---- the screen's size (X11). The VM window's new size reaches the guest
 * as the virtual connector's preferred mode, which GNOME switches to and
 * Xfce does not. When that mode changed and RESIZE_WAIT_MS later (on Xfce:
 * at once) the screen
 * still has another one, "xrandr --output NAME --auto" sets it. Only a
 * change counts: a mode the user picked stays until the window is resized. */
#define RESIZE_WAIT_MS 1500
static const char *g_drm = "/sys/class/drm";
static int g_resize;
static uint32_t g_resize_wait = RESIZE_WAIT_MS;
static struct { char name[64]; unsigned w, h; uint64_t due; } g_rs;   /* the last size seen; due: look at the screen then (0: no) */

/* The one connected virtual connector and its preferred (first) mode. 1 = found */
static int drm_preferred(char *name, size_t cap, unsigned *w, unsigned *h)
{
    int n = 0;
    DIR *d = opendir(g_drm);
    if (!d) return 0;
    for (struct dirent *e; (e = readdir(d));) {
        const char *v = strstr(e->d_name, "-Virtual-");
        char p[4600], b[64] = "";
        unsigned mw, mh;
        if (strncmp(e->d_name, "card", 4) || !v || strlen(v + 1) >= cap) continue;
        if (strspn(v + 9, "0123456789") != strlen(v + 9)) continue;
        snprintf(p, sizeof p, "%s/%s/modes", g_drm, e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        int ok = fgets(b, sizeof b, f) && sscanf(b, "%5ux%5u", &mw, &mh) == 2 && mw && mh;   /* no line: not connected */
        fclose(f);
        if (!ok) continue;
        snprintf(name, cap, "%s", v + 1);
        *w = mw; *h = mh;
        n++;
    }
    closedir(d);
    return n == 1;   /* several screens: their layout is the user's */
}
/* The size X shows on that output now ("NAME connected [primary] WxH+X+Y"). 1 = known */
static int x11_size(const char *name, unsigned *w, unsigned *h)
{
    char *a[] = { "xrandr", "--current", NULL }, *t = NULL;
    size_t n = 0, k = strlen(name);
    int ok = 0;
    if (run_io(a, NULL, 0, &t, &n) == 0 && t)
        for (char *l = t; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
            if (strncmp(l, name, k) || strncmp(l + k, " connected ", 11)) continue;
            l += k + 11;
            if (!strncmp(l, "primary ", 8)) l += 8;
            ok = sscanf(l, "%5ux%5u+", w, h) == 2;
            break;
        }
    free(t);
    return ok;
}
static void resize_poll(uint64_t now)
{
    char name[64];
    unsigned w, h, cw, ch;
    if (!drm_preferred(name, sizeof name, &w, &h)) return;
    if (w != g_rs.w || h != g_rs.h || strcmp(name, g_rs.name)) {
        int first = !g_rs.w;
        snprintf(g_rs.name, sizeof g_rs.name, "%s", name);
        g_rs.w = w; g_rs.h = h;
        g_rs.due = first ? 0 : now + g_resize_wait;   /* the desktop's own turn first */
    }
    if (!g_rs.due || now < g_rs.due) return;
    g_rs.due = 0;
    if (!x11_size(name, &cw, &ch) || (cw == w && ch == h)) return;
    char *a[] = { "xrandr", "--output", name, "--auto", NULL };
    int r = run_io(a, NULL, 0, NULL, NULL);
    say("screen %s: %ux%u -> %ux%u%s", name, cw, ch, w, h, r ? ": xrandr failed" : "");
}

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "send")) return send_mode(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "status")) return status_mode();
    if (argc >= 2 && !strcmp(argv[1], "--version")) { printf("vslop-agent %s\n", VSLOP_VERSION); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "--clock-service")) {
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--rtc") && i + 1 < argc) g_rtc_path = argv[++i];
            else if (!strcmp(argv[i], "--clock-sock") && i + 1 < argc) g_clock_sock = argv[++i];
            else if (!strcmp(argv[i], "--clock-user") && i + 1 < argc) {   /* a numeric uid */
                const char *u = argv[++i];
                char *e = NULL;
                errno = 0;
                long v = strtol(u, &e, 10);
                if (!*u || *e || errno || v < 0 || v > 0x7FFFFFFFL) { fprintf(stderr, "--clock-user: a numeric uid\n"); return 2; }
                g_clock_uid = v;
            }
            else { fprintf(stderr, "usage: vslop-agent --clock-service [--rtc PATH] [--clock-sock PATH] [--clock-user UID]\n"); return 2; }
        }
        return clock_service();
    }
    if (argc >= 3 && !strcmp(argv[1], "clock-ask")) {   /* diagnostics and tests: ask the service for SECONDS [NANOSECONDS] UTC */
        int r = clock_ask(strtoull(argv[2], NULL, 10), argc >= 4 ? (uint32_t)strtoul(argv[3], NULL, 10) : 0);
        printf("%s\n", agp_reply_text((uint32_t)r));
        return r == AGP_R_OK ? 0 : 1;
    }
    const char *clip = NULL, *home = getenv("HOME");
    int no_resize = 0;
    if (home && *home) {
        char dl[4096];
        struct stat st;
        snprintf(dl, sizeof dl, "%s/Downloads", home);
        if (!stat(dl, &st) && S_ISDIR(st.st_mode)) snprintf(g_dir, sizeof g_dir, "%s/Downloads/vslop", home);
        else snprintf(g_dir, sizeof g_dir, "%s/vslop-received", home);
    } else snprintf(g_dir, sizeof g_dir, "/tmp/vslop-received");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-files")) ag.no_files = 1;
        else if (!strcmp(argv[i], "--no-clip")) ag.no_clip = 1;
        else if (!strcmp(argv[i], "--once-hello")) ag.once_hello = 1;
        else if (!strcmp(argv[i], "--no-power")) ag.no_power = 1;
        else if (!strcmp(argv[i], "--no-time")) ag.no_time = 1;
        else if (!strcmp(argv[i], "--no-resize")) no_resize = 1;
        else if (!strcmp(argv[i], "--drm") && i + 1 < argc) g_drm = argv[++i];
        else if (!strcmp(argv[i], "--no-open")) ag.no_open = 1;
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc) snprintf(g_dir, sizeof g_dir, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) snprintf(g_port_path, sizeof g_port_path, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--vsock") && i + 1 < argc) {   /* CID:PORT, only the Hyper-V socket (tests: 1 = this machine) */
            char *e = NULL;
            errno = 0;
            unsigned long c = strtoul(argv[++i], &e, 10), pt = 0;
            if (!errno && e && *e == ':' && e[1] >= '0' && e[1] <= '9') pt = strtoul(e + 1, &e, 10);
            if (errno || !e || *e || c < 1 || c > 0xFFFFFFFEul || pt < 1 || pt > 0xFFFFFFFEul) {
                fprintf(stderr, "vslop-agent: --vsock CID:PORT\n");
                return 2;
            }
            g_vs_cid = (unsigned)c; g_vs_port = (unsigned)pt; g_vs_only = 1;
        }
        else if (!strcmp(argv[i], "--clip") && i + 1 < argc) clip = argv[++i];
        else { fprintf(stderr, "usage: vslop-agent [--dir DIR] [--port PATH | --vsock CID:PORT] [--clip x11|wayland|none|file:PATH]\n"
                               "                   [--no-files] [--no-clip]\n"
                               "                   [--no-power] [--no-time] [--no-resize] [--no-open]\n"
                               "       vslop-agent send [--wait] [--notify] [--uri] [--] FILE...\n       vslop-agent status\n"); return 2; }
    }
    if (clip && !strncmp(clip, "file:", 5)) { g_clip = CLIP_FILE; snprintf(g_clip_file, sizeof g_clip_file, "%s", clip + 5); }
    else if (clip && !strcmp(clip, "x11")) g_clip = CLIP_X11;
    else if (clip && !strcmp(clip, "wayland")) g_clip = CLIP_WAYLAND;
    else if (clip && !strcmp(clip, "none")) g_clip = CLIP_NONE;
    else if (clip) { fprintf(stderr, "vslop-agent: --clip x11, wayland, none or file:PATH\n"); return 2; }
    else if (getenv("WAYLAND_DISPLAY") && *getenv("WAYLAND_DISPLAY") && have_prog("wl-paste") && have_prog("wl-copy")) g_clip = CLIP_WAYLAND;
    else if (getenv("DISPLAY") && *getenv("DISPLAY") && have_prog("xclip")) g_clip = CLIP_X11;
    if (g_clip == CLIP_NONE && !ag.no_clip && !clip) say("no clipboard tool (xclip, or wl-clipboard on Wayland): clipboard off");
    ag.body = (uint8_t *)malloc(AGP_BODY_MAX);
    if (!ag.body) return 1;
    signal(SIGPIPE, SIG_IGN);
    stop_signals();
    listen_start();
    say("files from the host go to %s", g_dir);
    const char *xd = getenv("DISPLAY"), *wd = getenv("WAYLAND_DISPLAY");
    g_resize = !no_resize && xd && *xd && !(wd && *wd) && have_prog("xrandr");
    const char *de = getenv("XDG_CURRENT_DESKTOP");
    if (de && strstr(de, "XFCE")) g_resize_wait = 0;   /* it never switches itself */
    uint64_t last_clip = 0, last_rs = 0;
    static uint8_t buf[65536];
    while (!g_stop) {
        uint64_t now = now_ms();
        if (g_port < 0 && !g_stop && retry_due(now)) {   /* with a backoff: 1, 2, 4 ... 16 s */
            retry_tried(now);
            port_open();
        }
        int busy = g_port >= 0 && ag.hello && (ag.qn || (ag.out.active && !ag.out.ended));
        struct pollfd pf[3];
        int np = 0;
        if (g_clip == CLIP_WAYLAND && g_wl_dc <= 0) clip_xwayland(now);
        if (g_port >= 0) { pf[np].fd = g_port; pf[np].events = POLLIN; np++; }
        if (g_lsock >= 0) { pf[np].fd = g_lsock; pf[np].events = POLLIN; np++; }
        if (g_xc.fd >= 0) { pf[np].fd = g_xc.fd; pf[np].events = POLLIN; np++; }
        int r = poll(pf, (nfds_t)np, busy ? 0 : 250);
        if (r < 0 && errno != EINTR) break;
        for (int i = 0; r > 0 && i < np; i++) {
            if (!pf[i].revents) continue;
            if (pf[i].fd == g_lsock) { listen_take(); continue; }
            if (pf[i].fd == g_xc.fd) { xc_read(&g_xc, now_ms()); continue; }
            ssize_t k = read(g_port, buf, sizeof buf);
            if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (k <= 0) { port_close(); continue; }   /* the host went away */
            if (!on_bytes(buf, (size_t)k)) port_close();
            if (ag.once_hello && ag.hello) return 0;
        }
        if (g_port >= 0 && !g_stop && ag.hello && g_clip != CLIP_NONE && !ag.no_clip && now - last_clip >= 1000) {
            last_clip = now;
            clip_poll();
        }
        if (g_resize && now - last_rs >= 200) { last_rs = now; resize_poll(now); }
        static uint64_t last_win;
        if (g_port >= 0 && ag.win.watching && now - last_win >= 500) { last_win = now; win_send(0); }   /* seamless: a few short programs a poll */
        if (busy) out_step();
    }
    if (g_stop) say("stopping (signal)");
    if (g_lsock >= 0) unlink(g_sock_path);
    xc_close(&g_xc);
    port_close();
    return 0;
}
#endif
