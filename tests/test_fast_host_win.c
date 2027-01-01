/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_fast_host_win.c - the fast view's host side (src/host/
 * hcs_fast_win.c: receiver, presenter, window) under Wine against the
 * guest's capture program, over TCP on 127.0.0.1 in place of the Hyper-V
 * socket. Run by tests/test_screen_wine.sh:
 *   test_fast_host PORTFILE SECONDS
 * Shows the view, waits for a picture of the stand-in duplication (red
 * 0xD0), holds the presenter up for a while and checks that the receiver
 * goes on, then takes the view down.
 */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
static SOCKET tcp_socket(int af, int type, int proto);
static int tcp_bind(SOCKET s, const struct sockaddr *a, int n);
#define socket tcp_socket
#define bind tcp_bind
#include "../src/host/hcs_fast_win.c"
#undef socket
#undef bind

static wchar_t **g_argv;

int debug_on(const char *name, int *seen, int *on)   /* core/base.c: every category here */
{
    (void)name;
    *seen = *on = 1;
    return 1;
}

static SOCKET tcp_socket(int af, int type, int proto)
{
    (void)af;
    (void)proto;
    return socket(AF_INET, type, IPPROTO_TCP);
}

static int tcp_bind(SOCKET s, const struct sockaddr *a, int n)
{
    struct sockaddr_in in;
    int len = sizeof in;
    (void)a;
    (void)n;
    memset(&in, 0, sizeof in);
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&in, sizeof in) || getsockname(s, (struct sockaddr *)&in, &len)) return -1;
    char t[16];
    DWORD k;
    int m = snprintf(t, sizeof t, "%u", (unsigned)ntohs(in.sin_port));
    HANDLE f = CreateFileW(g_argv[1], GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    WriteFile(f, t, (DWORD)m, &k, NULL);
    CloseHandle(f);
    return 0;
}

static void pump(DWORD ms)
{
    ULONGLONG end = GetTickCount64() + ms;
    MSG m;
    while (GetTickCount64() < end) {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(5);
    }
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 3) return 2;
    g_argv = argv;
    GUID vm;
    memset(&vm, 0, sizeof vm);
    HWND top = CreateWindowExW(0, L"STATIC", L"fast view test", WS_POPUP | WS_VISIBLE, 0, 0, 320, 200, NULL, NULL, NULL, NULL);
    HWND w = hcs_fast_create(top, &vm, WM_APP, NULL);
    if (!w || !fv.presenter) { printf("FAIL: fast view host: no window or presenter\n"); return 1; }
    ShowWindow(w, SW_SHOW);
    hcs_fast_show(1);
    int red = 0, gw = 0, gh = 0;
    for (int i = 0; i < _wtoi(argv[2]) * 10 && !red; i++) {
        pump(100);
        uint32_t *p = hcs_fast_picture(&gw, &gh);
        red = p && ((p[0] >> 16) & 0xff) == 0xd0;
        free(p);
    }
    HcsFastState a, b;
    hcs_fast_state(&a);
    /* a present that hangs: the receiver goes on (before, it presented itself) */
    EnterCriticalSection(&fv.dx_lock);
    pump(1000);
    hcs_fast_state(&b);
    LeaveCriticalSection(&fv.dx_lock);
    pump(300);
    ULONGLONG t = GetTickCount64();
    int dx = fv.dx.ok;
    hcs_fast_destroy();
    t = GetTickCount64() - t;
    printf("screen: host: %dx%d, %s, %ld frames in 1 s with the presenter held up, down in %llu ms\n", gw, gh,
           dx ? "Direct3D" : "GDI", (long)(b.frames_since_hello - a.frames_since_hello), t);
    if (!red || !a.conn_up || !a.cap_up || !a.frames_seen || b.frames_since_hello - a.frames_since_hello < 30 || t > 2500) {
        printf("FAIL: fast view host: red %d, connected %d, up %d, seen %d\n", red, a.conn_up, a.cap_up, a.frames_seen);
        return 1;
    }
    return 0;
}
