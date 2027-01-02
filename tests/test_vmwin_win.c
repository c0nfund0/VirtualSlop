/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmwin_win.c - the VM window's menu bar and host key
 * (src/vmwin_win.h) on a stand-in window, the machine stubbed out: the
 * menus (five, and the host-key note), WM_COMMAND -> the command,
 * WM_INITMENUPOPUP's checks and greyed items, Reset and Power off asking
 * first (task dialog: the action and Cancel; vslop's own dialog without
 * it, Cancel the default), the host key's chords as key messages, F11 and
 * Alt going on to the guest, full screen (no menu bar, no frame, back),
 * Help's two dialogs; the hidden menu bar (-menu auto): a tap shows it
 * and opens it for the keyboard (the menu's loop), Esc / a click / a
 * second tap hide it, chords do not show it, the picture (client area)
 * keeps its size, full screen's pop-up; -menu always. Saves pictures of
 * the window (bar hidden, bar tapped open, -menu always with its Machine
 * menu open, full screen) as BMP into the folder given (tests/test_vmwin.sh
 * turns them into PNG). Built with MinGW; run under Wine (or on Windows).
 *
 * Devices > USB devices (src/vmwin_usb_win.h; option B, no helper
 * process): the fixed items - attach a shared device, detach a device,
 * the share/install instructions. Attach/detach ask the bus ID through
 * the dialog with the list of devices (it answers itself: vmu_test_dialog) and run through VmwOps.usb_plug
 * (stubbed: no machine here); a failed attach shows its reason cleaned,
 * with the manual share steps; the instructions item shows the manager /
 * usbipd bind / winget steps in a box; while a click's work runs the menu
 * shows one greyed "Working" line; without a USB controller, one greyed
 * line. A picture of the menu as it opens is saved too.
 *
 * AltGr (src/altgr_win.h): a window that passes keys on as vslop.c's
 * does - a left Ctrl with right Alt queued behind it at its time dropped,
 * one with nothing queued held back until its right Alt (dropped), the
 * timer (sent) or a click (sent first); another key queued behind it:
 * sent at once.
 * Moving the window by its title bar (vmw_move_msg()): each WM_MOVING
 * moves it at once; the move loop (SC_MOVE) runs, is flagged while it
 * runs and keeps its place; WM_WINDOWPOSCHANGING is not overridden (a
 * SetWindowPos lands where asked, size too).
 */
#include <windows.h>
#include <stdio.h>
#include "close_win.h"
#include "vmwin_win.h"
#include "live_mem_win.h"
#include "altgr_win.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static int ran[VMC_COUNT], guest_keys, last_guest_vk, st_paused, st_crashed, st_agent, boxes;
static wchar_t box_text[4096];
static void st_cmd(HWND h, int c) { (void)h; if (c > 0 && c < VMC_COUNT) ran[c]++; }
static int st_usb = 1;
static int st_cdrom = 1;   /* the machine has a CD drive (Devices > Guest Tools CD) */
static int st_tools, st_tools_next;   /* the guest tools disc is in; only for the next start (-engine hcs) */
static int st_audio = 1, st_mic;   /* a sound card; its microphone on (Devices > Microphone) */
static int st_ndisk;   /* Devices > Detach disk: extra disks on AHCI ports 3 and 5 when 2 */
static int st_monitors = 1, st_mon_on[4] = { 1, 1, 1, 1 };   /* Devices > Monitors */
static int st_ncard, st_card_up[4];   /* Devices > Network cable: the cards and their cables (0.7.0) */
static int st_ngrow;   /* Devices > Grow disk: three disks when 3, the second one fixed */
static void st_state(VmwState *s)
{
    s->ngrow = st_ngrow;
    for (int i = 0; i < st_ngrow; i++) {
        s->grow_ok[i] = i != 1;
        snprintf(s->grow_text[i], sizeof s->grow_text[i], i == 1 ? "b.img (SATA, 4.0 GB) - SATA or IDE: only while the VM is off" : "R&D \xc3\xa4\t.img (NVMe, 64.0 GB)");
    }
    s->paused = st_paused; s->crashed = st_crashed; s->agent = st_agent; s->agent_files = st_agent; s->seamless_ok = st_agent; s->snapshot = 1; s->usb = st_usb; s->cdrom = st_cdrom; s->tools = st_tools; s->tools_next = st_tools_next;
    s->disk_attach = 1;
    s->audio = st_audio; s->mic = st_mic;
    s->ndisk = st_ndisk;
    s->monitors = st_monitors;
    for (int k = 0; k < 4; k++) s->monitor_on[k] = st_mon_on[k];
    for (int i = 0; i < st_ndisk; i++) {
        s->disk_port[i] = i ? 5 : 3;
        snprintf(s->disk_name[i], sizeof s->disk_name[i], i ? "data \xc3\xa4.img" : "scratch.raw");
    }
    s->ncard = st_ncard;
    for (int i = 0; i < st_ncard; i++) {
        s->card_up[i] = st_card_up[i];
        snprintf(s->card_what[i], sizeof s->card_what[i], i ? "virtio-net, bridged to tap0" : "e1000e, NAT");
    }
}
/* the machine's side of the USB menu: which bus IDs are attached here, and attach/detach */
static char usb_here_ids[4][32];
static int plugs, plug_attach, plug_fail;
static char plug_busid[32], note_text[800];
static int list_fail;
static int st_usb_list(int here_only, VmwUsbDev *o, int max, char *err, size_t n)
{
    static const char *const id[4] = { "1-4", "1-7", "1;rm", "2-1" };
    int c = 0;
    if (list_fail && !here_only) { snprintf(err, n, "no USB/IP server answers \x1b[2J"); return -1; }
    for (int i = 0; i < 4 && c < max; i++) {
        int here = 0;
        for (int j = 0; j < 4; j++) here |= !strcmp(usb_here_ids[j], id[i]);
        if (here_only && !here) continue;
        snprintf(o[c].busid, sizeof o[c].busid, "%s", id[i]);
        snprintf(o[c].what, sizeof o[c].what, "%s (0781:5581)", i == 1 ? "Evil\x1b[2J stick" : "SanDisk & Co");
        o[c++].here = here;
    }
    return c;
}
static int st_usb_plug(int attach, const char *busid, char *msg, size_t n)
{
    plugs++; plug_attach = attach;
    snprintf(plug_busid, sizeof plug_busid, "%s", busid);
    if (plug_fail) { snprintf(msg, n, "no USB/IP server answers \x1b[2J"); return 0; }
    snprintf(msg, n, "%s %s (0781:5581 high speed) \x1b]0;x\x07", attach ? "attached" : "detached", busid);
    return 1;
}
static void st_note(HWND h, const char *m) { (void)h; snprintf(note_text, sizeof note_text, "%s", m); }
static int gk_sc, gk_ext, gk_down = -1, gk_n;   /* ops->guest_key: the last key vmwin_win.h sent to the guest */
static void st_guest_key(int sc, int ext, int down) { gk_sc = sc; gk_ext = ext; gk_down = down; gk_n++; }
static const VmwOps ops = { st_cmd, st_state, L"Version 0.1.0 (test)\nBuilt today", st_usb_list, st_usb_plug, st_note,
                            st_guest_key, NULL, 0 };
static int st_box(HWND h, const wchar_t *t, const wchar_t *c, UINT f)
{
    (void)h; (void)c; (void)f;
    boxes++;
    wcsncpy(box_text, t, 4095);
    return IDOK;
}
static void st_power(void) {}
static void st_hiding(HWND h) { (void)h; }
static int st_view(void) { return 1; }
static const CloseOps cops = { st_power, st_hiding, st_view, NULL, NULL };

static const char *shots;
static int shot_menu_open;
/* inside the menu's modal loop (timer 78): what was seen, then how to leave */
static int loop_phase, loop_seen, loop_bar, loop_in, loop_same_client, loop_forced;
static RECT loop_c0;
static void save_bmp(const char *name, HWND h, int below);
/* A picture of the screen where window H is (tests/test_vmwin.sh runs
 * this in a Wine virtual desktop of its own: nothing else is on that
 * screen), with BELOW more pixels under it (an open menu may reach out). */
static void save_bmp(const char *name, HWND h, int below)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s.bmp", shots, name);
    RECT r;
    GetWindowRect(h, &r);
    int w = r.right - r.left, ht = r.bottom - r.top + below;
    HDC s = GetDC(NULL), m = CreateCompatibleDC(s);
    HBITMAP b = CreateCompatibleBitmap(s, w, ht);
    SelectObject(m, b);
    BitBlt(m, 0, 0, w, ht, s, r.left, r.top, SRCCOPY);
    BITMAPINFOHEADER bi;
    memset(&bi, 0, sizeof bi);
    bi.biSize = sizeof bi; bi.biWidth = w; bi.biHeight = ht; bi.biPlanes = 1; bi.biBitCount = 24;
    DWORD row = ((DWORD)w * 3 + 3) & ~3u, size = row * (DWORD)ht;
    BYTE *px = (BYTE *)malloc(size);
    if (px && GetDIBits(m, b, 0, (UINT)ht, px, (BITMAPINFO *)&bi, DIB_RGB_COLORS)) {
        BITMAPFILEHEADER fh;
        memset(&fh, 0, sizeof fh);
        fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bi; fh.bfSize = fh.bfOffBits + size;
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(&fh, sizeof fh, 1, f); fwrite(&bi, sizeof bi, 1, f); fwrite(px, size, 1, f); fclose(f); }
    }
    free(px);
    DeleteObject(b); DeleteDC(m); ReleaseDC(NULL, s);
}

/* A stand-in VM for the CPUs dialog: 2 of 4 CPUs; it gives one up only
 * after a while, refuses a limit of 13 %, and can have a fixed count. */
static volatile LONG lv_now = 2, lv_asked = 2, lv_limit, lv_slow, lv_fixed, lv_gone, lv_done;
static int lv_cmd(void *ctx, const char *c, char *out, size_t n)
{
    int v = 0;
    (void)ctx;
    if (lv_gone) return snprintf(out, n, "The VM is gone."), 0;
    if (sscanf(c, "cpu count %d", &v) == 1) {
        lv_asked = v;
        Sleep(200);
        if (!lv_slow) lv_now = v;
        return snprintf(out, n, "cpu: fine"), 1;
    }
    if (sscanf(c, "cpu limit %d", &v) == 1 && v == 13) return snprintf(out, n, "cpu limit: this computer refused"), 0;
    if (!strncmp(c, "cpu limit", 9)) { lv_limit = v; return snprintf(out, n, "cpu: fine"), 1; }
    snprintf(out, n, "count %ld\nasked %ld\nmax %d\nchange %s\nlimit ", lv_now, lv_asked, lv_fixed ? 2 : 4,
             lv_fixed ? "no this VM's CPU count is fixed while it runs" : "yes");
    size_t o = strlen(out);
    if (lv_limit) snprintf(out + o, n - o, "%ld\nhost-cpus 8\n", lv_limit); else snprintf(out + o, n - o, "off\nhost-cpus 8\n");
    return 1;
}
static void pump_wait(int ms);
static void lv_end(void *ctx) { (void)ctx; InterlockedIncrement(&lv_done); }
static int lv_text(HWND d, int id, const wchar_t *want)   /* waits up to 5 s for it, as the dialog's own keyboard loop would */
{
    wchar_t w[700] = L"";
    for (int k = 0; k < 250; k++) {
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) if (!IsDialogMessageW(d, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
        GetDlgItemTextW(d, id, w, 700);
        if (wcsstr(w, want)) return 1;
        Sleep(20);
    }
    printf("  %d says: %ls\n", id, w);
    return 0;
}
static void lv_slide(HWND d, int row, int pos)
{
    SendDlgItemMessageW(d, LD_ID(row, 1), TBM_SETPOS, TRUE, pos);
    SendMessageW(d, WM_HSCROLL, TB_ENDTRACK, (LPARAM)GetDlgItem(d, LD_ID(row, 1)));
}
static void cpu_dialog_test(HWND h)
{
    HWND d = live_dialog(h, &live_cpu_ops, lv_cmd, NULL, lv_end, 1);
    CHECK(d && lv_text(d, LD_ID(0, 2), L"Now: 2 CPUs") && lv_text(d, LD_ID(1, 3), L"New: No limit"), "CPUs dialog: what there is");
    if (!d) return;
    ShowWindow(d, SW_SHOW);
    HWND s0 = GetDlgItem(d, LD_ID(0, 1)), s1 = GetDlgItem(d, LD_ID(1, 1));
    CHECK(IsWindowEnabled(s0) && SendMessageW(s0, TBM_GETNUMTICS, 0, 0) == 4 && !IsWindowEnabled(GetDlgItem(d, LD_APPLY)), "a tick a CPU; nothing to apply");
    CHECK(GetNextDlgTabItem(d, s0, FALSE) == s1 && GetNextDlgTabItem(d, s1, FALSE) == GetDlgItem(d, IDOK), "tab order");
    SendMessageW(s0, WM_KEYDOWN, VK_LEFT, 0);
    CHECK(lv_text(d, LD_ID(0, 3), L"New: 1 CPU") && IsWindowEnabled(GetDlgItem(d, LD_APPLY)), "the arrow key moves the slider");
    lv_slow = 1;
    SendMessageW(d, WM_COMMAND, LD_APPLY, 0);
    CHECK(lv_text(d, LD_STATUS, L"2 CPUs now, 1 CPU asked for: waiting for the guest"), "Apply: the progress");
    pump_wait(900);
    CHECK(lv_text(d, LD_STATUS, L"waiting for the guest") && !IsWindowEnabled(GetDlgItem(d, LD_APPLY)), "still waiting, seen by asking the VM");
    if (shots) save_bmp("vmwin_cpus", d, 0);
    lv_now = 1;
    CHECK(lv_text(d, LD_STATUS, L"Done.") && lv_text(d, LD_ID(0, 2), L"Now: 1 CPU"), "the guest did it");
    lv_slide(d, 1, 12);
    CHECK(lv_text(d, LD_ID(1, 4), L"13% = 1.0 of this PC's 8 processors"), "the limit in processors");
    SendMessageW(d, WM_COMMAND, IDOK, 0);
    CHECK(lv_text(d, LD_STATUS, L"this computer refused") && IsWindow(d) && lv_text(d, LD_ID(1, 3), L"New: 13%"), "OK, refused: the dialog stays and says why");
    lv_gone = 1;
    lv_slide(d, 1, 24);
    CHECK(lv_text(d, LD_STATUS, L"The VM is gone."), "a VM that ended");
    lv_gone = 0;
    SendMessageW(d, WM_COMMAND, IDCANCEL, 0);
    DestroyWindow(d);
    for (int k = 0; k < 100 && !lv_done; k++) Sleep(20);
    CHECK(lv_done == 1, "closed: the thread ended");
    lv_fixed = 1; lv_now = lv_asked = 2; lv_slow = 0;
    d = live_dialog(h, &live_cpu_ops, lv_cmd, NULL, lv_end, 1);
    CHECK(d && lv_text(d, LD_ID(0, 4), L"CPUs can be changed while running") && !IsWindowEnabled(GetDlgItem(d, LD_ID(0, 1))) &&
          IsWindowEnabled(GetDlgItem(d, LD_ID(1, 1))), "a fixed count: greyed, which box changes it; the limit stays");
    if (d) DestroyWindow(d);
    lv_fixed = 0;
}

/* 1024 MB started with, 1536 there, 2048 asked for, 4096 at most */
static volatile LONG lm_asked = 2048, lm_max = 4096, lm_nodriver;
static int lm_cmd(void *ctx, const char *c, char *out, size_t n)
{
    int v = 0;
    (void)ctx;
    if (sscanf(c, "memory set %d", &v) == 1) {
        if (v > 3000) return snprintf(out, n, "memory set: the host has 900 MB of memory free"), 0;
        lm_asked = v;
        return snprintf(out, n, "memory: asked"), 1;
    }
    snprintf(out, n, "memory start=1024 now=%d asked=%ld max=%ld step=2 driver=%s", lm_max > 1024 ? 1536 : 1024, lm_asked, lm_max,
             lm_max <= 1024 ? "none fixed: the VM was started without a maximum (-mem-max; Settings, System)" :
             lm_nodriver ? "none fixed: no driver for it runs in the guest" : "running");
    return 1;
}
static void mem_dialog_test(HWND h)
{
    lv_done = 0;
    HWND d = live_dialog(h, &live_mem_ops, lm_cmd, NULL, lv_end, 1);
    CHECK(d && lv_text(d, LD_ID(0, 2), L"Now: 1536 MB") && lv_text(d, LD_ID(0, 3), L"New: 2048 MB") &&
          lv_text(d, LD_STATUS, L"1536 MB now, 2048 MB asked for: waiting for the guest"), "Memory dialog: now and asked for");
    if (!d) return;
    ShowWindow(d, SW_SHOW);
    HWND s = GetDlgItem(d, LD_ID(0, 1));
    CHECK(IsWindowEnabled(s) && SendMessageW(s, TBM_GETRANGEMAX, 0, 0) == 1536, "from -m to the maximum in steps of 2 MB");
    SendMessageW(s, WM_KEYDOWN, VK_LEFT, 0);
    CHECK(lv_text(d, LD_ID(0, 3), L"New: 2046 MB"), "the arrow key: one step");
    lv_slide(d, 0, 1536);
    SendMessageW(d, WM_COMMAND, IDOK, 0);
    CHECK(lv_text(d, LD_STATUS, L"900 MB of memory free") && IsWindow(d) && lm_asked == 2048, "refused: said, the dialog stays");
    lv_slide(d, 0, 128);
    SendMessageW(d, WM_COMMAND, LD_APPLY, 0);
    CHECK(lv_text(d, LD_STATUS, L"1536 MB now, 1280 MB asked for: the guest gives back what it can empty") && lm_asked == 1280, "less: waits for the guest");
    if (shots) save_bmp("vmwin_memory", d, 0);
    lm_nodriver = 1;
    CHECK(lv_text(d, LD_ID(0, 4), L"no driver for it runs in the guest") && !IsWindowEnabled(s), "the driver gone: greyed, why");
    DestroyWindow(d);
    lm_asked = lm_max = 1024;
    d = live_dialog(h, &live_mem_ops, lm_cmd, NULL, lv_end, 1);
    CHECK(d && lv_text(d, LD_ID(0, 4), L"\"can grow to\"") && !IsWindowEnabled(GetDlgItem(d, LD_ID(0, 1))), "no maximum: greyed, which field sets it");
    if (d) DestroyWindow(d);
    for (int k = 0; k < 100 && lv_done < 2; k++) Sleep(20);
    CHECK(lv_done == 2, "both closed: their threads ended");
}

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    LRESULT r;
    if (closewin_msg(h, m, w, l, &r)) return r;
    if (vmwin_msg(h, m, w, l, &r)) return r;
    if (m == WM_TIMER && w == 77 && shots) {   /* the Machine menu has been open for a moment: its picture */
        KillTimer(h, 77);
        shot_menu_open = 1;
        save_bmp("vmwin_menu_machine", h, 0);
        EndMenu();
        return 0;
    }
    if (m == WM_TIMER && w == 80 && shots) {   /* the USB devices menu is open: its picture */
        KillTimer(h, 80);
        shot_menu_open = 2;
        save_bmp("vmwin_menu_usb", h, 60);
        EndMenu();
        return 0;
    }
    if (m == WM_TIMER && w == 78) {   /* in the menu's loop (the tap's SC_KEYMENU, or full screen's pop-up) */
        KillTimer(h, 78);
        RECT c;
        GetClientRect(h, &c);
        loop_seen++;
        loop_bar = GetMenu(h) == vmw.bar;
        loop_in = vmw.in_loop;
        loop_same_client = c.right == loop_c0.right && c.bottom == loop_c0.bottom;
        if (shots && loop_phase == 1) save_bmp("vmwin_menu_keyboard", h, 0);
        if (loop_phase == 1 || loop_phase == 3) {   /* Esc leaves the menu (twice: a dropped menu first) */
            PostMessageW(h, WM_KEYDOWN, VK_ESCAPE, 1 | (0x01 << 16));
            PostMessageW(h, WM_KEYUP, VK_ESCAPE, 1 | (0x01 << 16) | (3u << 30));
            PostMessageW(h, WM_KEYDOWN, VK_ESCAPE, 1 | (0x01 << 16));
            PostMessageW(h, WM_KEYUP, VK_ESCAPE, 1 | (0x01 << 16) | (3u << 30));
        } else if (loop_phase == 2) {   /* the host key tapped again */
            PostMessageW(h, WM_KEYDOWN, VK_CONTROL, 1 | (0x1D << 16) | (1 << 24));
            PostMessageW(h, WM_KEYUP, VK_CONTROL, 1 | (0x1D << 16) | (1 << 24) | (3u << 30));
        }
        SetTimer(h, 79, 1500, NULL);   /* still in the loop then: it did not work; leave it anyway */
        return 0;
    }
    if (m == WM_TIMER && w == 79) {
        KillTimer(h, 79);
        if (vmw.in_loop) { loop_forced++; EndMenu(); }
        return 0;
    }
    if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) { guest_keys++; last_guest_vk = (int)w; return 0; }   /* "the guest" */
    if (m == WM_KEYUP || m == WM_SYSKEYUP) return 0;
    if (m == WM_PAINT || m == WM_PRINTCLIENT) {
        PAINTSTRUCT ps;
        HDC dc = m == WM_PAINT ? BeginPaint(h, &ps) : (HDC)w;
        RECT rc;
        GetClientRect(h, &rc);
        FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetTextColor(dc, RGB(170, 170, 170)); SetBkMode(dc, TRANSPARENT);
        TextOutW(dc, 8, 8, L"C:\\>_", 5);
        vmwin_paint(dc);
        if (m == WM_PAINT) EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void pump(void)
{
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
}
static void pump_wait(int ms)
{
    for (int i = 0; i < ms / 20; i++) { pump(); Sleep(20); }
    pump();
}
/* pump until cond holds, at most ms (a loaded machine is slower than 300 ms) */
#define PUMP_UNTIL(cond, ms) do { for (int pu_ = 0; pu_ < (ms) / 20 && !(cond); pu_++) { pump(); Sleep(20); } pump(); } while (0)
static void cmd(HWND h, int c) { SendMessageW(h, WM_COMMAND, VMW_ID(c), 0); pump(); }
static LPARAM kl(int sc, int ext, int up) { return 1 | (LPARAM)sc << 16 | (LPARAM)ext << 24 | (up ? (LPARAM)3 << 30 : 0); }
static void key(HWND h, int vk, int sc, int ext, int down)
{
    PostMessageW(h, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM)vk, kl(sc, ext, !down));
    pump();
}
/* One keyboard event through the -host-key win hook's logic (FG: the window in front); passed on, it
 * reaches the window as the keyboard's would. *TAKEN counts the hook's. */
static void llk(HWND h, int vk, int sc, DWORD flags, int fg, int *taken)
{
    KBDLLHOOKSTRUCT k;
    memset(&k, 0, sizeof k);
    k.vkCode = (DWORD)vk;
    k.scanCode = (DWORD)sc;
    k.flags = flags;
    if (vmw_ll_event(&k, fg)) ++*taken;
    else if (fg) PostMessageW(h, flags & LLKHF_UP ? WM_KEYUP : WM_KEYDOWN, (WPARAM)vk,
                              kl(sc, (flags & LLKHF_EXTENDED) != 0, (flags & LLKHF_UP) != 0));
    pump();
}
static void tap(HWND h) { key(h, VK_CONTROL, 0x1D, 1, 1); key(h, VK_CONTROL, 0x1D, 1, 0); }
static int csame(HWND h, const RECT *c0)
{
    RECT c;
    GetClientRect(h, &c);
    return c.right == c0->right && c.bottom == c0->bottom;
}
static int wheight(HWND h)
{
    RECT r;
    GetWindowRect(h, &r);
    return r.bottom - r.top;
}
static HWND make_window(int always)
{
    RECT wr = { 0, 0, 720, 400 };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, always);
    HWND h = CreateWindowW(L"vmwintest", L"bootdemo - vslop", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 20, 20,
                           wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
    closewin_init(h, CLOSE_ASK, &cops);
    vmwin_init(h, &ops, always ? UI_MENU_ALWAYS : UI_MENU_AUTO);
    char t[200];
    UiTitle ut;
    memset(&ut, 0, sizeof ut);
    ut.name = "bootdemo";
    ut.menu_hint = vmwin_hint();
    ui_title(&ut, t, sizeof t);
    SetWindowTextA(h, t);
    pump();
    return h;
}

/* The engine's capabilities (core/engine.h): with the HCS engine's table
 * Reset, snapshots, typing layouts and the CD are greyed, a chord for one
 * only says why, highlighting one says why, and what HCS can do still runs */
static void engine_tests(void)
{
    static EngineCaps hc;
    static VmwOps hops;
    EngineCfg ec = { ENGINE_HCS, GPU_PARTITION, GUEST_OS_WINDOWS };
    engine_caps(&ec, &hc);
    hops = ops;
    hops.caps = &hc;
    HWND h = make_window(1);
    vmwin_init(h, &hops, UI_MENU_ALWAYS);
    HMENU bar = GetMenu(h);
    for (int i = 0; i < 5; i++) SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, i), (LPARAM)i);
    CHECK(GetMenuState(bar, VMW_ID(VMC_RESET), MF_BYCOMMAND) & MF_GRAYED, "HCS: Reset greyed");
    CHECK(GetMenuState(bar, VMW_ID(VMC_SNAP_SAVE), MF_BYCOMMAND) & MF_GRAYED, "HCS: Save snapshot greyed");
    CHECK(GetMenuState(bar, VMW_ID(VMC_SAVESTATE), MF_BYCOMMAND) & MF_GRAYED, "HCS: Save state greyed");
    CHECK(GetMenuState(bar, VMW_ID(VMC_KBD_FI), MF_BYCOMMAND) & MF_GRAYED, "HCS: typing layout greyed");
    {
        wchar_t gw[200];
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)vmw_grow_menus[0], 0);
        CHECK(GetMenuItemCount(vmw_grow_menus[0]) == 1 && GetMenuStringW(vmw_grow_menus[0], 0, gw, 200, MF_BYPOSITION) &&
              wcsstr(gw, L"not with -engine hcs yet") && (GetMenuState(vmw_grow_menus[0], 0, MF_BYPOSITION) & MF_GRAYED), "HCS: Grow disk greyed, with why");
        CHECK(GetMenuState(bar, VMW_ID(VMC_CPUS), MF_BYCOMMAND) & MF_GRAYED, "HCS: CPUs greyed");
    }
    {
        CHECK(GetMenuState(bar, VMW_ID(VMC_MEMORY), MF_BYCOMMAND) & MF_GRAYED, "HCS: Memory greyed");
        wchar_t m1[360] = L"", m2[360] = L"";
        GetMenuStringW(bar, VMW_ID(VMC_MEMORY), m1, 360, MF_BYCOMMAND);
        CHECK(wcsstr(m1, L"Memory... (not with -engine hcs yet"), "HCS: Memory's item says why: %ls", m1);
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
        GetMenuStringW(bar, VMW_ID(VMC_MEMORY), m2, 360, MF_BYCOMMAND);
        CHECK(!wcscmp(m1, m2), "said once, however often the menu opens");
        GetMenuStringW(bar, VMW_ID(VMC_CD_INSERT), m1, 360, MF_BYCOMMAND);
        CHECK(wcsstr(m1, L"not with -engine hcs yet)") && !wcsstr(m1, L"guest tools disc"), "a long reason is cut: %ls", m1);
        GetMenuStringW(bar, VMW_ID(VMC_PAUSE), m1, 360, MF_BYCOMMAND);
        CHECK(!wcschr(m1, L'('), "an enabled item says nothing");
    }
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_LOCK), MF_BYCOMMAND) & MF_GRAYED), "HCS: Lock the guest enabled");
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_VIEW_FAST), MF_BYCOMMAND) & MF_GRAYED), "HCS: Fast view enabled");
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_PAUSE), MF_BYCOMMAND) & MF_GRAYED), "HCS: Pause enabled");
    static int saved[VMC_COUNT];
    memcpy(saved, ran, sizeof saved);   /* the commands run here are this test's own */
    int r0 = ran[VMC_RESET], p0 = ran[VMC_PAUSE], a0 = vmw.asked;
    note_text[0] = 0;
    cmd(h, VMC_RESET);
    CHECK(ran[VMC_RESET] == r0 && vmw.asked == a0 && strstr(note_text, "not available") && strstr(note_text, "reset"),
          "HCS: Reset's chord runs nothing, asks nothing, says why: %s", note_text);
    cmd(h, VMC_PAUSE);
    CHECK(ran[VMC_PAUSE] == p0 + 1, "HCS: Pause still runs");
    note_text[0] = 0;
    SendMessageW(h, WM_MENUSELECT, MAKEWPARAM(VMW_ID(VMC_SNAP_SAVE), MF_GRAYED), (LPARAM)GetSubMenu(bar, 0));
    CHECK(strstr(note_text, "GPU partition") != NULL, "HCS: highlighting Save snapshot says why: %s", note_text);
    note_text[0] = 0;
    SendMessageW(h, WM_MENUSELECT, MAKEWPARAM(VMW_ID(VMC_PAUSE), 0), (LPARAM)GetSubMenu(bar, 0));
    CHECK(note_text[0] == 0, "HCS: highlighting Pause says nothing");
    memcpy(ran, saved, sizeof saved);   /* (not ran[VMC_PAUSE] = p0: CodeQL's build-less C mode misreads it, cpp/overflow-buffer) */
    DestroyWindow(h);
    /* the native engine's table: Lock and the views greyed, Reset not */
    EngineCfg en = { ENGINE_NATIVE, GPU_NONE, GUEST_OS_WINDOWS };
    engine_caps(&en, &hc);
    h = make_window(1);
    vmwin_init(h, &hops, UI_MENU_ALWAYS);
    bar = GetMenu(h);
    for (int i = 0; i < 5; i++) SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, i), (LPARAM)i);
    CHECK(GetMenuState(bar, VMW_ID(VMC_VIEW_RDP), MF_BYCOMMAND) & MF_GRAYED, "native: Boot view greyed");
    CHECK(GetMenuState(bar, VMW_ID(VMC_LOCK), MF_BYCOMMAND) & MF_GRAYED, "native: Lock greyed");
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_RESET), MF_BYCOMMAND) & MF_GRAYED), "native: Reset enabled");
    DestroyWindow(h);
}

/* vslop's own dialog (no task dialog): note its default button, press WANT */
static HHOOK hook;
static int own_shown, own_defid, own_want;
static LRESULT CALLBACK cbt(int code, WPARAM w, LPARAM l)
{
    if (code == HCBT_ACTIVATE && own_want) {
        HWND d = (HWND)w;
        wchar_t cls[32], t[32];
        GetClassNameW(d, cls, 32);
        GetWindowTextW(d, t, 32);
        if (!wcscmp(cls, L"#32770") && !wcscmp(t, L"vslop") && GetDlgItem(d, IDCANCEL)) {
            own_shown++;
            own_defid = LOWORD(SendMessageW(d, DM_GETDEFID, 0, 0));
            PostMessageW(d, WM_COMMAND, MAKEWPARAM(own_want, BN_CLICKED), (LPARAM)GetDlgItem(d, own_want));
            own_want = 0;
        }
    }
    return CallNextHookEx(hook, code, w, l);
}

/* ---- Devices > USB devices (option B: no helper, no usbipd run from the
 * sandboxed VM process) */
/* the submenu as it opens: its items' texts (UTF-8, one per line) and states */
static int usb_open(HWND h, char *txt, size_t n, UINT *st, int max)
{
    HMENU u = vmw_usb_menus[0];
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)u, 0);
    int c = GetMenuItemCount(u), k = 0;
    (void)max;
    size_t o = 0;
    txt[0] = 0;
    for (int i = 0; i < c && k < max; i++) {
        UINT id = GetMenuItemID(u, i);
        if (id == (UINT)-1 || !id) continue;   /* a separator */
        wchar_t w[300];
        char a[600];
        GetMenuStringW(u, (UINT)i, w, 300, MF_BYPOSITION);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, a, sizeof a, NULL, NULL);
        st[k++] = GetMenuState(u, (UINT)i, MF_BYPOSITION);
        int wr = snprintf(txt + o, n - o, "%s\n", a);
        if (wr > 0 && (size_t)wr < n - o) o += (size_t)wr;
    }
    return k;
}
/* click item i of the submenu, wait for its work */
static void usb_click(HWND h, int i)
{
    int before = vmu.done;
    SendMessageW(h, WM_COMMAND, (WPARAM)(VMW_USB_ID0 + i), 0);
    if (!vmu.busy) return;   /* cancelled, or refused */
    PUMP_UNTIL(vmu.done != before, 20000);
}
/* Devices > Detach disk (0.6): filled from the state as it opens; a click is VMC_DISK_DETACH0 + port */
static void disk_tests(void)
{
    HWND h = make_window(0);
    HMENU d = vmw_disk_menus[0];
    CHECK(d != NULL, "Devices has a Detach disk submenu");
    st_ndisk = 0;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)d, 0);
    wchar_t w[200];
    CHECK(GetMenuItemCount(d) == 1 && GetMenuStringW(d, 0, w, 200, MF_BYPOSITION) && wcsstr(w, L"no disk") &&
          (GetMenuState(d, 0, MF_BYPOSITION) & MF_GRAYED), "no extra disk: one greyed line");
    st_ndisk = 2;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)d, 0);
    CHECK(GetMenuItemCount(d) == 2 && GetMenuStringW(d, 1, w, 200, MF_BYPOSITION) && !wcscmp(w, L"AHCI port 5: data \x00e4.img") &&
          GetMenuItemID(d, 0) == (UINT)VMW_ID(VMC_DISK_DETACH0 + 3), "two disks, by port and name (UTF-8)");
    int before = ran[VMC_DISK_DETACH0 + 5];
    SendMessageW(h, WM_COMMAND, (WPARAM)GetMenuItemID(d, 1), 0);
    CHECK(ran[VMC_DISK_DETACH0 + 5] == before + 1, "a click detaches the disk on that port");
    CHECK(vmw.bar && GetMenuState(vmw.bar, VMW_ID(VMC_DISK_ATTACH), MF_BYCOMMAND) != (UINT)-1, "Devices > Attach disk... is there");
    st_ndisk = 0;
    /* Machine > CPUs...: the item, then its dialog on a stand-in VM */
    before = ran[VMC_CPUS];
    SendMessageW(h, WM_COMMAND, VMW_ID(VMC_CPUS), 0);
    CHECK(ran[VMC_CPUS] == before + 1, "Machine > CPUs... runs its command");
    cpu_dialog_test(h);
    /* Devices > Grow disk */
    HMENU g = vmw_grow_menus[0];
    CHECK(g != NULL, "Devices has a Grow disk submenu");
    st_ngrow = 0;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)g, 0);
    CHECK(GetMenuItemCount(g) == 1 && (GetMenuState(g, 0, MF_BYPOSITION) & MF_GRAYED), "no disk: one greyed line");
    st_ngrow = 3;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)g, 0);
    CHECK(GetMenuItemCount(g) == 3 && GetMenuStringW(g, 0, w, 200, MF_BYPOSITION) && !wcscmp(w, L"R&&D \x00e4?.img (NVMe, 64.0 GB)..."),
          "a disk by name, & and control characters made harmless");
    CHECK(!(GetMenuState(g, 0, MF_BYPOSITION) & MF_GRAYED) && !(GetMenuState(g, 2, MF_BYPOSITION) & MF_GRAYED), "NVMe: can grow");
    CHECK(GetMenuStringW(g, 1, w, 200, MF_BYPOSITION) && wcsstr(w, L"only while the VM is off") && (GetMenuState(g, 1, MF_BYPOSITION) & MF_GRAYED),
          "SATA: greyed, with why");
    before = ran[VMC_DISK_GROW0 + 2];
    SendMessageW(h, WM_COMMAND, (WPARAM)GetMenuItemID(g, 2), 0);
    CHECK(ran[VMC_DISK_GROW0 + 2] == before + 1 && ran[VMC_DISK_GROW0] == 0, "a click grows that disk");
    st_crashed = 1;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)g, 0);
    CHECK(GetMenuState(g, 0, MF_BYPOSITION) & MF_GRAYED, "a crashed machine: greyed");
    st_crashed = st_ngrow = 0;
    /* Machine > Memory...: the item, then its dialog */
    before = ran[VMC_MEMORY];
    SendMessageW(h, WM_COMMAND, (WPARAM)VMW_ID(VMC_MEMORY), 0);
    CHECK(ran[VMC_MEMORY] == before + 1, "a click runs it");
    mem_dialog_test(h);
    DestroyWindow(h);
}
/* Devices > Monitors: monitors 2..N ticked while connected, a click
 * toggles through VmwOps.cmd (VMC_MONITOR0 + K); one monitor: a greyed line */
static void monitor_menu_tests(void)
{
    HWND h = make_window(0);
    HMENU d = vmw_mon_menus[0];
    CHECK(d != NULL, "Devices has a Monitors submenu");
    wchar_t w[200];
    st_monitors = 1;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)d, 0);
    CHECK(GetMenuItemCount(d) == 2 && GetMenuStringW(d, 1, w, 200, MF_BYPOSITION) && wcsstr(w, L"-monitors") &&
          (GetMenuState(d, 1, MF_BYPOSITION) & MF_GRAYED), "one monitor: monitor 1 and a greyed line");
    st_monitors = 3; st_mon_on[1] = 0; st_mon_on[2] = 1;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)d, 0);
    CHECK(GetMenuItemCount(d) == 3, "three monitors: three items (%d)", GetMenuItemCount(d));
    CHECK((GetMenuState(d, 0, MF_BYPOSITION) & (MF_GRAYED | MF_CHECKED)) == (MF_GRAYED | MF_CHECKED), "monitor 1: ticked, greyed");
    CHECK(GetMenuItemID(d, 1) == (UINT)VMW_ID(VMC_MONITOR0 + 1) && !(GetMenuState(d, 1, MF_BYPOSITION) & MF_CHECKED) &&
          GetMenuStringW(d, 1, w, 200, MF_BYPOSITION) && !wcscmp(w, L"Monitor &2"), "monitor 2: disconnected, not ticked");
    CHECK(GetMenuItemID(d, 2) == (UINT)VMW_ID(VMC_MONITOR0 + 2) && (GetMenuState(d, 2, MF_BYPOSITION) & MF_CHECKED),
          "monitor 3: connected, ticked");
    int before = ran[VMC_MONITOR0 + 1];
    SendMessageW(h, WM_COMMAND, (WPARAM)GetMenuItemID(d, 1), 0);
    CHECK(ran[VMC_MONITOR0 + 1] == before + 1, "a click on monitor 2 runs its command");
    /* the pop-up (host key + Home) has the same submenu */
    HMENU pm = CreatePopupMenu();
    vmwin_build(pm, 0);
    CHECK(vmw_mon_menus[1] != NULL && vmw_mon_menus[1] != d, "the host key's pop-up menu has Devices > Monitors too");
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)vmw_mon_menus[1], 0);
    CHECK(GetMenuItemCount(vmw_mon_menus[1]) == 3, "... filled the same way");
    DestroyMenu(pm);
    st_monitors = 1; st_mon_on[1] = 1;
    DestroyWindow(h);
}

/* ---- moving the window (vmw_move_msg()) */
static int mv_seen, mv_active;
static RECT mv_in_loop;
static LRESULT CALLBACK mv_wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_TIMER && w == 81) {   /* inside the keyboard move loop: where is the window now? */
        KillTimer(h, 81);
        mv_seen++;
        mv_active = (int)vmw_mv.active;
        GetWindowRect(h, &mv_in_loop);
        PostMessageW(h, WM_KEYDOWN, VK_RETURN, 1 | (0x1C << 16));   /* ends the loop */
        return 0;
    }
    return wp(h, m, w, l);
}
static void move_tests(void)
{
    HWND h = make_window(0);
    SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)mv_wp);
    RECT r0, r;
    GetWindowRect(h, &r0);
    /* the messages one by one, as Windows' loop sends them */
    SendMessageW(h, WM_ENTERSIZEMOVE, 0, 0);
    CHECK(vmw_mv.active == 1, "WM_ENTERSIZEMOVE: in the loop (%ld)", (long)vmw_mv.active);
    RECT want = { r0.left + 40, r0.top + 30, r0.right + 40, r0.bottom + 30 };
    SendMessageW(h, WM_MOVING, WMSZ_LEFT, (LPARAM)&want);
    GetWindowRect(h, &r);
    CHECK(r.left == want.left && r.top == want.top && r.right - r.left == r0.right - r0.left &&
          r.bottom - r.top == r0.bottom - r0.top, "WM_MOVING moves the window at once, same size (%ld,%ld)",
          (long)r.left, (long)r.top);
    unsigned applied = vmw_mv.applied;
    SendMessageW(h, WM_MOVING, WMSZ_LEFT, (LPARAM)&want);
    CHECK(vmw_mv.applied == applied && vmw_mv.moving == 2, "a WM_MOVING to where it is already moves nothing");
    SendMessageW(h, WM_EXITSIZEMOVE, 0, 0);
    CHECK(vmw_mv.active == 0, "WM_EXITSIZEMOVE: out of the loop");
    SendMessageW(h, WM_EXITSIZEMOVE, 0, 0);
    CHECK(vmw_mv.active == 0, "a second WM_EXITSIZEMOVE does not go below zero");
    /* WM_WINDOWPOSCHANGING is not overridden: a move and a resize land where asked */
    SetWindowPos(h, NULL, 60, 50, 700, 420, SWP_NOZORDER | SWP_NOACTIVATE);
    GetWindowRect(h, &r);
    CHECK(r.left == 60 && r.top == 50 && r.right - r.left == 700 && r.bottom - r.top == 420,
          "SetWindowPos lands where asked (%ld,%ld %ldx%ld)", (long)r.left, (long)r.top,
          (long)(r.right - r.left), (long)(r.bottom - r.top));
    /* Windows' own loop (SC_MOVE from the keyboard: arrows, then Enter from
     * a timer inside it): it runs and returns (nothing here blocks it), is
     * flagged while it runs, and the place inside it is the place after it.
     * (Wine's loop moves the window live either way, so this cannot show
     * the owner's Windows 11 case; the WM_MOVING checks above do.) */
    GetWindowRect(h, &r0);
    mv_seen = 0;
    for (int i = 0; i < 4; i++) PostMessageW(h, WM_KEYDOWN, VK_RIGHT, 1 | (0x4D << 16) | (1 << 24));
    SetTimer(h, 81, 400, NULL);
    SendMessageW(h, WM_SYSCOMMAND, SC_MOVE, 0);   /* returns when the loop ends */
    pump();
    KillTimer(h, 81);
    GetWindowRect(h, &r);
    if (!mv_seen) {   /* Wine without its virtual desktop: the X window manager moves windows, no loop here */
        printf("note: SC_MOVE ran no move loop here (a window manager's move); its checks skipped\n");
    } else {
        CHECK(mv_seen == 1 && mv_active == 1, "SC_MOVE: the loop was flagged (seen %d, active %d)", mv_seen, mv_active);
        CHECK(r.left == mv_in_loop.left && r.top == mv_in_loop.top && vmw_mv.active == 0,
              "SC_MOVE: the place inside the loop is kept at its end (%ld,%ld / %ld,%ld), out of the loop",
              (long)mv_in_loop.left, (long)mv_in_loop.top, (long)r.left, (long)r.top);
    }
    DestroyWindow(h);
    pump();
}

/* Devices > Network cable (0.7.0): one item per card, ticked while its
 * cable is in; a click is VMC_NET_CABLE0 + card; the pop-up has it too */
static void net_tests(void)
{
    HWND h = make_window(0);
    HMENU c = vmw_net_menus[0];
    CHECK(c != NULL, "Devices has a Network cable submenu");
    st_ncard = 0;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)c, 0);
    wchar_t w[200];
    CHECK(GetMenuItemCount(c) == 1 && GetMenuStringW(c, 0, w, 200, MF_BYPOSITION) && wcsstr(w, L"no network card") &&
          (GetMenuState(c, 0, MF_BYPOSITION) & MF_GRAYED), "no card: one greyed line");
    st_ncard = 2; st_card_up[0] = 1; st_card_up[1] = 0;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)c, 0);
    CHECK(GetMenuItemCount(c) == 2, "two cards, two items (%d)", GetMenuItemCount(c));
    CHECK(GetMenuStringW(c, 0, w, 200, MF_BYPOSITION) && !wcscmp(w, L"Card &1 (e1000e, NAT)"), "card 1 named: %ls", w);
    CHECK(GetMenuStringW(c, 1, w, 200, MF_BYPOSITION) && !wcscmp(w, L"Card &2 (virtio-net, bridged to tap0)"), "card 2 named: %ls", w);
    CHECK((GetMenuState(c, 0, MF_BYPOSITION) & MF_CHECKED) && !(GetMenuState(c, 1, MF_BYPOSITION) & MF_CHECKED),
          "ticked while the cable is in");
    CHECK(GetMenuItemID(c, 1) == (UINT)VMW_ID(VMC_NET_CABLE0 + 1), "card 2's item is VMC_NET_CABLE0 + 1");
    int before = ran[VMC_NET_CABLE0 + 1];
    SendMessageW(h, WM_COMMAND, (WPARAM)GetMenuItemID(c, 1), 0);
    CHECK(ran[VMC_NET_CABLE0 + 1] == before + 1, "a click toggles that card's cable");
    st_crashed = 1;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)c, 0);
    CHECK(GetMenuState(c, 0, MF_BYPOSITION) & MF_GRAYED, "greyed while crashed");
    st_crashed = 0;
    /* the host key's pop-up menu (Right Ctrl+Home) is built the same way: its Devices has the submenu too */
    HMENU pop = CreatePopupMenu();
    vmwin_build(pop, 0);
    CHECK(vmw_net_menus[1] != NULL && vmw_net_menus[1] != c, "the pop-up has its own Network cable submenu");
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)vmw_net_menus[1], 0);
    CHECK(GetMenuItemCount(vmw_net_menus[1]) == 2 && GetMenuItemID(vmw_net_menus[1], 0) == (UINT)VMW_ID(VMC_NET_CABLE0),
          "the pop-up's submenu fills the same way");
    DestroyMenu(pop);
    st_ncard = 0;
    DestroyWindow(h);
}
/* one key to vmw_hover_event(), and what it posted for the guest ("38+ " a key-down, "38- " a key-up) */
static char hov_log[200];
static int hov_n;
static int hov(HWND h, DWORD vk, DWORD sc, DWORD fl, int start)
{
    KBDLLHOOKSTRUCT k = { vk, sc, fl, 0, 0 };
    int r = vmw_hover_event(h, &k, start);
    MSG m;
    while (PeekMessageW(&m, h, VMW_MSG_HOVER, VMW_MSG_HOVER, PM_REMOVE)) {
        size_t o = strlen(hov_log);
        snprintf(hov_log + o, sizeof hov_log - o, "%02X%c ", (unsigned)(m.wParam & 0xFF), m.wParam & 0x200 ? '+' : '-');
        hov_n++;
    }
    return r;
}
static void usb_shot(HWND d)
{
    vmu_test_shot = NULL;   /* the first list only */
    RedrawWindow(d, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN | RDW_FRAME);
    pump_wait(300);
    save_bmp("vmwin_usb_list", d, 0);
}
static void usb_tests(void)
{
    vmu_test_dialog = 1;
    if (shots) vmu_test_shot = usb_shot;
    HWND h = make_window(0);
    char txt[4000];
    UINT st[VMW_USB_N + 1];
    int n = usb_open(h, txt, sizeof txt, st, VMW_USB_N);
    CHECK(n == 3 && strstr(txt, "Attach a shared device...") && strstr(txt, "Detach a device...") &&
          strstr(txt, "Share a device / install usbipd-win...") && !(st[0] & MF_GRAYED) && !(st[1] & MF_GRAYED) &&
          !(st[2] & MF_GRAYED), "USB menu: the fixed items (attach, detach, instructions):\n%s", txt);
    if (shots) {   /* a picture: the menu as it drops from the window's top-left corner */
        RECT wr;
        GetWindowRect(h, &wr);
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        SetTimer(h, 80, 700, NULL);
        TrackPopupMenu(vmw_usb_menus[0], TPM_LEFTALIGN | TPM_TOPALIGN, wr.left + 20, wr.top + 40, 0, h, NULL);
        pump();
        CHECK(shot_menu_open == 2, "the USB devices menu opened (picture taken)");
    }
    /* attach: the list of shared devices; the chosen one's bus ID goes to usb_plug */
    vmu_test_pick = 0;
    usb_click(h, 0);
    CHECK(wcsstr(vmu_test_list, L"Settings > USB devices") && wcsstr(vmu_test_list, L"\nSanDisk & Co (0781:5581)  -  1-4\n") &&
          wcsstr(vmu_test_list, L"1-7") && !wcschr(vmu_test_list, 0x1b), "USB list: names and bus IDs, cleaned: %ls", vmu_test_list);
    CHECK(plugs == 1 && plug_attach && !strcmp(plug_busid, "1-4") && strstr(note_text, "attached 1-4") &&
          !strchr(note_text, 0x1b) && !strchr(note_text, 0x07), "USB menu: Attach 1-4 from the list, the note cleaned: %s", note_text);
    /* it is here now: the attach list says so and does not take it again; the detach list has only it */
    strcpy(usb_here_ids[0], "1-4");
    n = plugs;
    usb_click(h, 0);
    CHECK(plugs == n && wcsstr(vmu_test_list, L"1-4  -  attached to this VM"), "USB list: one that is here: %ls", vmu_test_list);
    usb_click(h, 1);
    CHECK(plugs == 2 && !plug_attach && !strcmp(plug_busid, "1-4") && strstr(note_text, "detached 1-4") &&
          !wcsstr(vmu_test_list, L"1-7"), "USB menu: Detach 1-4: %s / %ls", note_text, vmu_test_list);
    usb_here_ids[0][0] = 0;
    n = plugs;
    usb_click(h, 1);
    CHECK(plugs == n && wcsstr(vmu_test_list, L"has no USB device"), "USB list: nothing to detach: %ls", vmu_test_list);
    /* a bad bus ID from the service: refused before any work */
    vmu_test_pick = 2;
    usb_click(h, 0);
    CHECK(plugs == n && strstr(note_text, "malformed"), "USB menu: a bad bus ID is refused: %s", note_text);
    vmu_test_pick = -2;
    usb_click(h, 0);
    CHECK(plugs == n, "USB menu: Cancel on the list: nothing runs");
    /* no service: the reason, cleaned, in the dialog */
    list_fail = 1; vmu_test_pick = 0;
    usb_click(h, 0);
    CHECK(plugs == n && wcsstr(vmu_test_list, L"Cannot list the shared devices: no USB/IP server answers") && !wcschr(vmu_test_list, 0x1b),
          "USB list: no service: %ls", vmu_test_list);
    list_fail = 0;
    /* a failing attach: the reason cleaned, in a box, with the manual share steps appended */
    vmu_test_pick = 1;
    plug_fail = 1;
    int b0 = boxes;
    usb_click(h, 0);
    CHECK(boxes == b0 + 1 && strstr(note_text, "no USB/IP server answers") && !strchr(note_text, 0x1b) &&
          !wcschr(box_text, 0x1b) && wcsstr(box_text, L"usbipd bind --busid 1-7") && wcsstr(box_text, L"vslop-manager"),
          "USB menu: a failed attach is shown cleaned, with the share steps: %s / %ls", note_text, box_text);
    plug_fail = 0;
    /* the instructions item: a box with the manual steps at once, no worker */
    b0 = boxes; n = vmu.done;
    SendMessageW(h, WM_COMMAND, (WPARAM)(VMW_USB_ID0 + 2), 0);
    pump_wait(150);
    CHECK(boxes == b0 + 1 && vmu.done == n && wcsstr(box_text, L"usbipd bind --busid BUSID") &&
          wcsstr(box_text, L"" MGR_USBIPD_WINGET) && wcsstr(box_text, L"" MGR_USBIPD_URL) &&
          wcsstr(box_text, L"Settings > USB devices"), "USB menu: the instructions box (manager, bind, winget, page): %ls", box_text);
    /* while a click's work runs, the menu shows one greyed line and takes nothing else */
    vmu.busy = 1; snprintf(vmu.what, sizeof vmu.what, "attaching 9-9");
    n = usb_open(h, txt, sizeof txt, st, VMW_USB_N);
    CHECK(n == 1 && strstr(txt, "Working: attaching 9-9") && (st[0] & MF_GRAYED), "USB menu while working: %s", txt);
    vmu.busy = 0;
    /* no USB controller */
    st_usb = 0;
    n = usb_open(h, txt, sizeof txt, st, VMW_USB_N);
    CHECK(n == 1 && strstr(txt, "no USB controller") && (st[0] & MF_GRAYED), "USB menu, no USB controller:\n%s", txt);
    st_usb = 1;
    DestroyWindow(h);
    pump();
    vmu_test_dialog = 0;
}

/* ---- AltGr: a window that filters its keys as vslop.c's does; "the guest" is ag_seen */
#define AG_TIMER 4
static UiAltGr ag_g;
static int ag_replay;
static char ag_seen[200];
static void ag_note(const char *t)
{
    size_t l = strlen(ag_seen);
    snprintf(ag_seen + l, sizeof ag_seen - l, "%s%s", l ? " " : "", t);
}
static LRESULT CALLBACK ag_wp(HWND h, UINT m, WPARAM w, LPARAM l);
static void ag_send(HWND h, const UiAltGrKey *k, int n)
{
    ag_replay++;
    for (int i = 0; i < n; i++) ag_wp(h, k[i].msg, (WPARAM)k[i].wp, (LPARAM)k[i].lp);
    ag_replay--;
}
static DWORD ag_time;   /* the message time the next key is handled with (posted ones: their own) */
static LRESULT CALLBACK ag_wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (altgr_win_is_key(m) && !ag_replay) {
        UiAltGrKey out[2];
        ag_send(h, out, altgr_win_key(&ag_g, h, m, w, l, ag_time ? ag_time : (DWORD)GetMessageTime(), AG_TIMER, out));
        return 0;
    }
    if (m == WM_TIMER && !ag_replay) {
        UiAltGrKey k;
        int n = 0;
        if (altgr_win_timer(&ag_g, h, w, AG_TIMER, &k, &n)) { ag_send(h, &k, n); return 0; }
    }
    if (m == WM_LBUTTONDOWN) {
        UiAltGrKey k;
        ag_send(h, &k, altgr_win_flush(&ag_g, h, AG_TIMER, &k));
        ag_note("click");
        return 0;
    }
    if (altgr_win_is_key(m)) {
        char t[16];
        int sc = (int)((l >> 16) & 0xFF), ext = (int)((l >> 24) & 1);
        int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
        snprintf(t, sizeof t, "%s%s%c", ext ? "E0" : "", sc == 0x1D ? "1D" : sc == 0x38 ? "38" : "k", down ? '+' : '-');
        ag_note(t);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
/* KEY sent to the window as at message time T (0: now) */
static void ag_key(HWND h, int vk, int sc, int ext, int down, DWORD t)
{
    ag_time = t;
    SendMessageW(h, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM)vk, kl(sc, ext, !down));
    ag_time = 0;
}
#define AG_CHECK(want, what) do { CHECK(!strcmp(ag_seen, want), "altgr %s: guest saw \"%s\", want \"%s\"", what, ag_seen, want); \
                                   ag_seen[0] = 0; } while (0)
static void altgr_tests(void)
{
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = ag_wp;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"vmwinaltgr";
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"vmwinaltgr", L"altgr", WS_OVERLAPPEDWINDOW, 0, 0, 200, 100, NULL, NULL, wc.hInstance, NULL);
    pump();
    ag_seen[0] = 0;
    /* right Alt already queued behind the left Ctrl, with its time: the Ctrl dropped */
    PostMessageW(h, WM_KEYDOWN, VK_MENU, kl(0x38, 1, 0));
    MSG q;
    CHECK(PeekMessageW(&q, h, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE), "altgr: right Alt queued");
    ag_key(h, VK_CONTROL, 0x1D, 0, 1, q.time);
    CHECK(!ag_g.pending, "altgr: queued right Alt - not held back");
    pump();   /* the right Alt itself */
    ag_key(h, 'Q', 0x10, 0, 1, 0); ag_key(h, 'Q', 0x10, 0, 0, 0);
    PostMessageW(h, WM_KEYUP, VK_MENU, kl(0x38, 1, 1));
    CHECK(PeekMessageW(&q, h, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE), "altgr: right Alt's key-up queued");
    ag_key(h, VK_CONTROL, 0x1D, 0, 0, q.time);
    pump();
    AG_CHECK("E038+ k+ k- E038-", "right Alt queued");
    /* nothing queued yet (a low-level hook in between): held back, then dropped by its right Alt */
    ag_key(h, VK_CONTROL, 0x1D, 0, 1, 5000);
    CHECK(ag_g.pending, "altgr: held back");
    ag_key(h, VK_MENU, 0x38, 1, 1, 5000);
    ag_key(h, '7', 0x08, 0, 1, 5050); ag_key(h, '7', 0x08, 0, 0, 5080);
    ag_key(h, VK_CONTROL, 0x1D, 0, 0, 5100); ag_key(h, VK_MENU, 0x38, 1, 0, 5100);
    pump_wait(120);   /* no timer left to send anything */
    AG_CHECK("E038+ k+ k- E038-", "hook in between");
    /* a lone left Ctrl: the timer sends it, and its key-up then goes too */
    ag_key(h, VK_CONTROL, 0x1D, 0, 1, 6000);
    AG_CHECK("", "not yet");
    PUMP_UNTIL(!ag_g.pending, 2000);
    ag_key(h, VK_CONTROL, 0x1D, 0, 0, 6900);
    AG_CHECK("1D+ 1D-", "timer");
    /* Ctrl+click: the Ctrl first */
    ag_key(h, VK_CONTROL, 0x1D, 0, 1, 7000);
    SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, 0);
    ag_key(h, VK_CONTROL, 0x1D, 0, 0, 7200);
    AG_CHECK("1D+ click 1D-", "Ctrl+click");
    /* another key queued behind the left Ctrl: sent at once */
    PostMessageW(h, WM_KEYDOWN, 'C', kl(0x2E, 0, 0));
    ag_key(h, VK_CONTROL, 0x1D, 0, 1, 8000);
    CHECK(!ag_g.pending, "altgr: C queued - not held back");
    pump();
    ag_key(h, 'C', 0x2E, 0, 0, 8100); ag_key(h, VK_CONTROL, 0x1D, 0, 0, 8200);
    AG_CHECK("1D+ k+ k- 1D-", "Ctrl+C");
    DestroyWindow(h);
}

int main(int argc, char **argv)
{
    shots = argc > 1 ? argv[1] : NULL;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wp;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"vmwintest";
    RegisterClassW(&wc);
    hook = SetWindowsHookExW(WH_CBT, cbt, NULL, GetCurrentThreadId());
    vmw.msgbox = st_box;
    vmw.no_keystate = 1;
    HWND h = make_window(0);   /* -menu auto, the default */

    /* the menu bar, hidden: Machine, Input, Devices, View, Help and the host-key note */
    HMENU bar = vmw.bar;
    CHECK(!GetMenu(h) && vmwin_hint(), "-menu auto: no menu bar at start, the title's hint on");
    {
        char t[200];
        GetWindowTextA(h, t, sizeof t);
        CHECK(!strcmp(t, "bootdemo - vslop " VSLOP_VERSION " - Right Ctrl: menu"), "title: %s", t);
    }
    CHECK(bar && GetMenuItemCount(bar) == 6, "menu bar with 6 items (%d)", bar ? GetMenuItemCount(bar) : -1);
    wchar_t t[128];
    GetMenuStringW(bar, 0, t, 128, MF_BYPOSITION);
    CHECK(!wcscmp(t, L"&Machine"), "first menu: %ls", t);
    GetMenuStringW(bar, 4, t, 128, MF_BYPOSITION);
    CHECK(!wcscmp(t, L"&Help"), "fifth menu: %ls", t);
    GetMenuStringW(bar, VMW_ID(VMC_RESET), t, 128, MF_BYCOMMAND);
    CHECK(!wcscmp(t, L"&Reset...\tRight Ctrl+R"), "reset item: %ls", t);
    GetMenuStringW(bar, VMW_ID(VMC_POWEROFF), t, 128, MF_BYCOMMAND);
    CHECK(!wcscmp(t, L"Power &off..."), "power off item, no shortcut: %ls", t);
    CHECK(GetMenuState(bar, VMW_ID_HOSTKEY, MF_BYCOMMAND) & MF_GRAYED, "host-key note not clickable");

    /* checks and greyed items follow the state */
    st_paused = 1; st_agent = 0;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
    CHECK(GetMenuState(bar, VMW_ID(VMC_PAUSE), MF_BYCOMMAND) & MF_CHECKED, "Pause checked while paused");
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
    CHECK(GetMenuState(bar, VMW_ID(VMC_SEND_FILES), MF_BYCOMMAND) & MF_GRAYED, "no agent: Send files greyed");
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 3), 3);
    CHECK(GetMenuState(bar, VMW_ID(VMC_SEAMLESS), MF_BYCOMMAND) & MF_GRAYED, "no agent: View > Seamless mode greyed");
    st_paused = 0; st_agent = 1;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_PAUSE), MF_BYCOMMAND) & MF_CHECKED), "Pause unchecked when running");
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_SEND_FILES), MF_BYCOMMAND) & MF_GRAYED), "agent: Send files there");
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 3), 3);
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_SEAMLESS), MF_BYCOMMAND) & MF_GRAYED), "an agent that reports windows: Seamless mode there");
    {
        wchar_t st[160];
        GetMenuStringW(bar, VMW_ID(VMC_SEAMLESS), st, 160, MF_BYCOMMAND);
        CHECK(wcsstr(st, L"Sea&mless mode") && wcsstr(st, L"+S"), "Seamless mode shows its host key: %ls", st);
    }
    /* Devices > Guest Tools CD (a tick) / Eject CD: greyed, saying why, without a CD drive */
    {
        wchar_t ct[160];
        GetMenuStringW(bar, VMW_ID(VMC_CD_TOOLS), ct, 160, MF_BYCOMMAND);
        CHECK(!wcscmp(ct, L"&Guest Tools CD\tRight Ctrl+D"), "tools CD item: %ls", ct);
        CHECK(!(GetMenuState(bar, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND) & MF_GRAYED) &&
              !(GetMenuState(bar, VMW_ID(VMC_CD_EJECT), MF_BYCOMMAND) & MF_GRAYED) &&
              !(GetMenuState(bar, VMW_ID(VMC_CD_INSERT), MF_BYCOMMAND) & MF_GRAYED), "CD drive: Insert disc/tools, Eject there");
        GetMenuStringW(bar, VMW_ID(VMC_CD_INSERT), ct, 160, MF_BYCOMMAND);
        CHECK(!wcscmp(ct, L"&Insert disc..."), "Insert disc item (0.7): %ls", ct);
        st_cdrom = 0;
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        GetMenuStringW(bar, VMW_ID(VMC_CD_TOOLS), ct, 160, MF_BYCOMMAND);
        CHECK((GetMenuState(bar, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND) & MF_GRAYED) &&
              (GetMenuState(bar, VMW_ID(VMC_CD_EJECT), MF_BYCOMMAND) & MF_GRAYED) &&
              (GetMenuState(bar, VMW_ID(VMC_CD_INSERT), MF_BYCOMMAND) & MF_GRAYED) && wcsstr(ct, L"no CD drive"),
              "no CD drive: greyed, says why (%ls)", ct);
        st_tools = st_tools_next = 1;   /* -engine hcs: no disc changes while it runs, but the switch for the next start works */
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        GetMenuStringW(bar, VMW_ID(VMC_CD_TOOLS), ct, 160, MF_BYCOMMAND);
        UINT ts = GetMenuState(bar, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND);
        CHECK(!(ts & MF_GRAYED) && (ts & MF_CHECKED) && wcsstr(ct, L"next start"), "for the next start: ticked, enabled (%ls)", ct);
        st_tools = st_tools_next = 0;
        st_cdrom = 1;
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        CHECK(!(GetMenuState(bar, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND) & MF_CHECKED), "the disc is out: no tick");
        CHECK(!(GetMenuState(bar, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND) & MF_GRAYED), "CD drive again: enabled");
        int b0 = ran[VMC_CD_TOOLS], b1 = ran[VMC_CD_EJECT], b2 = ran[VMC_CD_INSERT];
        cmd(h, VMC_CD_TOOLS);
        cmd(h, VMC_CD_EJECT);
        cmd(h, VMC_CD_INSERT);
        CHECK(ran[VMC_CD_TOOLS] == b0 + 1 && ran[VMC_CD_EJECT] == b1 + 1 && ran[VMC_CD_INSERT] == b2 + 1, "Insert disc/tools, Eject CD routed");
        ran[VMC_CD_TOOLS] = b0; ran[VMC_CD_EJECT] = b1; ran[VMC_CD_INSERT] = b2;   /* the "unknown ids" count below is the plain list's */
    }
    /* Devices > Microphone (0.7): ticked when on, greyed saying why without a sound card */
    {
        wchar_t mt[160];
        st_audio = 1; st_mic = 0;
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        UINT ms = GetMenuState(bar, VMW_ID(VMC_MIC), MF_BYCOMMAND);
        GetMenuStringW(bar, VMW_ID(VMC_MIC), mt, 160, MF_BYCOMMAND);
        CHECK(ms != (UINT)-1 && !(ms & MF_GRAYED) && !(ms & MF_CHECKED) && !wcscmp(mt, L"&Microphone"), "microphone off: unticked (%ls)", mt);
        st_mic = 1;
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        ms = GetMenuState(bar, VMW_ID(VMC_MIC), MF_BYCOMMAND);
        GetMenuStringW(bar, VMW_ID(VMC_MIC), mt, 160, MF_BYCOMMAND);
        CHECK((ms & MF_CHECKED) && !(ms & MF_GRAYED) && wcsstr(mt, L"on: the guest hears"), "microphone on: ticked, says so (%ls)", mt);
        st_audio = 0;
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        ms = GetMenuState(bar, VMW_ID(VMC_MIC), MF_BYCOMMAND);
        GetMenuStringW(bar, VMW_ID(VMC_MIC), mt, 160, MF_BYCOMMAND);
        CHECK((ms & MF_GRAYED) && !(ms & MF_CHECKED) && wcsstr(mt, L"no sound card"), "no sound card: greyed, unticked, says why (%ls)", mt);
        st_audio = 1; st_mic = 0;
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
        int m0 = ran[VMC_MIC];
        cmd(h, VMC_MIC);
        CHECK(ran[VMC_MIC] == m0 + 1, "Microphone routed");
        ran[VMC_MIC] = m0;
    }

    /* WM_COMMAND -> the command, for every command vslop.c carries out */
    static const int plain[] = { VMC_PAUSE, VMC_POWER_BUTTON, VMC_SNAP_SAVE, VMC_SNAP_LOAD, VMC_CAD, VMC_PASTE,
                                 VMC_KBD_US, VMC_KBD_FI, VMC_KBD_TOGGLE, VMC_RELEASE_MOUSE, VMC_RECEIVED,
                                 VMC_SEND_FILES, VMC_FIT, VMC_SCREENSHOT, VMC_WEBSITE, VMC_SEAMLESS };
    for (unsigned i = 0; i < sizeof plain / sizeof plain[0]; i++) {
        int before = ran[plain[i]];
        cmd(h, plain[i]);
        CHECK(ran[plain[i]] == before + 1, "command %d routed", plain[i]);
    }
    CHECK(vmw.asked == 0, "none of those asked");
    SendMessageW(h, WM_COMMAND, VMW_ID(VMC_COUNT), 0);
    SendMessageW(h, WM_COMMAND, 0x1234, 0);
    int total = 0;
    for (int i = 0; i < VMC_COUNT; i++) total += ran[i];
    CHECK(total == (int)(sizeof plain / sizeof plain[0]), "unknown ids: nothing");

    /* Reset and Power off ask: the task dialog's Cancel keeps running, its button runs */
    vmw.test_click = IDCANCEL;
    cmd(h, VMC_RESET);
    CHECK(vmw.asked == 1 && ran[VMC_RESET] == 0, "reset, Cancel: not reset");
    vmw.test_click = VMW_OK;
    cmd(h, VMC_RESET);
    CHECK(vmw.asked == 2 && ran[VMC_RESET] == 1, "reset, Reset: reset");
    st_crashed = 1;
    cmd(h, VMC_RESET);
    CHECK(vmw.asked == 3 && ran[VMC_RESET] == 2, "crashed: asks too");
    st_crashed = 0;
    vmw.test_click = IDCANCEL;
    cmd(h, VMC_POWEROFF);
    CHECK(ran[VMC_POWEROFF] == 0, "power off, Cancel");
    vmw.test_click = VMW_OK;
    cmd(h, VMC_POWEROFF);
    CHECK(ran[VMC_POWEROFF] == 1, "power off, Turn off");
    /* without the task dialog: vslop's own, Cancel the default */
    vmw.test_click = 0;
    vmw.no_taskdialog = 1;
    own_want = IDCANCEL;
    cmd(h, VMC_RESET);
    CHECK(own_shown == 1 && own_defid == IDCANCEL && ran[VMC_RESET] == 2, "own dialog: Cancel default (%d), not reset", own_defid);
    own_want = VMW_OK;
    cmd(h, VMC_RESET);
    CHECK(own_shown == 2 && ran[VMC_RESET] == 3, "own dialog: Reset");
    vmw.no_taskdialog = 0;

    /* the host key: Right Ctrl (E0 1D) + R asks to reset; neither reaches the guest */
    guest_keys = 0;
    vmw.test_click = IDCANCEL;
    int asked = vmw.asked;
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'R', 0x13, 0, 1);
    key(h, 'R', 0x13, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(vmw.asked == asked + 1 && ran[VMC_RESET] == 3 && guest_keys == 0, "Right Ctrl+R: asks, guest saw nothing (%d)", guest_keys);
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'P', 0x19, 0, 1);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    key(h, 'P', 0x19, 0, 0);
    CHECK(ran[VMC_PAUSE] == 2 && guest_keys == 0, "Right Ctrl+P pauses");
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, VK_DELETE, 0x53, 1, 1);
    key(h, VK_DELETE, 0x53, 1, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(ran[VMC_CAD] == 2 && guest_keys == 0, "Right Ctrl+Del: Ctrl+Alt+Del");
    CHECK(!GetMenu(h), "the chords did not show the menu bar");
    int rel = ran[VMC_RELEASE_MOUSE];
    vmw.no_menuloop = 1;
    tap(h);
    CHECK(ran[VMC_RELEASE_MOUSE] == rel + 1 && GetMenu(h) == bar, "Right Ctrl alone releases the mouse and shows the bar");
    tap(h);
    CHECK(ran[VMC_RELEASE_MOUSE] == rel + 2 && !GetMenu(h), "tapped again: the bar hides");
    vmw.no_menuloop = 0;
    /* the guest's keys: F11, F12, R, left Ctrl, Alt (WM_SYSKEYDOWN) */
    key(h, VK_F11, 0x57, 0, 1);
    CHECK(guest_keys == 1 && last_guest_vk == VK_F11 && ran[VMC_RESET] == 3, "F11 goes to the guest");
    key(h, VK_F11, 0x57, 0, 0);
    key(h, VK_F12, 0x58, 0, 1);
    CHECK(guest_keys == 2 && last_guest_vk == VK_F12, "F12 goes to the guest");
    key(h, VK_CONTROL, 0x1D, 0, 1);
    key(h, 'R', 0x13, 0, 1);
    CHECK(guest_keys == 4 && last_guest_vk == 'R' && ran[VMC_RESET] == 3, "left Ctrl+R goes to the guest");
    key(h, 'R', 0x13, 0, 0);
    key(h, VK_CONTROL, 0x1D, 0, 0);
    PostMessageW(h, WM_SYSKEYDOWN, VK_MENU, kl(0x38, 0, 0) | (1 << 29));
    pump();
    CHECK(guest_keys == 5 && last_guest_vk == VK_MENU, "Alt goes to the guest");
    PostMessageW(h, WM_SYSKEYUP, VK_MENU, kl(0x38, 0, 1) | (1 << 29));
    pump();
    /* losing the focus forgets a held host key */
    key(h, VK_CONTROL, 0x1D, 1, 1);
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    key(h, 'R', 0x13, 0, 1);
    CHECK(last_guest_vk == 'R' && guest_keys == 6, "after a focus loss R is the guest's");
    key(h, 'R', 0x13, 0, 0);
    /* ... and lets go of the guest's keys (Alt+Tab: Alt's key-up goes to the other window) */
    int gn = gk_n;
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    CHECK(gk_n == gn, "focus loss with no key held: nothing sent (%d)", gk_n - gn);
    PostMessageW(h, WM_SYSKEYDOWN, VK_MENU, kl(0x38, 0, 0) | (1 << 29));
    pump();
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    CHECK(gk_n == gn + 1 && gk_sc == 0x38 && !gk_ext && gk_down == 0, "focus loss with Alt held: Alt let go (%d, %02X)", gk_n - gn, (unsigned)gk_sc);
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    CHECK(gk_n == gn + 1, "... once");
    key(h, VK_LWIN, 0x5B, 1, 1);
    LRESULT lr;
    vmwin_msg(h, WM_ENTERMENULOOP, 0, 0, &lr);
    vmwin_msg(h, WM_EXITMENULOOP, 0, 0, &lr);
    CHECK(gk_n == gn + 2 && gk_sc == 0x5B && gk_ext == 1 && gk_down == 0, "a menu opened with the Windows key held: let go");
    gk_n = 0;
    /* -host-key menu (0.4.3): the Menu key (E0 5D) is the host key, Right Ctrl the guest's */
    ui_hostkey_set("menu");
    int pz0 = ran[VMC_PAUSE], gk0 = guest_keys;
    key(h, VK_APPS, 0x5D, 1, 1);
    key(h, 'P', 0x19, 0, 1);
    key(h, 'P', 0x19, 0, 0);
    key(h, VK_APPS, 0x5D, 1, 0);
    CHECK(ran[VMC_PAUSE] == pz0 + 1 && guest_keys == gk0, "-host-key menu: Menu+P pauses, the guest saw nothing");
    key(h, VK_CONTROL, 0x1D, 1, 1);
    CHECK(guest_keys == gk0 + 1 && last_guest_vk == VK_CONTROL, "-host-key menu: Right Ctrl is the guest's");
    key(h, VK_CONTROL, 0x1D, 1, 0);
    key(h, 'P', 0x19, 0, 1);
    CHECK(ran[VMC_PAUSE] == pz0 + 1 && last_guest_vk == 'P', "-host-key menu: Right Ctrl+P is not a chord");
    key(h, 'P', 0x19, 0, 0);
    cmd(h, VMC_SHORTCUTS);
    CHECK(wcsstr(box_text, L"Menu+R") && !wcsstr(box_text, L"Right Ctrl"), "-host-key menu: the shortcuts say so: %ls", box_text);
    boxes--;
    /* -host-key ralt+rshift (0.5): AltGr and Right Shift each the guest's; both held, P pauses and
     * AltGr (which went down to the guest) is let go there */
    ui_hostkey_set("ralt+rshift");
    pz0 = ran[VMC_PAUSE]; gk0 = guest_keys;
    key(h, VK_MENU, 0x38, 1, 1);
    CHECK(guest_keys == gk0 + 1, "ralt+rshift: AltGr alone is the guest's");
    key(h, VK_SHIFT, 0x36, 0, 1);
    CHECK(gk_n == 1 && gk_sc == 0x38 && gk_ext == 1 && gk_down == 0 && guest_keys == gk0 + 1,
          "ralt+rshift: both held - AltGr's key-up to the guest, Right Shift eaten (%d %x %d %d)", gk_n, gk_sc, gk_ext, gk_down);
    key(h, 'P', 0x19, 0, 1);
    key(h, 'P', 0x19, 0, 0);
    key(h, VK_SHIFT, 0x36, 0, 0);
    key(h, VK_MENU, 0x38, 1, 0);
    CHECK(ran[VMC_PAUSE] == pz0 + 1 && guest_keys == gk0 + 1, "ralt+rshift: +P pauses, the guest saw only AltGr down");
    key(h, VK_SHIFT, 0x36, 0, 1);
    key(h, 'P', 0x19, 0, 1);
    CHECK(ran[VMC_PAUSE] == pz0 + 1 && last_guest_vk == 'P', "ralt+rshift: Right Shift+P types a capital P");
    key(h, 'P', 0x19, 0, 0);
    key(h, VK_SHIFT, 0x36, 0, 0);
    /* -host-key win: Windows+P as the keyboard hook sees it (KBDLLHOOKSTRUCT: LWIN is scan 5B with
     * LLKHF_EXTENDED), with GetKeyState() asked as in real use: the posted Windows key never shows
     * there (the owner's 0.5.1 test: Win+P did not pause) */
    ui_hostkey_set("win");
    vmw.no_keystate = 0;
    vmw.ll_win = h;
    vmw.ll_ok = 1;
    pz0 = ran[VMC_PAUSE]; gk0 = guest_keys;
    int lltaken = 0;
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED, 1, &lltaken);
    llk(h, 'P', 0x19, 0, 1, &lltaken);
    llk(h, 'P', 0x19, LLKHF_UP, 1, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED | LLKHF_UP, 1, &lltaken);
    CHECK(ran[VMC_PAUSE] == pz0 + 1 && guest_keys == gk0 && lltaken == 4 && !vmw.ll_down,
          "win: Windows+P pauses, the guest saw nothing, the hook took all four (%d %d %d)", ran[VMC_PAUSE] - pz0, guest_keys - gk0, lltaken);
    /* Windows released before P: P's key-up still goes the hook's way (after its posted key-down) */
    lltaken = 0;
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED, 1, &lltaken);
    llk(h, 'P', 0x19, 0, 1, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED | LLKHF_UP, 1, &lltaken);
    llk(h, 'P', 0x19, 0, 1, &lltaken);   /* auto-repeat */
    llk(h, 'P', 0x19, LLKHF_UP, 1, &lltaken);
    CHECK(ran[VMC_PAUSE] == pz0 + 2 && guest_keys == gk0 && lltaken == 5, "win: Win down, P down, Win up, P up: pauses once (%d %d %d)",
          ran[VMC_PAUSE] - pz0, guest_keys - gk0, lltaken);
    /* without the Windows key the hook takes nothing: P is the guest's; nor while another window is in front */
    lltaken = 0;
    llk(h, 'P', 0x19, 0, 1, &lltaken);
    llk(h, 'P', 0x19, LLKHF_UP, 1, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED, 0, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED | LLKHF_UP, 0, &lltaken);
    CHECK(lltaken == 0 && guest_keys == gk0 + 1 && last_guest_vk == 'P' && ran[VMC_PAUSE] == pz0 + 2,
          "win: P alone is the guest's, the hook passed it and the Windows key of another window (%d)", lltaken);
    {   /* injected events are passed on (not posted here: Win down and up alone is a tap, which opens
         * the menu's modal loop - and this test would wait in it for a user) */
        KBDLLHOOKSTRUCT k;
        memset(&k, 0, sizeof k);
        k.vkCode = VK_LWIN; k.scanCode = 0x5B; k.flags = LLKHF_EXTENDED | LLKHF_INJECTED;
        int t = vmw_ll_event(&k, 1);
        k.flags |= LLKHF_UP;
        t += vmw_ll_event(&k, 1);
        CHECK(t == 0 && !vmw.ll_down, "win: injected events are passed on");
    }
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED, 1, &lltaken);
    llk(h, 'W', 0x11, 0, 1, &lltaken);
    llk(h, 'W', 0x11, LLKHF_UP, 1, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED | LLKHF_UP, 1, &lltaken);
    CHECK(ran[VMC_SEND_WIN] == 1, "win: Windows+W sends the Windows key (%d)", ran[VMC_SEND_WIN]);
    vmw.no_keystate = 1;
    ui_hostkey_set("rctrl");
    /* Alt+Tab is the guest's with any host key; its key-up too, after Alt's */
    lltaken = 0; gk0 = guest_keys;
    llk(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 1, &lltaken);
    CHECK(lltaken == 1 && guest_keys == gk0 + 1 && last_guest_vk == VK_TAB, "Alt+Tab goes to the guest (%d %d)", lltaken, guest_keys - gk0);
    llk(h, VK_TAB, 0x0F, LLKHF_UP, 1, &lltaken);
    llk(h, VK_ESCAPE, 0x01, LLKHF_ALTDOWN, 1, &lltaken);
    llk(h, VK_ESCAPE, 0x01, LLKHF_ALTDOWN | LLKHF_UP, 1, &lltaken);
    CHECK(lltaken == 4, "the Tab's key-up and Alt+Esc too (%d)", lltaken);
    lltaken = 0;
    llk(h, VK_TAB, 0x0F, 0, 1, &lltaken);
    llk(h, VK_TAB, 0x0F, LLKHF_UP, 1, &lltaken);
    llk(h, 'P', 0x19, LLKHF_ALTDOWN, 1, &lltaken);
    llk(h, 'P', 0x19, LLKHF_ALTDOWN | LLKHF_UP, 1, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED, 1, &lltaken);
    llk(h, VK_LWIN, 0x5B, LLKHF_EXTENDED | LLKHF_UP, 1, &lltaken);
    llk(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 0, &lltaken);
    CHECK(lltaken == 0, "not taken: Tab, Alt+P, the Windows key, Alt+Tab in another window (%d)", lltaken);
    cmd(h, VMC_TAB_GUEST);
    llk(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 1, &lltaken);
    llk(h, VK_TAB, 0x0F, LLKHF_ALTDOWN | LLKHF_UP, 1, &lltaken);
    CHECK(vmw.tab_host && lltaken == 0, "switched off in the menu: the host keeps it (%d)", lltaken);
    cmd(h, VMC_TAB_GUEST);
    vmw.no_fullscreen = 1;
    llk(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 1, &lltaken);
    llk(h, VK_TAB, 0x0F, LLKHF_ALTDOWN | LLKHF_UP, 1, &lltaken);
    vmw.no_fullscreen = 0;
    CHECK(!vmw.tab_host && lltaken == 0, "seamless mode: the host keeps it (%d)", lltaken);
    /* over the picture of a window that is not in front: the guest gets Alt, Tab and their key-ups */
    hov_n = 0;
    CHECK(!hov(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 0) && !hov_n, "hover: nothing starts away from the picture");
    CHECK(hov(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 1) && hov(h, VK_TAB, 0x0F, LLKHF_ALTDOWN | LLKHF_UP, 0) &&
          hov(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 0) && !hov(h, VK_LSHIFT, 0x2A, LLKHF_ALTDOWN, 0), "hover: Tab taken, Shift also the host's");
    CHECK(!hov(h, VK_LMENU, 0x38, LLKHF_UP, 0) && hov(h, VK_TAB, 0x0F, LLKHF_UP, 0) && !hov(h, VK_TAB, 0x0F, 0, 0) && !hov(h, VK_LSHIFT, 0x2A, LLKHF_UP, 0),
          "hover: Alt's key-up reaches the host, the last Tab's the guest, then all is the host's");
    CHECK(!strcmp(hov_log, "38+ 0F+ 0F- 0F+ 2A+ 2A- 38- 0F- "), "hover: what the guest saw: %s", hov_log);
    hov_log[0] = 0;
    hov(h, VK_TAB, 0x0F, LLKHF_ALTDOWN, 1);
    CHECK(!hov(h, 'X', 0x2D, 0, 0) && !strcmp(hov_log, "38+ 0F+ 38- "), "hover: an Alt key-up that never came: %s", hov_log);
    hov(h, VK_TAB, 0x0F, LLKHF_UP, 0);
    KBDLLHOOKSTRUCT hk = { VK_TAB, 0x0F, LLKHF_ALTDOWN, 0, 0 };
    vmw.tab_host = 1; CHECK(!vmw_hover_wants(&hk), "hover: not when switched off in the menu");
    vmw.tab_host = 0; vmw.no_fullscreen = 1; CHECK(!vmw_hover_wants(&hk), "hover: not in seamless mode");
    vmw.no_fullscreen = 0; CHECK(vmw_hover_wants(&hk), "hover: Alt+Tab");
    hk.vkCode = 'P'; CHECK(!vmw_hover_wants(&hk), "hover: not Alt+P");
    vmw.ll_win = NULL;
    vmw.ll_ok = 0;
    {   /* Input > Send the Windows key */
        HMENU in = GetSubMenu(vmw.bar, 1);
        wchar_t it[80] = L"";
        GetMenuStringW(in, VMW_ID(VMC_SEND_WIN), it, 79, MF_BYCOMMAND);
        CHECK(wcsstr(it, L"Windows key") && wcsstr(it, L"Right Ctrl+W"), "Input > %ls", it);
    }

    /* Help */
    cmd(h, VMC_SHORTCUTS);
    CHECK(boxes == 1 && wcsstr(box_text, L"Right Ctrl+R") && wcsstr(box_text, L"F11"), "shortcuts: %ls", box_text);
    vmw.test_click = IDOK;
    cmd(h, VMC_ABOUT);
    vmw.no_taskdialog = 1;
    cmd(h, VMC_ABOUT);
    CHECK(boxes == 2 && wcsstr(box_text, L"Version 0.1.0 (test)") && wcsstr(box_text, L"c0nfund0.github.io"),
          "about (message box): %ls", box_text);
    vmw.no_taskdialog = 0;
    vmw.test_click = 0;

    /* the picture of the window as it starts: no menu bar, the hint in the title */
    SetForegroundWindow(h);
    if (shots) {
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        pump_wait(300);
        save_bmp("vmwin_window", h, 0);
    }

    /* ---- the hidden bar (-menu auto): showing and hiding keep the picture's size */
    RECT c0, w0;
    GetClientRect(h, &c0);
    GetWindowRect(h, &w0);
    int h0 = wheight(h);
    vmw.no_menuloop = 1;   /* first without the menu's loop: what the tap does to the window */
    guest_keys = 0;
    tap(h);
    CHECK(GetMenu(h) == bar && vmw.tapped && !vmwin_hint(), "tap: the bar shows");
    CHECK(csame(h, &c0) && wheight(h) > h0, "tap: the client area kept its size (%ld x %ld), the window grew (%d -> %d)",
          (long)c0.right, (long)c0.bottom, h0, wheight(h));
    if (shots) { InvalidateRect(h, NULL, TRUE); UpdateWindow(h); pump_wait(300); save_bmp("vmwin_menu_tapped", h, 0); }
    tap(h);
    {
        RECT w1;
        GetWindowRect(h, &w1);
        CHECK(!GetMenu(h) && csame(h, &c0) && w1.top == w0.top && w1.bottom == w0.bottom && w1.left == w0.left,
              "tapped again: hidden, the window as it was");
    }
    tap(h);
    key(h, VK_ESCAPE, 0x01, 0, 1);
    CHECK(!GetMenu(h) && !vmw.tapped && csame(h, &c0), "Esc hides the bar");
    key(h, VK_ESCAPE, 0x01, 0, 0);
    CHECK(guest_keys == 0, "Esc did not reach the guest (%d)", guest_keys);
    key(h, VK_ESCAPE, 0x01, 0, 1);
    CHECK(guest_keys == 1 && last_guest_vk == VK_ESCAPE, "Esc with the bar hidden: the guest's");
    key(h, VK_ESCAPE, 0x01, 0, 0);
    tap(h);
    SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(100, 100));
    SendMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(100, 100));
    CHECK(!GetMenu(h) && csame(h, &c0), "a click into the picture hides the bar");
    /* a chord with the bar hidden: the command, no bar */
    int pz = ran[VMC_PAUSE];
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'P', 0x19, 0, 1);
    key(h, 'P', 0x19, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(ran[VMC_PAUSE] == pz + 1 && !GetMenu(h), "Right Ctrl+P: paused, no bar");
    /* a command from the tapped-open bar: the bar goes first */
    tap(h);
    cmd(h, VMC_SCREENSHOT);
    CHECK(!GetMenu(h) && csame(h, &c0) && ran[VMC_SCREENSHOT] == 2, "a command from the bar hides it");
    /* near the screen's bottom: the window moves up to show the bar, and back down */
    {
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        int low = mi.rcWork.bottom - h0;
        SetWindowPos(h, NULL, 20, low, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        pump();
        tap(h);
        RECT w1;
        GetWindowRect(h, &w1);
        CHECK(GetMenu(h) == bar && w1.bottom <= mi.rcWork.bottom && w1.top < low && csame(h, &c0),
              "at the bottom: moved up (%ld..%ld, work area to %ld)", (long)w1.top, (long)w1.bottom, (long)mi.rcWork.bottom);
        tap(h);
        GetWindowRect(h, &w1);
        CHECK(!GetMenu(h) && w1.top == low && csame(h, &c0), "and back down when hidden (%ld, %d)", (long)w1.top, low);
        SetWindowPos(h, NULL, w0.left, w0.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        pump();
    }
    vmw.no_menuloop = 0;

    /* with the menu's loop (SC_KEYMENU, as Alt in Explorer): the bar open for the keyboard; Esc leaves */
    SetForegroundWindow(h);
    loop_c0 = c0;
    loop_phase = 1;
    loop_seen = loop_forced = 0;
    SetTimer(h, 78, 500, NULL);
    int taps = vmw.taps;
    tap(h);
    PUMP_UNTIL(loop_seen && !vmw.in_loop && !GetMenu(h), 3000);
    CHECK(vmw.taps == taps + 1 && loop_seen == 1 && loop_bar && loop_in && loop_same_client,
          "tap: in the menu's loop with the bar, the client the same (seen %d, bar %d, loop %d, same %d)",
          loop_seen, loop_bar, loop_in, loop_same_client);
    CHECK(!loop_forced && !vmw.in_loop && !GetMenu(h) && csame(h, &c0), "Esc left the menu and the bar hid (forced %d)", loop_forced);
    /* the host key tapped again inside the menu leaves it */
    loop_phase = 2;
    loop_seen = loop_forced = 0;
    SetTimer(h, 78, 500, NULL);
    tap(h);
    PUMP_UNTIL(loop_seen && !vmw.in_loop && !GetMenu(h), 3000);
    CHECK(loop_seen == 1 && loop_bar && !loop_forced && !vmw.in_loop && !GetMenu(h) && csame(h, &c0),
          "a second tap in the menu left it (seen %d, forced %d)", loop_seen, loop_forced);
    CHECK(guest_keys == 1, "the guest saw none of the menu's keys (%d)", guest_keys);

    /* full screen: no menu bar, no frame; the tap opens the pop-up; and back */
    cmd(h, VMC_FULLSCREEN);
    CHECK(vmw.fullscreen && !GetMenu(h) && !(GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION), "full screen");
    if (shots) { pump_wait(200); save_bmp("vmwin_fullscreen", h, 0); }
    loop_phase = 3;
    loop_seen = loop_forced = 0;
    GetClientRect(h, &loop_c0);
    SetTimer(h, 78, 500, NULL);
    taps = vmw.taps;
    tap(h);
    PUMP_UNTIL(loop_seen && !vmw.in_loop, 3000);
    CHECK(vmw.taps == taps + 1 && loop_seen == 1 && loop_in && !loop_bar && !GetMenu(h) && !vmw.in_loop,
          "full screen: the tap opens the pop-up, no bar (seen %d, loop %d)", loop_seen, loop_in);
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'F', 0x21, 0, 1);
    key(h, 'F', 0x21, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    PUMP_UNTIL(!vmw.fullscreen && csame(h, &c0), 3000);
    CHECK(!vmw.fullscreen && !GetMenu(h) && (GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) && csame(h, &c0),
          "Right Ctrl+F: back, the bar hidden");
    DestroyWindow(h);
    pump();

    /* ---- -menu always: the bar from the start, a tap does not hide it */
    h = make_window(1);
    bar = vmw.bar;
    SetForegroundWindow(h);
    CHECK(GetMenu(h) == bar && !vmwin_hint(), "-menu always: the bar from the start, no hint");
    GetClientRect(h, &c0);
    CHECK(c0.right == 720 && c0.bottom == 400, "-menu always: the client 720x400 (%ld x %ld)", (long)c0.right, (long)c0.bottom);
    vmw.no_menuloop = 1;
    tap(h);
    CHECK(GetMenu(h) == bar && !vmw.tapped && csame(h, &c0), "-menu always: the tap keeps the bar");
    vmw.no_menuloop = 0;
    cmd(h, VMC_FULLSCREEN);
    CHECK(!GetMenu(h), "-menu always: no bar in full screen");
    cmd(h, VMC_FULLSCREEN);
    CHECK(GetMenu(h) == bar && csame(h, &c0), "-menu always: the bar back after full screen");
    /* pictures: the window with the bar, then with its Machine menu open */
    if (shots) {
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        pump_wait(300);
        save_bmp("vmwin_always", h, 0);
        SetTimer(h, 77, 700, NULL);
        RECT mr;   /* the Machine menu, dropped from its place on the bar */
        GetMenuItemRect(h, bar, 0, &mr);
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
        TrackPopupMenu(GetSubMenu(bar, 0), TPM_LEFTALIGN | TPM_TOPALIGN, mr.left, mr.bottom, 0, h, NULL);
        pump();
        CHECK(shot_menu_open, "the Machine menu opened (picture taken)");
    }
    DestroyWindow(h);
    engine_tests();
    move_tests();
    usb_tests();
    disk_tests();
    altgr_tests();
    monitor_menu_tests();
    net_tests();
    printf("%s: VM window menus and host key, USB devices menu, AltGr, monitors, network cables, under Wine: %d checks\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0;
}
