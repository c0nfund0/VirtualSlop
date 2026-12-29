// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * gpup_hcs_fastview - the host half of the fast display path (Option C
 * step 5c, docs/GPUP_PLAN.md 5.15): a window that shows the frames
 * vslop-screen.exe sends from the guest over an HvSocket (service port
 * 50125, fastview_proto.h), and sends the window's mouse and keyboard
 * back. No RDP, no driver.
 * Run 13 (GPUP_PLAN 5.19): one window. With --rdp-pipe it starts the RDP
 * basic-session viewer (gpup_hcs_view --embed) as a child filling this
 * window, shown from boot and whenever the fast stream is down; once the
 * stream is up (frames or the guest's once-a-second line within 3 s) the
 * window shows the fast view. Ctrl+Alt+F or the window menu switches by
 * hand (the menu also has "Automatic"). When the guest says the pointer is
 * hidden or clipped by a full-screen program (FV_PTRMODE), the window
 * captures the mouse (clipped, hidden, raw input) and sends relative moves
 * until the guest shows the pointer again or Ctrl+Alt releases it.
 *
 * The guest is untrusted: every message length and rectangle is checked
 * against the size the guest announced (at most 7680x4320).
 *
 * usage: gpup_hcs_fastview --vmid GUID [--name TEXT] [--parent PID]
 *            [--measure FILE] [--tcp PORT] [--present d3d|gdi] [--automark MS]
 *            [--rdp-pipe \\.\pipe\NAME.BasicSession --rdp-res WxH]
 *   --rdp-pipe the one window: RDP as above (VSLOP_VIEW_FLAGS passed on);
 *              the viewer measures into view-measure.txt next to --measure
 *   --vmid     the compute system's id (gpup_hcs_probe passes it); the VM's
 *              document lists port 50125 in its HvSocket ServiceTable
 *   --measure  a line per second: frames/s, MB/s, latency from the guest's
 *              present to arrival here (clocks aligned with ping/pong),
 *              round trip, paints/s; frame gaps over 50 ms; the guest's
 *              own lines
 *   --tcp      listen on 127.0.0.1:PORT instead (tests under Wine)
 *   --present  d3d (default): a flip-model swap chain of the guest's size,
 *              stretched by DXGI, presented on the receiving thread as soon
 *              as a frame is in (tearing allowed when the system has it,
 *              frame latency 1); gdi: StretchDIBits in WM_PAINT (run 9)
 *   --mouse-focus  run 21 (an A/B for the duplication losses): pointer
 *                  moves go to the guest only while this window is in
 *                  front (clicks, keys and the relative mode as before)
 *   --automark MS  also a mark every MS ms without input: with something
 *              moving in the guest it gives mark -> next frame hands-off
 * Input to picture: after each click or key press the window sends a mark;
 * the guest answers when it has replayed the input and tags the first
 * frame presented after it, so the log has, per second: input -> replayed
 * in the guest, input -> that frame arrived, input -> presented here.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -municode -mwindows -s \
 *            -o build/gpup_hcs_fastview.exe tools/gpup-hcs/gpup_hcs_fastview.c \
 *            -lws2_32 -lgdi32 -luser32 -lshell32 -lole32 -ld3d11 -ldxgi -luuid
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../../src/core/fastview_proto.h"

#define AF_HYPERV_ 34
#define HV_PROTOCOL_RAW_ 1
typedef struct {
    USHORT Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} SOCKADDR_HV_;

#define WM_APP_HELLO (WM_APP + 1)
#define WM_APP_SHAPE (WM_APP + 2)
#define WM_APP_PTRMODE (WM_APP + 3)
#define WM_APP_TOGGLE (WM_APP + 4)
#define WM_APP_RELEASE (WM_APP + 5)
#define WM_APP_PRESENT (WM_APP + 6)
#define IDM_AUTO 0x110
#define IDM_FAST 0x120
#define IDM_RDP 0x130

static HWND g_wnd;
static FILE *g_log;
static CRITICAL_SECTION g_lock; /* the frame buffer, sizes, cursor */
static CRITICAL_SECTION g_send_lock;
static SOCKET g_conn = INVALID_SOCKET;
static unsigned char *g_fb; /* BGRA, g_w x g_h */
static int g_w, g_h;
static HCURSOR g_cursor; /* the guest's pointer shape, shown over the window */
static HANDLE g_parent;
static double g_host_freq, g_guest_freq;
static double g_offset_us; /* host_us = guest_us + offset */
static double g_best_rtt_us = 1e30;
static int g_have_offset;
static struct {
    unsigned frames, paints, rects, gaps;
    unsigned long long bytes;
    double lat_sum, lat_max, rtt;
    unsigned lat_n;
    uint64_t recv_t, apply_t, present_t; /* QPC ticks: frame payload in, into the buffer, presented */
} st;
/* run 13: the one window */
static const wchar_t *g_rdp_pipe, *g_rdp_res = L"1600x900", *g_name = L"VM", *g_measure;
static HWND g_rdp;          /* the viewer's window, a child of ours */
static HANDLE g_rdp_proc;   /* its process */
static int g_rdp_starts;
static ULONGLONG g_rdp_next;
static volatile LONG g_mode = -1; /* 0 RDP shown, 1 fast view shown */
static int g_manual;              /* 0 automatic, 1 fast view, 2 RDP */
static volatile LONG g_conn_up, g_frames_seen;
static volatile LONG g_cap_up;              /* run 15: the guest's capture works (FV_CAPTURE) */
static volatile ULONGLONG g_down_since_ms;  /* when the capture or the connection went down */
static volatile ULONGLONG g_cap_up_ms;      /* run 16: when the capture came up */
static ULONGLONG g_pend_ms;                 /* run 16: a switch waiting for its side's picture */
/* run 21: back to the fast view, the band stays until the guest's new
 * capture (a HELLO after the request) gives frames: 2 within 0.3 s of it,
 * or one that lasted 1.2 s (no loss storm), 3 s at most */
static volatile ULONGLONG g_fast_req_ms, g_hello_ms, g_rdp_fresh_ms;
static volatile LONG g_frames_since_hello;
static int g_mouse_focus;
/* run 22: the guest hid its pointer (FV_POINTER visible 0): no host cursor
 * over the fast view either (typing, games), one pointer on screen */
static volatile LONG g_ptr_hidden = -1;
#define WM_APP_PTRVIS (WM_APP + 33)
#define WM_APP_RDPFRESH (WM_APP + 31) /* from gpup_hcs_view: RDP has a new picture (wParam 1 size, 2 pixels) */
#define WM_APP_WATCH (WM_APP + 32)    /* to gpup_hcs_view: watch your picture for a change */
static int g_ever_fast;                     /* run 16: the fast view was shown once */
static volatile LONG g_guest_hz;            /* run 16: the guest output's rate (title) */
static const wchar_t *g_msg;                /* run 16: a short message after a switch ... */
static ULONGLONG g_msg_until;               /* ... until then */
static volatile ULONGLONG g_last_msg_ms;
static CRITICAL_SECTION g_dx_lock;
/* relative mouse */
static int g_guest_rel, g_rel, g_rel_released;
static double g_last_frame_us;
static void logf_(const char *fmt, ...);
static double host_us(uint64_t t);
static uint64_t qpc(void);

static struct { /* input marks, per second */
    unsigned n, acks, arrived, done;
    double guest_sum, arr_sum, arr_min, arr_max, pres_sum, pres_min, pres_max;
} mk;
#define MARKS 256
static uint64_t g_mark_t[MARKS]; /* host QPC of mark id % MARKS */
static uint32_t g_mark_next = 1;
static volatile LONG g_pending_mark; /* GDI mode: the mark to finish at the next paint */

/* ---- D3D11 presenting ---- */
static int g_use_d3d = 1;
static int g_automark; /* ms between marks without input, 0 = off */
static struct {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain1 *sc;
    int w, h, tearing, ok;
    HANDLE waitable;
} dx;

static void d3d_close(void)
{
    if (dx.sc)
        IDXGISwapChain1_Release(dx.sc);
    if (dx.ctx)
        ID3D11DeviceContext_Release(dx.ctx);
    if (dx.dev)
        ID3D11Device_Release(dx.dev);
    memset(&dx, 0, sizeof dx);
}

/* a swap chain of the guest's size, DXGI stretches it to the window */
static int d3d_open(int w, int h)
{
    d3d_close();
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   NULL, 0, D3D11_SDK_VERSION, &dx.dev, NULL, &dx.ctx);
    IDXGIDevice *xd = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory2 *f2 = NULL;
    if (SUCCEEDED(hr))
        hr = ID3D11Device_QueryInterface(dx.dev, &IID_IDXGIDevice, (void **)&xd);
    if (SUCCEEDED(hr))
        hr = IDXGIDevice_GetAdapter(xd, &ad);
    if (SUCCEEDED(hr))
        hr = IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&f2);
    if (SUCCEEDED(hr)) {
        IDXGIFactory5 *f5 = NULL;
        BOOL t = FALSE;
        if (SUCCEEDED(IDXGIFactory2_QueryInterface(f2, &IID_IDXGIFactory5, (void **)&f5))) {
            if (FAILED(IDXGIFactory5_CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &t,
                                                         sizeof t)))
                t = FALSE;
            IDXGIFactory5_Release(f5);
        }
        dx.tearing = t != FALSE;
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
        d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                  (dx.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        hr = IDXGIFactory2_CreateSwapChainForHwnd(f2, (IUnknown *)dx.dev, g_wnd, &d, NULL, NULL, &dx.sc);
        if (SUCCEEDED(hr)) {
            IDXGISwapChain2 *s2 = NULL;
            if (SUCCEEDED(IDXGISwapChain1_QueryInterface(dx.sc, &IID_IDXGISwapChain2, (void **)&s2))) {
                IDXGISwapChain2_SetMaximumFrameLatency(s2, 1);
                dx.waitable = IDXGISwapChain2_GetFrameLatencyWaitableObject(s2);
                IDXGISwapChain2_Release(s2);
            }
            IDXGIFactory2_MakeWindowAssociation(f2, g_wnd, DXGI_MWA_NO_ALT_ENTER);
        }
    }
    if (f2)
        IDXGIFactory2_Release(f2);
    if (ad)
        IDXGIAdapter_Release(ad);
    if (xd)
        IDXGIDevice_Release(xd);
    logf_("present: d3d11 flip swap chain %dx%d%s: 0x%08lX\n", w, h, dx.tearing ? ", tearing" : "",
          (unsigned long)hr);
    if (FAILED(hr)) {
        d3d_close();
        return 0;
    }
    dx.w = w;
    dx.h = h;
    dx.ok = 1;
    return 1;
}

/* the whole frame buffer into the back buffer (flip discard keeps none),
 * then present at once; called on the receiving thread */
static int d3d_present_locked(void);
static int d3d_present(void)
{
    uint64_t t = qpc();
    EnterCriticalSection(&g_dx_lock);
    int ok = d3d_present_locked();
    LeaveCriticalSection(&g_dx_lock);
    st.present_t += qpc() - t;
    return ok;
}

static int d3d_present_locked(void)
{
    if (!dx.ok)
        return 0;
    if (dx.waitable)
        WaitForSingleObject(dx.waitable, 20);
    ID3D11Texture2D *bb = NULL;
    if (FAILED(IDXGISwapChain1_GetBuffer(dx.sc, 0, &IID_ID3D11Texture2D, (void **)&bb)))
        return 0;
    EnterCriticalSection(&g_lock);
    if (g_fb && g_w == dx.w && g_h == dx.h)
        ID3D11DeviceContext_UpdateSubresource(dx.ctx, (ID3D11Resource *)bb, 0, NULL, g_fb,
                                              (UINT)g_w * 4, 0);
    LeaveCriticalSection(&g_lock);
    ID3D11Texture2D_Release(bb);
    HRESULT hr = IDXGISwapChain1_Present(dx.sc, 0, dx.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    st.paints++;
    return SUCCEEDED(hr);
}

static void mark_presented(uint32_t id, double t_us)
{
    if (!id)
        return;
    double d = t_us - host_us(g_mark_t[id % MARKS]);
    if (d < 0 || d > 5e6)
        return;
    mk.done++;
    mk.pres_sum += d;
    if (!mk.pres_min || d < mk.pres_min)
        mk.pres_min = d;
    if (d > mk.pres_max)
        mk.pres_max = d;
}

static void logf_(const char *fmt, ...)
{
    if (!g_log)
        return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02u:%02u:%02u.%03u ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
}

static uint64_t qpc(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
}
static double host_us(uint64_t t) { return (double)t * 1e6 / g_host_freq; }

static int send_msg(uint32_t type, const void *p, uint32_t n)
{
    struct fv_hdr h = {FV_MAGIC, type, n};
    int ok = 0;
    EnterCriticalSection(&g_send_lock);
    SOCKET s = g_conn;
    if (s != INVALID_SOCKET)
        ok = send(s, (const char *)&h, sizeof h, 0) == (int)sizeof h &&
             (!n || send(s, (const char *)p, (int)n, 0) == (int)n);
    LeaveCriticalSection(&g_send_lock);
    return ok;
}

static int recv_all(SOCKET s, void *p, uint32_t n)
{
    char *c = p;
    while (n) {
        int k = recv(s, c, n > (1u << 30) ? (1 << 30) : (int)n, 0);
        if (k <= 0)
            return 0;
        c += k;
        n -= (uint32_t)k;
    }
    return 1;
}

/* ---- messages from the guest ---- */
static int on_hello(const unsigned char *p, uint32_t n)
{
    struct fv_hello h;
    if (n != sizeof h)
        return 0;
    memcpy(&h, p, sizeof h);
    if (h.w < 1 || h.h < 1 || h.w > FV_MAX_W || h.h > FV_MAX_H || !h.qpc_freq)
        return 0;
    /* run 17: the same size again (a new capture thread after a desktop
     * change): the last picture stays until the new frames overwrite it */
    int same = g_fb && g_w == (int)h.w && g_h == (int)h.h;
    unsigned char *fb = same ? NULL : calloc((size_t)h.w * h.h, 4);
    if (!same && !fb)
        return 0;
    EnterCriticalSection(&g_lock);
    if (!same) {
        free(g_fb);
        g_fb = fb;
    }
    g_w = (int)h.w;
    g_h = (int)h.h;
    g_guest_freq = (double)h.qpc_freq;
    LeaveCriticalSection(&g_lock);
    EnterCriticalSection(&g_dx_lock);
    if (g_use_d3d && (!dx.ok || dx.w != (int)h.w || dx.h != (int)h.h) && !d3d_open((int)h.w, (int)h.h)) {
        g_use_d3d = 0;
        logf_("present: falling back to GDI\n");
    }
    LeaveCriticalSection(&g_dx_lock);
    InterlockedExchange(&g_guest_hz, (LONG)h.hz);
    logf_("guest: %ux%u at %u Hz, capture %s\n", h.w, h.h, h.hz,
          h.capture == 1 ? "desktop duplication" : h.capture == 2 ? "GDI" : "?");
    g_hello_ms = GetTickCount64();
    InterlockedExchange(&g_frames_since_hello, 0);
    PostMessageW(g_wnd, WM_APP_HELLO, 0, 0);
    return 1;
}

static int on_frame(const unsigned char *p, uint32_t n, int bpp)
{
    uint64_t t_in = qpc();
    struct fv_frame f;
    if (n < sizeof f)
        return 0;
    memcpy(&f, p, sizeof f);
    if (f.nrects > FV_MAX_RECTS)
        return 0;
    uint64_t now = qpc();
    size_t off = sizeof f;
    EnterCriticalSection(&g_lock);
    int ok = g_fb != NULL;
    int want_px = !g_frames_seen; /* run 16: the first frame counts only when not all black */
    unsigned any = 0;
    for (uint32_t i = 0; ok && i < f.nrects; i++) {
        struct fv_rect r;
        if (n - off < sizeof r) {
            ok = 0;
            break;
        }
        memcpy(&r, p + off, sizeof r);
        off += sizeof r;
        if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || (int64_t)r.x + r.w > g_w ||
            (int64_t)r.y + r.h > g_h) {
            ok = 0;
            break;
        }
        size_t bytes = (size_t)r.w * (size_t)r.h * (size_t)bpp;
        if (n - off < bytes) {
            ok = 0;
            break;
        }
        for (int row = 0; row < r.h; row++) {
            unsigned char *d = g_fb + ((size_t)(r.y + row) * (size_t)g_w + (size_t)r.x) * 4;
            const unsigned char *q = p + off + (size_t)row * (size_t)r.w * (size_t)bpp;
            if (want_px && !any)
                for (size_t k = 0; k < (size_t)r.w * (size_t)bpp; k += 7)
                    any |= q[k];
            if (bpp == 4) {
                memcpy(d, q, (size_t)r.w * 4);
            } else {
                for (int c = 0; c < r.w; c++, d += 4, q += 3) {
                    d[0] = q[0];
                    d[1] = q[1];
                    d[2] = q[2];
                    d[3] = 0xff;
                }
            }
        }
        off += bytes;
    }
    double gfreq = g_guest_freq;
    LeaveCriticalSection(&g_lock);
    st.apply_t += qpc() - t_in;
    if (!ok || off != n)
        return 0;
    if (!want_px || any || GetTickCount64() - g_cap_up_ms > 3000)
        InterlockedExchange(&g_frames_seen, 1);
    InterlockedIncrement(&g_frames_since_hello);
    double t = host_us(now);
    if (f.mark) {
        double d = t - host_us(g_mark_t[f.mark % MARKS]);
        if (d >= 0 && d < 5e6) {
            mk.arrived++;
            mk.arr_sum += d;
            if (!mk.arr_min || d < mk.arr_min)
                mk.arr_min = d;
            if (d > mk.arr_max)
                mk.arr_max = d;
        }
    }
    if (g_mode == 0) {
        /* RDP shown: the buffer is kept up to date, nothing presented */
    } else if (dx.ok) {
        d3d_present();
        mark_presented(f.mark, host_us(qpc()));
    } else {
        if (f.mark)
            InterlockedExchange(&g_pending_mark, (LONG)f.mark);
        InvalidateRect(g_wnd, NULL, FALSE);
    }
    st.frames++;
    st.rects += f.nrects;
    st.bytes += n;
    if (g_last_frame_us && t - g_last_frame_us > 50000.0) {
        st.gaps++;
        logf_("gap %.0f ms between frames\n", (t - g_last_frame_us) / 1000.0);
    }
    g_last_frame_us = t;
    if (g_have_offset && gfreq > 0) {
        double lat = t - ((double)f.present_t * 1e6 / gfreq + g_offset_us);
        st.lat_sum += lat;
        st.lat_n++;
        if (lat > st.lat_max)
            st.lat_max = lat;
    }
    return 1;
}

/* the guest's pointer shape as a cursor (DXGI shape types 1, 2, 4) */
static int on_shape(const unsigned char *p, uint32_t n)
{
    struct fv_shape s;
    if (n < sizeof s)
        return 0;
    memcpy(&s, p, sizeof s);
    const unsigned char *px = p + sizeof s;
    if (s.w < 1 || s.w > 256 || s.h < 1 || s.h > 512 || (uint64_t)s.pitch * s.h != n - sizeof s)
        return 0;
    HCURSOR c = NULL;
    if (s.type == 1) { /* monochrome: AND mask above XOR mask, 1 bpp */
        if (s.h % 2 || s.pitch < (s.w + 7) / 8)
            return 0;
        int bw = (int)((s.w + 15) / 16 * 2); /* WORD-aligned rows for CreateBitmap */
        unsigned char *m = calloc((size_t)bw, s.h);
        if (!m)
            return 0;
        for (uint32_t y = 0; y < s.h; y++)
            memcpy(m + (size_t)y * bw, px + (size_t)y * s.pitch, (s.w + 7) / 8);
        HBITMAP mask = CreateBitmap((int)s.w, (int)s.h, 1, 1, m);
        ICONINFO ii = {FALSE, (DWORD)s.hot_x, (DWORD)s.hot_y, mask, NULL};
        c = CreateIconIndirect(&ii);
        DeleteObject(mask);
        free(m);
    } else if (s.type == 2 || s.type == 4) { /* BGRA, alpha (2) or a mask flag (4) */
        if (s.pitch < s.w * 4)
            return 0;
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
        if (color && mask) {
            for (uint32_t y = 0; y < s.h; y++) {
                uint32_t *o = (uint32_t *)bits + (size_t)y * s.w;
                memcpy(o, px + (size_t)y * s.pitch, (size_t)s.w * 4);
                if (s.type == 4) /* mask flag 0: opaque; 0xFF: XOR with the screen (dropped) */
                    for (uint32_t x = 0; x < s.w; x++)
                        o[x] = (o[x] >> 24) ? 0 : (o[x] | 0xff000000u);
            }
            ICONINFO ii = {FALSE, (DWORD)s.hot_x, (DWORD)s.hot_y, mask, color};
            c = CreateIconIndirect(&ii);
        }
        if (color)
            DeleteObject(color);
        if (mask)
            DeleteObject(mask);
    }
    if (c)
        PostMessageW(g_wnd, WM_APP_SHAPE, 0, (LPARAM)c);
    return 1;
}

static void on_pong(const unsigned char *p, uint32_t n)
{
    struct fv_ping pg;
    if (n != sizeof pg || g_guest_freq <= 0)
        return;
    memcpy(&pg, p, sizeof pg);
    double t1 = host_us(pg.host_t), t3 = host_us(qpc());
    double rtt = t3 - t1;
    if (rtt < 0 || rtt > 5e6)
        return;
    st.rtt = rtt;
    /* the guest answered somewhere in the round trip: assume the middle;
     * keep the estimate from the shortest round trip, refreshed slowly */
    g_best_rtt_us *= 1.02;
    if (rtt <= g_best_rtt_us) {
        g_best_rtt_us = rtt;
        g_offset_us = (t1 + t3) / 2.0 - (double)pg.guest_t * 1e6 / g_guest_freq;
        g_have_offset = 1;
    }
}

static DWORD WINAPI ping_thread(void *arg)
{
    (void)arg;
    while (g_conn != INVALID_SOCKET) {
        struct fv_ping p = {qpc(), 0};
        send_msg(FV_PING, &p, sizeof p);
        Sleep(250);
    }
    return 0;
}

static SOCKET listen_socket(const GUID *vm, int tcp_port)
{
    SOCKET s;
    if (tcp_port) {
        struct sockaddr_in in;
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        memset(&in, 0, sizeof in);
        in.sin_family = AF_INET;
        in.sin_port = htons((u_short)tcp_port);
        in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&in, sizeof in) || listen(s, 1))
            return INVALID_SOCKET;
        return s;
    }
    s = socket(AF_HYPERV_, SOCK_STREAM, HV_PROTOCOL_RAW_);
    if (s == INVALID_SOCKET)
        return s;
    SOCKADDR_HV_ a;
    memset(&a, 0, sizeof a);
    a.Family = AF_HYPERV_;
    a.VmId = *vm;
    a.ServiceId.Data1 = FV_PORT;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const unsigned char d4[8] = {0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3};
    memcpy(a.ServiceId.Data4, d4, 8);
    if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1)) {
        logf_("bind/listen on port %u: %d\n", FV_PORT, WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

struct rx_args {
    GUID vm;
    int tcp;
};

static DWORD WINAPI rx_thread(void *arg)
{
    struct rx_args *a = arg;
    SOCKET ls = listen_socket(&a->vm, a->tcp);
    if (ls == INVALID_SOCKET) {
        logf_("cannot listen (error %d)\n", WSAGetLastError());
        return 1;
    }
    logf_("listening on port %u%s\n", FV_PORT, a->tcp ? " (TCP test)" : "");
    unsigned char *buf = NULL;
    size_t cap = 0;
    for (;;) {
        SOCKET s = accept(ls, NULL, NULL);
        if (s == INVALID_SOCKET)
            break;
        int big = 8 << 20;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&big, sizeof big);
        if (a->tcp) {
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
        }
        logf_("guest connected\n");
        g_have_offset = 0;
        g_best_rtt_us = 1e30;
        g_last_frame_us = 0;
        EnterCriticalSection(&g_send_lock);
        g_conn = s;
        LeaveCriticalSection(&g_send_lock);
        g_frames_seen = 0;
        g_last_msg_ms = GetTickCount64();
        InterlockedExchange(&g_cap_up, 0);
        InterlockedExchange(&g_conn_up, 1);
        {
            struct fv_view v = {g_manual == 2 ? 1u : 0u, 0};
            send_msg(FV_VIEW, &v, sizeof v);
        }
        HANDLE pt = CreateThread(NULL, 0, ping_thread, NULL, 0, NULL);
        for (;;) {
            struct fv_hdr h;
            if (!recv_all(s, &h, sizeof h) || h.magic != FV_MAGIC) {
                logf_("connection ended or bad header\n");
                break;
            }
            /* the most a message may carry: a full frame of the announced size */
            uint64_t limit = h.type == FV_FRAME || h.type == FV_FRAME24
                                 ? sizeof(struct fv_frame) + (uint64_t)FV_MAX_RECTS * sizeof(struct fv_rect) +
                                       (uint64_t)g_w * g_h * 4
                             : h.type == FV_SHAPE ? sizeof(struct fv_shape) + FV_MAX_SHAPE
                                                  : 4096;
            if (h.len > limit) {
                logf_("message type %u too long (%u)\n", h.type, h.len);
                break;
            }
            if (h.len > cap) {
                free(buf);
                buf = malloc(h.len);
                cap = buf ? h.len : 0;
                if (!buf)
                    break;
            }
            uint64_t t_rx = qpc();
            if (h.len && !recv_all(s, buf, h.len))
                break;
            if (h.type == FV_FRAME || h.type == FV_FRAME24)
                st.recv_t += qpc() - t_rx;
            g_last_msg_ms = GetTickCount64();
            int ok = 1;
            switch (h.type) {
            case FV_HELLO:
                ok = on_hello(buf, h.len);
                break;
            case FV_FRAME:
                ok = on_frame(buf, h.len, 4);
                break;
            case FV_FRAME24:
                ok = on_frame(buf, h.len, 3);
                break;
            case FV_CAPTURE:
                if (h.len == sizeof(struct fv_capture)) {
                    struct fv_capture c;
                    memcpy(&c, buf, sizeof c);
                    c.desktop[31] = 0;
                    for (int i = 0; c.desktop[i]; i++)
                        if (c.desktop[i] < 32 || c.desktop[i] > 126)
                            c.desktop[i] = '?';
                    logf_("guest capture %s (session %u, %s desktop)\n", c.up ? "up" : "down", c.session, c.desktop);
                    if (c.up) {
                        if (!g_cap_up)
                            g_cap_up_ms = GetTickCount64();
                        InterlockedExchange(&g_cap_up, 1);
                    } else { /* the fast view again with the first frame after this */
                        if (g_cap_up)
                            g_down_since_ms = GetTickCount64();
                        InterlockedExchange(&g_cap_up, 0);
                        g_frames_seen = 0;
                    }
                }
                break;
            case FV_PTRMODE:
                if (h.len == sizeof(struct fv_ptrmode)) {
                    struct fv_ptrmode m;
                    memcpy(&m, buf, sizeof m);
                    PostMessageW(g_wnd, WM_APP_PTRMODE, m.relative ? 1 : 0, (LPARAM)m.why);
                }
                break;
            case FV_SHAPE:
                ok = on_shape(buf, h.len);
                break;
            case FV_PONG:
                on_pong(buf, h.len);
                break;
            case FV_MARKACK:
                if (h.len == sizeof(struct fv_markack) && g_have_offset && g_guest_freq > 0) {
                    struct fv_markack a;
                    memcpy(&a, buf, sizeof a);
                    double d = (double)a.guest_t * 1e6 / g_guest_freq + g_offset_us -
                               host_us(g_mark_t[a.id % MARKS]);
                    if (d > -5e3 && d < 5e6) {
                        mk.acks++;
                        mk.guest_sum += d;
                    }
                }
                break;
            case FV_STATS: {
                char line[257];
                uint32_t k = h.len < 256 ? h.len : 256;
                for (uint32_t i = 0; i < k; i++)
                    line[i] = (buf[i] >= 32 && buf[i] < 127) ? (char)buf[i] : '?';
                line[k] = 0;
                logf_("guest: %s\n", line);
                break;
            }
            case FV_POINTER:
                if (h.len == sizeof(struct fv_pointer)) {
                    struct fv_pointer pp;
                    memcpy(&pp, buf, sizeof pp);
                    LONG hid = pp.visible ? 0 : 1;
                    if (InterlockedExchange(&g_ptr_hidden, hid) != hid)
                        PostMessageW(g_wnd, WM_APP_PTRVIS, 0, 0);
                }
                break;
            default: /* unknown */
                break;
            }
            if (!ok) {
                logf_("bad message type %u (%u bytes): disconnecting\n", h.type, h.len);
                break;
            }
        }
        EnterCriticalSection(&g_send_lock);
        g_conn = INVALID_SOCKET;
        LeaveCriticalSection(&g_send_lock);
        if (g_cap_up)
            g_down_since_ms = GetTickCount64();
        InterlockedExchange(&g_cap_up, 0);
        InterlockedExchange(&g_conn_up, 0);
        PostMessageW(g_wnd, WM_APP_PTRMODE, 0, 0); /* no guest: no captured mouse */
        closesocket(s);
        if (pt) {
            WaitForSingleObject(pt, 1000);
            CloseHandle(pt);
        }
    }
    return 0;
}

/* ---- window ---- */
static void to_guest(LPARAM lp, int *x, int *y)
{
    RECT r;
    GetClientRect(g_wnd, &r);
    int cx = (short)LOWORD(lp), cy = (short)HIWORD(lp);
    *x = r.right > 0 ? (int)((int64_t)cx * g_w / r.right) : 0;
    *y = r.bottom > 0 ? (int)((int64_t)cy * g_h / r.bottom) : 0;
}

static uint32_t g_buttons;
static int g_last_x, g_last_y;

static void send_mark(void)
{
    struct fv_mark m = {g_mark_next, 0, qpc()};
    g_mark_t[m.id % MARKS] = m.host_t;
    if (++g_mark_next == 0)
        g_mark_next = 1;
    mk.n++;
    send_msg(FV_MARK, &m, sizeof m);
}

static void send_mouse(int x, int y, int wheel)
{
    struct fv_mouse m = {x, y, g_buttons, wheel};
    g_last_x = x;
    g_last_y = y;
    send_msg(FV_MOUSE, &m, sizeof m);
}

/* ---- run 16: the switching message, a band over the (dimmed) picture ----
 * Two owned layered popups over the client area (above the fast view and
 * the RDP child alike): a dark veil and a centred band with the text in the
 * system's message font. Click-through, never activated. */
static HWND g_ov_dim, g_ov_band;
static wchar_t g_ov_text[160];
static int g_ov_mode; /* 0 hidden, 1 band low, no veil, 2 band centred over the veil */
static HFONT g_ov_font;

static LRESULT CALLBACK ov_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        if (h == g_ov_band) {
            HBRUSH b = CreateSolidBrush(RGB(36, 36, 40));
            FillRect(dc, &r, b);
            DeleteObject(b);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            HGDIOBJ old = SelectObject(dc, g_ov_font);
            DrawTextW(dc, g_ov_text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, old);
        } else {
            FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_NCHITTEST)
        return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE)
        return MA_NOACTIVATE;
    return DefWindowProcW(h, msg, wp, lp);
}

static void ov_place(void)
{
    if (!g_ov_band || !g_ov_mode)
        return;
    RECT c;
    GetClientRect(g_wnd, &c);
    MapWindowPoints(g_wnd, NULL, (POINT *)&c, 2);
    HDC dc = GetDC(g_ov_band);
    HGDIOBJ old = SelectObject(dc, g_ov_font);
    SIZE sz = {0, 0};
    GetTextExtentPoint32W(dc, g_ov_text, (int)wcslen(g_ov_text), &sz);
    SelectObject(dc, old);
    ReleaseDC(g_ov_band, dc);
    int cw = c.right - c.left, ch = c.bottom - c.top;
    int bw = sz.cx + 2 * sz.cy, bh = sz.cy * 2;
    if (bw > cw)
        bw = cw;
    int x = c.left + (cw - bw) / 2;
    int y = g_ov_mode == 2 ? c.top + (ch - bh) / 2 : c.bottom - bh - ch / 10;
    UINT f = SWP_NOACTIVATE | SWP_SHOWWINDOW;
    if (g_ov_mode == 2)
        SetWindowPos(g_ov_dim, HWND_TOP, c.left, c.top, cw, ch, f);
    else
        ShowWindow(g_ov_dim, SW_HIDE);
    SetWindowPos(g_ov_band, HWND_TOP, x, y, bw, bh, f);
}

static void ov_set(const wchar_t *text, int mode)
{
    if (!g_ov_band && text) {
        WNDCLASSEXW wc = {.cbSize = sizeof wc, .lpfnWndProc = ov_proc, .hInstance = GetModuleHandleW(NULL),
                          .hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW), .lpszClassName = L"VirtualSlopHcsBand"};
        RegisterClassExW(&wc);
        NONCLIENTMETRICSW nm = {.cbSize = sizeof nm};
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
        nm.lfMessageFont.lfHeight = nm.lfMessageFont.lfHeight * 3 / 2;
        g_ov_font = CreateFontIndirectW(&nm.lfMessageFont);
        DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        g_ov_dim = CreateWindowExW(ex, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, g_wnd, NULL, wc.hInstance, NULL);
        g_ov_band = CreateWindowExW(ex, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, g_wnd, NULL, wc.hInstance, NULL);
        if (g_ov_dim)
            SetLayeredWindowAttributes(g_ov_dim, 0, 110, LWA_ALPHA);
        if (g_ov_band)
            SetLayeredWindowAttributes(g_ov_band, 0, 235, LWA_ALPHA);
    }
    if (!g_ov_band)
        return;
    if (!text)
        mode = 0;
    if (mode == g_ov_mode && (!text || !wcscmp(text, g_ov_text)))
        return;
    g_ov_mode = mode;
    if (!mode) {
        ShowWindow(g_ov_band, SW_HIDE);
        ShowWindow(g_ov_dim, SW_HIDE);
        return;
    }
    wcsncpy(g_ov_text, text, 159);
    g_ov_text[159] = 0;
    logf_("message: %ls\n", g_ov_text);
    ov_place();
    InvalidateRect(g_ov_band, NULL, TRUE);
}

#include "hcs_vmwin.h" /* run 18: vslop's menus and host key */

/* ---- run 13: one window, RDP or the fast view ---- */
static void update_title(void)
{
    wchar_t t[600], mode[64];
    if (g_mode == 0)
        wcscpy(mode, L"boot view (RDP)");
    else if (g_guest_hz)
        _snwprintf(mode, 63, L"fast view %ld Hz", (long)g_guest_hz);
    else
        wcscpy(mode, L"fast view");
    mode[63] = 0;
    wchar_t extra[260] = L"";
    if (GetTickCount64() < g_hint_until)
        _snwprintf(extra, 259, L" \x2014 %ls", g_hint);
    else if (g_paused)
        _snwprintf(extra, 259, L" \x2014 Paused (%hs+P resumes)", UI_HOSTKEY_NAME);
    else if (g_rel)
        _snwprintf(extra, 259, L" \x2014 mouse captured, %hs releases", UI_HOSTKEY_NAME);
    else
        _snwprintf(extra, 259, L"%hs", ui_menu_hint());
    extra[259] = 0;
    _snwprintf(t, 599, L"VirtualSlop \x2014 %ls (engine: Hyper-V HCS) \x2014 %ls%ls%ls", g_name, mode,
               g_manual ? L" (fixed)" : L"", extra);
    t[599] = 0;
    SetWindowTextW(g_wnd, t);
    HMENU m = GetSystemMenu(g_wnd, FALSE);
    if (m) {
        CheckMenuItem(m, IDM_AUTO, MF_BYCOMMAND | (g_manual == 0 ? MF_CHECKED : MF_UNCHECKED));
        CheckMenuItem(m, IDM_FAST, MF_BYCOMMAND | (g_manual == 1 ? MF_CHECKED : MF_UNCHECKED));
        CheckMenuItem(m, IDM_RDP, MF_BYCOMMAND | (g_manual == 2 ? MF_CHECKED : MF_UNCHECKED));
    }
}

static void rel_leave(const char *why)
{
    if (!g_rel)
        return;
    ClipCursor(NULL);
    g_rel = 0;
    SetCursor(g_cursor ? g_cursor : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
    logf_("relative mouse: off (%s)\n", why);
    update_title();
}

static void rel_update(void)
{
    int want = g_guest_rel && g_mode == 1 && !g_rel_released && GetForegroundWindow() == g_wnd;
    if (want && !g_rel) {
        RECT r;
        GetClientRect(g_wnd, &r);
        MapWindowPoints(g_wnd, NULL, (POINT *)&r, 2);
        ClipCursor(&r);
        g_rel = 1;
        SetCursor(NULL);
        logf_("relative mouse: on (the guest hid or clipped the pointer)\n");
        update_title();
    } else if (!want && g_rel) {
        rel_leave(!g_guest_rel ? "the guest shows the pointer" : g_mode != 1 ? "RDP shown" : "window not in front");
    }
}

/* the hand choice to the guest: RDP chosen -> its service turns the
 * virtual monitor off so RDP shows the desktop; only hand choices, so an
 * automatic fallback cannot start a back-and-forth */
static void send_view(void)
{
    if (g_manual == 1 || (g_manual == 0 && g_mode == 0))
        g_fast_req_ms = GetTickCount64(); /* run 21 */
    struct fv_view v = {g_manual == 2 ? 1u : 0u, 0};
    if (send_msg(FV_VIEW, &v, sizeof v))
        logf_("told the guest: %s\n", v.rdp ? "RDP chosen (virtual monitor off)" : "fast view (virtual monitor on)");
}

static void set_mode(int m, const char *why)
{
    if (m == g_mode)
        return;
    InterlockedExchange(&g_mode, m);
    if (g_rdp) {
        if (m == 1) {
            ShowWindow(g_rdp, SW_HIDE);
        } else {
            RECT r;
            GetClientRect(g_wnd, &r);
            MoveWindow(g_rdp, 0, 0, r.right, r.bottom, TRUE);
            ShowWindow(g_rdp, SW_SHOW);
        }
    }
    if (m == 1) {
        if (GetForegroundWindow() == g_wnd)
            SetFocus(g_wnd);
        PostMessageW(g_wnd, WM_APP_PRESENT, 0, 0);
    } else if (g_rdp && GetForegroundWindow() == g_wnd) {
        SetFocus(g_rdp);
    }
    logf_("window shows %s (%s)\n", m == 1 ? "the fast view" : "RDP", why);
    rel_update();
    update_title();
}

static void rdp_start(void)
{
    wchar_t exe[MAX_PATH], cmd[MAX_PATH * 4 + 512], meas[MAX_PATH + 32] = L"";
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    wchar_t *slash = n && n < MAX_PATH ? wcsrchr(exe, L'\\') : NULL;
    if (!slash || (size_t)(slash - exe) + 24 >= MAX_PATH)
        return;
    wcscpy(slash + 1, L"gpup_hcs_view.exe");
    if (g_measure) {
        wcsncpy(meas, g_measure, MAX_PATH);
        meas[MAX_PATH] = 0;
        wchar_t *ms = wcsrchr(meas, L'\\');
        _snwprintf(ms ? ms + 1 : meas, 31, L"view-measure%ls.txt", g_rdp_starts ? L"-2" : L"");
    }
    _snwprintf(cmd, sizeof cmd / sizeof cmd[0] - 1, L"\"%ls\" --pipe \"%ls\" --name \"%ls\" --res %ls --embed %llu%ls%ls%ls",
               exe, g_rdp_pipe, g_name, g_rdp_res, (unsigned long long)(ULONG_PTR)g_wnd,
               meas[0] ? L" --measure \"" : L"", meas, meas[0] ? L"\"" : L"");
    cmd[sizeof cmd / sizeof cmd[0] - 1] = 0;
    /* VSLOP_VIEW_FLAGS: letters, digits, spaces and dashes only */
    wchar_t extra[128];
    DWORD en = GetEnvironmentVariableW(L"VSLOP_VIEW_FLAGS", extra, 128);
    if (en > 0 && en < 128) {
        int ok = 1;
        for (DWORD k = 0; k < en; k++)
            if (!iswalnum(extra[k]) && extra[k] != L' ' && extra[k] != L'-')
                ok = 0;
        size_t used = wcslen(cmd);
        if (ok && used + en + 2 < sizeof cmd / sizeof cmd[0]) {
            cmd[used] = L' ';
            wcscpy(cmd + used + 1, extra);
        }
    }
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    g_rdp_starts++;
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        g_rdp_proc = pi.hProcess;
        logf_("RDP viewer started in this window (pid %lu)\n", (unsigned long)pi.dwProcessId);
    } else {
        logf_("could not start gpup_hcs_view.exe next to this program: error %lu\n", (unsigned long)GetLastError());
    }
}

/* every 250 ms: which side to show, the viewer's window and process */
static void mode_tick(void)
{
    if (g_rdp_pipe) {
        if (g_rdp_proc && WaitForSingleObject(g_rdp_proc, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(g_rdp_proc, &code);
            logf_("RDP viewer ended, exit code 0x%08lX\n", (unsigned long)code);
            CloseHandle(g_rdp_proc);
            g_rdp_proc = NULL;
            g_rdp = NULL;
            g_rdp_next = GetTickCount64() + 2000;
        }
        if (!g_rdp_proc && g_rdp_starts < 20 && GetTickCount64() >= g_rdp_next)
            rdp_start();
        if (!g_rdp && g_rdp_proc) {
            g_rdp = FindWindowExW(g_wnd, NULL, L"VirtualSlopHcsView", NULL);
            if (g_rdp) {
                RECT r;
                GetClientRect(g_wnd, &r);
                MoveWindow(g_rdp, 0, 0, r.right, r.bottom, TRUE);
                ShowWindow(g_rdp, g_mode == 1 ? SW_HIDE : SW_SHOW);
                if (g_mode != 1 && GetForegroundWindow() == g_wnd)
                    SetFocus(g_rdp);
            }
        }
    }
    /* run 16, one way: RDP from boot until the guest's capture is up and its
     * first non-black frame is here, then the fast view for good. A gap
     * (lock, UAC, logoff, a new capture process) stays in the fast view;
     * only a capture or stream down for 6 s (the guest service gives up
     * after 5 s and attaches Hyper-V Video again) goes back to RDP. */
    int live = g_conn_up && g_cap_up && g_frames_seen;
    int m = !g_rdp_pipe ? 1 : g_manual == 1 ? 1 : g_manual == 2 ? 0 : live;
    if (!g_manual && !live && g_mode == 1 && g_rdp_pipe && GetTickCount64() - g_down_since_ms < 6000)
        m = 1;
    /* run 16, a calm switch: the side being left stays, dimmed, under a
     * message band until the other side has its picture: the fast view
     * after its first non-black frame (10 s at most), RDP after the guest
     * has attached Hyper-V Video and RDP has redrawn (2.5 s when chosen by
     * hand, 1 s after the fallback, where the guest gave up 1 s before) */
    ULONGLONG now = GetTickCount64();
    if (m != g_mode && g_rdp_pipe && (g_ever_fast || m == 1)) { /* not the first RDP at start */
        if (!g_pend_ms) {
            g_pend_ms = now;
            logf_("switching to %s ...\n", m == 1 ? "the fast view" : "RDP");
        }
        ULONGLONG wait = m == 1 ? (live ? 0 : 10000) : g_manual == 2 ? 2500 : 1000;
        if (m == 1 && live && g_fast_req_ms && now - g_fast_req_ms < 3000) {
            /* run 21: the guest's new capture after the request, frames flowing */
            ULONGLONG hm = g_hello_ms;
            LONG nf = g_frames_since_hello;
            int fresh = hm > g_fast_req_ms && ((nf >= 2 && now - hm >= 300) || (nf >= 1 && now - hm >= 1200));
            if (!fresh)
                wait = 3000;
            else
                logf_("fast view: new capture with frames %llu ms after the request\n", now - g_fast_req_ms);
        }
        if (m == 0 && g_rdp && now == g_pend_ms)
            PostMessageW(g_rdp, WM_APP_WATCH, 0, 0); /* run 21 */
        if (m == 0 && g_rdp_fresh_ms > g_pend_ms) {
            logf_("RDP has a new picture %llu ms after the request\n", g_rdp_fresh_ms - g_pend_ms);
            wait = 0;
        }
        if (now - g_pend_ms < wait) {
            ov_set(m == 1           ? L"Switching to the fast view\x2026"
                   : g_manual == 2  ? L"Switching to the boot view (RDP)\x2026"
                                    : L"The fast view stopped: showing the boot view (RDP)",
                   2);
            return;
        }
        logf_("switch after %llu ms\n", now - g_pend_ms);
        if (m == 1)
            g_fast_req_ms = 0;
        if (m == 1 && !live) {
            g_msg = L"The fast view has no picture yet";
            g_msg_until = now + 5000;
        } else if (m == 0 && g_manual != 2) {
            g_msg = L"The fast view stopped: showing the boot view (RDP)";
            g_msg_until = now + 5000;
        } else {
            g_msg_until = 0;
        }
        g_pend_ms = 0;
        set_mode(m, g_manual ? "switched by hand"
                    : live   ? "the guest's capture is up"
                    : !g_conn_up ? "no fast stream for 6 s"
                    : !g_cap_up  ? "the guest's capture is down for 6 s"
                                 : "no picture for 6 s");
    }
    g_pend_ms = 0;
    if (g_mode == 1)
        g_ever_fast = 1;
    if (now < g_msg_until)
        ov_set(g_msg, 1);
    else if (g_rdp_pipe && g_mode == 0 && !g_manual && !g_ever_fast)
        ov_set(g_conn_up ? L"Starting the fast view\x2026" : L"Booting \x2014 the fast view starts after the guest's service", 1);
    else
        ov_set(NULL, 0);
}

/* Ctrl+Alt+F switches; Ctrl+Alt releases a captured mouse. A low-level
 * hook, so it works while the RDP child has the keyboard; only while this
 * window is in front. */
static HHOOK g_hook;
static int g_swallow_f;
static LRESULT CALLBACK kb_hook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && GetForegroundWindow() == g_wnd) {
        KBDLLHOOKSTRUCT *k = (KBDLLHOOKSTRUCT *)lp;
        int down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        int ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0, alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        if (k->vkCode == 'F' && (down ? ctrl && alt : g_swallow_f)) {
            if (down) {
                g_swallow_f = 1;
                PostMessageW(g_wnd, WM_APP_TOGGLE, 0, 0);
            } else {
                g_swallow_f = 0;
            }
            return 1;
        }
        /* run 18: vslop's host key (Right Ctrl): commands, the menu,
         * releasing the mouse; in both views */
        if (hm_key(k, down))
            return 1;
        /* run 18, the fast view: keys Windows would act on go to the
         * guest (the Windows key and its combinations, Alt+Tab, Alt+Esc,
         * Ctrl+Esc, the menu key). Win+L still locks this computer:
         * Windows lets no program stop it; the guest's lock is host key+L. */
        if (g_mode == 1 && g_conn_up) {
            int win = (GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000);
            int sys = k->vkCode == VK_LWIN || k->vkCode == VK_RWIN || k->vkCode == VK_APPS ||
                      (alt && (k->vkCode == VK_TAB || k->vkCode == VK_ESCAPE)) || (ctrl && k->vkCode == VK_ESCAPE) ||
                      (win && k->vkCode != 'L');
            if (sys) {
                struct fv_key fk = {k->scanCode & 0xffu, (down ? 0u : 1u) | ((k->flags & LLKHF_EXTENDED) ? 2u : 0u)};
                send_msg(FV_KEY, &fk, sizeof fk);
                return 1;
            }
        }
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    int x, y;
    switch (msg) {
    case WM_PAINT: {
        if (dx.ok) { /* the swap chain shows the picture */
            ValidateRect(h, NULL);
            return 0;
        }
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        EnterCriticalSection(&g_lock);
        if (g_fb) {
            BITMAPINFO bi;
            memset(&bi, 0, sizeof bi);
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = g_w;
            bi.bmiHeader.biHeight = -g_h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            SetStretchBltMode(dc, COLORONCOLOR);
            StretchDIBits(dc, 0, 0, r.right, r.bottom, 0, 0, g_w, g_h, g_fb, &bi, DIB_RGB_COLORS,
                          SRCCOPY);
            st.paints++;
            LONG pm = InterlockedExchange(&g_pending_mark, 0);
            if (pm) {
                GdiFlush();
                mark_presented((uint32_t)pm, host_us(qpc()));
            }
        } else {
            FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
            SetTextColor(dc, RGB(200, 200, 200));
            SetBkMode(dc, TRANSPARENT);
            DrawTextW(dc, L"Waiting for vslop-screen in the guest ...", -1, &r,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        LeaveCriticalSection(&g_lock);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        if (g_rdp)
            MoveWindow(g_rdp, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
        ov_place();
        if (g_rel) {
            RECT r;
            GetClientRect(h, &r);
            MapWindowPoints(h, NULL, (POINT *)&r, 2);
            ClipCursor(&r);
        }
        return 0;
    case WM_MOVE:
        ov_place();
        if (g_rel) {
            RECT r;
            GetClientRect(h, &r);
            MapWindowPoints(h, NULL, (POINT *)&r, 2);
            ClipCursor(&r);
        }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE)
            rel_leave("window not in front");
        else {
            if (g_mode == 0 && g_rdp)
                SetFocus(g_rdp);
            rel_update();
        }
        return 0;
    case WM_SETFOCUS:
        if (g_mode == 0 && g_rdp)
            SetFocus(g_rdp);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) >= HM_ID0 && LOWORD(wp) <= HM_HOSTKEY + 0x10) {
            hm_cmd(LOWORD(wp));
            return 0;
        }
        break;
    case WM_APP_CMD:
        if (wp == VMC_RELEASE_MOUSE && !g_rel)
            hm_show_bar(); /* the host key alone: the menu, as in vslop */
        else
            hm_cmd((UINT)(HM_ID0 + wp));
        return 0;
    case WM_INITMENUPOPUP:
        hm_update((HMENU)wp);
        break;
    case WM_MENUSELECT: {
        const wchar_t *why = !(HIWORD(wp) & MF_POPUP) && (HIWORD(wp) & MF_GRAYED) ? hm_reason(LOWORD(wp)) : NULL;
        if (why) {
            wcsncpy(g_hint, why, 199);
            g_hint[199] = 0;
            g_hint_until = GetTickCount64() + 5000;
            update_title();
        } else if (g_hint_until) {
            g_hint_until = 0;
            update_title();
        }
        break;
    }
    case WM_EXITMENULOOP:
        if (GetMenu(h) && !g_full)
            SetMenu(h, NULL); /* hidden again until the next host-key tap */
        return 0;
    case WM_SYSCOMMAND:
        switch (wp & 0xfff0) {
        case IDM_AUTO:
        case IDM_FAST:
        case IDM_RDP:
            g_manual = (wp & 0xfff0) == IDM_AUTO ? 0 : (wp & 0xfff0) == IDM_FAST ? 1 : 2;
            logf_("window menu: %s\n", g_manual == 0 ? "automatic" : g_manual == 1 ? "fast view" : "RDP");
            send_view();
            mode_tick();
            update_title();
            return 0;
        }
        break;
    case WM_APP_RDPFRESH:
        g_rdp_fresh_ms = GetTickCount64();
        logf_("RDP view: %s\n", wp == 1 ? "the remote desktop size changed" : "its picture changed");
        mode_tick();
        return 0;
    case WM_APP_TOGGLE:
        g_manual = g_mode == 1 ? 2 : 1;
        logf_("Ctrl+Alt+F: %s\n", g_manual == 1 ? "fast view" : "RDP");
        send_view();
        mode_tick();
        update_title();
        return 0;
    case WM_APP_RELEASE:
        g_rel_released = 1;
        rel_leave("Ctrl+Alt");
        return 0;
    case WM_APP_PTRMODE:
        if ((int)wp != g_guest_rel)
            logf_("guest pointer: %s (%s%s)\n", wp ? "hidden/clipped, relative mouse" : "shown, absolute mouse",
                  (lp & 1) ? "hidden over a full-screen window " : "", (lp & 2) ? "clipped" : "");
        g_guest_rel = (int)wp;
        if (!wp)
            g_rel_released = 0;
        rel_update();
        return 0;
    case WM_APP_PRESENT:
        if (dx.ok)
            d3d_present();
        else
            InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_INPUT: {
        if (!g_rel)
            break;
        RAWINPUT ri;
        UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
            (ri.data.mouse.lLastX || ri.data.mouse.lLastY)) {
            struct fv_mouse m = {ri.data.mouse.lLastX, ri.data.mouse.lLastY, g_buttons, 0};
            send_msg(FV_MOUSEREL, &m, sizeof m);
        }
        break; /* DefWindowProc cleans up */
    }
    case WM_APP_HELLO: {
        /* first size: the guest's, at most 90% of the work area; in the one
         * window only once (it shows RDP too, which has its own size) */
        static int sized;
        update_title(); /* the guest's rate */
        if (g_rdp_pipe && sized++)
            return 0;
        RECT work, wr;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        int cw = g_w, ch = g_h, maxw = (work.right - work.left) * 9 / 10,
            maxh = (work.bottom - work.top) * 9 / 10;
        if (cw > maxw) {
            ch = ch * maxw / cw;
            cw = maxw;
        }
        if (ch > maxh) {
            cw = cw * maxh / ch;
            ch = maxh;
        }
        wr.left = wr.top = 0;
        wr.right = cw;
        wr.bottom = ch;
        AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
        SetWindowPos(h, NULL, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(h, NULL, FALSE);
        return 0;
    }
    case WM_APP_SHAPE: {
        HCURSOR old = g_cursor;
        g_cursor = (HCURSOR)lp;
        POINT pt;
        RECT r;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        GetClientRect(h, &r);
        if (PtInRect(&r, pt))
            SetCursor(g_cursor);
        if (old)
            DestroyIcon(old);
        return 0;
    }
    case WM_APP_PTRVIS: {
        POINT pt;
        RECT r;
        GetCursorPos(&pt);
        ScreenToClient(h, &pt);
        GetClientRect(h, &r);
        logf_("guest pointer %s\n", g_ptr_hidden == 1 ? "hidden" : "shown");
        if (g_mode == 1 && !g_rel && PtInRect(&r, pt))
            SetCursor(g_ptr_hidden == 1 ? NULL : g_cursor ? g_cursor : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && (g_rel || (g_mode == 1 && g_ptr_hidden == 1))) {
            SetCursor(NULL);
            return TRUE;
        }
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(g_cursor ? g_cursor : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
        if (g_rel) /* raw input carries the moves */
            return 0;
        if (g_mouse_focus && GetForegroundWindow() != h && !g_buttons)
            return 0; /* run 21 A/B */
        to_guest(lp, &x, &y);
        send_mouse(x, y, 0);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        g_buttons = ((wp & MK_LBUTTON) ? 1u : 0) | ((wp & MK_RBUTTON) ? 2u : 0) |
                    ((wp & MK_MBUTTON) ? 4u : 0);
        if (g_buttons)
            SetCapture(h);
        else
            ReleaseCapture();
        if (g_rel) { /* buttons in order with the relative moves */
            struct fv_mouse m = {0, 0, g_buttons, 0};
            send_msg(FV_MOUSEREL, &m, sizeof m);
        } else {
            to_guest(lp, &x, &y);
            send_mouse(x, y, 0);
        }
        if (g_rel_released && g_guest_rel && msg == WM_LBUTTONDOWN) { /* a click takes the mouse again */
            g_rel_released = 0;
            rel_update();
        }
        if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN)
            send_mark();
        return 0;
    case WM_MOUSEWHEEL:
        if (g_rel) {
            struct fv_mouse m = {0, 0, g_buttons, GET_WHEEL_DELTA_WPARAM(wp)};
            send_msg(FV_MOUSEREL, &m, sizeof m);
        } else {
            send_mouse(g_last_x, g_last_y, GET_WHEEL_DELTA_WPARAM(wp));
        }
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP: {
        struct fv_key k = {(uint32_t)((lp >> 16) & 0xff),
                           ((msg == WM_KEYUP || msg == WM_SYSKEYUP) ? 1u : 0) |
                               (((lp >> 24) & 1) ? 2u : 0)};
        send_msg(FV_KEY, &k, sizeof k);
        if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
            send_mark();
        return 0; /* also Alt and F10: no host menu */
    }
    case WM_TIMER: {
        if (wp == 2) {
            send_mark();
            return 0;
        }
        if (wp == 3) {
            mode_tick();
            return 0;
        }
        if (g_parent && WaitForSingleObject(g_parent, 0) == WAIT_OBJECT_0) {
            logf_("the VM's process ended\n");
            DestroyWindow(h);
            return 0;
        }
        {
            double ms = 1000.0 / g_host_freq, nf = st.frames ? st.frames : 1;
            logf_("fast view%s: %u frames/s, %.1f MB/s, %.1f rects/frame, latency avg %.1f ms max %.1f ms%s, "
                  "round trip %.2f ms, %u paints/s, %u gaps; per frame ms: %.2f receiving, %.2f into the buffer, "
                  "%.2f presenting\n",
                  g_mode == 0 ? " (RDP shown)" : "", st.frames, (double)st.bytes / 1048576.0,
                  st.frames ? (double)st.rects / st.frames : 0.0, st.lat_n ? st.lat_sum / st.lat_n / 1000.0 : 0.0,
                  st.lat_max / 1000.0, g_have_offset ? "" : " (clocks not aligned yet)", st.rtt / 1000.0, st.paints,
                  st.gaps, (double)st.recv_t * ms / nf, (double)st.apply_t * ms / nf,
                  st.paints ? (double)st.present_t * ms / st.paints : 0.0);
        }
        if (mk.n)
            logf_("input -> picture (%u clicks/keys): replayed in the guest %.1f ms avg (%u); frame "
                  "arrived %.1f/%.1f/%.1f ms, presented %.1f/%.1f/%.1f ms (min/avg/max, %u/%u with a "
                  "change on screen)\n",
                  mk.n, mk.acks ? mk.guest_sum / mk.acks / 1000.0 : 0.0, mk.acks, mk.arr_min / 1000.0,
                  mk.arrived ? mk.arr_sum / mk.arrived / 1000.0 : 0.0, mk.arr_max / 1000.0,
                  mk.pres_min / 1000.0, mk.done ? mk.pres_sum / mk.done / 1000.0 : 0.0,
                  mk.pres_max / 1000.0, mk.arrived, mk.done);
        memset(&st, 0, sizeof st);
        memset(&mk, 0, sizeof mk);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev;
    (void)cmdline;
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const wchar_t *name = L"VM", *measure = NULL;
    static struct rx_args ra;
    int have_vm = 0;
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"--vmid") && i + 1 < argc) {
            wchar_t g[64];
            _snwprintf(g, 63, L"{%ls}", argv[++i]);
            g[63] = 0;
            have_vm = SUCCEEDED(CLSIDFromString(g, &ra.vm));
        } else if (!wcscmp(argv[i], L"--name") && i + 1 < argc) {
            name = argv[++i];
        } else if (!wcscmp(argv[i], L"--parent") && i + 1 < argc) {
            g_parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)wcstoul(argv[++i], NULL, 10));
        } else if (!wcscmp(argv[i], L"--measure") && i + 1 < argc) {
            measure = argv[++i];
        } else if (!wcscmp(argv[i], L"--mouse-focus")) {
            g_mouse_focus = 1;
        } else if (!wcscmp(argv[i], L"--automark") && i + 1 < argc) {
            g_automark = _wtoi(argv[++i]);
            if (g_automark < 0)
                g_automark = 0;
        } else if (!wcscmp(argv[i], L"--present") && i + 1 < argc) {
            g_use_d3d = wcscmp(argv[++i], L"gdi") != 0;
        } else if (!wcscmp(argv[i], L"--machine-pipe") && i + 1 < argc) {
            g_machine_pipe = argv[++i];
        } else if (!wcscmp(argv[i], L"--vm-dir") && i + 1 < argc) {
            g_vm_dir = argv[++i];
        } else if (!wcscmp(argv[i], L"--rdp-pipe") && i + 1 < argc) {
            g_rdp_pipe = argv[++i];
            if (wcsncmp(g_rdp_pipe, L"\\\\.\\pipe\\", 9))
                g_rdp_pipe = NULL;
        } else if (!wcscmp(argv[i], L"--rdp-res") && i + 1 < argc) {
            int rw = 0, rh = 0;
            g_rdp_res = argv[++i];
            if (swscanf(g_rdp_res, L"%dx%d", &rw, &rh) != 2 || rw < 320 || rh < 200 || rw > 7680 || rh > 4320)
                g_rdp_res = L"1600x900";
        } else if (!wcscmp(argv[i], L"--tcp") && i + 1 < argc) {
            ra.tcp = _wtoi(argv[++i]);
        }
    }
    if (!have_vm && !ra.tcp) {
        MessageBoxW(NULL,
                    L"usage: gpup_hcs_fastview --vmid GUID [--name TEXT] [--parent PID]\n"
                    L"           [--measure FILE] [--tcp PORT] [--present d3d|gdi] [--automark MS]\n"
                    L"           [--rdp-pipe \\\\.\\pipe\\NAME.BasicSession --rdp-res WxH]",
                    L"VirtualSlop fast view", MB_ICONINFORMATION);
        return 1;
    }
    if (measure)
        g_log = _wfopen(measure, L"w");
    g_name = name;
    g_measure = measure;
    InitializeCriticalSection(&g_dx_lock);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_host_freq = (double)f.QuadPart;
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_send_lock);
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);

    wchar_t title[512];
    _snwprintf(title, 511, L"VirtualSlop \x2014 %ls (fast view, engine: Hyper-V HCS)", name);
    title[511] = 0;
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = L"VirtualSlopHcsFastView";
    wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    RegisterClassExW(&wc);
    RECT wr = {0, 0, 1600 * 2 / 3, 900 * 2 / 3};
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
    g_wnd = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                            CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, inst,
                            NULL);
    if (!g_wnd)
        return 2;
    {
        HMENU sm = GetSystemMenu(g_wnd, FALSE);
        AppendMenuW(sm, MF_SEPARATOR, 0, NULL);
        AppendMenuW(sm, MF_STRING, IDM_AUTO, L"Automatic: fast view when it is up, else RDP");
        AppendMenuW(sm, MF_STRING, IDM_FAST, L"Fast view\tCtrl+Alt+F");
        AppendMenuW(sm, MF_STRING, IDM_RDP, L"RDP\tCtrl+Alt+F");
        g_bar = CreateMenu();
        hm_build(g_bar, 1);
        RAWINPUTDEVICE rid = {0x01, 0x02, 0, g_wnd}; /* the mouse, for relative moves */
        RegisterRawInputDevices(&rid, 1, sizeof rid);
        g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, kb_hook, inst, 0);
    }
    ShowWindow(g_wnd, show);
    SetTimer(g_wnd, 1, 1000, NULL);
    SetTimer(g_wnd, 3, 250, NULL);
    mode_tick();
    if (g_automark)
        SetTimer(g_wnd, 2, (UINT)g_automark, NULL);
    CreateThread(NULL, 0, rx_thread, &ra, 0, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    logf_("exit\n");
    if (g_log)
        fclose(g_log);
    return 0;
}
