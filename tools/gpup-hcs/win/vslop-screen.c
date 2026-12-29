// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vslop-screen - the guest half of the fast display path (Option C step 5c,
 * docs/GPUP_PLAN.md 5.15). A user-mode program, no driver.
 *
 * It captures the desktop with DXGI desktop duplication (the output the
 * desktop is on: Hyper-V's synthetic video in an HCS VM), takes only the
 * changed rectangles the duplication reports, and sends them uncompressed
 * over an HvSocket to the host (gpup_hcs_fastview.exe, service port 50125,
 * fastview_proto.h). Host and guest are the same machine, so the socket's
 * bandwidth (hundreds of MB/s) carries raw pixels and no encoder adds
 * latency. The pointer shape and position go separately. The host's mouse
 * and keyboard come back on the same socket and are replayed with
 * SendInput (not on the secure desktop: UAC and the logon screen stay on
 * the RDP window).
 * When duplication is not available it falls back to GDI (BitBlt, changed
 * 64x64 tiles, the cursor drawn into the picture).
 *
 * usage: vslop-screen [-seconds N] [-gdi] [-log FILE]
 *   default log: vslop-screen.log next to the exe (a line per second)
 *   VSLOP_FV_TCP=PORT: TCP to 127.0.0.1:PORT instead of the HvSocket
 *   (tests under Wine)
 * It reconnects every 2 s while the host is not listening, and runs until
 * -seconds pass or the session ends.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -municode -mwindows -s \
 *            -o vslop-screen.exe vslop-screen.c -ld3d11 -ldxgi -luuid \
 *            -lws2_32 -lgdi32 -luser32 -lshell32
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../fastview_proto.h"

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
static wchar_t g_out_name[32]; /* its GDI name (\\.\DISPLAYn) */
static unsigned g_out_hz; /* its refresh rate */
/* the latest input mark (FV_MARK) and when its input had been replayed */
static CRITICAL_SECTION g_mark_lock;
static uint32_t g_mark_id, g_mark_sent;
static uint64_t g_mark_t;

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
static int send_msg(uint32_t type, const void *a, size_t an, const void *b, size_t bn)
{
    struct fv_hdr h = {FV_MAGIC, type, (uint32_t)(an + bn)};
    EnterCriticalSection(&g_send_lock);
    int ok = send_all(&h, sizeof h) && (!an || send_all(a, an)) && (!bn || send_all(b, bn));
    LeaveCriticalSection(&g_send_lock);
    return ok;
}

static int recv_all(void *p, int n)
{
    char *c = p;
    while (n > 0) {
        int k = recv(g_s, c, n, 0);
        if (k <= 0)
            return 0;
        c += k;
        n -= k;
    }
    return 1;
}

/* ---- input from the host ---- */
static void do_mouse(const struct fv_mouse *m)
{
    static uint32_t old_buttons;
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw < 2 || vh < 2)
        return;
    int x = m->x < 0 ? 0 : m->x >= g_w ? g_w - 1 : m->x;
    int y = m->y < 0 ? 0 : m->y >= g_h ? g_h - 1 : m->y;
    INPUT in[5];
    int n = 0;
    memset(in, 0, sizeof in);
    in[n].type = INPUT_MOUSE;
    in[n].mi.dx = (LONG)(((int64_t)(g_out_x + x - vx) * 65535) / (vw - 1));
    in[n].mi.dy = (LONG)(((int64_t)(g_out_y + y - vy) * 65535) / (vh - 1));
    in[n].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    n++;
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

static DWORD WINAPI input_thread(void *arg)
{
    (void)arg;
    for (;;) {
        struct fv_hdr h;
        if (!recv_all(&h, sizeof h) || h.magic != FV_MAGIC || h.len > 256)
            break;
        unsigned char buf[256];
        if (h.len && !recv_all(buf, (int)h.len))
            break;
        if (h.type == FV_PING && h.len == sizeof(struct fv_ping)) {
            struct fv_ping p;
            memcpy(&p, buf, sizeof p);
            p.guest_t = qpc();
            send_msg(FV_PONG, &p, sizeof p, NULL, 0);
        } else if (h.type == FV_MOUSE && h.len == sizeof(struct fv_mouse)) {
            do_mouse((const struct fv_mouse *)buf);
        } else if (h.type == FV_KEY && h.len == sizeof(struct fv_key)) {
            do_key((const struct fv_key *)buf);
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
    }
    InterlockedExchange(&g_dead, 1);
    return 0;
}

/* ---- sending a frame: the rectangles out of a top-down BGRA image ---- */
static unsigned char *g_pay;
static size_t g_pay_cap;
static struct {
    unsigned frames, rects;
    unsigned long long bytes;
    double cap_ms;
} st;

static int send_frame(const unsigned char *img, size_t pitch, RECT *r, int nr, uint64_t present_t,
                      uint32_t seq, uint32_t acc)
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
    size_t need = sizeof(struct fv_frame) + (size_t)nr * sizeof(struct fv_rect);
    for (int i = 0; i < nr; i++)
        need += (size_t)(r[i].right - r[i].left) * (size_t)(r[i].bottom - r[i].top) * 4;
    if (need > g_pay_cap) {
        free(g_pay);
        g_pay = malloc(need);
        g_pay_cap = g_pay ? need : 0;
        if (!g_pay)
            return 0;
    }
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
            memcpy(o, img + (size_t)(y + row) * pitch + (size_t)x * 4, (size_t)w * 4);
            o += (size_t)w * 4;
        }
        kept++;
    }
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
    return send_msg(FV_FRAME, g_pay, n, NULL, 0);
}

static void send_hello(int capture)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    struct fv_hello h = {(uint32_t)g_w, (uint32_t)g_h, (uint32_t)capture, capture == 1 ? g_out_hz : 0,
                         (uint64_t)f.QuadPart};
    send_msg(FV_HELLO, &h, sizeof h, NULL, 0);
    logf_("hello: %dx%d at (%d,%d), %u Hz, capture %s\n", g_w, g_h, g_out_x, g_out_y, g_out_hz,
          capture == 1 ? "desktop duplication" : "GDI");
}

/* ---- desktop duplication ---- */
static struct {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *staging;
    RECT *rects;
    UINT rects_cap; /* bytes */
    unsigned char *shape;
    UINT shape_cap;
} d;

static void dda_close(void)
{
    if (d.staging)
        ID3D11Texture2D_Release(d.staging);
    if (d.dup)
        IDXGIOutputDuplication_Release(d.dup);
    if (d.ctx)
        ID3D11DeviceContext_Release(d.ctx);
    if (d.dev)
        ID3D11Device_Release(d.dev);
    d.staging = NULL;
    d.dup = NULL;
    d.ctx = NULL;
    d.dev = NULL;
}

/* The output holding the desktop's origin (the primary), on its own adapter. */
static int dda_open(void)
{
    IDXGIFactory1 *fac = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac)))
        return 0;
    IDXGIAdapter1 *ad = NULL;
    IDXGIOutput *out = NULL;
    for (UINT i = 0; !out && IDXGIFactory1_EnumAdapters1(fac, i, &ad) == S_OK; i++) {
        IDXGIOutput *o = NULL;
        for (UINT j = 0; IDXGIAdapter1_EnumOutputs(ad, j, &o) == S_OK; j++) {
            DXGI_OUTPUT_DESC od;
            IDXGIOutput_GetDesc(o, &od);
            if (od.AttachedToDesktop && od.DesktopCoordinates.left <= 0 &&
                od.DesktopCoordinates.top <= 0 && od.DesktopCoordinates.right > 0 &&
                od.DesktopCoordinates.bottom > 0) {
                out = o;
                g_out_x = od.DesktopCoordinates.left;
                g_out_y = od.DesktopCoordinates.top;
                g_w = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
                g_h = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
                DXGI_ADAPTER_DESC1 ds;
                IDXGIAdapter1_GetDesc1(ad, &ds);
                wcsncpy(g_out_name, od.DeviceName, 31);
                g_out_name[31] = 0;
                DEVMODEW dm;
                memset(&dm, 0, sizeof dm);
                dm.dmSize = sizeof dm;
                g_out_hz = EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &dm)
                               ? (unsigned)dm.dmDisplayFrequency : 0;
                logf_("output %ls on adapter %ls, %dx%d at %u Hz\n", od.DeviceName, ds.Description,
                      g_w, g_h, g_out_hz);
                break;
            }
            IDXGIOutput_Release(o);
        }
        if (!out)
            IDXGIAdapter1_Release(ad);
    }
    IDXGIFactory1_Release(fac);
    if (!out)
        return 0;
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &d.dev, NULL, &d.ctx);
    IDXGIAdapter1_Release(ad);
    IDXGIOutput1 *o1 = NULL;
    if (SUCCEEDED(hr))
        hr = IDXGIOutput_QueryInterface(out, &IID_IDXGIOutput1, (void **)&o1);
    IDXGIOutput_Release(out);
    if (SUCCEEDED(hr)) {
        hr = IDXGIOutput1_DuplicateOutput(o1, (IUnknown *)d.dev, &d.dup);
        IDXGIOutput1_Release(o1);
    }
    if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = (UINT)g_w;
        td.Height = (UINT)g_h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = ID3D11Device_CreateTexture2D(d.dev, &td, NULL, &d.staging);
    }
    if (FAILED(hr)) {
        logf_("desktop duplication: 0x%08lX\n", (unsigned long)hr);
        dda_close();
        return 0;
    }
    return 1;
}

static void send_shape(DXGI_OUTDUPL_FRAME_INFO *fi)
{
    if (fi->PointerShapeBufferSize > FV_MAX_SHAPE)
        return;
    if (fi->PointerShapeBufferSize > d.shape_cap) {
        free(d.shape);
        d.shape = malloc(fi->PointerShapeBufferSize);
        d.shape_cap = d.shape ? fi->PointerShapeBufferSize : 0;
        if (!d.shape)
            return;
    }
    UINT got = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO si;
    if (FAILED(IDXGIOutputDuplication_GetFramePointerShape(d.dup, d.shape_cap, d.shape, &got, &si)))
        return;
    struct fv_shape s = {si.Type, si.Width, si.Height, si.Pitch, si.HotSpot.x, si.HotSpot.y};
    if ((uint64_t)si.Pitch * si.Height > got)
        return;
    send_msg(FV_SHAPE, &s, sizeof s, d.shape, (size_t)si.Pitch * si.Height);
}

/* one round: 1 sent or nothing new, 0 the duplication is lost */
static int dda_round(uint32_t *seq)
{
    DXGI_OUTDUPL_FRAME_INFO fi;
    IDXGIResource *res = NULL;
    HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(d.dup, 100, &fi, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return 1;
    if (FAILED(hr)) {
        logf_("AcquireNextFrame: 0x%08lX (desktop switch or mode change)\n", (unsigned long)hr);
        return 0;
    }
    uint64_t t0 = qpc();
    int ok = 1;
    if (fi.LastMouseUpdateTime.QuadPart) {
        struct fv_pointer p = {fi.PointerPosition.Position.x, fi.PointerPosition.Position.y,
                               (uint32_t)fi.PointerPosition.Visible};
        send_msg(FV_POINTER, &p, sizeof p, NULL, 0);
        if (fi.PointerShapeBufferSize)
            send_shape(&fi);
    }
    if (fi.LastPresentTime.QuadPart && fi.TotalMetadataBufferSize) {
        if (fi.TotalMetadataBufferSize > d.rects_cap) {
            free(d.rects);
            d.rects = malloc(fi.TotalMetadataBufferSize);
            d.rects_cap = d.rects ? fi.TotalMetadataBufferSize : 0;
        }
        int nr = 0;
        UINT got = 0;
        if (d.rects) {
            /* move rectangles: their destinations changed too */
            DXGI_OUTDUPL_MOVE_RECT *mv = (DXGI_OUTDUPL_MOVE_RECT *)d.rects;
            if (SUCCEEDED(IDXGIOutputDuplication_GetFrameMoveRects(d.dup, d.rects_cap, mv, &got))) {
                int nm = (int)(got / sizeof *mv);
                for (int i = 0; i < nm; i++) { /* in place: RECT is smaller */
                    RECT dst = mv[i].DestinationRect;
                    d.rects[nr++] = dst;
                }
            }
            UINT left = d.rects_cap - (UINT)nr * sizeof(RECT);
            if (SUCCEEDED(IDXGIOutputDuplication_GetFrameDirtyRects(d.dup, left, d.rects + nr, &got)))
                nr += (int)(got / sizeof(RECT));
        }
        ID3D11Texture2D *tex = NULL;
        if (SUCCEEDED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&tex))) {
            ID3D11DeviceContext_CopyResource(d.ctx, (ID3D11Resource *)d.staging, (ID3D11Resource *)tex);
            ID3D11Texture2D_Release(tex);
            D3D11_MAPPED_SUBRESOURCE ms;
            if (SUCCEEDED(ID3D11DeviceContext_Map(d.ctx, (ID3D11Resource *)d.staging, 0, D3D11_MAP_READ,
                                                  0, &ms))) {
                RECT full = {0, 0, g_w, g_h};
                st.cap_ms += (double)(qpc() - t0);
                ok = send_frame(ms.pData, ms.RowPitch, nr ? d.rects : &full, nr ? nr : 1,
                                (uint64_t)fi.LastPresentTime.QuadPart, (*seq)++, fi.AccumulatedFrames);
                ID3D11DeviceContext_Unmap(d.ctx, (ID3D11Resource *)d.staging, 0);
            }
        }
    }
    IDXGIResource_Release(res);
    IDXGIOutputDuplication_ReleaseFrame(d.dup);
    return ok ? 1 : -1;
}

/* ---- GDI fallback ---- */
static struct {
    HDC mem;
    HBITMAP bmp;
    unsigned char *bits, *prev;
    int w, h;
} gd;

static int gdi_round(uint32_t *seq)
{
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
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
        gd.w = g_w = w;
        gd.h = g_h = h;
        g_out_x = g_out_y = 0;
        send_hello(2);
    }
    uint64_t t0 = qpc();
    HDC sc = GetDC(NULL);
    BitBlt(gd.mem, 0, 0, w, h, sc, 0, 0, SRCCOPY | CAPTUREBLT);
    ReleaseDC(NULL, sc);
    CURSORINFO ci;
    memset(&ci, 0, sizeof ci);
    ci.cbSize = sizeof ci;
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
        ICONINFO ii;
        if (GetIconInfo(ci.hCursor, &ii)) {
            DrawIconEx(gd.mem, ci.ptScreenPos.x - (int)ii.xHotspot, ci.ptScreenPos.y - (int)ii.yHotspot,
                       ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
            if (ii.hbmMask)
                DeleteObject(ii.hbmMask);
            if (ii.hbmColor)
                DeleteObject(ii.hbmColor);
        }
    }
    GdiFlush();
    /* changed 64x64 tiles, merged along each tile row */
    static RECT r[4096];
    int nr = 0;
    for (int ty = 0; ty < h && nr < 4096; ty += 64) {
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
        st.cap_ms += (double)(qpc() - t0);
        ok = send_frame(gd.bits, (size_t)w * 4, r, nr, t0, (*seq)++, 1);
    }
    Sleep(15);
    return ok ? 1 : -1;
}

static void stats_tick(uint64_t *last, int capture)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t now = qpc();
    if (now - *last < (uint64_t)f.QuadPart)
        return;
    double secs = (double)(now - *last) / (double)f.QuadPart;
    char line[256];
    snprintf(line, sizeof line,
             "%s: %.1f frames/s, %.1f MB/s, %.1f rects/frame, %.2f ms capture+copy per frame",
             capture == 1 ? "duplication" : "gdi", st.frames / secs, (double)st.bytes / 1048576.0 / secs,
             st.frames ? (double)st.rects / st.frames : 0.0,
             st.frames ? st.cap_ms * 1000.0 / (double)f.QuadPart / st.frames : 0.0);
    logf_("%s\n", line);
    send_msg(FV_STATS, line, strlen(line), NULL, 0);
    memset(&st, 0, sizeof st);
    *last = now;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
    (void)inst;
    (void)prev;
    (void)cmd;
    (void)show;
    int argc = 0, seconds = 0, force_gdi = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wchar_t logpath[MAX_PATH + 32] = L"";
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"-seconds") && i + 1 < argc)
            seconds = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"-gdi"))
            force_gdi = 1;
        else if (!wcscmp(argv[i], L"-log") && i + 1 < argc)
            wcsncpy(logpath, argv[++i], MAX_PATH);
    }
    if (!logpath[0]) {
        DWORD n = GetModuleFileNameW(NULL, logpath, MAX_PATH);
        while (n && logpath[n - 1] != L'\\')
            n--;
        wcscpy(logpath + n, L"vslop-screen.log");
    }
    g_log = _wfopen(logpath, L"w");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    InitializeCriticalSection(&g_send_lock);
    InitializeCriticalSection(&g_mark_lock);
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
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
        HANDLE it = CreateThread(NULL, 0, input_thread, NULL, 0, NULL);
        uint32_t seq = 0;
        int capture = 0;
        uint64_t last = qpc();
        ULONGLONG retry_dda = 0;
        while (!g_dead && (!end || GetTickCount64() < end)) {
            if (capture != 1 && !force_gdi && GetTickCount64() >= retry_dda) {
                if (dda_open()) {
                    capture = 1;
                    send_hello(1);
                } else {
                    retry_dda = GetTickCount64() + 5000;
                }
            }
            if (capture != 1 && capture != 2) {
                capture = 2;
                gd.w = 0; /* sends its HELLO */
            }
            int r = capture == 1 ? dda_round(&seq) : gdi_round(&seq);
            if (r < 0)
                break;
            if (r == 0) { /* lost: reopen (desktop switch, mode change) */
                dda_close();
                capture = 0;
                Sleep(200);
                retry_dda = 0;
                if (!dda_open()) {
                    retry_dda = GetTickCount64() + 2000;
                } else {
                    capture = 1;
                    send_hello(1);
                }
            }
            stats_tick(&last, capture);
            /* the primary display changed (the virtual monitor made primary
             * after logon): capture the new one */
            static ULONGLONG next_check;
            if (capture == 1 && GetTickCount64() >= next_check) {
                next_check = GetTickCount64() + 1000;
                MONITORINFOEXW mi;
                mi.cbSize = sizeof mi;
                POINT z = {0, 0};
                if (GetMonitorInfoW(MonitorFromPoint(z, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO *)&mi) &&
                    wcscmp(mi.szDevice, g_out_name)) {
                    logf_("primary display is now %ls (was %ls): switching\n", mi.szDevice, g_out_name);
                    dda_close();
                    capture = 0;
                    retry_dda = 0;
                }
            }
        }
        logf_("connection ended\n");
        dda_close();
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
