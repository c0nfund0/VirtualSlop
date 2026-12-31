/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_ui_win.h - the look of vslop-manager.exe, included by
 * src/manager_win.c (one translation unit):
 *  - icons drawn here at run time for the screen's DPI (no image files, no
 *    one else's artwork): the toolbar's, the VM list's (one per guest type),
 *    the state dots and the settings categories. Each icon is a few GDI
 *    shapes drawn 4x larger and averaged down, so its edges are smooth at
 *    any size; colours from a small palette.
 *  - the toolbar, the details pane beside the VM list, and the settings
 *    window's category list and pages (one dialog, controls shown per page);
 *  - the small dialogs behind the Storage, Network and Shared folders
 *    pages, and the VirtualBox import dialog.
 * Everything here is plain Win32 + common controls 6, the same with MinGW
 * and MSVC; uxtheme's SetWindowTheme is looked up at run time.
 */

/* ------------------------------------------------------------ DPI */
static UINT ui_dpi(HWND h)
{
    typedef UINT (WINAPI *GetDpiForWindowFn)(HWND);
    static GetDpiForWindowFn fn;
    static int looked;
    if (!looked) { looked = 1; fn = (GetDpiForWindowFn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"); }
    UINT d = fn && h ? fn(h) : 0;
    if (!d) { HDC dc = GetDC(NULL); d = (UINT)GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(NULL, dc); }
    return d ? d : 96;
}
static int ui_px(HWND h, int px96) { return MulDiv(px96, (int)ui_dpi(h), 96); }
static void ui_explorer_theme(HWND h)
{
    typedef HRESULT (WINAPI *SetWindowThemeFn)(HWND, LPCWSTR, LPCWSTR);
    static SetWindowThemeFn fn;
    static int looked;
    if (!looked) { looked = 1; HMODULE m = LoadLibraryW(L"uxtheme.dll"); if (m) fn = (SetWindowThemeFn)(void *)GetProcAddress(m, "SetWindowTheme"); }
    if (fn) fn(h, L"Explorer", NULL);
}
static HFONT ui_font(HWND h, int pt, int weight, int italic)
{
    return CreateFontW(-MulDiv(pt, (int)ui_dpi(h), 72), 0, 0, 0, weight, italic, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

/* ------------------------------------------------------------ icons */
#define UI_BLUE   RGB(0x2F, 0x6F, 0xDE)
#define UI_GREEN  RGB(0x22, 0xA3, 0x5A)
#define UI_RED    RGB(0xD9, 0x44, 0x3B)
#define UI_AMBER  RGB(0xE0, 0x9A, 0x1E)
#define UI_SLATE  RGB(0x4E, 0x5A, 0x6B)
#define UI_GRAY   RGB(0x9A, 0xA3, 0xAE)
#define UI_TEAL   RGB(0x13, 0x9C, 0x9C)
#define UI_VIOLET RGB(0x7B, 0x4F, 0xD6)
#define UI_WHITE  RGB(0xFF, 0xFF, 0xFF)

enum {
    IC_NEW, IC_IMPORT, IC_SETTINGS, IC_SERVICE, IC_START, IC_SHUTDOWN, IC_STOP, IC_RESET, IC_SCREEN, IC_LOG, IC_FOLDER,
    IC_DELETE, IC_PREFS, IC_SHOT, IC_REC, IC_RECSTOP, IC_SNAP, IC_CAPTS, IC_PAUSE, IC_TB_N,
    /* the VM list: one tile per guest type */
    IC_OS_WIN = IC_TB_N, IC_OS_LINUX, IC_OS_OTHER, IC_OS_SECURE, IC_OS_ERROR,
    /* state dots */
    IC_DOT_RUN, IC_DOT_STOP, IC_DOT_BUSY, IC_DOT_ERR,
    /* settings categories */
    IC_CAT_GENERAL, IC_CAT_SYSTEM, IC_CAT_DISPLAY, IC_CAT_STORAGE, IC_CAT_NETWORK, IC_CAT_SHARE, IC_CAT_SOUND,
    IC_CAT_SECURITY, IC_CAT_REMOTE, IC_CAT_USB, IC_N
};

/* Pens and brushes in the 24-unit space (k = pixels per unit) */
static HPEN ui_pen(double k, double w)
{
    LOGBRUSH lb = { BS_SOLID, RGB(255, 255, 255), 0 };
    DWORD wi = (DWORD)(w * k + 0.5);
    return ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, wi ? wi : 1, &lb, 0, NULL);
}
#define UU(v) ((int)((v) * k + 0.5))
static void ui_line(HDC dc, double k, double w, double x0, double y0, double x1, double y1)
{
    HPEN p = ui_pen(k, w), o = (HPEN)SelectObject(dc, p);
    MoveToEx(dc, UU(x0), UU(y0), NULL); LineTo(dc, UU(x1), UU(y1));
    SelectObject(dc, o); DeleteObject(p);
}
static void ui_poly(HDC dc, double k, double w, const double *xy, int n, int fill, int closed)
{
    POINT pt[24];
    for (int i = 0; i < n && i < 24; i++) { pt[i].x = UU(xy[2 * i]); pt[i].y = UU(xy[2 * i + 1]); }
    HPEN p = w > 0 ? ui_pen(k, w) : (HPEN)GetStockObject(NULL_PEN), o = (HPEN)SelectObject(dc, p);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(fill ? WHITE_BRUSH : NULL_BRUSH));
    if (fill || closed) Polygon(dc, pt, n); else Polyline(dc, pt, n);
    SelectObject(dc, ob); SelectObject(dc, o);
    if (w > 0) DeleteObject(p);
}
/* a rounded rectangle; fill 2 = erase (black) */
static void ui_rrect(HDC dc, double k, double w, double x0, double y0, double x1, double y1, double r, int fill)
{
    HPEN p = w > 0 ? ui_pen(k, w) : (HPEN)GetStockObject(NULL_PEN), o = (HPEN)SelectObject(dc, p);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(fill == 2 ? BLACK_BRUSH : fill ? WHITE_BRUSH : NULL_BRUSH));
    RoundRect(dc, UU(x0), UU(y0), UU(x1), UU(y1), UU(2 * r), UU(2 * r));
    SelectObject(dc, ob); SelectObject(dc, o);
    if (w > 0) DeleteObject(p);
}
static void ui_circle(HDC dc, double k, double w, double cx, double cy, double r, int fill)
{
    HPEN p = w > 0 ? ui_pen(k, w) : (HPEN)GetStockObject(NULL_PEN), o = (HPEN)SelectObject(dc, p);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(fill == 2 ? BLACK_BRUSH : fill ? WHITE_BRUSH : NULL_BRUSH));
    Ellipse(dc, UU(cx - r), UU(cy - r), UU(cx + r), UU(cy + r));
    SelectObject(dc, ob); SelectObject(dc, o);
    if (w > 0) DeleteObject(p);
}
/* an arc of the circle (cx, cy, r) from angle a0 to a1 degrees, counter-clockwise, 0 = east */
static void ui_arc(HDC dc, double k, double w, double cx, double cy, double r, double a0, double a1)
{
    HPEN p = ui_pen(k, w), o = (HPEN)SelectObject(dc, p);
    double pi = 3.14159265358979;
    SetArcDirection(dc, AD_COUNTERCLOCKWISE);
    Arc(dc, UU(cx - r), UU(cy - r), UU(cx + r), UU(cy + r), UU(cx + r * cos(a0 * pi / 180)), UU(cy - r * sin(a0 * pi / 180)),
        UU(cx + r * cos(a1 * pi / 180)), UU(cy - r * sin(a1 * pi / 180)));
    SelectObject(dc, o); DeleteObject(p);
}
static void ui_gear(HDC dc, double k, double cx, double cy, double ro, double ri, double hole)
{
    double xy[48], pi = 3.14159265358979;
    for (int i = 0; i < 24; i++) {   /* 8 teeth: outer, outer, inner pairs */
        double a = (i / 24.0) * 2 * pi + pi / 24, r = (i % 3) == 2 ? ri : ro;
        xy[2 * i] = cx + r * cos(a); xy[2 * i + 1] = cy + r * sin(a);
    }
    ui_poly(dc, k, 0, xy, 24, 1, 1);
    ui_circle(dc, k, 0, cx, cy, ri - 0.3, 1);
    ui_circle(dc, k, 0, cx, cy, hole, 2);
}

/* Layer `layer` of icon `ic` in white on black; returns its colour, or
 * (COLORREF)-1 when the icon has no such layer */
static COLORREF ui_shape(int ic, int layer, HDC dc, double k)
{
#define L(n, col) if (layer == (n)) { col_ = (col);
#define END_L return col_; }
    COLORREF col_ = 0;
    switch (ic) {
    case IC_NEW:
        L(0, UI_BLUE) ui_rrect(dc, k, 2, 3.5, 3.5, 20.5, 20.5, 4, 0); END_L
        L(1, UI_GREEN) ui_line(dc, k, 2.6, 12, 7.5, 12, 16.5); ui_line(dc, k, 2.6, 7.5, 12, 16.5, 12); END_L
        break;
    case IC_IMPORT: {
        L(0, UI_SLATE) double t[] = { 3, 13, 3, 20.5, 21, 20.5, 21, 13 }; ui_poly(dc, k, 2, t, 4, 0, 0); END_L
        L(1, UI_BLUE) ui_line(dc, k, 2.4, 12, 3, 12, 12); double h[] = { 7, 10, 17, 10, 12, 16 }; ui_poly(dc, k, 1, h, 3, 1, 1); END_L
        break; }
    case IC_SHOT: {   /* a camera */
        L(0, UI_SLATE) double b[] = { 2.5, 7.5, 7.5, 7.5, 9.5, 4.5, 14.5, 4.5, 16.5, 7.5, 21.5, 7.5, 21.5, 19.5, 2.5, 19.5 };
            ui_poly(dc, k, 1.8, b, 8, 0, 1); END_L
        L(1, UI_TEAL) ui_circle(dc, k, 0, 12, 13, 3.6, 1); END_L
        break; }
    case IC_REC:      /* a red dot in a ring */
        L(0, UI_RED) ui_circle(dc, k, 1.8, 12, 12, 9, 0); ui_circle(dc, k, 0, 12, 12, 5.2, 1); END_L
        break;
    case IC_SNAP: {   /* snapshots: three disk layers, the top one current */
        L(0, UI_SLATE) ui_rrect(dc, k, 1.8, 5.5, 3, 20.5, 8.5, 2, 0); ui_rrect(dc, k, 1.8, 4.5, 9.5, 19.5, 15, 2, 0); END_L
        L(1, UI_VIOLET) ui_rrect(dc, k, 0, 3, 16, 18.5, 22, 2, 1); END_L
        L(2, UI_WHITE) ui_circle(dc, k, 0, 15.3, 19, 1.3, 1); END_L
        break; }
    case IC_CAPTS: {  /* captures: a picture in front of another, with a hill and a sun */
        L(0, UI_SLATE) double b[] = { 6, 2.5, 21.5, 2.5, 21.5, 14.5 }; ui_poly(dc, k, 1.8, b, 3, 0, 0);
            ui_rrect(dc, k, 1.8, 2.5, 6.5, 18, 21.5, 1.5, 0); END_L
        L(1, UI_TEAL) double h[] = { 4.5, 19.5, 9.5, 13, 12.5, 16.5, 14, 15, 16, 19.5 }; ui_poly(dc, k, 0, h, 5, 1, 1); END_L
        L(2, UI_AMBER) ui_circle(dc, k, 0, 13.5, 10.5, 1.8, 1); END_L
        break; }
    case IC_RECSTOP:  /* recording: a red ring with a square to stop it */
        L(0, UI_RED) ui_circle(dc, k, 1.8, 12, 12, 9, 0); ui_rrect(dc, k, 0, 8, 8, 16, 16, 1.2, 1); END_L
        break;
    case IC_SETTINGS:
        L(0, UI_SLATE) ui_gear(dc, k, 12, 12, 10, 7.2, 3.2); END_L
        break;
    case IC_SERVICE:
        L(0, UI_SLATE) ui_rrect(dc, k, 1.8, 3, 3.5, 21, 10.5, 2, 0); ui_rrect(dc, k, 1.8, 3, 13.5, 21, 20.5, 2, 0); END_L
        L(1, UI_GREEN) ui_circle(dc, k, 0, 16.5, 7, 1.7, 1); ui_circle(dc, k, 0, 16.5, 17, 1.7, 1); END_L
        break;
    case IC_START: {
        L(0, UI_GREEN) double t[] = { 7, 4.5, 19.5, 12, 7, 19.5 }; ui_poly(dc, k, 2, t, 3, 1, 1); END_L
        break; }
    case IC_SHUTDOWN:
        L(0, UI_AMBER) ui_arc(dc, k, 2.4, 12, 13, 7.8, 125, 55); ui_line(dc, k, 2.4, 12, 3, 12, 11.5); END_L
        break;
    case IC_STOP:
        L(0, UI_RED) ui_rrect(dc, k, 0, 5, 5, 19, 19, 3, 1); END_L
        break;
    case IC_PAUSE:    /* two amber bars */
        L(0, UI_AMBER) ui_rrect(dc, k, 0, 6, 5, 10.5, 19, 1.5, 1); ui_rrect(dc, k, 0, 13.5, 5, 18, 19, 1.5, 1); END_L
        break;
    case IC_RESET: {
        L(0, UI_BLUE) ui_arc(dc, k, 2.4, 12, 12.5, 7.5, 70, 10);
        double h[] = { 9.5, 1.8, 15.5, 5.2, 9.8, 8.6 }; ui_poly(dc, k, 1, h, 3, 1, 1); END_L
        break; }
    case IC_SCREEN: case IC_CAT_DISPLAY:
        L(0, UI_SLATE) ui_rrect(dc, k, 2, 2.5, 4, 21.5, 17, 2, 0); ui_line(dc, k, 2, 8.5, 21, 15.5, 21); ui_line(dc, k, 2, 12, 17, 12, 21); END_L
        L(1, UI_TEAL) ui_rrect(dc, k, 0, 5.5, 7, 18.5, 14, 1, 1); END_L
        break;
    case IC_LOG: case IC_CAT_GENERAL: {
        L(0, UI_SLATE) double t[] = { 5, 2.5, 14.5, 2.5, 19, 7, 19, 21.5, 5, 21.5 }; ui_poly(dc, k, 1.8, t, 5, 0, 1); END_L
        L(1, UI_BLUE) ui_line(dc, k, 1.6, 8.5, 10.5, 15.5, 10.5); ui_line(dc, k, 1.6, 8.5, 14, 15.5, 14); ui_line(dc, k, 1.6, 8.5, 17.5, 13, 17.5); END_L
        break; }
    case IC_FOLDER: case IC_CAT_SHARE: {
        L(0, UI_AMBER) double t[] = { 2, 5.5, 9, 5.5, 11, 7.5, 22, 7.5, 22, 20, 2, 20 }; ui_poly(dc, k, 1, t, 6, 1, 1); END_L
        L(1, UI_WHITE) ui_line(dc, k, 1.2, 2.5, 10, 21.5, 10); END_L
        break; }
    case IC_DELETE: {
        L(0, UI_RED) ui_line(dc, k, 2, 4, 6, 20, 6);
        double hnd[] = { 9, 6, 9, 3, 15, 3, 15, 6 }; ui_poly(dc, k, 1.8, hnd, 4, 0, 0);
        double b[] = { 6, 8, 18, 8, 17, 21, 7, 21 }; ui_poly(dc, k, 1.8, b, 4, 0, 1);
        ui_line(dc, k, 1.6, 10, 11, 10, 18); ui_line(dc, k, 1.6, 14, 11, 14, 18); END_L
        break; }
    case IC_PREFS:
        L(0, UI_SLATE) ui_line(dc, k, 1.6, 3, 6, 21, 6); ui_line(dc, k, 1.6, 3, 12, 21, 12); ui_line(dc, k, 1.6, 3, 18, 21, 18); END_L
        L(1, UI_BLUE) ui_circle(dc, k, 0, 8, 6, 2.6, 1); ui_circle(dc, k, 0, 15, 12, 2.6, 1); ui_circle(dc, k, 0, 10, 18, 2.6, 1); END_L
        break;
    /* guest types: a coloured tile with a white sign */
    case IC_OS_WIN: case IC_OS_LINUX: case IC_OS_OTHER: case IC_OS_SECURE: case IC_OS_ERROR: {
        COLORREF tile = ic == IC_OS_WIN ? UI_BLUE : ic == IC_OS_LINUX ? UI_AMBER : ic == IC_OS_SECURE ? UI_GREEN : ic == IC_OS_ERROR ? UI_RED : UI_SLATE;
        L(0, tile) ui_rrect(dc, k, 0, 1, 1, 23, 23, 5, 1); END_L
        L(1, UI_WHITE)
            if (ic == IC_OS_WIN) { ui_rrect(dc, k, 1.6, 5.5, 6.5, 18.5, 17.5, 1, 0); ui_rrect(dc, k, 0, 5.5, 6.5, 18.5, 9.5, 1, 1); }
            else if (ic == IC_OS_LINUX) { double t[] = { 6.5, 7.5, 11, 12, 6.5, 16.5 }; ui_poly(dc, k, 2.2, t, 3, 0, 0); ui_line(dc, k, 2.2, 12.5, 16.5, 17.5, 16.5); }
            else if (ic == IC_OS_SECURE) {
                double s[] = { 12, 4.5, 18, 7, 17.2, 14, 12, 19.5, 6.8, 14, 6, 7 }; ui_poly(dc, k, 1.8, s, 6, 0, 1);
                double c[] = { 9.2, 12, 11.4, 14.3, 15, 9.8 }; ui_poly(dc, k, 1.8, c, 3, 0, 0);
            } else if (ic == IC_OS_ERROR) { ui_line(dc, k, 2.6, 12, 6, 12, 13); ui_circle(dc, k, 0, 12, 17.3, 1.6, 1); }
            else { double t[] = { 6, 6, 15.5, 6, 18, 8.5, 18, 18, 6, 18 }; ui_poly(dc, k, 1.6, t, 5, 0, 1); ui_rrect(dc, k, 0, 9, 6, 15, 10, 0.5, 1); ui_rrect(dc, k, 1.4, 8.5, 13, 15.5, 18, 0.5, 0); }
        END_L
        break; }
    case IC_DOT_RUN: case IC_DOT_STOP: case IC_DOT_BUSY: case IC_DOT_ERR:
        L(0, ic == IC_DOT_RUN ? UI_GREEN : ic == IC_DOT_STOP ? UI_GRAY : ic == IC_DOT_BUSY ? UI_AMBER : UI_RED) ui_circle(dc, k, 0, 12, 12, 5.5, 1); END_L
        break;
    case IC_CAT_SYSTEM:
        L(0, UI_SLATE) ui_rrect(dc, k, 1.8, 6, 6, 18, 18, 2, 0);
        for (int i = 0; i < 3; i++) { double p = 9 + 3 * i; ui_line(dc, k, 1.4, p, 2.5, p, 5.5); ui_line(dc, k, 1.4, p, 18.5, p, 21.5); ui_line(dc, k, 1.4, 2.5, p, 5.5, p); ui_line(dc, k, 1.4, 18.5, p, 21.5, p); }
        END_L
        L(1, UI_BLUE) ui_rrect(dc, k, 0, 9, 9, 15, 15, 1, 1); END_L
        break;
    case IC_CAT_STORAGE:
        L(0, UI_SLATE) ui_rrect(dc, k, 1.8, 3, 5, 21, 19, 2.5, 0); ui_line(dc, k, 1.6, 3.5, 13, 20.5, 13); END_L
        L(1, UI_GREEN) ui_circle(dc, k, 0, 17, 16, 1.4, 1); END_L
        break;
    case IC_CAT_NETWORK:
        L(0, UI_SLATE) ui_line(dc, k, 1.6, 12, 8, 12, 16); ui_line(dc, k, 1.6, 5, 16, 19, 16); ui_line(dc, k, 1.6, 5, 16, 5, 18); ui_line(dc, k, 1.6, 19, 16, 19, 18); END_L
        L(1, UI_BLUE) ui_rrect(dc, k, 0, 8.5, 2.5, 15.5, 8.5, 1.2, 1); ui_rrect(dc, k, 0, 2, 17.5, 8, 22, 1, 1); ui_rrect(dc, k, 0, 16, 17.5, 22, 22, 1, 1); END_L
        break;
    case IC_CAT_SOUND: {
        L(0, UI_SLATE) double t[] = { 3, 9, 7, 9, 12, 4.5, 12, 19.5, 7, 15, 3, 15 }; ui_poly(dc, k, 1, t, 6, 1, 1); END_L
        L(1, UI_BLUE) ui_arc(dc, k, 1.8, 12, 12, 4.5, -45, 45); ui_arc(dc, k, 1.8, 12, 12, 8.5, -50, 50); END_L
        break; }
    case IC_CAT_SECURITY: {
        L(0, UI_GREEN) double s[] = { 12, 2.5, 20, 5.5, 19, 13.5, 12, 21.5, 5, 13.5, 4, 5.5 }; ui_poly(dc, k, 1, s, 6, 1, 1); END_L
        L(1, UI_WHITE) double c[] = { 8.5, 12, 11, 14.5, 15.5, 9 }; ui_poly(dc, k, 2, c, 3, 0, 0); END_L
        break; }
    case IC_CAT_USB: {   /* the USB trident */
        L(0, UI_SLATE) ui_line(dc, k, 2, 12, 4.5, 12, 18.5); ui_circle(dc, k, 0, 12, 19.5, 2.4, 1);
            double l[] = { 12, 14, 7, 11, 7, 8.5 }; ui_poly(dc, k, 2, l, 3, 0, 0);
            double r[] = { 12, 12, 17, 9, 17, 7 }; ui_poly(dc, k, 2, r, 3, 0, 0); END_L
        L(1, UI_BLUE) double t[] = { 12, 1.5, 9.5, 5, 14.5, 5 }; ui_poly(dc, k, 1, t, 3, 1, 1);
            ui_rrect(dc, k, 0, 5.3, 5.5, 8.7, 8.9, 0.6, 1); ui_circle(dc, k, 0, 17, 6.2, 1.9, 1); END_L
        break; }
    case IC_CAT_REMOTE:
        L(0, UI_SLATE) ui_rrect(dc, k, 2, 2.5, 4, 21.5, 17, 2, 0); ui_line(dc, k, 2, 8.5, 21, 15.5, 21); ui_line(dc, k, 2, 12, 17, 12, 21); END_L
        L(1, UI_VIOLET) { double a[] = { 8, 13.5, 15.5, 7.5 }; ui_poly(dc, k, 2, a, 2, 0, 0); double h[] = { 11, 7, 16.5, 6.5, 16, 12 }; ui_poly(dc, k, 1, h, 3, 1, 1); } END_L
        break;
    }
#undef L
#undef END_L
    return (COLORREF)-1;
}

/* icon `ic` at px x px as a 32-bit premultiplied-alpha DIB section;
 * disabled: grey, half transparent */
static HBITMAP ui_icon_bitmap(int ic, int px, int disabled)
{
    const int SS = 4, S = px * SS;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = px; bi.bmiHeader.biHeight = -px;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
    void *outbits = NULL;
    HDC sdc = GetDC(NULL), mdc = CreateCompatibleDC(sdc);
    HBITMAP out = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &outbits, NULL, 0);
    BITMAPINFO bb = bi;
    bb.bmiHeader.biWidth = S; bb.bmiHeader.biHeight = -S;
    void *big = NULL;
    HBITMAP bm = CreateDIBSection(sdc, &bb, DIB_RGB_COLORS, &big, NULL, 0);
    if (!out || !bm) { if (out) DeleteObject(out); if (bm) DeleteObject(bm); DeleteDC(mdc); ReleaseDC(NULL, sdc); return NULL; }
    memset(outbits, 0, (size_t)px * px * 4);
    HGDIOBJ old = SelectObject(mdc, bm);
    double k = S / 24.0;
    for (int layer = 0; layer < 4; layer++) {
        memset(big, 0, (size_t)S * S * 4);
        COLORREF col = ui_shape(ic, layer, mdc, k);
        if (col == (COLORREF)-1) break;
        GdiFlush();
        if (disabled) col = RGB(0xA8, 0xAE, 0xB6);
        double cr = GetRValue(col) / 255.0, cg = GetGValue(col) / 255.0, cb = GetBValue(col) / 255.0;
        const uint8_t *b = (const uint8_t *)big;
        uint8_t *o = (uint8_t *)outbits;
        for (int y = 0; y < px; y++)
            for (int x = 0; x < px; x++) {
                unsigned sum = 0;
                for (int j = 0; j < SS; j++)
                    for (int i = 0; i < SS; i++) sum += b[(((size_t)(y * SS + j) * S) + (size_t)(x * SS + i)) * 4 + 2];
                double a = sum / (255.0 * SS * SS);
                if (disabled) a *= 0.55;
                if (a <= 0) continue;
                uint8_t *p = o + ((size_t)y * px + x) * 4;   /* BGRA, premultiplied: src over dst */
                double da = p[3] / 255.0;
                p[0] = (uint8_t)(cb * a * 255 + p[0] * (1 - a) + 0.5);
                p[1] = (uint8_t)(cg * a * 255 + p[1] * (1 - a) + 0.5);
                p[2] = (uint8_t)(cr * a * 255 + p[2] * (1 - a) + 0.5);
                p[3] = (uint8_t)((a + da * (1 - a)) * 255 + 0.5);
            }
    }
    SelectObject(mdc, old);
    DeleteObject(bm);
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
    return out;
}
/* icons [first, first + n) in an image list of px x px */
static HIMAGELIST ui_imagelist(int first, int n, int px, int disabled)
{
    HIMAGELIST il = ImageList_Create(px, px, ILC_COLOR32, n, 4);
    for (int i = 0; i < n; i++) {
        HBITMAP b = ui_icon_bitmap(first + i, px, disabled);
        ImageList_Add(il, b, NULL);
        if (b) DeleteObject(b);
    }
    return il;
}

/* ------------------------------------------------------------ toolbar */
static HWND g_tb, g_details;
static HIMAGELIST g_tb_il, g_tb_il_off, g_list_il;
static const struct { int id, icon; const wchar_t *text, *tip; } ui_tb_buttons[] = {
    { IDC_NEW, IC_NEW, L"New", L"Create a new VM" },
    { IDC_IMPORT, IC_IMPORT, L"Import", L"Import a VirtualBox VM or a vslop command line" },
    { 0, 0, NULL, NULL },
    { IDC_SETTINGS, IC_SETTINGS, L"Settings", L"Change the selected VM's hardware and options" },
    { IDC_SERVICE, IC_SERVICE, L"Service", L"Run the VM as a Windows service, without anyone logged in" },
    { IDC_SNAPS, IC_SNAP, L"Snapshots", L"Take, restore and delete snapshots of the VM's disks; while it runs, Take and Restore include its running state" },
    { 0, 0, NULL, NULL },
    { IDC_START, IC_START, L"Start", L"Start the selected VM (Enter, double-click)" },
    { IDC_PAUSE, IC_PAUSE, L"Pause", L"Pause the running VM (its CPUs stop, nothing is lost); again to resume" },
    { IDC_SHUTDOWN, IC_SHUTDOWN, L"Shut down", L"Press the VM's power button: the guest shuts down" },
    { IDC_STOP, IC_STOP, L"Stop", L"Turn the VM off at once (unsaved work in the guest is lost)" },
    { IDC_RESET, IC_RESET, L"Reset", L"Reset the VM, like a PC's reset button" },
    { IDC_VIEW, IC_SCREEN, L"Screen", L"Open the screen of a VM running in the background" },
    { IDC_SHOT, IC_SHOT, L"Screenshot", L"Save a picture of the running VM's screen (the VM's capture folder)" },
    { IDC_REC, IC_REC, L"Record", L"Record the running VM's screen and sound into a video; again to stop" },
    { IDC_CAPTS, IC_CAPTS, L"Captures", L"The VM's screenshots and recordings: look at, open, rename, delete" },
    { 0, 0, NULL, NULL },
    { IDC_LOG, IC_LOG, L"Log", L"vslop's messages for this VM" },
    { IDC_FOLDER, IC_FOLDER, L"Folder", L"Open the VM's folder" },
    { IDC_DELETE, IC_DELETE, L"Delete", L"Delete the VM (Del)" },
    { 0, 0, NULL, NULL },
    { IDC_PREFS, IC_PREFS, L"Preferences", L"Where VMs are kept, the UEFI firmware" },
};
#define UI_TB_N ((int)(sizeof ui_tb_buttons / sizeof ui_tb_buttons[0]))

static void ui_tb_images(void)
{
    int px = ui_px(g_main, 24);
    if (g_tb_il) ImageList_Destroy(g_tb_il);
    if (g_tb_il_off) ImageList_Destroy(g_tb_il_off);
    g_tb_il = ui_imagelist(0, IC_TB_N, px, 0);
    g_tb_il_off = ui_imagelist(0, IC_TB_N, px, 1);
    SendMessageW(g_tb, TB_SETIMAGELIST, 0, (LPARAM)g_tb_il);
    SendMessageW(g_tb, TB_SETDISABLEDIMAGELIST, 0, (LPARAM)g_tb_il_off);
    SendMessageW(g_tb, TB_SETBITMAPSIZE, 0, MAKELPARAM(px, px));
    SendMessageW(g_tb, TB_SETPADDING, 0, MAKELPARAM(ui_px(g_main, 14), ui_px(g_main, 8)));
    SendMessageW(g_tb, TB_AUTOSIZE, 0, 0);
}
static void ui_tb_widths(void);
/* each button as wide as its label (some toolbars, Wine's among them, cut
 * labels short with BTNS_AUTOSIZE) */
static HFONT g_tb_font;
static void ui_tb_widths(void)
{
    if (!g_tb_font) {   /* the labels in the dialog's font, measured with it */
        g_tb_font = (HFONT)SendMessageW(g_main, WM_GETFONT, 0, 0);
        SendMessageW(g_tb, WM_SETFONT, (WPARAM)g_tb_font, FALSE);
    }
    HDC dc = GetDC(g_tb);
    HGDIOBJ o = SelectObject(dc, g_tb_font ? (HGDIOBJ)g_tb_font : GetStockObject(DEFAULT_GUI_FONT));
    for (int i = 0; i < UI_TB_N; i++) {
        if (!ui_tb_buttons[i].id) continue;
        wchar_t t[64];
        TBBUTTONINFOW bi;
        memset(&bi, 0, sizeof bi);
        bi.cbSize = sizeof bi;
        bi.dwMask = TBIF_TEXT;
        bi.pszText = t;
        bi.cchText = 64;
        t[0] = 0;
        SendMessageW(g_tb, TB_GETBUTTONINFOW, (WPARAM)ui_tb_buttons[i].id, (LPARAM)&bi);
        SIZE sz = { 0, 0 };
        GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz);
        int cx = sz.cx + ui_px(g_main, 20), min = ui_px(g_main, 24 + 20);
        memset(&bi, 0, sizeof bi);
        bi.cbSize = sizeof bi;
        bi.dwMask = TBIF_SIZE;
        bi.cx = (WORD)(cx > min ? cx : min);
        SendMessageW(g_tb, TB_SETBUTTONINFOW, (WPARAM)ui_tb_buttons[i].id, (LPARAM)&bi);
    }
    SelectObject(dc, o);
    ReleaseDC(g_tb, dc);
    SendMessageW(g_tb, TB_AUTOSIZE, 0, 0);
}
static void ui_tb_create(void)
{
    g_tb = CreateWindowExW(0, TOOLBARCLASSNAMEW, NULL, WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | TBSTYLE_WRAPABLE | TBSTYLE_TOOLTIPS | CCS_NODIVIDER |
                           CCS_NOPARENTALIGN | CCS_NORESIZE, 0, 0, 100, 40, g_main, (HMENU)(INT_PTR)IDC_TOOLBAR, g_inst, NULL);
    SendMessageW(g_tb, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    SendMessageW(g_tb, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_DOUBLEBUFFER);
    ui_tb_images();
    TBBUTTON b[UI_TB_N];
    memset(b, 0, sizeof b);
    for (int i = 0; i < UI_TB_N; i++) {
        if (!ui_tb_buttons[i].id) { b[i].fsStyle = BTNS_SEP; continue; }
        b[i].iBitmap = ui_tb_buttons[i].icon;
        b[i].idCommand = ui_tb_buttons[i].id;
        b[i].fsState = TBSTATE_ENABLED;
        b[i].fsStyle = BTNS_BUTTON;
        b[i].iString = (INT_PTR)ui_tb_buttons[i].text;
    }
    SendMessageW(g_tb, TB_ADDBUTTONSW, UI_TB_N, (LPARAM)b);
    ui_tb_widths();
}
static int ui_tb_height(void)
{
    SIZE sz = { 0, 0 };
    SendMessageW(g_tb, TB_GETMAXSIZE, 0, (LPARAM)&sz);
    return sz.cy > 0 ? sz.cy : ui_px(g_main, 52);
}
static void ui_tb_enable(int id, int on) { SendMessageW(g_tb, TB_ENABLEBUTTON, (WPARAM)id, MAKELPARAM(on ? TRUE : FALSE, 0)); }
static void ui_tb_text(int id, const wchar_t *t)
{
    TBBUTTONINFOW bi;
    wchar_t cur[64] = L"";
    memset(&bi, 0, sizeof bi);
    bi.cbSize = sizeof bi;
    bi.dwMask = TBIF_TEXT;
    bi.pszText = cur;
    bi.cchText = 64;
    SendMessageW(g_tb, TB_GETBUTTONINFOW, (WPARAM)id, (LPARAM)&bi);
    if (!wcscmp(cur, t)) return;   /* update_buttons() runs often: no redraw for nothing */
    memset(&bi, 0, sizeof bi);
    bi.cbSize = sizeof bi;
    bi.dwMask = TBIF_TEXT;
    bi.pszText = (wchar_t *)t;
    SendMessageW(g_tb, TB_SETBUTTONINFOW, (WPARAM)id, (LPARAM)&bi);
    ui_tb_widths();
}
static void ui_tb_image(int id, int icon)
{
    TBBUTTONINFOW bi;
    memset(&bi, 0, sizeof bi);
    bi.cbSize = sizeof bi;
    bi.dwMask = TBIF_IMAGE;
    SendMessageW(g_tb, TB_GETBUTTONINFOW, (WPARAM)id, (LPARAM)&bi);
    if (bi.iImage == icon) return;
    bi.iImage = icon;
    SendMessageW(g_tb, TB_SETBUTTONINFOW, (WPARAM)id, (LPARAM)&bi);
}
/* tooltips: the toolbar asks */
static int ui_tb_tooltip(NMHDR *h)
{
    if (h->code != TTN_GETDISPINFOW) return 0;
    NMTTDISPINFOW *t = (NMTTDISPINFOW *)h;
    for (int i = 0; i < UI_TB_N; i++)
        if (ui_tb_buttons[i].id && (UINT_PTR)ui_tb_buttons[i].id == h->idFrom) { t->lpszText = (wchar_t *)ui_tb_buttons[i].tip; return 1; }
    return 0;
}

/* ------------------------------------------------------------ the VM list's icons */
static int ui_os_icon(const VmItem *it)
{
    if (!it->ok) return IC_OS_ERROR;
    const char *ic = it->vm.icon[0] ? it->vm.icon : it->vm.os;
    if (!strncmp(ic, "windows", 7)) return IC_OS_WIN;
    if (!strcmp(ic, "linux-secure")) return IC_OS_SECURE;
    if (!strncmp(ic, "linux", 5)) return IC_OS_LINUX;
    return IC_OS_OTHER;
}
static void ui_list_images(void)
{
    int px = ui_px(g_main, 28);
    HIMAGELIST il = ImageList_Create(px, px, ILC_COLOR32, IC_DOT_ERR - IC_OS_WIN + 1, 2);
    for (int i = IC_OS_WIN; i <= IC_DOT_ERR; i++) {
        HBITMAP b = ui_icon_bitmap(i, px, 0);
        if (i >= IC_DOT_RUN) {   /* the dots smaller, in the middle of their cell */
            HBITMAP s = ui_icon_bitmap(i, px / 2, 0);
            BITMAP bs, bb;
            GetObject(s, sizeof bs, &bs);
            GetObject(b, sizeof bb, &bb);
            memset(bb.bmBits, 0, (size_t)px * px * 4);
            for (int y = 0; y < px / 2; y++)
                memcpy((uint8_t *)bb.bmBits + ((size_t)(y + px / 4) * px + px / 4) * 4, (uint8_t *)bs.bmBits + (size_t)y * (px / 2) * 4, (size_t)(px / 2) * 4);
            DeleteObject(s);
        }
        ImageList_Add(il, b, NULL);
        DeleteObject(b);
    }
    ListView_SetImageList(g_list, il, LVSIL_SMALL);
    if (g_list_il) ImageList_Destroy(g_list_il);
    g_list_il = il;
}
#define UI_LIST_IMG(ic) ((ic) - IC_OS_WIN)

/* ------------------------------------------------------------ details pane */
static HFONT g_df_title, g_df_head, g_df_body, g_df_small;
static void ui_details_fonts(void)
{
    if (g_df_title) { DeleteObject(g_df_title); DeleteObject(g_df_head); DeleteObject(g_df_body); DeleteObject(g_df_small); }
    g_df_title = ui_font(g_main, 15, FW_SEMIBOLD, 0);
    g_df_head = ui_font(g_main, 9, FW_BOLD, 0);
    g_df_body = ui_font(g_main, 9, FW_NORMAL, 0);
    g_df_small = ui_font(g_main, 8, FW_NORMAL, 1);
}
static const char *ui_base(const char *p)
{
    const char *a = strrchr(p, '\\'), *b = strrchr(p, '/');
    if (b > a) a = b;
    return a ? a + 1 : p;
}
/* one "label  value" row; y advances */
static void ui_row(HDC dc, RECT *r, int *y, int lw, const char *label, const char *value)
{
    wchar_t l[128], v[MGR_PATH];
    u2w(label, l, 128);
    u2w(value, v, MGR_PATH);
    int lh = ui_px(g_details, 19);
    RECT a = { r->left, *y, r->left + lw, *y + lh }, b = { r->left + lw, *y, r->right, *y + lh };
    SelectObject(dc, g_df_body);
    SetTextColor(dc, RGB(0x5F, 0x6B, 0x7A));
    DrawTextW(dc, l, -1, &a, DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX | DT_VCENTER);
    SetTextColor(dc, RGB(0x1E, 0x24, 0x2C));
    DrawTextW(dc, v, -1, &b, DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_NOPREFIX | DT_VCENTER);
    *y += lh;
}
static void ui_head(HDC dc, RECT *r, int *y, const wchar_t *t)
{
    *y += ui_px(g_details, 8);
    RECT a = { r->left, *y, r->right, *y + ui_px(g_details, 20) };
    SelectObject(dc, g_df_head);
    SetTextColor(dc, UI_BLUE);
    DrawTextW(dc, t, -1, &a, DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    HPEN p = CreatePen(PS_SOLID, 1, RGB(0xE1, 0xE6, 0xEE)), o = (HPEN)SelectObject(dc, p);
    MoveToEx(dc, r->left, a.bottom, NULL); LineTo(dc, r->right, a.bottom);
    SelectObject(dc, o); DeleteObject(p);
    *y = a.bottom + ui_px(g_details, 3);
}
/* the details pane's "Command line" (manager_cmdline_win.h): the link's
 * place, for a click; empty when there is none */
static RECT g_ui_cl_link;
static int cl_text_for(const VmItem *it, int shell, int expanded, char *out, size_t outn, unsigned *fl, char *err, size_t errn);
static void ui_details_cmdline(HDC dc, const RECT *r, int *y, const VmItem *it)
{
    static char line[8192];
    char err[300];
    unsigned fl;
    if (*y >= r->bottom - ui_px(g_details, 90)) return;
    ui_head(dc, (RECT *)r, y, L"Command line");
    if (!cl_text_for(it, 0, 0, line, sizeof line, &fl, err, sizeof err)) snprintf(line, sizeof line, "%s", err);
    wchar_t *w = (wchar_t *)malloc(sizeof line * sizeof(wchar_t));
    if (!w) return;
    u2w(line, w, (int)sizeof line);
    RECT e = { r->left, *y, r->right, *y + ui_px(g_details, 42) };
    SelectObject(dc, g_df_small);
    SetTextColor(dc, RGB(0x1E, 0x24, 0x2C));
    DrawTextW(dc, w, -1, &e, DT_WORDBREAK | DT_EDITCONTROL | DT_END_ELLIPSIS | DT_NOPREFIX);
    free(w);
    *y = e.bottom + ui_px(g_details, 2);
    RECT k = { r->left, *y, r->right, *y + ui_px(g_details, 18) };
    SelectObject(dc, g_df_body);
    SetTextColor(dc, UI_BLUE);
    DrawTextW(dc, L"Show and copy...", -1, &k, DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER | DT_CALCRECT);
    DrawTextW(dc, L"Show and copy...", -1, &k, DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER);
    g_ui_cl_link = k;
    *y = k.bottom + ui_px(g_details, 2);
}
static void ui_details_paint(HDC dc, RECT rc)
{
    SetRectEmpty(&g_ui_cl_link);
    FillRect(dc, &rc, GetSysColorBrush(COLOR_WINDOW));
    SetBkMode(dc, TRANSPARENT);
    int i = selected();
    int m = ui_px(g_details, 14);
    RECT r = { rc.left + m, rc.top + m, rc.right - m, rc.bottom - m };
    if (i < 0) {
        SelectObject(dc, g_df_body);
        SetTextColor(dc, RGB(0x5F, 0x6B, 0x7A));
        DrawTextW(dc, g_nvms ? L"Select a VM to see its settings." : L"No VMs yet: New creates one, Import brings one over from VirtualBox or a vslop command line.", -1, &r, DT_WORDBREAK | DT_NOPREFIX);
        return;
    }
    VmItem *it = &g_vms[i];
    const MgrVm *vm = &it->vm;
    int big = ui_px(g_details, 48);
    HBITMAP ib = ui_icon_bitmap(ui_os_icon(it), big, 0);
    if (ib) {
        HDC mdc = CreateCompatibleDC(dc);
        HGDIOBJ o = SelectObject(mdc, ib);
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        GdiAlphaBlend(dc, r.left, r.top, big, big, mdc, 0, 0, big, big, bf);
        SelectObject(mdc, o); DeleteDC(mdc); DeleteObject(ib);
    }
    wchar_t w[MGR_PATH];
    char line[MGR_PATH + 64];
    RECT t = { r.left + big + ui_px(g_details, 12), r.top - ui_px(g_details, 2), r.right, r.top + ui_px(g_details, 30) };
    u2w(vm->name[0] ? vm->name : it->dir8, w, MGR_PATH);
    SelectObject(dc, g_df_title);
    SetTextColor(dc, RGB(0x1E, 0x24, 0x2C));
    DrawTextW(dc, w, -1, &t, DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    int run = run_find(it->dir), sv = run < 0 ? svc_query(it) : -1;
    const wchar_t *st = !it->ok ? L"error in vm.cfg" : run >= 0 ? (g_run[run].stopping ? L"stopping" : g_run[run].recording ? L"running, recording" : L"running") : sv >= 0 ? svc_state_text(sv) : L"stopped";
    wchar_t sub[160], osn[64];
    u2w(vm->os[0] ? mgr_os_names[mgr_os_index(vm->os)] : "", osn, 64);
    _snwprintf(sub, 160, L"%ls%ls%ls", osn, osn[0] ? L"  \x2022  " : L"", st);
    sub[159] = 0;
    RECT t2 = { t.left, t.bottom, r.right, t.bottom + ui_px(g_details, 20) };
    SelectObject(dc, g_df_body);
    SetTextColor(dc, run >= 0 ? UI_GREEN : !it->ok ? UI_RED : RGB(0x5F, 0x6B, 0x7A));
    DrawTextW(dc, sub, -1, &t2, DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    int y = r.top + big + ui_px(g_details, 4);
    if (!it->ok) {
        RECT e = { r.left, y, r.right, r.bottom };
        u2w(it->err, w, MGR_PATH);
        SetTextColor(dc, UI_RED);
        DrawTextW(dc, w, -1, &e, DT_WORDBREAK | DT_NOPREFIX);
        return;
    }
    if (vm->desc[0]) {
        RECT e = { r.left, y + ui_px(g_details, 4), r.right, y + ui_px(g_details, 40) };
        u2w(vm->desc, w, MGR_PATH);
        SelectObject(dc, g_df_small);
        SetTextColor(dc, RGB(0x5F, 0x6B, 0x7A));
        DrawTextW(dc, w, -1, &e, DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX | DT_EDITCONTROL);
        y = e.bottom;
    }
    int lw = ui_px(g_details, 96);
    if (!mgr_labels_empty(&vm->lbl)) {   /* labels.cfg: names checked when read (mgr_label_clean) */
        char tg[MGR_TAGS * (MGR_TAG_MAX + 2) + 1];
        mgr_tags_text(&vm->lbl, tg, sizeof tg);
        y += ui_px(g_details, 6);
        if (vm->lbl.group[0]) ui_row(dc, &r, &y, lw, "Group", vm->lbl.group);
        if (vm->lbl.ntag) ui_row(dc, &r, &y, lw, "Tags", tg);
    }
    if (vm->lbl.ro && vm->lbl.why[0]) { y += ui_px(g_details, 6); ui_row(dc, &r, &y, lw, MGR_LABELS_FILE, vm->lbl.why); }
    ui_details_cmdline(dc, &r, &y, it);   /* near the top: the pane does not scroll */
    ui_head(dc, &r, &y, L"System");
    snprintf(line, sizeof line, "%u MB", vm->ram_mb ? vm->ram_mb : 512);
    ui_row(dc, &r, &y, lw, "Memory", line);
    snprintf(line, sizeof line, "%d", vm->cpus ? vm->cpus : 1);
    ui_row(dc, &r, &y, lw, "CPUs", line);
    ui_row(dc, &r, &y, lw, "Firmware", vm->bios[0] ? "UEFI" : "Built-in BIOS");
    if (vm->bios[0]) {   /* 0.6.5: a UEFI VM without a store forgets its boot entries at every start */
        const char *bv = mgr_other_get(vm, "bios-vars");
        ui_row(dc, &r, &y, lw, "UEFI variables", bv && *bv ? ui_base(bv) : MGR_VARS_OFF_NOTE);
    }
    { char tb[MGR_PATH]; const char *tf = mgr_tpm_file(vm, tb, sizeof tb); ui_row(dc, &r, &y, lw, "TPM 2.0", tf ? ui_base(tf) : "none"); }
    if (run >= 0 && g_run[run].clock[0]) ui_row(dc, &r, &y, lw, "Guest clock", g_run[run].clock);   /* mgr_agent_clock() */
    if (run >= 0 && g_run[run].agent[0]) ui_row(dc, &r, &y, lw, "Guest tools", g_run[run].agent);   /* mgr_agent_state() */
    if (y < r.bottom) {
        ui_head(dc, &r, &y, L"Storage");
        const char *hb = mgr_other_get(vm, "hd-bus");
        if (vm->hda[0]) { snprintf(line, sizeof line, "%s%s%s%s", ui_base(vm->hda), hb ? "  (" : "", hb ? hb : "", hb ? ")" : ""); ui_row(dc, &r, &y, lw, "Boot disk", line); }
        if (vm->cdrom[0]) ui_row(dc, &r, &y, lw, "CD/DVD", ui_base(vm->cdrom));
        for (int k = 0; k < vm->ndisk && y < r.bottom; k++) {
            const MgrDisk *d = &vm->disk[k];
            snprintf(line, sizeof line, "%s  (%s%s%s)", ui_base(d->file), d->bus[0] ? d->bus : "default", d->ro ? ", read-only" : "", "");
            ui_row(dc, &r, &y, lw, d->cdrom ? "CD/DVD" : "Disk", line);
        }
        if (!vm->hda[0] && !vm->cdrom[0] && !vm->ndisk) ui_row(dc, &r, &y, lw, "", "no disks");
    }
    if (y < r.bottom) {
        ui_head(dc, &r, &y, L"Network");
        if (!vm->net[0]) ui_row(dc, &r, &y, lw, "", "no network card");
        for (int k = 0; k <= vm->nnic && vm->net[0] && y < r.bottom; k++) {
            const char *n = k ? vm->nic[k - 1] : vm->net;
            char lab[32];
            snprintf(lab, sizeof lab, "Card %d", k + 1);
            int md = mgr_net_mode(n);
            char iname[64];
            if (mgr_net_internal(n, iname, sizeof iname))
                snprintf(line, sizeof line, "%s, internal network %s%s", strstr(n, "model=e1000e") ? "Intel e1000e" : "virtio-net", iname,
                         mgr_net_has_prefix(n, "capture=") ? ", captured" : "");
            else if (mgr_net_bridge(n, iname, sizeof iname))
                snprintf(line, sizeof line, "%s, bridged to %s%s%s", strstr(n, "model=e1000e") ? "Intel e1000e" : "virtio-net", iname,
                         mgr_net_has_prefix(n, "rate") ? ", speed limit" : "", mgr_net_has_prefix(n, "capture=") ? ", captured" : "");
            else snprintf(line, sizeof line, "%s, NAT%s%s%s%s", strstr(n, "model=e1000e") ? "Intel e1000e" : "virtio-net",
                     md == 3 ? ", isolated" : md == 2 ? ", this PC only" : mgr_net_has(n, "host") ? ", reaches this PC" : "",
                     md == 1 ? ", internet only" : "", mgr_net_has_prefix(n, "capture=") ? ", captured" : "",
                     mgr_net_has_prefix(n, "dns-hosts=") || mgr_net_has_prefix(n, "dns=") ? ", DNS rules" : mgr_net_has_prefix(n, "dns-log") ? ", DNS logged" : "");
            ui_row(dc, &r, &y, lw, lab, line);
        }
        if (run >= 0 && vm->net[0] && y < r.bottom)   /* mgr_agent_ips(): only address characters */
            ui_row(dc, &r, &y, lw, "Guest IP", g_run[run].ip[0] ? g_run[run].ip : "unknown (needs the guest agent)");
    }
    if (y < r.bottom && vm->nshare) {
        ui_head(dc, &r, &y, L"Shared folders");
        for (int k = 0; k < vm->nshare && y < r.bottom; k++) {
            MgrShare sh;
            if (!mgr_share_parse(vm->share[k], &sh)) continue;
            snprintf(line, sizeof line, "%s%s", sh.dir, sh.ro ? "  (read-only)" : "");
            ui_row(dc, &r, &y, lw, sh.tag, line);
        }
    }
    if (y < r.bottom) {
        ui_head(dc, &r, &y, L"Display and remote access");
        const char *vga = mgr_other_get(vm, "vga"), *disp = mgr_other_get(vm, "display");
        snprintf(line, sizeof line, "%s%s", vga && !strcmp(vga, "std") ? "Standard VGA" : "virtio-gpu", disp && !strcmp(disp, "none") ? ", no window" : "");
        ui_row(dc, &r, &y, lw, "Display", line);
        MgrVnc x;
        if (vm->vnc[0] && mgr_vnc_parse(vm->vnc, &x)) {
            snprintf(line, sizeof line, "%s:%d%s", x.addr[0] ? x.addr : "127.0.0.1", x.port, x.password[0] ? ", password" : "");
            ui_row(dc, &r, &y, lw, "VNC", line);
        } else ui_row(dc, &r, &y, lw, "VNC", "off");
        if (vm->control_port) { snprintf(line, sizeof line, "127.0.0.1:%d", vm->control_port); ui_row(dc, &r, &y, lw, "Control port", line); }
    }
    if (y < r.bottom) {
        ui_head(dc, &r, &y, L"Folder");
        ui_row(dc, &r, &y, 0, "", it->dir8);
    }
}
static LRESULT CALLBACK ui_details_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mdc = CreateCompatibleDC(dc);
        HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ o = SelectObject(mdc, bm);
        ui_details_paint(mdc, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mdc, 0, 0, SRCCOPY);
        SelectObject(mdc, o); DeleteObject(bm); DeleteDC(mdc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_PRINTCLIENT: {   /* save_bmp() (selftest pictures) */
        RECT rc;
        GetClientRect(h, &rc);
        ui_details_paint((HDC)w, rc);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR: {   /* the hand over the "Command line" link */
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(h, &p);
        if (LOWORD(l) == HTCLIENT && PtInRect(&g_ui_cl_link, p)) { SetCursor(LoadCursor(NULL, IDC_HAND)); return TRUE; }
        break;
    }
    case WM_LBUTTONUP: {
        POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
        if (PtInRect(&g_ui_cl_link, p)) PostMessageW(g_main, WM_COMMAND, IDM_VM_CMDLINE, 0);
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
}
static void ui_details_create(void)
{
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = ui_details_proc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"VslopDetails";
    RegisterClassW(&wc);
    g_details = CreateWindowExW(0, L"VslopDetails", NULL, WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, g_main, (HMENU)(INT_PTR)IDC_DETAILS, g_inst, NULL);
    ui_details_fonts();
}
static void ui_details_update(void) { if (g_details) InvalidateRect(g_details, NULL, FALSE); }

/* ------------------------------------------------------------ settings pages */
enum { PG_GENERAL, PG_SYSTEM, PG_DISPLAY, PG_STORAGE, PG_NETWORK, PG_SHARE, PG_SOUND, PG_SECURITY, PG_REMOTE, PG_USB, PG_ENGINE, PG_N };
static const wchar_t *const ui_page_names[PG_N] = { L"General", L"System", L"Display", L"Storage", L"Network", L"Shared folders",
                                                    L"Sound", L"Security", L"Remote display", L"USB devices", L"Engine" };
static const int ui_page_icons[PG_N] = { IC_CAT_GENERAL, IC_CAT_SYSTEM, IC_CAT_DISPLAY, IC_CAT_STORAGE, IC_CAT_NETWORK, IC_CAT_SHARE,
                                         IC_CAT_SOUND, IC_CAT_SECURITY, IC_CAT_REMOTE, IC_CAT_USB, IC_CAT_SYSTEM };
static const struct { int id, page; } ui_page_of[] = {
    { IDC_GEN_NAME, PG_GENERAL }, { IDC_GEN_OS, PG_GENERAL }, { IDC_GEN_NOTE, PG_GENERAL }, { IDC_GEN_GROUP, PG_GENERAL }, { IDC_GEN_TAGS, PG_GENERAL }, { IDC_CLOSE, PG_GENERAL },
    { IDC_ONCRASH, PG_GENERAL }, { IDC_HEADLESS, PG_GENERAL }, { IDC_MENU_ALWAYS, PG_GENERAL }, { IDC_HOSTKEY, PG_GENERAL }, { IDC_DBG_STAT, PG_GENERAL }, { IDC_DBG_NET, PG_GENERAL },
    { IDC_DBG_KEYS, PG_GENERAL }, { IDC_DBG_INTR, PG_GENERAL }, { IDC_DBG_AHCI, PG_GENERAL }, { IDC_DBG_XHCI, PG_GENERAL },
    { IDC_DBG_EXITS, PG_GENERAL }, { IDC_DBG_VPCOUNT, PG_GENERAL }, { IDC_DBG_GPUFLUSH, PG_GENERAL }, { IDC_DBG_BOOT, PG_GENERAL },
    { IDC_EXTRA, PG_GENERAL },
    { IDC_RAM, PG_SYSTEM }, { IDC_MEM_MAX, PG_SYSTEM }, { IDC_MEM_NOW, PG_SYSTEM }, { IDC_CPUS, PG_SYSTEM }, { IDC_FIRMWARE, PG_SYSTEM }, { IDC_OVMF, PG_SYSTEM }, { IDC_OVMF_BROWSE, PG_SYSTEM },
    { IDC_BOOT, PG_SYSTEM }, { IDC_KBD, PG_SYSTEM }, { IDC_UUID, PG_SYSTEM }, { IDC_UUID_NEW, PG_SYSTEM }, { IDC_NESTED, PG_SYSTEM }, { IDC_MEMPAGES, PG_SYSTEM }, { IDC_MEMPAGES_HELP, PG_SYSTEM }, { IDC_RTC_LOCAL, PG_SYSTEM }, { IDC_HYPERV, PG_SYSTEM }, { IDC_X2APIC, PG_SYSTEM }, { IDC_PRIORITY, PG_SYSTEM }, { IDC_CPULIMIT, PG_SYSTEM },
    { IDC_VGA, PG_DISPLAY }, { IDC_GPU3D, PG_DISPLAY }, { IDC_MONITORS, PG_DISPLAY }, { IDC_USB, PG_DISPLAY }, { IDC_VINPUT, PG_DISPLAY },
    { IDC_DISKS, PG_STORAGE }, { IDC_DISK_ADD, PG_STORAGE }, { IDC_DISK_CREATE, PG_STORAGE }, { IDC_CD_ADD, PG_STORAGE },
    { IDC_DISK_EDIT, PG_STORAGE }, { IDC_DISK_SIZE, PG_STORAGE }, { IDC_DISK_REMOVE, PG_STORAGE }, { IDC_HDBUS, PG_STORAGE }, { IDC_TOOLS, PG_STORAGE },
    { IDC_TOOLSFILE, PG_STORAGE }, { IDC_TOOLS_BROWSE, PG_STORAGE },
    { IDC_NICS, PG_NETWORK }, { IDC_NIC_ADD, PG_NETWORK }, { IDC_NIC_EDIT, PG_NETWORK }, { IDC_NIC_REMOVE, PG_NETWORK },
    { IDC_SHARELIST, PG_SHARE }, { IDC_SHARE_ADD, PG_SHARE }, { IDC_SHARE_EDIT, PG_SHARE }, { IDC_SHARE_REMOVE, PG_SHARE },
    { IDC_AGENTFILES, PG_SHARE }, { IDC_AGENTDIR, PG_SHARE }, { IDC_AGENTDIR_BROWSE, PG_SHARE },
    { IDC_AUDIO, PG_SOUND }, { IDC_MIC, PG_SOUND }, { 3601, PG_SOUND },
    { IDC_TPM, PG_SECURITY }, { IDC_TPMFILE, PG_SECURITY }, { IDC_TPMPROTECT, PG_SECURITY }, { IDC_KEEPVARS, PG_SECURITY }, { IDC_BIOSVARS, PG_SECURITY }, { IDC_BIOSVARS_BROWSE, PG_SECURITY },
    { IDC_VNC, PG_REMOTE }, { IDC_VNC_PORT, PG_REMOTE }, { IDC_VNC_ALL, PG_REMOTE }, { IDC_VNC_PW, PG_REMOTE },
    { IDC_VNC_PW_BROWSE, PG_REMOTE }, { IDC_CONTROL, PG_REMOTE }, { IDC_CTL_PORT, PG_REMOTE }, { IDC_CTL_TOKEN, PG_REMOTE },
    { IDC_CTL_NEW, PG_REMOTE },
    { IDC_USBLIST, PG_USB }, { IDC_USB_REMOVE, PG_USB }, { IDC_USB_ATTACH, PG_USB }, { IDC_USB_DETACH, PG_USB }, { IDC_USBHOST, PG_USB },
    { IDC_USB_ADD, PG_USB }, { IDC_USB_BIND, PG_USB }, { IDC_USB_REFRESH, PG_USB }, { IDC_USB_INFO, PG_USB },
    { IDC_USB_INSTALL, PG_USB }, { IDC_USB_MANUAL, PG_USB },
    { IDC_TPM_WHY, PG_SECURITY },
    { IDC_ENGINE, PG_ENGINE }, { IDC_GPU, PG_ENGINE }, { IDC_GPU_SHIELD, PG_ENGINE }, { IDC_GPU_NOTE, PG_ENGINE }, { IDC_HCS_SB, PG_ENGINE },
    { IDC_HCS_SB_WHY, PG_ENGINE }, { IDC_ENGINE_LIMITS, PG_ENGINE }, { IDC_HCS_CERT_CHECK, PG_ENGINE }, { IDC_HCS_CERT_CREATE, PG_ENGINE },
};
/* the page a control is on; -1: on every page */
static int ui_page_for(int id)
{
    if (id >= IDC_PAGE_LABEL && id < IDC_PAGE_LABEL + 100 * PG_N) return (id - IDC_PAGE_LABEL) / 100;
    for (size_t i = 0; i < sizeof ui_page_of / sizeof ui_page_of[0]; i++) if (ui_page_of[i].id == id) return ui_page_of[i].page;
    return -1;
}
typedef struct { HWND d; int page; } UiPageCtx;
static BOOL CALLBACK ui_page_enum(HWND c, LPARAM l)
{
    UiPageCtx *x = (UiPageCtx *)l;
    if (GetParent(c) != x->d) return TRUE;
    int p = ui_page_for(GetDlgCtrlID(c));
    if (p >= 0) ShowWindow(c, p == x->page ? SW_SHOWNA : SW_HIDE);
    return TRUE;
}
static void ui_set_page(HWND d, int page)
{
    UiPageCtx x = { d, page };
    EnumChildWindows(d, ui_page_enum, (LPARAM)&x);
    if (page >= 0 && page < PG_N) SetDlgItemTextW(d, IDC_PAGE_TITLE, ui_page_names[page]);
    if ((int)SendDlgItemMessageW(d, IDC_PAGES, LB_GETCURSEL, 0, 0) != page) SendDlgItemMessageW(d, IDC_PAGES, LB_SETCURSEL, (WPARAM)page, 0);
}
static HFONT g_pg_title_font;
static HIMAGELIST g_pg_il;
static void ui_pages_init(HWND d)
{
    HWND lb = GetDlgItem(d, IDC_PAGES);
    for (int i = 0; i < PG_N; i++) SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)ui_page_names[i]);
    if (g_pg_title_font) DeleteObject(g_pg_title_font);
    g_pg_title_font = ui_font(d, 13, FW_SEMIBOLD, 0);
    SendDlgItemMessageW(d, IDC_PAGE_TITLE, WM_SETFONT, (WPARAM)g_pg_title_font, TRUE);
    if (g_pg_il) ImageList_Destroy(g_pg_il);
    g_pg_il = ImageList_Create(ui_px(d, 20), ui_px(d, 20), ILC_COLOR32, PG_N, 0);
    for (int i = 0; i < PG_N; i++) { HBITMAP b = ui_icon_bitmap(ui_page_icons[i], ui_px(d, 20), 0); ImageList_Add(g_pg_il, b, NULL); DeleteObject(b); }
    ui_set_page(d, PG_GENERAL);
}
static void ui_pages_measure(HWND d, MEASUREITEMSTRUCT *mi) { mi->itemHeight = (UINT)ui_px(d, 30); }
static void ui_pages_draw(DRAWITEMSTRUCT *di)
{
    if (di->itemID == (UINT)-1) return;
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    int sel = (di->itemState & ODS_SELECTED) != 0;
    FillRect(dc, &r, GetSysColorBrush(COLOR_WINDOW));
    HWND h = di->hwndItem;
    if (sel) {
        HBRUSH b = CreateSolidBrush(RGB(0xE3, 0xEC, 0xFB));
        HPEN p = CreatePen(PS_SOLID, 1, RGB(0xE3, 0xEC, 0xFB));
        HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
        int in = ui_px(h, 3);
        RoundRect(dc, r.left + in, r.top + in / 2, r.right - in, r.bottom - in / 2, ui_px(h, 8), ui_px(h, 8));
        SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(b); DeleteObject(p);
        RECT bar = { r.left + in, r.top + ui_px(h, 8), r.left + in + ui_px(h, 3), r.bottom - ui_px(h, 8) };
        HBRUSH ab = CreateSolidBrush(UI_BLUE);
        FillRect(dc, &bar, ab);
        DeleteObject(ab);
    }
    int ic = ui_px(h, 20);
    if (g_pg_il) ImageList_Draw(g_pg_il, (int)di->itemID, dc, r.left + ui_px(h, 12), r.top + (r.bottom - r.top - ic) / 2, ILD_TRANSPARENT);
    RECT t = { r.left + ui_px(h, 12) + ic + ui_px(h, 8), r.top, r.right - ui_px(h, 4), r.bottom };
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0x1E, 0x24, 0x2C));
    if ((int)di->itemID >= 0 && (int)di->itemID < PG_N) DrawTextW(dc, ui_page_names[di->itemID], -1, &t, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    if (di->itemState & ODS_FOCUS) DrawFocusRect(dc, &r);
}

/* list-view columns from dialog units */
static void ui_lv_columns(HWND d, int id, const wchar_t *const *names, const int *du, int n)
{
    HWND lv = GetDlgItem(d, id);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    ui_explorer_theme(lv);
    for (int i = 0; i < n; i++) {
        RECT r = { 0, 0, du[i], 0 };
        MapDialogRect(d, &r);
        LVCOLUMNW c;
        memset(&c, 0, sizeof c);
        c.mask = LVCF_TEXT | LVCF_WIDTH;
        c.cx = r.right;
        c.pszText = (wchar_t *)names[i];
        ListView_InsertColumn(lv, i, &c);
    }
}
static void ui_lv_row(HWND lv, int row, const char *const *cells, int n)
{
    wchar_t w[MGR_PATH];
    LVITEMW it;
    memset(&it, 0, sizeof it);
    it.mask = LVIF_TEXT;
    it.iItem = row;
    u2w(cells[0], w, MGR_PATH);
    it.pszText = w;
    ListView_InsertItem(lv, &it);
    for (int i = 1; i < n; i++) { u2w(cells[i], w, MGR_PATH); ListView_SetItemText(lv, row, i, w); }
}
static int ui_lv_sel(HWND d, int id)
{
    return ListView_GetNextItem(GetDlgItem(d, id), -1, LVNI_SELECTED);
}

/* ---- the Storage page's list: the boot disk (-hda), the CD (-cdrom), the "disk" lines */
enum { DR_HDA, DR_CD, DR_EXTRA };
typedef struct { int role; MgrDisk d; } UiDrive;
static UiDrive g_drv[2 + MGR_DISKS];
static int g_ndrv;
static const char *ui_bus_name(const char *bus, int role, HWND d)
{
    if (role == DR_HDA) {
        int k = (int)SendDlgItemMessageW(d, IDC_HDBUS, CB_GETCURSEL, 0, 0);
        return k == 1 ? "IDE" : k == 2 ? "SATA (AHCI)" : k == 3 ? "virtio-blk" : k == 4 ? "NVMe" : "default";
    }
    if (role == DR_CD) return "default";
    return !strcmp(bus, "ide") ? "IDE" : !strcmp(bus, "ahci") ? "SATA (AHCI)" : !strcmp(bus, "virtio") ? "virtio-blk" : "as the boot disk";
}
static void ui_disk_size_state(HWND d, int s);   /* manager_disk_win.h */
static void ui_drives_show(HWND d)
{
    HWND lv = GetDlgItem(d, IDC_DISKS);
    int keep = ui_lv_sel(d, IDC_DISKS);
    ListView_DeleteAllItems(lv);
    int nd = 0;
    for (int i = 0; i < g_ndrv; i++) {
        UiDrive *x = &g_drv[i];
        char what[32];
        if (x->role == DR_HDA) snprintf(what, sizeof what, "Boot disk");
        else if (x->role == DR_CD) snprintf(what, sizeof what, "CD/DVD");
        else snprintf(what, sizeof what, x->d.cdrom ? "CD/DVD %d" : "Disk %d", ++nd + 1);
        const char *cells[4] = { what, x->d.file, ui_bus_name(x->d.bus, x->role, d), x->d.ro || x->d.cdrom ? "read-only" : "read-write" };
        ui_lv_row(lv, i, cells, 4);
    }
    if (keep >= g_ndrv) keep = g_ndrv - 1;
    if (keep >= 0) ListView_SetItemState(lv, keep, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    int s = ui_lv_sel(d, IDC_DISKS);
    EnableWindow(GetDlgItem(d, IDC_DISK_EDIT), s >= 0);
    EnableWindow(GetDlgItem(d, IDC_DISK_REMOVE), s >= 0);
    ui_disk_size_state(d, s);
    int extra = 0;
    for (int i = 0; i < g_ndrv; i++) extra += g_drv[i].role == DR_EXTRA;
    int full = extra >= MGR_DISKS;
    EnableWindow(GetDlgItem(d, IDC_DISK_ADD), !full);
    EnableWindow(GetDlgItem(d, IDC_DISK_CREATE), !full);
    EnableWindow(GetDlgItem(d, IDC_CD_ADD), !full);
}
static void ui_drives_load(const MgrVm *vm)
{
    g_ndrv = 0;
    if (vm->hda[0]) { memset(&g_drv[g_ndrv], 0, sizeof g_drv[0]); g_drv[g_ndrv].role = DR_HDA; snprintf(g_drv[g_ndrv].d.file, MGR_PATH, "%s", vm->hda); g_ndrv++; }
    if (vm->cdrom[0]) { memset(&g_drv[g_ndrv], 0, sizeof g_drv[0]); g_drv[g_ndrv].role = DR_CD; snprintf(g_drv[g_ndrv].d.file, MGR_PATH, "%s", vm->cdrom); g_drv[g_ndrv].d.cdrom = 1; g_ndrv++; }
    for (int i = 0; i < vm->ndisk; i++) { g_drv[g_ndrv].role = DR_EXTRA; g_drv[g_ndrv].d = vm->disk[i]; g_ndrv++; }
}
/* the list back into v */
static void ui_drives_store(MgrVm *v)
{
    v->hda[0] = v->cdrom[0] = 0;
    v->ndisk = 0;
    for (int i = 0; i < g_ndrv; i++) {
        if (g_drv[i].role == DR_HDA) snprintf(v->hda, sizeof v->hda, "%s", g_drv[i].d.file);
        else if (g_drv[i].role == DR_CD) snprintf(v->cdrom, sizeof v->cdrom, "%s", g_drv[i].d.file);
        else if (v->ndisk < MGR_DISKS) v->disk[v->ndisk++] = g_drv[i].d;
    }
}

/* the disk dialog: mode 0 a disk file, 1 a CD image, 2 create a new disk */
typedef struct { int mode, role, hdbus; MgrDisk d; unsigned gb; HWND owner_dlg; const char *vmdir8; const char *create_help; } UiDiskEdit;
static const char *const ui_bus_values[4] = { "", "ide", "ahci", "virtio" };
static INT_PTR CALLBACK ui_disk_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static UiDiskEdit *e;
    switch (m) {
    case WM_INITDIALOG: {
        e = (UiDiskEdit *)l;
        SetWindowTextW(d, e->mode == 2 ? L"Create a disk" : e->mode == 1 ? L"CD/DVD image" : L"Disk");
        set_text8(d, IDC_DSK_FILE, e->d.file);
        HWND cb = GetDlgItem(d, IDC_DSK_BUS);
        static const wchar_t *const lab[4] = { L"Default (as the boot disk)", L"IDE", L"SATA (AHCI)", L"virtio-blk (fastest; Windows: viostor first)" };
        for (int i = 0; i < 5; i++) {
            if (e->mode == 1 && (i == 0 || i == 3)) continue;   /* a CD: IDE or SATA */
            if (i == 4) {   /* NVMe: the boot disk only (one namespace) */
                if (e->role == DR_HDA) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"NVMe (Windows 10/11 and Linux have the driver)");
                continue;
            }
            if (e->role == DR_HDA && i == 0) { SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"Default (SATA with UEFI, else IDE)"); continue; }
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)lab[i]);
        }
        int sel = 0;
        if (e->role == DR_HDA) sel = e->hdbus;
        else for (int i = 1; i < 4; i++) if (!strcmp(e->d.bus, ui_bus_values[i])) sel = e->mode == 1 ? i - 1 : i;
        SendMessageW(cb, CB_SETCURSEL, (WPARAM)sel, 0);
        EnableWindow(cb, e->role != DR_CD);
        CheckDlgButton(d, IDC_DSK_RO, e->d.ro || e->mode == 1 ? BST_CHECKED : BST_UNCHECKED);
        EnableWindow(GetDlgItem(d, IDC_DSK_RO), e->role == DR_EXTRA && e->mode == 0);
        ShowWindow(GetDlgItem(d, IDC_DSK_SIZE), e->mode == 2 ? SW_SHOW : SW_HIDE);
        ShowWindow(GetDlgItem(d, IDC_DSK_SIZE_L), e->mode == 2 ? SW_SHOW : SW_HIDE);
        SetDlgItemInt(d, IDC_DSK_SIZE, e->gb ? e->gb : 32, FALSE);
        set_text8(d, IDC_DSK_HELP, e->mode == 2 ? (e->create_help ? e->create_help : "A sparse raw image in the VM's folder: it grows as the guest writes.") :
                                   e->role == DR_HDA ? "The boot disk's controller is the Storage page's \"Boot disk controller\"." :
                                   e->role == DR_CD ? "The VM's first CD drive; the boot order decides whether it starts from it." : "");
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_DSK_BROWSE:
            if (e->mode == 1) browse_file(d, IDC_DSK_FILE, L"CD/DVD images (*.iso)\0*.iso\0All files\0*.*\0", 0);
            else browse_file(d, IDC_DSK_FILE, L"Disk images (*.img;*.vdi;*.vhd;*.vhdx;*.raw)\0*.img;*.vdi;*.vhd;*.vhdx;*.raw\0All files\0*.*\0", e->mode == 2);
            return TRUE;
        case IDOK: {
            MgrDisk n = e->d;
            get_text8(d, IDC_DSK_FILE, n.file, sizeof n.file);
            if (!n.file[0] || !mgr_value_ok(n.file)) { ask(d, MB_OK | MB_ICONWARNING, "Choose the file."); SetFocus(GetDlgItem(d, IDC_DSK_FILE)); return TRUE; }
            char line[MGR_DISK_LINE];
            MgrDisk probe = n;
            probe.bus[0] = 0;
            if (!mgr_disk_format(&probe, line, sizeof line)) { ask(d, MB_OK | MB_ICONWARNING, "This file name ends like a disk option (,ro ,bus= ,media=): rename the file."); return TRUE; }
            int sel = (int)SendDlgItemMessageW(d, IDC_DSK_BUS, CB_GETCURSEL, 0, 0);
            if (e->role == DR_HDA) e->hdbus = sel;
            else if (e->mode == 1) snprintf(n.bus, sizeof n.bus, "%s", sel == 0 ? "ide" : "ahci");
            else snprintf(n.bus, sizeof n.bus, "%s", sel > 0 && sel < 4 ? ui_bus_values[sel] : "");
            n.ro = e->role == DR_EXTRA && (e->mode == 1 || IsDlgButtonChecked(d, IDC_DSK_RO) == BST_CHECKED);
            if (e->mode == 2) {
                BOOL ok;
                e->gb = GetDlgItemInt(d, IDC_DSK_SIZE, &ok, FALSE);
                if (!ok || e->gb < 1 || e->gb > 65536) { ask(d, MB_OK | MB_ICONWARNING, "The size must be 1 to 65536 GB."); return TRUE; }
            }
            e->d = n;
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

/* ---- the Network page */
static char g_nic[MGR_NICS + 1][MGR_NET];
static int g_nnic;
static void ui_nics_show(HWND d)
{
    HWND lv = GetDlgItem(d, IDC_NICS);
    int keep = ui_lv_sel(d, IDC_NICS);
    ListView_DeleteAllItems(lv);
    for (int i = 0; i < g_nnic; i++) {
        char card[16], addr[24];
        snprintf(card, sizeof card, "%d", i + 1);
        snprintf(addr, sizeof addr, "10.0.%d.15", 2 + i);
        char iname[64], itext[96];
        int internal = mgr_net_internal(g_nic[i], iname, sizeof iname);
        if (internal) { snprintf(addr, sizeof addr, "static"); snprintf(itext, sizeof itext, "internal network %s", iname); }
        else if (mgr_net_bridge(g_nic[i], iname, sizeof iname)) {   /* the LAN's address; this PC as any machine on the LAN */
            internal = 2; snprintf(addr, sizeof addr, "LAN's DHCP"); snprintf(itext, sizeof itext, "bridged to %s", iname);
        }
        const char *cells[5] = { card, strstr(g_nic[i], "model=e1000e") ? "Intel e1000e" : "virtio-net", addr,
                                 internal == 2 ? "as on the LAN" : internal ? "cannot reach it" :
                                 mgr_net_mode(g_nic[i]) == 2 || (mgr_net_mode(g_nic[i]) != 3 && mgr_net_has(g_nic[i], "host")) ? "can reach it" : "cannot reach it",
                                 internal ? itext : mgr_net_mode_text(g_nic[i]) };
        ui_lv_row(lv, i, cells, 5);
    }
    if (keep >= g_nnic) keep = g_nnic - 1;
    if (keep >= 0) ListView_SetItemState(lv, keep, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    int s = ui_lv_sel(d, IDC_NICS);
    EnableWindow(GetDlgItem(d, IDC_NIC_EDIT), s >= 0);
    EnableWindow(GetDlgItem(d, IDC_NIC_REMOVE), s >= 0);
    EnableWindow(GetDlgItem(d, IDC_NIC_ADD), g_nnic < MGR_NICS + 1);
}
/* dir: the VM's folder, where a hosts file from elsewhere is copied (NULL: none) */
typedef struct { char net[MGR_NET]; int index; const wchar_t *dir; } UiNicEdit;
/* host only reaches this computer by definition, isolated never: the tick
 * box follows. Mode 4, an internal network (no NAT, no DNS): its name only. */
#define UI_NIC_INTERNAL 4
#define UI_NIC_BRIDGE 5   /* 0.6: a TAP adapter bridged with the LAN (no NAT, no DNS) */
static void ui_nic_mode_changed(HWND d)
{
    int mode = (int)SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_GETCURSEL, 0, 0);
    if (mode >= 2) CheckDlgButton(d, IDC_NIC_HOST, mode == 2 ? BST_CHECKED : BST_UNCHECKED);
    EnableWindow(GetDlgItem(d, IDC_NIC_HOST), mode < 2);
    static const int dns[] = { IDC_NIC_DNSLOG, IDC_NIC_DNSHOSTS, IDC_NIC_DNSBROWSE, IDC_NIC_SINK };
    for (unsigned i = 0; i < sizeof dns / sizeof dns[0]; i++) EnableWindow(GetDlgItem(d, dns[i]), mode < UI_NIC_INTERNAL);
    EnableWindow(GetDlgItem(d, IDC_NIC_INAME), mode == UI_NIC_INTERNAL);
    EnableWindow(GetDlgItem(d, IDC_NIC_IFNAME), mode == UI_NIC_BRIDGE);
}
/* The hosts file the dialog names, as vm.cfg may name it: a file in the
 * VM's folder by its name. A path to one in the folder becomes its name;
 * one from elsewhere is copied in as dns-hosts.txt, if the owner agrees
 * (vm.cfg names files inside the VM's folder only, docs/VM_FORMAT.md).
 * 0 = the owner said no or the copy failed (the dialog stays open). */
static int ui_nic_hosts_file(HWND d, const wchar_t *dir, char *hosts, size_t n)
{
    if (!hosts[0] || !strpbrk(hosts, "\\/:")) return 1;   /* none, or a name: mgr_net_set_dns() checks it */
    wchar_t src[WPATH], full[WPATH], dst[WPATH];
    if (!u2w(hosts, src, WPATH) || !GetFullPathNameW(src, WPATH, full, NULL)) { ask(d, MB_OK | MB_ICONWARNING, "The hosts file's name is too long."); return 0; }
    if (!dir) { ask(d, MB_OK | MB_ICONWARNING, "Give the hosts file's name in the VM's folder."); return 0; }
    size_t dl = wcslen(dir);
    if (!_wcsnicmp(full, dir, dl) && full[dl] == L'\\' && full[dl + 1] && !wcschr(full + dl + 1, L'\\')) {   /* in the folder: its name */
        char nm[MGR_PATH];
        if (w2u(full + dl + 1, nm, (int)sizeof nm)) { snprintf(hosts, n, "%s", nm); return 1; }
    }
    if (ask(d, MB_OKCANCEL | MB_ICONQUESTION,
            "A VM's settings can name only files in its folder. Copy %s into it as dns-hosts.txt (replacing one there)?\n\n"
            "Later changes to the original are not seen: edit the copy (the control port's \"dns reload\" reads it again).", hosts) != IDOK)
        return 0;
    size_t len = 0;
    char *b = read_file_w(full, 1u << 20, &len);
    if (!b) { ask(d, MB_OK | MB_ICONWARNING, "Cannot read %s, or it is bigger than 1 MB (vslop's limit for a hosts file).", hosts); return 0; }
    join_w(dst, dir, L"dns-hosts.txt");
    int ok = write_file_w(dst, b, len);
    free(b);
    if (!ok) { ask(d, MB_OK | MB_ICONWARNING, "Cannot write dns-hosts.txt into the VM's folder."); return 0; }
    snprintf(hosts, n, "dns-hosts.txt");
    return 1;
}
static INT_PTR CALLBACK ui_nic_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static UiNicEdit *e;
    switch (m) {
    case WM_INITDIALOG: {
        e = (UiNicEdit *)l;
        wchar_t t[64];
        _snwprintf(t, 64, L"Network card %d", e->index + 1);
        t[63] = 0;
        SetWindowTextW(d, t);
        SendDlgItemMessageW(d, IDC_NIC_MODEL, CB_ADDSTRING, 0, (LPARAM)L"virtio-net (fastest; Linux has the driver, Windows: NetKVM)");
        SendDlgItemMessageW(d, IDC_NIC_MODEL, CB_ADDSTRING, 0, (LPARAM)L"Intel e1000e (Windows has the driver built in)");
        SendDlgItemMessageW(d, IDC_NIC_MODEL, CB_SETCURSEL, strstr(e->net, "model=e1000e") != NULL, 0);
        CheckDlgButton(d, IDC_NIC_HOST, mgr_net_has(e->net, "host") ? BST_CHECKED : BST_UNCHECKED);
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_ADDSTRING, 0, (LPARAM)L"Internet and the local network");
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_ADDSTRING, 0, (LPARAM)L"Internet only, not the local network");
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_ADDSTRING, 0, (LPARAM)L"This computer only (no internet, no local network)");
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_ADDSTRING, 0, (LPARAM)L"Isolated: no network at all (DHCP only)");
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_ADDSTRING, 0, (LPARAM)L"Internal network: only the VMs on the same one");
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_ADDSTRING, 0, (LPARAM)L"Bridged: a machine of its own on the LAN (reachable from it)");
        char iname[64], rin[32], rout[32];
        int internal = mgr_net_internal(e->net, iname, sizeof iname);
        set_text8(d, IDC_NIC_INAME, internal ? iname : "lab");
        SendDlgItemMessageW(d, IDC_NIC_INAME, EM_LIMITTEXT, 32, 0);
        int bridged = mgr_net_bridge(e->net, iname, sizeof iname);
        if (bridged) set_text8(d, IDC_NIC_IFNAME, iname);
        SendDlgItemMessageW(d, IDC_NIC_IFNAME, EM_LIMITTEXT, 63, 0);
        mgr_net_rates(e->net, rin, rout, sizeof rin);
        set_text8(d, IDC_NIC_RATEIN, rin);
        set_text8(d, IDC_NIC_RATEOUT, rout);
        SendDlgItemMessageW(d, IDC_NIC_RATEIN, EM_LIMITTEXT, 15, 0);
        SendDlgItemMessageW(d, IDC_NIC_RATEOUT, EM_LIMITTEXT, 15, 0);
        SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_SETCURSEL, (WPARAM)(internal ? UI_NIC_INTERNAL : bridged ? UI_NIC_BRIDGE : mgr_net_mode(e->net)), 0);
        ui_nic_mode_changed(d);
        /* DNS */
        char v[MGR_PATH];
        CheckDlgButton(d, IDC_NIC_DNSLOG, mgr_net_has(e->net, "dns-log") || mgr_net_has_prefix(e->net, "dns-log=") ? BST_CHECKED : BST_UNCHECKED);
        if (mgr_net_get(e->net, "dns-hosts=", v, sizeof v)) set_text8(d, IDC_NIC_DNSHOSTS, v);
        if (mgr_net_get(e->net, "dns=sinkhole:", v, sizeof v)) set_text8(d, IDC_NIC_SINK, v);
        SendDlgItemMessageW(d, IDC_NIC_DNSHOSTS, EM_LIMITTEXT, MGR_PATH - 1, 0);
        SendDlgItemMessageW(d, IDC_NIC_SINK, EM_LIMITTEXT, 15, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDC_NIC_NETMODE && HIWORD(w) == CBN_SELCHANGE) { ui_nic_mode_changed(d); return TRUE; }
        if (LOWORD(w) == IDC_NIC_DNSBROWSE) { browse_file(d, IDC_NIC_DNSHOSTS, L"Hosts files\0*.txt;hosts*\0All files\0*.*\0", 0); return TRUE; }
        if (LOWORD(w) == IDOK) {
            char n[MGR_NET];
            int mode = (int)SendDlgItemMessageW(d, IDC_NIC_NETMODE, CB_GETCURSEL, 0, 0);
            snprintf(n, sizeof n, "%s", e->net[0] ? e->net : "user");   /* options this dialog does not show (capture=) kept */
            int e1k = SendDlgItemMessageW(d, IDC_NIC_MODEL, CB_GETCURSEL, 0, 0) == 1;
            for (int i = 0; i < g_nnic; i++)
                if (i != e->index && e1k && strstr(g_nic[i], "model=e1000e")) {
                    ask(d, MB_OK | MB_ICONWARNING, "Card %d is an e1000e already: a VM can have one e1000e (any number of virtio-net cards).", i + 1);
                    return TRUE;
                }
            {   /* the speed limit, on every kind of card */
                char rin[32], rout[32], why[200];
                get_text8(d, IDC_NIC_RATEIN, rin, sizeof rin);
                get_text8(d, IDC_NIC_RATEOUT, rout, sizeof rout);
                if (!mgr_net_set_rate(n, sizeof n, rin, rout, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); SetFocus(GetDlgItem(d, IDC_NIC_RATEIN)); return TRUE; }
            }
            if (mode == UI_NIC_BRIDGE) {   /* model=, mac=, capture= and rate= only */
                char ifn[80];
                get_text8(d, IDC_NIC_IFNAME, ifn, sizeof ifn);
                if (!mgr_net_to_bridge(n, sizeof n, ifn)) {
                    ask(d, MB_OK | MB_ICONWARNING, "The bridge adapter: the TAP adapter's name in Network Connections (for example Ethernet 3) or its {GUID}; "
                        "1 to 63 letters, digits, spaces, - _ . : { }. docs/BRIDGED_NET.md has the setup.");
                    SetFocus(GetDlgItem(d, IDC_NIC_IFNAME));
                    return TRUE;
                }
                mgr_net_set(n, sizeof n, "model=e1000e", e1k);
                if (e1k) mgr_net_set(n, sizeof n, "model=virtio", 0);
                snprintf(e->net, sizeof e->net, "%s", n);
                EndDialog(d, IDOK);
                return TRUE;
            }
            if (mode == UI_NIC_INTERNAL) {   /* model=, capture= and rate= only */
                char iname[64];
                get_text8(d, IDC_NIC_INAME, iname, sizeof iname);
                if (!mgr_net_to_internal(n, sizeof n, iname)) {
                    ask(d, MB_OK | MB_ICONWARNING, "The internal network's name: 1 to 32 letters, digits, - _ or . (not first or last), not a Windows device name such as CON.");
                    SetFocus(GetDlgItem(d, IDC_NIC_INAME));
                    return TRUE;
                }
                mgr_net_set(n, sizeof n, "model=e1000e", e1k);
                if (e1k) mgr_net_set(n, sizeof n, "model=virtio", 0);
                snprintf(e->net, sizeof e->net, "%s", n);
                EndDialog(d, IDOK);
                return TRUE;
            }
            if (mgr_net_internal(n, NULL, 0) || mgr_net_bridge(n, NULL, 0)) mgr_net_to_internal(n, sizeof n, NULL);   /* back to the NAT */
            mgr_net_set(n, sizeof n, "host", mode < 2 && IsDlgButtonChecked(d, IDC_NIC_HOST) == BST_CHECKED);
            mgr_net_set_mode(n, sizeof n, mode < 0 ? 0 : mode);
            mgr_net_set(n, sizeof n, "model=e1000e", e1k);
            if (e1k) mgr_net_set(n, sizeof n, "model=virtio", 0);
            char hosts[MGR_PATH], sink[32], why[200];
            get_text8(d, IDC_NIC_DNSHOSTS, hosts, sizeof hosts);
            get_text8(d, IDC_NIC_SINK, sink, sizeof sink);
            if (sink[0] && !mgr_ip4_ok(sink)) { ask(d, MB_OK | MB_ICONWARNING, "The sinkhole address must be an IPv4 address such as 192.0.2.1."); return TRUE; }   /* before a copy */
            if (!ui_nic_hosts_file(d, e->dir, hosts, sizeof hosts)) return TRUE;
            if (!mgr_net_set_dns(n, sizeof n, IsDlgButtonChecked(d, IDC_NIC_DNSLOG) == BST_CHECKED, hosts, sink, why, sizeof why)) {
                ask(d, MB_OK | MB_ICONWARNING, "%s", why);
                return TRUE;
            }
            snprintf(e->net, sizeof e->net, "%s", n);
            EndDialog(d, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(d, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

/* ---- the Shared folders page */
static MgrShare g_shr[MGR_SHARES];
static int g_nshr;
static void ui_shares_show(HWND d)
{
    HWND lv = GetDlgItem(d, IDC_SHARELIST);
    int keep = ui_lv_sel(d, IDC_SHARELIST);
    ListView_DeleteAllItems(lv);
    for (int i = 0; i < g_nshr; i++) {
        char own[48] = "default";
        if (g_shr[i].uid >= 0 || g_shr[i].gid >= 0) snprintf(own, sizeof own, "%ld:%ld", g_shr[i].uid, g_shr[i].gid);
        const char *cells[4] = { g_shr[i].tag, g_shr[i].dir, g_shr[i].ro ? "read-only" : "read-write", own };
        ui_lv_row(lv, i, cells, 4);
    }
    if (keep >= g_nshr) keep = g_nshr - 1;
    if (keep >= 0) ListView_SetItemState(lv, keep, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    int s = ui_lv_sel(d, IDC_SHARELIST);
    EnableWindow(GetDlgItem(d, IDC_SHARE_EDIT), s >= 0);
    EnableWindow(GetDlgItem(d, IDC_SHARE_REMOVE), s >= 0);
    EnableWindow(GetDlgItem(d, IDC_SHARE_ADD), g_nshr < MGR_SHARES);
}
static int browse_folder(HWND owner, int id, const wchar_t *title);
typedef struct { MgrShare s; int index; } UiShareEdit;
static INT_PTR CALLBACK ui_share_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static UiShareEdit *e;
    switch (m) {
    case WM_INITDIALOG:
        e = (UiShareEdit *)l;
        set_text8(d, IDC_SH_TAG, e->s.tag);
        set_text8(d, IDC_SH_DIR, e->s.dir);
        CheckDlgButton(d, IDC_SH_RO, e->s.ro ? BST_CHECKED : BST_UNCHECKED);
        if (e->s.uid >= 0) SetDlgItemInt(d, IDC_SH_UID, (UINT)e->s.uid, FALSE);
        if (e->s.gid >= 0) SetDlgItemInt(d, IDC_SH_GID, (UINT)e->s.gid, FALSE);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_SH_BROWSE:
            if (browse_folder(d, IDC_SH_DIR, L"The folder to share with the guest")) {
                char tag[64], dir[MGR_PATH];
                get_text8(d, IDC_SH_TAG, tag, sizeof tag);
                get_text8(d, IDC_SH_DIR, dir, sizeof dir);
                if (!tag[0]) {   /* the folder's own name, as a tag the guest can type */
                    const char *b = ui_base(dir);
                    size_t k = 0;
                    for (; *b && k + 1 < sizeof tag; b++) tag[k++] = (isalnum((unsigned char)*b) || *b == '-' || *b == '_') ? *b : '_';
                    tag[k] = 0;
                    set_text8(d, IDC_SH_TAG, tag[0] ? tag : "share");
                }
            }
            return TRUE;
        case IDOK: {
            MgrShare s;
            memset(&s, 0, sizeof s);
            get_text8(d, IDC_SH_TAG, s.tag, sizeof s.tag);
            get_text8(d, IDC_SH_DIR, s.dir, sizeof s.dir);
            s.ro = IsDlgButtonChecked(d, IDC_SH_RO) == BST_CHECKED;
            BOOL ok;
            char t[32];
            get_text8(d, IDC_SH_UID, t, sizeof t);
            s.uid = t[0] ? (long)GetDlgItemInt(d, IDC_SH_UID, &ok, FALSE) : -1;
            get_text8(d, IDC_SH_GID, t, sizeof t);
            s.gid = t[0] ? (long)GetDlgItemInt(d, IDC_SH_GID, &ok, FALSE) : -1;
            s.reserve = e->s.reserve;
            char line[MGR_PATH + 100];
            if (!s.tag[0] || strchr(s.tag, '=') || strchr(s.tag, ',') || strchr(s.tag, ' ')) { ask(d, MB_OK | MB_ICONWARNING, "The name: letters, digits, - and _ (no spaces, = or commas)."); SetFocus(GetDlgItem(d, IDC_SH_TAG)); return TRUE; }
            if (!s.dir[0] || !mgr_share_format(&s, line, sizeof line) || !mgr_value_ok(line) || strlen(line) >= MGR_PATH) { ask(d, MB_OK | MB_ICONWARNING, "Choose the folder."); SetFocus(GetDlgItem(d, IDC_SH_DIR)); return TRUE; }
            for (int i = 0; i < g_nshr; i++)
                if (i != e->index && !strcmp(g_shr[i].tag, s.tag)) { ask(d, MB_OK | MB_ICONWARNING, "Another folder has the name \"%s\".", s.tag); return TRUE; }
            e->s = s;
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

/* the Remote display page: VNC on, other computers, password */
static void ui_vnc_enable(HWND d)
{
    int on = IsDlgButtonChecked(d, IDC_VNC) == BST_CHECKED;
    EnableWindow(GetDlgItem(d, IDC_VNC_PORT), on);
    EnableWindow(GetDlgItem(d, IDC_VNC_ALL), on);
    EnableWindow(GetDlgItem(d, IDC_VNC_PW), on);
    EnableWindow(GetDlgItem(d, IDC_VNC_PW_BROWSE), on);
}
