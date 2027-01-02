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
 * One window, two views (research runs 13-22): the RDP control shows the
 * VM from its firmware on (the "boot view"); a Windows guest with the
 * guest tools' capture service also sends its desktop over a Hyper-V
 * socket (hcs_fast_win.c, the "fast view": the GPU partition's picture, at
 * the guest's refresh rate). The window switches one way: from the boot
 * view to the fast view once the fast view has a first picture that is not
 * black, and back only when the capture is down for 6 s (a guest restart,
 * the capture service gone) or by hand (View). While it switches, the side
 * being left stays, dimmed, under a band that says so. The menus and the
 * host key are vslop's own (vmwin_win.h), greyed from the engine's
 * capabilities (core/engine.h). A low-level keyboard hook takes the host
 * key while the window is in front, so it works while the RDP control has
 * the keyboard; in the fast view it also takes the keys Windows would act
 * on (the Windows key, Alt+Tab) and sends them to the guest. The pointer
 * over the window gives the shown view the keyboard focus, so a guest
 * gets moves and keys without a click first.
 *
 * With the guest agent on its Hyper-V socket (HcsView.agent,
 * agent_hvsock_win.c), Devices > Send files and Open received files work,
 * and the clipboard moves both ways while the window is in front, as in
 * vslop.c's window (agent_win.h, shared).
 *
 * Threads: everything here runs on the thread that called hcs_view_run()
 * (an STA: OleInitialize). The pipe connector's callbacks and the event
 * sink only post messages to the window, so the control is never touched,
 * torn down or reconnected inside one of its own calls.
 */
#define COBJMACROS
#include "core/fastview.h"
#include "host/hcs_win.h"
#include <ole2.h>
#include <oleauto.h>
#include <ocidl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "core/base.h"
#include "core/capture.h"
#include "dev/dev_vga.h"   /* img_encode(): screenshots as PNG */
#include "ui_pause.h"      /* a paused VM's picture: shaded, a pause mark, how to resume (as vslop.c's window) */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* vslop.c uses every helper of these headers; this window some */
#endif
#include "ctl/ctl_memory.h"   /* ctl_cfg_set() */
#include "vmwin_win.h"
#include "agent_win.h"      /* the guest agent: clipboard, Send files, received files (as vslop.c's window) */
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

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
#define TIMER_MODE 2                    /* every 250 ms: which view shows, the pointer's focus */
#define WM_APP_FAST (WM_APP + 4)        /* hcs_fast_win.c's state changed */
#define WM_APP_FRONT (WM_APP + 5)       /* hcs_view_front(): to the front */
#define WM_APP_REHOOK (WM_APP + 6)      /* to the hook's thread: its hook on top again */
static HWND volatile hv_front_wnd; /* the open window, for hcs_view_front() (another thread) */
#define HV_FALLBACK_MS  6000u           /* the fast view's capture down this long: the boot view again */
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
    /* the two views */
    HWND fast;                          /* the fast view's child window, NULL = none (a Linux guest) */
    volatile LONG mode;                 /* 0 the boot view (RDP) shows, 1 the fast view (read by the hook's thread) */
    int manual;                         /* 0 automatic, 1 the fast view by hand, 2 the boot view by hand */
    int ever_fast;                      /* the fast view has shown: switches from now on get a band */
    ULONGLONG pend_ms;                  /* a switch waits for its picture since then, 0 = none */
    ULONGLONG fast_req_ms;              /* the fast view asked for by hand then (the guest starts a new capture) */
    const wchar_t *msg;                 /* the band's note after a switch, until msg_until */
    ULONGLONG msg_until;
    /* the band over the picture (owned popups: above both views) */
    HWND ov_dim, ov_band;
    wchar_t ov_text[160];
    int ov_mode;                        /* 0 hidden, 1 low, no veil, 2 centred over the veil */
    HFONT ov_font;
    /* the pause picture (ui_pause.h) over both views while the VM is paused:
     * the view's last picture, shaded, the mark; a click on the mark resumes */
    ULONGLONG t0;                       /* the window's start (fv_boot_band()) */
    ULONGLONG conn_ms;                  /* the guest's capture service connected for the first time, 0 = not yet */
    int late_said;                      /* the log has the line that the fast view did not start */
    HWND pz;
    uint32_t *pz_pic;                   /* the picture when the pause came, pz_w x pz_h */
    int pz_w, pz_h;
    uint32_t *pz_px;                    /* drawn for the client area, pz_cw x pz_ch */
    int pz_cw, pz_ch;
    /* menus, title */
    VmwOps ops;
    wchar_t about[400];
    char note[200];
    ULONGLONG note_until;
    /* the guest agent (v->agent): the clipboard moves only while this window is in front (or left it < 2 s ago) */
    uint32_t clip_seen;
    int agent_was;
    int tools;                          /* vm.cfg's guest-tools now: what the next start does */
    ULONGLONG unfocus_ms;
    /* the host key's hook (its own thread; vmw_llkey_thread's pattern) */
    HANDLE ll_thread;
    DWORD ll_tid;
    uint8_t ll_taken[256 / 8];          /* keys taken while down, by virtual key (the hook's thread only) */
    uint8_t ll_host[256 / 8];           /* ... those that are the host key (or one of its keys) */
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
    if (!hv.mode && GetForegroundWindow() == hv.main) SetFocus(hv.ax);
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
    hv.ax = CreateWindowExW(0, L"AtlAxWin", NULL, WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS | (hv.mode ? 0 : WS_VISIBLE), 0, 0,
                            r.right, r.bottom, hv.main, NULL, hv.inst, NULL);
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
    if (hv.fast) MoveWindow(hv.fast, 0, 0, r.right, r.bottom, TRUE);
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

/* The VM is off: the window hidden, not destroyed. Destroying it (the RDP
 * control inside it, whose VM is gone) hung on the owner's PC, and the
 * process ends after the cleanup anyway (hcs_win.c, hcs_view_left()). */
static volatile LONG hv_left;
static void hv_ov_set(const wchar_t *text, int mode);
static void hv_leave(HWND h)
{
    if (InterlockedExchange(&hv_left, 1)) return;
    vlog(LOG_NOTE, "the VM's window: the VM has ended: hiding the window (its parts go with the process)");
    KillTimer(h, TIMER_POLL);
    KillTimer(h, TIMER_MODE);
    hv_ov_set(NULL, 0);
    if (hv.pz) ShowWindow(hv.pz, SW_HIDE);
    ShowWindow(h, SW_HIDE);
    hv_front_wnd = NULL;
    ClipCursor(NULL);
    PostQuitMessage(0);
}

static void hv_timer(HWND h)
{
    if (WaitForSingleObject(hv.v->ended, 0) == WAIT_OBJECT_0) { hv_leave(h); return; }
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
        if (IsIconic(h) || GetForegroundWindow() != h || hv.mode) {   /* the screen does not show it: no judgement */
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

/* ---- keys to the guest through the RDP control (the boot view):
 * IMsRdpClientNonScriptable::SendKeys, set-1 scan codes; 0x100 = E0 */
static HRESULT hv_send_keys(const long *sc, const VARIANT_BOOL *up, int n)
{
    /* IMsRdpClientNonScriptable {2F079C4C-87B2-4AFD-97AB-20CDB43038AE}:
     * IUnknown 0-2, IMsTscNonScriptable's ten (passwords, salts,
     * ResetPassword) 3-12, NotifyRedirectDeviceChange 13, SendKeys 14 */
    enum { SLOT_NS_SENDKEYS = 14 };
    static const IID iid = { 0x2F079C4C, 0x87B2, 0x4AFD, { 0x97, 0xAB, 0x20, 0xCD, 0xB4, 0x30, 0x38, 0xAE } };
    void *ns = NULL;
    HRESULT hr = hv.ctl ? IUnknown_QueryInterface(hv.ctl, &iid, &ns) : E_POINTER;
    if (SUCCEEDED(hr)) {
        typedef HRESULT(STDMETHODCALLTYPE * fn_keys)(void *, long, VARIANT_BOOL *, long *);
        hr = ((fn_keys)VT_FN(ns, SLOT_NS_SENDKEYS))(ns, n, (VARIANT_BOOL *)up, (long *)sc);
        IUnknown_Release((IUnknown *)ns);
    }
    return hr;
}

typedef struct { long sc[512]; VARIANT_BOOL up[512]; int n; } HvKeys;
static void hv_kpush(HvKeys *k, int sc, int up)
{
    if (k->n >= 512) return;
    k->sc[k->n] = sc;
    k->up[k->n++] = up ? VARIANT_TRUE : VARIANT_FALSE;
}

/* US layout: ASCII to a set-1 scan code; bit 8 Shift; 0 = none */
static int hv_us_sc(unsigned char c)
{
    static const char *row1 = "1234567890-=", *row1s = "!@#$%^&*()_+";
    static const char *q = "qwertyuiop[]", *qs = "QWERTYUIOP{}";
    static const char *a = "asdfghjkl;'`", *as = "ASDFGHJKL:\"~";
    static const char *z = "\\zxcvbnm,./", *zs = "|ZXCVBNM<>?";
    const char *p;
    if (c == ' ') return 0x39;
    if (c == '\n') return 0x1c;
    if (c == '\t') return 0x0f;
    if (!c) return 0;
    if ((p = strchr(row1, c))) return 0x02 + (int)(p - row1);
    if ((p = strchr(row1s, c))) return 0x100 | (0x02 + (int)(p - row1s));
    if ((p = strchr(q, c))) return 0x10 + (int)(p - q);
    if ((p = strchr(qs, c))) return 0x100 | (0x10 + (int)(p - qs));
    if ((p = strchr(a, c))) return (p - a) == 11 ? 0x29 : 0x1e + (int)(p - a);
    if ((p = strchr(as, c))) return 0x100 | ((p - as) == 11 ? 0x29 : 0x1e + (int)(p - as));
    if ((p = strchr(z, c))) return (p - z) == 0 ? 0x2b : 0x2c + (int)(p - z) - 1;
    if ((p = strchr(zs, c))) return 0x100 | ((p - zs) == 0 ? 0x2b : 0x2c + (int)(p - zs) - 1);
    return 0;
}

/* the fast view is connected and shows: keys and actions go through it */
static int hv_fast_live(void)
{
    HcsFastState st;
    if (!hv.fast || !hv.mode) return 0;
    hcs_fast_state(&st);
    return st.conn_up;
}

/* one key event to the guest, through the view that shows */
static void hv_guest_key(int sc, int ext, int down)
{
    if (hv_fast_live()) { hcs_fast_key(sc, ext, !down); return; }
    long k = sc | (ext ? 0x100 : 0);
    VARIANT_BOOL up = down ? VARIANT_FALSE : VARIANT_TRUE;
    hv_send_keys(&k, &up, 1);
}

/* ---- the band over the picture (research run 16): a dark veil and a
 * centred band with the text, owned layered popups above both views;
 * click-through, never activated */
static LRESULT CALLBACK hv_ov_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r;
        GetClientRect(h, &r);
        if (h == hv.ov_band) {
            HBRUSH b = CreateSolidBrush(RGB(36, 36, 40));
            FillRect(dc, &r, b);
            DeleteObject(b);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            HGDIOBJ old = SelectObject(dc, hv.ov_font);
            DrawTextW(dc, hv.ov_text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, old);
        } else {
            FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        EndPaint(h, &ps);
        return 0;
    }
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, msg, wp, lp);
}

static void hv_ov_place(void)
{
    if (!hv.ov_band || !hv.ov_mode) return;
    if (IsIconic(hv.main)) {
        ShowWindow(hv.ov_band, SW_HIDE);
        ShowWindow(hv.ov_dim, SW_HIDE);
        return;
    }
    RECT c;
    GetClientRect(hv.main, &c);
    MapWindowPoints(hv.main, NULL, (POINT *)&c, 2);
    HDC dc = GetDC(hv.ov_band);
    HGDIOBJ old = SelectObject(dc, hv.ov_font);
    SIZE sz = { 0, 0 };
    GetTextExtentPoint32W(dc, hv.ov_text, (int)wcslen(hv.ov_text), &sz);
    SelectObject(dc, old);
    ReleaseDC(hv.ov_band, dc);
    int cwid = c.right - c.left, ch = c.bottom - c.top;
    int bw = sz.cx + 2 * sz.cy, bh = sz.cy * 2;
    if (bw > cwid) bw = cwid;
    int x = c.left + (cwid - bw) / 2;
    int y = hv.ov_mode == 2 ? c.top + (ch - bh) / 2 : c.bottom - bh - ch / 10;
    UINT f = SWP_NOACTIVATE | SWP_SHOWWINDOW;
    if (hv.ov_mode == 2) SetWindowPos(hv.ov_dim, HWND_TOP, c.left, c.top, cwid, ch, f);
    else ShowWindow(hv.ov_dim, SW_HIDE);
    SetWindowPos(hv.ov_band, HWND_TOP, x, y, bw, bh, f);
}

static void hv_ov_set(const wchar_t *text, int mode)
{
    if (!hv.ov_band && text) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = hv_ov_proc;
        wc.hInstance = hv.inst;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.lpszClassName = L"VirtualSlopHcsBand";
        RegisterClassExW(&wc);
        NONCLIENTMETRICSW nm;
        memset(&nm, 0, sizeof nm);
        nm.cbSize = sizeof nm;
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
        nm.lfMessageFont.lfHeight = nm.lfMessageFont.lfHeight * 3 / 2;
        hv.ov_font = CreateFontIndirectW(&nm.lfMessageFont);
        DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        hv.ov_dim = CreateWindowExW(ex, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, hv.main, NULL, hv.inst, NULL);
        hv.ov_band = CreateWindowExW(ex, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, hv.main, NULL, hv.inst, NULL);
        if (hv.ov_dim) SetLayeredWindowAttributes(hv.ov_dim, 0, 110, LWA_ALPHA);
        if (hv.ov_band) SetLayeredWindowAttributes(hv.ov_band, 0, 235, LWA_ALPHA);
    }
    if (!hv.ov_band || !hv.ov_dim) return;
    if (!text) mode = 0;
    if (mode == hv.ov_mode && (!text || !wcscmp(text, hv.ov_text))) return;
    hv.ov_mode = mode;
    if (!mode) {
        ShowWindow(hv.ov_band, SW_HIDE);
        ShowWindow(hv.ov_dim, SW_HIDE);
        return;
    }
    wcsncpy(hv.ov_text, text, 159);
    hv.ov_text[159] = 0;
    hv_ov_place();
    InvalidateRect(hv.ov_band, NULL, TRUE);
}

/* ---- the title */
static void hv_title(void)
{
    wchar_t t[700], mode[64], extra[300] = L"";
    HcsFastState st;
    memset(&st, 0, sizeof st);
    if (hv.fast) hcs_fast_state(&st);
    if (!hv.mode) wcscpy(mode, L"boot view (RDP)");
    else if (st.hz) _snwprintf(mode, 63, L"fast view %ld Hz", (long)st.hz);
    else wcscpy(mode, L"fast view");
    mode[63] = 0;
    if (hv.note[0] && GetTickCount64() < hv.note_until) _snwprintf(extra, 299, L" \x2014 %hs", hv.note);
    else if (hv.v->paused && hv.v->paused(hv.v->ctx)) _snwprintf(extra, 299, L" \x2014 Paused (%hs+P resumes)", UI_HOSTKEY_NAME);
    else if (st.mouse_captured) _snwprintf(extra, 299, L" \x2014 mouse captured, %hs releases", UI_HOSTKEY_NAME);
    else if (hv.v->agent && !agent_connected() && hv.t0 && GetTickCount64() - hv.t0 > 90000)
        _snwprintf(extra, 299, L" \x2014 guest tools not connected (Devices > Send files says why)");
    else if (vmwin_hint()) _snwprintf(extra, 299, L" \x2014 %hs: menu", UI_HOSTKEY_NAME);
    extra[299] = 0;
    _snwprintf(t, 699, L"%ls \x2014 %ls%ls%ls", hv.v->title, mode, hv.manual ? L" (chosen)" : L"", extra);
    t[699] = 0;
    wchar_t old[700];
    if (!GetWindowTextW(hv.main, old, 700) || wcscmp(old, t)) SetWindowTextW(hv.main, t);
}

static void hv_note(HWND h, const char *utf8)
{
    (void)h;
    size_t j = 0;   /* our own text, but kept printable */
    for (const char *c = utf8; c && *c && j + 1 < sizeof hv.note; c++) hv.note[j++] = (*c >= 0x20 && *c < 0x7f) ? *c : '?';
    hv.note[j] = 0;
    hv.note_until = GetTickCount64() + 5000;
    hv_title();
}

/* ---- the pause picture */
static uint32_t *hv_picture(int *wp, int *hp);
#define HV_PAUSE_LINE3 "or clear Machine > Pause"
static void hv_pause_line2(char *b, size_t n) { snprintf(b, n, "Click the mark or press %s+P to resume", UI_HOSTKEY_NAME); }
static int hv_is_paused(void) { return hv.v && hv.v->paused && hv.v->paused(hv.v->ctx); }
/* pz_px for the client area: the picture scaled (nearest), then the mark */
static void hv_pause_render(int cw, int ch)
{
    if (cw <= 0 || ch <= 0) return;
    if (hv.pz_px && (cw != hv.pz_cw || ch != hv.pz_ch)) { free(hv.pz_px); hv.pz_px = NULL; }
    if (!hv.pz_px) hv.pz_px = (uint32_t *)malloc((size_t)cw * (size_t)ch * 4);
    if (!hv.pz_px) return;
    hv.pz_cw = cw;
    hv.pz_ch = ch;
    for (int y = 0; y < ch; y++)
        for (int x = 0; x < cw; x++)
            hv.pz_px[(size_t)y * cw + x] = hv.pz_pic && hv.pz_w > 0 && hv.pz_h > 0
                                               ? hv.pz_pic[(size_t)((int64_t)y * hv.pz_h / ch) * hv.pz_w + (size_t)((int64_t)x * hv.pz_w / cw)]
                                               : 0x202024;
    char l2[120];
    hv_pause_line2(l2, sizeof l2);
    ui_pause_overlay(hv.pz_px, cw, ch, "Paused", l2, HV_PAUSE_LINE3);
}
static LRESULT CALLBACK hv_pz_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (hv.pz_px) {
            BITMAPINFO bi;
            memset(&bi, 0, sizeof bi);
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = hv.pz_cw;
            bi.bmiHeader.biHeight = -hv.pz_ch;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            SetDIBitsToDevice(dc, 0, 0, (DWORD)hv.pz_cw, (DWORD)hv.pz_ch, 0, 0, 0, (UINT)hv.pz_ch, hv.pz_px, &bi, DIB_RGB_COLORS);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;   /* the VM's window keeps the keyboard: the host key resumes too */
    case WM_LBUTTONDOWN: {   /* on the mark: resume (as vslop.c's window) */
        char l2[120], m[200] = "";
        hv_pause_line2(l2, sizeof l2);
        if (ui_pause_hit(hv.pz_cw, hv.pz_ch, "Paused", l2, HV_PAUSE_LINE3, (short)LOWORD(lp), (short)HIWORD(lp)) && hv_is_paused() &&
            hv.v->machine && !hv.v->machine(hv.v->ctx, VMC_PAUSE, m, sizeof m) && m[0])
            hv_note(hv.main, m);
        hv_title();
        return 0;
    }
    }
    return DefWindowProcW(h, msg, wp, lp);
}
static void hv_pause_place(void)
{
    if (!hv.pz || !IsWindowVisible(hv.pz)) return;
    if (IsIconic(hv.main)) { ShowWindow(hv.pz, SW_HIDE); return; }
    RECT c;
    GetClientRect(hv.main, &c);
    int cw = c.right - c.left, ch = c.bottom - c.top;
    MapWindowPoints(hv.main, NULL, (POINT *)&c, 2);
    hv_pause_render(cw, ch);
    SetWindowPos(hv.pz, HWND_TOP, c.left, c.top, cw, ch, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(hv.pz, NULL, FALSE);
}
/* Every 250 ms and after Machine > Pause: the picture on while the VM is
 * paused, wherever the pause came from (this window, the control port,
 * the manager); off, and the view live again, after the resume. */
static void hv_pause_tick(void)
{
    int p = hv_is_paused();
    int shown = hv.pz && IsWindowVisible(hv.pz);
    if (p == shown && !(p && IsIconic(hv.main))) return;
    if (!p) {
        if (hv.pz) ShowWindow(hv.pz, SW_HIDE);
        free(hv.pz_pic); hv.pz_pic = NULL;
        free(hv.pz_px); hv.pz_px = NULL;
        if (hv.mode && hv.fast) InvalidateRect(hv.fast, NULL, FALSE);
        else if (hv.ax) InvalidateRect(hv.ax, NULL, FALSE);
        return;
    }
    if (IsIconic(hv.main)) return;
    if (!hv.pz) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof wc);
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = hv_pz_proc;
        wc.hInstance = hv.inst;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_HAND);
        wc.lpszClassName = L"VirtualSlopHcsPaused";
        RegisterClassExW(&wc);
        hv.pz = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, hv.main, NULL, hv.inst, NULL);
        if (!hv.pz) return;
    }
    if (!hv.pz_pic) hv.pz_pic = hv_picture(&hv.pz_w, &hv.pz_h);   /* before the picture covers the view */
    ShowWindow(hv.pz, SW_SHOWNOACTIVATE);
    hv_pause_place();
}

/* ---- the switch between the views */
static void hv_set_mode(int m)
{
    if (m == hv.mode || !hv.fast) return;
    InterlockedExchange(&hv.mode, m);
    if (m) {
        ShowWindow(hv.fast, SW_SHOW);
        if (hv.ax) ShowWindow(hv.ax, SW_HIDE);
    } else {
        if (hv.ax) ShowWindow(hv.ax, SW_SHOW);
        ShowWindow(hv.fast, SW_HIDE);
    }
    hcs_fast_show(m);
    if (GetForegroundWindow() == hv.main) SetFocus(m ? hv.fast : hv.ax);
    hv_layout();
    log_debug("hcs", "hcs view: the window shows the %s", m ? "fast view" : "boot view (RDP)");
    hv_title();
}

/* Every 250 ms and on the fast view's news. One way: the boot view from
 * the start until the guest's capture is up and its first non-black
 * picture is here, then the fast view; a gap (lock, UAC, logoff, a new
 * capture process) stays in the fast view; only a capture or stream down
 * for 6 s (the guest service gives up after 5 s and hands the screen
 * back to Hyper-V Video) goes back. A calm switch: the side being left
 * stays, dimmed, under a band until the other side has its picture: the
 * fast view after its first non-black picture (10 s at most), the boot
 * view after the guest has handed back the screen and RDP has redrawn
 * (2.5 s by hand, 1 s after the fallback). */
static void hv_mode_tick(void)
{
    if (!hv.fast || hv_is_paused()) return;   /* paused: no frames, and that is not a lost fast view */
    HcsFastState st;
    hcs_fast_state(&st);
    int live = st.conn_up && st.cap_up && st.frames_seen;
    int m = hv.manual == 1 ? 1 : hv.manual == 2 ? 0 : live;
    ULONGLONG now = GetTickCount64();
    if (st.conn_up && !hv.conn_ms) hv.conn_ms = now;
    if (!hv.manual && !live && hv.mode && now - st.down_since_ms < HV_FALLBACK_MS) m = 1;
    if (m != hv.mode && (hv.ever_fast || m)) {
        if (!hv.pend_ms) hv.pend_ms = now;
        ULONGLONG wait = m ? (live ? 0 : 10000) : hv.manual == 2 ? 2500 : 1000;
        if (m && live && hv.fast_req_ms && now - hv.fast_req_ms < 3000) {
            /* by hand: the guest's new capture after the request, frames flowing */
            int fresh = st.hello_ms > hv.fast_req_ms &&
                        ((st.frames_since_hello >= 2 && now - st.hello_ms >= 300) || (st.frames_since_hello >= 1 && now - st.hello_ms >= 1200));
            if (!fresh) wait = 3000;
        }
        if (now - hv.pend_ms < wait) {
            hv_ov_set(m ? L"Switching to the fast view\x2026"
                        : hv.manual == 2 ? L"Switching to the boot view (RDP)\x2026"
                                         : L"The fast view stopped: showing the boot view (RDP)",
                      2);
            return;
        }
        if (m) hv.fast_req_ms = 0;
        if (m && !live) { hv.msg = L"The fast view has no picture yet"; hv.msg_until = now + 5000; }
        else if (!m && hv.manual != 2) { hv.msg = L"The fast view stopped: showing the boot view (RDP)"; hv.msg_until = now + 5000; }
        else hv.msg_until = 0;
        hv.pend_ms = 0;
        hv_set_mode(m);
    }
    hv.pend_ms = 0;
    if (hv.mode) hv.ever_fast = 1;
    if (now < hv.msg_until) hv_ov_set(hv.msg, 1);
    else if (!hv.mode && !hv.manual && !hv.ever_fast) {
        /* each text for a moment only (View > Fast view says what is missing) */
        int band = fv_boot_band(now, hv.t0, hv.conn_ms);
        hv_ov_set(band == FV_BAND_STARTING ? L"Starting the fast view\x2026" :
                  band == FV_BAND_BOOTING ? L"Booting \x2014 the fast view starts with the guest tools" : NULL, 1);
        if (hv.conn_ms && now - hv.conn_ms > 20000 && !hv.late_said) {
            hv.late_said = 1;
            vlog(LOG_WARN, "-engine hcs: no fast view 20 s after the guest's capture service connected: connected now %d, captures %d, "
                 "a picture %d (the guest's vslop-service.log and vslop-screen.log say why)", st.conn_up, st.cap_up, st.frames_seen);
        }
    } else hv_ov_set(NULL, 0);
}

/* The pointer over the window while it is in front: the shown view gets
 * the keyboard focus, so moves and keys reach the guest without a click
 * (the boot view's RDP control takes the mouse only with the focus) */
static void hv_focus_tick(void)
{
    POINT pt;
    RECT r;
    HWND target = hv.mode ? hv.fast : hv.ax, f = GetFocus();
    if (!target || vmw.in_loop || GetForegroundWindow() != hv.main || (GetKeyState(VK_LBUTTON) & 0x8000)) return;
    if (!GetCursorPos(&pt) || !GetClientRect(hv.main, &r)) return;
    MapWindowPoints(hv.main, NULL, (POINT *)&r, 2);
    if (PtInRect(&r, pt) && f != target && !IsChild(target, f)) SetFocus(target);
}

/* ---- the host key's hook: while the window is in front the host key's
 * events (and while it is held, every key's) go to the window as key
 * messages for vmwin_win.h, before the RDP control or Windows see them;
 * in the fast view the keys Windows would act on go to the guest. Win+L
 * stays the host's (Windows lets no program take it): the guest's lock is
 * the host key + L. Injected events are left alone. */
static int hv_ll_event(const KBDLLHOOKSTRUCT *k, int fg)
{
    if (k->flags & LLKHF_INJECTED) return 0;
    int up = (k->flags & LLKHF_UP) != 0, ext = (k->flags & LLKHF_EXTENDED) != 0, sc = (int)(k->scanCode & 0xff);
    unsigned vk = k->vkCode & 0xff;
    uint8_t bit = (uint8_t)(1u << (vk & 7));
    int taken = (hv.ll_taken[vk >> 3] & bit) != 0, host = ui_hostkey_is_sc(sc, ext) != 0;
    int held = 0;   /* a host key (member) is down and was taken */
    for (unsigned i = 0; i < sizeof hv.ll_host; i++) held |= hv.ll_host[i] & ~(i == vk >> 3 ? bit : 0);
    if (!taken && !fg) return 0;
    if (host || taken || (held && !up)) {
        LPARAM lp = 1 | (LPARAM)sc << 16 | (LPARAM)ext << 24;
        if (up) lp |= (LPARAM)3 << 30;
        else if (taken) lp |= (LPARAM)1 << 30;
        if (up) hv.ll_taken[vk >> 3] &= (uint8_t)~bit;
        else hv.ll_taken[vk >> 3] |= bit;
        if (up || !host) hv.ll_host[vk >> 3] &= (uint8_t)~bit;
        else hv.ll_host[vk >> 3] |= bit;
        UINT m = up ? WM_KEYUP : WM_KEYDOWN;
        if (k->flags & LLKHF_ALTDOWN) { m = up ? WM_SYSKEYUP : WM_SYSKEYDOWN; lp |= (LPARAM)1 << 29; }
        PostMessageW(hv.main, m, (WPARAM)vk, lp);
        return 1;
    }
    if (hv.mode) {
        HcsFastState st;
        hcs_fast_state(&st);
        if (!st.conn_up) return 0;
        int ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0, alt = (k->flags & LLKHF_ALTDOWN) != 0;
        int win = (GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000);
        int sys = vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS ||
                  (!vmw.tab_host && ((alt && (vk == VK_TAB || vk == VK_ESCAPE)) || (ctrl && vk == VK_ESCAPE))) || (win && vk != 'L');
        if (sys) { hcs_fast_key(sc, ext, up); return 1; }
    }
    return 0;
}
/* may Alt+Tab over the picture go to the guest: the fast view is live */
static int hv_hover_ok(void)
{
    HcsFastState st;
    if (!hv.mode) return 0;
    hcs_fast_state(&st);
    return st.conn_up;
}
static LRESULT CALLBACK hv_llkey(int code, WPARAM w, LPARAM l)
{
    if (code == HC_ACTION && hv.main) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)l;
        if (vmw_hover_event(hv.main, k, vmw_hover_wants(k) && GetForegroundWindow() != hv.main && hv_hover_ok() &&
                                            vmw_pointer_over(hv.main))) return 1;
    }
    if (code == HC_ACTION && hv.main && hv_ll_event((const KBDLLHOOKSTRUCT *)l, GetForegroundWindow() == hv.main)) return 1;
    return CallNextHookEx(NULL, code, w, l);
}
/* Windows calls the newest hook first, and the RDP control sets its own
 * (KeyboardHookMode 1) when it gets the focus: it would send the Windows
 * key to the guest before -host-key win is seen. So while the boot view is
 * in front, this window's hook is set anew on each TIMER_MODE tick; what
 * it does not take still goes on to the control's. */
static void hv_rehook_tick(void)
{
    if (hv.ll_thread && !hv.mode && GetForegroundWindow() == hv.main) PostThreadMessageW(hv.ll_tid, WM_APP_REHOOK, 0, 0);
}
/* on a thread of its own: Windows drops a low-level hook whose thread is
 * slow to answer, and the window's thread may be busy */
static DWORD WINAPI hv_llkey_thread(LPVOID arg)
{
    (void)arg;
    MSG m;
    PeekMessageW(&m, NULL, 0, 0, PM_NOREMOVE);
    HHOOK hk = SetWindowsHookExW(WH_KEYBOARD_LL, hv_llkey, GetModuleHandleW(NULL), 0);
    if (!hk) {
        log_debug("hcs", "hcs view: no keyboard hook (error %lu): the host key works in the fast view only",
                  (unsigned long)GetLastError());
        return 1;
    }
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (!m.hwnd && m.message == WM_APP_REHOOK) {   /* the new one first, so no key falls between */
            HHOOK top = SetWindowsHookExW(WH_KEYBOARD_LL, hv_llkey, GetModuleHandleW(NULL), 0);
            if (top) { UnhookWindowsHookEx(hk); hk = top; }
            continue;
        }
        DispatchMessageW(&m);
    }
    UnhookWindowsHookEx(hk);
    return 0;
}

/* the fast view's key messages: the host key's first (when the hook is not there) */
static int hv_fast_key_filter(UINT m, WPARAM w, LPARAM l)
{
    return vmwin_key(hv.main, m, w, l);
}

/* ---- the commands */
/* the shown view's picture (malloc'd 0x00RRGGBB, *w x *ht), NULL = none */
static uint32_t *hv_picture(int *wp, int *hp)
{
    int w = 0, ht = 0;
    uint32_t *px = hv.mode ? hcs_fast_picture(&w, &ht) : NULL;
    if (!px && hv.ax) {   /* the boot view: what the RDP control draws */
        RECT r;
        if (GetClientRect(hv.ax, &r) && r.right > 0 && r.bottom > 0) {
            BITMAPINFO bi;
            memset(&bi, 0, sizeof bi);
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = r.right;
            bi.bmiHeader.biHeight = -r.bottom;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            void *bits = NULL;
            HDC mem = CreateCompatibleDC(NULL);
            HBITMAP bmp = mem ? CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0) : NULL;
            if (bmp && bits) {
                HGDIOBJ old = SelectObject(mem, bmp);
                if (PrintWindow(hv.ax, mem, 1 | 2) && (px = (uint32_t *)malloc((size_t)r.right * r.bottom * 4)) != NULL) {   /* PW_CLIENTONLY | PW_RENDERFULLCONTENT */
                    GdiFlush();
                    memcpy(px, bits, (size_t)r.right * r.bottom * 4);
                    w = r.right;
                    ht = r.bottom;
                }
                SelectObject(mem, old);
            }
            if (bmp) DeleteObject(bmp);
            if (mem) DeleteDC(mem);
        }
    }
    *wp = w;
    *hp = ht;
    return px;
}

static void hv_screenshot(HWND h)
{
    int w = 0, ht = 0;
    uint32_t *px = hv_picture(&w, &ht);
    char path[1100], msg[1200];
    HostTime t;
    SYSTEMTIME s;
    GetLocalTime(&s);
    t.year = s.wYear; t.month = s.wMonth; t.day = s.wDay; t.hour = s.wHour; t.min = s.wMinute; t.sec = s.wSecond; t.dow = s.wDayOfWeek;
    const char *d = capture_dir();
    if (!px) snprintf(msg, sizeof msg, "screenshot: no picture yet");
    else if (!host_path_exists(d) && !CreateDirectoryA(d, NULL)) snprintf(msg, sizeof msg, "screenshot: cannot make the folder %s", d);
    else if (!capture_new_path(&t, ".png", path, sizeof path)) snprintf(msg, sizeof msg, "screenshot: no free file name in %s", d);
    else {
        size_t len = 0;
        uint8_t *img = img_encode(px, w, ht, 0, &len);
        if (img && host_save_file(path, img, len)) snprintf(msg, sizeof msg, "screenshot: %s (%dx%d)", path, w, ht);
        else snprintf(msg, sizeof msg, "screenshot: cannot write %s", path);
        free(img);
    }
    free(px);
    vlog(LOG_NOTE, "%s", msg);
    hv_note(h, msg);
}

/* the clipboard's text typed in the guest: as text through the fast view,
 * as US-layout key presses through the boot view (ASCII only) */
static void hv_paste(HWND h)
{
    if (!OpenClipboard(h)) return;
    HANDLE cd = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *t = cd ? (const wchar_t *)GlobalLock(cd) : NULL;
    if (t) {
        size_t n = wcsnlen(t, 8192);
        if (hv_fast_live()) hcs_fast_text(t, n);
        else {
            static HvKeys k;
            k.n = 0;
            for (size_t i = 0; i < n && k.n + 4 <= 512; i++) {
                int sc = t[i] < 0x80 ? hv_us_sc((unsigned char)t[i]) : 0;
                if (!sc) continue;
                if (sc & 0x100) hv_kpush(&k, 0x2a, 0);
                hv_kpush(&k, sc & 0xff, 0);
                hv_kpush(&k, sc & 0xff, 1);
                if (sc & 0x100) hv_kpush(&k, 0x2a, 1);
            }
            if (k.n) hv_send_keys(k.sc, k.up, k.n);
        }
        GlobalUnlock(cd);
    }
    CloseClipboard();
}

static void hv_fit(HWND h)
{
    int w = 0, ht = 0;
    uint32_t *px = hv.mode ? hcs_fast_picture(&w, &ht) : NULL;
    free(px);
    if (!w) { w = hv.v->width; ht = hv.v->height; }
    if (IsZoomed(h)) ShowWindow(h, SW_RESTORE);
    RECT wr = { 0, 0, w, ht };
    AdjustWindowRectEx(&wr, (DWORD)GetWindowLongPtrW(h, GWL_STYLE), GetMenu(h) != NULL, 0);
    SetWindowPos(h, NULL, 0, 0, wr.right - wr.left, wr.bottom - wr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

/* the guest agent's clipboard (agent_win.h), from TIMER_POLL */
static int hv_front(void) { return GetForegroundWindow() == hv.main; }
static void hv_agent_tick(HWND h)
{
    if (!hv.v->agent) return;
    int c = agent_connected();
    if (c && !hv.agent_was && hv_front()) agw_clip_out(h);   /* ours once the agent comes up */
    hv.agent_was = c;
    if (hv_front() || GetTickCount64() - hv.unfocus_ms <= 2000) agw_clip_in(h, &hv.clip_seen);
    char m[320];
    if (agw_drop_tick(m, sizeof m)) hv_note(h, m);   /* files going to the guest, and how they arrived */
}
/* the guest tools not connected: what the user most likely needs, said
 * where a file or the clipboard would go (Send files, a drop) */
#define HV_AGENT_MISSING L"The guest tools are not connected, so files and the clipboard cannot reach the guest.\n\n" \
    L"Most likely the guest has an older vslop-agent (before 0.7.0), which talks only over vslop's own virtio port, " \
    L"not over Hyper-V's socket. Update it: the guest tools disc is in the VM's CD drive while it runs with " \
    L"\"Guest tools disc\" on (vm.cfg: guest-tools); in the guest, run install.cmd on that disc as administrator. " \
    L"It replaces the old agent in place.\n\nIf the guest is still starting, wait until you are signed in."
static int hv_agent_ready(HWND h)
{
    if (!hv.v->agent) {
        MessageBoxW(h, L"The guest agent is off for this VM (-agent off), so files and the clipboard do not reach the guest.",
                    L"VirtualSlop", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    if (agent_connected()) return 1;
    MessageBoxW(h, HV_AGENT_MISSING, L"VirtualSlop", MB_OK | MB_ICONWARNING);
    return 0;
}
/* files for the guest, from the dialog (drop NULL) or dropped on the window */
static void hv_send_files(HWND h, HDROP drop)
{
    char err[256], m[300];
    if (!hv_agent_ready(h)) { if (drop) DragFinish(drop); return; }
    int sent = drop ? agw_drop(drop, err, sizeof err) : agw_send_dialog(h, err, sizeof err);
    if (sent < 0) hv_note(h, "the file dialog did not open");
    else if (err[0]) { snprintf(m, sizeof m, "files to the guest: %s", err); hv_note(h, m); }
    else if (sent) { snprintf(m, sizeof m, "%d file(s) going to the guest (Downloads\\vslop there)", sent); hv_note(h, m); }
}

static void hv_cmd(HWND h, int cmd)
{
    char msg[200] = "";
    static const long cad[6] = { 0x1d, 0x38, 0x153, 0x153, 0x38, 0x1d };
    static const VARIANT_BOOL cad_up[6] = { VARIANT_FALSE, VARIANT_FALSE, VARIANT_FALSE, VARIANT_TRUE, VARIANT_TRUE, VARIANT_TRUE };
    static const long win[2] = { 0x15b, 0x15b };
    static const VARIANT_BOOL win_up[2] = { VARIANT_FALSE, VARIANT_TRUE };
    switch (cmd) {
    case VMC_PAUSE:
    case VMC_POWER_BUTTON:
    case VMC_POWEROFF:
        if (hv.v->machine && !hv.v->machine(hv.v->ctx, cmd, msg, sizeof msg) && msg[0]) hv_note(h, msg);
        hv_title();
        hv_pause_tick();
        break;
    case VMC_CAD:
        if (hv_fast_live()) hcs_fast_action(1);   /* the guest service: SendSAS */
        else hv_send_keys(cad, cad_up, 6);
        break;
    case VMC_SEND_WIN:
        if (hv_fast_live()) hcs_fast_action(3);
        else hv_send_keys(win, win_up, 2);
        break;
    case VMC_LOCK:
        if (!hcs_fast_action(2)) hv_note(h, "Lock: the guest tools' capture service is not connected");
        break;
    case VMC_PASTE: hv_paste(h); break;
    case VMC_RELEASE_MOUSE: hcs_fast_release_mouse(); hv_title(); break;
    case VMC_SCREENSHOT: hv_screenshot(h); break;
    case VMC_FIT: hv_fit(h); break;
    case VMC_SEND_FILES: hv_send_files(h, NULL); break;
    case VMC_MIC:   /* the switch; not saved: the next start has vm.cfg's (as the native engine) */
        if (!hcs_audio_on()) break;
        hcs_audio_mic_set(!hcs_audio_mic());
        hv_note(h, hcs_audio_mic() ? "microphone on: the guest hears this computer's microphone while it records"
                                   : "microphone off: the guest records silence");
        break;
    case VMC_RECEIVED: if (hv.v->agent) agw_open_folder(h); break;
    case VMC_CD_TOOLS: {   /* this engine changes no disc while the VM runs: vm.cfg's switch, for the next start */
        char note[160], m2[400];
        int on = !hv.tools;
        ctl_cfg_set("guest-tools", on ? "on" : NULL, note, sizeof note);
        if (!note[0]) { hv_note(h, "guest tools disc: this VM has no settings file to keep it in (start it with -config)"); break; }
        hv.tools = on;
        snprintf(m2, sizeof m2, "guest tools disc: %s from the VM's next start%s", on ? "in the VM" : "not in the VM", note);
        vlog(LOG_NOTE, "%s", m2);
        hv_note(h, m2);
        break; }
    case VMC_VIEW_FAST:
    case VMC_VIEW_RDP:
        if (!hv.fast) break;
        {
            HcsFastState st;
            hcs_fast_state(&st);
            if (cmd == VMC_VIEW_FAST && !st.conn_up) {   /* nothing to switch to: said, not silently ignored */
                hv_note(h, "The fast view is not connected: the guest tools' screen service (VSlopScreen) does not answer yet");
                break;
            }
        }
        hv.manual = cmd == VMC_VIEW_FAST ? (hv.manual == 1 ? 0 : 1) : (hv.manual == 2 ? 0 : 2);   /* again: automatic */
        if (hv.manual == 1 || (!hv.manual && !hv.mode)) hv.fast_req_ms = GetTickCount64();
        hcs_fast_view(hv.manual == 2);   /* the boot view by hand: the guest hands the screen back to Hyper-V Video */
        hv_mode_tick();
        hv_title();
        break;
    default: break;
    }
}

static void hv_state(VmwState *s)
{
    memset(s, 0, sizeof *s);
    s->paused = hv.v->paused ? hv.v->paused(hv.v->ctx) : 0;
    HcsFastState st;
    memset(&st, 0, sizeof st);
    if (hv.fast) hcs_fast_state(&st);
    s->mouse_cap = st.mouse_captured;
    s->audio = hcs_audio_on();
    s->tools = hv.tools;
    s->tools_next = 1;
    s->mic = hcs_audio_mic();
    s->agent = hv.v->agent;
    s->agent_files = hv.v->agent && agent_files_to_guest();
    hv.ops.view_fast = hv.mode;
}

static LRESULT CALLBACK hv_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    LRESULT res;
    if (vmw.ops && vmwin_msg(h, msg, wp, lp, &res)) return res;
    switch (msg) {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
        /* the hook's keys that are not the host key's after all (a
         * combination's member alone), or the window's own focus */
        hv_guest_key((int)((lp >> 16) & 0xff), (int)((lp >> 24) & 1), msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
        return 0;
    case WM_SYSCHAR: return 0;
    case WM_SIZE: hv_layout(); hv_ov_place(); hv_pause_place(); return 0;
    case WM_MOVE: hv_ov_place(); hv_pause_place(); return 0;
    case WM_SETFOCUS: {
        HWND t = hv.mode ? hv.fast : hv.ax;
        if (t) SetFocus(t);
        return 0;
    }
    case WM_ERASEBKGND: return 1;   /* the views cover the whole client area */
    case WM_APP_CONNECTED: hv_on_pipe_connected((IUnknown *)lp); return 0;
    case WM_APP_CONN_ERROR:
        log_debug("hcs", "hcs view: pipe connector 0x%08lX (the VM still starting?), again", (unsigned long)wp);
        hv_drop_connector();
        hv_set_state(0);
        return 0;
    case WM_APP_RDP_EVENT: hv_rdp_event((int)wp, lp); return 0;
    case WM_APP_FAST:
        if (wp == HCS_FAST_EV_CONNECTED) hcs_fast_view(hv.manual == 2);   /* the guest's service learns the hand choice */
        hv_mode_tick();
        hv_title();
        return 0;
    case WM_CLIPBOARDUPDATE:
        if (hv.v->agent && hv_front()) agw_clip_out(h);
        return 0;
    case WM_ACTIVATE:
        if (hv.v->agent) {
            if (LOWORD(wp) == WA_INACTIVE) hv.unfocus_ms = GetTickCount64();
            else agw_clip_out(h);
        }
        break;
    case WM_TIMER:
        if (wp == TIMER_POLL) { hv_timer(h); hv_agent_tick(h); hv_title(); }
        else if (wp == TIMER_MODE) { hv_pause_tick(); hv_mode_tick(); hv_focus_tick(); hv_rehook_tick(); }
        return 0;
    case WM_CLOSE:
        if (WaitForSingleObject(hv.v->ended, 0) == WAIT_OBJECT_0) hv_leave(h);
        else if (hv.v->on_close(hv.v->ctx, h)) DestroyWindow(h);
        return 0;
    case WM_DROPFILES:
        hv_send_files(h, (HDROP)wp);
        return 0;
    case WM_APP_FRONT:
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        SetForegroundWindow(h);
        return 0;
    case WM_DESTROY:
        hv_front_wnd = NULL;
        hv_ov_set(NULL, 0);
        PostQuitMessage(0);
        return 0;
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
    if (v->host_key && ui_hostkey_set(v->host_key) < 0) vlog(LOG_WARN, "the VM's window: -host-key %s is not known here", v->host_key);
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
    int cwid = v->width, ch = v->height;
    int maxw = (work.right - work.left) * 9 / 10, maxh = (work.bottom - work.top) * 9 / 10;
    if (cwid > maxw && maxw > 0) { ch = ch * maxw / cwid; cwid = maxw; }
    if (ch > maxh && maxh > 0) { cwid = cwid * maxh / ch; ch = maxh; }
    RECT wr = { 0, 0, cwid, ch };
    AdjustWindowRectEx(&wr, WS_OVERLAPPEDWINDOW, v->menu == UI_MENU_ALWAYS, 0);
    hv.main = CreateWindowExW(0, wc.lpszClassName, v->title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                              CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, hv.inst, NULL);
    if (!hv.main) { vlog(LOG_ERR, "the VM's window: CreateWindowEx failed (error %lu)", (unsigned long)GetLastError()); goto out; }
    /* vslop's menus and host key; this window's commands */
    _snwprintf(hv.about, 399, L"vslop %hs\nEngine: Hyper-V (HCS), Windows' Host Compute Service", VSLOP_VERSION_NUM);
    hv.about[399] = 0;
    hv.ops.cmd = hv_cmd;
    hv.ops.state = hv_state;
    hv.tools = v->tools;
    hv.ops.about = hv.about;
    hv.ops.note = hv_note;
    hv.ops.guest_key = hv_guest_key;
    hv.ops.caps = v->caps;
    vmw.no_keystate = 1;   /* the hook takes the host key before Windows' key state sees it */
    vmwin_init(hv.main, &hv.ops, v->menu);
    vmw_llkey_set(hv.main, 0);   /* -host-key win: this window's own hook below takes it */
    hv.ll_thread = CreateThread(NULL, 0, hv_llkey_thread, NULL, 0, &hv.ll_tid);
    if (v->vm) hv.fast = hcs_fast_create(hv.main, v->vm, WM_APP_FAST, hv_fast_key_filter);
    if (!hv_create_control()) { DestroyWindow(hv.main); goto out; }
    hv.t0 = GetTickCount64();
    ShowWindow(hv.main, SW_SHOWNORMAL);
    UpdateWindow(hv.main);
    hv_front_wnd = hv.main;
    hv_layout();
    hv_title();
    hv_start_pipe();
    SetTimer(hv.main, TIMER_POLL, 500, NULL);
    SetTimer(hv.main, TIMER_MODE, 250, NULL);
    if (v->agent) {
        agw_clip_listen(hv.main);
        /* files dropped on the window (the RDP view and the fast view are
         * its children: the drop goes to the nearest window taking files) */
        if (!agent_files_to_guest()) ;   /* off for the VM (-agent-files): no drop cursor at all */
        else if (agw_drop_ok()) DragAcceptFiles(hv.main, TRUE);
        else vlog(LOG_NOTE, "the VM's window takes no dropped files while vslop runs as administrator (Windows blocks drops from "
                            "programs with less rights, and vslop keeps it so): use Devices > Send files to the guest");
    }
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (hv_left) return 0;   /* nothing taken down: other threads may still use it, the process ends next */
    rc = 0;
    vlog(LOG_NOTE, "the VM's window: closed; taking it down");
out:
    /* each step said before it starts: a hang shows where it is (and
     * hcs_win.c's cleanup does not wait for this thread: hcs_view_done) */
    if (hv.ll_thread) {
        vlog(LOG_NOTE, "the VM's window: taking down: the keyboard hook's thread");
        PostThreadMessageW(hv.ll_tid, WM_QUIT, 0, 0);
        WaitForSingleObject(hv.ll_thread, 2000);
        CloseHandle(hv.ll_thread);
    }
    vlog(LOG_NOTE, "the VM's window: taking down: the fast view");
    hcs_fast_destroy();
    vlog(LOG_NOTE, "the VM's window: taking down: the RDP connector and its events");
    hv_drop_connector();
    hv_unadvise();
    if (hv.ctl) {
        vlog(LOG_NOTE, "the VM's window: taking down: the RDP control (Disconnect, Release)");
        hv_disp_call0(hv.ctl_disp, L"Disconnect");
        if (hv.ctl_disp) IDispatch_Release(hv.ctl_disp);
        IUnknown_Release(hv.ctl);
    }
    if (hv.ctx) {
        vlog(LOG_NOTE, "the VM's window: taking down: the RDP context");
        ((fn_v)VT_FN(hv.ctx, SLOT_CTX_TERM))(hv.ctx);
        IUnknown_Release(hv.ctx);
    }
    if (hv.ov_font) DeleteObject(hv.ov_font);
    free(hv.pz_pic);
    free(hv.pz_px);
    hv.pz_pic = hv.pz_px = NULL;
    hv.pz = NULL;   /* an owned window: gone with the main one */
    memset(&hv, 0, sizeof hv);
    vlog(LOG_NOTE, "the VM's window: taking down: OLE");
    OleUninitialize();
    vlog(LOG_NOTE, "the VM's window: taken down");
    return rc;
}

int hcs_view_front(void)
{
    HWND h = hv_front_wnd;
    return h && IsWindow(h) && PostMessageW(h, WM_APP_FRONT, 0, 0);
}
HWND hcs_view_hwnd(void) { return hv_front_wnd; }
int hcs_view_left(void) { return hv_left != 0; }
