/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usb_helper_win.h - the VM window's USB helper (Windows): a second
 * vslop.exe process, "vslop.exe -usb-helper", that runs usbipd-win's
 * command line for the window's Devices > USB devices menu.
 *
 * Why a second process: vslop.exe runs in the process sandbox once the
 * guest starts (src/host/sandbox_win.c: a job object with one active
 * process and the "no child processes" mitigation), so it cannot start
 * usbipd.exe, winget or a browser itself. The helper is started before the
 * sandbox applies (devices_setup(), only for a window with a USB
 * controller), is not in vslop's job, and does four fixed things on
 * request, each with usbipd_win.h's code (the manager's, one copy):
 *   "state"          usbipd state: the device list
 *   "bind BUSID"     usbipd bind --busid BUSID as administrator
 *   "install"        winget install --exact --id dorssel.usbipd-win, in a
 *                    console of its own
 *   "url"            usbipd-win's releases page in the browser
 * Nothing else: no file names, programs or arguments come from the VM
 * process, and the bus ID is checked again here (mgr_usb_busid_ok).
 *
 * The sandboxed VM process does not decide that a bind or an install
 * happens (coordinator, 2026-12-20): the helper asks the user itself, in
 * its own message box, before either - for a bind naming the device as
 * the helper's own "usbipd state" reading has it (description, VID:PID,
 * bus ID), never with text from the VM process; a device that reading
 * does not list as plugged in is refused, one already shared is "ok"
 * without asking (nothing to elevate). "No" is answered "cancel" and
 * nothing runs. Requests come one at a time (the helper reads the next
 * line only after answering), and requests that were already waiting
 * while a box or a bind was pending are refused unread ("err busy"), so a
 * queue of them cannot pop up boxes one after the other; at most
 * USBH_RATE_MAX of bind, install and url per USBH_RATE_MS, the rest
 * refused ("err too many requests"). "url" opens only MGR_USBIPD_URL. So a
 * guest that took over the VM process gains from the helper a few
 * questions a minute that the user must answer yes to, then Windows'
 * elevation prompt or winget's console for one fixed package, and one
 * fixed web page.
 *
 * Wire: the helper's stdin and stdout are the two pipes; it inherits those
 * two handles only (a handle list; without one it is not started), has no
 * window, and ends when its stdin closes (vslop ends, or the window side
 * gives up on it). A request is one line of at most USBH_LINE bytes; a
 * reply is 4 bytes of length (little-endian, at most USBH_REPLY) and
 * that many bytes of text: "ok", "cancel", "nowinget WHY", "err WHY",
 * "missing", or for state the lines "dev BUSID VID PID SHARED ATTACHED\n * DESC". The window side reads the reply within a time limit and parses it
 * as untrusted (bus IDs, VIDs, PIDs checked, descriptions cleaned); a
 * late or malformed reply ends the helper (no half-read stream later).
 *
 * The window calls the client side from two threads (the menu: state; a
 * click's worker: bind, install, url); usbh.lock makes each request and
 * its reply one unit.
 */
#ifndef VSLOP_USB_HELPER_WIN_H
#define VSLOP_USB_HELPER_WIN_H
#include <windows.h>
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* headers of static functions: part used here */
#endif
#include "usbipd_win.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define USBH_LINE  80                       /* a request */
#define USBH_REPLY (MGR_USBIPD_DEVS * 200 + 64)   /* a reply: 64 devices of at most ~190 bytes */
#define USBH_ARG   L"-usb-helper"
#define USBH_RATE_MAX 5                     /* bind, install, url: at most this many */
#define USBH_RATE_MS  60000                 /* ... per minute */
#define USBH_ASK_WAIT_MS 600000             /* the window waits this long for the user's answer */

/* The helper's question to the user: 1 = yes. Tests (USBH_TEST, defined
 * only by tests/test_vmwin_win.c) answer it instead of a box and log it. */
#ifdef USBH_TEST
static int usbh_test_confirm(const wchar_t *title, const wchar_t *text);
#endif
static int usbh_confirm(const wchar_t *title, const wchar_t *text)
{
#ifdef USBH_TEST
    return usbh_test_confirm(title, text);
#else
    return MessageBoxW(NULL, text, title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_TOPMOST | MB_SETFOREGROUND) == IDYES;
#endif
}
static struct { DWORD t[USBH_RATE_MAX]; int n; } usbh_rate;
/* one more bind/install/url allowed now? (counted when it is) */
static int usbh_rate_ok(void)
{
    DWORD now = GetTickCount();
    int k = 0;
    for (int i = 0; i < usbh_rate.n; i++) if (now - usbh_rate.t[i] < USBH_RATE_MS) usbh_rate.t[k++] = usbh_rate.t[i];
    usbh_rate.n = k;
    if (k >= USBH_RATE_MAX) return 0;
    usbh_rate.t[usbh_rate.n++] = now;
    return 1;
}
/* bind BUSID: the device by the helper's own reading, the user asked here */
static int usbh_bind_asked(const char *busid, char *err, size_t errn)
{
    static MgrUsbHost d[MGR_USBIPD_DEVS];
    int missing = 0, n = usbipd_state(d, MGR_USBIPD_DEVS, &missing, err, errn), i;
    if (n < 0) return 0;
    for (i = 0; i < n && strcmp(d[i].busid, busid); i++) {}
    if (i == n) { snprintf(err, errn, "no USB device with bus ID %s is plugged in", busid); return 0; }
    if (d[i].shared) return 1;   /* nothing to elevate */
    char desc[MGR_USB_DESC];
    mgr_copy(desc, sizeof desc, d[i].desc[0] ? d[i].desc : "USB device");
    mgr_usb_clean(desc);
    wchar_t wd[MGR_USB_DESC], t[1200];
    if (!MultiByteToWideChar(CP_UTF8, 0, desc, -1, wd, MGR_USB_DESC)) wcscpy(wd, L"USB device");
    _snwprintf(t, 1199, L"Share this USB device with virtual machines?\n\n    %ls\n    %hs:%hs, bus ID %hs\n\n"
                        L"The VM window asked for it to be shared and attached. Windows will ask for administrator rights; "
                        L"the device stays shared until you unshare it (usbipd unbind --busid %hs).\n\nShare it?",
               wd, d[i].vid, d[i].pid, busid, busid);
    t[1199] = 0;
    if (!usbh_confirm(L"vslop: share a USB device", t)) return -1;
    return usbipd_bind_admin(NULL, busid, err, errn);
}

/* ------------------------------------------------------------ the helper */
static void usbh_put(HANDLE out, const char *s, size_t n)
{
    unsigned char len[4] = { (unsigned char)n, (unsigned char)(n >> 8), (unsigned char)(n >> 16), (unsigned char)(n >> 24) };
    DWORD k;
    if (n > USBH_REPLY) n = 0;
    WriteFile(out, len, 4, &k, NULL);
    if (n) WriteFile(out, s, (DWORD)n, &k, NULL);
}
/* one request: its reply into r[rn] */
static size_t usbh_do(const char *req, char *r, size_t rn)
{
    char err[400] = "";
    if (!strcmp(req, "state")) {
        static MgrUsbHost d[MGR_USBIPD_DEVS];
        int missing = 0, n = usbipd_state(d, MGR_USBIPD_DEVS, &missing, err, sizeof err);
        if (n < 0) return (size_t)snprintf(r, rn, missing ? "missing" : "err %s", err);
        size_t o = 0;
        r[0] = 0;
        for (int i = 0; i < n && o < rn; i++) {
            int w = snprintf(r + o, rn - o, "dev %s %s %s %d %d %s\n", d[i].busid[0] ? d[i].busid : "-", d[i].vid, d[i].pid,
                             d[i].shared, d[i].attached, d[i].desc);
            if (w < 0 || (size_t)w >= rn - o) break;
            o += (size_t)w;
        }
        return o;
    }
    int bind = !strncmp(req, "bind ", 5), inst = !strcmp(req, "install"), url = !strcmp(req, "url");
    if (bind && !mgr_usb_busid_ok(req + 5)) return (size_t)snprintf(r, rn, "err not a bus ID");
    if ((bind || inst || url) && !usbh_rate_ok()) return (size_t)snprintf(r, rn, "err too many requests (at most %d a minute)", USBH_RATE_MAX);
    if (bind) {
        int x = usbh_bind_asked(req + 5, err, sizeof err);
        return (size_t)snprintf(r, rn, x == 1 ? "ok" : x < 0 ? "cancel" : "err %s", err);
    }
    if (inst) {
        int no_winget = 0;
        if (!usbh_confirm(L"vslop: install usbipd-win", L"Install usbipd-win?\n\nThe VM window asked for it. A console window "
                          L"opens and runs\n\n    " MGR_USBIPD_WINGET L"\n\nwinget shows what it installs and Windows asks for "
                          L"administrator rights. When it has closed, open Devices > USB devices again.\n\nInstall it?"))
            return (size_t)snprintf(r, rn, "cancel");
        if (usbipd_install(&no_winget, err, sizeof err)) return (size_t)snprintf(r, rn, "ok");
        return (size_t)snprintf(r, rn, "%s %s", no_winget ? "nowinget" : "err", err);
    }
    if (url) return (size_t)snprintf(r, rn, usbipd_open_url(NULL) ? "ok" : "err cannot open the web browser");
    return (size_t)snprintf(r, rn, "err unknown request");
}
/* vslop.exe -usb-helper: requests from stdin until it closes */
static int usbh_main(void)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    static char r[USBH_REPLY + 1];
    char line[USBH_LINE + 1];
    size_t n = 0;
    int skip = 0;
    DWORD stale = 0;   /* bytes that were waiting when a question or a bind ended: their requests refused */
    for (;;) {
        char c;
        DWORD k = 0;
        if (!ReadFile(in, &c, 1, &k, NULL) || k != 1) return 0;
        if (stale) stale--;
        if (c != '\n') {
            if (n < USBH_LINE) line[n++] = c;
            else skip = 1;   /* too long: answered "err" as a whole */
            continue;
        }
        line[n] = 0;
        int act = !strncmp(line, "bind ", 5) || !strcmp(line, "install");
        size_t rl = skip ? (size_t)snprintf(r, sizeof r, "err request too long")
                  : stale && strcmp(line, "state") ? (size_t)snprintf(r, sizeof r, "err busy: another request was pending")
                  : usbh_do(line, r, sizeof r);
        usbh_put(out, r, rl < sizeof r ? rl : sizeof r - 1);
        n = 0; skip = 0;
        if (act && !stale) {   /* what arrived meanwhile was sent while this one was pending */
            DWORD avail = 0;
            if (PeekNamedPipe(in, NULL, 0, NULL, &avail, NULL)) stale = avail;
        }
    }
}

/* ------------------------------------------------------------ the window's side */
static struct {
    CRITICAL_SECTION lock;
    int init;
    HANDLE to, from, proc;      /* our ends of its stdin and stdout; the helper */
    const wchar_t *exe;         /* tests: another program as the helper (it gets USBH_ARG too) */
} usbh;

static void usbh_close_locked(void)
{
    if (usbh.to) CloseHandle(usbh.to);   /* its stdin closes: the helper ends */
    if (usbh.from) CloseHandle(usbh.from);
    if (usbh.proc) CloseHandle(usbh.proc);
    usbh.to = usbh.from = usbh.proc = NULL;
}
static void usbh_stop(void)
{
    if (!usbh.init) return;
    EnterCriticalSection(&usbh.lock);
    usbh_close_locked();
    LeaveCriticalSection(&usbh.lock);
}
/* Start the helper (before the sandbox): 1 = it runs */
static int usbh_start(void)
{
    if (!usbh.init) { InitializeCriticalSection(&usbh.lock); usbh.init = 1; }
    wchar_t exe[MAX_PATH + 1], cmd[MAX_PATH + 32];
    if (usbh.exe) { if (wcslen(usbh.exe) > MAX_PATH) return 0; wcscpy(exe, usbh.exe); }
    else { DWORD l = GetModuleFileNameW(NULL, exe, MAX_PATH); if (!l || l >= MAX_PATH) return 0; }
    if (!usbipd_cat(cmd, sizeof cmd / sizeof cmd[0], L"\"", exe, L"\" " USBH_ARG)) return 0;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return 0;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) { CloseHandle(in_r); CloseHandle(in_w); return 0; }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE list[2] = { in_r, out_w };
    typedef BOOL (WINAPI *InitAttr)(void *, DWORD, DWORD, SIZE_T *);
    typedef BOOL (WINAPI *UpdAttr)(void *, DWORD, DWORD_PTR, void *, SIZE_T, void *, SIZE_T *);
    typedef void (WINAPI *DelAttr)(void *);
    struct { STARTUPINFOW si; void *attr; } sx;   /* STARTUPINFOEXW */
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    InitAttr ia = k32 ? (InitAttr)(void (*)(void))GetProcAddress(k32, "InitializeProcThreadAttributeList") : NULL;
    UpdAttr ua = k32 ? (UpdAttr)(void (*)(void))GetProcAddress(k32, "UpdateProcThreadAttribute") : NULL;
    DelAttr da = k32 ? (DelAttr)(void (*)(void))GetProcAddress(k32, "DeleteProcThreadAttributeList") : NULL;
    SIZE_T sz = 0;
    if (ia && ua && da) ia(NULL, 1, 0, &sz);
    void *al = sz ? HeapAlloc(GetProcessHeap(), 0, sz) : NULL;
    BOOL ok = FALSE;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (al && ia(al, 1, 0, &sz)) {   /* no handle list: not started (no fallback to inheriting all) */
        if (ua(al, 0, 0x00020002 /* PROC_THREAD_ATTRIBUTE_HANDLE_LIST */, list, sizeof list, NULL, NULL)) {
            memset(&sx, 0, sizeof sx);
            sx.si.cb = sizeof sx;
            sx.si.dwFlags = STARTF_USESTDHANDLES;
            sx.si.hStdInput = in_r;
            sx.si.hStdOutput = out_w;
            sx.si.hStdError = NULL;
            sx.attr = al;
            ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | 0x00080000 /* EXTENDED_STARTUPINFO_PRESENT */,
                                NULL, NULL, &sx.si, &pi);
        }
        da(al);
    }
    if (al) HeapFree(GetProcessHeap(), 0, al);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) { CloseHandle(in_w); CloseHandle(out_r); return 0; }
    CloseHandle(pi.hThread);
    EnterCriticalSection(&usbh.lock);
    usbh_close_locked();
    usbh.to = in_w; usbh.from = out_r; usbh.proc = pi.hProcess;
    LeaveCriticalSection(&usbh.lock);
    return 1;
}
static int usbh_running(void) { return usbh.init && usbh.to != NULL; }

/* n bytes from the helper within the time left (t0, ms); 1 = got them */
static int usbh_read(void *buf, DWORD n, DWORD t0, DWORD ms)
{
    DWORD got = 0;
    while (got < n) {
        DWORD avail = 0, k = 0;
        if (!PeekNamedPipe(usbh.from, NULL, 0, NULL, &avail, NULL)) return 0;   /* the helper ended */
        if (!avail) {
            if (GetTickCount() - t0 > ms) return 0;
            Sleep(10);
            continue;
        }
        if (!ReadFile(usbh.from, (char *)buf + got, avail < n - got ? avail : n - got, &k, NULL) || !k) return 0;
        got += k;
    }
    return 1;
}
/* One request; its reply (NUL-terminated) into r[rn]. 1 = answered; 0 = no
 * helper, or it did not answer within ms (it is ended then: the stream is
 * out of step). */
static int usbh_ask(const char *req, char *r, size_t rn, DWORD ms)
{
    char line[USBH_LINE + 2];
    int n = snprintf(line, sizeof line, "%s\n", req);
    if (!usbh.init || n <= 0 || n > USBH_LINE || rn < 2) return 0;
    EnterCriticalSection(&usbh.lock);
    int ok = 0;
    DWORD k, t0 = GetTickCount();
    unsigned char len[4];
    if (usbh.to && WriteFile(usbh.to, line, (DWORD)n, &k, NULL) && k == (DWORD)n && usbh_read(len, 4, t0, ms)) {
        uint32_t l = (uint32_t)len[0] | (uint32_t)len[1] << 8 | (uint32_t)len[2] << 16 | (uint32_t)len[3] << 24;
        if (l <= USBH_REPLY && l < rn && usbh_read(r, l, t0, ms)) { r[l] = 0; ok = 1; }
    }
    if (!ok) usbh_close_locked();
    LeaveCriticalSection(&usbh.lock);
    return ok;
}

/* the reply to "state" into d[max]: the count, -1 (err; *missing: usbipd-win
 * is not installed) */
static int usbh_parse_state(char *r, MgrUsbHost *d, int max, int *missing, char *err, size_t errn)
{
    *missing = 0;
    if (!strcmp(r, "missing")) { *missing = 1; snprintf(err, errn, "usbipd-win is not installed"); return -1; }
    if (!strncmp(r, "err ", 4)) { snprintf(err, errn, "%s", r + 4); mgr_usb_clean(err); return -1; }
    int n = 0;
    for (char *l = r, *e; *l && n < max; l = e + 1) {
        if (!(e = strchr(l, '\n'))) break;
        *e = 0;
        char b[MGR_USB_BUSID], v[8], p[8];
        int sh, at, off = 0;
        if (sscanf(l, "dev %31s %7s %7s %d %d %n", b, v, p, &sh, &at, &off) < 5) continue;
        MgrUsbHost *x = &d[n];
        memset(x, 0, sizeof *x);
        if (strcmp(b, "-") && !mgr_usb_busid_ok(b)) continue;
        if (!mgr_usb_hex4(v, strlen(v), x->vid) || !mgr_usb_hex4(p, strlen(p), x->pid)) continue;
        if (strcmp(b, "-")) mgr_copy(x->busid, sizeof x->busid, b);
        x->shared = sh != 0; x->attached = at != 0;
        snprintf(x->desc, sizeof x->desc, "%s", off > 0 && (size_t)off <= strlen(l) ? l + off : "");
        mgr_usb_clean(x->desc);
        n++;
    }
    return n;
}
/* usbipd state through the helper */
static int usbh_state(MgrUsbHost *d, int max, int *missing, char *err, size_t errn)
{
    static char r[USBH_REPLY + 1];
    *missing = 0;
    if (!usbh_ask("state", r, sizeof r, USBIPD_TIMEOUT_MS + 5000)) {
        snprintf(err, errn, "vslop's USB helper is not running (restart the VM)");
        return -1;
    }
    return usbh_parse_state(r, d, max, missing, err, errn);
}
/* bind / install / url: 1 ok, 0 failed (err), -1 cancelled, -2 no winget.
 * bind and install wait for the helper's question to be answered. */
static int usbh_simple(const char *req, DWORD ms, char *err, size_t errn)
{
    char r[600];
    if (usbh.proc) AllowSetForegroundWindow(GetProcessId(usbh.proc));   /* its question in front */
    if (!usbh_ask(req, r, sizeof r, ms)) { snprintf(err, errn, "vslop's USB helper did not answer (restart the VM)"); return 0; }
    if (!strcmp(r, "ok")) return 1;
    if (!strcmp(r, "cancel")) { snprintf(err, errn, "cancelled"); return -1; }
    int nw = !strncmp(r, "nowinget ", 9);
    snprintf(err, errn, "%s", nw ? r + 9 : !strncmp(r, "err ", 4) ? r + 4 : "unexpected answer");
    mgr_usb_clean(err);
    return nw ? -2 : 0;
}
static int usbh_bind(const char *busid, char *err, size_t errn)
{
    char req[USBH_LINE];
    if (!mgr_usb_busid_ok(busid)) { snprintf(err, errn, "not a bus ID"); return 0; }
    snprintf(req, sizeof req, "bind %s", busid);
    return usbh_simple(req, USBH_ASK_WAIT_MS + USBIPD_BIND_WAIT_MS, err, errn);
}

#endif /* VSLOP_USB_HELPER_WIN_H */
