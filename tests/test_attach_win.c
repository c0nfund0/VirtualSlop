/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_attach_win.c - the Windows transport of -attach (src/attach_win.h,
 * vslop's side) against the viewer's client (src/attach_view_win.h), in one
 * process with the machine stubbed out: named pipe, shared memory, hello,
 * pictures (whole and partial), input (keys, pointer on the tablet and on
 * PS/2, power button), a bad message ending the connection with held keys
 * released, reconnecting, a second viewer refused, a squatted name refused,
 * the end of the VM seen by the viewer, and the viewer window drawing the
 * picture. Built with MinGW; run under Wine by tests/test_attach.sh (or on
 * Windows). Wine does not enforce the access lists: they are not tested.
 */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

typedef LONG atom_t;
#define ATOM_XCHG(p, v) InterlockedExchange((p), (v))
#define LOCK()
#define UNLOCK()

/* ---- the machine, stubbed */
static int g_usb = 1, kbd_usb, tablet_on = 1;
static volatile LONG m_btn, acc_dx, acc_dy;
static int ev_kbd[64][3], n_kbd, ev_usbk[64][3], n_usbk, ev_tab[64][4], n_tab, powers;
static CRITICAL_SECTION ev_lock;
static int usb_kbd_active(void) { return kbd_usb; }
static void usb_kbd_scan(uint8_t sc, int ext, int down)
{
    EnterCriticalSection(&ev_lock);
    if (n_usbk < 64) { ev_usbk[n_usbk][0] = sc; ev_usbk[n_usbk][1] = ext; ev_usbk[n_usbk][2] = down; n_usbk++; }
    LeaveCriticalSection(&ev_lock);
}
static void kbd_raw(uint8_t sc, int ext, int down, uint16_t key)
{
    (void)key;
    EnterCriticalSection(&ev_lock);
    if (n_kbd < 64) { ev_kbd[n_kbd][0] = sc; ev_kbd[n_kbd][1] = ext; ev_kbd[n_kbd][2] = down; n_kbd++; }
    LeaveCriticalSection(&ev_lock);
}
static uint16_t ctl_key_word(uint8_t sc, int ext, uint8_t mods) { (void)ext; (void)mods; return (uint16_t)(sc << 8); }
static int usb_tablet_active(void) { return tablet_on; }
static void usb_tablet_event(int x, int y, int b, int w)
{
    EnterCriticalSection(&ev_lock);
    if (n_tab < 64) { ev_tab[n_tab][0] = x; ev_tab[n_tab][1] = y; ev_tab[n_tab][2] = b; ev_tab[n_tab][3] = w; n_tab++; }
    LeaveCriticalSection(&ev_lock);
}
/* src/core/input.c's routing, as attach_win.h now calls it: the stubbed
 * machine has a USB keyboard and tablet only (g_usb), as before. */
static int input_kbd_active(void) { return usb_kbd_active(); }
static void input_kbd_scan(uint8_t sc, int ext, int down) { usb_kbd_scan(sc, ext, down); }
static void input_kbd_release(uint8_t sc, int ext) { if (g_usb) usb_kbd_scan(sc, ext, 0); }
static int input_tablet_present(void) { return g_usb; }
static int input_tablet_active(void) { return g_usb && usb_tablet_active(); }
static void input_tablet_event(int x, int y, int b, int w) { usb_tablet_event(x, y, b, w); }
static int SW = 160, SH = 100;
static void ctl_screen_size(int *w, int *h) { *w = SW; *h = SH; }
static void pm_power_button(void) { InterlockedIncrement((LONG *)&powers); }
static void kick(void) {}
static int debug_on(const char *n, int *seen, int *on) { (void)n; *seen = 1; *on = 0; return 0; }
static uint64_t host_ns(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}
static int band0 = 0, band1 = -1, gen = 1;   /* rows band0..band1 drawn with gen, the rest with 1 */
static int display_size(int *w, int *h) { *w = SW; *h = SH; return 2; }
static uint32_t pat(int g, int y, int x) { return ((uint32_t)g * 0x9E3779B1u) ^ ((uint32_t)y << 10) ^ (uint32_t)x; }
static void display_render(uint32_t *out, int w, int h, uint32_t ms)
{
    (void)ms;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) out[y * w + x] = pat(y >= band0 && y <= band1 ? gen : 1, y, x) & 0xFFFFFF;
}

#include "../src/attach_win.h"
#include "../src/attach_view_win.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int wait_for(volatile LONG *v, LONG want, int ms)
{
    for (int i = 0; i < ms; i += 5) { if (*v == want) return 1; Sleep(5); }
    return *v == want;
}
static int poll_new(AttClient *c, int *y0, int *y1)
{
    for (int i = 0; i < 400; i++) {
        att_step();
        int r = attc_poll(c, y0, y1);
        if (r) return r;
        Sleep(5);
    }
    return 0;
}
static int picture_is(AttClient *c)
{
    for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++)
        if (c->pix[y * SW + x] != (pat(y >= band0 && y <= band1 ? gen : 1, y, x) & 0xFFFFFF)) return 0;
    return 1;
}
static void reset_att(void)
{
    if (att.block) UnmapViewOfFile(att.block);
    if (att.sect) CloseHandle(att.sect);
    memset(&att, 0, sizeof att);
}

int main(void)
{
    InitializeCriticalSection(&ev_lock);
    char err[200];

    /* a name another process already holds: refused, not shared */
    HANDLE sq = CreateNamedPipeW(L"\\\\.\\pipe\\vslop-attach-squat", PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE, 1, 64, 64, 0, NULL);
    CHECK(att_parse_name("squat") && att_start() == 0 && !att.on, "a squatted pipe name was accepted");
    CloseHandle(sq);
    reset_att();
    HANDLE sm = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, L"Global\\vslop-screen-squat2");
    CHECK(att_parse_name("squat2") && att_start() == 0 && !att.on, "a squatted screen name was accepted");
    CloseHandle(sm);
    reset_att();
    CHECK(!att_parse_name("..\\x") && !att_parse_name("Global\\x") && !att_parse_name(""), "bad names accepted");

    CHECK(att_parse_name("wtest") && att_start() == 1 && att.on, "att_start failed");

    AttClient c;
    CHECK(attc_open(&c, "wtest", err, sizeof err), "attc_open: %s", err);
    CHECK(wait_for(&att.viewer, 1, 2000), "the producer did not see the viewer");
    AttClient c2;
    CHECK(!attc_open(&c2, "wtest", err, sizeof err) && strstr(err, "another viewer"), "a second viewer: %s", err);
    CHECK(!attc_open(&c2, "nosuchvm", err, sizeof err) && strstr(err, "not running"), "no such VM: %s", err);

    int y0, y1;
    CHECK(poll_new(&c, &y0, &y1) == 1 && c.v.w == SW && c.v.h == SH && y0 == 0 && y1 == SH - 1, "first picture (%dx%d %d-%d)", c.v.w, c.v.h, y0, y1);
    CHECK(picture_is(&c), "first picture differs");
    band0 = 30; band1 = 39; gen = 7;
    CHECK(poll_new(&c, &y0, &y1) == 1 && y0 == 30 && y1 == 39, "partial update rows %d-%d (frame %u, header %u %u-%u)", y0, y1,
          c.v.frame, ((volatile AttHdr *)c.block)->frame, ((volatile AttHdr *)c.block)->y0, ((volatile AttHdr *)c.block)->y1);
    CHECK(picture_is(&c), "partial update picture differs");
    att_step();
    CHECK(attc_poll(&c, &y0, &y1) == 0, "an unchanged picture came again");
    CHECK(((volatile AttHdr *)c.block)->tablet == 1 && ((volatile AttHdr *)c.block)->viewer == 1, "tablet/viewer flags");

    /* input */
    AttMsg k1 = { ATT_KEY, 0x1E, 0, 1, 0, 0 }, k2 = { ATT_KEY, 0x1D, 1, 1, 0, 0 }, k3 = { ATT_KEY, 0x1E, 0, 0, 0, 0 };
    AttMsg p1 = { ATT_POINTER, 1, (uint8_t)-2, 0, 16384, 32767 }, pw = { ATT_POWER, 0, 0, 0, 0, 0 };
    AttMsg bad1 = { ATT_KEY, 0x90, 0, 1, 0, 0 }, bad2 = { 77, 0, 0, 0, 0, 0 }, bad3 = { ATT_POINTER, 0, 0, 0, 40000, 0 };
    CHECK(attc_send(&c, &k1) && attc_send(&c, &k2) && attc_send(&c, &k3) && attc_send(&c, &p1) && attc_send(&c, &pw) &&
          attc_send(&c, &bad1) && attc_send(&c, &bad2) && attc_send(&c, &bad3), "send");
    for (int i = 0; i < 200 && !powers; i++) Sleep(5);
    EnterCriticalSection(&ev_lock);
    CHECK(n_kbd == 3 && ev_kbd[0][0] == 0x1E && ev_kbd[0][2] == 1 && ev_kbd[1][0] == 0x1D && ev_kbd[1][1] == 1 &&
          ev_kbd[2][0] == 0x1E && ev_kbd[2][2] == 0, "keys to PS/2: %d events", n_kbd);
    CHECK(n_usbk == 1 && ev_usbk[0][0] == 0x1E && ev_usbk[0][2] == 0, "key up also to the USB keyboard: %d", n_usbk);
    CHECK(n_tab == 1 && ev_tab[0][0] == 16384 && ev_tab[0][1] == 32767 && ev_tab[0][2] == 1 && ev_tab[0][3] == -2, "tablet event");
    CHECK(powers == 1, "power button %d", powers);
    n_kbd = n_usbk = n_tab = 0;
    LeaveCriticalSection(&ev_lock);
    /* PS/2 mouse when the guest does not read the tablet */
    tablet_on = 0;
    AttMsg p2 = { ATT_POINTER, 2, 0, 0, 32767, 32767 };
    attc_send(&c, &p2);
    for (int i = 0; i < 200 && !acc_dx; i++) Sleep(5);
    CHECK(acc_dx == SW - 1 && acc_dy == SH - 1 && m_btn == 2, "PS/2 move %ld,%ld buttons %ld", acc_dx, acc_dy, m_btn);
    tablet_on = 1;

    /* a message of the wrong size: the producer drops the viewer and lets go of its keys */
    attc_send(&c, &k2);   /* right Ctrl held */
    Sleep(50);
    n_kbd = 0;
    DWORD wn;
    WriteFile(c.pipe, "xyz", 3, &wn, NULL);
    CHECK(wait_for(&att.viewer, 0, 2000), "the producer kept a viewer that sent a short message");
    Sleep(50);
    CHECK(n_kbd >= 1 && ev_kbd[0][0] == 0x1D && ev_kbd[0][1] == 1 && ev_kbd[0][2] == 0, "held key not released (%d)", n_kbd);
    attc_close(&c);

    /* reconnect: the whole picture again */
    Sleep(100);
    CHECK(attc_open(&c, "wtest", err, sizeof err), "reconnect: %s", err);
    CHECK(wait_for(&att.viewer, 1, 2000), "reconnect not seen");
    CHECK(poll_new(&c, &y0, &y1) == 1 && y0 == 0 && y1 == SH - 1 && picture_is(&c), "picture after reconnect (%d-%d)", y0, y1);
    /* a new size */
    SW = 200; SH = 120; band1 = -1;
    CHECK(poll_new(&c, &y0, &y1) == 1 && c.v.w == 200 && c.v.h == 120 && picture_is(&c), "new size");
    attc_close(&c);
    CHECK(wait_for(&att.viewer, 0, 2000), "close not seen");

    /* the window: draws the picture */
    HWND h = attv_open(GetModuleHandleW(NULL), "wtest", L"test viewer", err, sizeof err);
    CHECK(h != NULL, "attv_open: %s", err);
    if (h) {
        DWORD t0 = GetTickCount();
        MSG msg;
        while (GetTickCount() - t0 < 800) {
            att_step();
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            Sleep(5);
        }
        RECT rc;
        GetClientRect(h, &rc);
        CHECK(rc.right > 0 && rc.bottom > 0, "window size %ldx%ld", rc.right, rc.bottom);
        HDC dc = GetDC(h);
        COLORREF px = GetPixel(dc, 0, 0);
        ReleaseDC(h, dc);
        uint32_t want = pat(1, 0, 0) & 0xFFFFFF;
        COLORREF wantc = RGB((want >> 16) & 0xFF, (want >> 8) & 0xFF, want & 0xFF);
        CHECK(px == wantc || px == CLR_INVALID, "window pixel %06lx, wanted %06lx", (unsigned long)px, (unsigned long)wantc);
        if (px == CLR_INVALID) printf("note: GetPixel not available (no display?): window drawing not checked\n");
        att_end();
        t0 = GetTickCount();
        wchar_t title[200] = L"";
        while (GetTickCount() - t0 < 500) {
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            Sleep(5);
        }
        GetWindowTextW(h, title, 200);
        CHECK(wcsstr(title, L"stopped") != NULL, "the window did not notice the end: %ls", title);
        DestroyWindow(h);
    }
    printf("%s: attach over Windows pipe + shared memory: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    fflush(stdout);
    ExitProcess(fails != 0);
}
