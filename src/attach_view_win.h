/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * attach_view_win.h - the viewer for a running VM started with -attach NAME
 * (src/attach_win.h): a window that shows its screen and sends it the keys
 * and the pointer, for VMs that run headless or as a Windows service.
 * Closing it leaves the VM running. Used by vslop-manager.exe ("Open
 * screen"); the protocol is src/attach.h.
 *
 *   attc_open()     connect: \\.\pipe\vslop-attach-NAME, read the AttHello,
 *                   map the screen it names (read-only)
 *   attc_poll()     a new picture, if there is one
 *   attc_send()     one input message
 *   attv_open()     all of it in a window (needs a message loop)
 *
 * Nothing read from the pipe or the shared memory is trusted: the hello is
 * checked (magic, version, a NUL-terminated name in Global\ or Local\
 * vslop-screen-*), and attach.h's att_view_read() bounds every size by the
 * real size of the mapping (VirtualQuery). The pipe is opened with
 * SECURITY_IDENTIFICATION, so the VM's side cannot act as this user.
 *
 * Window keys: everything goes to the guest as scan codes, except
 * Ctrl+Alt+End (sends Ctrl+Alt+Del, as Remote Desktop does). The window's
 * system menu has "Press the power button" and "Send Ctrl+Alt+Del".
 */
#include "attach.h"
#include "altgr_win.h"   /* AltGr's made-up left Ctrl kept from the guest */

typedef struct {
    HANDLE pipe, sect;
    const void *block;
    size_t size;
    AttView v;
    uint32_t *pix;
    size_t cap;
} AttClient;

static void attc_close(AttClient *c)
{
    if (c->block) UnmapViewOfFile(c->block);
    if (c->sect) CloseHandle(c->sect);
    if (c->pipe && c->pipe != INVALID_HANDLE_VALUE) CloseHandle(c->pipe);
    free(c->pix);
    memset(c, 0, sizeof *c);
}

/* 1 = connected; else 0 and err */
static int attc_open(AttClient *c, const char *name, char *err, size_t errn)
{
    memset(c, 0, sizeof *c);
    if (!att_name_ok(name)) { snprintf(err, errn, "not a valid attach name"); return 0; }
    wchar_t pn[96];
    _snwprintf(pn, 95, L"\\\\.\\pipe\\vslop-attach-%hs", name);
    pn[95] = 0;
    c->pipe = CreateFileW(pn, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                          SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    if (c->pipe == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        snprintf(err, errn, e == ERROR_FILE_NOT_FOUND ? "the VM is not running, or was started without -attach %s" :
                            e == ERROR_PIPE_BUSY ? "another viewer is attached to %s" :
                            e == ERROR_ACCESS_DENIED ? "access denied: %s belongs to another user" : "cannot connect to %s", name);
        c->pipe = NULL;
        return 0;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(c->pipe, &mode, NULL, NULL);
    AttHello hi;
    DWORD n = 0;
    if (!ReadFile(c->pipe, &hi, sizeof hi, &n, NULL) || n != sizeof hi || hi.magic != ATT_MAGIC || hi.version != ATT_VERSION) {
        snprintf(err, errn, "%s did not answer as a vslop screen", name);
        attc_close(c);
        return 0;
    }
    wchar_t sn[96];
    int i;
    for (i = 0; i < 95 && hi.section[i]; i++) sn[i] = (wchar_t)hi.section[i];
    sn[i] = 0;
    if (i == 95 || (wcsncmp(sn, L"Global\\vslop-screen-", 20) && wcsncmp(sn, L"Local\\vslop-screen-", 19))) {
        snprintf(err, errn, "%s named an unexpected screen", name);
        attc_close(c);
        return 0;
    }
    c->sect = OpenFileMappingW(FILE_MAP_READ, FALSE, sn);
    if (c->sect) c->block = MapViewOfFile(c->sect, FILE_MAP_READ, 0, 0, 0);
    MEMORY_BASIC_INFORMATION mi;
    if (!c->block || !VirtualQuery(c->block, &mi, sizeof mi)) {
        snprintf(err, errn, "cannot open the screen of %s (%lu)", name, GetLastError());
        attc_close(c);
        return 0;
    }
    c->size = mi.RegionSize < hi.section_size ? mi.RegionSize : hi.section_size;
    return 1;
}

/* 1 = c->pix holds a new picture (c->v.w x c->v.h; rows *y0..*y1 new),
 * 0 = nothing new, -1 = the screen is not valid or the VM has gone */
static int attc_poll(AttClient *c, int *y0, int *y1)
{
    const volatile AttHdr *H = (const volatile AttHdr *)c->block;
    if (c->size < ATT_HDR_SIZE) return -1;
    if (H->state == ATT_ENDED) return -1;
    uint32_t w = H->w, h = H->h;
    if (w <= ATT_MAX_W && h <= ATT_MAX_H && (size_t)w * h > c->cap) {
        uint32_t *p = (uint32_t *)realloc(c->pix, (size_t)w * h * 4);
        if (!p) return 0;
        c->pix = p;
        c->cap = (size_t)w * h;
        c->v.have = 0;
    }
    return att_view_read(c->block, c->size, &c->v, c->pix, c->cap, y0, y1);
}

static int attc_send(AttClient *c, const AttMsg *m)
{
    DWORD n;
    return WriteFile(c->pipe, m, sizeof *m, &n, NULL) && n == sizeof *m;
}

/* ---------------------------------------------------------- the window */
#define ATTV_IDM_POWER 0x0110
#define ATTV_IDM_CAD   0x0120
#define ATTV_TIMER_ALTGR 2   /* SetTimer id: a lone left Ctrl waited long enough (altgr_win.h); 1 is the picture's */

typedef struct {
    AttClient c;
    int btn;
    int sized;
    char name[ATT_NAME_MAX + 1];
    UiAltGr altgr;
    int replay;              /* key messages past the AltGr filter being handled */
} AttViewWin;

static void attv_key(AttViewWin *v, uint8_t sc, int ext, int down)
{
    AttMsg m = { ATT_KEY, sc, (uint8_t)ext, (uint8_t)down, 0, 0 };
    attc_send(&v->c, &m);
}
static void attv_cad(AttViewWin *v)
{
    attv_key(v, 0x1D, 0, 1); attv_key(v, 0x38, 0, 1); attv_key(v, 0x53, 1, 1);
    attv_key(v, 0x53, 1, 0); attv_key(v, 0x38, 0, 0); attv_key(v, 0x1D, 0, 0);
}
static void attv_pointer(HWND h, AttViewWin *v, LPARAM l, int wheel)
{
    RECT rc;
    GetClientRect(h, &rc);
    int x = (short)LOWORD(l), y = (short)HIWORD(l);
    int cw = rc.right > 1 ? rc.right - 1 : 1, ch = rc.bottom > 1 ? rc.bottom - 1 : 1;
    x = x < 0 ? 0 : x > cw ? cw : x;
    y = y < 0 ? 0 : y > ch ? ch : y;
    AttMsg m = { ATT_POINTER, (uint8_t)v->btn, (uint8_t)(int8_t)wheel, 0, (int32_t)((int64_t)x * 32767 / cw), (int32_t)((int64_t)y * 32767 / ch) };
    attc_send(&v->c, &m);
}
static void attv_fit(HWND h, int w, int hh)
{
    RECT wa, rc = { 0, 0, w, hh };
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    DWORD st = (DWORD)GetWindowLongW(h, GWL_STYLE), ex = (DWORD)GetWindowLongW(h, GWL_EXSTYLE);
    AdjustWindowRectEx(&rc, st, FALSE, ex);
    int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    int maxw = (wa.right - wa.left) * 9 / 10, maxh = (wa.bottom - wa.top) * 9 / 10;
    if (ww > maxw || wh > maxh) {   /* scale down, keeping the shape */
        double s = (double)maxw / ww < (double)maxh / wh ? (double)maxw / ww : (double)maxh / wh;
        ww = (int)(ww * s); wh = (int)(wh * s);
    }
    SetWindowPos(h, NULL, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static LRESULT CALLBACK attv_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    AttViewWin *v = (AttViewWin *)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!v) return DefWindowProcW(h, m, w, l);
    if (!v->replay) {   /* the left Ctrl Windows makes up for AltGr: not the guest's (altgr_win.h) */
        UiAltGrKey k[2];
        int n = -1;
        if (altgr_win_is_key(m)) n = altgr_win_key(&v->altgr, h, m, w, l, (DWORD)GetMessageTime(), ATTV_TIMER_ALTGR, k);
        else if (m == WM_TIMER && w == ATTV_TIMER_ALTGR) altgr_win_timer(&v->altgr, h, w, ATTV_TIMER_ALTGR, k, &n);
        else if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN) {
            v->replay++;
            if (altgr_win_flush(&v->altgr, h, ATTV_TIMER_ALTGR, k)) attv_proc(h, k[0].msg, (WPARAM)k[0].wp, (LPARAM)k[0].lp);
            v->replay--;
        } else if (m == WM_KILLFOCUS) ui_altgr_unfocus(&v->altgr);
        if (n >= 0) {
            v->replay++;
            for (int i = 0; i < n; i++) attv_proc(h, k[i].msg, (WPARAM)k[i].wp, (LPARAM)k[i].lp);
            v->replay--;
            return 0;
        }
    }
    switch (m) {
    case WM_TIMER: {
        int y0, y1, ow = v->c.v.w, oh = v->c.v.h;
        int r = attc_poll(&v->c, &y0, &y1);
        if (r < 0) {
            KillTimer(h, 1);
            wchar_t t[160];
            _snwprintf(t, 159, L"%hs - the VM has stopped", v->name);
            t[159] = 0;
            SetWindowTextW(h, t);
            return 0;
        }
        if (r > 0) {
            if (!v->sized || v->c.v.w != ow || v->c.v.h != oh) { attv_fit(h, v->c.v.w, v->c.v.h); v->sized = 1; InvalidateRect(h, NULL, FALSE); }
            else {
                RECT rc;
                GetClientRect(h, &rc);
                RECT u = { 0, (int)((int64_t)y0 * rc.bottom / v->c.v.h), rc.right, (int)(((int64_t)y1 + 1) * rc.bottom / v->c.v.h + 1) };
                InvalidateRect(h, &u, FALSE);
            }
        }
        return 0; }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        if (v->c.v.have && v->c.pix) {
            BITMAPINFO bi;
            memset(&bi, 0, sizeof bi);
            bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = v->c.v.w; bi.bmiHeader.biHeight = -v->c.v.h;
            bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
            SetStretchBltMode(dc, (rc.right >= v->c.v.w && rc.bottom >= v->c.v.h) ? COLORONCOLOR : HALFTONE);
            SetBrushOrgEx(dc, 0, 0, NULL);
            StretchDIBits(dc, 0, 0, rc.right, rc.bottom, 0, 0, v->c.v.w, v->c.v.h, v->c.pix, &bi, DIB_RGB_COLORS, SRCCOPY);
        } else FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        EndPaint(h, &ps);
        return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && ((const volatile AttHdr *)v->c.block)->tablet) { SetCursor(NULL); return TRUE; }
        break;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
        if (down && w == VK_END && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_MENU) & 0x8000)) { attv_cad(v); return 0; }
        uint8_t sc = (uint8_t)((l >> 16) & 0xFF);
        if (sc && sc < 0x80) attv_key(v, sc, (int)((l >> 24) & 1), down);
        return 0; }
    case WM_CHAR: case WM_SYSCHAR: return 0;
    case WM_LBUTTONDOWN: v->btn |= 1; SetCapture(h); attv_pointer(h, v, l, 0); return 0;
    case WM_RBUTTONDOWN: v->btn |= 2; SetCapture(h); attv_pointer(h, v, l, 0); return 0;
    case WM_MBUTTONDOWN: v->btn |= 4; SetCapture(h); attv_pointer(h, v, l, 0); return 0;
    case WM_LBUTTONUP: v->btn &= ~1; if (!v->btn) ReleaseCapture(); attv_pointer(h, v, l, 0); return 0;
    case WM_RBUTTONUP: v->btn &= ~2; if (!v->btn) ReleaseCapture(); attv_pointer(h, v, l, 0); return 0;
    case WM_MBUTTONUP: v->btn &= ~4; if (!v->btn) ReleaseCapture(); attv_pointer(h, v, l, 0); return 0;
    case WM_MOUSEMOVE: attv_pointer(h, v, l, 0); return 0;
    case WM_MOUSEWHEEL: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        ScreenToClient(h, &p);
        attv_pointer(h, v, MAKELPARAM(p.x, p.y), GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA);
        return 0; }
    case WM_KILLFOCUS: {
        AttMsg r = { ATT_RELEASE, 0, 0, 0, 0, 0 };
        v->btn = 0;
        attc_send(&v->c, &r);
        return 0; }
    case WM_SYSCOMMAND:
        if ((w & 0xFFF0) == ATTV_IDM_POWER) { AttMsg p = { ATT_POWER, 0, 0, 0, 0, 0 }; attc_send(&v->c, &p); return 0; }
        if ((w & 0xFFF0) == ATTV_IDM_CAD) { attv_cad(v); return 0; }
        break;
    case WM_DESTROY:
        KillTimer(h, 1);
        attc_close(&v->c);
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        free(v);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* A viewer window for the VM attached as name (title: what to call it).
 * NULL and err if it cannot connect. */
static HWND attv_open(HINSTANCE inst, const char *name, const wchar_t *title, char *err, size_t errn)
{
    static int reg;
    if (!reg) {
        WNDCLASSW wc;
        memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = attv_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));   /* the program icon (src/vslop.ico) */
        wc.lpszClassName = L"vslopAttachView";
        if (!RegisterClassW(&wc)) { snprintf(err, errn, "cannot register the window class"); return NULL; }
        reg = 1;
    }
    AttViewWin *v = (AttViewWin *)calloc(1, sizeof *v);
    if (!v) { snprintf(err, errn, "out of memory"); return NULL; }
    if (!attc_open(&v->c, name, err, errn)) { free(v); return NULL; }
    snprintf(v->name, sizeof v->name, "%s", name);
    HWND h = CreateWindowExW(0, L"vslopAttachView", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                             CW_USEDEFAULT, CW_USEDEFAULT, 800, 600, NULL, NULL, inst, NULL);
    if (!h) { attc_close(&v->c); free(v); snprintf(err, errn, "cannot make the window"); return NULL; }
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)v);
    HMENU sm = GetSystemMenu(h, FALSE);
    if (sm) {
        AppendMenuW(sm, MF_SEPARATOR, 0, NULL);
        AppendMenuW(sm, MF_STRING, ATTV_IDM_POWER, L"Press the &power button");
        AppendMenuW(sm, MF_STRING, ATTV_IDM_CAD, L"Send Ctrl+Alt+&Del (also Ctrl+Alt+End)");
    }
    SetTimer(h, 1, 15, NULL);
    return h;
}
