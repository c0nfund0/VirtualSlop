/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * monwin_win.h - the VM window's monitors 2-4 (-monitors N, -vga virtio):
 * one top-level window each, titled "NAME - Monitor 2" and so on. Included
 * once, by src/vslop.c, after the main window's code (it uses its statics:
 * g_hwnd, win_name, tab_btn, win_bars(), win_keys_let_go(), wndproc()).
 *
 * What a monitor window does:
 *  - shows head k of dev_display.h (virtio-gpu scanout k), scaled into the
 *    window with bars, as the main window shows monitor 1; black, with a
 *    line saying so, while the guest does not use that monitor;
 *  - follows the guest's mode for it until the user resizes it; after
 *    that, asks the guest for the window's size for that monitor
 *    (vgpu_request_size_head(), 300 ms after the last change), as the main
 *    window does for monitor 1;
 *  - keys go to the guest exactly as in the main window (wndproc() gets
 *    them, the host key and its chords included): there is one keyboard,
 *    and the guest gives it to whichever of its windows has focus;
 *  - the pointer: while the guest reads the tablet (-usb or virtio-input),
 *    the position goes to it in the coordinates of the whole desktop - the
 *    guest's own arrangement when it shows every monitor from one
 *    framebuffer (X11), else side by side in number order (vgpu_layout(),
 *    display_head_tablet()) - and the guest's cursor is drawn under
 *    the host's (vgpu_host_pointer_head()). Without the tablet a monitor
 *    window takes no mouse input (the PS/2 mouse is relative: it has no
 *    monitors; capture it in the main window);
 *  - a drag crosses windows: with a button held since the press in one
 *    window (main or monitor), moving over another of the VM's windows
 *    moves the tablet to that monitor's place in the desktop, and the
 *    button-up lands there (mon_drag_move(), display_drag_pick());
 *  - dragged by its title bar it follows the mouse, as the main window
 *    (vmw_move_msg(), vmwin_win.h);
 *  - its X disconnects the monitor, as pulling its cable
 *    (vgpu_monitor_set(): the guest sees it go) and hides the window;
 *    Devices > Monitors (also in the host key's menu) and the control
 *    port's `monitor N on` connect it again and the window comes back.
 *    The window follows the monitor's state whoever changed it, a
 *    snapshot load too (mon_sync()); it only shows a hidden window, so a
 *    minimized one stays minimized until the user restores it. -monitors
 *    sets how many monitors there are; closing the main window ends the
 *    VM as before.
 * Not done: full screen for monitors 2-4, the menu bar in them, the
 * pause picture on them (they keep the last frame).
 */
#ifndef VSLOP_MONWIN_WIN_H
#define VSLOP_MONWIN_WIN_H

#define MON_TIMER_ASK  2   /* SetTimer id: ask the guest for the window's size */
#define MON_TIMER_FIT  3   /* SetTimer id: follow the guest's mode */
static HWND mon_hwnd[DISPLAY_HEADS];        /* [0] unused: monitor 1 is g_hwnd; written before the timer thread starts */
static int mon_user_sized[DISPLAY_HEADS], mon_fitting, mon_tracking[DISPLAY_HEADS];
static int mon_fit_w[DISPLAY_HEADS], mon_fit_h[DISPLAY_HEADS];
static int mon_cw[DISPLAY_HEADS], mon_ch[DISPLAY_HEADS];   /* the client size at the last WM_SIZE that was not a minimize */

static int mon_head(HWND h)
{
    for (int k = 1; k < DISPLAY_HEADS; k++) if (mon_hwnd[k] == h) return k;
    return 0;
}

static void mon_title(int k)
{
    char t[300];
    wchar_t w[300];
    snprintf(t, sizeof t, "%s - Monitor %d", win_name[0] ? win_name : "vslop", k + 1);
    if (MultiByteToWideChar(CP_UTF8, 0, t, -1, w, 300)) SetWindowTextW(mon_hwnd[k], w);
}

/* The client size for a w x h picture: as large, or scaled down to fit
 * the work area, same shape. */
static void mon_client_size(int *w, int *h)
{
    RECT wa;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
    int aw = (wa.right - wa.left) * 9 / 10, ah = (wa.bottom - wa.top) * 9 / 10;
    if (aw > 0 && ah > 0 && (*w > aw || *h > ah)) {
        if ((int64_t)*w * ah > (int64_t)*h * aw) { *h = (int)((int64_t)*h * aw / *w); *w = aw; }
        else { *w = (int)((int64_t)*w * ah / *h); *h = ah; }
    }
}
static void mon_set_client(HWND h, int w, int ht)
{
    RECT fr = { 0, 0, w, ht };
    AdjustWindowRect(&fr, WIN_STYLE, FALSE);
    mon_fitting++;
    SetWindowPos(h, NULL, 0, 0, fr.right - fr.left, fr.bottom - fr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    mon_fitting--;
}
/* Until the user resizes it, the window takes the guest's mode for its monitor. */
static void mon_fit(int k)
{
    int w, h;
    if (!display_head_size(k, &w, &h) || w < 1 || h < 1) return;
    if (w == mon_fit_w[k] && h == mon_fit_h[k]) return;
    mon_fit_w[k] = w; mon_fit_h[k] = h;
    InvalidateRect(mon_hwnd[k], NULL, FALSE);
    if (mon_user_sized[k] || IsZoomed(mon_hwnd[k]) || IsIconic(mon_hwnd[k])) return;
    mon_client_size(&w, &h);
    mon_set_client(mon_hwnd[k], w, h);
}

static void mon_paint(HWND hw, int k, HDC dc)
{
    RECT rc;
    GetClientRect(hw, &rc);
    int w, h;
    if (!display_head_size(k, &w, &h) || w < 1 || h < 1) {   /* not in use: black, and why */
        FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetTextColor(dc, RGB(160, 160, 160));
        SetBkMode(dc, TRANSPARENT);
        char t[120];
        snprintf(t, sizeof t, "Monitor %d: the guest does not use it (yet)", k + 1);
        DrawTextA(dc, t, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    static uint32_t *pix[DISPLAY_HEADS];
    static size_t pix_n[DISPLAY_HEADS];
    if ((size_t)w * (size_t)h > pix_n[k]) {
        free(pix[k]);
        pix_n[k] = (size_t)w * (size_t)h;
        pix[k] = (uint32_t *)malloc(pix_n[k] * 4);
        if (!pix[k]) { pix_n[k] = 0; return; }
    }
    display_head_render(k, pix[k], w, h, 0);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;   /* top-down */
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    int v[4];
    display_view(rc.right, rc.bottom, w, h, v);
    win_bars(dc, &rc, v);
    /* smooth only when shrinking, and not while a window is moved or resized (vmw_mv: HALFTONE costs the most) */
    SetStretchBltMode(dc, (v[2] >= w && v[3] >= h) || vmw_mv.active ? COLORONCOLOR : HALFTONE);
    SetBrushOrgEx(dc, 0, 0, NULL);
    StretchDIBits(dc, v[0], v[1], v[2], v[3], 0, 0, w, h, pix[k], &bi, DIB_RGB_COLORS, SRCCOPY);
}

/* Monitor k's window follows the monitor: shown while it is connected,
 * hidden while it is not (or while the guest has fewer monitors, after
 * loading an older snapshot). Only a hidden window is shown: a minimized
 * one is visible and is left alone, so nothing undoes the user's
 * minimize. Called every 250 ms (MON_TIMER_FIT) and after a change. */
static void mon_sync(int k)
{
    HWND h = mon_hwnd[k];
    if (!h) return;
    int on = vgpu_monitor_on(k) > 0, vis = IsWindowVisible(h) != 0;
    mon_fitting++;   /* not the user's resize */
    if (on && !vis) ShowWindow(h, SW_SHOWNOACTIVATE);
    else if (!on && vis) {
        if (GetCapture() == h) { tab_btn = 0; ReleaseCapture(); }
        mon_tracking[k] = 0;
        ShowWindow(h, SW_HIDE);
    }
    mon_fitting--;
}
/* Monitor k connected or disconnected from the window: its X, Devices >
 * Monitors. The guest is told, the window follows. */
static void mon_connect(int k, int on)
{
    if (k < 1 || k >= DISPLAY_HEADS) return;
    int r = vgpu_monitor_set(k, on);
    if (r == VGPU_REQ_NONE) { win_note("monitor %d: the guest has fewer monitors now", k + 1); return; }
    mon_sync(k);
    if (r != VGPU_REQ_SAME)
        win_note(on ? "monitor %d connected" : "monitor %d disconnected (Devices > Monitors connects it again)", k + 1);
}

/* The pointer at client point l of monitor k's window to the tablet. */
static void mon_tablet_send(HWND hw, int k, LPARAM l, int wheel)
{
    RECT rc;
    int w, h, v[4], px, py, tx, ty;
    if (!display_head_size(k, &w, &h) || w < 1 || h < 1 || !GetClientRect(hw, &rc)) return;
    display_view(rc.right, rc.bottom, w, h, v);
    int in = display_view_pixel(v, w, h, (short)LOWORD(l), (short)HIWORD(l), &px, &py);
    display_head_tablet(k, px, py, w, h, &tx, &ty);
    input_tablet_event(tx, ty, tab_btn, wheel);
    vgpu_host_pointer_head(k, in, px, py);
    if (in && !mon_tracking[k]) {   /* WM_MOUSELEAVE when it leaves the window */
        TRACKMOUSEEVENT te = { sizeof te, TME_LEAVE, hw, 0 };
        mon_tracking[k] = TrackMouseEvent(&te) != 0;
    }
}

/* A move (or the button-up) while a mouse button is held: Windows sends
 * it to window h, which has the capture since the press, wherever the
 * pointer is. Over another of this VM's monitor windows (the one on top
 * there, else by rectangle) the tablet goes to that monitor's place in
 * the desktop and the guest's cursor is drawn in that window, so a drag
 * carries on across monitors; over none, h's nearest edge, as without
 * the other windows (display_drag_pick()). Returns 0 when it does not
 * apply (no capture, one monitor): the caller sends the move itself. */
static int mon_drag_move(HWND h, LPARAM l, int wheel)
{
    if (!g_vga_virtio || g_monitors < 2 || GetCapture() != h) return 0;
    POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
    if (!ClientToScreen(h, &p)) return 0;
    HWND top = WindowFromPoint(p);
    if (top) top = GetAncestor(top, GA_ROOT);
    DisplayWin win[DISPLAY_HEADS];
    int n = 0, cur = -1, hit = -1;
    for (int k = 0; k < DISPLAY_HEADS && k < g_monitors; k++) {
        HWND hw = k ? mon_hwnd[k] : g_hwnd;
        RECT rc;
        POINT o = { 0, 0 };
        int pw, ph;
        if (!hw || !IsWindowVisible(hw) || IsIconic(hw) || !display_head_size(k, &pw, &ph) || pw < 1 || ph < 1 ||
            !GetClientRect(hw, &rc) || !ClientToScreen(hw, &o))
            continue;
        DisplayWin d = { k, o.x, o.y, rc.right, rc.bottom, pw, ph };
        if (hw == h) cur = n;
        if (hw == top) hit = n;
        win[n++] = d;
    }
    int px, py, in;
    int i = display_drag_pick(win, n, cur, hit, p.x, p.y, &px, &py, &in);
    if (i < 0) return 0;   /* h shows no picture: as before */
    int tx, ty;
    display_head_tablet(win[i].head, px, py, win[i].w, win[i].h, &tx, &ty);
    input_tablet_event(tx, ty, tab_btn, wheel);
    vgpu_host_pointer_head(win[i].head, in, px, py);
    return 1;
}

static LRESULT CALLBACK mon_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    int k = mon_head(h);
    if (!k) return DefWindowProcA(h, m, w, l);
    vmw_move_msg(h, m, l);   /* dragged by its title bar: follows the mouse (vmwin_win.h); never handled */
    switch (m) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: case WM_CHAR: case WM_SYSCHAR:
        return wndproc(g_hwnd, m, w, l);   /* one keyboard: as typed into the main window */
    case WM_CLOSE: mon_connect(k, 0); return 0;   /* the monitor's cable pulled; the window hides, not destroyed */
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        mon_paint(h, k, dc);
        EndPaint(h, &ps);
        return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_EXITSIZEMOVE: InvalidateRect(h, NULL, FALSE); break;   /* the picture at full quality again */
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT && input_tablet_active()) { SetCursor(NULL); return TRUE; }   /* the guest draws its own */
        break;
    case WM_SIZE: {
        InvalidateRect(h, NULL, FALSE);
        if (w == SIZE_MINIMIZED) return 0;
        int cw = LOWORD(l), ch = HIWORD(l), same = cw == mon_cw[k] && ch == mon_ch[k];
        mon_cw[k] = cw; mon_ch[k] = ch;
        /* the user's resize: ask the guest once it stays put. Not a restore
         * from minimized or a show at the same size: asking the guest then
         * made it re-read its displays for nothing (and GNOME on X11 put
         * its arrangement back) */
        if (!mon_fitting && !same) {
            mon_user_sized[k] = 1;
            SetTimer(h, MON_TIMER_ASK, 300, NULL);
        }
        return 0; }
    case WM_TIMER:
        if (w == MON_TIMER_ASK) {
            RECT rc;
            KillTimer(h, MON_TIMER_ASK);
            if (!IsIconic(h) && GetClientRect(h, &rc) && rc.right > 0 && rc.bottom > 0) {
                uint32_t ow, oh;
                int r = vgpu_request_size_head(k, rc.right, rc.bottom, &ow, &oh);
                if (r == VGPU_REQ_SENT || r == VGPU_REQ_KEPT)
                    fprintf(stderr, "vslop: monitor %d window %ldx%ld: guest display %ux%u %s\n", k + 1, (long)rc.right,
                            (long)rc.bottom, (unsigned)ow, (unsigned)oh, r == VGPU_REQ_SENT ? "asked" : "kept until a virtio-gpu driver starts");
            }
        } else if (w == MON_TIMER_FIT) { mon_sync(k); mon_fit(k); }
        return 0;
    case WM_KILLFOCUS:
        if (tab_btn) { tab_btn = 0; ReleaseCapture(); }
        win_keys_let_go();   /* as the main window: a key held now goes up elsewhere */
        return 0;
    case WM_MOUSELEAVE: mon_tracking[k] = 0; vgpu_host_pointer_head(k, 0, 0, 0); return 0;
    }
    if (input_tablet_active()) {
        switch (m) {
        case WM_LBUTTONDOWN: tab_btn |= 1; SetCapture(h); mon_tablet_send(h, k, l, 0); return 0;
        case WM_RBUTTONDOWN: tab_btn |= 2; SetCapture(h); mon_tablet_send(h, k, l, 0); return 0;
        case WM_MBUTTONDOWN: tab_btn |= 4; SetCapture(h); mon_tablet_send(h, k, l, 0); return 0;
        /* a button-up goes where the drag ended (mon_drag_move()), then the capture ends */
        case WM_LBUTTONUP: tab_btn &= ~1; if (!mon_drag_move(h, l, 0)) mon_tablet_send(h, k, l, 0); if (!tab_btn) ReleaseCapture(); return 0;
        case WM_RBUTTONUP: tab_btn &= ~2; if (!mon_drag_move(h, l, 0)) mon_tablet_send(h, k, l, 0); if (!tab_btn) ReleaseCapture(); return 0;
        case WM_MBUTTONUP: tab_btn &= ~4; if (!mon_drag_move(h, l, 0)) mon_tablet_send(h, k, l, 0); if (!tab_btn) ReleaseCapture(); return 0;
        case WM_MOUSEMOVE: if (!mon_drag_move(h, l, 0)) mon_tablet_send(h, k, l, 0); return 0;
        case WM_MOUSEWHEEL: {
            POINT p = { (short)LOWORD(l), (short)HIWORD(l) };   /* screen coordinates here */
            ScreenToClient(h, &p);
            mon_tablet_send(h, k, MAKELPARAM(p.x, p.y), GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA);
            return 0; }
        }
    }
    return DefWindowProcA(h, m, w, l);
}

/* After the main window: one window per monitor 2..-monitors, cascaded
 * to the right of it. */
static void mon_create(HINSTANCE inst, HICON icon)
{
    if (!g_vga_virtio || g_monitors < 2) return;
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = mon_wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hIcon = icon;
    wc.lpszClassName = "vslop-monitor";
    RegisterClassA(&wc);
    RECT mr;
    GetWindowRect(g_hwnd, &mr);
    for (int k = 1; k < g_monitors && k < DISPLAY_HEADS; k++) {
        int w = 1280, h = 800;   /* the size the guest is offered (dev_virtio_gpu.c VGPU_DEF_W/H) */
        mon_client_size(&w, &h);
        RECT fr = { 0, 0, w, h };
        AdjustWindowRect(&fr, WIN_STYLE, FALSE);
        mon_fitting++;
        mon_hwnd[k] = CreateWindowA("vslop-monitor", "vslop", WIN_STYLE | WS_VISIBLE, mr.left + 40 * k, mr.top + 40 * k,
                                    fr.right - fr.left, fr.bottom - fr.top, NULL, NULL, inst, NULL);
        mon_fitting--;
        if (!mon_hwnd[k]) { fprintf(stderr, "vslop: monitor %d: no window (error %lu)\n", k + 1, GetLastError()); continue; }
        RECT cr;   /* its first WM_SIZE came before mon_hwnd[k] was set: the size it was made at */
        if (GetClientRect(mon_hwnd[k], &cr)) { mon_cw[k] = cr.right; mon_ch[k] = cr.bottom; }
        mon_title(k);
        SetTimer(mon_hwnd[k], MON_TIMER_FIT, 250, NULL);
    }
}

/* From timer_thread() with paint_step(): a monitor whose picture changed
 * is repainted (at most once per refresh), and each at least 4 times a
 * second. InvalidateRect() may be called from any thread. */
static void mon_paint_step(void)
{
    static unsigned seen[DISPLAY_HEADS];
    static uint64_t next_ok[DISPLAY_HEADS], next_full[DISPLAY_HEADS];
    uint64_t t = host_ns();
    for (int k = 1; k < DISPLAY_HEADS; k++) {
        if (!mon_hwnd[k] || t < next_ok[k]) continue;
        unsigned f = display_frame_head(k);
        if (f == seen[k] && t < next_full[k]) continue;
        seen[k] = f;
        int r[4];
        (void)display_take_dirty_head(k, r);   /* the whole window: the area is not needed */
        InvalidateRect(mon_hwnd[k], NULL, FALSE);
        next_full[k] = t + 250000000ull;
        LONG hz = vmw_mv.active ? 30 : g_refresh_hz;   /* a window is being moved or resized: rarer */
        next_ok[k] = t + 1000000000ull / (uint64_t)(hz > 0 ? hz : 60) - 500000ull;
    }
}

#endif /* VSLOP_MONWIN_WIN_H */
