/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vslop-agent - the guest side of vslop's shared clipboard and file
 * transfer, and (protocol 2) the guest's addresses, a clean shutdown or
 * restart, and setting the clock for the host (docs/GUEST_AGENT.md). One source for Windows (MinGW, a GUI
 * program with no window shown) and Linux (static), linked with
 * src/ctl/agent_proto.c.
 *
 *   vslop-agent [options]          run: talk to vslop over the virtio-serial
 *                                  port "org.virtualslop.agent.0"
 *   vslop-agent send FILE...       hand files to the running agent, which
 *                                  sends them to the host's -agent-dir folder
 *   vslop-agent status             (Linux) ask the running agent whether it
 *                                  talks to the host: exit 0 connected,
 *                                  3 running but not connected (the reason
 *                                  printed), 1 not running
 * Options (both):
 *   --dir DIR        where files from the host land (default: Downloads\vslop
 *                    on Windows, ~/Downloads/vslop on Linux)
 *   --no-files / --no-clip   do not take part in that
 *   --no-power       do not shut down or restart when the host asks
 *   --no-time        do not set the clock when the host asks
 * Linux only:
 *   --port PATH      the port device (default: found by name in sysfs)
 *   --clip x11|wayland|none|file:PATH   clipboard backend (default: wayland
 *                    when WAYLAND_DISPLAY is set and wl-copy/wl-paste exist,
 *                    else x11 when DISPLAY is set and xclip exists, else
 *                    none: on a Wayland desktop xclip only sees XWayland's
 *                    clipboard, which GNOME does not keep in step); file: a
 *                    plain file, for tests
 *   --once-hello     exit 0 as soon as the host answered hello (tests)
 * Windows only:
 *   --no-open        do not open the folder when files arrive
 *
 * What the host sends is untrusted like any input: names are cleaned with
 * agp_name_clean() again here, files are written under the folder only
 * (created new, never replacing one: "name (1).ext"), nothing received is
 * run or opened, sizes are checked against what was announced. A
 * shutdown is only ever off or restart (no command from the host is run);
 * a time outside AGP_TIME_MIN..AGP_TIME_MAX is refused. Setting the clock
 * needs the right to (Linux: root or CAP_SYS_TIME; Windows: the "change
 * the system time" privilege): without it the host is told "denied".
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
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ctl/agent_proto.h"
#include "version.h"

#define AGENT_NAME "vslop-agent 2"
#define SEND_QUEUE 256
#define TEXT_MAX AGP_CLIP_MAX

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
    int qn;
    struct { int active, ended; uint32_t id; uint64_t size, sent; char name[AGP_NAME_OUT + 1]; } out;
    uint32_t next_id;
    uint32_t received_batch;       /* files received since the folder was last shown */
} ag;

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
static void files_arrived(void);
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
    if (!ag.no_files) caps |= AGP_CAP_FILES_TO_GUEST | AGP_CAP_FILES_FROM_GUEST;
    caps |= AGP_CAP_INFO;
    if (!ag.no_power) caps |= AGP_CAP_POWER;
    if (!ag.no_time) caps |= AGP_CAP_TIME;
    agp_p16(b, AGP_VERSION); agp_p16(b + 2, 0); agp_p32(b + 4, caps);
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
    if (send_msg(AGP_CLIP_TEXT, t, (uint32_t)n, NULL, 0)) ag.clip_sent_hash = h;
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
    files_arrived();
}

static void out_next(void)
{
    while (!ag.out.active && ag.qn && ag.hello) {
        char *path = ag.q[0];
        memmove(ag.q, ag.q + 1, (size_t)(ag.qn - 1) * sizeof ag.q[0]);
        ag.qn--;
        uint64_t size;
        const char *base;
        if (!(ag.hcaps & AGP_CAP_FILES_FROM_GUEST)) { say("the host takes no files (vslop -agent-files)"); free(path); continue; }
        if (!out_open(path, &size, &base)) { say("cannot send %s", path); free(path); continue; }
        if (!agp_name_clean((const uint8_t *)base, strlen(base), ag.out.name)) { say("cannot send %s: its name", path); out_close(); free(path); continue; }
        free(path);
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
        out_close(); ag.out.active = 0;
        return ag.qn != 0;
    }
    if (k) send_msg(AGP_FILE_DATA, chunk, 4 + k, NULL, 0);
    ag.out.sent += k;
    if (ag.out.sent == ag.out.size) { send_msg(AGP_FILE_END, chunk, 4, NULL, 0); ag.out.ended = 1; }
    return !ag.out.ended;
}
static void queue_send(const char *path)
{
    if (ag.qn == SEND_QUEUE) { say("too many files waiting; %s not sent", path); return; }
    char *c = strdup(path);
    if (c) ag.q[ag.qn++] = c;
}

static void on_msg(uint16_t type, const uint8_t *b, uint32_t n)
{
    uint32_t id, st;
    switch (type) {
    case AGP_HELLO: {
        uint16_t ver; uint32_t caps; char nm[AGP_AGENT_NAME_MAX + 1];
        if (!agp_parse_hello(b, n, &ver, &caps, nm)) return;
        if (!ag.hello) say("connected to %s (protocol %u, caps %u)", nm, ver, (unsigned)caps);
        ag.hello = 1; ag.hcaps = caps;
        if (agp_g16(b + 2) & AGP_HELLO_REQUEST) send_hello();   /* the host started again (a snapshot load) */
        break; }
    case AGP_CLIP_TEXT:
        if (ag.no_clip || n > AGP_CLIP_MAX || !agp_utf8_ok(b, n)) return;
        ag.clip_set_hash = hash64(b, n);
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
        out_close(); ag.out.active = 0;
        break;
    case AGP_INFO_REQ: on_info_req(b, n); break;
    case AGP_POWER: on_power(b, n); break;
    case AGP_TIME_SET: on_time_set(b, n); break;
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
    if (ag.out.active) { out_close(); ag.out.active = 0; }
    ag.hello = 0;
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
static HWND g_wnd;
static HANDLE g_port = INVALID_HANDLE_VALUE, g_rd_ev, g_wr_ev;
static OVERLAPPED g_rd_ov;
static uint8_t g_rd_buf[65536];
static int g_rd_pending;
static WCHAR g_dir[MAX_PATH], g_logpath[MAX_PATH];
static HANDLE g_in_h = INVALID_HANDLE_VALUE, g_out_h = INVALID_HANDLE_VALUE;
static WCHAR g_in_part[MAX_PATH + 64];
static DWORD g_last_open_tick;
#define WM_SENDQ (WM_APP + 1)
#define TIMER_PORT 1
#define TIMER_OPEN 2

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
    CancelIo(g_port);
    if (g_rd_pending) { DWORD got; GetOverlappedResult(g_port, &g_rd_ov, &got, TRUE); }
    CloseHandle(g_port);
    g_port = INVALID_HANDLE_VALUE;
    g_rd_pending = 0;
    if (ag.connected) say("port closed");
    ag.connected = 0;
    session_end();
}
static void read_start(void)
{
    while (g_port != INVALID_HANDLE_VALUE && !g_rd_pending) {
        memset(&g_rd_ov, 0, sizeof g_rd_ov);
        g_rd_ov.hEvent = g_rd_ev;
        DWORD got = 0;
        if (ReadFile(g_port, g_rd_buf, sizeof g_rd_buf, &got, &g_rd_ov)) {   /* done at once */
            if (got && !on_bytes(g_rd_buf, got)) { port_close(); return; }
            continue;
        }
        if (GetLastError() == ERROR_IO_PENDING) { g_rd_pending = 1; return; }
        say("reading the port failed (%lu)", GetLastError());
        port_close();
    }
}
static void read_done(void)
{
    DWORD got = 0;
    g_rd_pending = 0;
    if (!GetOverlappedResult(g_port, &g_rd_ov, &got, FALSE)) { say("reading the port failed (%lu)", GetLastError()); port_close(); return; }
    if (got && !on_bytes(g_rd_buf, got)) { port_close(); return; }
    read_start();
}
static DWORD g_open_err;   /* the last reason opening the port failed, said once */
static int port_open(void)
{
    if (g_port != INVALID_HANDLE_VALUE) return 1;
    g_port = CreateFileW(L"\\\\.\\Global\\" TEXT(AGP_PORT_NAME), GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED, NULL);
    if (g_port == INVALID_HANDLE_VALUE) {
        /* retried every 5 s: say why once per new reason (5: the port's
         * access list lets only administrators in - install.ps1 opens it
         * to the desktop user; 2: no port, vslop without -agent) */
        DWORD e = GetLastError();
        if (e != g_open_err) {
            g_open_err = e;
            say("cannot open the port (error %lu%s)", e,
                e == ERROR_ACCESS_DENIED ? ": access denied - run the guest tools' install.cmd again" :
                e == ERROR_FILE_NOT_FOUND ? ": not there - is vslop running with -agent?" : "");
        }
        return 0;
    }
    g_open_err = 0;
    ag.connected = 1;
    say("port open");
    session_start();
    read_start();
    return g_port != INVALID_HANDLE_VALUE;
}
static int port_write(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n && g_port != INVALID_HANDLE_VALUE) {
        DWORD k = n > 32768 ? 32768 : (DWORD)n, put = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.hEvent = g_wr_ev;
        if (!WriteFile(g_port, b, k, &put, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(g_port, &ov, &put, TRUE)) {
                DWORD e = GetLastError();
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
    if (!ag.no_open && (ag.received_batch == 1 || now - g_last_open_tick > 10000))
        ShellExecuteW(NULL, L"open", g_dir, NULL, NULL, SW_SHOWNORMAL);
    g_last_open_tick = now;
    ag.received_batch = 0;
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
static int power_check(uint32_t action) { (void)action; return priv_on(L"SeShutdownPrivilege") ? AGP_R_OK : AGP_R_DENIED; }
static int power_do(uint32_t action)
{
    UINT how = (action == AGP_POWER_REBOOT ? EWX_REBOOT : EWX_POWEROFF) | EWX_FORCEIFHUNG;
    if (ExitWindowsEx(how, SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED)) return AGP_R_OK;
    return GetLastError() == ERROR_PRIVILEGE_NOT_HELD ? AGP_R_DENIED : AGP_R_FAILED;
}
static int clock_set(uint64_t sec, uint32_t nsec)
{
    if (!priv_on(L"SeSystemtimePrivilege")) return AGP_R_DENIED;
    uint64_t ft = (sec * 10000000ull + nsec / 100u) + 116444736000000000ull;   /* 100 ns since 1601 */
    FILETIME f;
    SYSTEMTIME st;
    f.dwLowDateTime = (DWORD)ft; f.dwHighDateTime = (DWORD)(ft >> 32);
    if (!FileTimeToSystemTime(&f, &st)) return AGP_R_BAD;
    if (SetSystemTime(&st)) return AGP_R_OK;
    return GetLastError() == ERROR_PRIVILEGE_NOT_HELD ? AGP_R_DENIED : AGP_R_FAILED;
}

/* "Send to > VirtualSlop host" for this user: a shortcut to this program
 * with "send" (idempotent). */
static void sendto_shortcut(void)
{
    WCHAR *st = NULL, exe[MAX_PATH], lnk[MAX_PATH + 64];
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_SendTo, 0, NULL, &st))) return;
    swprintf(lnk, sizeof lnk / sizeof lnk[0], L"%ls\\VirtualSlop host.lnk", st);
    CoTaskMemFree(st);
    if (GetFileAttributesW(lnk) != INVALID_FILE_ATTRIBUTES) return;
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return;
    IShellLinkW *sl = NULL;
    if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) return;
    sl->lpVtbl->SetPath(sl, exe);
    sl->lpVtbl->SetArguments(sl, L"send");
    sl->lpVtbl->SetDescription(sl, L"Send to the vslop host's transfer folder");
    IPersistFile *pf = NULL;
    if (SUCCEEDED(sl->lpVtbl->QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
        pf->lpVtbl->Save(pf, lnk, TRUE);
        pf->lpVtbl->Release(pf);
    }
    sl->lpVtbl->Release(sl);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CLIPBOARDUPDATE: if (ag.connected) clip_read(); return 0;
    case WM_TIMER:
        if (w == TIMER_PORT && g_port == INVALID_HANDLE_VALUE) port_open();
        return 0;
    case WM_COPYDATA: {   /* "vslop-agent send FILE...": UTF-16 paths, NUL-separated */
        const COPYDATASTRUCT *cd = (const COPYDATASTRUCT *)l;
        if (cd->dwData != 0x56534E44u || cd->cbData > (1u << 20) || cd->cbData % 2) return FALSE;
        const WCHAR *p = (const WCHAR *)cd->lpData;
        size_t nw = cd->cbData / 2, i = 0;
        while (i < nw) {
            size_t k = 0;
            while (i + k < nw && p[i + k]) k++;
            if (k) { char *u = w2u(p + i, (int)k, NULL); if (u) { queue_send(u); free(u); } }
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

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)prev; (void)cmd; (void)show;
    int argc = 0;
    WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    if (argc >= 2 && !wcscmp(argv[1], L"send")) return send_mode(argc, argv);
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
    g_rd_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_wr_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ag.body || !g_rd_ev || !g_wr_ev) return 1;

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
    port_open();
    SetTimer(g_wnd, TIMER_PORT, 5000, NULL);

    for (;;) {
        int busy = ag.connected && ag.hello && (ag.qn || (ag.out.active && !ag.out.ended));
        DWORD r = MsgWaitForMultipleObjects(g_rd_pending ? 1 : 0, &g_rd_ev, FALSE, busy ? 0 : INFINITE, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 && g_rd_pending) { read_done(); continue; }
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { port_close(); return 0; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (busy) out_step();
    }
}

#else
/* ================================================================ Linux */
static int g_port = -1, g_lsock = -1;
static char g_dir[4096], g_port_path[512], g_sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static enum { CLIP_NONE, CLIP_X11, CLIP_WAYLAND, CLIP_FILE } g_clip;
static char g_clip_file[4096];
static int g_in_fd = -1, g_out_fd = -1;
static char g_in_part[64];
static char g_port_why[640];          /* why there is no port now, for "status" */
static int g_dirfd = -1;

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
    if (g_port >= 0) { close(g_port); say("port closed"); }
    g_port = -1;
    ag.connected = 0;
    session_end();
}
static int port_open(void)
{
    char p[512];
    if (g_port >= 0) return 1;
    char why[sizeof g_port_why];
    if (g_port_path[0]) snprintf(p, sizeof p, "%s", g_port_path);
    else if (!find_port(p, sizeof p)) {
        snprintf(g_port_why, sizeof g_port_why, "no agent port in this VM: start vslop with -agent (or -guest-tools)");
        return 0;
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
        if (k < 0 && errno == EINTR) continue;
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
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            n += (size_t)k;
        }
        close(pout[0]);
        if (b) b[n] = 0;
        *out = b; *out_n = n;
    }
    int st = 0;
    /* xclip -i and wl-copy stay behind to serve the text: they fork first */
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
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
    } else if (g_clip == CLIP_WAYLAND) {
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
static int clock_set(uint64_t sec, uint32_t nsec)
{
    struct timespec ts;
    ts.tv_sec = (time_t)sec; ts.tv_nsec = (long)nsec;
    if (clock_settime(CLOCK_REALTIME, &ts) == 0) return AGP_R_OK;
    return errno == EPERM ? AGP_R_DENIED : AGP_R_FAILED;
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

/* ---- "vslop-agent send": a socket only this user can reach */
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
    int queued = 0;
    for (size_t i = 0; i < n;) {
        size_t k = strlen(buf + i);
        if (k && buf[i] == '/') { queue_send(buf + i); queued++; }
        i += k + 1;
    }
    char r[800];
    if (queued) snprintf(r, sizeof r, "%s", !ag.hello ? "not connected to the host now; queued\n" : "queued\n");
    else if (ag.hello) snprintf(r, sizeof r, "connected to the host (clipboard: %s)\n",
                                ag.no_clip ? "off" : g_clip == CLIP_WAYLAND ? "wayland" : g_clip == CLIP_X11 ? "x11" :
                                g_clip == CLIP_FILE ? "file" : "none: no xclip or wl-clipboard");
    else if (g_port >= 0) snprintf(r, sizeof r, "not connected: port open, the host has not answered\n");
    else snprintf(r, sizeof r, "not connected: %s\n", g_port_why[0] ? g_port_why : "no port yet");
    if (write(c, r, strlen(r)) < 0) {}
    close(c);
}
static int send_mode(int argc, char **argv)
{
    sock_path();
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", g_sock_path);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a)) {
        fprintf(stderr, "vslop-agent send: the agent is not running (no %s)\n", g_sock_path);
        return 1;
    }
    int status = argc >= 2 && !strcmp(argv[1], "status");
    for (int i = 2; i < argc && !status; i++) {
        char *rp = realpath(argv[i], NULL);
        struct stat st;
        if (!rp || stat(rp, &st) || !S_ISREG(st.st_mode)) { fprintf(stderr, "vslop-agent send: %s: not a file\n", argv[i]); free(rp); continue; }
        if (write(s, rp, strlen(rp) + 1) < 0) { free(rp); break; }
        free(rp);
    }
    shutdown(s, SHUT_WR);
    char r[1024];
    size_t got = 0;
    for (;;) {
        ssize_t k = read(s, r + got, sizeof r - 1 - got);
        if (k <= 0 || (got += (size_t)k) == sizeof r - 1) break;
    }
    r[got] = 0;
    fputs(r, stdout);
    close(s);
    if (status) return !strncmp(r, "connected", 9) ? 0 : 3;
    return 0;
}

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && (!strcmp(argv[1], "send") || !strcmp(argv[1], "status"))) return send_mode(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "--version")) { printf("vslop-agent %s\n", VSLOP_VERSION); return 0; }
    const char *clip = NULL, *home = getenv("HOME");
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
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc) snprintf(g_dir, sizeof g_dir, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) snprintf(g_port_path, sizeof g_port_path, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--clip") && i + 1 < argc) clip = argv[++i];
        else { fprintf(stderr, "usage: vslop-agent [--dir DIR] [--port PATH] [--clip x11|wayland|none|file:PATH] [--no-files] [--no-clip]\n"
                               "                   [--no-power] [--no-time]\n"
                               "       vslop-agent send FILE...\n       vslop-agent status\n"); return 2; }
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
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    listen_start();
    say("files from the host go to %s", g_dir);
    uint64_t last_try = 0, last_clip = 0;
    static uint8_t buf[65536];
    while (!g_stop) {
        uint64_t now = now_ms();
        if (g_port < 0 && now - last_try >= 2000) {
            last_try = now;
            port_open();
        }
        int busy = g_port >= 0 && ag.hello && (ag.qn || (ag.out.active && !ag.out.ended));
        struct pollfd pf[2];
        int np = 0;
        if (g_port >= 0) { pf[np].fd = g_port; pf[np].events = POLLIN; np++; }
        if (g_lsock >= 0) { pf[np].fd = g_lsock; pf[np].events = POLLIN; np++; }
        int r = poll(pf, (nfds_t)np, busy ? 0 : 250);
        if (r < 0 && errno != EINTR) break;
        for (int i = 0; r > 0 && i < np; i++) {
            if (!pf[i].revents) continue;
            if (pf[i].fd == g_lsock) { listen_take(); continue; }
            ssize_t k = read(g_port, buf, sizeof buf);
            if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (k <= 0) { port_close(); continue; }   /* the host went away */
            if (!on_bytes(buf, (size_t)k)) port_close();
            if (ag.once_hello && ag.hello) return 0;
        }
        if (g_port >= 0 && ag.hello && g_clip != CLIP_NONE && !ag.no_clip && now - last_clip >= 1000) {
            last_clip = now;
            clip_poll();
        }
        if (busy) out_step();
    }
    if (g_lsock >= 0) unlink(g_sock_path);
    port_close();
    return 0;
}
#endif
