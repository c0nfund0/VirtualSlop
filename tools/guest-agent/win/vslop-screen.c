// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vslop-screen.exe - the guest tools' screen service for vslop's HCS
 * engine (docs/HCS_ENGINE.md "The fast view"). A user-mode program, no
 * driver of its own.
 *
 * As the service "VSlopScreen" (LocalSystem, auto start; -install) it
 *  - owns the virtual monitor (the Virtual Display Driver, controlled
 *    through vslop-vdd.exe next to it): on at service start as the only
 *    display, rendered on the GPU partition's adapter, and kept on through
 *    lock, UAC, logoff and logon. It goes off, Hyper-V Video attached again
 *    as primary, when the host chooses the boot view (RDP) by hand, when no
 *    capture has worked for a while (20 s after turning on, 8 s later),
 *    and when the service stops (also at shutdown; a third crash runs
 *    "vslop-vdd off"). Without the service the guest has only Hyper-V
 *    Video, which the host's RDP view shows (boot, a slow service start);
 *  - starts one capture process (-agent) in the active console session
 *    with its own SYSTEM token moved to that session, so the capture
 *    follows the input desktop: the logon screen, lock screen and UAC
 *    prompts (the Winlogon desktop) are captured and take input like the
 *    user's desktop;
 *  - sends Ctrl+Alt+Del (SendSAS) and locks the session for the host;
 *  - applies what the host staged in %ProgramData%\VirtualSlop\staged at
 *    its start, before the virtual monitor goes on (staged_apply()): its
 *    own updated programs and the host's display driver files;
 *  - does nothing when the guest is not in an HCS VM (no Hyper-V Video):
 *    installing the guest tools under vslop's own engine is harmless.
 *
 * The capture process captures the primary output with DXGI desktop
 * duplication, takes only the changed rectangles the duplication reports,
 * and sends them uncompressed over an HvSocket to the host's window
 * (service port 50125, src/core/fastview_proto.h). Host and guest are the
 * same machine, so the socket carries raw pixels (24-bit BGR, FV_FRAME24,
 * from a sender thread that sends one frame while the next is packed) and
 * no encoder adds latency. The pointer shape and position go separately;
 * the host's mouse and keyboard come back on the same socket and are
 * replayed with SendInput on one thread, in order. When the foreground
 * program clips the pointer, or hides it while covering the screen (a
 * game), it tells the host (FV_PTRMODE), which then sends relative moves.
 * GDI capture (BitBlt, changed 64x64 tiles, the cursor sent as a shape)
 * gives the picture whenever no duplication does: at the start, while
 * duplications are lost again and again right after they were made (seen
 * for tens of seconds after a display change and with a full-screen game)
 * and on the Winlogon desktop, where the virtual monitor's duplication
 * gives no frame. Duplications are made and watched by a thread of their
 * own (screen_dup.c, screen_dxgi.c; when to try: screen_core.c).
 *
 * A second process (-sound, screen_sound.c) carries the guest's sound and
 * the host's microphone over a Hyper-V socket of its own.
 *
 * The host is trusted here (it runs the VM); still every message from it
 * is length-checked before use. Logs: vslop-service.log, vslop-screen.log,
 * vslop-sound.log and vslop-display-calls.log (vslop-vdd's layout calls) next to the exe,
 * each kept under 2 MB.
 *
 * usage: vslop-screen -install | -uninstall    (elevated; the service)
 *        vslop-screen [-seconds N] [-gdi] [-bgra] [-log FILE]
 *                                     (a capture in this session, for tests)
 *   -gdi       GDI capture only;  -bgra  32-bit pixels (FV_FRAME)
 *   VSLOP_FV_TCP=PORT: TCP to 127.0.0.1:PORT instead of the HvSocket
 *   (tests under Wine)
 * It reconnects every 2 s while the host is not listening, and runs until
 * -seconds pass or the session ends.
 *
 * Built by the Makefile (`make windows`: build/vslop-screen.exe) and put on
 * the guest tools disc (windows\screen) by tools/make_guest_tools.py.
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <wtsapi32.h>
#include <cfgmgr32.h>
#include <io.h>
#ifndef SERVICE_ACCEPT_PRESHUTDOWN
#define SERVICE_ACCEPT_PRESHUTDOWN 0x100
#endif
#ifndef SERVICE_CONTROL_PRESHUTDOWN
#define SERVICE_CONTROL_PRESHUTDOWN 0x0F
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <psapi.h>
#include <x86intrin.h>

#include <sddl.h>
#include <aclapi.h>

#include "core/fastview_proto.h"
#include "screen_core.h"
#include "screen_dup.h"
#include "screen_sound.h"

#define AF_HYPERV_ 34
#define HV_PROTOCOL_RAW_ 1
typedef struct {
    USHORT Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV_;
static const GUID PARENT = {0xa42e7cda, 0xd03f, 0x480c, {0x9c, 0xc2, 0xa4, 0xde, 0x20, 0xab, 0xb8, 0x78}};

static FILE *g_log;
static SOCKET g_s = INVALID_SOCKET;
static CRITICAL_SECTION g_send_lock;
static volatile LONG g_dead; /* the connection broke */
static int g_out_x, g_out_y, g_w, g_h; /* the captured output, desktop coords */
/* shared between the service and its capture process */
struct vs_state {
    volatile LONG want_rdp;            /* the host chose RDP by hand (FV_VIEW) */
    volatile LONG agent_pid;
    volatile LONGLONG last_stream_ms;  /* GetTickCount64 of the agent's last second with the host */
    volatile LONG exit_why;            /* the agent's last exit: 3 desktop changed */
    volatile LONGLONG cap_ms;          /* last time the capture worked on the input desktop */
    volatile LONG want_desk;           /* the agent's restart goes to 1 Winlogon, 0 Default */
    volatile LONG in_desk;             /* input on 1 Winlogon, 0 another desktop, -1 unknown */
    volatile LONG want_sas;            /* the host asked for Ctrl+Alt+Del (the service sends it) */
    volatile LONG want_lock;           /* lock the session (the service, when the agent could not) */
    volatile LONG hand_fast;           /* the host chose the fast view by hand after RDP: no fallback */
};
static struct vs_state *g_state;
static int g_agent; /* started by the service (-agent) */
#define STATE_NAME L"Global\\VSlopScreenState"

/* the latest input mark (FV_MARK) and when its input had been replayed */
static CRITICAL_SECTION g_mark_lock;
static uint32_t g_mark_id, g_mark_sent;
static uint64_t g_mark_t;

void logf_(const char *fmt, ...)
{
    if (!g_log)
        return;
    char line[1024]; /* one write: several threads log */
    SYSTEMTIME t;
    GetLocalTime(&t);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    line[sizeof line - 1] = 0;
    fprintf(g_log, "%02u:%02u:%02u.%03u %s", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line);
    fflush(g_log);
}

uint64_t qpc(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}

static uint64_t qpc_freq(void)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (uint64_t)f.QuadPart;
}

/* ---- socket ---- */
static SOCKET connect_host(void)
{
    const char *tcp = getenv("VSLOP_FV_TCP");
    SOCKET s;
    if (tcp) {
        struct sockaddr_in in;
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        memset(&in, 0, sizeof in);
        in.sin_family = AF_INET;
        in.sin_port = htons((u_short)atoi(tcp));
        in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (s != INVALID_SOCKET && connect(s, (struct sockaddr *)&in, sizeof in)) {
            closesocket(s);
            s = INVALID_SOCKET;
        }
    } else {
        s = socket(AF_HYPERV_, SOCK_STREAM, HV_PROTOCOL_RAW_);
        if (s == INVALID_SOCKET)
            return s;
        SOCKADDR_HV_ a;
        memset(&a, 0, sizeof a);
        a.Family = AF_HYPERV_;
        a.VmId = PARENT;
        a.ServiceId.Data1 = FV_PORT;
        a.ServiceId.Data2 = 0xfacb;
        a.ServiceId.Data3 = 0x11e6;
        static const unsigned char d4[8] = {0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3};
        memcpy(a.ServiceId.Data4, d4, 8);
        if (connect(s, (struct sockaddr *)&a, sizeof a)) {
            closesocket(s);
            return INVALID_SOCKET;
        }
    }
    if (s != INVALID_SOCKET) {
        int big = 8 << 20, one = 1;
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&big, sizeof big);
        if (tcp)
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    }
    return s;
}

static int send_all(const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        int k = send(g_s, c, n > (1u << 30) ? (1 << 30) : (int)n, 0);
        if (k <= 0) {
            InterlockedExchange(&g_dead, 1);
            return 0;
        }
        c += k;
        n -= (size_t)k;
    }
    return 1;
}

/* header and payload in one locked send (the input thread sends PONGs) */
int send_msg(uint32_t type, const void *a, size_t an, const void *b, size_t bn)
{
    struct fv_hdr h = {FV_MAGIC, type, (uint32_t)(an + bn)};
    EnterCriticalSection(&g_send_lock);
    int ok = send_all(&h, sizeof h) && (!an || send_all(a, an)) && (!bn || send_all(b, bn));
    LeaveCriticalSection(&g_send_lock);
    return ok;
}

/* The capture's threads before a game's: Windows' multimedia scheduler
 * (its "Capture" task) runs them first and keeps a share of the processor
 * for everybody else; without it, a little above normal. */
void boost_thread(const char *who)
{
    static HANDLE(WINAPI * set)(LPCWSTR, LPDWORD);
    if (!set) {
        HMODULE m = LoadLibraryExW(L"avrt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        set = m ? (HANDLE(WINAPI *)(LPCWSTR, LPDWORD))(void (*)(void))GetProcAddress(m, "AvSetMmThreadCharacteristicsW")
                : NULL;
    }
    DWORD task = 0;
    if (set && set(L"Capture", &task))
        return; /* until the thread ends */
    logf_("%s: no multimedia scheduling (%lu): priority above normal\n", who, (unsigned long)GetLastError());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}

/* ---- the input desktop (Winlogon for logon, lock, UAC) ---- */
static __thread HDESK t_desk; /* the desktop this thread was moved to */

/* 1 if input goes to another desktop than this thread's */
static int desktop_differs(void)
{
    HDESK in = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!in)
        return 0;
    wchar_t a[64] = L"", b[64] = L"";
    DWORD n;
    GetUserObjectInformationW(in, UOI_NAME, a, sizeof a - 2, &n);
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, b, sizeof b - 2, &n);
    CloseDesktop(in);
    return wcscmp(a, b) != 0;
}

/* 1 if input goes to the Winlogon desktop, 0 to another, -1 unknown */
static int input_is_winlogon(void)
{
    HDESK in = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!in)
        return -1;
    wchar_t a[64] = L"";
    DWORD n;
    GetUserObjectInformationW(in, UOI_NAME, a, sizeof a - 2, &n);
    CloseDesktop(in);
    return !_wcsicmp(a, L"Winlogon");
}

/* moves the calling thread to the desktop that gets input now; 1 if it
 * moved. Works for SYSTEM (the service's agent); for a user process the
 * Winlogon desktop does not open and nothing changes. */
int sync_desktop(void)
{
    HDESK in = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!in)
        return 0;
    wchar_t a[64] = L"", b[64] = L"";
    DWORD n;
    GetUserObjectInformationW(in, UOI_NAME, a, sizeof a - 2, &n);
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, b, sizeof b - 2, &n);
    if (!wcscmp(a, b)) {
        CloseDesktop(in);
        return 0;
    }
    if (!SetThreadDesktop(in)) {
        static DWORD said;
        if (said != GetLastError())
            logf_("SetThreadDesktop %ls: error %lu\n", a, (unsigned long)(said = GetLastError()));
        CloseDesktop(in);
        return 0;
    }
    if (t_desk)
        CloseDesktop(t_desk);
    t_desk = in;
    logf_("now on the %ls desktop (was %ls)\n", a, b);
    return 1;
}

/* this thread's desktop handle, for whoever closes it after the thread's end */
HDESK desk_take(void)
{
    HDESK h = t_desk;
    t_desk = NULL;
    return h;
}

/* ---- input from the host ---- */
/* absolute (FV_MOUSE, guest desktop pixels) or relative (FV_MOUSEREL,
 * mickeys); buttons and wheel in the same SendInput, after the move */
static void do_mouse(const struct fv_mouse *m, int rel)
{
    static uint32_t old_buttons;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw < 2 || vh < 2)
        return;
    INPUT in[5];
    int n = 0;
    memset(in, 0, sizeof in);
    if (rel) {
        if (m->x || m->y) {
            in[n].type = INPUT_MOUSE;
            in[n].mi.dx = m->x < -SCR_MOUSE_MAX ? -SCR_MOUSE_MAX : m->x > SCR_MOUSE_MAX ? SCR_MOUSE_MAX : m->x;
            in[n].mi.dy = m->y < -SCR_MOUSE_MAX ? -SCR_MOUSE_MAX : m->y > SCR_MOUSE_MAX ? SCR_MOUSE_MAX : m->y;
            in[n].mi.dwFlags = MOUSEEVENTF_MOVE;
            n++;
        }
    } else {
        int x = m->x < 0 ? 0 : m->x >= g_w ? g_w - 1 : m->x;
        int y = m->y < 0 ? 0 : m->y >= g_h ? g_h - 1 : m->y;
        in[n].type = INPUT_MOUSE;
        in[n].mi.dx = (LONG)(((int64_t)(g_out_x + x - vx) * 65535) / (vw - 1));
        in[n].mi.dy = (LONG)(((int64_t)(g_out_y + y - vy) * 65535) / (vh - 1));
        in[n].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        n++;
    }
    static const DWORD down[3] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN};
    static const DWORD up[3] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP};
    for (int b = 0; b < 3; b++) {
        uint32_t bit = 1u << b;
        if ((m->buttons ^ old_buttons) & bit) {
            in[n].type = INPUT_MOUSE;
            in[n].mi.dwFlags = (m->buttons & bit) ? down[b] : up[b];
            n++;
        }
    }
    old_buttons = m->buttons & 7u;
    if (m->wheel) {
        in[n].type = INPUT_MOUSE;
        in[n].mi.dwFlags = MOUSEEVENTF_WHEEL;
        in[n].mi.mouseData = (DWORD)m->wheel;
        n++;
    }
    if (n)
        SendInput((UINT)n, in, sizeof(INPUT));
}

static void do_key(const struct fv_key *k)
{
    INPUT in;
    memset(&in, 0, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = (WORD)(k->scan & 0xff);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | ((k->flags & 1) ? KEYEVENTF_KEYUP : 0) |
                    ((k->flags & 2) ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof in);
}

/* text typed as Unicode key strokes (the host's clipboard) */
static void do_text(const unsigned char *p, uint32_t n)
{
    INPUT in[2 * 128];
    int k = 0;
    for (uint32_t i = 0; i + 1 < n && k + 2 <= 2 * 128; i += 2) {
        WCHAR c = (WCHAR)(p[i] | (p[i + 1] << 8));
        if (c == L'\r')
            continue;
        memset(&in[k], 0, 2 * sizeof in[0]);
        in[k].type = in[k + 1].type = INPUT_KEYBOARD;
        if (c == L'\n') {
            in[k].ki.wVk = in[k + 1].ki.wVk = VK_RETURN;
        } else if (c == L'\t') {
            in[k].ki.wVk = in[k + 1].ki.wVk = VK_TAB;
        } else {
            in[k].ki.wScan = in[k + 1].ki.wScan = c;
            in[k].ki.dwFlags = KEYEVENTF_UNICODE;
            in[k + 1].ki.dwFlags = KEYEVENTF_UNICODE;
        }
        in[k + 1].ki.dwFlags |= KEYEVENTF_KEYUP;
        k += 2;
    }
    if (k)
        SendInput((UINT)k, in, sizeof in[0]);
}

/* Ctrl+Alt+Del (the service, SendSAS), lock, the Windows key */
static void do_action(uint32_t what)
{
    if (what == 1) {
        logf_("host: Ctrl+Alt+Del\n");
        if (g_state)
            InterlockedExchange(&g_state->want_sas, 1);
    } else if (what == 2) {
        BOOL ok = LockWorkStation();
        logf_("host: lock: LockWorkStation %s (%lu)\n", ok ? "ok" : "failed, the service locks",
              ok ? 0ul : (unsigned long)GetLastError());
        if (!ok && g_state)
            InterlockedExchange(&g_state->want_lock, 1);
    } else if (what == 3) {
        INPUT in[2];
        memset(in, 0, sizeof in);
        in[0].type = in[1].type = INPUT_KEYBOARD;
        in[0].ki.wVk = in[1].ki.wVk = VK_LWIN;
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof in[0]);
    }
}

static uint64_t ticks_us(uint64_t ticks)
{
    return ticks * 1000000u / qpc_freq();
}

/* What came from the host and is not replayed yet. A thread of its own
 * reads the socket, so that the input thread always knows whether more is
 * there: asking the socket (FIONREAD) is no good on a Hyper-V socket, and a
 * read that waits would hold a click back until the next message. */
static struct {
    unsigned char b[32768];
    int n, ended;
    CRITICAL_SECTION lock;
    HANDLE more, room;   /* something came, or the end; all of it was taken */
} g_ib;
static struct {          /* taken from there in one go: the input thread's own */
    unsigned char b[sizeof g_ib.b + 512];
    int at, n;
} g_it;

static DWORD WINAPI reader_thread(void *arg)
{
    (void)arg;
    boost_thread("reading");
    for (;;) {
        unsigned char b[4096];
        int k = recv(g_s, (char *)b, (int)sizeof b, 0);
        int put = 0;
        while (k > 0 && !put) {
            EnterCriticalSection(&g_ib.lock);
            if (k <= (int)sizeof g_ib.b - g_ib.n) {
                memcpy(g_ib.b + g_ib.n, b, (size_t)k);
                g_ib.n += k;
                put = 1;
            }
            LeaveCriticalSection(&g_ib.lock);
            if (!put && g_dead)
                break;
            if (!put)
                WaitForSingleObject(g_ib.room, 100);
        }
        if (!put) {
            EnterCriticalSection(&g_ib.lock);
            g_ib.ended = 1;
            LeaveCriticalSection(&g_ib.lock);
        }
        SetEvent(g_ib.more);
        if (!put)
            return 0;
    }
}

/* The next message: 1 = in h and buf (256 bytes). 0: none is here yet
 * (wait 0). -1: the connection ended or the host's stream is wrong. */
static int in_next(struct fv_hdr *h, unsigned char *buf, int wait)
{
    for (;;) {
        int have = g_it.n - g_it.at;
        if (have >= (int)sizeof *h) {
            memcpy(h, g_it.b + g_it.at, sizeof *h);
            if (h->magic != FV_MAGIC || h->len > 256)
                return -1;
            if (have >= (int)(sizeof *h + h->len)) {
                memcpy(buf, g_it.b + g_it.at + sizeof *h, h->len);
                g_it.at += (int)(sizeof *h + h->len);
                return 1;
            }
        }
        /* less than one message (at most 267 bytes) is left: the rest */
        memmove(g_it.b, g_it.b + g_it.at, (size_t)have);
        g_it.at = 0;
        g_it.n = have;
        EnterCriticalSection(&g_ib.lock);
        int k = g_ib.n, ended = g_ib.ended;
        memcpy(g_it.b + have, g_ib.b, (size_t)k);
        g_ib.n = 0;
        LeaveCriticalSection(&g_ib.lock);
        g_it.n += k;
        if (k) {
            SetEvent(g_ib.room);
            continue;
        }
        if (ended)
            return -1;
        if (!wait)
            return 0;
        WaitForSingleObject(g_ib.more, INFINITE);
    }
}

/* for the log, once a second at most, and only when something was slow */
static void input_note(int64_t late_us, int events, uint64_t call_us)
{
    static uint64_t last;
    static int64_t late;
    static uint64_t call;
    static int ev, calls;
    if (late_us > late) late = late_us;
    if (call_us > call) call = call_us;
    ev += events;
    calls += events > 0;
    uint64_t now = GetTickCount64();
    if (now - last < 1000)
        return;
    if (late >= 50000 || call >= 50000)
        logf_("input: up to %lld ms late, slowest SendInput %llu ms; %d mouse events in %d calls\n", (long long)(late / 1000),
              (unsigned long long)(call / 1000), ev, calls);
    last = now;
    late = 0;
    call = 0;
    ev = calls = 0;
}

static DWORD WINAPI input_thread(void *arg)
{
    (void)arg;
    boost_thread("input");
    if (!g_ib.more) {
        InitializeCriticalSection(&g_ib.lock);
        g_ib.more = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_ib.room = CreateEventW(NULL, FALSE, FALSE, NULL);
    }
    g_ib.n = g_ib.ended = 0;
    g_it.at = g_it.n = 0;
    HANDLE rd = CreateThread(NULL, 0, reader_thread, NULL, 0, NULL);
    if (!rd) {
        InterlockedExchange(&g_dead, 1);
        return 0;
    }
    int64_t best = INT64_MAX;
    uint32_t held = 0;   /* the buttons the guest has from here */
    struct fv_hdr h;
    unsigned char buf[256];
    int got = in_next(&h, buf, 1);
    while (got > 0) {
        if (h.type != FV_PING)
            sync_desktop(); /* input goes to the desktop shown now */
        if ((h.type == FV_MOUSE || h.type == FV_MOUSEREL) && h.len == sizeof(struct fv_mouse)) {
            uint32_t type = h.type;
            ScrMouse m, b;
            int events = 1;
            memcpy(&m, buf, sizeof m);
            while ((got = in_next(&h, buf, 0)) > 0 && h.type == type && h.len == sizeof b) {
                memcpy(&b, buf, sizeof b);
                if (!scr_mouse_merge(&m, &b, type == FV_MOUSEREL, held))
                    break;
                events++;
            }
            struct fv_mouse f = {m.x, m.y, m.buttons, m.wheel};
            uint64_t t = qpc();
            do_mouse(&f, type == FV_MOUSEREL);
            input_note(0, events, ticks_us(qpc() - t));
            held = m.buttons;
            if (!got)
                got = in_next(&h, buf, 1);
            continue;   /* h and buf hold the next message */
        }
        if (h.type == FV_PING && h.len == sizeof(struct fv_ping)) {
            struct fv_ping p;
            memcpy(&p, buf, sizeof p);
            p.guest_t = qpc();
            /* the same clock rate on both sides: 10 MHz under Hyper-V */
            input_note(scr_lateness(&best, (int64_t)ticks_us(p.guest_t), (int64_t)ticks_us(p.host_t)), 0, 0);
            send_msg(FV_PONG, &p, sizeof p, NULL, 0);
        } else if (h.type == FV_VIEW && h.len == sizeof(struct fv_view)) {
            struct fv_view v;
            memcpy(&v, buf, sizeof v);
            logf_("host: %s\n", v.rdp ? "RDP chosen by hand" : "fast view");
            if (g_state) {
                LONG was = InterlockedExchange(&g_state->want_rdp, v.rdp ? 1 : 0);
                if (v.rdp)
                    InterlockedExchange(&g_state->hand_fast, 0);
                else if (was)
                    InterlockedExchange(&g_state->hand_fast, 1);
            }
        } else if (h.type == FV_KEY && h.len == sizeof(struct fv_key)) {
            uint64_t t = qpc();
            do_key((const struct fv_key *)buf);
            input_note(0, 0, ticks_us(qpc() - t));
        } else if (h.type == FV_ACTION && h.len == sizeof(struct fv_action)) {
            struct fv_action a;
            memcpy(&a, buf, sizeof a);
            do_action(a.what);
        } else if (h.type == FV_TEXT && h.len <= 256) {
            do_text(buf, h.len);
        } else if (h.type == FV_MARK && h.len == sizeof(struct fv_mark)) {
            /* the input before it went through SendInput already (in order) */
            struct fv_mark m;
            memcpy(&m, buf, sizeof m);
            struct fv_markack a = {m.id, 0, qpc()};
            EnterCriticalSection(&g_mark_lock);
            g_mark_id = m.id;
            g_mark_t = a.guest_t;
            LeaveCriticalSection(&g_mark_lock);
            send_msg(FV_MARKACK, &a, sizeof a, NULL, 0);
        }
        got = in_next(&h, buf, 1);
    }
    InterlockedExchange(&g_dead, 1);
    shutdown(g_s, SD_BOTH);   /* the reader's recv() ends */
    WaitForSingleObject(rd, INFINITE);
    CloseHandle(rd);
    return 0;
}

/* ---- sending a frame: the rectangles out of a top-down BGRA image ---- */
static unsigned char *g_pay; /* the slot being packed */
/* one second of the log; the sender's part under g_st_lock, the rest the
 * capture thread's */
static struct screen_stats {
    unsigned frames, rects;
    unsigned long long bytes, presents;       /* presents: AccumulatedFrames */
    uint64_t copy_us, copy_max;               /* the copy until it can be read; GDI: the BitBlt */
    uint64_t pack_us, pack_max, wait_us;
    uint64_t pack_tsc, pack_cycles;           /* the clock and the thread's own cycles while packing */
    uint64_t age_us, age_max;                 /* from the present to the hand-over to the sender */
    uint64_t game_gap;                        /* longest time between two presents, us; duplication only */
} st;
static CRITICAL_SECTION g_st_lock;
static uint64_t g_send_us, g_sends;
static ScrGap g_gap;

static void add_max(uint64_t *sum, uint64_t *max, uint64_t v)
{
    *sum += v;
    if (v > *max)
        *max = v;
}

/* two payload buffers; the sender thread sends one while the next
 * frame is packed into the other */
static int g_bpp = 3;
static struct {
    unsigned char *p;
    size_t cap, n;
} g_slot[2];
static int g_cur;
static HANDLE g_go, g_done, g_sender;
static volatile LONG g_go_slot, g_sender_quit;

static DWORD WINAPI sender_thread(void *arg)
{
    (void)arg;
    boost_thread("sending");
    for (;;) {
        DWORD w = WaitForSingleObject(g_go, 200);
        if (g_sender_quit || g_dead)
            break;
        if (w != WAIT_OBJECT_0)
            continue;
        int k = (int)g_go_slot;
        uint64_t t = qpc();
        int ok = send_msg(g_bpp == 3 ? FV_FRAME24 : FV_FRAME, g_slot[k].p, g_slot[k].n, NULL, 0);
        uint64_t t1 = qpc();
        EnterCriticalSection(&g_st_lock);
        g_send_us += ticks_us(t1 - t);
        g_sends++;
        scr_gap_sent(&g_gap, GetTickCount64());
        LeaveCriticalSection(&g_st_lock);
        SetEvent(g_done);
        if (!ok)
            break;
    }
    SetEvent(g_done);
    return 0;
}

static void sender_start(void)
{
    if (!g_go) {
        g_go = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_done = CreateEventW(NULL, FALSE, TRUE, NULL);
    }
    ResetEvent(g_go);
    SetEvent(g_done);
    g_sender_quit = 0;
    g_sender = CreateThread(NULL, 0, sender_thread, NULL, 0, NULL);
}

static void sender_stop(void)
{
    g_sender_quit = 1;
    SetEvent(g_go);
    if (g_sender) {
        WaitForSingleObject(g_sender, 5000);
        CloseHandle(g_sender);
        g_sender = NULL;
    }
}

/* rgba: the image is R,G,B,x. done: called when the image is no longer
 * read, before any wait for the socket (may be NULL). */
static int send_frame(const unsigned char *img, size_t pitch, int rgba, const RECT *r, int nr, uint64_t present_t,
                      uint32_t seq, uint32_t acc, void (*done)(void))
{
    /* many small or one big: send the whole frame */
    long long area = 0;
    for (int i = 0; i < nr; i++)
        area += (long long)(r[i].right - r[i].left) * (r[i].bottom - r[i].top);
    RECT full = {0, 0, g_w, g_h};
    if (nr > 64 || area * 10 > (long long)g_w * g_h * 6) {
        r = &full;
        nr = 1;
    }
    uint64_t t0 = qpc(), tsc = __rdtsc(), cyc0 = 0, cyc1 = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cyc0);
    size_t need = sizeof(struct fv_frame) + (size_t)nr * sizeof(struct fv_rect);
    for (int i = 0; i < nr; i++)
        need += (size_t)(r[i].right - r[i].left) * (size_t)(r[i].bottom - r[i].top) * (size_t)g_bpp;
    /* the slot to pack into was handed over two frames ago and is sent:
     * the sender confirmed it before the last hand-over */
    if (need > g_slot[g_cur].cap) {
        free(g_slot[g_cur].p);
        g_slot[g_cur].p = malloc(need);
        g_slot[g_cur].cap = g_slot[g_cur].p ? need : 0;
        if (!g_slot[g_cur].p) {
            if (done)
                done();
            return 0;
        }
    }
    g_pay = g_slot[g_cur].p;
    unsigned char *o = g_pay + sizeof(struct fv_frame);
    int kept = 0;
    for (int i = 0; i < nr; i++) {
        int x = r[i].left, y = r[i].top, w = r[i].right - x, h = r[i].bottom - y;
        if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > g_w || y + h > g_h)
            continue;
        struct fv_rect fr = {x, y, w, h};
        memcpy(o, &fr, sizeof fr);
        o += sizeof fr;
        for (int row = 0; row < h; row++) {
            const unsigned char *src = img + (size_t)(y + row) * pitch + (size_t)x * 4;
            o += scr_pack_row(o, src, (size_t)w, g_bpp, rgba);
        }
        kept++;
    }
    QueryThreadCycleTime(GetCurrentThread(), &cyc1);
    st.pack_tsc += __rdtsc() - tsc;
    st.pack_cycles += cyc1 - cyc0;
    if (done)
        done();
    /* the first frame presented after the marked input was replayed */
    uint32_t mark = 0;
    EnterCriticalSection(&g_mark_lock);
    if (g_mark_id && g_mark_id != g_mark_sent && present_t > g_mark_t) {
        mark = g_mark_id;
        g_mark_sent = g_mark_id;
    }
    LeaveCriticalSection(&g_mark_lock);
    struct fv_frame f = {present_t, qpc(), seq, acc, (uint32_t)kept, mark};
    memcpy(g_pay, &f, sizeof f);
    size_t n = (size_t)(o - g_pay);
    st.frames++;
    st.rects += (unsigned)kept;
    st.bytes += n;
    uint64_t t1 = qpc();
    st.presents += acc;
    add_max(&st.pack_us, &st.pack_max, ticks_us(t1 - t0));
    /* wait until the sender has the last one out, then hand this one over */
    while (WaitForSingleObject(g_done, 200) != WAIT_OBJECT_0)
        if (g_dead || !g_sender)
            return 0;
    uint64_t t2 = qpc();
    st.wait_us += ticks_us(t2 - t1);
    if (t2 > present_t)
        add_max(&st.age_us, &st.age_max, ticks_us(t2 - present_t));
    if (g_dead)
        return 0;
    g_slot[g_cur].n = n;
    InterlockedExchange(&g_go_slot, g_cur);
    SetEvent(g_go);
    g_cur ^= 1;
    return 1;
}

/* What the host was last told. A HELLO is sent only for something new (the
 * first of a capture thread, another size, another display): the host
 * counts frames from it and lets a view chosen by hand wait for them. Which
 * way the picture is captured is not worth one. */
static struct {
    int valid, w, h;
    wchar_t name[32];
} g_hello;

static void tell_output(const wchar_t *name, int x, int y, int w, int h, int capture)
{
    g_out_x = x;
    g_out_y = y;
    g_w = w;
    g_h = h;
    if (g_hello.valid && g_hello.w == w && g_hello.h == h && !wcscmp(g_hello.name, name))
        return;
    g_hello.valid = 1;
    g_hello.w = w;
    g_hello.h = h;
    wcsncpy(g_hello.name, name, 31);
    g_hello.name[31] = 0;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    DEVMODEW dm;
    memset(&dm, 0, sizeof dm);
    dm.dmSize = sizeof dm;
    unsigned hz = name[0] && EnumDisplaySettingsW(name, ENUM_CURRENT_SETTINGS, &dm) ? (unsigned)dm.dmDisplayFrequency : 0;
    if (hz > 1000)
        hz = 0; /* the host refuses more */
    struct fv_hello m = {(uint32_t)w, (uint32_t)h, (uint32_t)capture, hz, (uint64_t)f.QuadPart};
    send_msg(FV_HELLO, &m, sizeof m, NULL, 0);
    logf_("hello: %dx%d at (%d,%d), %u Hz, %ls, capture %s\n", w, h, x, y, hz, name,
          capture == 1 ? "desktop duplication" : "GDI");
}

/* ---- GDI fallback ---- */
static struct {
    HDC mem;
    HBITMAP bmp;
    unsigned char *bits, *prev;
    int w, h;
    HANDLE timer;
} gd;

static int g_gdi_lit;   /* a GDI picture was not all black */
static int g_gdi_whole; /* send the whole next picture and the pointer: another capture sent the last ones */
static int g_had_dup;   /* this thread sent a duplication's pictures */

/* the current cursor drawn on black and on white into 32-bit
 * pictures; alpha from the difference (monochrome and XOR cursors too);
 * sent as a colour shape (FV_SHAPE type 2) when it changes */
static void gdi_cursor(void)
{
    static HCURSOR last;
    static int last_vis = -1;
    if (g_gdi_whole) {
        last = NULL;
        last_vis = -1;
    }
    CURSORINFO ci;
    memset(&ci, 0, sizeof ci);
    ci.cbSize = sizeof ci;
    if (!GetCursorInfo(&ci))
        return;
    int vis = (ci.flags & CURSOR_SHOWING) != 0;
    struct fv_pointer pp = {ci.ptScreenPos.x - g_out_x, ci.ptScreenPos.y - g_out_y, (uint32_t)vis};
    static POINT lastpt;
    if (ci.ptScreenPos.x != lastpt.x || ci.ptScreenPos.y != lastpt.y || vis != last_vis) {
        lastpt = ci.ptScreenPos;
        send_msg(FV_POINTER, &pp, sizeof pp, NULL, 0);
    }
    if (ci.hCursor == last && vis == last_vis)
        return;
    last = ci.hCursor;
    last_vis = vis;
    if (!vis || !ci.hCursor)
        return;
    ICONINFO ii;
    if (!GetIconInfo(ci.hCursor, &ii))
        return;
    int w = GetSystemMetrics(SM_CXCURSOR), h = GetSystemMetrics(SM_CYCURSOR);
    if (w <= 0 || w > 128 || h <= 0 || h > 128)
        w = h = 32;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    uint32_t *pb = NULL, *pw = NULL;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bb = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&pb, NULL, 0);
    HBITMAP bw = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&pw, NULL, 0);
    if (dc && bb && bw) {
        memset(pb, 0x00, (size_t)w * h * 4);
        memset(pw, 0xff, (size_t)w * h * 4);
        HGDIOBJ old = SelectObject(dc, bb);
        DrawIconEx(dc, 0, 0, ci.hCursor, w, h, 0, NULL, DI_NORMAL);
        SelectObject(dc, bw);
        DrawIconEx(dc, 0, 0, ci.hCursor, w, h, 0, NULL, DI_NORMAL);
        SelectObject(dc, old);
        GdiFlush();
        static uint32_t argb[128 * 128];
        for (int i = 0; i < w * h; i++) {
            uint32_t b = pb[i] & 0xffffff, wh = pw[i] & 0xffffff;
            int a = 255 - (int)((((wh >> 8) & 0xff) - ((b >> 8) & 0xff)));
            if (a < 0)
                a = 0;
            if (a > 255)
                a = 255;
            /* premultiplied on black: the colour is what was drawn there */
            uint32_t c = b;
            if (a && a < 255) {
                uint32_t r = ((c >> 16) & 0xff) * 255u / (uint32_t)a, g = ((c >> 8) & 0xff) * 255u / (uint32_t)a,
                         bl = (c & 0xff) * 255u / (uint32_t)a;
                c = ((r > 255 ? 255 : r) << 16) | ((g > 255 ? 255 : g) << 8) | (bl > 255 ? 255 : bl);
            }
            argb[i] = ((uint32_t)a << 24) | c;
        }
        struct fv_shape sh = {2, (uint32_t)w, (uint32_t)h, (uint32_t)w * 4, (int32_t)ii.xHotspot, (int32_t)ii.yHotspot};
        send_msg(FV_SHAPE, &sh, sizeof sh, argb, (size_t)w * h * 4);
    }
    if (bb)
        DeleteObject(bb);
    if (bw)
        DeleteObject(bw);
    if (dc)
        DeleteDC(dc);
    if (ii.hbmMask)
        DeleteObject(ii.hbmMask);
    if (ii.hbmColor)
        DeleteObject(ii.hbmColor);
}
static int gdi_round(uint32_t *seq)
{
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    POINT origin = {0, 0};
    GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO *)&mi);
    if (w <= 0 || h <= 0) { /* between two displays */
        Sleep(15);
        return 1;
    }
    if (w != gd.w || h != gd.h || !gd.mem) {
        if (gd.bmp)
            DeleteObject(gd.bmp);
        free(gd.prev);
        if (!gd.mem)
            gd.mem = CreateCompatibleDC(NULL);
        BITMAPINFO bi;
        memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        gd.bmp = CreateDIBSection(gd.mem, &bi, DIB_RGB_COLORS, (void **)&gd.bits, NULL, 0);
        gd.prev = calloc((size_t)w * h, 4);
        if (!gd.bmp || !gd.prev)
            return -1;
        SelectObject(gd.mem, gd.bmp);
        gd.w = w;
        gd.h = h;
        g_gdi_whole = 1;
    }
    tell_output(mi.szDevice, 0, 0, w, h, 2);
    uint64_t t0 = qpc();
    HDC sc = GetDC(NULL);
    BitBlt(gd.mem, 0, 0, w, h, sc, 0, 0, SRCCOPY | CAPTUREBLT);
    ReleaseDC(NULL, sc);
    int lit = 0; /* not all black? (every 997th pixel) */
    for (size_t k = 0; k < (size_t)w * (size_t)h && !lit; k += 997)
        lit = (((const uint32_t *)gd.bits)[k] & 0xffffffu) != 0;
    static ULONGLONG black_t;
    if (lit) {
        g_gdi_lit = 1;
        black_t = 0;
    } else if (g_had_dup) {
        /* just off a duplication and black: GDI cannot see every
         * full-screen program. The last picture stays for up to 3 s. */
        if (!black_t)
            black_t = GetTickCount64();
        if (GetTickCount64() - black_t < 3000) {
            Sleep(15);
            return 1;
        }
    }
    gdi_cursor(); /* the pointer as a shape for the host's cursor, not in the picture */
    GdiFlush();
    /* changed 64x64 tiles, merged along each tile row */
    static RECT r[4096];
    int nr = 0;
    if (g_gdi_whole) {
        RECT q = {0, 0, w, h};
        r[nr++] = q;
    }
    for (int ty = 0; ty < h && !g_gdi_whole && nr < 4096; ty += 64) {
        int th = h - ty < 64 ? h - ty : 64, run = -1;
        for (int tx = 0; tx < w + 64; tx += 64) { /* the last round closes a run */
            int changed = 0;
            if (tx < w) {
                int tw = w - tx < 64 ? w - tx : 64;
                for (int y = ty; y < ty + th && !changed; y++) {
                    size_t off = ((size_t)y * w + tx) * 4;
                    changed = memcmp(gd.bits + off, gd.prev + off, (size_t)tw * 4) != 0;
                }
            }
            if (changed && run < 0)
                run = tx;
            if (!changed && run >= 0 && nr < 4096) {
                RECT q = {run, ty, tx > w ? w : tx, ty + th};
                r[nr++] = q;
                run = -1;
            }
        }
    }
    int ok = 1;
    if (nr) {
        memcpy(gd.prev, gd.bits, (size_t)w * h * 4);
        add_max(&st.copy_us, &st.copy_max, ticks_us(qpc() - t0));
        ok = send_frame(gd.bits, (size_t)w * 4, 0, r, nr, t0, (*seq)++, 1, NULL);
    }
    g_gdi_whole = 0;
    /* a moving picture: a round every 20 ms, with a rest of 4 ms at least
     * (reading the screen back takes the GPU's time too) */
    uint64_t took = (qpc() - t0) * 1000000u / qpc_freq();
    scr_nap(&gd.timer, !nr ? 15000 : took < 16000 ? (unsigned)(20000 - took) : 4000);
    return ok ? 1 : -1;
}

/* relative mouse wanted? The foreground program clipped the
 * pointer, or hid it while covering the whole output (typing hides the
 * pointer in ordinary windows too: not that). Stable for 300 ms. */
static uint32_t g_ptr_sent = 0xffffffffu;
static int input_is_winlogon(void);
static void ptrmode_tick(void)
{
    static ULONGLONG next, since;
    static uint32_t seen;
    ULONGLONG now = GetTickCount64();
    if (now < next)
        return;
    next = now + 100;
    uint32_t why = 0;
    RECT clip, wr, out = {g_out_x, g_out_y, g_out_x + g_w, g_out_y + g_h};
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (GetClipCursor(&clip) && (clip.right - clip.left < vw || clip.bottom - clip.top < vh))
        why |= 2;
    CURSORINFO ci;
    memset(&ci, 0, sizeof ci);
    ci.cbSize = sizeof ci;
    HWND fg = GetForegroundWindow();
    /* a pointer Windows suppresses (no mouse input from a real device
     * yet: injected moves do not count) is not a game hiding it,
     * and on Winlogon (logon, lock, UAC) nothing captures the mouse */
    if (GetCursorInfo(&ci) && !(ci.flags & CURSOR_SHOWING) && !(ci.flags & 0x2 /* CURSOR_SUPPRESSED */) &&
        input_is_winlogon() != 1 && fg && GetWindowRect(fg, &wr) &&
        wr.left <= out.left && wr.top <= out.top && wr.right >= out.right && wr.bottom >= out.bottom)
        why |= 1;
    if (why != seen) {
        seen = why;
        since = now;
    }
    uint32_t rel = why ? 1u : 0u;
    if (now - since >= 300 && (rel != (g_ptr_sent & 1) || g_ptr_sent == 0xffffffffu)) {
        struct fv_ptrmode m = {rel, why};
        if (send_msg(FV_PTRMODE, &m, sizeof m, NULL, 0)) {
            g_ptr_sent = rel;
            logf_("pointer mode: %s (%s%s)\n", rel ? "relative" : "absolute", (why & 1) ? "hidden, full screen " : "",
                  (why & 2) ? "clipped" : "");
        }
    }
}

/* capture state to the host: up = producing from the input desktop */
static int g_cap_sent = -1;
static void send_capture(int up)
{
    if (up == g_cap_sent)
        return;
    struct fv_capture c;
    memset(&c, 0, sizeof c);
    c.up = up ? 1u : 0u;
    DWORD sid = 0, n;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    c.session = sid;
    wchar_t dn[32] = L"?";
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, dn, sizeof dn - 2, &n);
    for (int i = 0; i < 31 && dn[i]; i++)
        c.desktop[i] = (char)(dn[i] < 128 ? dn[i] : '?');
    if (send_msg(FV_CAPTURE, &c, sizeof c, NULL, 0)) {
        g_cap_sent = up;
        logf_("capture %s (session %lu, %ls desktop)\n", up ? "up" : "down", (unsigned long)sid, dn);
    }
}

/* The line for a second. "game": how often anything on the screen was
 * presented (Windows' AccumulatedFrames; not known with GDI). "replaced":
 * pictures a newer one took the place of before they were sent. "cpu": how
 * much of the packing's time the thread was running - low means that it
 * waited for a processor. "faults": the process's page faults. */
static int g_how; /* the duplication's call: 1 DuplicateOutput1 */
static void stats_tick(uint64_t *last, int dup)
{
    static DWORD faults;
    static int still;
    uint64_t now = qpc(), us = ticks_us(now - *last);
    if (us < 1000000)
        return;
    *last = now;
    if (g_state && !g_dead)
        g_state->last_stream_ms = (LONGLONG)GetTickCount64();
    EnterCriticalSection(&g_st_lock);
    uint64_t send_us = g_send_us, sends = g_sends, gap = scr_gap_take(&g_gap, GetTickCount64());
    g_send_us = g_sends = 0;
    LeaveCriticalSection(&g_st_lock);
    unsigned dropped = dup_dropped();
    PROCESS_MEMORY_COUNTERS mc;
    memset(&mc, 0, sizeof mc);
    mc.cb = sizeof mc;
    K32GetProcessMemoryInfo(GetCurrentProcess(), &mc, sizeof mc);
    DWORD nf = mc.PageFaultCount - faults;
    faults = mc.PageFaultCount;
    char line[320];
    if (!st.frames) {
        if (still++)
            return;
        snprintf(line, sizeof line, "%s: no change on the screen", dup ? "duplication" : "gdi");
    } else {
        still = 0;
        double s = (double)us / 1e6, n = 1000.0 * st.frames;
        char game[64] = "?/s";
        if (dup)
            snprintf(game, sizeof game, "%.0f/s (longest gap %.0f ms)", (double)st.presents / s,
                     (double)st.game_gap / 1000.0);
        snprintf(line, sizeof line,
                 "%s: %.1f/s, longest gap %llu ms, game %s, %u replaced, %.0f MB/s, %.1f rects; ms (max): copy %.1f (%.0f), "
                 "pack %.2f (%.1f; cpu %.0f%%), socket %.2f, send %.2f, age %.1f (%.0f); %lu faults",
                 !dup ? "gdi" : g_how ? "duplication1" : "duplication", st.frames / s, (unsigned long long)gap, game,
                 dropped, (double)st.bytes / 1048576.0 / s, (double)st.rects / st.frames, (double)st.copy_us / n,
                 (double)st.copy_max / 1000.0, (double)st.pack_us / n, (double)st.pack_max / 1000.0,
                 st.pack_tsc ? 100.0 * (double)st.pack_cycles / (double)st.pack_tsc : 0.0, (double)st.wait_us / n,
                 sends ? (double)send_us / 1000.0 / (double)sends : 0.0, (double)st.age_us / n,
                 (double)st.age_max / 1000.0, (unsigned long)nf);
    }
    logf_("%s\n", line);
    send_msg(FV_STATS, line, strlen(line), NULL, 0);
    static const struct screen_stats zero;
    st = zero;
}

/* ---- the service ---- */
#define SVC_NAME L"VSlopScreen"
static wchar_t g_dir[MAX_PATH];  /* this exe's folder, with the backslash */
static wchar_t g_self[MAX_PATH]; /* this exe */
static SERVICE_STATUS_HANDLE g_ssh;
static SERVICE_STATUS g_ss;
static HANDLE g_stop_ev;
static volatile LONG g_logon_sid = -1; /* a user logged on in this session */

static void svc_status(DWORD state, DWORD wait_ms)
{
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = state;
    g_ss.dwControlsAccepted =
        state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    g_ss.dwWaitHint = wait_ms;
    g_ss.dwCheckPoint++;
    SetServiceStatus(g_ssh, &g_ss);
}

static const char *wts_name(DWORD t);
static volatile LONG g_events;
static DWORD WINAPI svc_handler(DWORD ctl, DWORD type, void *data, void *ctx)
{
    (void)ctx;
    switch (ctl) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_PRESHUTDOWN:
    case SERVICE_CONTROL_SHUTDOWN:
        logf_("service: %s\n", ctl == SERVICE_CONTROL_STOP ? "stop" : "shutdown");
        svc_status(SERVICE_STOP_PENDING, 15000);
        SetEvent(g_stop_ev);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE: {
        DWORD sid = data ? ((WTSSESSION_NOTIFICATION *)data)->dwSessionId : 0xffffffffu;
        logf_("service: session %lu: %s\n", (unsigned long)sid, wts_name(type));
        if (type == WTS_SESSION_LOGON && data)
            InterlockedExchange(&g_logon_sid, (LONG)sid);
        InterlockedExchange(&g_events, 1);
        return NO_ERROR;
    }
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

/* vslop-vdd.exe ARGS in session 0, output into the service log */
static DWORD run_vdd(const wchar_t *args, DWORD wait_ms)
{
    wchar_t cmd[MAX_PATH * 2];
    _snwprintf(cmd, MAX_PATH * 2 - 1, L"\"%lsvslop-vdd.exe\" %ls", g_dir, args);
    cmd[MAX_PATH * 2 - 1] = 0;
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    HANDLE out = INVALID_HANDLE_VALUE;
    if (g_log) {
        fflush(g_log);
        out = (HANDLE)_get_osfhandle(_fileno(g_log));
        SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
    }
    PROCESS_INFORMATION pi;
    DWORD code = 0xffffffffu;
    if (CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, wait_ms);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    logf_("service: vslop-vdd %ls: exit code %lu\n", args, (unsigned long)code);
    return code;
}

/* vslop-vdd.exe ARGS in console session SID with the SYSTEM token (the
 * display settings are per session), output into the service log; in
 * session 0 when that fails */
static HANDLE launch_in_session(DWORD sid, const wchar_t *cmdline, int user);
static int g_launch_to_log;
static const wchar_t *g_launch_desk;
static DWORD vdd_in_session(DWORD sid, const wchar_t *args, DWORD wait_ms)
{
    ULONGLONG t0 = GetTickCount64();
    wchar_t cmd[MAX_PATH * 2];
    _snwprintf(cmd, MAX_PATH * 2 - 1, L"\"%lsvslop-vdd.exe\" %ls", g_dir, args);
    cmd[MAX_PATH * 2 - 1] = 0;
    HANDLE h = NULL;
    if (sid != 0xffffffffu && sid != 0) {
        /* on the desktop that has the input (Windows refuses display
         * changes from another desktop: SetDisplayConfig error 5) */
        g_launch_desk = g_state && g_state->in_desk == 1 ? L"winsta0\\winlogon" : L"winsta0\\default";
        g_launch_to_log = 1;
        h = launch_in_session(sid, cmd, 0);
        g_launch_to_log = 0;
        g_launch_desk = L"winsta0\\default";
    }
    if (!h)
        return run_vdd(args, wait_ms);
    DWORD code = 0xffffffffu;
    WaitForSingleObject(h, wait_ms);
    GetExitCodeProcess(h, &code);
    CloseHandle(h);
    logf_("service: vslop-vdd %ls in session %lu: exit code %lu (%llu ms)\n", args, (unsigned long)sid,
          (unsigned long)code, GetTickCount64() - t0);
    return code;
}

/* CMD in console session SID on winsta0\default, with this service's
 * SYSTEM token moved to that session (the agent follows the input desktop
 * from there), or with the session's user token (user = 1) */
static const wchar_t *g_launch_desk = L"winsta0\\default";
static HANDLE launch_in_session(DWORD sid, const wchar_t *cmdline, int user)
{
    HANDLE tok = NULL, prim = NULL;
    if (user) {
        if (!WTSQueryUserToken(sid, &prim)) {
            logf_("service: no user token in session %lu (%lu)\n", (unsigned long)sid, (unsigned long)GetLastError());
            return NULL;
        }
    } else {
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &tok))
            return NULL;
        BOOL ok = DuplicateTokenEx(tok, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &prim);
        CloseHandle(tok);
        if (!ok || !SetTokenInformation(prim, TokenSessionId, &sid, sizeof sid)) {
            logf_("service: token for session %lu: error %lu\n", (unsigned long)sid, (unsigned long)GetLastError());
            if (prim)
                CloseHandle(prim);
            return NULL;
        }
    }
    wchar_t cmd[MAX_PATH * 3];
    wcsncpy(cmd, cmdline, MAX_PATH * 3 - 1);
    cmd[MAX_PATH * 3 - 1] = 0;
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.lpDesktop = (LPWSTR)g_launch_desk;
    BOOL inherit = FALSE;
    if (g_launch_to_log && g_log) { /* its output into the service log */
        fflush(g_log);
        HANDLE out = (HANDLE)_get_osfhandle(_fileno(g_log));
        SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        inherit = TRUE;
    }
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessAsUserW(prim, NULL, cmd, NULL, NULL, inherit, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi);
    DWORD e = ok ? 0 : GetLastError();
    CloseHandle(prim);
    if (!ok) {
        logf_("service: starting in session %lu: error %lu\n", (unsigned long)sid, (unsigned long)e);
        return NULL;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}


/* The logs to the host, without waiting: only where the research test
 * helper hvshot.exe (tools/gpup-hcs/win/hvshot.c) was put next to this
 * program; the guest tools have none, and the logs stay here. */
static void send_logs(void)
{
    if (g_log)
        fflush(g_log);
    wchar_t hv[MAX_PATH + 32];
    _snwprintf(hv, MAX_PATH + 31, L"%lshvshot.exe", g_dir);
    hv[MAX_PATH + 31] = 0;
    if (GetFileAttributesW(hv) == INVALID_FILE_ATTRIBUTES)
        return;
    const wchar_t *files[4] = {L"vslop-service.log", L"vslop-screen.log", L"vslop-display-calls.log", L"vslop-sound.log"};
    for (int i = 0; i < 4; i++) {
        wchar_t cmd[MAX_PATH * 3];
        _snwprintf(cmd, MAX_PATH * 3 - 1, L"\"%ls\" text \"%ls%ls\"", hv, g_dir, files[i]);
        cmd[MAX_PATH * 3 - 1] = 0;
        STARTUPINFOW si;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        PROCESS_INFORMATION pi;
        if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 3000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
}

static const char *wts_name(DWORD t)
{
    switch (t) {
    case WTS_CONSOLE_CONNECT: return "console connect";
    case WTS_CONSOLE_DISCONNECT: return "console disconnect";
    case WTS_REMOTE_CONNECT: return "remote connect";
    case WTS_REMOTE_DISCONNECT: return "remote disconnect";
    case WTS_SESSION_LOGON: return "logon";
    case WTS_SESSION_LOGOFF: return "logoff";
    case WTS_SESSION_LOCK: return "lock";
    case WTS_SESSION_UNLOCK: return "unlock";
    default: return "other";
    }
}


static LONG WINAPI svc_crash(EXCEPTION_POINTERS *ep)
{
    logf_("service: CRASH 0x%08lx at %p\n", (unsigned long)ep->ExceptionRecord->ExceptionCode,
          ep->ExceptionRecord->ExceptionAddress);
    if (g_log)
        fflush(g_log);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- what the host staged, applied at service start ----
 * %ProgramData%\VirtualSlop\staged (docs/HCS_ENGINE.md "The staged
 * folder"), filled by the host over the guest channel while the VM runs
 * and applied here at the next service start, before the virtual monitor
 * goes on (never during a live session: replacing the capture's programs
 * then freezes the picture):
 *   screen\vslop-screen.exe, screen\vslop-vdd.exe
 *       this service's programs: vslop-vdd.exe is replaced; this running
 *       exe is renamed to .old, the new one copied in, and the new exe
 *       ("-restart-service") starts the service again once this one stopped
 *   HostDriverStore\FileRepository\<package>\...
 *       the host's display driver package (GPU partition) ->
 *       %SystemRoot%\System32\HostDriverStore\FileRepository\<package>
 *   System32\<file>, SysWOW64\<file>
 *       the files that package puts straight into the host's System32 and
 *       SysWOW64 (NVIDIA: nvapi64.dll and the like) -> the guest's
 * Files land in System32 and run as SYSTEM, so the folder is trusted only
 * as far as it is checked here: it is made, or its DACL put back, as
 * SYSTEM and Administrators only (protected) at every start; a file is
 * taken only when SYSTEM or the Administrators group owns it; links and
 * other reparse points, names outside [A-Za-z0-9 ._+()-], more than
 * STAGE_MAX_FILES files and more than STAGE_MAX_DEPTH folder levels are
 * refused. Every item is deleted once applied or refused. A file in use
 * is replaced at the next restart (MoveFileEx DELAY_UNTIL_REBOOT). */
#define STAGE_MAX_FILES 8192
#define STAGE_MAX_DEPTH 8
#define STAGE_PATH 1024 /* wide characters; longer paths are refused */
#define STAGE_SDDL L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)"

static int same_file(const wchar_t *a, const wchar_t *b)
{
    FILE *fa = _wfopen(a, L"rb"), *fb = _wfopen(b, L"rb");
    int same = fa && fb;
    while (same) {
        static char x[65536], y[65536]; /* the service thread only */
        size_t na = fread(x, 1, sizeof x, fa), nb = fread(y, 1, sizeof y, fb);
        if (na != nb || memcmp(x, y, na))
            same = 0;
        if (!na)
            break;
    }
    if (fa)
        fclose(fa);
    if (fb)
        fclose(fb);
    return same;
}

static int stage_name_ok(const wchar_t *n)
{
    size_t l = wcslen(n);
    if (!l || l > 120 || !wcscmp(n, L".") || !wcscmp(n, L"..") || n[l - 1] == L'.' || n[l - 1] == L' ')
        return 0;
    for (const wchar_t *c = n; *c; c++)
        if (!((*c >= L'a' && *c <= L'z') || (*c >= L'A' && *c <= L'Z') || (*c >= L'0' && *c <= L'9') ||
              wcschr(L" ._+()-", *c)))
            return 0;
    return 1;
}

/* SYSTEM or the Administrators group owns it */
static int stage_owner_ok(const wchar_t *path)
{
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) !=
        ERROR_SUCCESS)
        return 0;
    int ok = owner && (IsWellKnownSid(owner, WinLocalSystemSid) || IsWellKnownSid(owner, WinBuiltinAdministratorsSid));
    LocalFree(sd);
    return ok;
}

static int stage_join(wchar_t *out, const wchar_t *a, const wchar_t *b)
{
    int n = _snwprintf(out, STAGE_PATH, L"%ls\\%ls", a, b);
    return n > 0 && n < STAGE_PATH;
}

/* the staged folder, made or its DACL put back; 0 when that fails */
static int stage_dir(wchar_t *out)
{
    wchar_t pd[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsW(L"%ProgramData%", pd, MAX_PATH);
    if (!n || n > MAX_PATH || pd[0] == L'%')
        return 0;
    wchar_t vs[STAGE_PATH];
    if (!stage_join(vs, pd, L"VirtualSlop") || !stage_join(out, vs, L"staged"))
        return 0;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(STAGE_SDDL, SDDL_REVISION_1, &sd, NULL))
        return 0;
    SECURITY_ATTRIBUTES sa = {sizeof sa, sd, FALSE};
    CreateDirectoryW(vs, &sa);
    CreateDirectoryW(out, &sa);
    BOOL present = FALSE, dflt = FALSE;
    PACL dacl = NULL;
    int ok = GetSecurityDescriptorDacl(sd, &present, &dacl, &dflt) && present;
    DWORD a = GetFileAttributesW(out);
    ok = ok && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
    /* SYSTEM as the owner, the protected DACL: whatever another account
     * put there before cannot pass stage_owner_ok() */
    PSID sys = NULL;
    SID_IDENTIFIER_AUTHORITY nt = {SECURITY_NT_AUTHORITY};
    if (ok && AllocateAndInitializeSid(&nt, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0, &sys)) {
        ok = SetNamedSecurityInfoW(out, SE_FILE_OBJECT,
                                   OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                                       PROTECTED_DACL_SECURITY_INFORMATION,
                                   sys, NULL, dacl, NULL) == ERROR_SUCCESS;
        FreeSid(sys);
    } else {
        ok = 0;
    }
    LocalFree(sd);
    return ok;
}

/* deletes PATH and everything under it; links are deleted, not followed */
static void stage_remove(const wchar_t *path, int depth)
{
    DWORD a = GetFileAttributesW(path);
    if (a == INVALID_FILE_ATTRIBUTES)
        return;
    SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL | (a & FILE_ATTRIBUTE_DIRECTORY));
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        DeleteFileW(path);
        return;
    }
    if (!(a & FILE_ATTRIBUTE_REPARSE_POINT) && depth < STAGE_MAX_DEPTH + 2) {
        wchar_t pat[STAGE_PATH], sub[STAGE_PATH];
        WIN32_FIND_DATAW fd;
        if (stage_join(pat, path, L"*")) {
            HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
            if (f != INVALID_HANDLE_VALUE) {
                do {
                    if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..") && stage_join(sub, path, fd.cFileName))
                        stage_remove(sub, depth + 1);
                } while (FindNextFileW(f, &fd));
                FindClose(f);
            }
        }
    }
    RemoveDirectoryW(path);
}

/* one checked file to DST; in use: at the next restart */
static int stage_copy_file(const wchar_t *src, const wchar_t *dst)
{
    if (!stage_owner_ok(src)) {
        logf_("service: staged: %ls refused (not owned by SYSTEM or Administrators)\n", src);
        return 0;
    }
    if (CopyFileW(src, dst, FALSE))
        return 1;
    DWORD e = GetLastError();
    wchar_t tmp[STAGE_PATH];
    if ((e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED || e == ERROR_USER_MAPPED_FILE) &&
        _snwprintf(tmp, STAGE_PATH, L"%ls.vslop-new", dst) > 0 && wcslen(tmp) < STAGE_PATH - 1 &&
        CopyFileW(src, tmp, FALSE) &&
        MoveFileExW(tmp, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_DELAY_UNTIL_REBOOT)) {
        logf_("service: staged: %ls is in use: replaced at the next restart\n", dst);
        return 1;
    }
    logf_("service: staged: %ls -> %ls failed (%lu)\n", src, dst, (unsigned long)e);
    return 0;
}

/* SRC's files (and with tree, its folders) into DST; *count bounds them */
static int stage_copy_dir(const wchar_t *src, const wchar_t *dst, int tree, int depth, int *count)
{
    wchar_t pat[STAGE_PATH], s[STAGE_PATH], d[STAGE_PATH];
    WIN32_FIND_DATAW fd;
    int done = 0;
    if (depth > STAGE_MAX_DEPTH || !stage_join(pat, src, L"*"))
        return 0;
    if (!CreateDirectoryW(dst, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        logf_("service: staged: cannot make %ls (%lu)\n", dst, (unsigned long)GetLastError());
        return 0;
    }
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (f == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
            continue;
        if (++*count > STAGE_MAX_FILES) {
            logf_("service: staged: more than %d items: the rest refused\n", STAGE_MAX_FILES);
            break;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !stage_name_ok(fd.cFileName) ||
            !stage_join(s, src, fd.cFileName) || !stage_join(d, dst, fd.cFileName)) {
            logf_("service: staged: %ls\\%ls refused (a link, an odd name or too long a path)\n", src, fd.cFileName);
            continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (tree)
                done += stage_copy_dir(s, d, 1, depth + 1, count);
            else
                logf_("service: staged: %ls refused (only files belong here)\n", s);
        } else {
            done += stage_copy_file(s, d);
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return done;
}

/* 1: this exe was replaced (the caller stops, the new one restarts it) */
static int staged_apply(void)
{
    wchar_t top[STAGE_PATH], p[STAGE_PATH], sysroot[MAX_PATH], dst[STAGE_PATH];
    if (!stage_dir(top)) {
        logf_("service: staged: the folder could not be made or secured (%lu): nothing applied\n",
              (unsigned long)GetLastError());
        return 0;
    }
    UINT sl = GetSystemWindowsDirectoryW(sysroot, MAX_PATH);
    if (!sl || sl >= MAX_PATH)
        return 0;
    int count = 0, self = 0;
    /* the display driver package(s) and their System32/SysWOW64 files */
    if (stage_join(p, top, L"HostDriverStore\\FileRepository") && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) {
        wchar_t hds[STAGE_PATH];
        if (_snwprintf(hds, STAGE_PATH, L"%ls\\System32\\HostDriverStore", sysroot) > 0 &&
            (CreateDirectoryW(hds, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) &&
            stage_join(dst, hds, L"FileRepository")) {
            int n = stage_copy_dir(p, dst, 1, 0, &count);
            logf_("service: staged: %d driver package file(s) applied to %ls (the guest needs a restart "
                  "for a new driver)\n", n, dst);
        }
    }
    const wchar_t *flat[2] = {L"System32", L"SysWOW64"};
    for (int i = 0; i < 2; i++)
        if (stage_join(p, top, flat[i]) && GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES &&
            stage_join(dst, sysroot, flat[i])) {
            int n = stage_copy_dir(p, dst, 0, 0, &count);
            logf_("service: staged: %d file(s) applied to %ls\n", n, dst);
        }
    /* this service's own programs */
    const wchar_t *names[2] = {L"vslop-vdd.exe", L"vslop-screen.exe"};
    for (int i = 0; i < 2; i++) {
        wchar_t cur[MAX_PATH + 32], src[STAGE_PATH], sub[STAGE_PATH];
        _snwprintf(cur, MAX_PATH + 31, L"%ls%ls", g_dir, names[i]);
        cur[MAX_PATH + 31] = 0;
        if (!stage_join(sub, top, L"screen") || !stage_join(src, sub, names[i]))
            continue;
        DWORD a = GetFileAttributesW(src);
        if (a == INVALID_FILE_ATTRIBUTES || (a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
            !stage_owner_ok(src)) {
            if (a != INVALID_FILE_ATTRIBUTES)
                logf_("service: staged: %ls refused (a folder, a link, or not owned by SYSTEM or Administrators)\n",
                      src);
            continue;
        }
        if (same_file(src, cur))
            continue;
        BOOL ok;
        if (i == 1) { /* this running exe: renamed out of the way first */
            wchar_t old[MAX_PATH + 40];
            _snwprintf(old, MAX_PATH + 39, L"%ls.old", cur);
            old[MAX_PATH + 39] = 0;
            ok = MoveFileExW(cur, old, MOVEFILE_REPLACE_EXISTING) && CopyFileW(src, cur, FALSE);
            if (!ok)
                MoveFileExW(old, cur, 0);
            self = ok;
        } else {
            ok = CopyFileW(src, cur, FALSE);
        }
        logf_("service: staged: %ls: %s (%lu)\n", names[i], ok ? "replaced" : "FAILED",
              ok ? 0ul : (unsigned long)GetLastError());
    }
    /* everything staged is used up: applied or refused */
    const wchar_t *items[4] = {L"HostDriverStore", L"System32", L"SysWOW64", L"screen"};
    for (int i = 0; i < 4; i++)
        if (stage_join(p, top, items[i]))
            stage_remove(p, 0);
    return self;
}

/* Hyper-V's synthetic video as a present device on the VM bus (its class
 * GUID, the same in every language): there as soon as the bus is, before
 * a service that starts early sees a display with its name */
static int hv_video_present(void)
{
    static wchar_t ids[32768];
    if (CM_Get_Device_ID_ListW(L"VMBUS", ids, sizeof ids / sizeof ids[0],
                               CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT) != CR_SUCCESS)
        return 0;
    static const wchar_t want[] = L"VMBUS\\{da0a7802-e377-4aac-8e77-0558eb1073f8}";
    for (const wchar_t *p = ids; *p; p += wcslen(p) + 1)
        if (!_wcsnicmp(p, want, sizeof want / sizeof want[0] - 1))
            return 1;
    return 0;
}

/* an HCS VM: Hyper-V's synthetic video is there (attached or not) */
static int in_hcs_vm(void)
{
    if (hv_video_present())
        return 1;
    DISPLAY_DEVICEW dv;
    for (DWORD i = 0; i < 16; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        if (wcsstr(dv.DeviceString, L"Hyper-V Video"))
            return 1;
    }
    return 0;
}

/* -restart-service: (the new exe) start the service once the old one stopped */
static int svc_restart(void)
{
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE sv = m ? OpenServiceW(m, SVC_NAME, SERVICE_QUERY_STATUS | SERVICE_START) : NULL;
    if (!sv)
        return 1;
    SERVICE_STATUS ss;
    for (int i = 0; i < 120 && QueryServiceStatus(sv, &ss) && ss.dwCurrentState != SERVICE_STOPPED; i++)
        Sleep(250);
    BOOL ok = StartServiceW(sv, 0, NULL);
    CloseServiceHandle(sv);
    CloseServiceHandle(m);
    return ok ? 0 : 1;
}

/* Ctrl+Alt+Del from the service (sas.dll SendSAS; a LocalSystem
 * service may, with SoftwareSASGeneration allowing services) */
static void send_sas(void)
{
    HKEY k;
    if (!RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", 0,
                         NULL, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &k, NULL)) {
        DWORD v = 0, n = sizeof v, t = 0;
        if (RegQueryValueExW(k, L"SoftwareSASGeneration", NULL, &t, (BYTE *)&v, &n) || !(v & 1)) {
            v |= 1;
            RegSetValueExW(k, L"SoftwareSASGeneration", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
            logf_("service: SoftwareSASGeneration set to %lu (services may send Ctrl+Alt+Del)\n", (unsigned long)v);
        }
        RegCloseKey(k);
    }
    HMODULE m = LoadLibraryExW(L"sas.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    void (WINAPI *fn)(BOOL) = m ? (void (WINAPI *)(BOOL))(void *)GetProcAddress(m, "SendSAS") : NULL;
    if (fn)
        fn(FALSE);
    logf_("service: Ctrl+Alt+Del: %s\n", fn ? "SendSAS called" : "sas.dll SendSAS not found");
}

/* The sound process (-sound, screen_sound.c): one in the console session,
 * started again when it ended, later each time if it does not last. */
static HANDLE g_sound;
static void sound_keep(DWORD sid)
{
    static DWORD in_sid;
    static ULONGLONG started, next;
    static int quick;
    ULONGLONG now = GetTickCount64();
    if (g_sound && (sid != in_sid || WaitForSingleObject(g_sound, 0) == WAIT_OBJECT_0)) {
        DWORD code = 0;
        GetExitCodeProcess(g_sound, &code);
        if (code == STILL_ACTIVE)
            TerminateProcess(g_sound, 0);
        CloseHandle(g_sound);
        g_sound = NULL;
        quick = sid == in_sid && now - started < 30000 ? quick + 1 : 0;
        next = now + (quick > 5 ? 60000u : 1000u * (unsigned)quick);
        logf_("service: sound process in session %lu ended after %llu ms (0x%08lx)\n", (unsigned long)in_sid, now - started,
              (unsigned long)code);
    }
    if (g_sound || now < next)
        return;
    wchar_t cmd[MAX_PATH * 3];
    _snwprintf(cmd, MAX_PATH * 3 - 1, L"\"%ls\" -sound -log \"%lsvslop-sound.log\"", g_self, g_dir);
    cmd[MAX_PATH * 3 - 1] = 0;
    g_sound = launch_in_session(sid, cmd, 0);
    in_sid = sid;
    started = now;
    next = now + 5000;
}

static void WINAPI svc_main(DWORD argc, wchar_t **argv)
{
    (void)argc;
    (void)argv;
    SetUnhandledExceptionFilter(svc_crash);
    g_ssh = RegisterServiceCtrlHandlerExW(SVC_NAME, svc_handler, NULL);
    if (!g_ssh)
        return;
    g_stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    svc_status(SERVICE_START_PENDING, 30000);
    /* the shared state (SYSTEM and administrators only: the default) */
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(struct vs_state), STATE_NAME);
    g_state = map ? MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(struct vs_state)) : NULL;
    if (g_state)
        memset((void *)g_state, 0, sizeof *g_state);
    else
        logf_("service: shared state: error %lu\n", (unsigned long)GetLastError());
    if (g_state) {
        g_state->want_desk = -1;
        g_state->in_desk = -1;
    }
    if (!in_hcs_vm()) {
        /* vslop's own engine (or any machine without Hyper-V Video): no
         * fast view; the virtual monitor's device stays off */
        logf_("service: not an HCS VM (no Hyper-V Video): idle\n");
        run_vdd(L"disable", 20000);
        run_vdd(L"sound-disable", 20000); /* a speaker nobody hears must not be the default output there */
        svc_status(SERVICE_RUNNING, 0);
        /* looked at again: the service can start before the device does
         * (every second for 2 minutes, then every 30 s) */
        int n = 0, found = 0;
        while (!found && WaitForSingleObject(g_stop_ev, n < 120 ? 1000 : 30000) == WAIT_TIMEOUT) {
            n++;
            found = in_hcs_vm();
        }
        if (!found) {
            logf_("service: stopped\n");
            svc_status(SERVICE_STOPPED, 0);
            return;
        }
        logf_("service: Hyper-V Video came after the service started (look %d): going on\n", n);
    }
    int wl_bad = 0; /* the capture failed on Winlogon with the virtual monitor */
    {   /* no cursor suppression (it hides the pointer until a real mouse
         * moves; the guest only gets injected moves) */
        HKEY k;
        if (!RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", 0,
                             NULL, 0, KEY_SET_VALUE, NULL, &k, NULL)) {
            DWORD v = 0;
            RegSetValueExW(k, L"EnableCursorSuppression", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
            RegCloseKey(k);
        }
    }
    if (staged_apply()) {
        wchar_t cmd[MAX_PATH * 2];
        _snwprintf(cmd, MAX_PATH * 2 - 1, L"\"%ls\" -restart-service", g_self);
        cmd[MAX_PATH * 2 - 1] = 0;
        STARTUPINFOW si = {.cb = sizeof si};
        PROCESS_INFORMATION pi;
        if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, NULL, g_dir, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            logf_("service: updated: stopping, the new exe starts the service again\n");
            send_logs();
            svc_status(SERVICE_STOPPED, 0);
            return;
        }
        logf_("service: could not start the restart helper (%lu): going on with the old exe\n",
              (unsigned long)GetLastError());
    }
    /* the virtual monitor on at once, the only display, and kept */
    svc_status(SERVICE_RUNNING, 0);
    int vdd_on = 0, said_hand = 0;
    ULONGLONG vdd_since = 0, next_on = 0;
    send_logs();
    HANDLE agent = NULL;
    DWORD agent_sid = 0xffffffffu;
    ULONGLONG agent_started = 0;
    ULONGLONG next_launch = 0;
    int use_winlogon = 0;
    while (WaitForSingleObject(g_stop_ev, 250) == WAIT_TIMEOUT) {
        int changed = InterlockedExchange(&g_events, 0) != 0;
        DWORD sid = WTSGetActiveConsoleSessionId();
        if (sid == 0xffffffffu)
            continue;
        sound_keep(sid);
        /* the capture process: one, in the console session */
        if (agent && (sid != agent_sid || WaitForSingleObject(agent, 0) == WAIT_OBJECT_0)) {
            DWORD code = 0;
            GetExitCodeProcess(agent, &code);
            if (code == STILL_ACTIVE)
                TerminateProcess(agent, 0);
            ULONGLONG lived = GetTickCount64() - agent_started;
            logf_("service: capture process in session %lu ended after %llu ms (%s0x%08lx)\n", (unsigned long)agent_sid,
                  lived,
                  code == 3   ? "input desktop changed, "
                  : code == 4 ? "started on the wrong desktop, "
                  : code == 5 ? "no frame, duplication lost, "
                  : code == 0xC0000142u ? "DLL init failed, "
                                        : "",
                  (unsigned long)code);
            LONG wd = g_state ? g_state->want_desk : -1;
            if ((code == 3 || code == 4 || code == 5) && wd >= 0) {
                /* the agent named the input desktop: start it there */
                use_winlogon = wd ? 1 : 0;
                g_state->want_desk = -1;
                next_launch = GetTickCount64() + (code == 5 ? 500 : 0);
            } else if (code == 0x40010004u) {
                /* ended by the system (logoff ends the session's
                 * processes): not again at once into the same session */
                next_launch = GetTickCount64() + 1500;
            } else if (code == 0xC0000142u) {
                /* started where it could not initialise (a new session's
                 * logon screen): the other desktop next, a little later */
                use_winlogon ^= 1;
                next_launch = GetTickCount64() + 700;
            }
            CloseHandle(agent);
            agent = NULL;
            changed = 1;
        }
        if (!agent && GetTickCount64() >= next_launch) {
            wchar_t cmd[MAX_PATH * 3];
            _snwprintf(cmd, MAX_PATH * 3 - 1, L"\"%ls\" -agent -log \"%lsvslop-screen.log\"", g_self, g_dir);
            cmd[MAX_PATH * 3 - 1] = 0;
            g_launch_desk = use_winlogon ? L"winsta0\\winlogon" : L"winsta0\\default";
            agent = launch_in_session(sid, cmd, 0);
            g_launch_desk = L"winsta0\\default";
            agent_sid = sid;
            agent_started = GetTickCount64();
            next_launch = agent_started + 300;
            if (agent)
                logf_("service: capture process started in session %lu on %ls\n", (unsigned long)sid,
                      use_winlogon ? L"winsta0\\winlogon" : L"winsta0\\default");
            changed = 1;
        }
        /* the virtual monitor (one way): on at service start and
         * kept on through lock, UAC, logoff and logon (the capture follows
         * the input desktop, gaps are short). Off, Hyper-V Video attached as
         * primary, when the host chooses RDP by hand or the capture has been
         * down for 5 s (10 s right after turning on); on again when RDP is
         * no longer chosen, or after a fallback once a capture works again
         * (on Hyper-V Video). "Capture up" is sent only after a frame. */
        ULONGLONG now = GetTickCount64();
        LONGLONG cap = g_state ? g_state->cap_ms : 0;
        int up = cap && now - (ULONGLONG)cap < 1000;
        int want_rdp = g_state && g_state->want_rdp;
        ULONGLONG last = cap && (ULONGLONG)cap > vdd_since ? (ULONGLONG)cap : vdd_since;
        /* 20 s right after turning on (a stable duplication can take
         * 11-12 s after the monitor comes on; a shorter limit cuts it off
         * and loops), 8 s later */
        ULONGLONG limit = last == vdd_since ? 20000 : 8000;
        int hand_fast = g_state && g_state->hand_fast;
        int on_wl = g_state && g_state->in_desk == 1;
        if (vdd_on && wl_bad && on_wl) {
            /* where the capture failed before (Winlogon with the virtual
             * monitor): Hyper-V Video there at once */
            logf_("service: Winlogon desktop: virtual monitor off (no capture there before)\n");
            vdd_in_session(sid, L"rdp", 20000); /* the device kept running */
            vdd_on = 0;
            changed = 1;
        } else if (!vdd_on && !want_rdp && now >= next_on && (vdd_since == 0 || up) && !(wl_bad && on_wl)) {
            logf_("service: %s: virtual monitor on, the only display\n",
                  vdd_since == 0 ? "service start" : "capture up, RDP not chosen");
            if (vdd_since == 0 && g_state && g_state->in_desk < 0) {
                /* at boot the logon screen has the input: turn the monitor
                 * on there (from Default, Windows refuses it) */
                for (int i = 0; i < 20 && g_state->in_desk < 0; i++)
                    Sleep(100);
                if (g_state->in_desk < 0)
                    g_state->in_desk = 1;
            }
            DWORD code = vdd_in_session(sid, L"on 1920 1080", 20000);
            vdd_on = 1;
            vdd_since = GetTickCount64();
            if (code) { /* not up: Hyper-V Video back, another try in 10 s */
                logf_("service: the virtual monitor did not come up: Hyper-V Video, next try in 10 s\n");
                vdd_in_session(sid, L"off", 20000);
                vdd_on = 0;
                next_on = GetTickCount64() + 10000;
            }
            changed = 1;
        } else if (vdd_on && !want_rdp && hand_fast && now - last > limit) {
            /* the host asked for the fast view by hand: not taken
             * back as a fallback; reported once per stretch */
            if (!said_hand) {
                logf_("service: no working capture for %llu s, but the host chose the fast view by hand: "
                      "the virtual monitor stays (choose RDP to leave it)\n",
                      limit / 1000);
                said_hand = 1;
                changed = 1;
            }
        } else if (vdd_on && (want_rdp || now - last > limit)) {
            if (want_rdp)
                logf_("service: the host chose RDP: virtual monitor off, Hyper-V Video primary\n");
            else
                logf_("service: no working capture for %llu s: virtual monitor off, Hyper-V Video primary "
                      "(fallback)\n",
                      limit / 1000);
            if (!want_rdp && on_wl && !wl_bad) {
                wl_bad = 1;
                logf_("service: the capture failed on the Winlogon desktop: Hyper-V Video there from now on\n");
            }
            /* RDP by hand and the fallback keep the device running: a
             * later "on" is then a mode set, not a device start (which
             * takes seconds more before duplication is stable) */
            vdd_in_session(sid, L"rdp", 20000);
            vdd_on = 0;
            next_on = GetTickCount64() + (want_rdp ? 0 : 2000);
            changed = 1;
        }
        if (up)
            said_hand = 0;
        InterlockedExchange(&g_logon_sid, -1); /* logons need nothing: the SYSTEM-token "primary" covers them */
        if (g_state && InterlockedExchange(&g_state->want_sas, 0))
            send_sas();
        if (g_state && InterlockedExchange(&g_state->want_lock, 0)) {
            BOOL ok = WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, sid, FALSE);
            logf_("service: lock (the console session disconnected to the logon screen): %s\n", ok ? "ok" : "failed");
        }
        if (changed)
            send_logs();
    }
    if (agent) {
        TerminateProcess(agent, 0);
        CloseHandle(agent);
    }
    if (g_sound) {
        TerminateProcess(g_sound, 0);
        CloseHandle(g_sound);
    }
    /* stop or shutdown: Hyper-V Video for the next boot */
    vdd_in_session(WTSGetActiveConsoleSessionId(), L"off", 12000);
    logf_("service: stopped\n");
    send_logs();
    svc_status(SERVICE_STOPPED, 0);
}

static int svc_install(int install)
{
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
    if (!m) {
        printf("OpenSCManager: error %lu (elevated?)\n", (unsigned long)GetLastError());
        return 1;
    }
    SC_HANDLE sv = OpenServiceW(m, SVC_NAME, SERVICE_ALL_ACCESS);
    wchar_t want[MAX_PATH + 32];
    _snwprintf(want, MAX_PATH + 31, L"\"%ls\" -service", g_self);
    want[MAX_PATH + 31] = 0;
    if (sv && install) {
        /* installed with this exe and running: nothing to do (a restart
         * during a live session freezes the picture). New exes are
         * swapped at service start (staged_apply()). */
        union { QUERY_SERVICE_CONFIGW c; char b[8192]; } q;
        DWORD need = 0;
        SERVICE_STATUS ss;
        if (QueryServiceConfigW(sv, &q.c, sizeof q, &need) && q.c.lpBinaryPathName &&
            !_wcsicmp(q.c.lpBinaryPathName, want) && QueryServiceStatus(sv, &ss) &&
            ss.dwCurrentState != SERVICE_STOPPED) {
            printf("service %ls: already installed with this exe and running: left alone\n", SVC_NAME);
            CloseServiceHandle(sv);
            CloseServiceHandle(m);
            return 0;
        }
    }
    if (sv && !install) { /* stop it first */
        SERVICE_STATUS ss;
        if (ControlService(sv, SERVICE_CONTROL_STOP, &ss))
            for (int i = 0; i < 60 && QueryServiceStatus(sv, &ss) && ss.dwCurrentState != SERVICE_STOPPED; i++)
                Sleep(500);
    }
    if (!install) {
        BOOL ok = sv && DeleteService(sv);
        printf("service %ls: %s\n", SVC_NAME, ok ? "removed" : "not removed");
        if (sv)
            CloseServiceHandle(sv);
        CloseServiceHandle(m);
        return ok ? 0 : 1;
    }
    wchar_t bin[MAX_PATH + 32];
    _snwprintf(bin, MAX_PATH + 31, L"\"%ls\" -service", g_self);
    bin[MAX_PATH + 31] = 0;
    if (!sv)
        sv = CreateServiceW(m, SVC_NAME, L"VirtualSlop screen", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                            SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin, NULL, NULL, NULL, NULL, NULL);
    else
        ChangeServiceConfigW(sv, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin, NULL,
                             NULL, NULL, NULL, NULL, L"VirtualSlop screen");
    if (!sv) {
        printf("CreateService: error %lu\n", (unsigned long)GetLastError());
        CloseServiceHandle(m);
        return 1;
    }
    SERVICE_DESCRIPTIONW desc = {L"VirtualSlop guest screen: the fast display stream to the host window and "
                                 L"the virtual monitor it owns (off when this service is not running)."};
    ChangeServiceConfig2W(sv, SERVICE_CONFIG_DESCRIPTION, &desc);
    /* crashes: restart twice, then turn the virtual monitor off */
    wchar_t off[MAX_PATH + 32];
    _snwprintf(off, MAX_PATH + 31, L"\"%lsvslop-vdd.exe\" off", g_dir);
    off[MAX_PATH + 31] = 0;
    SC_ACTION acts[3] = {{SC_ACTION_RESTART, 2000}, {SC_ACTION_RESTART, 2000}, {SC_ACTION_RUN_COMMAND, 0}};
    SERVICE_FAILURE_ACTIONSW fa = {86400, NULL, off, 3, acts};
    if (!ChangeServiceConfig2W(sv, SERVICE_CONFIG_FAILURE_ACTIONS, &fa))
        printf("failure actions: error %lu\n", (unsigned long)GetLastError());
    SERVICE_PRESHUTDOWN_INFO ps = {15000};
    ChangeServiceConfig2W(sv, SERVICE_CONFIG_PRESHUTDOWN_INFO, &ps);
    BOOL ok = StartServiceW(sv, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    printf("service %ls: installed, %s (%lu)\n", SVC_NAME, ok ? "started" : "NOT started",
           ok ? 0ul : (unsigned long)GetLastError());
    CloseServiceHandle(sv);
    CloseServiceHandle(m);
    return ok ? 0 : 1;
}

/* the attached displays and their modes, for the log */
static void displays_text(char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    DISPLAY_DEVICEW dv;
    for (DWORD i = 0; i < 16; i++) {
        memset(&dv, 0, sizeof dv);
        dv.cb = sizeof dv;
        if (!EnumDisplayDevicesW(NULL, i, &dv, 0))
            break;
        if (!(dv.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) || o + 80 > n)
            continue;
        DEVMODEW dm;
        memset(&dm, 0, sizeof dm);
        dm.dmSize = sizeof dm;
        EnumDisplaySettingsW(dv.DeviceName, ENUM_CURRENT_SETTINGS, &dm);
        int k = snprintf(out + o, n - o, "%ls %lux%lu %luHz%s; ", dv.DeviceName, dm.dmPelsWidth, dm.dmPelsHeight,
                         dm.dmDisplayFrequency, (dv.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? " primary" : "");
        if (k > 0)
            o += (size_t)k;
    }
}

/* What was on the screen when a duplication was lost: the displays, whether
 * the foreground window covers them (no name, no title) and whether Windows
 * says that a Direct3D program has the screen to itself. */
void loss_context(char *out, size_t n)
{
    char disp[128];
    displays_text(disp, sizeof disp);
    RECT wr;
    HWND fg = GetForegroundWindow();
    int full = fg && GetWindowRect(fg, &wr) && wr.left <= g_out_x && wr.top <= g_out_y && wr.right >= g_out_x + g_w &&
               wr.bottom >= g_out_y + g_h;
    QUERY_USER_NOTIFICATION_STATE q = (QUERY_USER_NOTIFICATION_STATE)0;
    HRESULT hr = SHQueryUserNotificationState(&q);
    snprintf(out, n, "foreground window %s, exclusive full screen %s; %s",
             !fg ? "none" : full ? "covers the screen" : "smaller",
             FAILED(hr) ? "unknown" : q == QUNS_RUNNING_D3D_FULL_SCREEN ? "yes" : "no", disp);
}

/* ---- the capture thread (one per input desktop) ---- */
static ULONGLONG g_cap_end;
static int g_cap_force_gdi;
static volatile ULONGLONG g_switch_t0;      /* when the last desktop change was seen */
static volatile LONGLONG g_first_frame_ms;  /* first frame of this thread */
static HDESK g_last_desk;                   /* the ended thread's desktop handle, closed by the caller */

/* display events seen by the capture process, into its log
 * (with vslop-display-calls.log: who changed the layout, and when) */
static LRESULT CALLBACK watch_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_DISPLAYCHANGE) {
        char t[256];
        displays_text(t, sizeof t);
        logf_("event: WM_DISPLAYCHANGE %ux%u %u bpp (%s)\n", (unsigned)LOWORD(l), (unsigned)HIWORD(l), (unsigned)w, t);
        dup_kick();
    }
    else if (m == WM_DEVICECHANGE && w == 0x0007)
        logf_("event: devices changed (DBT_DEVNODES_CHANGED)\n");
    else if (m == WM_SETTINGCHANGE)
        logf_("event: WM_SETTINGCHANGE %u\n", (unsigned)w);
    else if (m == 0x031E)
        logf_("event: DWM composition changed\n");
    return DefWindowProcW(h, m, w, l);
}
static DWORD WINAPI watch_thread(void *arg)
{
    (void)arg;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = watch_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"VSlopScreenWatch";
    RegisterClassW(&wc);
    /* a hidden top-level window: broadcasts do not reach message-only ones */
    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, NULL, NULL,
                             wc.hInstance, NULL);
    if (!h)
        return 1;
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0)
        DispatchMessageW(&msg);
    return 0;
}

/* one picture out of the duplication: 1 sent or nothing new, -1 the
 * connection broke */
static int dup_round(uint32_t *seq)
{
    static struct dup_frame f;
    if (!dup_take(&f, 20))
        return 1;
    add_max(&st.copy_us, &st.copy_max, f.copy_us);
    g_how = f.out.how;
    /* uneven presents are the game's own stutter: no capture can mend them */
    static uint64_t last_present;
    if (last_present && f.present_t > last_present) {
        uint64_t g = ticks_us(f.present_t - last_present) / (f.acc ? f.acc : 1);
        if (g > st.game_gap)
            st.game_gap = g;
    }
    last_present = f.present_t;
    tell_output(f.out.name, f.out.x, f.out.y, f.out.w, f.out.h, 1);
    RECT full = {0, 0, g_w, g_h};
    int ok = send_frame(f.px, f.pitch, f.rgba, f.nr ? f.rects : &full, f.nr ? f.nr : 1, f.present_t, (*seq)++, f.acc,
                        dup_done);
    return ok ? 1 : -1;
}

/* GDI from the first moment, so there is always a picture; a thread of its
 * own tries desktop duplications meanwhile (screen_dup.h), and the picture
 * comes from one once it has delivered a frame and held. When it is lost,
 * GDI goes on at once. */
static DWORD WINAPI capture_thread(void *arg)
{
    (void)arg;
    sync_desktop(); /* first: this thread has touched nothing yet */
    boost_thread("capture");
    int wl = input_is_winlogon();
    if (g_state)
        g_state->in_desk = wl;
    uint32_t seq = 0;
    unsigned dup = 0; /* the duplication the picture comes from, 0 GDI */
    uint64_t last = qpc();
    ULONGLONG next_cd = 0, next_desk = 0, t_start = GetTickCount64();
    int on_input = 1;
    gd.w = 0; /* a whole picture again */
    g_hello.valid = 0;
    g_gdi_lit = 0;
    g_had_dup = 0;
    g_cap_sent = -1;
    DWORD ret = 0;
    logf_("capture: GDI (%s)\n", g_cap_force_gdi ? "-gdi" : "until a duplication holds");
    if (!g_cap_force_gdi)
        dup_start(wl == 1);
    while (!g_dead && (!g_cap_end || GetTickCount64() < g_cap_end)) {
        unsigned live = dup_live();
        if (dup && live != dup) {
            logf_("capture: GDI (the duplication was lost)\n");
            dup = 0;
            g_gdi_whole = 1;
            /* a lost duplication is often a desktop switch: see at once */
            next_desk = 0;
        }
        int r;
        if (!dup) {
            /* also the round after the duplication went live: what changed
             * before that is in this picture, what changes after it in the
             * duplication's frames */
            r = gdi_round(&seq);
            if (r > 0 && live) {
                logf_("capture: desktop duplication (it holds)\n");
                dup = live;
                g_had_dup = 1;
            }
        } else {
            r = dup_round(&seq);
        }
        if (r < 0)
            break;
        if ((dup || g_gdi_lit) && !g_first_frame_ms) {
            g_first_frame_ms = (LONGLONG)GetTickCount64();
            if (g_switch_t0)
                logf_("desktop change: first %s frame %llu ms after it\n", dup ? "duplication" : "GDI",
                      GetTickCount64() - g_switch_t0);
            g_switch_t0 = 0;
        }
        stats_tick(&last, dup != 0);
        ptrmode_tick();
        ULONGLONG now = GetTickCount64();
        if (!g_gdi_lit && scr_give_up(wl == 1, dup_losses(), dup_ever_live(), now - t_start)) {
            logf_("only black from GDI for %llu ms and no duplication lasts\n", now - t_start);
            ret = 5; /* the service then starts a fresh process */
            break;
        }
        if (now >= next_cd) { /* capture state: working and on the input desktop */
            next_cd = now + 250;
            on_input = !desktop_differs();
            if (g_state)
                g_state->in_desk = input_is_winlogon();
        }
        int up = (dup || g_gdi_lit) && on_input;
        send_capture(up);
        if (up && g_state)
            g_state->cap_ms = (LONGLONG)now;
        if (now >= next_desk) { /* the input desktop changed: a fresh thread for it */
            next_desk = now + 100;
            if (desktop_differs()) {
                ret = 3;
                break;
            }
        }
    }
    dup_stop();
    g_last_desk = desk_take();
    return ret;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)inst;
    (void)prev;
    (void)cmd;
    (void)show;
    int argc = 0, seconds = 0, force_gdi = 0, mode = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t logpath[MAX_PATH + 32] = L"";
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"-seconds") && i + 1 < argc)
            seconds = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"-gdi"))
            force_gdi = 1;
        else if (!wcscmp(argv[i], L"-bgra"))
            g_bpp = 4;
        else if (!wcscmp(argv[i], L"-agent"))
            g_agent = 1; /* started by the service */
        else if (!wcscmp(argv[i], L"-service"))
            mode = 1;
        else if (!wcscmp(argv[i], L"-install"))
            mode = 2;
        else if (!wcscmp(argv[i], L"-uninstall"))
            mode = 3;
        else if (!wcscmp(argv[i], L"-restart-service"))
            mode = 4;
        else if (!wcscmp(argv[i], L"-sound"))
            mode = 5; /* started by the service too */
        else if (!wcscmp(argv[i], L"-log") && i + 1 < argc)
            wcsncpy(logpath, argv[++i], MAX_PATH);
    }
    {
        DWORD n = GetModuleFileNameW(NULL, g_self, MAX_PATH);
        g_self[n < MAX_PATH ? n : MAX_PATH - 1] = 0;
        wcscpy(g_dir, g_self);
        n = (DWORD)wcslen(g_dir);
        while (n && g_dir[n - 1] != L'\\')
            n--;
        g_dir[n] = 0;
    }
    if (mode == 4)
        return svc_restart();
    if (mode == 2 || mode == 3) { /* from an elevated console or script */
        HANDLE so = GetStdHandle(STD_OUTPUT_HANDLE);
        if ((!so || so == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS))
            freopen("CONOUT$", "w", stdout); /* redirected output (a script) is kept */
        setvbuf(stdout, NULL, _IONBF, 0);
        return svc_install(mode == 2);
    }
    if (!logpath[0])
        _snwprintf(logpath, MAX_PATH, L"%ls%ls", g_dir, mode == 1 ? L"vslop-service.log" : mode == 5 ? L"vslop-sound.log" : L"vslop-screen.log");
    if (g_agent || mode == 1 || mode == 5) { /* appended (a process per desktop, the service's runs); kept under 2 MB */
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(logpath, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > (2u << 20)))
            DeleteFileW(logpath);
    }
    g_log = _wfopen(logpath, mode == 1 || mode == 5 || g_agent ? L"a" : L"w");
    if (g_agent) {
        DWORD sid = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &sid);
        wchar_t dn[64] = L"?";
        DWORD n;
        GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, dn, sizeof dn - 2, &n);
        logf_("== capture process %lu in session %lu on the %ls desktop\n", (unsigned long)GetCurrentProcessId(),
              (unsigned long)sid, dn);
        HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, STATE_NAME);
        g_state = map ? MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(struct vs_state)) : NULL;
        if (!g_state)
            logf_("shared state: error %lu\n", (unsigned long)GetLastError());
        else
            g_state->agent_pid = (LONG)GetCurrentProcessId();
    }
    if (mode == 1) {
        logf_("service: starting\n");
        SERVICE_TABLE_ENTRYW t[] = {{SVC_NAME, svc_main}, {NULL, NULL}};
        StartServiceCtrlDispatcherW(t);
        if (g_log)
            fclose(g_log);
        return 0;
    }
    if (mode == 5) {
        run_vdd(L"sound-enable", 20000); /* off under vslop's own engine; here so the screen does not wait for it */
        return sound_main(seconds);
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InitializeCriticalSection(&g_send_lock);
    InitializeCriticalSection(&g_mark_lock);
    InitializeCriticalSection(&g_st_lock);
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    {
        HANDLE wt = CreateThread(NULL, 0, watch_thread, NULL, 0, NULL);
        if (wt)
            CloseHandle(wt);
    }
    ULONGLONG end = seconds > 0 ? GetTickCount64() + (ULONGLONG)seconds * 1000u : 0;
    int said_wait = 0;

    while (!end || GetTickCount64() < end) {
        g_s = connect_host();
        if (g_s == INVALID_SOCKET) {
            if (!said_wait++)
                logf_("host not listening yet (port %u), retrying every 2 s\n", FV_PORT);
            Sleep(2000);
            continue;
        }
        said_wait = 0;
        logf_("connected to the host\n");
        InterlockedExchange(&g_dead, 0);
        g_cur = 0;
        g_ptr_sent = 0xffffffffu;
        g_cap_sent = -1;
        sender_start();
        send_capture(0);
        HANDLE it = CreateThread(NULL, 0, input_thread, NULL, 0, NULL);
        /* one process per session, a capture thread per input
         * desktop: on a desktop change the thread ends and a fresh one
         * moves to the new desktop as its first action (SetThreadDesktop
         * fails on a thread that has windows or hooks); the socket and the
         * input thread stay up */
        g_cap_end = end;
        g_cap_force_gdi = force_gdi;
        while (!g_dead && (!end || GetTickCount64() < end)) {
            ULONGLONG t_start = GetTickCount64();
            InterlockedExchange64(&g_first_frame_ms, 0);
            HANDLE ct = CreateThread(NULL, 0, capture_thread, NULL, 0, NULL);
            if (!ct)
                break;
            WaitForSingleObject(ct, INFINITE);
            DWORD why = 0;
            GetExitCodeThread(ct, &why);
            CloseHandle(ct);
            if (g_last_desk) {
                CloseDesktop(g_last_desk);
                g_last_desk = NULL;
            }
            if (why == 3) {
                g_switch_t0 = GetTickCount64();
                logf_("input desktop changed: a new capture thread (the last one ran %llu ms)\n",
                      g_switch_t0 - t_start);
                continue;
            }
            if (why == 5 && g_agent) {
                /* lost again and again without a frame, even in a fresh
                 * thread: a fresh process (the service starts it) */
                logf_("no frame in a fresh capture thread: exiting for a restart\n");
                send_capture(0);
                if (g_state) {
                    int wl = input_is_winlogon();
                    if (wl >= 0)
                        g_state->want_desk = wl;
                    g_state->exit_why = 5;
                }
                InterlockedExchange(&g_dead, 1);
                closesocket(g_s);
                if (g_log)
                    fflush(g_log);
                ExitProcess(5);
            }
            if (why == 5)
                Sleep(500);
            else
                break; /* the connection or -seconds ended */
        }
        logf_("connection ended\n");
        InterlockedExchange(&g_dead, 1);
        sender_stop();
        closesocket(g_s);
        g_s = INVALID_SOCKET;
        if (it) {
            WaitForSingleObject(it, 3000);
            CloseHandle(it);
        }
    }
    if (g_log)
        fclose(g_log);
    return 0;
}
