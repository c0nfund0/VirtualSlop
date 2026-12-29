// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * gpup_hcs_fastview - the host half of the fast display path (Option C
 * step 5c, docs/GPUP_PLAN.md 5.15): a window that shows the frames
 * vslop-screen.exe sends from the guest over an HvSocket (service port
 * 50125, fastview_proto.h), and sends the window's mouse and keyboard
 * back. No RDP, no driver. The RDP basic-session window (gpup_hcs_view)
 * stays as the fallback: it also shows the secure desktop (UAC, logon),
 * which a user-mode capture in the guest cannot.
 *
 * The guest is untrusted: every message length and rectangle is checked
 * against the size the guest announced (at most 7680x4320).
 *
 * usage: gpup_hcs_fastview --vmid GUID [--name TEXT] [--parent PID]
 *            [--measure FILE] [--tcp PORT] [--present d3d|gdi] [--automark MS]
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

#include "fastview_proto.h"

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
} st;
static double g_last_frame_us;
static void logf_(const char *fmt, ...);
static double host_us(uint64_t t);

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
static int d3d_present(void)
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
    unsigned char *fb = calloc((size_t)h.w * h.h, 4);
    if (!fb)
        return 0;
    EnterCriticalSection(&g_lock);
    free(g_fb);
    g_fb = fb;
    g_w = (int)h.w;
    g_h = (int)h.h;
    g_guest_freq = (double)h.qpc_freq;
    LeaveCriticalSection(&g_lock);
    if (g_use_d3d && (!dx.ok || dx.w != (int)h.w || dx.h != (int)h.h) && !d3d_open((int)h.w, (int)h.h)) {
        g_use_d3d = 0;
        logf_("present: falling back to GDI\n");
    }
    logf_("guest: %ux%u at %u Hz, capture %s\n", h.w, h.h, h.hz,
          h.capture == 1 ? "desktop duplication" : h.capture == 2 ? "GDI" : "?");
    PostMessageW(g_wnd, WM_APP_HELLO, 0, 0);
    return 1;
}

static int on_frame(const unsigned char *p, uint32_t n)
{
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
        size_t bytes = (size_t)r.w * (size_t)r.h * 4;
        if (n - off < bytes) {
            ok = 0;
            break;
        }
        for (int row = 0; row < r.h; row++)
            memcpy(g_fb + ((size_t)(r.y + row) * (size_t)g_w + (size_t)r.x) * 4,
                   p + off + (size_t)row * (size_t)r.w * 4, (size_t)r.w * 4);
        off += bytes;
    }
    double gfreq = g_guest_freq;
    LeaveCriticalSection(&g_lock);
    if (!ok || off != n)
        return 0;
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
    if (dx.ok) {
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
        HANDLE pt = CreateThread(NULL, 0, ping_thread, NULL, 0, NULL);
        for (;;) {
            struct fv_hdr h;
            if (!recv_all(s, &h, sizeof h) || h.magic != FV_MAGIC) {
                logf_("connection ended or bad header\n");
                break;
            }
            /* the most a message may carry: a full frame of the announced size */
            uint64_t limit = h.type == FV_FRAME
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
            if (h.len && !recv_all(s, buf, h.len))
                break;
            int ok = 1;
            switch (h.type) {
            case FV_HELLO:
                ok = on_hello(buf, h.len);
                break;
            case FV_FRAME:
                ok = on_frame(buf, h.len);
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
            default: /* FV_POINTER and unknown: the cursor shows the shape */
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
    case WM_APP_HELLO: {
        /* first size: the guest's, at most 90% of the work area */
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
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(g_cursor ? g_cursor : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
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
        to_guest(lp, &x, &y);
        send_mouse(x, y, 0);
        if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN)
            send_mark();
        return 0;
    case WM_MOUSEWHEEL:
        send_mouse(g_last_x, g_last_y, GET_WHEEL_DELTA_WPARAM(wp));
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
        if (g_parent && WaitForSingleObject(g_parent, 0) == WAIT_OBJECT_0) {
            logf_("the VM's process ended\n");
            DestroyWindow(h);
            return 0;
        }
        logf_("fast view: %u frames/s, %.1f MB/s, %.1f rects/frame, latency avg %.1f ms max %.1f ms%s, "
              "round trip %.2f ms, %u paints/s, %u gaps\n",
              st.frames, (double)st.bytes / 1048576.0, st.frames ? (double)st.rects / st.frames : 0.0,
              st.lat_n ? st.lat_sum / st.lat_n / 1000.0 : 0.0, st.lat_max / 1000.0,
              g_have_offset ? "" : " (clocks not aligned yet)", st.rtt / 1000.0, st.paints, st.gaps);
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
        } else if (!wcscmp(argv[i], L"--automark") && i + 1 < argc) {
            g_automark = _wtoi(argv[++i]);
            if (g_automark < 0)
                g_automark = 0;
        } else if (!wcscmp(argv[i], L"--present") && i + 1 < argc) {
            g_use_d3d = wcscmp(argv[++i], L"gdi") != 0;
        } else if (!wcscmp(argv[i], L"--tcp") && i + 1 < argc) {
            ra.tcp = _wtoi(argv[++i]);
        }
    }
    if (!have_vm && !ra.tcp) {
        MessageBoxW(NULL,
                    L"usage: gpup_hcs_fastview --vmid GUID [--name TEXT] [--parent PID]\n"
                    L"           [--measure FILE] [--tcp PORT] [--present d3d|gdi] [--automark MS]",
                    L"VirtualSlop fast view", MB_ICONINFORMATION);
        return 1;
    }
    if (measure)
        g_log = _wfopen(measure, L"w");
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
    g_wnd = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                            CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, inst,
                            NULL);
    if (!g_wnd)
        return 2;
    ShowWindow(g_wnd, show);
    SetTimer(g_wnd, 1, 1000, NULL);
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
