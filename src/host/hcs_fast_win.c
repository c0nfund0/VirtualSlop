/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * hcs_fast_win.c - the fast view of an -engine hcs VM (hcs_win.h,
 * docs/HCS_ENGINE.md "The window").
 *
 * The guest tools' capture service (VSlopScreen, tools/guest-agent/win/
 * vslop-screen.c) captures the guest's desktop - with a GPU partition,
 * from the virtual display driver's monitor - and sends the changed
 * rectangles over a Hyper-V socket to this host, port 50125 (HCS_PORT_FAST,
 * the create document's ServiceTable). This file listens on that port,
 * bound to the one VM's id (no other VM and no network can connect), keeps
 * a copy of the guest's screen, presents it in a child window of the VM's
 * window through a D3D11 flip swap chain (GDI when that fails), and sends
 * the child window's mouse and keyboard back. The guest is the attacker:
 * every message goes through core/fastview.c's checks first, and a refusal
 * ends the connection.
 *
 * Moved from tools/gpup-hcs/gpup_hcs_fastview.c (research runs 12-22 on
 * the owner's host); the measuring parts (marks, latency, statistics)
 * stayed behind.
 *
 * Threads: the receiver (accept, read, apply); the presenter (the newest
 * picture while shown: a present may wait for the display or for a graphics
 * card a game keeps busy, and must not hold up the receiver and through it
 * the guest); the window's (input, cursor shapes, relative mouse). fb is
 * under fv.lock, the swap chain under fv.dx_lock, the socket's sends under
 * fv.send_lock.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host/hcs_win.h"
#include "core/base.h"
#include "core/fastview.h"
#include "core/hcs_doc.h"

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

/* Hyper-V sockets (hvsocket.h, not in every SDK) */
#define FV_AF_HYPERV 34
#define FV_HV_PROTOCOL_RAW 1
typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} FvSockaddrHv;

/* the interfaces' ids, here so no import library is needed */
static const GUID fv_IID_IDXGIDevice = {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID fv_IID_IDXGIFactory2 = {0x50c83a1c, 0xe072, 0x4c48, {0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0}};
static const GUID fv_IID_IDXGIFactory5 = {0x7632e1f5, 0xee65, 0x4dca, {0x87, 0xfd, 0x84, 0xcd, 0x75, 0xf8, 0x83, 0x8d}};
static const GUID fv_IID_IDXGISwapChain2 = {0xa8be2ac4, 0x199f, 0x4946, {0xb3, 0x31, 0x79, 0x59, 0x9f, 0xb9, 0x8d, 0xe7}};
static const GUID fv_IID_ID3D11Texture2D = {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
typedef HRESULT(WINAPI *pD3D11CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT,
                                            UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

#define WM_FV_SHAPE   (WM_APP + 60)   /* lParam: the new HCURSOR */
#define WM_FV_PTRMODE (WM_APP + 61)   /* wParam: the guest hid or clipped its pointer */
#define WM_FV_PTRVIS  (WM_APP + 62)
#define WM_FV_PRESENT (WM_APP + 63)
#define FV_TIMER_PING 1

static struct {
    HWND parent, wnd;
    UINT msg;                       /* posted to parent: wParam HCS_FAST_EV_* */
    int (*key_filter)(UINT m, WPARAM w, LPARAM l);
    GUID vm;
    HANDLE thread, presenter, ev_present;
    SOCKET listener;
    volatile LONG stop;
    CRITICAL_SECTION lock, dx_lock, send_lock;
    FvFb fb;                        /* under lock */
    SOCKET conn;                    /* under send_lock */
    volatile LONG conn_up, cap_up, frames_seen, frames_since_hello, guest_hz, showing, ptr_hidden;
    volatile LONGLONG hello_ms, cap_up_ms, down_since_ms;
    /* the window's thread */
    HCURSOR cursor;
    int guest_rel, rel, rel_released;
    uint32_t buttons;
    int last_x, last_y;
    volatile LONG keys[16];         /* the keys the guest holds down: scan code, + 256 with E0 (any thread) */
    struct {
        HMODULE dll;
        ID3D11Device *dev;
        ID3D11DeviceContext *ctx;
        IDXGISwapChain1 *sc;
        HANDLE waitable;
        int w, h, tearing, ok, failed;
    } dx;
} fv;

/* ---- sending */
static int fv_send(uint32_t type, const void *p, uint32_t n)
{
    struct fv_hdr h = { FV_MAGIC, type, n };
    int ok = 0;
    if (!fv.wnd) return 0;   /* no fast view (a Linux guest) */
    EnterCriticalSection(&fv.send_lock);
    SOCKET s = fv.conn;
    if (s != INVALID_SOCKET)
        ok = send(s, (const char *)&h, sizeof h, 0) == (int)sizeof h && (!n || send(s, (const char *)p, (int)n, 0) == (int)n);
    LeaveCriticalSection(&fv.send_lock);
    return ok;
}

static int fv_recv_all(SOCKET s, void *p, uint32_t n)
{
    char *c = p;
    while (n) {
        int k = recv(s, c, n > (1u << 30) ? (1 << 30) : (int)n, 0);
        if (k <= 0) return 0;
        c += k;
        n -= (uint32_t)k;
    }
    return 1;
}

/* ---- presenting (dx_lock held) */
static void fv_d3d_close(void)
{
    if (fv.dx.sc) IDXGISwapChain1_Release(fv.dx.sc);
    if (fv.dx.ctx) ID3D11DeviceContext_Release(fv.dx.ctx);
    if (fv.dx.dev) ID3D11Device_Release(fv.dx.dev);
    fv.dx.sc = NULL;
    fv.dx.ctx = NULL;
    fv.dx.dev = NULL;
    fv.dx.waitable = NULL;
    fv.dx.ok = 0;
}

/* A swap chain of the guest's size; DXGI stretches it to the window. */
static int fv_d3d_open(int w, int h)
{
    fv_d3d_close();
    if (fv.dx.failed) return 0;
    if (!fv.dx.dll) fv.dx.dll = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    pD3D11CreateDevice create = fv.dx.dll ? (pD3D11CreateDevice)(void (*)(void))GetProcAddress(fv.dx.dll, "D3D11CreateDevice") : NULL;
    HRESULT hr = create ? create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
                                 &fv.dx.dev, NULL, &fv.dx.ctx)
                        : E_NOINTERFACE;
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory2 *f2 = NULL;
    if (SUCCEEDED(hr)) hr = ID3D11Device_QueryInterface(fv.dx.dev, &fv_IID_IDXGIDevice, (void **)&xd);
    if (SUCCEEDED(hr)) hr = IDXGIDevice_GetAdapter(xd, &ad);
    if (SUCCEEDED(hr)) hr = IDXGIAdapter_GetParent(ad, &fv_IID_IDXGIFactory2, (void **)&f2);
    if (SUCCEEDED(hr)) {
        IDXGIFactory5 *f5 = NULL;
        BOOL t = FALSE;
        if (SUCCEEDED(IDXGIFactory2_QueryInterface(f2, &fv_IID_IDXGIFactory5, (void **)&f5))) {
            if (FAILED(IDXGIFactory5_CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &t, sizeof t))) t = FALSE;
            IDXGIFactory5_Release(f5);
        }
        fv.dx.tearing = t != FALSE;
        DXGI_SWAP_CHAIN_DESC1 d;
        memset(&d, 0, sizeof d);
        d.Width = (UINT)w;
        d.Height = (UINT)h;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (fv.dx.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        hr = IDXGIFactory2_CreateSwapChainForHwnd(f2, (IUnknown *)fv.dx.dev, fv.wnd, &d, NULL, NULL, &fv.dx.sc);
        if (SUCCEEDED(hr)) {
            IDXGISwapChain2 *s2 = NULL;
            if (SUCCEEDED(IDXGISwapChain1_QueryInterface(fv.dx.sc, &fv_IID_IDXGISwapChain2, (void **)&s2))) {
                IDXGISwapChain2_SetMaximumFrameLatency(s2, 1);
                fv.dx.waitable = IDXGISwapChain2_GetFrameLatencyWaitableObject(s2);
                IDXGISwapChain2_Release(s2);
            }
            IDXGIFactory2_MakeWindowAssociation(f2, fv.wnd, DXGI_MWA_NO_ALT_ENTER);
        }
    }
    if (f2) IDXGIFactory2_Release(f2);
    if (ad) IDXGIAdapter_Release(ad);
    if (xd) IDXGIDevice_Release(xd);
    if (FAILED(hr)) {
        log_debug("hcs", "hcs fast view: no D3D11 flip swap chain (0x%08lX): drawing with GDI", (unsigned long)hr);
        fv_d3d_close();
        fv.dx.failed = 1;
        return 0;
    }
    log_debug("hcs", "hcs fast view: D3D11 flip swap chain %dx%d%s", w, h, fv.dx.tearing ? ", tearing" : "");
    fv.dx.w = w;
    fv.dx.h = h;
    fv.dx.ok = 1;
    return 1;
}

/* The whole copy into the back buffer (flip discard keeps none), then
 * present; on the presenter's thread. 0: no swap chain (GDI paints). */
static int fv_present(void)
{
    EnterCriticalSection(&fv.dx_lock);
    int ok = 0;
    if (fv.dx.ok) {
        if (fv.dx.waitable) WaitForSingleObject(fv.dx.waitable, 20);
        ID3D11Texture2D *bb = NULL;
        if (SUCCEEDED(IDXGISwapChain1_GetBuffer(fv.dx.sc, 0, &fv_IID_ID3D11Texture2D, (void **)&bb))) {
            EnterCriticalSection(&fv.lock);
            if (fv.fb.px && (int)fv.fb.w == fv.dx.w && (int)fv.fb.h == fv.dx.h)
                ID3D11DeviceContext_UpdateSubresource(fv.dx.ctx, (ID3D11Resource *)bb, 0, NULL, fv.fb.px, fv.fb.w * 4u, 0);
            LeaveCriticalSection(&fv.lock);
            ID3D11Texture2D_Release(bb);
            ok = SUCCEEDED(IDXGISwapChain1_Present(fv.dx.sc, 0, fv.dx.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0));
        }
    }
    LeaveCriticalSection(&fv.dx_lock);
    return ok;
}

static void fv_present_now(void)
{
    if (!fv.showing) return;   /* the boot view (RDP) shows: the copy is kept up to date, nothing presented */
    if (!fv_present()) InvalidateRect(fv.wnd, NULL, FALSE);
}

/* pictures that come while one is presented are merged: the next present
 * shows the newest */
static DWORD WINAPI fv_presenter(void *arg)
{
    (void)arg;
    while (!fv.stop)
        if (WaitForSingleObject(fv.ev_present, 1000) == WAIT_OBJECT_0 && !fv.stop) fv_present_now();
    return 0;
}

static void fv_show_frame(void)
{
    if (fv.presenter) SetEvent(fv.ev_present);
    else fv_present_now();
}

/* ---- messages from the guest (the receiver's thread) */
static int fv_on_hello(const uint8_t *p, uint32_t n)
{
    struct fv_hello h;
    if (!fv_hello_parse(p, n, &h)) return 0;
    /* the same size again (a new capture after a desktop change): the
     * last picture stays until new frames overwrite it */
    EnterCriticalSection(&fv.lock);
    int same = fv.fb.px && fv.fb.w == h.w && fv.fb.h == h.h;
    LeaveCriticalSection(&fv.lock);
    uint8_t *px = same ? NULL : (uint8_t *)calloc((size_t)h.w * h.h, 4);
    if (!same && !px) return 0;
    EnterCriticalSection(&fv.lock);
    if (!same) {
        free(fv.fb.px);
        fv.fb.px = px;
        fv.fb.w = h.w;
        fv.fb.h = h.h;
    }
    LeaveCriticalSection(&fv.lock);
    EnterCriticalSection(&fv.dx_lock);
    if (!fv.dx.ok || fv.dx.w != (int)h.w || fv.dx.h != (int)h.h) fv_d3d_open((int)h.w, (int)h.h);
    LeaveCriticalSection(&fv.dx_lock);
    InterlockedExchange(&fv.guest_hz, (LONG)h.hz);
    InterlockedExchange64(&fv.hello_ms, (LONGLONG)GetTickCount64());
    InterlockedExchange(&fv.frames_since_hello, 0);
    log_debug("hcs", "hcs fast view: the guest's screen is %ux%u at %u Hz (%s)", h.w, h.h, h.hz,
              h.capture == 1 ? "desktop duplication" : "GDI");
    PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_HELLO, 0);
    return 1;
}

static int fv_on_frame(const uint8_t *p, uint32_t n, int bpp)
{
    int nonblack = 0;
    EnterCriticalSection(&fv.lock);
    int ok = fv_frame_apply(&fv.fb, p, n, bpp, NULL, fv.frames_seen ? NULL : &nonblack);
    LeaveCriticalSection(&fv.lock);
    if (!ok) return 0;
    /* the first picture counts when it is not all black (or after 3 s of capture) */
    if (!fv.frames_seen && (nonblack || (ULONGLONG)GetTickCount64() - (ULONGLONG)fv.cap_up_ms > 3000)) {
        InterlockedExchange(&fv.frames_seen, 1);
        PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_STATE, 0);
    }
    InterlockedIncrement(&fv.frames_since_hello);
    fv_show_frame();
    return 1;
}

/* the guest's pointer shape as a cursor */
static int fv_on_shape(const uint8_t *p, uint32_t n)
{
    struct fv_shape s;
    const uint8_t *px;
    if (!fv_shape_parse(p, n, &s, &px)) return 0;
    HCURSOR c = NULL;
    if (s.type == 1) {   /* monochrome: AND mask above XOR mask, 1 bpp */
        size_t bw = (s.w + 15) / 16 * 2;   /* WORD-aligned rows for CreateBitmap */
        uint8_t *m = (uint8_t *)calloc(bw, s.h);
        if (!m) return 1;
        for (uint32_t y = 0; y < s.h; y++) memcpy(m + y * bw, px + (size_t)y * s.pitch, (s.w + 7) / 8);
        HBITMAP mask = CreateBitmap((int)s.w, (int)s.h, 1, 1, m);
        ICONINFO ii = { FALSE, (DWORD)s.hot_x, (DWORD)s.hot_y, mask, NULL };
        if (mask) c = CreateIconIndirect(&ii);
        if (mask) DeleteObject(mask);
        free(m);
    } else {   /* BGRA: alpha (2) or a mask flag (4) */
        BITMAPV5HEADER bh;
        memset(&bh, 0, sizeof bh);
        bh.bV5Size = sizeof bh;
        bh.bV5Width = (LONG)s.w;
        bh.bV5Height = -(LONG)s.h;
        bh.bV5Planes = 1;
        bh.bV5BitCount = 32;
        bh.bV5Compression = BI_BITFIELDS;
        bh.bV5RedMask = 0x00ff0000;
        bh.bV5GreenMask = 0x0000ff00;
        bh.bV5BlueMask = 0x000000ff;
        bh.bV5AlphaMask = 0xff000000;
        void *bits = NULL;
        HDC dc = GetDC(NULL);
        HBITMAP color = CreateDIBSection(dc, (BITMAPINFO *)&bh, DIB_RGB_COLORS, &bits, NULL, 0);
        ReleaseDC(NULL, dc);
        HBITMAP mask = CreateBitmap((int)s.w, (int)s.h, 1, 1, NULL);
        if (color && mask && bits) {
            for (uint32_t y = 0; y < s.h; y++) {
                uint32_t *o = (uint32_t *)bits + (size_t)y * s.w;
                memcpy(o, px + (size_t)y * s.pitch, (size_t)s.w * 4);
                if (s.type == 4)   /* mask flag 0: opaque; 0xFF: XOR with the screen (shown transparent) */
                    for (uint32_t x = 0; x < s.w; x++) o[x] = (o[x] >> 24) ? 0 : (o[x] | 0xff000000u);
            }
            ICONINFO ii = { FALSE, (DWORD)s.hot_x, (DWORD)s.hot_y, mask, color };
            c = CreateIconIndirect(&ii);
        }
        if (color) DeleteObject(color);
        if (mask) DeleteObject(mask);
    }
    if (c && !PostMessageW(fv.wnd, WM_FV_SHAPE, 0, (LPARAM)c)) DestroyIcon(c);
    return 1;
}

static int fv_on_message(uint32_t type, const uint8_t *p, uint32_t n)
{
    switch (type) {
    case FV_HELLO: return fv_on_hello(p, n);
    case FV_FRAME: return fv_on_frame(p, n, 4);
    case FV_FRAME24: return fv_on_frame(p, n, 3);
    case FV_SHAPE: return fv_on_shape(p, n);
    case FV_CAPTURE: {
        struct fv_capture c;
        if (!fv_capture_parse(p, n, &c)) return 0;
        log_debug("hcs", "hcs fast view: the guest's capture is %s (session %u, the %s desktop)", c.up ? "up" : "down",
                  (unsigned)c.session, c.desktop);
        if (c.up) {
            if (!fv.cap_up) InterlockedExchange64(&fv.cap_up_ms, (LONGLONG)GetTickCount64());
            InterlockedExchange(&fv.cap_up, 1);
        } else {   /* the fast view again with the first picture after this */
            if (fv.cap_up) InterlockedExchange64(&fv.down_since_ms, (LONGLONG)GetTickCount64());
            InterlockedExchange(&fv.cap_up, 0);
            InterlockedExchange(&fv.frames_seen, 0);
        }
        PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_STATE, 0);
        return 1;
    }
    case FV_PTRMODE: {
        struct fv_ptrmode m;
        if (!fv_fixed_parse(p, n, &m, sizeof m)) return 0;
        PostMessageW(fv.wnd, WM_FV_PTRMODE, m.relative ? 1 : 0, 0);
        return 1;
    }
    case FV_POINTER: {
        struct fv_pointer pp;
        if (!fv_fixed_parse(p, n, &pp, sizeof pp)) return 0;
        LONG hid = pp.visible ? 0 : 1;
        if (InterlockedExchange(&fv.ptr_hidden, hid) != hid) PostMessageW(fv.wnd, WM_FV_PTRVIS, 0, 0);
        return 1;
    }
    case FV_STATS: {
        char line[257];
        fv_text_clean(p, n, line, sizeof line);
        log_debug("hcs", "hcs fast view: the guest says: %s", line);
        return 1;
    }
    default: return 1;   /* FV_PONG, FV_MARKACK and newer types: read and dropped */
    }
}

static SOCKET fv_listen(void)
{
    SOCKET s = socket(FV_AF_HYPERV, SOCK_STREAM, FV_HV_PROTOCOL_RAW);
    if (s == INVALID_SOCKET) return s;
    FvSockaddrHv a;
    memset(&a, 0, sizeof a);
    a.Family = FV_AF_HYPERV;
    a.VmId = fv.vm;   /* only this VM can connect */
    a.ServiceId.Data1 = HCS_PORT_FAST;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const uint8_t d4[8] = { 0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3 };
    memcpy(a.ServiceId.Data4, d4, 8);
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1)) {
        vlog(LOG_WARN, "-engine hcs: the fast view cannot listen on its Hyper-V socket (error %d): the window shows the boot view only",
             WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

static void fv_serve(SOCKET s)
{
    uint8_t *buf = NULL;
    size_t cap = 0;
    for (;;) {
        struct fv_hdr h;
        if (!fv_recv_all(s, &h, sizeof h) || h.magic != FV_MAGIC) break;
        EnterCriticalSection(&fv.lock);
        uint64_t limit = fv_msg_limit(h.type, fv.fb.w, fv.fb.h);
        LeaveCriticalSection(&fv.lock);
        if (h.len > limit) {
            log_debug("hcs", "hcs fast view: message type %u is too long (%u bytes): disconnecting", (unsigned)h.type, (unsigned)h.len);
            break;
        }
        if (h.len > cap) {
            free(buf);
            buf = (uint8_t *)malloc(h.len);
            cap = buf ? h.len : 0;
            if (!buf) break;
        }
        if (h.len && !fv_recv_all(s, buf, h.len)) break;
        if (!fv_on_message(h.type, buf, h.len)) {
            log_debug("hcs", "hcs fast view: refused message type %u (%u bytes): disconnecting", (unsigned)h.type, (unsigned)h.len);
            break;
        }
    }
    free(buf);
}

static DWORD WINAPI fv_thread(void *arg)
{
    (void)arg;
    while (!fv.stop) {
        SOCKET s = accept(fv.listener, NULL, NULL);
        if (s == INVALID_SOCKET) break;   /* hcs_fast_destroy() closed the listener */
        int big = 8 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
        log_debug("hcs", "hcs fast view: the guest's capture service connected");
        EnterCriticalSection(&fv.send_lock);
        fv.conn = s;
        LeaveCriticalSection(&fv.send_lock);
        InterlockedExchange(&fv.frames_seen, 0);
        InterlockedExchange(&fv.cap_up, 0);
        InterlockedExchange(&fv.conn_up, 1);
        PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_CONNECTED, 0);
        fv_serve(s);
        EnterCriticalSection(&fv.send_lock);
        fv.conn = INVALID_SOCKET;
        LeaveCriticalSection(&fv.send_lock);
        if (fv.cap_up) InterlockedExchange64(&fv.down_since_ms, (LONGLONG)GetTickCount64());
        InterlockedExchange(&fv.cap_up, 0);
        InterlockedExchange(&fv.conn_up, 0);
        closesocket(s);
        PostMessageW(fv.wnd, WM_FV_PTRMODE, 0, 0);   /* no guest: no captured mouse */
        PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_STATE, 0);
        log_debug("hcs", "hcs fast view: the guest's capture service disconnected");
    }
    return 0;
}

/* ---- the window (its own thread) */
static void fv_to_guest(LPARAM lp, int *x, int *y)
{
    RECT r;
    GetClientRect(fv.wnd, &r);
    int cx = (short)LOWORD(lp), cy = (short)HIWORD(lp);
    EnterCriticalSection(&fv.lock);
    int64_t w = fv.fb.w, h = fv.fb.h;
    LeaveCriticalSection(&fv.lock);
    *x = r.right > 0 ? (int)((int64_t)cx * w / r.right) : 0;
    *y = r.bottom > 0 ? (int)((int64_t)cy * h / r.bottom) : 0;
}

static void fv_send_mouse(int x, int y, int wheel)
{
    struct fv_mouse m = { x, y, fv.buttons, wheel };
    fv.last_x = x;
    fv.last_y = y;
    fv_send(FV_MOUSE, &m, sizeof m);
}

static void fv_clip(void)
{
    RECT r;
    GetClientRect(fv.wnd, &r);
    MapWindowPoints(fv.wnd, NULL, (POINT *)&r, 2);
    ClipCursor(&r);
}

static void fv_rel_leave(void)
{
    if (!fv.rel) return;
    ClipCursor(NULL);
    fv.rel = 0;
    PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_MOUSE, 0);
}

/* relative mouse while the guest hides or clips its pointer (a game),
 * the fast view shows and the window is in front */
static void fv_rel_update(void)
{
    int want = fv.guest_rel && fv.showing && !fv.rel_released && GetForegroundWindow() == GetAncestor(fv.wnd, GA_ROOT);
    if (want && !fv.rel) {
        fv_clip();
        fv.rel = 1;
        SetCursor(NULL);
        PostMessageW(fv.parent, fv.msg, HCS_FAST_EV_MOUSE, 0);
    } else if (!want && fv.rel) {
        fv_rel_leave();
    }
}

static LRESULT CALLBACK fv_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    int x, y;
    if ((msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) && fv.key_filter &&
        fv.key_filter(msg, wp, lp))
        return 0;   /* the host key and its chords: the VM window's */
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (!fv.dx.ok) {
            RECT r;
            GetClientRect(h, &r);
            EnterCriticalSection(&fv.lock);
            if (fv.fb.px) {
                BITMAPINFO bi;
                memset(&bi, 0, sizeof bi);
                bi.bmiHeader.biSize = sizeof bi.bmiHeader;
                bi.bmiHeader.biWidth = (LONG)fv.fb.w;
                bi.bmiHeader.biHeight = -(LONG)fv.fb.h;
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                SetStretchBltMode(dc, COLORONCOLOR);
                StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, (int)fv.fb.w, (int)fv.fb.h, fv.fb.px, &bi, DIB_RGB_COLORS, SRCCOPY);
            } else {
                FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
            }
            LeaveCriticalSection(&fv.lock);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
    case WM_MOVE:
        if (fv.rel) fv_clip();
        return 0;
    case WM_FV_PRESENT: fv_show_frame(); return 0;
    case WM_FV_SHAPE: {
        HCURSOR old = fv.cursor;
        POINT pt;
        RECT r;
        fv.cursor = (HCURSOR)lp;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        GetClientRect(h, &r);
        if (PtInRect(&r, pt) && !fv.rel && !fv.ptr_hidden) SetCursor(fv.cursor);
        if (old) DestroyIcon(old);
        return 0;
    }
    case WM_FV_PTRVIS: {
        POINT pt;
        RECT r;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        GetClientRect(h, &r);
        if (fv.showing && !fv.rel && PtInRect(&r, pt))
            SetCursor(fv.ptr_hidden ? NULL : fv.cursor ? fv.cursor : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
        return 0;
    }
    case WM_FV_PTRMODE:
        fv.guest_rel = (int)wp;
        if (!wp) fv.rel_released = 0;
        fv_rel_update();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(fv.rel || fv.ptr_hidden ? NULL : fv.cursor ? fv.cursor : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_TIMER:
        if (wp == FV_TIMER_PING) {   /* the guest service's sign of a live host */
            LARGE_INTEGER c;
            QueryPerformanceCounter(&c);
            struct fv_ping pg = { (uint64_t)c.QuadPart, 0 };
            fv_send(FV_PING, &pg, sizeof pg);
            fv_rel_update();   /* the window went to the back without telling this child */
        }
        return 0;
    case WM_INPUT: {
        if (!fv.rel) break;
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
            (ri.data.mouse.lLastX || ri.data.mouse.lLastY)) {
            struct fv_mouse m = { ri.data.mouse.lLastX, ri.data.mouse.lLastY, fv.buttons, 0 };
            fv_send(FV_MOUSEREL, &m, sizeof m);
        }
        break;   /* DefWindowProc cleans up */
    }
    case WM_MOUSEMOVE:
        if (fv.rel) return 0;   /* raw input carries the moves */
        fv_to_guest(lp, &x, &y);
        fv_send_mouse(x, y, 0);
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN) SetFocus(h);
        fv.buttons = ((wp & MK_LBUTTON) ? 1u : 0) | ((wp & MK_RBUTTON) ? 2u : 0) | ((wp & MK_MBUTTON) ? 4u : 0);
        if (fv.buttons) SetCapture(h);
        else ReleaseCapture();
        if (fv.rel) {   /* buttons in order with the relative moves */
            struct fv_mouse m = { 0, 0, fv.buttons, 0 };
            fv_send(FV_MOUSEREL, &m, sizeof m);
        } else {
            fv_to_guest(lp, &x, &y);
            fv_send_mouse(x, y, 0);
        }
        if (fv.rel_released && fv.guest_rel && msg == WM_LBUTTONDOWN) {   /* a click takes the mouse again */
            fv.rel_released = 0;
            fv_rel_update();
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (fv.rel) {
            struct fv_mouse m = { 0, 0, fv.buttons, GET_WHEEL_DELTA_WPARAM(wp) };
            fv_send(FV_MOUSEREL, &m, sizeof m);
        } else {
            fv_send_mouse(fv.last_x, fv.last_y, GET_WHEEL_DELTA_WPARAM(wp));
        }
        return 0;
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: {
        hcs_fast_key((int)((lp >> 16) & 0xff), (int)((lp >> 24) & 1), msg == WM_KEYUP || msg == WM_SYSKEYUP);
        return 0;   /* Alt and F10 too: no host menu */
    }
    case WM_SYSCHAR: return 0;
    case WM_KILLFOCUS:
        if (fv.buttons) {   /* let go of what the guest thinks is held */
            fv.buttons = 0;
            fv_send_mouse(fv.last_x, fv.last_y, 0);
        }
        /* and the keys: with Alt+Tab, Alt's key-up goes to the other window */
        for (int i = 0; i < 512; i++)
            if (fv.keys[i >> 5] & (LONG)(1u << (i & 31))) hcs_fast_key(i & 0xff, i >> 8, 1);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* ---- the interface (hcs_win.h) */
HWND hcs_fast_create(HWND parent, const GUID *vm, UINT msg, int (*key_filter)(UINT, WPARAM, LPARAM))
{
    memset(&fv, 0, sizeof fv);
    fv.parent = parent;
    fv.msg = msg;
    fv.vm = *vm;
    fv.key_filter = key_filter;
    fv.conn = fv.listener = INVALID_SOCKET;
    InitializeCriticalSection(&fv.lock);
    InitializeCriticalSection(&fv.dx_lock);
    InitializeCriticalSection(&fv.send_lock);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = fv_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"VirtualSlopHcsFast";
    RegisterClassExW(&wc);
    RECT r;
    GetClientRect(parent, &r);
    fv.wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, r.right, r.bottom, parent, NULL,
                             wc.hInstance, NULL);
    if (!fv.wnd) return NULL;
    RAWINPUTDEVICE rid = { 0x01, 0x02, 0, fv.wnd };   /* the mouse, for relative moves */
    RegisterRawInputDevices(&rid, 1, sizeof rid);
    SetTimer(fv.wnd, FV_TIMER_PING, 1000, NULL);
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) return fv.wnd;
    fv.listener = fv_listen();
    fv.ev_present = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (fv.ev_present) fv.presenter = CreateThread(NULL, 0, fv_presenter, NULL, 0, NULL);
    if (fv.listener != INVALID_SOCKET) fv.thread = CreateThread(NULL, 0, fv_thread, NULL, 0, NULL);
    return fv.wnd;
}

void hcs_fast_destroy(void)
{
    if (!fv.wnd && !fv.thread) return;
    InterlockedExchange(&fv.stop, 1);
    if (fv.ev_present) SetEvent(fv.ev_present);
    if (fv.listener != INVALID_SOCKET) closesocket(fv.listener);
    EnterCriticalSection(&fv.send_lock);
    if (fv.conn != INVALID_SOCKET) shutdown(fv.conn, SD_BOTH);
    LeaveCriticalSection(&fv.send_lock);
    int stuck = 0;
    if (fv.thread) {
        stuck = WaitForSingleObject(fv.thread, 3000) != WAIT_OBJECT_0;
        if (stuck) vlog(LOG_WARN, "the fast view: its receiving thread did not end in 3 s: its picture's resources are left to the process's end");
        CloseHandle(fv.thread);
        fv.thread = NULL;
    }
    if (fv.presenter) {   /* the receiver first: it sets the presenter's event */
        if (WaitForSingleObject(fv.presenter, stuck ? 0 : 3000) != WAIT_OBJECT_0) {
            if (!stuck) vlog(LOG_WARN, "the fast view: its presenting thread did not end in 3 s: its picture's resources are left to the process's end");
            stuck = 1;
        }
        CloseHandle(fv.presenter);
        if (!stuck) fv.presenter = NULL;
    }
    if (!stuck && fv.ev_present) {
        CloseHandle(fv.ev_present);
        fv.ev_present = NULL;
    }
    ClipCursor(NULL);
    if (stuck) {   /* it may still hold dx_lock or use the picture: not waited for, nothing freed under it */
        fv.wnd = NULL;
        return;
    }
    EnterCriticalSection(&fv.dx_lock);
    fv_d3d_close();
    LeaveCriticalSection(&fv.dx_lock);
    if (fv.cursor) DestroyIcon(fv.cursor);
    fv.cursor = NULL;
    EnterCriticalSection(&fv.lock);
    free(fv.fb.px);
    fv.fb.px = NULL;
    LeaveCriticalSection(&fv.lock);
    fv.wnd = NULL;   /* destroyed with its parent */
}

void hcs_fast_state(HcsFastState *s)
{
    memset(s, 0, sizeof *s);
    s->conn_up = fv.conn_up != 0;
    s->cap_up = fv.cap_up != 0;
    s->frames_seen = fv.frames_seen != 0;
    s->frames_since_hello = fv.frames_since_hello;
    s->hello_ms = (ULONGLONG)fv.hello_ms;
    s->down_since_ms = (ULONGLONG)fv.down_since_ms;
    s->hz = fv.guest_hz;
    s->mouse_captured = fv.rel;
}

void hcs_fast_show(int on)
{
    InterlockedExchange(&fv.showing, on ? 1 : 0);
    if (!fv.wnd) return;
    if (on) PostMessageW(fv.wnd, WM_FV_PRESENT, 0, 0);
    fv_rel_update();
}

int hcs_fast_view(int rdp)
{
    struct fv_view v = { rdp ? 1u : 0u, 0 };
    return fv_send(FV_VIEW, &v, sizeof v);
}

int hcs_fast_action(unsigned what)
{
    struct fv_action a = { what, 0 };
    return fv_send(FV_ACTION, &a, sizeof a);
}

int hcs_fast_key(int sc, int ext, int up)
{
    struct fv_key k = { (uint32_t)(sc & 0xff), (up ? 1u : 0) | (ext ? 2u : 0) };
    int i = (sc & 0xff) | (ext ? 256 : 0);
    if (up) InterlockedAnd(&fv.keys[i >> 5], ~(LONG)(1u << (i & 31)));
    else InterlockedOr(&fv.keys[i >> 5], (LONG)(1u << (i & 31)));
    return fv_send(FV_KEY, &k, sizeof k);
}

/* UTF-16 to the guest to type, 120 characters a message (the guest's limit) */
int hcs_fast_text(const wchar_t *t, size_t n)
{
    int ok = 1;
    while (n && ok) {
        size_t k = n > 120 ? 120 : n;
        uint8_t b[240];
        for (size_t i = 0; i < k; i++) {
            b[2 * i] = (uint8_t)(t[i] & 0xff);
            b[2 * i + 1] = (uint8_t)(t[i] >> 8);
        }
        ok = fv_send(FV_TEXT, b, (uint32_t)(2 * k));
        t += k;
        n -= k;
    }
    return ok;
}

void hcs_fast_release_mouse(void)
{
    if (!fv.rel) return;
    fv.rel_released = 1;
    fv_rel_leave();
}

uint32_t *hcs_fast_picture(int *w, int *h)
{
    uint32_t *px = NULL;
    if (!fv.wnd) return NULL;
    EnterCriticalSection(&fv.lock);
    if (fv.fb.px && (px = (uint32_t *)malloc((size_t)fv.fb.w * fv.fb.h * 4)) != NULL) {
        memcpy(px, fv.fb.px, (size_t)fv.fb.w * fv.fb.h * 4);
        *w = (int)fv.fb.w;
        *h = (int)fv.fb.h;
    }
    LeaveCriticalSection(&fv.lock);
    return px;
}
