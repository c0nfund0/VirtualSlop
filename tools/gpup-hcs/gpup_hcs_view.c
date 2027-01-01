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
 *            [--res WxH] [--parent PID] [--measure FILE] [--events on|off]
 *            [--reuse on|off]
 *   --pipe     the VideoMonitor ConnectionOptions pipe
 *   --name     shown in the title: "VirtualSlop - TEXT (engine: Hyper-V HCS)"
 *   --res      the VM's resolution, for the first window size (1600x900)
 *   --parent   close when that process ends (gpup_hcs_probe passes itself)
 *   --embed    HWND: a child window filling that window's client area, no
 *              frame of its own (run 13: gpup_hcs_fastview's one window
 *              shows it until the fast stream is up); closes with it
 *   --measure  write, once a second, how often the picture in the window
 *              changed and the longest gap between changes (the window is
 *              copied from the screen every 5 ms and compared); gaps over
 *              50 ms are written with a timestamp. Measures what the host
 *              user sees, guest render + RDP + host composition together.
 *   --events   off (default): no event sink (run 6: with one, every
 *              connection ended at once); on: take the session state from
 *              the control's events (IMsTscAxEvents, an agile sink now),
 *              log disconnect reasons
 *   --diag     once a second: the control's own window (handle, rect,
 *              visible), our child windows, and white share and checksum
 *              of PrintWindow(control) against the screen copy
 *   --reuse    off (default): a new control for every connection attempt
 *              (run 4: worked); on: reconnect the same control (run 5:
 *              every attempt after the first failure ended at once with
 *              "reason 4, an internal error")
 *   Either way, when the window shows no change in the 10 s after a
 *   Connect, the attempt is dropped and made again.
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
#include <ocidl.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <io.h>
#include <fcntl.h>
/* a file for writing through CreateFile (no CRT creation mode; this user's
 * default access), as a stdio stream; append: at its end, kept */
static FILE *gv_open(const char *path, int append)
{
    HANDLE h = CreateFileA(path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL, append ? OPEN_ALWAYS : CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, append ? _O_APPEND : 0);
    if (fd < 0) { CloseHandle(h); return NULL; }
    FILE *f = _fdopen(fd, append ? "ab" : "wb");
    if (!f) _close(fd);
    return f;
}
#include <string.h>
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
static const GUID DIID_IMsTscAxEvents =
    {0x336d5562, 0xefa8, 0x482e, {0x8c, 0xb3, 0xc5, 0xc0, 0xfc, 0x7a, 0x7d, 0xb6}};
static const GUID IID_IMsRdpExtendedSettings =
    {0x302d8188, 0x0052, 0x4807, {0x80, 0x6a, 0x36, 0x2b, 0x62, 0x8f, 0x9a, 0xc5}};
static const GUID IID_IAgileObject_ =
    {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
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
#define WM_APP_RDP_EVENT (WM_APP + 3) /* wParam DISPID, lParam first argument */
/* IMsTscAxEvents DISPIDs (public mstscax interface) */
#define EV_CONNECTING 1
#define EV_CONNECTED 2
#define EV_LOGINCOMPLETE 3
#define EV_DISCONNECTED 4
#define EV_FATALERROR 10
#define EV_WARNING 11
#define EV_DESKTOPSIZE 12
#define EV_LOGONERROR 22
#define TIMER_POLL 1
#define WM_APP_RDPFRESH (WM_APP + 31) /* run 21, to the host window: a new picture (1 size, 2 pixels) */
#define WM_APP_WATCH (WM_APP + 32)    /* run 21, from it: watch the picture for a change, 3 s */
static ULONGLONG g_watch_until, g_watch_since;
static unsigned long long g_watch_h0, g_watch_last;
#define WM_APP_PIPECMD (WM_APP + 9) /* run 19: a command from the view's pipe, lParam struct view_req */

static HWND g_main, g_ax;
static IUnknown *g_ctl;      /* the RDP control */
static IDispatch *g_ctl_disp; /* its IDispatch */
static IUnknown *g_ctx;      /* platform context */
static IUnknown *g_conn;     /* current pipe connector */
static pRDPBASE_CreateInstance g_rdpbase_create;
static wchar_t *g_pipe;
static int g_res_w = 1600, g_res_h = 900;
static HANDLE g_parent;
static int g_events = 0, g_reuse = 0, g_need_new, g_diag;
static FILE *g_log;
static HWND g_embed; /* --embed: the host window this one is a child of */
static int g_state; /* 0 idle, 1 pipe connecting, 2 RDP session (until OnDisconnected) */
static ULONGLONG g_state_since;
static volatile LONG g_rdp_state = -1; /* from the events: 1 connected, 0 not, for the measurer */
static IConnectionPoint *g_cp;
static DWORD g_cp_cookie;
static const char *g_exit_reason = "message loop ended";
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

/* ---- IMsTscAxEvents sink: the control's state comes only from these
 * (run 4: polling the Connected property gave -1/0 while the picture was
 * live, and the reconnects it caused ended in a silent exit) ---- */
typedef struct {
    const void *vtbl;
    LONG refs;
} events;

static HRESULT STDMETHODCALLTYPE ev_qi(events *self, REFIID riid, void **out)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IDispatch) ||
        IsEqualGUID(riid, &DIID_IMsTscAxEvents) || IsEqualGUID(riid, &IID_IAgileObject_)) {
        *out = self;
        InterlockedIncrement(&self->refs);
        return S_OK;
    }
    /* Agile like NanaBox's C++/WinRT sink (IAgileObject + the free-threaded
     * marshaler): the control may call it from another thread without
     * marshaling; Invoke only posts messages, so that is safe. Run 6: a
     * plain sink broke every connection ("reason 4"). */
    if (IsEqualGUID(riid, &IID_IMarshal)) {
        static IUnknown *ftm;
        if (!ftm && FAILED(CoCreateFreeThreadedMarshaler((IUnknown *)self, &ftm)))
            ftm = NULL;
        if (ftm)
            return IUnknown_QueryInterface(ftm, riid, out);
    }
    if (g_diag) {
        wchar_t g[40];
        StringFromGUID2(riid, g, 40);
        logf_("event sink asked for %ls: no\n", g);
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE ev_addref(events *self)
{
    return (ULONG)InterlockedIncrement(&self->refs);
}
static ULONG STDMETHODCALLTYPE ev_release(events *self)
{
    return (ULONG)InterlockedDecrement(&self->refs); /* static object */
}
static HRESULT STDMETHODCALLTYPE ev_count(events *self, UINT *n)
{
    (void)self;
    *n = 0;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE ev_typeinfo(events *self, UINT i, LCID l, void **t)
{
    (void)self;
    (void)i;
    (void)l;
    *t = NULL;
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE ev_ids(events *self, REFIID r, LPOLESTR *n, UINT c, LCID l,
                                        DISPID *ids)
{
    (void)self;
    (void)r;
    (void)n;
    (void)l;
    for (UINT i = 0; i < c; i++)
        ids[i] = DISPID_UNKNOWN;
    return DISP_E_UNKNOWNNAME;
}
static LONG arg_long(DISPPARAMS *p, UINT i) /* i counts from the first argument */
{
    if (!p || i >= p->cArgs)
        return 0;
    VARIANT *v = &p->rgvarg[p->cArgs - 1 - i];
    VARIANT c;
    VariantInit(&c);
    if (FAILED(VariantChangeType(&c, v, 0, VT_I4)))
        return 0;
    return c.lVal;
}
/* Events come on this thread from inside the control; only posted here, so
 * the control is never torn down or reconnected inside its own call. */
static HRESULT STDMETHODCALLTYPE ev_invoke(events *self, DISPID id, REFIID r, LCID l, WORD f,
                                           DISPPARAMS *p, VARIANT *res, EXCEPINFO *e, UINT *ae)
{
    (void)self;
    (void)r;
    (void)l;
    (void)f;
    (void)res;
    (void)e;
    (void)ae;
    switch (id) {
    case EV_CONNECTING:
    case EV_CONNECTED:
    case EV_LOGINCOMPLETE:
    case EV_DISCONNECTED:
    case EV_FATALERROR:
    case EV_WARNING:
    case EV_LOGONERROR:
        PostMessageW(g_main, WM_APP_RDP_EVENT, (WPARAM)id, (LPARAM)arg_long(p, 0));
        break;
    case EV_DESKTOPSIZE:
        PostMessageW(g_main, WM_APP_RDP_EVENT, (WPARAM)id,
                     (LPARAM)((arg_long(p, 0) & 0xffff) | ((arg_long(p, 1) & 0xffff) << 16)));
        break;
    }
    return S_OK;
}
static const struct {
    void *qi, *addref, *release, *count, *typeinfo, *ids, *invoke;
} ev_vtbl = {(void *)ev_qi,       (void *)ev_addref, (void *)ev_release, (void *)ev_count,
             (void *)ev_typeinfo, (void *)ev_ids,    (void *)ev_invoke};
static events g_ev = {&ev_vtbl, 1};

static void advise_events(void)
{
    IConnectionPointContainer *cpc = NULL;
    HRESULT hr = IUnknown_QueryInterface(g_ctl, &IID_IConnectionPointContainer, (void **)&cpc);
    if (SUCCEEDED(hr)) {
        hr = IConnectionPointContainer_FindConnectionPoint(cpc, &DIID_IMsTscAxEvents, &g_cp);
        IConnectionPointContainer_Release(cpc);
    }
    if (SUCCEEDED(hr))
        hr = IConnectionPoint_Advise(g_cp, (IUnknown *)&g_ev, &g_cp_cookie);
    logf_("events advised: 0x%08lX\n", (unsigned long)hr);
}

/* "ExtendedDisconnectReason" and GetErrorDescription(reason, extended) */
static void log_disconnect(LONG reason)
{
    VARIANT ext;
    LONG x = -1;
    if (SUCCEEDED(disp_get(g_ctl_disp, L"ExtendedDisconnectReason", &ext))) {
        VARIANT c;
        VariantInit(&c);
        if (SUCCEEDED(VariantChangeType(&c, &ext, 0, VT_I4)))
            x = c.lVal;
        VariantClear(&ext);
    }
    wchar_t desc[256] = L"";
    DISPID id;
    LPOLESTR n = L"GetErrorDescription";
    if (x >= 0 &&
        SUCCEEDED(IDispatch_GetIDsOfNames(g_ctl_disp, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id))) {
        VARIANT a[2], out;
        VariantInit(&a[0]);
        VariantInit(&a[1]);
        VariantInit(&out);
        a[1].vt = VT_UI4; /* first argument: the disconnect reason */
        a[1].ulVal = (ULONG)reason;
        a[0].vt = VT_I4; /* second: the extended reason */
        a[0].lVal = x;
        DISPPARAMS dp = {a, NULL, 2, 0};
        if (SUCCEEDED(IDispatch_Invoke(g_ctl_disp, id, &IID_NULL, LOCALE_USER_DEFAULT,
                                       DISPATCH_METHOD, &dp, &out, NULL, NULL)) &&
            out.vt == VT_BSTR && out.bstrVal)
            _snwprintf(desc, 255, L"%ls", out.bstrVal);
        desc[255] = 0;
        VariantClear(&out);
    }
    logf_("RDP disconnected: reason %ld (0x%lX), extended %ld%ls%ls\n", (long)reason,
          (unsigned long)reason, (long)x, desc[0] ? L": " : L"", desc);
    if (reason == 4)
        logf_("reason 4 at once is what the VM worker answers without its TLS certificate: "
              "gpup_hcs_probe vmms-cert check\n");
}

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
    if (FAILED(hr))
        g_need_new = !g_reuse;
    else if (!g_events)
        g_rdp_state = 1; /* no events: assume connected, the watchdog checks */
    SetFocus(g_ax);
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

/* ---- --diag ---- */
static BOOL CALLBACK diag_child(HWND w, LPARAM n)
{
    if ((*(int *)n)++ >= 16)
        return FALSE;
    wchar_t cls[64] = L"";
    GetClassNameW(w, cls, 64);
    RECT r;
    GetWindowRect(w, &r);
    MapWindowPoints(NULL, g_main, (POINT *)&r, 2);
    logf_("diag:   child %p %ls (%ld,%ld)-(%ld,%ld) %s parent %p\n", (void *)w, cls, r.left, r.top,
          r.right, r.bottom, IsWindowVisible(w) ? "visible" : "HIDDEN", (void *)GetParent(w));
    return TRUE;
}

/* share of pure white pixels (in %) and a checksum of a 32-bit DIB */
static int g_lit; /* run 21: share of pixels not near black (in %) in the last pixel_stats */
static void pixel_stats(const unsigned *px, int w, int h, int *white, unsigned long long *hash)
{
    unsigned long long x = 1469598103934665603ull, n = 0, wh = 0, lit = 0;
    for (int y = 0; y < h; y += 2)
        for (int i = 0; i < w; i += 2) {
            unsigned c = px[(size_t)y * (size_t)w + (size_t)i] & 0xffffff;
            wh += c == 0xffffff;
            lit += ((c & 0xff) > 0x20) || (((c >> 8) & 0xff) > 0x20) || ((c >> 16) > 0x20);
            n++;
            x = (x ^ c) * 1099511628211ull;
        }
    *white = n ? (int)(wh * 100 / n) : -1;
    *hash = x;
    g_lit = n ? (int)(lit * 100 / n) : 0;
}

/* PrintWindow (what the window itself draws) or a screen copy (what is
 * on screen) of w into a DIB, then pixel_stats */
static int grab_stats(HWND w, int use_print, int *white, unsigned long long *hash)
{
    RECT r;
    if (!GetClientRect(w, &r) || r.right <= 0 || r.bottom <= 0)
        return 0;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = r.right;
    bi.bmiHeader.biHeight = -r.bottom;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    HDC mem = CreateCompatibleDC(NULL);
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    int ok = 0;
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        if (use_print) {
            ok = PrintWindow(w, mem, 1 | 2); /* PW_CLIENTONLY | PW_RENDERFULLCONTENT */
        } else {
            POINT o = {0, 0};
            ClientToScreen(w, &o);
            HDC sc = GetDC(NULL);
            ok = BitBlt(mem, 0, 0, r.right, r.bottom, sc, o.x, o.y, SRCCOPY);
            ReleaseDC(NULL, sc);
        }
        GdiFlush();
        if (ok)
            pixel_stats(bits, r.right, r.bottom, white, hash);
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem);
    return ok;
}

/* run 21: the control's own picture (PrintWindow) */
static int ctl_hash(unsigned long long *hash)
{
    HWND cw = NULL;
    IOleWindow *ow = NULL;
    if (g_ctl && SUCCEEDED(IUnknown_QueryInterface(g_ctl, &IID_IOleWindow, (void **)&ow))) {
        IOleWindow_GetWindow(ow, &cw);
        IOleWindow_Release(ow);
    }
    int white = 0;
    return grab_stats(cw ? cw : g_ax, 1, &white, hash);
}

static void diag_tick(void)
{
    HWND cw = NULL;
    IOleWindow *ow = NULL;
    if (g_ctl && SUCCEEDED(IUnknown_QueryInterface(g_ctl, &IID_IOleWindow, (void **)&ow))) {
        IOleWindow_GetWindow(ow, &cw);
        IOleWindow_Release(ow);
    }
    RECT r = {0, 0, 0, 0};
    if (cw) {
        GetWindowRect(cw, &r);
        MapWindowPoints(NULL, g_main, (POINT *)&r, 2);
    }
    int pw_white = -1, sc_white = -1, ax_white = -1;
    unsigned long long pw_hash = 0, sc_hash = 0, ax_hash = 0;
    if (cw) {
        grab_stats(cw, 1, &pw_white, &pw_hash);
        grab_stats(cw, 0, &sc_white, &sc_hash);
    }
    grab_stats(g_ax, 0, &ax_white, &ax_hash);
    logf_("diag: control window %p (%ld,%ld)-(%ld,%ld) %s; PrintWindow white %d%% #%08llx; "
          "screen white %d%% #%08llx; AtlAxWin on screen white %d%% #%08llx; state %d rdp %ld\n",
          (void *)cw, r.left, r.top, r.right, r.bottom,
          cw ? (IsWindowVisible(cw) ? "visible" : "HIDDEN") : "-", pw_white,
          pw_hash & 0xffffffffull, sc_white, sc_hash & 0xffffffffull, ax_white,
          ax_hash & 0xffffffffull, g_state, (long)g_rdp_state);
    static int every;
    if (every++ % 10 == 0) {
        int n = 0;
        EnumChildWindows(g_main, diag_child, (LPARAM)&n);
    }
}

static void layout(void)
{
    RECT r;
    GetClientRect(g_main, &r);
    if (g_ax)
        MoveWindow(g_ax, 0, 0, r.right, r.bottom, TRUE);
}


/* ---- run 19: the view's command pipe ----
 * \\.\pipe\vslop-hcs-<id>.view (the basic-session pipe's name with ".view"
 * for ".BasicSession"), one line per connection, answered "ok ..." or
 * "error ...". gpup_hcs_probe forwards these from its machine pipe
 * (\\.\pipe\vslop-hcs-<id>.machine), so tools use that one:
 *   keys TOKEN...  scan codes (hex, set 1) through the RDP control
 *                  (IMsRdpClientNonScriptable::SendKeys): "1c" press and
 *                  let go, "+1c" down only, "-1c" up only, "e050" an E0
 *                  key (sent as 0x150: unverified; "50" is keypad 2 / Down
 *                  with Num Lock off). Works without the window's focus.
 *   type TEXT      the text as US-layout key presses (a-z A-Z 0-9 space
 *                  and the main punctuation; "\n" Enter, "\t" Tab)
 *   shot PATH      the view's picture now (PrintWindow of the control,
 *                  full content) as a 32-bit BMP at PATH
 * Local clients only; the pipe's default security (the elevated user,
 * SYSTEM, administrators). */
struct view_req {
    char cmd[1024];
    char ans[160];
};
static int g_kn;
static long g_kdata[512];
static VARIANT_BOOL g_kup[512];
static void kpush(int sc, int up)
{
    if (g_kn < 512) {
        g_kdata[g_kn] = sc;
        g_kup[g_kn++] = up ? VARIANT_TRUE : VARIANT_FALSE;
    }
}
static void kpress(int sc, int shift)
{
    if (shift)
        kpush(0x2a, 0);
    kpush(sc, 0);
    kpush(sc, 1);
    if (shift)
        kpush(0x2a, 1);
}
/* US layout: ASCII to set-1 scan code; bit 8 Shift; 0 none */
static int us_sc(unsigned char c)
{
    static const char *row1 = "1234567890-=", *row1s = "!@#$%^&*()_+";
    static const char *q = "qwertyuiop[]", *qs = "QWERTYUIOP{}";
    static const char *a = "asdfghjkl;'`", *as = "ASDFGHJKL:\"~";
    static const char *z = "\\zxcvbnm,./", *zs = "|ZXCVBNM<>?";
    const char *p;
    if (c == ' ')
        return 0x39;
    if (c == '\n')
        return 0x1c;
    if (c == '\t')
        return 0x0f;
    if (c && (p = strchr(row1, c)))
        return 0x02 + (int)(p - row1);
    if (c && (p = strchr(row1s, c)))
        return 0x100 | (0x02 + (int)(p - row1s));
    if (c && (p = strchr(q, c)))
        return 0x10 + (int)(p - q);
    if (c && (p = strchr(qs, c)))
        return 0x100 | (0x10 + (int)(p - qs));
    if (c && (p = strchr(a, c)))
        return (p - a) == 11 ? 0x29 : 0x1e + (int)(p - a);
    if (c && (p = strchr(as, c)))
        return 0x100 | ((p - as) == 11 ? 0x29 : 0x1e + (int)(p - as));
    if (c && (p = strchr(z, c)))
        return (p - z) == 0 ? 0x2b : 0x2c + (int)(p - z) - 1;
    if (c && (p = strchr(zs, c)))
        return 0x100 | ((p - zs) == 0 ? 0x2b : 0x2c + (int)(p - zs) - 1);
    return 0;
}
static HRESULT send_keys(void)
{
    /* IMsRdpClientNonScriptable {2F079C4C-87B2-4AFD-97AB-20CDB43038AE}:
     * IUnknown 0-2, IMsTscNonScriptable 3-12, NotifyRedirectDeviceChange 13, SendKeys 14 */
    static const IID iid = {0x2F079C4C, 0x87B2, 0x4AFD, {0x97, 0xAB, 0x20, 0xCD, 0xB4, 0x30, 0x38, 0xAE}};
    void *ns = NULL;
    HRESULT hr = g_ctl ? IUnknown_QueryInterface(g_ctl, &iid, &ns) : E_POINTER;
    if (SUCCEEDED(hr)) {
        typedef HRESULT(STDMETHODCALLTYPE * fn_keys)(void *, long, VARIANT_BOOL *, long *);
        hr = ((fn_keys)VT_FN(ns, 14))(ns, g_kn, g_kup, g_kdata);
        IUnknown_Release((IUnknown *)ns);
    }
    return hr;
}
static int write_bmp(const char *path, int *ow, int *oh)
{
    RECT r;
    HWND w = g_ax ? g_ax : g_main;
    if (!GetClientRect(w, &r) || r.right <= 0 || r.bottom <= 0)
        return 0;
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = r.right;
    bi.bmiHeader.biHeight = -r.bottom;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void *bits = NULL;
    HDC mem = CreateCompatibleDC(NULL);
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    int ok = 0;
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        ok = PrintWindow(w, mem, 1 | 2); /* PW_CLIENTONLY | PW_RENDERFULLCONTENT */
        GdiFlush();
        if (ok) {
            FILE *f = gv_open(path, 0);
            DWORD img = (DWORD)r.right * (DWORD)r.bottom * 4;
            BITMAPFILEHEADER fh = {0x4D42, (DWORD)(sizeof fh + sizeof bi.bmiHeader) + img, 0, 0,
                                   (DWORD)(sizeof fh + sizeof bi.bmiHeader)};
            ok = f && fwrite(&fh, sizeof fh, 1, f) == 1 && fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f) == 1 &&
                 fwrite(bits, img, 1, f) == 1;
            if (f && fclose(f))
                ok = 0;
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem);
    *ow = r.right;
    *oh = r.bottom;
    return ok;
}
/* on the window's thread (the control is single-threaded COM) */
static void pipe_cmd(struct view_req *q)
{
    char *c = q->cmd, *arg = strchr(c, ' ');
    if (arg)
        *arg++ = 0;
    else
        arg = c + strlen(c);
    g_kn = 0;
    if (!strcmp(c, "keys")) {
        for (char *t = strtok(arg, " "); t; t = strtok(NULL, " ")) {
            int mode = *t == '+' ? 1 : *t == '-' ? 2 : 0;
            if (mode)
                t++;
            unsigned long v = strtoul(t, NULL, 16);
            int sc = v >= 0xe000 ? (int)(0x100 | (v & 0xff)) : (int)(v & 0xff);
            if (mode == 0) {
                kpush(sc, 0);
                kpush(sc, 1);
            } else {
                kpush(sc, mode == 2);
            }
        }
    } else if (!strcmp(c, "type")) {
        for (const char *t = arg; *t; t++) {
            unsigned char ch = (unsigned char)*t;
            if (ch == '\\' && (t[1] == 'n' || t[1] == 't')) {
                ch = t[1] == 'n' ? '\n' : '\t';
                t++;
            }
            int sc = us_sc(ch);
            if (sc)
                kpress(sc & 0xff, sc & 0x100);
        }
    } else if (!strcmp(c, "shot")) {
        int w = 0, h = 0;
        int ok = write_bmp(arg, &w, &h);
        if (ok)
            snprintf(q->ans, sizeof q->ans, "ok %dx%d", w, h);
        else
            snprintf(q->ans, sizeof q->ans, "error PrintWindow or the file (%lu)", (unsigned long)GetLastError());
        logf_("pipe: shot %s: %s\n", arg, q->ans);
        return;
    } else {
        snprintf(q->ans, sizeof q->ans, "error unknown command (keys, type, shot)");
        return;
    }
    HRESULT hr = g_kn ? send_keys() : S_OK;
    if (SUCCEEDED(hr))
        snprintf(q->ans, sizeof q->ans, "ok %d key events", g_kn);
    else
        snprintf(q->ans, sizeof q->ans, "error SendKeys 0x%08lx", (unsigned long)hr);
    logf_("pipe: %s (%d key events): 0x%08lx\n", c, g_kn, (unsigned long)hr);
}
static DWORD WINAPI view_pipe_thread(void *arg)
{
    (void)arg;
    wchar_t name[256];
    wcsncpy(name, g_pipe, 200);
    name[200] = 0;
    wchar_t *dot = wcsstr(name, L".BasicSession");
    if (!dot)
        return 1;
    wcscpy(dot, L".view");
    for (;;) {
        HANDLE p = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 256, 1024, 0, NULL);
        if (p == INVALID_HANDLE_VALUE)
            return 1;
        if (ConnectNamedPipe(p, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
            static struct view_req q;
            DWORD n = 0;
            memset(&q, 0, sizeof q);
            if (ReadFile(p, q.cmd, sizeof q.cmd - 1, &n, NULL)) {
                q.cmd[n] = 0;
                while (n && (q.cmd[n - 1] == '\n' || q.cmd[n - 1] == '\r'))
                    q.cmd[--n] = 0;
                DWORD_PTR res = 0;
                if (!SendMessageTimeoutW(g_main, WM_APP_PIPECMD, 0, (LPARAM)&q, SMTO_NORMAL, 10000, &res))
                    snprintf(q.ans, sizeof q.ans, "error the window does not answer");
                DWORD w;
                WriteFile(p, q.ans, (DWORD)strlen(q.ans), &w, NULL);
                FlushFileBuffers(p);
            }
        }
        DisconnectNamedPipe(p);
        CloseHandle(p);
    }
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
    case WM_ERASEBKGND:
        return 1; /* the control covers the whole client area */
    case WM_APP_PIPECMD:
        pipe_cmd((struct view_req *)lp);
        return 0;
    case WM_APP_WATCH: /* run 21: the host window waits for this view's new picture */
        g_watch_until = GetTickCount64() + 3000;
        g_watch_since = 0;
        if (!ctl_hash(&g_watch_h0))
            g_watch_h0 = 0;
        g_watch_last = g_watch_h0;
        SetTimer(h, 78, 50, NULL);
        logf_("watch: waiting for a new picture\n");
        return 0;
    case WM_TIMER:
        if (wp == 78) {
            /* run 21: a picture different from the one at the request, not
             * near black, the same for 150 ms */
            unsigned long long hs = 0;
            ULONGLONG now = GetTickCount64();
            if (now > g_watch_until) {
                KillTimer(h, 78);
                logf_("watch: no new picture in 3 s\n");
            } else if (ctl_hash(&hs) && hs != g_watch_h0 && g_lit >= 2) {
                if (hs != g_watch_last || !g_watch_since) {
                    g_watch_last = hs;
                    g_watch_since = now;
                } else if (now - g_watch_since >= 150) {
                    KillTimer(h, 78);
                    logf_("watch: new picture (%d%% lit)\n", g_lit);
                    if (g_embed)
                        PostMessageW(g_embed, WM_APP_RDPFRESH, 2, 0);
                }
            }
            return 0;
        }
        if (wp == 77) {
            /* run 18, embedded: the pointer over the view while the host
             * window is in front: the control gets the focus, so moves
             * and keys reach the guest without a click first */
            POINT pt;
            RECT r;
            HWND fg = GetForegroundWindow(), f = GetFocus();
            if (g_ax && IsWindowVisible(g_main) && fg && fg == GetAncestor(g_embed, GA_ROOT) && GetCursorPos(&pt) &&
                GetWindowRect(g_main, &r) && PtInRect(&r, pt) && f != g_ax && !IsChild(g_ax, f)) {
                SetFocus(g_ax);
                logf_("pointer over the view: focus to the control\n");
            }
            return 0;
        }
        if (g_diag) {
            static int half;
            if (half++ & 1)
                diag_tick();
        }
        if (g_embed && !IsWindow(g_embed)) {
            logf_("the host window closed\n");
            g_exit_reason = "the host window closed";
            DestroyWindow(h);
            return 0;
        }
        if (g_parent && WaitForSingleObject(g_parent, 0) == WAIT_OBJECT_0) {
            logf_("the VM's process ended\n");
            g_exit_reason = "the VM's process ended";
            DestroyWindow(h);
            return 0;
        }
        {
            ULONGLONG age = GetTickCount64() - g_state_since;
            if (g_state == 0 && age >= 2000) {
                if (g_need_new) {
                    logf_("a new control for this attempt\n");
                    create_control();
                    g_need_new = 0;
                }
                start_pipe();
            } else if (g_state == 1 && age >= 20000) {
                logf_("pipe connect took 20 s, starting over\n");
                start_pipe();
            } else if (g_state == 2 && age >= 10000 && m.last_change < g_state_since) {
                /* no picture at all since Connect */
                logf_("no change in the window 10 s after Connect, trying again\n");
                if (g_ctl_disp)
                    disp_call0(g_ctl_disp, L"Disconnect");
                drop_connector();
                g_need_new = !g_reuse;
                g_rdp_state = 0;
                g_state = 0;
                g_state_since = GetTickCount64();
            }
            /* otherwise state 2 ends with OnDisconnected (--events on) */
        }
        return 0;
    case WM_APP_RDP_EVENT:
        switch ((int)wp) {
        case EV_CONNECTING:
            logf_("RDP event: connecting\n");
            break;
        case EV_CONNECTED:
            logf_("RDP event: connected\n");
            g_rdp_state = 1;
            break;
        case EV_LOGINCOMPLETE:
            logf_("RDP event: login complete\n");
            g_rdp_state = 1;
            break;
        case EV_DISCONNECTED:
            g_rdp_state = 0;
            log_disconnect((LONG)lp);
            /* the same control connects again over a new pipe connector,
             * in 2 s (the guest restarting, or the VM going away) */
            drop_connector();
            g_need_new = !g_reuse;
            g_state = 0;
            g_state_since = GetTickCount64();
            break;
        case EV_FATALERROR:
            logf_("RDP event: fatal error %ld\n", (long)lp);
            break;
        case EV_WARNING:
            logf_("RDP event: warning %ld\n", (long)lp);
            break;
        case EV_LOGONERROR:
            logf_("RDP event: logon error %ld\n", (long)lp);
            break;
        case EV_DESKTOPSIZE:
            logf_("RDP event: remote desktop %ldx%ld\n", (long)(lp & 0xffff),
                  (long)((lp >> 16) & 0xffff));
            if (g_embed && GetTickCount64() < g_watch_until) /* run 21 */
                PostMessageW(g_embed, WM_APP_RDPFRESH, 1, lp);
            break;
        }
        return 0;
    case WM_CLOSE:
        g_exit_reason = "window closed by the user";
        logf_("window closed by the user\n");
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        logf_("window destroyed\n");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* IMsRdpExtendedSettings::put_Property (vtable slot 3) */
static void ext_prop_bool(const wchar_t *name, int val)
{
    IUnknown *x = NULL;
    HRESULT hr = IUnknown_QueryInterface(g_ctl, &IID_IMsRdpExtendedSettings, (void **)&x);
    if (SUCCEEDED(hr)) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
        BSTR b = SysAllocString(name);
        typedef HRESULT(STDMETHODCALLTYPE * put_prop)(void *, BSTR, VARIANT *);
        hr = ((put_prop)VT_FN(x, 3))(x, b, &v);
        SysFreeString(b);
        IUnknown_Release(x);
    }
    logf_("extended %ls = %d: 0x%08lX\n", name, val, (unsigned long)hr);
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
        put_bool(adv, L"ContainerHandledFullScreen", 1);
        /* TS_PERF_ENABLE_ENHANCED_GRAPHICS | FONT_SMOOTHING | DESKTOP_COMPOSITION */
        put_long(adv, L"PerformanceFlags", 0x00000010 | 0x00000080 | 0x00000100);
        IDispatch_Release(adv);
    }
    /* NanaBox sets these extended properties for its VM sessions; the
     * frame-buffer redirection is likely what a basic session's picture
     * needs (run 6: connected, but the window stayed white) */
    ext_prop_bool(L"AllowAxToContainerEvents", 1);
    ext_prop_bool(L"EnableHardwareMode", 1);
    ext_prop_bool(L"EnableFrameBufferRedirection", 1);
    ext_prop_bool(L"AllowRelativeMouseMode", 1);
    IDispatch *sec = sub_object(L"SecuredSettings3");
    if (!sec)
        sec = sub_object(L"SecuredSettings2");
    if (sec) {
        put_long(sec, L"KeyboardHookMode", 1); /* Win/Alt+Tab go to the VM */
        IDispatch_Release(sec);
    }
    /* no DesktopWidth/Height/ColorDepth: a basic session takes the VM's
     * own mode (NanaBox sets them only for enhanced sessions) */
    put_str(g_ctl_disp, L"ConnectingText", L"Connecting to the VM ...");
}

/* A fresh RDP control in a fresh AtlAxWin child (also after a disconnect:
 * the control is not reused for a second connection). */
static void create_control(void)
{
    if (g_cp) {
        IConnectionPoint_Unadvise(g_cp, g_cp_cookie);
        IConnectionPoint_Release(g_cp);
        g_cp = NULL;
    }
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
    if (g_events)
        advise_events(); /* before attaching, as NanaBox does */
    hr = g_ax_attach(g_ctl, g_ax, NULL);
    if (FAILED(hr))
        fatal(L"AtlAxAttachControl", hr);
    setup_control();
}

/* A crash leaves a line: code, address, and module+offset. */
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    HMODULE mod = NULL;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)r->ExceptionAddress, &mod) &&
        GetModuleFileNameA(mod, name, MAX_PATH)) {
        char *b = strrchr(name, '\\'); /* the base name only (no user paths) */
        if (b)
            memmove(name, b + 1, strlen(b));
    }
    logf_("CRASH: exception 0x%08lX at %p (%s+0x%llX), first parameters %llX %llX\n",
          (unsigned long)r->ExceptionCode, r->ExceptionAddress, name,
          mod ? (unsigned long long)((const char *)r->ExceptionAddress - (const char *)mod) : 0ull,
          r->NumberParameters > 0 ? (unsigned long long)r->ExceptionInformation[0] : 0ull,
          r->NumberParameters > 1 ? (unsigned long long)r->ExceptionInformation[1] : 0ull);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void usage(void)
{
    MessageBoxW(NULL,
                L"usage: gpup_hcs_view --pipe \\\\.\\pipe\\NAME.BasicSession [--name TEXT]\n"
                L"           [--res WxH] [--parent PID] [--embed HWND] [--measure FILE]\n"
                L"           [--events on|off] [--reuse on|off] [--diag]",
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
        } else if (!wcscmp(argv[i], L"--embed") && i + 1 < argc) {
            g_embed = (HWND)(ULONG_PTR)wcstoull(argv[++i], NULL, 10);
            if (!IsWindow(g_embed))
                usage();
        } else if (!wcscmp(argv[i], L"--events") && i + 1 < argc) {
            g_events = !wcscmp(argv[++i], L"on");
        } else if (!wcscmp(argv[i], L"--diag")) {
            g_diag = 1;
        } else if (!wcscmp(argv[i], L"--reuse") && i + 1 < argc) {
            g_reuse = !wcscmp(argv[++i], L"on");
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
    SetUnhandledExceptionFilter(crash_filter);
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
    if (g_embed) {
        RECT pr;
        GetClientRect(g_embed, &pr);
        g_main = CreateWindowExW(0, wc.lpszClassName, title, WS_CHILD | WS_CLIPCHILDREN, 0, 0, pr.right,
                                 pr.bottom, g_embed, NULL, inst, NULL);
    } else {
        g_main = CreateWindowExW(0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                 CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left,
                                 wr.bottom - wr.top, NULL, NULL, inst, NULL);
    }
    if (!g_main)
        fatal(L"CreateWindowEx", HRESULT_FROM_WIN32(GetLastError()));
    create_control();
    logf_("viewer up, pipe %ls, events %s, reuse %s\n", g_pipe, g_events ? "on" : "off",
          g_reuse ? "on" : "off");

    ShowWindow(g_main, g_embed ? SW_SHOWNA : show); /* embedded: the host decides what is shown */
    UpdateWindow(g_main);
    layout();
    start_pipe();
    SetTimer(g_main, TIMER_POLL, 500, NULL);
    if (g_pipe) { /* run 19: keys, type, shot */
        HANDLE pt = CreateThread(NULL, 0, view_pipe_thread, NULL, 0, NULL);
        if (pt)
            CloseHandle(pt);
    }
    if (g_embed)
        SetTimer(g_main, 77, 100, NULL); /* run 18: focus follows the pointer */
    /* always: the no-picture watchdog needs it; it logs only with --measure */
    HANDLE mt = CreateThread(NULL, 0, measure_thread, NULL, 0, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    logf_("exit: %s\n", g_exit_reason);
    g_quit = 1;
    if (mt) {
        WaitForSingleObject(mt, 2000);
        CloseHandle(mt);
    }
    if (g_cp) {
        IConnectionPoint_Unadvise(g_cp, g_cp_cookie);
        IConnectionPoint_Release(g_cp);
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
