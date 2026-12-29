/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   /* Windows 10 and later: HCS is no older */
#endif
/*
 * hcs_view_win.c - the window of an -engine hcs VM (hcs_win.h).
 *
 * The VM worker serves the synthetic video, keyboard and mouse as an RDP
 * "basic session" on the named pipe the create document's VideoMonitor
 * ConnectionOptions names (core/hcs_doc.h), open only to the user's SID.
 * It is the session a Hyper-V console shows before the guest logs on: it
 * comes from the VM worker, not from the guest, so it needs no guest
 * software and works for every edition (Windows 11 Home too).
 *
 * This is its client: a resizable Win32 window hosting Windows' own RDP
 * ActiveX control (mstscax.dll, MsRdpClient10NotSafeForScripting) in
 * system atl.dll's "AtlAxWin" window, handed a stream connected to the
 * pipe by RdpBase.dll's named-pipe connector. Keyboard and mouse go to the
 * VM through the control; the picture is scaled to the window
 * (SmartSizing); Win and Alt+Tab go to the VM (KeyboardHookMode 1).
 *
 * Session state: by default no event sink (the set-up the owner's host
 * ran from the boot screen on, ~45-48 picture changes a second): after
 * Connect the control is taken as connected, and the watchdog below
 * decides. VSLOP_HCS_EVENTS=1 adds the control's events (IMsTscAxEvents,
 * an agile sink advised before the control is attached, research run 8):
 * a disconnect (the guest restarting) is then followed by a new control
 * and a new connection 2 s later, and disconnect reason 4 at once (the VM
 * worker without its TLS certificate, hcs_cert_win.c) is said once, with
 * the command. Watchdog: when the window shows no change in the 10 s
 * after a Connect, the attempt is dropped and made again. Without events
 * a guest restart is noticed from the control's Connected property
 * (read on each timer tick, on this thread).
 *
 * Facts used (no code taken): the RDP ActiveX interfaces are Microsoft's
 * public mstscax documentation; the pipe connector's interface layout,
 * its GUIDs and the client settings (AuthenticationLevel 0,
 * EnableCredSspSupport false, NegotiateSecurityLayer true, the extended
 * properties) were read from NanaBox (github.com/M2Team/NanaBox, MIT,
 * NanaBox/RdpBase.h, MainWindow.cpp, ConfigurationManager.cpp). Moved
 * from tools/gpup-hcs/gpup_hcs_view.c (research/gpup-hcs 51d33ef), which
 * ran there as its own program; the measuring and --diag parts stayed
 * behind.
 *
 * Threads: everything here runs on the thread that called hcs_view_run()
 * (an STA: OleInitialize). The pipe connector's callbacks and the event
 * sink only post messages to the window, so the control is never touched,
 * torn down or reconnected inside one of its own calls.
 */
#define COBJMACROS
#include "host/hcs_win.h"
#include <ole2.h>
#include <oleauto.h>
#include <ocidl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "core/base.h"

#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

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
 * IRDPENCPlatformContext: InitializeInstance 12, TerminateInstance 13.
 * IMsRdpClientAdvancedSettings: put_ConnectWithEndpoint 135 (IDispatch 7 +
 * IMsTscAdvancedSettings + its own entries before it).
 * IMsRdpExtendedSettings: put_Property 3. */
typedef HRESULT(STDMETHODCALLTYPE *fn_v)(void *);
typedef HRESULT(STDMETHODCALLTYPE *fn_p)(void *, const void *);
#define VT_FN(obj, i) ((*(void ***)(obj))[i])
#define SLOT_CONN_INIT 3
#define SLOT_CONN_TERM 4
#define SLOT_CONN_START 5
#define SLOT_CTX_INIT 12
#define SLOT_CTX_TERM 13
#define SLOT_CONNECT_WITH_ENDPOINT 135
#define SLOT_EXT_PUT_PROPERTY 3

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
#define HV_RETRY_MS     2000u           /* between connection attempts */
#define HV_PIPE_MAX_MS  20000u          /* a pipe connect that takes longer is started over */
#define HV_PICTURE_MS   10000u          /* no change in the window this long after Connect: again */

/* The window's state; this thread only (see the header comment). */
static struct {
    const HcsView *v;
    HWND main, ax;
    IUnknown *ctl;                      /* the RDP control */
    IDispatch *ctl_disp;
    IUnknown *ctx;                      /* RdpBase's platform context */
    IUnknown *conn;                     /* the current pipe connector */
    pRDPBASE_CreateInstance rdpbase_create;
    pAtlAxAttachControl ax_attach;
    HINSTANCE inst;
    int events;                         /* the event sink is used */
    int state;                          /* 0 idle, 1 pipe connecting, 2 RDP session */
    ULONGLONG state_since;
    int need_new;                       /* a fresh control before the next attempt */
    int connected;                      /* from the events (or assumed without them) */
    int told_cert;
    IConnectionPoint *cp;
    DWORD cp_cookie;
    uint64_t pic_hash;                  /* the watchdog's sample of the window */
    int pic_changed;                    /* a change seen since the last Connect */
} hv;

/* ---- IDispatch helpers (the control is a dual interface) ---- */
static HRESULT hv_disp_put(IDispatch *d, const wchar_t *name, VARIANT v)
{
    DISPID id, named = DISPID_PROPERTYPUT;
    LPOLESTR n = (LPOLESTR)name;
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr)) return hr;
    DISPPARAMS p = { &v, &named, 1, 1 };
    return IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT, &p, NULL, NULL, NULL);
}

static HRESULT hv_disp_get(IDispatch *d, const wchar_t *name, VARIANT *out)
{
    DISPID id;
    LPOLESTR n = (LPOLESTR)name;
    VariantInit(out);
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr)) return hr;
    DISPPARAMS p = { NULL, NULL, 0, 0 };
    return IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET, &p, out, NULL, NULL);
}

static HRESULT hv_disp_call0(IDispatch *d, const wchar_t *name)
{
    DISPID id;
    LPOLESTR n = (LPOLESTR)name;
    if (!d) return E_POINTER;
    HRESULT hr = IDispatch_GetIDsOfNames(d, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id);
    if (FAILED(hr)) return hr;
    DISPPARAMS p = { NULL, NULL, 0, 0 };
    return IDispatch_Invoke(d, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &p, NULL, NULL, NULL);
}

static void hv_ascii(const wchar_t *w, char *out, size_t n)   /* a fixed property name, for a log line */
{
    size_t j = 0;
    for (; w && *w && j + 1 < n; w++) out[j++] = *w >= 0x20 && *w < 0x7f ? (char)*w : '.';
    out[j] = 0;
}

static void hv_put_failed(const wchar_t *name, HRESULT hr)
{
    char a[64];
    hv_ascii(name, a, sizeof a);
    log_debug("hcs", "hcs view: setting %s: 0x%08lX", a, (unsigned long)hr);
}

static void hv_put_long(IDispatch *d, const wchar_t *name, LONG val)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_I4;
    v.lVal = val;
    HRESULT hr = hv_disp_put(d, name, v);
    if (FAILED(hr)) hv_put_failed(name, hr);
}

static void hv_put_bool(IDispatch *d, const wchar_t *name, int val)
{
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    HRESULT hr = hv_disp_put(d, name, v);
    if (FAILED(hr)) hv_put_failed(name, hr);
}

/* A sub-object property (AdvancedSettings9, SecuredSettings3) as IDispatch. */
static IDispatch *hv_sub_object(const wchar_t *name)
{
    VARIANT v;
    HRESULT hr = hv_disp_get(hv.ctl_disp, name, &v);
    if (FAILED(hr) || v.vt != VT_DISPATCH || !v.pdispVal) {
        VariantClear(&v);
        return NULL;
    }
    return v.pdispVal;   /* the reference moves to the caller */
}

/* ---- the pipe connector's callback object (static: one per window) ---- */
typedef struct { const void *vtbl; LONG refs; } HvCallbacks;

static HRESULT STDMETHODCALLTYPE hv_cb_qi(HvCallbacks *self, REFIID riid, void **out)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IRdpPipeCallbacks)) {
        *out = self;
        InterlockedIncrement(&self->refs);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE hv_cb_addref(HvCallbacks *self) { return (ULONG)InterlockedIncrement(&self->refs); }
static ULONG STDMETHODCALLTYPE hv_cb_release(HvCallbacks *self) { return (ULONG)InterlockedDecrement(&self->refs); }
static void STDMETHODCALLTYPE hv_cb_completed(HvCallbacks *self, IUnknown *stream)
{
    (void)self;
    if (stream) IUnknown_AddRef(stream);
    if (!PostMessageW(hv.main, WM_APP_CONNECTED, 0, (LPARAM)stream) && stream) IUnknown_Release(stream);
}
static void STDMETHODCALLTYPE hv_cb_error(HvCallbacks *self, HRESULT hr)
{
    (void)self;
    PostMessageW(hv.main, WM_APP_CONN_ERROR, (WPARAM)(ULONG)hr, 0);
}
static const struct { void *qi, *addref, *release, *completed, *error; } hv_cb_vtbl = {
    (void *)hv_cb_qi, (void *)hv_cb_addref, (void *)hv_cb_release, (void *)hv_cb_completed, (void *)hv_cb_error
};
static HvCallbacks hv_cb = { &hv_cb_vtbl, 1 };

/* ---- IMsTscAxEvents sink: agile (IAgileObject and the free-threaded
 * marshaler), so the control may call it from another thread without
 * marshaling; Invoke only posts messages, so that is safe ---- */
typedef struct { const void *vtbl; LONG refs; } HvEvents;

static HRESULT STDMETHODCALLTYPE hv_ev_qi(HvEvents *self, REFIID riid, void **out)
{
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IDispatch) ||
        IsEqualGUID(riid, &DIID_IMsTscAxEvents) || IsEqualGUID(riid, &IID_IAgileObject_)) {
        *out = self;
        InterlockedIncrement(&self->refs);
        return S_OK;
    }
    if (IsEqualGUID(riid, &IID_IMarshal)) {
        static IUnknown *ftm;
        if (!ftm && FAILED(CoCreateFreeThreadedMarshaler((IUnknown *)self, &ftm))) ftm = NULL;
        if (ftm) return IUnknown_QueryInterface(ftm, riid, out);
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE hv_ev_addref(HvEvents *self) { return (ULONG)InterlockedIncrement(&self->refs); }
static ULONG STDMETHODCALLTYPE hv_ev_release(HvEvents *self) { return (ULONG)InterlockedDecrement(&self->refs); }
static HRESULT STDMETHODCALLTYPE hv_ev_count(HvEvents *self, UINT *n) { (void)self; *n = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE hv_ev_typeinfo(HvEvents *self, UINT i, LCID l, void **t)
{
    (void)self; (void)i; (void)l;
    *t = NULL;
    return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE hv_ev_ids(HvEvents *self, REFIID r, LPOLESTR *n, UINT c, LCID l, DISPID *ids)
{
    (void)self; (void)r; (void)n; (void)l;
    for (UINT i = 0; i < c; i++) ids[i] = DISPID_UNKNOWN;
    return DISP_E_UNKNOWNNAME;
}
static LONG hv_arg_long(DISPPARAMS *p, UINT i)   /* i counts from the first argument */
{
    if (!p || !p->rgvarg || i >= p->cArgs) return 0;
    VARIANT *v = &p->rgvarg[p->cArgs - 1 - i];
    VARIANT c;
    VariantInit(&c);
    if (FAILED(VariantChangeType(&c, v, 0, VT_I4))) return 0;
    return c.lVal;
}
static HRESULT STDMETHODCALLTYPE hv_ev_invoke(HvEvents *self, DISPID id, REFIID r, LCID l, WORD f, DISPPARAMS *p,
                                              VARIANT *res, EXCEPINFO *e, UINT *ae)
{
    (void)self; (void)r; (void)l; (void)f; (void)res; (void)e; (void)ae;
    switch (id) {
    case EV_CONNECTING: case EV_CONNECTED: case EV_LOGINCOMPLETE: case EV_DISCONNECTED:
    case EV_FATALERROR: case EV_WARNING: case EV_LOGONERROR:
        PostMessageW(hv.main, WM_APP_RDP_EVENT, (WPARAM)id, (LPARAM)hv_arg_long(p, 0));
        break;
    case EV_DESKTOPSIZE:
        PostMessageW(hv.main, WM_APP_RDP_EVENT, (WPARAM)id,
                     (LPARAM)((hv_arg_long(p, 0) & 0xffff) | ((hv_arg_long(p, 1) & 0xffff) << 16)));
        break;
    }
    return S_OK;
}
static const struct { void *qi, *addref, *release, *count, *typeinfo, *ids, *invoke; } hv_ev_vtbl = {
    (void *)hv_ev_qi, (void *)hv_ev_addref, (void *)hv_ev_release, (void *)hv_ev_count,
    (void *)hv_ev_typeinfo, (void *)hv_ev_ids, (void *)hv_ev_invoke
};
static HvEvents hv_ev = { &hv_ev_vtbl, 1 };

static void hv_advise(void)
{
    IConnectionPointContainer *cpc = NULL;
    HRESULT hr = IUnknown_QueryInterface(hv.ctl, &IID_IConnectionPointContainer, (void **)&cpc);
    if (SUCCEEDED(hr)) {
        hr = IConnectionPointContainer_FindConnectionPoint(cpc, &DIID_IMsTscAxEvents, &hv.cp);
        IConnectionPointContainer_Release(cpc);
    }
    if (SUCCEEDED(hr)) hr = IConnectionPoint_Advise(hv.cp, (IUnknown *)&hv_ev, &hv.cp_cookie);
    if (FAILED(hr)) {
        log_debug("hcs", "hcs view: the event sink: 0x%08lX (going on without it)", (unsigned long)hr);
        if (hv.cp) { IConnectionPoint_Release(hv.cp); hv.cp = NULL; }
    }
}

static void hv_unadvise(void)
{
    if (!hv.cp) return;
    IConnectionPoint_Unadvise(hv.cp, hv.cp_cookie);
    IConnectionPoint_Release(hv.cp);
    hv.cp = NULL;
}

/* The disconnect's reason and the control's own text for it (printable ASCII). */
static void hv_log_disconnect(LONG reason)
{
    VARIANT ext;
    LONG x = -1;
    if (SUCCEEDED(hv_disp_get(hv.ctl_disp, L"ExtendedDisconnectReason", &ext))) {
        VARIANT c;
        VariantInit(&c);
        if (SUCCEEDED(VariantChangeType(&c, &ext, 0, VT_I4))) x = c.lVal;
        VariantClear(&ext);
    }
    char desc[256] = "";
    DISPID id;
    LPOLESTR n = (LPOLESTR)L"GetErrorDescription";
    if (x >= 0 && SUCCEEDED(IDispatch_GetIDsOfNames(hv.ctl_disp, &IID_NULL, &n, 1, LOCALE_USER_DEFAULT, &id))) {
        VARIANT a[2], out;
        VariantInit(&a[0]);
        VariantInit(&a[1]);
        VariantInit(&out);
        a[1].vt = VT_UI4;               /* first argument: the disconnect reason */
        a[1].ulVal = (ULONG)reason;
        a[0].vt = VT_I4;                /* second: the extended reason */
        a[0].lVal = x;
        DISPPARAMS dp = { a, NULL, 2, 0 };
        if (SUCCEEDED(IDispatch_Invoke(hv.ctl_disp, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &dp, &out, NULL, NULL)) &&
            out.vt == VT_BSTR && out.bstrVal) {
            size_t j = 0;
            for (const wchar_t *w = out.bstrVal; *w && j + 1 < sizeof desc; w++)
                desc[j++] = *w >= 0x20 && *w < 0x7f ? (char)*w : '.';
            desc[j] = 0;
        }
        VariantClear(&out);
    }
    log_debug("hcs", "hcs view: disconnected, reason %ld, extended %ld%s%s", (long)reason, (long)x, desc[0] ? ": " : "", desc);
    if (reason == 4 && !hv.connected && !hv.told_cert) {
        hv.told_cert = 1;
        vlog(LOG_WARN, "the VM's window: the connection ends at once (reason 4): the VM worker has no TLS certificate "
                       "for its basic session; check with `vslop -hcs-cert check` (elevated)");
    }
}

static void hv_drop_connector(void)
{
    if (!hv.conn) return;
    ((fn_v)VT_FN(hv.conn, SLOT_CONN_TERM))(hv.conn);
    IUnknown_Release(hv.conn);
    hv.conn = NULL;
}

static void hv_set_state(int s)
{
    hv.state = s;
    hv.state_since = GetTickCount64();
}

static void hv_start_pipe(void)
{
    hv_drop_connector();
    HRESULT hr = hv.rdpbase_create(hv.ctx, &CLSID_RdpPipeConnector, &IID_IRdpPipeConnector, (void **)&hv.conn);
    if (SUCCEEDED(hr)) hr = ((fn_p)VT_FN(hv.conn, SLOT_CONN_INIT))(hv.conn, &hv_cb);
    if (SUCCEEDED(hr)) hr = ((fn_p)VT_FN(hv.conn, SLOT_CONN_START))(hv.conn, hv.v->pipe);
    if (FAILED(hr)) {
        log_debug("hcs", "hcs view: pipe connector: 0x%08lX", (unsigned long)hr);
        hv_drop_connector();
        hv_set_state(0);
    } else {
        hv_set_state(1);
    }
}

/* A sample of the control's area on screen: 16 x 16 points, hashed. */
static uint64_t hv_picture_hash(void)
{
    RECT r;
    if (!hv.ax || !GetWindowRect(hv.ax, &r) || r.right <= r.left || r.bottom <= r.top) return 0;
    HDC sc = GetDC(NULL);
    if (!sc) return 0;
    uint64_t x = 1469598103934665603ull;
    for (int j = 0; j < 16; j++)
        for (int i = 0; i < 16; i++) {
            int px = r.left + (r.right - r.left) * (2 * i + 1) / 32, py = r.top + (r.bottom - r.top) * (2 * j + 1) / 32;
            x = (x ^ (uint64_t)GetPixel(sc, px, py)) * 1099511628211ull;
        }
    ReleaseDC(NULL, sc);
    return x;
}

static void hv_on_pipe_connected(IUnknown *stream)
{
    IUnknown *adv = NULL;
    HRESULT hr = IUnknown_QueryInterface(hv.ctl, &IID_IMsRdpClientAdvSettings, (void **)&adv);
    if (FAILED(hr)) {   /* the advanced settings are a separate object on the control */
        IDispatch *a = hv_sub_object(L"AdvancedSettings9");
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
    if (SUCCEEDED(hr)) hr = hv_disp_call0(hv.ctl_disp, L"Connect");
    log_debug("hcs", "hcs view: pipe connected, Connect: 0x%08lX", (unsigned long)hr);
    if (stream) IUnknown_Release(stream);
    hv_set_state(SUCCEEDED(hr) ? 2 : 0);
    if (FAILED(hr)) hv.need_new = 1;
    else if (!hv.events) hv.connected = 1;   /* no events: assumed; the watchdog checks */
    hv.pic_hash = hv_picture_hash();
    hv.pic_changed = 0;
    SetFocus(hv.ax);
}

static void hv_ext_prop_bool(const wchar_t *name, int val)
{
    IUnknown *x = NULL;
    HRESULT hr = IUnknown_QueryInterface(hv.ctl, &IID_IMsRdpExtendedSettings, (void **)&x);
    if (SUCCEEDED(hr)) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
        BSTR b = SysAllocString(name);
        typedef HRESULT(STDMETHODCALLTYPE * put_prop)(void *, BSTR, VARIANT *);
        hr = b ? ((put_prop)VT_FN(x, SLOT_EXT_PUT_PROPERTY))(x, b, &v) : E_OUTOFMEMORY;
        SysFreeString(b);
        IUnknown_Release(x);
    }
    if (FAILED(hr)) hv_put_failed(name, hr);
}

/* The client set-up NanaBox uses for its VM sessions (facts): no server
 * authentication, no CredSSP, the security layer negotiated, frame-buffer
 * redirection (without it the window stayed white: run 6/7). No desktop
 * size or colour depth: a basic session takes the VM's own mode. */
static void hv_setup_control(void)
{
    IDispatch *adv = hv_sub_object(L"AdvancedSettings9");
    if (adv) {
        hv_put_long(adv, L"AuthenticationLevel", 0);
        hv_put_bool(adv, L"EnableCredSspSupport", 0);
        hv_put_bool(adv, L"NegotiateSecurityLayer", 1);
        hv_put_bool(adv, L"EnableAutoReconnect", 0);
        hv_put_bool(adv, L"SmartSizing", 1);
        hv_put_bool(adv, L"GrabFocusOnConnect", 1);
        hv_put_long(adv, L"MinInputSendInterval", 5);
        hv_put_bool(adv, L"ContainerHandledFullScreen", 1);
        /* TS_PERF_ENABLE_ENHANCED_GRAPHICS | FONT_SMOOTHING | DESKTOP_COMPOSITION */
        hv_put_long(adv, L"PerformanceFlags", 0x00000010 | 0x00000080 | 0x00000100);
        IDispatch_Release(adv);
    }
    hv_ext_prop_bool(L"AllowAxToContainerEvents", 1);
    hv_ext_prop_bool(L"EnableHardwareMode", 1);
    hv_ext_prop_bool(L"EnableFrameBufferRedirection", 1);
    hv_ext_prop_bool(L"AllowRelativeMouseMode", 1);
    IDispatch *sec = hv_sub_object(L"SecuredSettings3");
    if (!sec) sec = hv_sub_object(L"SecuredSettings2");
    if (sec) {
        hv_put_long(sec, L"KeyboardHookMode", 1);   /* Win, Alt+Tab go to the VM */
        IDispatch_Release(sec);
    }
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(L"Connecting to the VM ...");
    if (v.bstrVal) hv_disp_put(hv.ctl_disp, L"ConnectingText", v);
    VariantClear(&v);
}

static void hv_release_control(void)
{
    hv_unadvise();
    if (hv.ctl) {
        hv_disp_call0(hv.ctl_disp, L"Disconnect");
        if (hv.ctl_disp) IDispatch_Release(hv.ctl_disp);
        IUnknown_Release(hv.ctl);
        hv.ctl_disp = NULL;
        hv.ctl = NULL;
    }
    if (hv.ax) DestroyWindow(hv.ax);
    hv.ax = NULL;
}

/* A fresh RDP control in a fresh AtlAxWin child: a control is not
 * reused for a second connection (run 5: a reused one never connected
 * again). 1 = made. */
static int hv_create_control(void)
{
    hv_release_control();
    RECT r;
    GetClientRect(hv.main, &r);
    hv.ax = CreateWindowExW(0, L"AtlAxWin", NULL, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, r.right, r.bottom,
                            hv.main, NULL, hv.inst, NULL);
    if (!hv.ax) { vlog(LOG_ERR, "the VM's window: AtlAxWin failed (error %lu)", (unsigned long)GetLastError()); return 0; }
    HRESULT hr = CoCreateInstance(&CLSID_MsRdpClient10NSFS, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown, (void **)&hv.ctl);
    if (SUCCEEDED(hr)) hr = IUnknown_QueryInterface(hv.ctl, &IID_IDispatch, (void **)&hv.ctl_disp);
    if (FAILED(hr)) {
        vlog(LOG_ERR, "the VM's window: Windows' RDP control (mstscax.dll) cannot be made: 0x%08lX", (unsigned long)hr);
        return 0;
    }
    if (hv.events) hv_advise();   /* before attaching, as NanaBox does */
    hr = hv.ax_attach(hv.ctl, hv.ax, NULL);
    if (FAILED(hr)) { vlog(LOG_ERR, "the VM's window: AtlAxAttachControl: 0x%08lX", (unsigned long)hr); return 0; }
    hv_setup_control();
    hv.connected = 0;
    return 1;
}

static void hv_layout(void)
{
    RECT r;
    GetClientRect(hv.main, &r);
    if (hv.ax) MoveWindow(hv.ax, 0, 0, r.right, r.bottom, TRUE);
}

static void hv_after_disconnect(void)
{
    hv_drop_connector();
    hv.need_new = 1;
    hv.connected = 0;
    hv_set_state(0);
}

/* Without events: the control's Connected property (0 = not connected,
 * 1 = connected, 2 = connecting); -1 when it cannot be read. */
static int hv_connected_prop(void)
{
    VARIANT v, c;
    int r = -1;
    if (!hv.ctl_disp || FAILED(hv_disp_get(hv.ctl_disp, L"Connected", &v))) return -1;
    VariantInit(&c);
    if (SUCCEEDED(VariantChangeType(&c, &v, 0, VT_I4))) r = (int)c.lVal;
    VariantClear(&v);
    return r;
}

static void hv_timer(HWND h)
{
    if (WaitForSingleObject(hv.v->ended, 0) == WAIT_OBJECT_0) {
        DestroyWindow(h);
        return;
    }
    ULONGLONG age = GetTickCount64() - hv.state_since;
    if (hv.state == 0 && age >= HV_RETRY_MS) {
        if (hv.need_new) {
            if (!hv_create_control()) { DestroyWindow(h); return; }
            hv.need_new = 0;
        }
        hv_start_pipe();
    } else if (hv.state == 1 && age >= HV_PIPE_MAX_MS) {
        log_debug("hcs", "hcs view: the pipe connect took %u s, starting over", HV_PIPE_MAX_MS / 1000);
        hv_start_pipe();
    } else if (hv.state == 2 && !hv.events && age >= HV_RETRY_MS && hv_connected_prop() == 0) {
        log_debug("hcs", "hcs view: the session ended (the guest restarting?), connecting again");
        hv_after_disconnect();   /* a new control and connection in HV_RETRY_MS */
    } else if (hv.state == 2 && !hv.pic_changed) {
        if (IsIconic(h) || GetForegroundWindow() != h) {   /* the screen does not show it: no judgement */
            hv.state_since = GetTickCount64();
            hv.pic_hash = hv_picture_hash();
        } else if (hv_picture_hash() != hv.pic_hash) hv.pic_changed = 1;
        else if (age >= HV_PICTURE_MS) {
            log_debug("hcs", "hcs view: no picture %u s after Connect, trying again", HV_PICTURE_MS / 1000);
            hv_disp_call0(hv.ctl_disp, L"Disconnect");
            hv_after_disconnect();
        }
    }
}

static void hv_rdp_event(int id, LPARAM lp)
{
    switch (id) {
    case EV_CONNECTED:
    case EV_LOGINCOMPLETE:
        hv.connected = 1;
        log_debug("hcs", "hcs view: RDP %s", id == EV_CONNECTED ? "connected" : "login complete");
        break;
    case EV_DISCONNECTED:
        hv_log_disconnect((LONG)lp);
        hv_after_disconnect();   /* a new control and connection in HV_RETRY_MS */
        break;
    case EV_DESKTOPSIZE:
        log_debug("hcs", "hcs view: the VM's screen is %ldx%ld", (long)(lp & 0xffff), (long)((lp >> 16) & 0xffff));
        break;
    default:
        log_debug("hcs", "hcs view: RDP event %d (%ld)", id, (long)lp);
        break;
    }
}

static LRESULT CALLBACK hv_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE: hv_layout(); return 0;
    case WM_SETFOCUS: if (hv.ax) SetFocus(hv.ax); return 0;
    case WM_ERASEBKGND: return 1;   /* the control covers the whole client area */
    case WM_APP_CONNECTED: hv_on_pipe_connected((IUnknown *)lp); return 0;
    case WM_APP_CONN_ERROR:
        log_debug("hcs", "hcs view: pipe connector 0x%08lX (the VM still starting?), again", (unsigned long)wp);
        hv_drop_connector();
        hv_set_state(0);
        return 0;
    case WM_APP_RDP_EVENT: hv_rdp_event((int)wp, lp); return 0;
    case WM_TIMER: hv_timer(h); return 0;
    case WM_CLOSE:
        if (WaitForSingleObject(hv.v->ended, 0) == WAIT_OBJECT_0 || hv.v->on_close(hv.v->ctx, h)) DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* The VM is still being made while the window waits: messages that came
 * before it was ready are not lost (the connector posts after). */
int hcs_view_run(const HcsView *v)
{
    memset(&hv, 0, sizeof hv);
    hv.v = v;
    hv.inst = GetModuleHandleW(NULL);
    char ev[8];
    DWORD en = GetEnvironmentVariableA("VSLOP_HCS_EVENTS", ev, sizeof ev);
    hv.events = en > 0 && en < sizeof ev && ev[0] == '1';
    HRESULT hr = OleInitialize(NULL);
    if (FAILED(hr)) { vlog(LOG_ERR, "the VM's window: OleInitialize: 0x%08lX", (unsigned long)hr); return 1; }
    int rc = 1;
    HMODULE rdpbase = LoadLibraryExW(L"rdpbase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE atl = LoadLibraryExW(L"atl.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    pAtlAxWinInit ax_init = NULL;
    if (rdpbase) hv.rdpbase_create = (pRDPBASE_CreateInstance)(void (*)(void))GetProcAddress(rdpbase, "RDPBASE_CreateInstance");
    if (atl) {
        ax_init = (pAtlAxWinInit)(void (*)(void))GetProcAddress(atl, "AtlAxWinInit");
        hv.ax_attach = (pAtlAxAttachControl)(void (*)(void))GetProcAddress(atl, "AtlAxAttachControl");
    }
    if (!hv.rdpbase_create || !ax_init || !hv.ax_attach || !ax_init()) {
        vlog(LOG_ERR, "the VM's window needs Windows' rdpbase.dll and atl.dll (RDPBASE_CreateInstance, AtlAxWinInit): "
                      "not found on this Windows");
        goto out;
    }
    hr = hv.rdpbase_create(NULL, &CLSID_RdpStaContext, &IID_IRdpPlatformContext, (void **)&hv.ctx);
    if (SUCCEEDED(hr)) hr = ((fn_v)VT_FN(hv.ctx, SLOT_CTX_INIT))(hv.ctx);
    if (FAILED(hr)) { vlog(LOG_ERR, "the VM's window: the RDP platform context: 0x%08lX", (unsigned long)hr); goto out; }

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = hv_wndproc;
    wc.hInstance = hv.inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"VirtualSlopHcsWindow";
    wc.hIcon = LoadIconW(hv.inst, MAKEINTRESOURCEW(1));   /* vslop.rc's icon */
    if (!wc.hIcon) wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    RegisterClassExW(&wc);

    /* first size: the VM's mode, at most 90% of the work area */
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int cw = v->width, ch = v->height;
    int maxw = (work.right - work.left) * 9 / 10, maxh = (work.bottom - work.top) * 9 / 10;
    if (cw > maxw && maxw > 0) { ch = ch * maxw / cw; cw = maxw; }
    if (ch > maxh && maxh > 0) { cw = cw * maxh / ch; ch = maxh; }
    RECT wr = { 0, 0, cw, ch };
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, FALSE, 0);
    hv.main = CreateWindowExW(0, wc.lpszClassName, v->title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                              CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, hv.inst, NULL);
    if (!hv.main) { vlog(LOG_ERR, "the VM's window: CreateWindowEx failed (error %lu)", (unsigned long)GetLastError()); goto out; }
    if (!hv_create_control()) { DestroyWindow(hv.main); goto out; }
    ShowWindow(hv.main, SW_SHOWNORMAL);
    UpdateWindow(hv.main);
    hv_layout();
    hv_start_pipe();
    SetTimer(hv.main, TIMER_POLL, 500, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    rc = 0;
out:
    hv_drop_connector();
    hv_unadvise();
    if (hv.ctl) {
        hv_disp_call0(hv.ctl_disp, L"Disconnect");
        if (hv.ctl_disp) IDispatch_Release(hv.ctl_disp);
        IUnknown_Release(hv.ctl);
    }
    if (hv.ctx) {
        ((fn_v)VT_FN(hv.ctx, SLOT_CTX_TERM))(hv.ctx);
        IUnknown_Release(hv.ctx);
    }
    memset(&hv, 0, sizeof hv);
    OleUninitialize();
    return rc;
}
