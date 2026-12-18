/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ui_sdl.h - the Linux build's window (-display sdl), with SDL2 (zlib
 * licence; optional: the Makefile defines HAVE_SDL2 only when it finds it).
 * Included by vslop_kvm.c after vslop_core.h; tests/test_display.c includes
 * it with the stub platform to drive it under SDL's "dummy" video driver.
 *
 * The same window as vslop.c's on Windows, made of the same parts:
 *  - the picture is dev_display.h's display_render(), so text mode, mode 13h
 *    and the framebuffer look the same as there, pixel for pixel; the
 *    window takes the mode's size (720x400 for text and mode 13h), scaled
 *    down to fit the screen;
 *  - keys go in as set 1 scan codes, make and break, with E0h for the
 *    extended keys: through kbd_raw() to the PS/2 keyboard, with a BIOS key
 *    word attached for INT 09h, or to the USB keyboard (usb_kbd_scan())
 *    while the guest reads that. SDL reports keys as USB usage codes, which
 *    are turned into scan codes with dev_xhci's own table read backwards.
 *    The BIOS key word assumes a US keyboard layout (Windows asks the host's
 *    layout); a guest with its own keyboard driver gets the scan codes and
 *    applies its own layout either way;
 *  - F11 resets the machine, F12 releases the mouse, Ctrl+Shift+V types the
 *    host clipboard's text (in the -kbd layout), Ctrl+Shift+K switches that
 *    layout between US and Finnish; none of them seen by the guest;
 *  - the mouse: while the guest reads the USB tablet, the pointer's place in
 *    the window, absolute, no capture; otherwise a click captures it
 *    (relative motion to the PS/2 mouse) until F12 or the window loses focus.
 *    With -usb there is no capture, as on Windows.
 *  - the window can be resized, as on Windows: once the user has, it keeps
 *    its size, the picture is scaled into it with bars (display_view()),
 *    and with virtio-gpu the guest is asked for a display of the window's
 *    size 300 ms after the last change (vgpu_request_size()).
 *
 * Runs on CPU 0's thread from host_poll(), lock held; the lock is let go
 * while SDL presents a frame.
 */
#include <SDL.h>
#include "ui_close.h"

/* -close (src/ui_close.h): what the window's X does. No dialog here: SDL's
 * message box is modal and this runs on CPU 0's thread with the lock held.
 * ask: the first X presses the guest's power button, a second turns the VM
 * off; background is refused by vslop_kvm.c (no notification area). */
static int sdl_close_mode = CLOSE_ASK;

static struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *tex;
    int tw, th;                 /* the texture's (the mode's) size */
    uint32_t *pix;
    size_t pix_n;
    int cap;                    /* mouse captured */
    int tab_btn;                /* buttons held, for the tablet */
    uint64_t next_frame;
    uint32_t paste[65536];
    int paste_len, paste_at;
    uint64_t paste_next;
    int title_cap, title_fi;    /* what the title shows; -1: not drawn yet */
    int title_crash;            /* ... and whether it says crashed (vm_crash.h) */
    int user_sized;             /* resized by the user: the window keeps its size */
    int fit_w, fit_h;           /* the size vslop last gave the window */
    uint64_t ask_at;            /* when to ask the guest for the window's size; 0 = not due */
    int close_presses;          /* the X pressed so far (-close ask: the second turns off) */
    uint64_t unfocus_at;        /* the guest agent: when the window lost the keyboard focus */
    int agent_was;              /* ... the agent was connected at the last poll */
    uint32_t clip_seen;         /* ... the guest's last clipboard text taken */
} sdl;

#include "version.h"
#define SDL_TITLE_FREE "vslop " VSLOP_VERSION_NUM " - click to capture mouse (F11 reset)"
#define SDL_TITLE_CAP  "vslop " VSLOP_VERSION_NUM " - mouse captured (F12 releases, F11 resets)"

/* The title: mouse capture and the paste layout. Redrawn only when one of
 * them changed (the control port's kbd command can change the layout). Lock
 * held. */
static void sdl_title(void)
{
    int crashed = vm_crashed != 0;
    if (!sdl.win || (sdl.title_cap == sdl.cap && sdl.title_fi == g_kbd_fi && sdl.title_crash == crashed)) return;
    sdl.title_cap = sdl.cap; sdl.title_fi = g_kbd_fi; sdl.title_crash = crashed;
    char t[400];
    if (crashed) {
        snprintf(t, sizeof t, "vslop " VSLOP_VERSION_NUM " - CRASHED: %s (F11 resets)", vm_crash_reason());
        SDL_SetWindowTitle(sdl.win, t);
        return;
    }
    snprintf(t, sizeof t, "%s - paste: %s (Ctrl+Shift+K)%s", sdl.cap ? SDL_TITLE_CAP : SDL_TITLE_FREE,
             g_kbd_fi ? "Finnish" : "US",
             !sdl.close_presses ? "" : sdl_close_mode == CLOSE_ASK ? " - shutting down (close again: turn off now)"
                                                                   : " - shutting down (power button pressed)");
    SDL_SetWindowTitle(sdl.win, t);
}

/* USB usage code (= SDL_Scancode) -> set 1 scan code; 0 if none. */
static uint8_t sdl_sc_from_usage(int usage, int *ext)
{
    static uint8_t sc_of[256], ext_of[256], built;
    if (!built) {
        for (int e = 1; e >= 0; e--)   /* E0 keys first: PrtSc is E0 37, not 54 (Alt+SysRq) */
            for (int sc = 1; sc < 0x80; sc++) {
                uint8_t u = usb_usage_from_sc((uint8_t)sc, e);
                if (u && !sc_of[u]) { sc_of[u] = (uint8_t)sc; ext_of[u] = (uint8_t)e; }
            }
        built = 1;
    }
    if (usage < 0 || usage > 255) return 0;
    *ext = ext_of[usage];
    return sc_of[usage];
}

/* The BIOS key word (scan code << 8 | ASCII) for INT 09h, US layout, as
 * vslop.c's window makes it; 0 = none. */
static uint16_t sdl_key_word(uint8_t sc, int ext, unsigned mod)
{
    int shift = (mod & KMOD_SHIFT) != 0, ctrl = (mod & KMOD_CTRL) != 0, alt = (mod & KMOD_ALT) != 0;
    if (!ext && sc >= 0x3B && sc <= 0x44)   /* F1-F10 */
        return (uint16_t)((sc + (alt ? 0x2D : ctrl ? 0x23 : shift ? 0x19 : 0)) << 8);
    if (!ext && sc == 0x57) return 0x8500;
    if (!ext && sc == 0x58) return 0x8600;
    if (ext) {
        if (sc >= 0x47 && sc <= 0x53) return (uint16_t)(sc << 8);   /* the gray arrows and the six above them */
        if (sc == 0x1C) return 0x1C0D;      /* keypad Enter */
        if (sc == 0x35) return 0x352F;      /* keypad / */
        return 0;
    }
    if (sc >= 0x47 && sc <= 0x53) {         /* keypad */
        static const char kp[] = "789-456+1230.";
        char c = kp[sc - 0x47];
        if (c == '-' || c == '+' || ((mod & KMOD_NUM) && !shift)) return (uint16_t)(sc << 8 | (uint8_t)c);
        return (uint16_t)(sc << 8);
    }
    if (sc >= sizeof SC_PLAIN - 1) return 0;
    char c = shift ? SC_SHIFT[sc] : SC_PLAIN[sc];
    if (c == '\1') return 0;
    int letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    if (alt) return (letter || (c >= '0' && c <= '9') || (SC_PLAIN[sc] >= '0' && SC_PLAIN[sc] <= '9')) ? (uint16_t)(sc << 8) : 0;
    if (letter && (mod & KMOD_CAPS)) c = (char)(c ^ 0x20);
    if (ctrl) {
        if (letter) c = (char)(c & 0x1F);
        else if (c == '[' || c == '\\' || c == ']') c = (char)(c & 0x1F);
        else if (c == '\r') c = '\n';
        else if (c != '\b' && c != '\t' && c != '\033') return 0;
    }
    return (uint16_t)(sc << 8 | (uint8_t)c);
}

/* BIOS shift flags (BDA 417h) from SDL's modifier state, as vslop.c does. */
static void sdl_shift_flags(unsigned mod)
{
    uint8_t f = 0;
    if (mod & KMOD_RSHIFT) f |= 1;
    if (mod & KMOD_LSHIFT) f |= 2;
    if (mod & KMOD_CTRL) f |= 4;
    if (mod & KMOD_ALT) f |= 8;
#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (mod & KMOD_SCROLL) f |= 0x10;
#endif
    if (mod & KMOD_NUM) f |= 0x20;
    if (mod & KMOD_CAPS) f |= 0x40;
    LOCK();
    wr8(0x417, f);
    UNLOCK();
}

static void sdl_grab(int on)
{
    if (!sdl.win || on == sdl.cap) return;
    sdl.cap = on;
    SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
    sdl_title();
}

/* Ctrl+Shift+V: the clipboard's text, typed by sdl_paste_step(). */
static void sdl_paste_start(void)
{
    if (sdl.paste_at < sdl.paste_len || !SDL_HasClipboardText()) return;   /* one paste at a time */
    char *t = SDL_GetClipboardText();
    int n = 0, skipped = 0;
    size_t len = t ? strlen(t) : 0;
    for (size_t i = 0, k; i < len && n < (int)(sizeof sdl.paste / sizeof sdl.paste[0]); i += k) {   /* UTF-8 */
        uint32_t c;
        k = utf8_next((const uint8_t *)t + i, len - i, &c);
        if (c == '\r') { if (t[i + 1] != '\n') sdl.paste[n++] = '\n'; continue; }   /* CRLF or CR -> one Enter */
        if (c == '\n' || c == '\t' || (c >= 0x20 && c != 0x7F && kbd_can_type(c))) sdl.paste[n++] = c;
        else skipped++;
    }
    SDL_free(t);
    sdl.paste_at = 0;
    sdl.paste_len = n;
    if (n) fprintf(stderr, "vslop: typing %d characters from the clipboard (-kbd %s)\n", n, g_kbd_fi ? "fi" : "us");
    if (skipped) fprintf(stderr, "vslop: %d characters have no key in that layout and were left out\n", skipped);
}
static void sdl_paste_step(uint64_t now)
{
    if (sdl.paste_at >= sdl.paste_len || now < sdl.paste_next) return;
    sdl.paste_next = now + 4000000ull;
    if (SDL_GetModState() & (KMOD_CTRL | KMOD_SHIFT | KMOD_ALT)) return;   /* the shortcut's keys still held */
    if (kbd_backlog() > 4) return;
    kbd_type_char(sdl.paste[sdl.paste_at++]);
}

/* The guest agent (-agent, docs/GUEST_AGENT.md), as the Windows window
 * does it: our clipboard to the guest only while the window has the
 * keyboard focus; the guest's taken while focused or within 2 s of losing
 * it; files dropped on the window to the guest. Lock held. */
static int sdl_focused(void) { return SDL_GetKeyboardFocus() == sdl.win; }
static void sdl_agent_clip_out(void)
{
    if (!g_vser || !agent_connected() || !SDL_HasClipboardText()) return;
    char *t = SDL_GetClipboardText();
    if (!t) return;
    size_t n = strlen(t), o = 0;
    for (size_t i = 0; i < n; i++) if (!(t[i] == '\r' && t[i + 1] == '\n')) t[o++] = t[i];   /* CR LF -> LF */
    if (o && o <= AGP_CLIP_MAX) agent_clip_to_guest(t, o);
    SDL_free(t);
}
static void sdl_agent_poll(uint64_t now)
{
    if (!g_vser) return;
    int c = agent_connected();
    if (c && !sdl.agent_was && sdl_focused()) sdl_agent_clip_out();
    sdl.agent_was = c;
    if (agent_clip_gen() == sdl.clip_seen) return;
    if (!sdl_focused() && now - sdl.unfocus_at > 2000000000ull) return;   /* waits for the focus */
    size_t n = 0;
    char *t = agent_clip_from_guest(&sdl.clip_seen, &n);
    if (t) { SDL_SetClipboardText(t); free(t); }
}
static void sdl_agent_drop(char *path)
{
    struct stat st;
    char err[256];
    if (!g_vser) fprintf(stderr, "vslop: a file was dropped on the window; start with -agent to send files to the guest\r\n");
    else if (!stat(path, &st) && S_ISDIR(st.st_mode)) fprintf(stderr, "vslop: %s: folders cannot be sent (archive it first)\r\n", path);
    else if (agent_send_path(path, err, sizeof err)) fprintf(stderr, "vslop: %s going to the guest\r\n", path);
    else fprintf(stderr, "vslop: %s not sent: %s\r\n", path, err);
    SDL_free(path);
}

/* One key event. */
static void sdl_key(const SDL_KeyboardEvent *k)
{
    int down = k->type == SDL_KEYDOWN;
    SDL_Scancode s = k->keysym.scancode;
    unsigned mod = (unsigned)k->keysym.mod;
    if (s == SDL_SCANCODE_F11) { if (down) { ATOM_XCHG(&g_reset, 1); kick(); } return; }
    if (s == SDL_SCANCODE_F12) { if (down) sdl_grab(0); return; }
    if (s == SDL_SCANCODE_V && (mod & KMOD_CTRL) && (mod & KMOD_SHIFT)) {   /* the guest never sees the V */
        if (down && !k->repeat) sdl_paste_start();
        return;
    }
    if (s == SDL_SCANCODE_K && (mod & KMOD_CTRL) && (mod & KMOD_SHIFT)) {   /* switch the paste layout */
        if (down && !k->repeat) {
            g_kbd_fi = !g_kbd_fi;
            fprintf(stderr, "vslop: pasted text is now typed in the %s layout\n", g_kbd_fi ? "Finnish/Swedish" : "US");
            sdl_title();
        }
        return;
    }
    int ext = 0;
    uint8_t sc = sdl_sc_from_usage((int)s, &ext);
    if (!sc) return;
    if (keys_dbg()) fprintf(stderr, "keys: %s usage %02X scan %02X%s -> %s\n", down ? "down" : "up  ", (unsigned)s, sc,
                            ext ? " E0" : "", input_kbd_where());
    if (input_kbd_active()) { input_kbd_scan(sc, ext, down); return; }
    if (!down) input_kbd_release(sc, ext);   /* a key that went down on USB/virtio comes up there too */
    sdl_shift_flags(mod);
    kbd_raw(sc, ext, down, down ? sdl_key_word(sc, ext, mod) : 0);
}

/* Through the picture's place in the window (display_view()); with
 * virtio-gpu the cursor is drawn at the host pointer at once. */
static void sdl_tablet(int x, int y, int wheel)
{
    int ww = 1, wh = 1, w, h, v[4], tx, ty, px, py, sw, sh;
    SDL_GetWindowSize(sdl.win, &ww, &wh);
    display_size(&w, &h);
    display_view(ww, wh, w, h, v);
    display_view_tablet(v, x, y, &tx, &ty);
    input_tablet_event(tx, ty, sdl.tab_btn, wheel);
    if (display_ext.size && display_ext.size(&sw, &sh) && sw == w && sh == h) {
        int in = display_view_pixel(v, w, h, x, y, &px, &py);
        vgpu_host_pointer(in, px, py);
    }
}

/* The window's X */
static void sdl_close_pressed(void)
{
    if (close_press_nodialog(sdl_close_mode, sdl.close_presses++) == CLOSE_SHUTDOWN) {
        pm_power_button();
        fprintf(stderr, "vslop: power button pressed; vslop exits when the guest switches off%s\r\n",
                sdl_close_mode == CLOSE_ASK ? " (close the window again: turn off now)" : "");
        sdl.title_cap = -1;   /* the title says so */
        return;
    }
    ATOM_XCHG(&g_quit, 1);
    kick();
}

static void sdl_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_QUIT: sdl_close_pressed(); return;
    case SDL_KEYDOWN: case SDL_KEYUP: sdl_key(&e->key); return;
    case SDL_DROPFILE: sdl_agent_drop(e->drop.file); return;
    case SDL_CLIPBOARDUPDATE: if (sdl_focused()) sdl_agent_clip_out(); return;
    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST) { sdl_grab(0); sdl.unfocus_at = host_ns(); }
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_GAINED) sdl_agent_clip_out();
        if (e->window.event == SDL_WINDOWEVENT_EXPOSED) sdl.next_frame = 0;
        if (e->window.event == SDL_WINDOWEVENT_LEAVE) vgpu_host_pointer(0, 0, 0);
        if (e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
            sdl.next_frame = 0;
            if (e->window.data1 != sdl.fit_w || e->window.data2 != sdl.fit_h) {   /* not the size vslop gave it */
                sdl.user_sized = 1;
                sdl.ask_at = host_ns() + 300000000ull;
            }
        }
        return;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
        int bit = e->button.button == SDL_BUTTON_LEFT ? 1 : e->button.button == SDL_BUTTON_RIGHT ? 2 :
                  e->button.button == SDL_BUTTON_MIDDLE ? 4 : 0;
        int down = e->type == SDL_MOUSEBUTTONDOWN;
        if (!bit) return;
        if (input_tablet_active()) {
            sdl_grab(0);   /* the tablet wins over a capture made before the guest's USB driver ran */
            sdl.tab_btn = down ? sdl.tab_btn | bit : sdl.tab_btn & ~bit;
            sdl_tablet(e->button.x, e->button.y, 0);
            return;
        }
        if (down && !sdl.cap && !input_tablet_present()) { sdl_grab(1); return; }   /* -usb, -virtio-input: the tablet, no capture */
        if (down) __atomic_or_fetch(&m_btn, bit, __ATOMIC_SEQ_CST);
        else __atomic_and_fetch(&m_btn, ~bit, __ATOMIC_SEQ_CST);
        return; }
    case SDL_MOUSEMOTION:
        {   /* the guest draws its own pointer while it reads the tablet: hide
             * the host's over the window (SDL shows it again outside) */
            static int hidden = -1;
            int h = input_tablet_active();
            if (h != hidden) { SDL_ShowCursor(h ? SDL_DISABLE : SDL_ENABLE); hidden = h; }
        }
        if (input_tablet_active()) { sdl_grab(0); sdl_tablet(e->motion.x, e->motion.y, 0); return; }
        if (sdl.cap) {
            __atomic_add_fetch(&acc_dx, e->motion.xrel, __ATOMIC_SEQ_CST);
            __atomic_add_fetch(&acc_dy, e->motion.yrel, __ATOMIC_SEQ_CST);
        }
        return;
    case SDL_MOUSEWHEEL:
        if (input_tablet_active()) {
            int x = 0, y = 0;
            SDL_GetMouseState(&x, &y);
            sdl_tablet(x, y, e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e->wheel.y : e->wheel.y);
        }
        return;
    }
}

/* The window's size for a w x h picture: text and mode 13h 720x400, others
 * their own, scaled down (same shape) to fit the screen. */
static void sdl_fit(int w, int h, int *ww, int *wh)
{
    if (w < TEXT_FB_W && h < TEXT_FB_H) { w = TEXT_FB_W; h = TEXT_FB_H; }
    SDL_Rect r;
    int d = sdl.win ? SDL_GetWindowDisplayIndex(sdl.win) : 0;
    if (SDL_GetDisplayUsableBounds(d < 0 ? 0 : d, &r) == 0 && r.w > 64 && r.h > 64) {
        r.h -= 32;   /* room for the title bar */
        if (w > r.w || h > r.h) {
            if ((int64_t)w * r.h > (int64_t)h * r.w) { h = (int)((int64_t)h * r.w / w); w = r.w; }
            else { w = (int)((int64_t)w * r.h / h); h = r.h; }
        }
    }
    *ww = w; *wh = h;
}

/* Draw the screen into the window. */
static void sdl_frame(void)
{
    int w, h;
    display_size(&w, &h);
    if (w != sdl.tw || h != sdl.th || !sdl.tex) {
        if (sdl.tex) SDL_DestroyTexture(sdl.tex);
        int ww, wh;
        sdl_fit(w, h, &ww, &wh);
        /* nearest pixel when the picture is enlarged (crisp text), smoothed when shrunk */
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, ww < w ? "linear" : "nearest");
        sdl.tex = SDL_CreateTexture(sdl.ren, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!sdl.tex) { sdl.tw = sdl.th = 0; return; }
        sdl.tw = w; sdl.th = h;
        if (!sdl.user_sized && !(SDL_GetWindowFlags(sdl.win) & SDL_WINDOW_MAXIMIZED)) {
            sdl.fit_w = ww; sdl.fit_h = wh;
            SDL_SetWindowSize(sdl.win, ww, wh);
        }
    }
    if ((size_t)w * (size_t)h > sdl.pix_n) {
        free(sdl.pix);
        sdl.pix_n = (size_t)w * (size_t)h;
        sdl.pix = (uint32_t *)malloc(sdl.pix_n * 4);
        if (!sdl.pix) { sdl.pix_n = 0; return; }
    }
    display_render(sdl.pix, w, h, SDL_GetTicks() | 1);
    UNLOCK();   /* the other CPUs need not wait for the screen */
    SDL_UpdateTexture(sdl.tex, NULL, sdl.pix, w * 4);
    int ow = 1, oh = 1, v[4];
    SDL_GetRendererOutputSize(sdl.ren, &ow, &oh);
    display_view(ow, oh, w, h, v);
    SDL_Rect dst = { v[0], v[1], v[2], v[3] };
    SDL_SetRenderDrawColor(sdl.ren, 0, 0, 0, 255);
    SDL_RenderClear(sdl.ren);
    SDL_RenderCopy(sdl.ren, sdl.tex, NULL, &dst);
    SDL_RenderPresent(sdl.ren);
    LOCK();
}

/* Open the window. 0 (with a message) if SDL cannot. */
static int sdl_open(void)
{
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");   /* vslop has its own (SIGALRM, SIGUSR1); Ctrl-C stays fatal */
    SDL_SetHint(SDL_HINT_RENDER_VSYNC, "0");          /* never wait for the monitor with the lock held */
    if (SDL_Init(SDL_INIT_VIDEO) < 0) { fprintf(stderr, "vslop: no window: %s\n", SDL_GetError()); return 0; }
    int ww, wh;
    sdl_fit(TEXT_FB_W, TEXT_FB_H, &ww, &wh);
    sdl.title_cap = sdl.title_fi = -1;
    sdl.fit_w = ww; sdl.fit_h = wh;
    sdl.win = SDL_CreateWindow(SDL_TITLE_FREE, SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, ww, wh,
                               SDL_WINDOW_RESIZABLE);
    if (sdl.win) sdl.ren = SDL_CreateRenderer(sdl.win, -1, 0);
    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);   /* files dropped on the window: to the guest agent */
    if (!sdl.ren) {
        fprintf(stderr, "vslop: no window: %s\n", SDL_GetError());
        if (sdl.win) SDL_DestroyWindow(sdl.win);
        sdl.win = NULL;
        SDL_Quit();
        return 0;
    }
    return 1;
}
MAYBE_UNUSED static void sdl_close(void)
{
    if (!sdl.win) return;
    if (sdl.tex) SDL_DestroyTexture(sdl.tex);
    SDL_DestroyRenderer(sdl.ren);
    SDL_DestroyWindow(sdl.win);
    SDL_Quit();
    free(sdl.pix);
    memset(&sdl, 0, sizeof sdl);
}

/* From host_poll(), lock held: events, typing a paste, and a frame every
 * 20 ms. */
static void sdl_poll(uint64_t now)
{
    if (!sdl.win) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) sdl_event(&e);
    sdl_paste_step(now);
    sdl_agent_poll(now);
    sdl_title();
    mouse_flush();
    if (sdl.ask_at && now >= sdl.ask_at) {   /* the user's size has stayed put for 300 ms */
        int ww = 0, wh = 0;
        sdl.ask_at = 0;
        SDL_GetWindowSize(sdl.win, &ww, &wh);
        uint32_t ow, oh;
        int r = vgpu_request_size(ww, wh, &ow, &oh);
        if (r == VGPU_REQ_SENT || r == VGPU_REQ_KEPT)
            fprintf(stderr, "vslop: window %dx%d: guest display %ux%u %s\r\n", ww, wh, (unsigned)ow, (unsigned)oh,
                    r == VGPU_REQ_SENT ? "asked" : "kept until a virtio-gpu driver starts");
    }
    if (now >= sdl.next_frame) {
        sdl.next_frame = now + 20000000ull;
        sdl_frame();
    }
}
