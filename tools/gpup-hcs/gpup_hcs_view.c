// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * gpup_hcs_view - a live window on an HCS VM's screen (Option C step 5b,
 * docs/GPUP_PLAN.md).
 *
 * The VM worker serves the synthetic video, keyboard and mouse as an RDP
 * "basic session" on a named pipe when the create document asks for it:
 *     "VideoMonitor":{..., "ConnectionOptions":{"NamedPipe":
 *         "\\\\.\\pipe\\NAME.BasicSession","AccessSids":["<user SID>"]}}
 * (gpup_hcs_probe windows adds that). It is the same session a Hyper-V
 * console window shows before the guest logs on: it comes from the VM
 * worker, not from the guest, so it needs no guest software, no RDP
 * server in the guest and no enhanced session (Windows 11 Home works).
 *
 * This program is the client side: a resizable Win32 window that hosts
 * Windows' own RDP ActiveX control (mstscax.dll, through system atl.dll's
 * "AtlAxWin" window) and hands it a stream connected to that pipe by
 * RdpBase.dll's named-pipe connector. Keyboard and mouse go to the VM
 * through the control. The picture is scaled to the window (SmartSizing).
 *
 * usage: gpup_hcs_view --pipe \\.\pipe\NAME.BasicSession [--name TEXT]
 *            [--res WxH] [--parent PID] [--measure FILE]
 *   --pipe     the VideoMonitor ConnectionOptions pipe
 *   --name     shown in the title: "VirtualSlop - TEXT (engine: Hyper-V HCS)"
 *   --res      the VM's resolution, for the first window size (1600x900)
 *   --parent   close when that process ends (gpup_hcs_probe passes itself)
 *   --measure  write, once a second, how often the picture in the window
 *              changed and the longest gap between changes (the window is
 *              copied from the screen every 5 ms and compared); gaps over
 *              50 ms are written with a timestamp. Measures what the host
 *              user sees, guest render + RDP + host composition together.
 * Until the pipe answers (VM still starting) and after a disconnect (guest
 * restart), it retries every 2 s. Closing the window does not stop the VM.
 *
 * Facts used (no code taken): the RDP ActiveX interfaces are Microsoft's
 * public mstscax documentation; the pipe connector's interface layout,
 * GUIDs, the ConnectionOptions document and the client settings
 * (AuthenticationLevel 0, EnableCredSspSupport false, NegotiateSecurityLayer
 * true) were read from NanaBox (github.com/M2Team/NanaBox, MIT,
 * NanaBox/RdpBase.h, MainWindow.cpp, ConfigurationManager.cpp). Written
 * fresh in C.
 *
 * Build: x86_64-w64-mingw32-gcc -O2 -Wall -municode -mwindows -s \
 *            -o build/gpup_hcs_view.exe tools/gpup-hcs/gpup_hcs_view.c \
 *            -lole32 -loleaut32 -luuid -lgdi32 -luser32 -lshell32 -lwinmm
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

/* ---- GUIDs ---- */
static const GUID CLSID_MsRdpClient10NSFS = /* MsRdpClient10NotSafeForScripting */
    {0xa0c63c30, 0xf08d, 0x4ab4, {0x90, 0x7c, 0x34, 0x90, 0x5d, 0x77, 0x0c, 0x7d}};
static const GUID IID_IMsRdpClientAdvSettings = /* IMsRdpClientAdvancedSettings */
    {0x3c65b4ab, 0x12b3, 0x465b, {0xac, 0xd4, 0xb8, 0xda, 0xd3, 0xbf, 0xf9, 0xe2}};
static const GUID CLSID_RdpPipeConnector =
    {0xFB332AE7, 0x0088, 0x4208, {0x92, 0xB7, 0x20, 0x41, 0x0C, 0xA8, 0x38, 0x2B}};
static const GUID IID_IRdpPipeConnector =
    {0x4ACF942D, 0xEADC, 0x45BF, {0x8E, 0xA8, 0x79, 0x3F, 0xE3, 0xCE, 0x31, 0xE8}};
static const GUID IID_IRdpPipeCallbacks =
    {0xD923EFE9, 0x0A6D, 0x4344, {0x92, 0xB3, 0x16, 0x42, 0x29, 0xDB, 0x8D, 0x2D}};
static const GUID CLSID_RdpStaContext =
    {0xFB332AE7, 0x0055, 0x4208, {0x92, 0xB7, 0x20, 0x41, 0x0C, 0xA8, 0x38, 0x2B}};
static const GUID IID_IRdpPlatformContext =
    {0xFB332AE7, 0x000E, 0x4208, {0x92, 0xB7, 0x20, 0x41, 0x0C, 0xA8, 0x38, 0x2B}};

/* Vtable slots (IUnknown 0-2). IRDPENCNamedPipeDirectConnector:
 * InitializeInstance 3, TerminateInstance 4, StartConnect 5.
 * IRDPENCPlatformContext: ... InitializeInstance 12, TerminateInstance 13.
 * IMsRdpClientAdvancedSettings: put_ConnectWithEndpoint 135 (IDispatch 7 +
 * IMsTscAdvancedSettings + its own entries before it). */
typedef HRESULT(STDMETHODCALLTYPE *fn_v)(void *);
typedef HRESULT(STDMETHODCALLTYPE *fn_p)(void *, const void *);
#define VT_FN(obj, i) ((*(void ***)(obj))[i])
#define SLOT_CONN_INIT 3
#define SLOT_CONN_TERM 4
#define SLOT_CONN_START 5
#define SLOT_CTX_INIT 12
#define SLOT_CTX_TERM 13
#define SLOT_CONNECT_WITH_ENDPOINT 135

typedef HRESULT(WINAPI *pRDPBASE_CreateInstance)(IUnknown *, REFCLSID, REFIID, void **);
typedef BOOL(WINAPI *pAtlAxWinInit)(void);
typedef HRESULT(WINAPI *pAtlAxAttachControl)(IUnknown *, HWND, IUnknown **);

#define WM_APP_CONNECTED (WM_APP + 1)
#define WM_APP_CONN_ERROR (WM_APP + 2)
#define TIMER_POLL 1

static HWND g_main, g_ax;
static IUnknown *g_ctl;      /* the RDP control */
static IDispatch *g_ctl_disp; /* its IDispatch */
static IUnknown *g_ctx;      /* platform context */
static IUnknown *g_conn;     /* current pipe connector */
static pRDPBASE_CreateInstance g_rdpbase_create;
static wchar_t *g_pipe;
static int g_res_w = 1600, g_res_h = 900;
static HANDLE g_parent;
static FILE *g_log;
static int g_state; /* 0 idle, 1 pipe connecting, 2 RDP connecting/connected */
static ULONGLONG g_state_since;
static int g_was_connected;
static volatile LONG g_rdp_state = -1; /* last Connected value, for the measuring thread */
static volatile LONG g_quit;
static pAtlAxAttachControl g_ax_attach;
static HINSTANCE g_inst;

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

static void fatal(const wchar_t *what, HRESULT hr)
{
    wchar_t m[512];
    _snwprintf(m, 511, L"%ls failed: 0x%08lX", what, (unsigned long)hr);
    m[511] = 0;
    logf_("%ls\n", m);
    MessageBoxW(NULL, m, L"VirtualSlop viewer", MB_ICONERROR);
    ExitProcess(2);
}

/* ---- IDispatch helpers (the control is a dual interface) ---- */
static HRESULT disp_put(IDispatch *d, const wchar_t *name, VARIANT v)
{
    DISPID id, named = DISPID_PROPERTYPUT;
    LPOLESTR n = (LPOLESTR)name;
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr))
        return hr;
    DISPPARAMS p = {&v, &named, 1, 1};
    return IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT, &p,
                            NULL, NULL, NULL);
}

static HRESULT disp_get(IDispatch *d, const wchar_t *name, VARIANT *out)
{
    DISPID id;
    LPOLESTR n = (LPOLESTR)name;
    VariantInit(out);
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr))
        return hr;
    DISPPARAMS p = {NULL, NULL, 0, 0};
    return IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &p,
                            out, NULL, NULL);
}

static HRESULT disp_call0(IDispatch *d, const wchar_t *name)
{
    DISPID id;
    LPOLESTR n = (LPOLESTR)name;
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr))
        return hr;
    DISPPARAMS p = {NULL, NULL, 0, 0};
    return IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &p, NULL,
                            NULL, NULL);
}

static void put_long(IDispatch *d, const wchar_t *name, LONG val)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = val;
    HRESULT hr = disp_put(d, name, v);
    logf_("%ls = %ld: 0x%08lX\n", name, (long)val, (unsigned long)hr);
}

static void put_bool(IDispatch *d, const wchar_t *name, int val)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    HRESULT hr = disp_put(d, name, v);
    logf_("%ls = %d: 0x%08lX\n", name, val, (unsigned long)hr);
}

static void put_str(IDispatch *d, const wchar_t *name, const wchar_t *val)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(val);
    HRESULT hr = disp_put(d, name, v);
    VariantClear(&v);
    logf_("%ls = \"%ls\": 0x%08lX\n", name, val, (unsigned long)hr);
}

/* A sub-object property (AdvancedSettings9, SecuredSettings3) as IDispatch. */
static IDispatch *sub_object(const wchar_t *name)
{
    VARIANT v;
    HRESULT hr = disp_get(g_ctl_disp, name, &v);
    if (FAILED(hr) || v.vt != VT_DISPATCH || !v.pdispVal) {
        logf_("%ls: 0x%08lX (vt %d)\n", name, (unsigned long)hr, v.vt);
        VariantClear(&v);
        return NULL;
    }
    return v.pdispVal; /* the reference moves to the caller */
}

/* ---- the pipe connector's callback object ---- */
typedef struct {
    const void *vtbl;
    LONG refs;
} callbacks;

static HRESULT STDMETHODCALLTYPE cb_qi(callbacks *self, REFIID riid, void **out)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IRdpPipeCallbacks)) {
        *out = self;
        InterlockedIncrement(&self->refs);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE cb_addref(callbacks *self)
{
    return (ULONG)InterlockedIncrement(&self->refs);
}
static ULONG STDMETHODCALLTYPE cb_release(callbacks *self)
{
    return (ULONG)InterlockedDecrement(&self->refs); /* static object */
}
/* Called on the STA (this thread) as far as known; posted anyway so the
 * control is only touched from the window procedure. */
static void STDMETHODCALLTYPE cb_completed(callbacks *self, IUnknown *stream)
{
    (void)self;
    if (stream)
        IUnknown_AddRef(stream);
    PostMessageW(g_main, WM_APP_CONNECTED, 0, (LPARAM)stream);
}
static void STDMETHODCALLTYPE cb_error(callbacks *self, HRESULT hr)
{
    (void)self;
    PostMessageW(g_main, WM_APP_CONN_ERROR, (WPARAM)(ULONG)hr, 0);
}
static const struct {
    void *qi, *addref, *release, *completed, *error;
} cb_vtbl = {(void *)cb_qi, (void *)cb_addref, (void *)cb_release, (void *)cb_completed,
             (void *)cb_error};
static callbacks g_cb = {&cb_vtbl, 1};

static void drop_connector(void)
{
    if (g_conn) {
        ((fn_v)VT_FN(g_conn, SLOT_CONN_TERM))(g_conn);
        IUnknown_Release(g_conn);
        g_conn = NULL;
    }
}

static void start_pipe(void)
{
    drop_connector();
    HRESULT hr = g_rdpbase_create(g_ctx, &CLSID_RdpPipeConnector, &IID_IRdpPipeConnector,
                                  (void **)&g_conn);
    if (SUCCEEDED(hr))
        hr = ((fn_p)VT_FN(g_conn, SLOT_CONN_INIT))(g_conn, &g_cb);
    if (SUCCEEDED(hr))
        hr = ((fn_p)VT_FN(g_conn, SLOT_CONN_START))(g_conn, g_pipe);
    if (FAILED(hr)) {
        logf_("pipe connector: 0x%08lX\n", (unsigned long)hr);
        drop_connector();
        g_state = 0;
    } else {
        g_state = 1;
    }
    g_state_since = GetTickCount64();
}

static void on_pipe_connected(IUnknown *stream)
{
    IUnknown *adv = NULL;
    HRESULT hr = IUnknown_QueryInterface(g_ctl, &IID_IMsRdpClientAdvSettings, (void **)&adv);
    if (FAILED(hr)) {
        /* the advanced settings are a separate object on the control */
        IDispatch *a = sub_object(L"AdvancedSettings9");
        if (a) {
            hr = IDispatch_QueryInterface(a, &IID_IMsRdpClientAdvSettings, (void **)&adv);
            IDispatch_Release(a);
        }
    }
    if (SUCCEEDED(hr) && adv) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UNKNOWN;
        v.punkVal = stream;
        hr = ((fn_p)VT_FN(adv, SLOT_CONNECT_WITH_ENDPOINT))(adv, &v);
        IUnknown_Release(adv);
    }
    logf_("ConnectWithEndpoint: 0x%08lX\n", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        hr = disp_call0(g_ctl_disp, L"Connect");
        logf_("Connect: 0x%08lX\n", (unsigned long)hr);
    }
    if (stream)
        IUnknown_Release(stream);
    g_state = SUCCEEDED(hr) ? 2 : 0;
    g_state_since = GetTickCount64();
    SetFocus(g_ax);
}

/* 0 not connected, 1 connected, 2 connecting */
static LONG connected_state(void)
{
    VARIANT v;
    if (FAILED(disp_get(g_ctl_disp, L"Connected", &v)))
        return -1;
    LONG r = v.vt == VT_I2 ? v.iVal : v.vt == VT_I4 ? v.lVal : -1;
    VariantClear(&v);
    return r;
}

/* ---- measuring what the window shows ---- */
static struct {
    HDC mem;
    HBITMAP bmp;
    void *bits;
    int w, h;
    unsigned long long last_hash;
    ULONGLONG last_change, sec_start, longest;
    unsigned changes, samples;
} m;

static unsigned long long frame_hash(const unsigned *px, int w, int h)
{
    unsigned long long x = 1469598103934665603ull;
    for (int y = 0; y < h; y += 2) {
        const unsigned *row = px + (size_t)y * (size_t)w;
        for (int i = 0; i < w; i += 2) {
            x ^= row[i];
            x *= 1099511628211ull;
        }
    }
    return x;
}

static void measure_tick(void)
{
    RECT r;
    if (!GetClientRect(g_ax, &r))
        return;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0)
        return;
    if (w != m.w || h != m.h || !m.mem) {
        if (m.bmp)
            DeleteObject(m.bmp);
        if (!m.mem)
            m.mem = CreateCompatibleDC(NULL);
        BITMAPINFO bi;
        ZeroMemory(&bi, sizeof bi);
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        m.bmp = CreateDIBSection(m.mem, &bi, DIB_RGB_COLORS, &m.bits, NULL, 0);
        if (!m.bmp)
            return;
        SelectObject(m.mem, m.bmp);
        m.w = w;
        m.h = h;
    }
    POINT o = {0, 0};
    ClientToScreen(g_ax, &o);
    HDC screen = GetDC(NULL);
    BitBlt(m.mem, 0, 0, w, h, screen, o.x, o.y, SRCCOPY);
    ReleaseDC(NULL, screen);
    GdiFlush();
    ULONGLONG now = GetTickCount64();
    unsigned long long hsh = frame_hash(m.bits, w, h);
    m.samples++;
    if (!m.sec_start) {
        m.sec_start = m.last_change = now;
        m.last_hash = hsh;
    }
    if (hsh != m.last_hash) {
        ULONGLONG gap = now - m.last_change;
        if (gap > 50 && g_rdp_state == 1)
            logf_("gap %llu ms without a change in the window\n", gap);
        if (gap > m.longest)
            m.longest = gap;
        m.last_change = now;
        m.last_hash = hsh;
        m.changes++;
    }
    if (now - m.sec_start >= 1000) {
        logf_("window: %u changes/s, longest gap %llu ms, %u samples, %dx%d, rdp %ld\n",
              m.changes, m.longest, m.samples, w, h, (long)g_rdp_state);
        m.sec_start = now;
        m.changes = m.samples = 0;
        m.longest = 0;
    }
}

/* Copies the window every 5 ms (timer resolution 1 ms) on its own thread:
 * WM_TIMER cannot go below ~10-16 ms. Touches only GDI, never the control. */
static DWORD WINAPI measure_thread(void *arg)
{
    (void)arg;
    timeBeginPeriod(1);
    while (!g_quit) {
        measure_tick();
        Sleep(5);
    }
    timeEndPeriod(1);
    return 0;
}

static void create_control(void);

static void layout(void)
{
    RECT r;
    GetClientRect(g_main, &r);
    if (g_ax)
        MoveWindow(g_ax, 0, 0, r.right, r.bottom, TRUE);
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        layout();
        return 0;
    case WM_SETFOCUS:
        if (g_ax)
            SetFocus(g_ax);
        return 0;
    case WM_APP_CONNECTED:
        logf_("pipe connected\n");
        on_pipe_connected((IUnknown *)lp);
        return 0;
    case WM_APP_CONN_ERROR:
        logf_("pipe connector error 0x%08lX (VM not up yet?), retrying\n", (unsigned long)wp);
        drop_connector();
        g_state = 0;
        g_state_since = GetTickCount64();
        return 0;
    case WM_TIMER:
        if (g_parent && WaitForSingleObject(g_parent, 0) == WAIT_OBJECT_0) {
            logf_("the VM's process ended\n");
            DestroyWindow(h);
            return 0;
        }
        {
            ULONGLONG age = GetTickCount64() - g_state_since;
            if (g_state == 0 && age >= 2000) {
                start_pipe();
            } else if (g_state == 1 && age >= 20000) {
                logf_("pipe connect took 20 s, starting over\n");
                start_pipe();
            } else if (g_state == 2 && age >= 3000) {
                LONG c = connected_state();
                g_rdp_state = c;
                if (c == 1 && !g_was_connected) {
                    logf_("RDP connected\n");
                    g_was_connected = 1;
                } else if (c == 0 || (c == 2 && age >= 30000)) {
                    logf_(c ? "RDP still connecting after 30 s, retrying\n"
                            : "RDP not connected (guest restarting?), retrying\n");
                    g_was_connected = 0;
                    drop_connector();
                    create_control();
                    g_state = 0;
                    g_state_since = GetTickCount64();
                }
            }
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void setup_control(void)
{
    /* settings from NanaBox's client set-up (facts): no server
     * authentication, no CredSSP, negotiate the security layer */
    IDispatch *adv = sub_object(L"AdvancedSettings9");
    if (adv) {
        put_long(adv, L"AuthenticationLevel", 0);
        put_bool(adv, L"EnableCredSspSupport", 0);
        put_bool(adv, L"NegotiateSecurityLayer", 1);
        put_bool(adv, L"EnableAutoReconnect", 0);
        put_bool(adv, L"SmartSizing", 1); /* scale to the window */
        put_bool(adv, L"GrabFocusOnConnect", 1);
        put_long(adv, L"MinInputSendInterval", 5);
        IDispatch_Release(adv);
    }
    IDispatch *sec = sub_object(L"SecuredSettings3");
    if (!sec)
        sec = sub_object(L"SecuredSettings2");
    if (sec) {
        put_long(sec, L"KeyboardHookMode", 1); /* Win/Alt+Tab go to the VM */
        IDispatch_Release(sec);
    }
    put_long(g_ctl_disp, L"DesktopWidth", g_res_w);
    put_long(g_ctl_disp, L"DesktopHeight", g_res_h);
    put_long(g_ctl_disp, L"ColorDepth", 32);
    put_str(g_ctl_disp, L"ConnectingText", L"Connecting to the VM ...");
}

/* A fresh RDP control in a fresh AtlAxWin child (also after a disconnect:
 * the control is not reused for a second connection). */
static void create_control(void)
{
    if (g_ctl) {
        disp_call0(g_ctl_disp, L"Disconnect");
        IDispatch_Release(g_ctl_disp);
        IUnknown_Release(g_ctl);
        g_ctl_disp = NULL;
        g_ctl = NULL;
    }
    if (g_ax)
        DestroyWindow(g_ax);
    RECT r;
    GetClientRect(g_main, &r);
    g_ax = CreateWindowExW(0, L"AtlAxWin", NULL, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0,
                           r.right, r.bottom, g_main, NULL, g_inst, NULL);
    if (!g_ax)
        fatal(L"the AtlAxWin window", HRESULT_FROM_WIN32(GetLastError()));
    HRESULT hr = CoCreateInstance(&CLSID_MsRdpClient10NSFS, NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IUnknown, (void **)&g_ctl);
    if (FAILED(hr))
        fatal(L"creating the RDP control (mstscax)", hr);
    hr = IUnknown_QueryInterface(g_ctl, &IID_IDispatch, (void **)&g_ctl_disp);
    if (FAILED(hr))
        fatal(L"the RDP control's IDispatch", hr);
    hr = g_ax_attach(g_ctl, g_ax, NULL);
    if (FAILED(hr))
        fatal(L"AtlAxAttachControl", hr);
    setup_control();
}

static void usage(void)
{
    MessageBoxW(NULL,
                L"usage: gpup_hcs_view --pipe \\\\.\\pipe\\NAME.BasicSession [--name TEXT]\n"
                L"           [--res WxH] [--parent PID] [--measure FILE]",
                L"VirtualSlop viewer", MB_ICONINFORMATION);
    ExitProcess(1);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev;
    (void)cmdline;
    g_inst = inst;
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const wchar_t *name = L"VM", *measure = NULL;
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"--pipe") && i + 1 < argc)
            g_pipe = argv[++i];
        else if (!wcscmp(argv[i], L"--name") && i + 1 < argc)
            name = argv[++i];
        else if (!wcscmp(argv[i], L"--res") && i + 1 < argc) {
            if (swscanf(argv[++i], L"%dx%d", &g_res_w, &g_res_h) != 2 || g_res_w < 320 ||
                g_res_h < 200 || g_res_w > 7680 || g_res_h > 4320)
                usage();
        } else if (!wcscmp(argv[i], L"--parent") && i + 1 < argc) {
            DWORD pid = (DWORD)wcstoul(argv[++i], NULL, 10);
            g_parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
        } else if (!wcscmp(argv[i], L"--measure") && i + 1 < argc)
            measure = argv[++i];
        else
            usage();
    }
    if (!g_pipe || wcsncmp(g_pipe, L"\\\\.\\pipe\\", 9))
        usage();
    if (measure) {
        g_log = _wfopen(measure, L"w");
        if (!g_log)
            fatal(L"opening the --measure file", HRESULT_FROM_WIN32(GetLastError()));
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HRESULT hr = OleInitialize(NULL);
    if (FAILED(hr))
        fatal(L"OleInitialize", hr);
    HMODULE rdpbase = LoadLibraryExW(L"rdpbase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE atl = LoadLibraryExW(L"atl.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!rdpbase || !atl)
        fatal(L"loading rdpbase.dll/atl.dll", HRESULT_FROM_WIN32(GetLastError()));
    g_rdpbase_create =
        (pRDPBASE_CreateInstance)(void (*)(void))GetProcAddress(rdpbase, "RDPBASE_CreateInstance");
    pAtlAxWinInit ax_init = (pAtlAxWinInit)(void (*)(void))GetProcAddress(atl, "AtlAxWinInit");
    g_ax_attach =
        (pAtlAxAttachControl)(void (*)(void))GetProcAddress(atl, "AtlAxAttachControl");
    if (!g_rdpbase_create || !ax_init || !g_ax_attach)
        fatal(L"finding RDPBASE_CreateInstance/AtlAxWinInit/AtlAxAttachControl", E_NOINTERFACE);
    if (!ax_init())
        fatal(L"AtlAxWinInit", E_FAIL);

    hr = g_rdpbase_create(NULL, &CLSID_RdpStaContext, &IID_IRdpPlatformContext, (void **)&g_ctx);
    if (SUCCEEDED(hr))
        hr = ((fn_v)VT_FN(g_ctx, SLOT_CTX_INIT))(g_ctx);
    if (FAILED(hr))
        fatal(L"the RDP platform context", hr);

    wchar_t title[512];
    _snwprintf(title, 511, L"VirtualSlop \x2014 %ls (engine: Hyper-V HCS)", name);
    title[511] = 0;

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"VirtualSlopHcsView";
    wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    RegisterClassExW(&wc);

    /* first size: the VM's resolution, at most 90% of the work area */
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int cw = g_res_w, ch = g_res_h;
    int maxw = (work.right - work.left) * 9 / 10, maxh = (work.bottom - work.top) * 9 / 10;
    if (cw > maxw) {
        ch = ch * maxw / cw;
        cw = maxw;
    }
    if (ch > maxh) {
        cw = cw * maxh / ch;
        ch = maxh;
    }
    RECT wr = {0, 0, cw, ch};
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
    g_main = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left,
                             wr.bottom - wr.top, NULL, NULL, inst, NULL);
    if (!g_main)
        fatal(L"CreateWindowEx", HRESULT_FROM_WIN32(GetLastError()));
    create_control();
    logf_("viewer up, pipe %ls\n", g_pipe);

    ShowWindow(g_main, show);
    UpdateWindow(g_main);
    layout();
    start_pipe();
    SetTimer(g_main, TIMER_POLL, 500, NULL);
    HANDLE mt = g_log ? CreateThread(NULL, 0, measure_thread, NULL, 0, NULL) : NULL;

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_quit = 1;
    if (mt) {
        WaitForSingleObject(mt, 2000);
        CloseHandle(mt);
    }
    disp_call0(g_ctl_disp, L"Disconnect");
    drop_connector();
    if (g_ctx) {
        ((fn_v)VT_FN(g_ctx, SLOT_CTX_TERM))(g_ctx);
        IUnknown_Release(g_ctx);
    }
    IDispatch_Release(g_ctl_disp);
    IUnknown_Release(g_ctl);
    OleUninitialize();
    if (g_log)
        fclose(g_log);
    return 0;
}
