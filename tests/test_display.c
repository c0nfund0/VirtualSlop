// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_display.c - the shared screen renderer (src/dev/dev_display.c) on the
 * real machine model with the stub platform (tests/control_stub.h), no
 * hypervisor: known characters, attributes and cursor states go into guest
 * text memory and the CRTC/attribute registers, and the pixels that come
 * out are checked - glyphs (against the IBM VGA font's bytes and as
 * checksums), the 9th column, colours, palette registers, blinking, the
 * cursor's place and shape, out-of-range register values, and random
 * register/memory contents (for the sanitizers). Writes the test screen as
 * PNG files for a person to look at.
 *
 * Built with -DHAVE_SDL2 as well: then the Linux window (src/ui_sdl.h) is
 * opened under SDL's "dummy" video driver, a frame drawn, and synthetic key
 * and mouse events go through its translation to the PS/2 queue.
 *
 *   test_display OUTDIR
 */
#include "control_stub.h"
#include "dev/font_vga16.h"   /* the font dev_display.c draws with */
#ifdef HAVE_SDL2
#include "../src/ui_sdl.h"
#endif
#ifdef HAVE_SDL2   /* host_record.c is not linked here: the window's E/C keys answer "not here" */
int host_screenshot(const char *name, char *msg, size_t n) { (void)name; snprintf(msg, n, "not in this test"); return 0; }
int host_record_toggle(char *msg, size_t n) { snprintf(msg, n, "not in this test"); return 0; }
int host_record_active(void) { return 0; }
#endif

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t px[TEXT_FB_W * TEXT_FB_H];
#define PX(x, y) px[(size_t)(y) * TEXT_FB_W + (size_t)(x)]

static void put(int row, int col, uint8_t ch, uint8_t at) { wr16(0xB8000 + (uint32_t)(row * 80 + col) * 2, (uint16_t)(at << 8 | ch)); }
static void puts_at(int row, int col, const char *s, uint8_t at) { while (*s) put(row, col++, (uint8_t)*s++, at); }
static void crtc_w(uint8_t i, uint8_t v) { bus_out(0x3D4, 1, i); bus_out(0x3D5, 1, v); }
static void ar_w(uint8_t i, uint8_t v) { bus_in(0x3DA, 1); bus_out(0x3C0, 1, i); bus_out(0x3C0, 1, v); }

/* FNV-1a over one cell's 9x16 pixels */
static uint32_t cell_sum(int row, int col)
{
    uint32_t h = 2166136261u;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 9; x++) {
            uint32_t p = PX(col * 9 + x, row * 16 + y);
            for (int k = 0; k < 4; k++) h = (h ^ ((p >> (8 * k)) & 0xFF)) * 16777619u;
        }
    return h;
}
/* the cell's pixels as glyph bits (1 = fg), 9 wide, bit 8 leftmost */
static unsigned cell_row(int row, int col, int y, uint32_t fg)
{
    unsigned b = 0;
    for (int x = 0; x < 9; x++) b = b << 1 | (PX(col * 9 + x, row * 16 + y) == fg);
    return b;
}
static int cell_is(int row, int col, uint32_t c)
{
    for (int y = 0; y < 16; y++) for (int x = 0; x < 9; x++) if (PX(col * 9 + x, row * 16 + y) != c) return 0;
    return 1;
}

static void screen_init(void)
{
    for (int i = 0; i < 2000; i++) wr16(0xB8000 + (uint32_t)i * 2, 0x0720);
    puts_at(0, 0, "Hello, VGA text from vslop!", 0x07);
    puts_at(1, 0, "Box:", 0x07);
    static const uint8_t box[] = { 0xC9, 0xCD, 0xCD, 0xCB, 0xCD, 0xBB, ' ', 0xDA, 0xC4, 0xC2, 0xC4, 0xBF, ' ', 0xB0, 0xB1, 0xB2, 0xDB, 0 };
    for (int i = 0; box[i]; i++) put(1, 5 + i, box[i], 0x1F);
    puts_at(2, 0, "Yellow on blue", 0x1E);
    puts_at(2, 20, "Blink!", 0x8E);
    puts_at(2, 30, "Bright bg?", 0xC0);
    for (int a = 0; a < 16; a++) { put(3, a * 2, 0xDB, (uint8_t)a); put(3, a * 2 + 1, 0xDB, (uint8_t)a); }
    for (int c = 0; c < 256; c++) put(5 + c / 64, 8 + c % 64, (uint8_t)c, 0x0A);
    puts_at(10, 0, "C:\\>", 0x07);
    wr16(0x460, 0x0E0F);           /* BIOS cursor shape: lines 14-15 */
    wr8(0x450, 4); wr8(0x451, 10); /* BIOS cursor at row 10, column 4 */
}

static void write_png(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    CHECK(vga_screenshot(path), "screenshot %s", path);
}

static void test_text(const char *dir)
{
    dac_init();
    blink_on = 1;
    screen_init();
    int w = 0, h = 0;
    CHECK(display_size(&w, &h) == DISPLAY_TEXT && w == 720 && h == 400, "text size %dx%d", w, h);
    text_fb_render(px, 0);

    /* glyphs: 'H' is the IBM VGA font's H, in light grey on black */
    static const uint8_t H[16] = { 0, 0, 0xC6, 0xC6, 0xC6, 0xC6, 0xFE, 0xC6, 0xC6, 0xC6, 0xC6, 0xC6, 0, 0, 0, 0 };
    int ok = 1;
    for (int y = 0; y < 16; y++) ok &= cell_row(0, 0, y, 0xAAAAAA) == (unsigned)H[y] << 1;
    CHECK(ok, "H glyph");
    CHECK(PX(0, 0) == 0 && PX(0, 2) == 0xAAAAAA, "H colours %06X %06X", PX(0, 0), PX(0, 2));
    /* checksums of a few cells (fixed: a change to the font or the renderer shows here) */
    uint32_t s_H = cell_sum(0, 0), s_g = cell_sum(5, 8 + 'g' - 64), s_box = cell_sum(1, 5), s_sp = cell_sum(0, 5);
    fprintf(stderr, "sums: H %08X g %08X box %08X space %08X\n", s_H, s_g, s_box, s_sp);
    CHECK(s_H == 0x5FB8BD87u && s_g == 0x0CD46AA8u && s_box == 0xD94A8FA6u, "glyph checksums");

    /* the 9th column: line drawing C0h-DFh repeats the 8th, others are background */
    uint32_t fgw = 0xFFFFFF, bgb = 0x0000AA;
    CHECK(PX(6 * 9 + 7, 16 + 6) == fgw && PX(6 * 9 + 8, 16 + 6) == fgw && PX(6 * 9 + 8, 16 + 7) == bgb,
          "CD (double line) joins across the 9th column");
    CHECK(PX(5 * 9 + 8, 16 + 6) == fgw && PX(5 * 9 + 8, 16 + 7) == bgb, "C9: 9th column repeats the 8th");
    CHECK(PX(13 * 9 + 8, 16 + 7) == fgw, "C4 joins");
    CHECK(PX(18 * 9 + 7, 16) == fgw && PX(18 * 9 + 8, 16) == bgb, "B0 (not C0-DF): 9th column is background");
    CHECK(PX(0 * 9 + 8, 2 + 16 * 0) == 0, "H: 9th column background");
    ar_w(0x10, 0x08);   /* mode control: blink on, line graphics off */
    text_fb_render(px, 0);
    CHECK(PX(13 * 9 + 8, 16 + 7) == bgb && PX(13 * 9 + 7, 16 + 7) == fgw, "line graphics off: no join");
    ar_w(0x10, 0x0C);

    /* colours: the 16 attribute colours are the EGA/CGA ones */
    static const uint32_t ega[16] = { 0x000000, 0x0000AA, 0x00AA00, 0x00AAAA, 0xAA0000, 0xAA00AA, 0xAA5500, 0xAAAAAA,
                                      0x555555, 0x5555FF, 0x55FF55, 0x55FFFF, 0xFF5555, 0xFF55FF, 0xFFFF55, 0xFFFFFF };
    text_fb_render(px, 0);
    ok = 1;
    for (int a = 0; a < 16; a++) ok &= cell_is(3, a * 2, ega[a]);
    CHECK(ok, "16 colours");
    CHECK(PX(0, 2 * 16 + 4) == 0x0000AA && cell_row(2, 0, 4, 0xFFFF55) != 0, "yellow on blue");

    /* blink: shown at ms 0 and in the first 229 ms, hidden in the next */
    uint32_t s_blink = cell_sum(2, 20);
    CHECK(!cell_is(2, 20, 0), "blinking text shown at 0");
    text_fb_render(px, 300);
    CHECK(cell_is(2, 20, 0x000000), "blinking text hidden at 300 ms (background colour 0, not 8)");
    CHECK(cell_is(2, 30, ega[4]), "C0 attribute with blink on: red background (bit 7 = blink), black text hidden");
    text_fb_render(px, 500);
    CHECK(cell_sum(2, 20) == s_blink, "blinking text back at 500 ms");
    /* blink off through the attribute register: bright backgrounds instead */
    ar_w(0x10, 0x04);
    text_fb_render(px, 300);
    CHECK(PX(20 * 9, 2 * 16) == ega[8] && !cell_is(2, 20, ega[8]), "blink off (register): grey background, text shown");
    CHECK(PX(30 * 9 + 8, 2 * 16) == ega[12], "blink off: C0 = light red background");
    ar_w(0x10, 0x0C);
    vga.ar_set &= (uint8_t)~2;   /* back to the BIOS setting */
    blink_on = 0;                /* INT 10h AX=1003h BL=0 */
    text_fb_render(px, 300);
    CHECK(PX(20 * 9, 2 * 16) == ega[8], "blink off (BIOS): bright background");
    blink_on = 1;

    /* the cursor: BIOS position and shape, foreground colour */
    text_fb_render(px, 0);
    CHECK(cell_row(10, 4, 14, 0xAAAAAA) == 0x1FF && cell_row(10, 4, 15, 0xAAAAAA) == 0x1FF &&
          cell_row(10, 4, 13, 0xAAAAAA) == 0, "BIOS cursor lines 14-15");
    text_fb_render(px, 120);
    CHECK(cell_row(10, 4, 14, 0xAAAAAA) == 0, "cursor off at 120 ms");
    text_fb_render(px, 230);
    CHECK(cell_row(10, 4, 14, 0xAAAAAA) == 0x1FF, "cursor on at 230 ms");
    wr16(0x460, 0x0607);   /* CGA shape: doubled to 12-15 */
    text_fb_render(px, 0);
    CHECK(cell_row(10, 4, 12, 0xAAAAAA) == 0x1FF && cell_row(10, 4, 11, 0xAAAAAA) == 0, "CGA cursor shape doubled");
    wr16(0x460, 0x2000);   /* hidden */
    text_fb_render(px, 0);
    CHECK(cell_is(10, 4, 0), "BIOS cursor hidden");
    wr16(0x460, 0x0E0F);
    wr8(0x451, 30);        /* row 30: off screen */
    text_fb_render(px, 0);
    CHECK(cell_is(10, 4, 0), "BIOS cursor off screen: none");
    wr8(0x451, 10);
    /* the CRTC: position relative to the display start, shape registers */
    crtc_w(0x0E, 0); crtc_w(0x0F, 80 * 2 + 40);
    text_fb_render(px, 0);
    CHECK(cell_is(10, 4, 0) && cell_row(2, 40, 15, 0xAAAAAA) == 0x1FF, "CRTC cursor at row 2 col 40");
    crtc_w(0x0E, 0x07); crtc_w(0x0F, 0xD0);   /* 2000: just past the screen, how programs hide it */
    text_fb_render(px, 0);
    CHECK(cell_row(2, 40, 15, 0xAAAAAA) == 0 && cell_is(24, 79, 0), "CRTC cursor at 2000: none");
    crtc_w(0x0E, 0); crtc_w(0x0F, 81);
    crtc_w(0x0A, 0); crtc_w(0x0B, 31);         /* whole cell; end past 15 is clipped */
    text_fb_render(px, 0);
    CHECK(cell_row(1, 1, 0, 0xAAAAAA) == 0x1FF && cell_row(1, 1, 15, 0xAAAAAA) == 0x1FF, "block cursor");
    crtc_w(0x0A, 10); crtc_w(0x0B, 5);         /* start after end: none */
    text_fb_render(px, 0);
    CHECK(cell_row(1, 1, 0, 0xAAAAAA) != 0x1FF && cell_row(1, 1, 12, 0xAAAAAA) != 0x1FF, "start > end: no cursor");
    crtc_w(0x0A, 0x2E); crtc_w(0x0B, 0x0F);    /* bit 5: off */
    text_fb_render(px, 0);
    CHECK(cell_row(1, 1, 14, 0xAAAAAA) != 0x1FF, "CRTC cursor off bit");
    crtc_w(0x0A, 0x1E); crtc_w(0x0B, 0x1F);    /* start 30: below the cell */
    text_fb_render(px, 0);
    CHECK(cell_row(1, 1, 15, 0xAAAAAA) != 0x1FF, "start beyond the cell: no cursor");
    /* display start: the screen scrolls; out-of-range values wrap in the 16 KB */
    crtc_w(0x0C, 0); crtc_w(0x0D, 80);
    text_fb_render(px, 0);
    ok = 1;
    for (int y = 0; y < 16; y++) ok &= cell_row(0, 0, y, 0xAAAAAA) == (unsigned)font_vga16['B'][y] << 1;
    CHECK(ok, "display start 80: row 1 ('Box:') at the top");
    crtc_w(0x0C, 0xFF); crtc_w(0x0D, 0xFF);
    crtc_w(0x0E, 0xFF); crtc_w(0x0F, 0xFF);
    text_fb_render(px, 0);   /* (the sanitizers watch this one) */
    crtc_reset();

    /* the attribute palette and the DAC */
    ar_w(1, 0x3F);                                   /* colour 1 -> DAC 3Fh */
    bus_out(0x3C8, 1, 0x3F); bus_out(0x3C9, 1, 63); bus_out(0x3C9, 1, 0); bus_out(0x3C9, 1, 32);
    text_fb_render(px, 0);
    CHECK(cell_is(3, 2, 0xFF0082), "palette register 1 -> DAC 3Fh: %06X", PX(18, 48));
    CHECK(cell_is(3, 0, 0x000000) && cell_is(3, 4, 0x000000), "other palette registers (still 0) -> DAC 0");
    for (int i = 0; i < 16; i++) ar_w((uint8_t)i, (uint8_t)i);
    vga.ar_set = 0;
    dac_init();
    /* INT 10h AX=1010h writes DAC entries directly: colour 14 */
    dac[14][0] = 0; dac[14][1] = 63; dac[14][2] = 0;
    text_fb_render(px, 0);
    CHECK(cell_is(3, 28, 0x00FF00), "DAC 14 changed: %06X", PX(28 * 9, 48));
    dac_init();

    /* the whole picture, as -screenshot and "screen" give it */
    text_fb_render(px, 0);
    int cw, ch;
    uint32_t *cap = vga_capture(&cw, &ch);
    CHECK(cap && cw == 720 && ch == 400 && !memcmp(cap, px, sizeof px), "vga_capture in text mode");
    free(cap);
    if (dir) write_png(dir, "display_text.png");
    /* render into a buffer of the wrong size (the mode changed in between): black, no overrun */
    static uint32_t small[320 * 200];
    small[5] = 0x123456;
    display_render(small, 320, 200, 0);
    CHECK(small[5] == 0, "size mismatch: black");
}

static void test_13h(const char *dir)
{
    vga_mode = 0x13;
    dac_init();
    uint8_t *vm = gpa_fixed(0xA0000, 64000);
    for (int y = 0; y < 200; y++) for (int x = 0; x < 320; x++) vm[y * 320 + x] = (uint8_t)((x / 20) + 16 * (y / 50));
    int w, h;
    CHECK(display_size(&w, &h) == DISPLAY_13H && w == 320 && h == 200, "13h size");
    static uint32_t p[320 * 200];
    display_render(p, w, h, 0);
    CHECK(p[0] == 0 && p[20] == 0x0000AA && p[15 * 20] == 0xFFFFFF, "13h colours");
    if (dir) write_png(dir, "display_13h.png");
    vga_mode = 3;
}

/* random register and memory contents: must never read or write outside */
static void test_random(void)
{
    srand(1);
    for (int n = 0; n < 300; n++) {
        for (int i = 0; i < 64; i++) wr16(0xB8000 + (uint32_t)(rand() % 0x4000) * 2, (uint16_t)rand());
        crtc_w((uint8_t)(rand() % 0x20), (uint8_t)rand());
        ar_w((uint8_t)(rand() % 0x20), (uint8_t)rand());
        wr16(0x450, (uint16_t)rand()); wr16(0x460, (uint16_t)rand());
        blink_on = (uint8_t)(rand() & 1);
        text_fb_render(px, (uint32_t)rand());
    }
    crtc_reset();
    vga.ar_set = 0;
    CHECK(1, "random");
}

#ifdef HAVE_SDL2
/* what the PS/2 queue holds now, as "E0 4B/4B00 CB ..." (make codes with a
 * key word show it); emptied */
static const char *queued(void)
{
    static char s[512];
    size_t n = 0;
    s[0] = 0;
    while (kq_r != kq_w && n < sizeof s - 16) {
        KbdByte b = kq[kq_r++ % 128];
        n += (size_t)snprintf(s + n, sizeof s - n, n ? " %02X" : "%02X", b.b);
        if (b.has_key) n += (size_t)snprintf(s + n, sizeof s - n, "/%04X", b.key);
    }
    return s;
}
static void key(SDL_Scancode sc, unsigned mod, int down)
{
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.scancode = sc;
    e.key.keysym.mod = (Uint16)mod;
    CHECK(SDL_PushEvent(&e) == 1, "push key");
}
static void tap(SDL_Scancode sc, unsigned mod) { key(sc, mod, 1); key(sc, mod, 0); sdl_poll(host_ns()); }

static void test_sdl(const char *dir)
{
    setenv("SDL_VIDEODRIVER", "dummy", 0);   /* (SDL_VIDEODRIVER=x11 tries a real window) */
    if (!sdl_open()) { CHECK(0, "SDL window (dummy driver): %s", SDL_GetError()); return; }
    vga_mode = 3;
    dac_init();
    screen_init();
    sdl_poll(host_ns());   /* a frame */
    CHECK(sdl.tex && sdl.tw == 720 && sdl.th == 400, "window texture %dx%d", sdl.tw, sdl.th);
    CHECK(sdl.pix && sdl.pix[2 * 720] == 0xAAAAAA && sdl.pix[0] == 0, "frame drawn (the H of row 0)");
    int ww = 0, wh = 0;
    SDL_GetWindowSize(sdl.win, &ww, &wh);
    CHECK(ww > 0 && wh > 0, "window size %dx%d", ww, wh);
    (void)dir;
    if (ww == 720 && wh == 400) {   /* what reached the window: the H's top bar */
        Uint32 got[9] = { 0 };
        SDL_Rect r = { 0, 2, 9, 1 };
        int rr = SDL_RenderReadPixels(sdl.ren, &r, SDL_PIXELFORMAT_RGB888, got, 9 * 4);
        CHECK(rr == 0 && (got[0] & 0xFFFFFF) == 0xAAAAAA && (got[2] & 0xFFFFFF) == 0, "window pixels %06X %06X (%s)",
              (unsigned)got[0], (unsigned)got[2], SDL_GetCurrentVideoDriver());
    }
    queued();
    tap(SDL_SCANCODE_A, 0);
    CHECK(!strcmp(queued(), "1E/1E61 9E"), "a: %s", queued());
    tap(SDL_SCANCODE_A, KMOD_LSHIFT);
    CHECK(!strcmp(queued(), "1E/1E41 9E"), "A: %s", queued());
    tap(SDL_SCANCODE_A, KMOD_CAPS);
    CHECK(!strcmp(queued(), "1E/1E41 9E"), "Caps a");
    tap(SDL_SCANCODE_C, KMOD_LCTRL);
    CHECK(!strcmp(queued(), "2E/2E03 AE"), "Ctrl+C");
    tap(SDL_SCANCODE_X, KMOD_LALT);
    CHECK(!strcmp(queued(), "2D/2D00 AD"), "Alt+X");
    tap(SDL_SCANCODE_RETURN, 0);
    CHECK(!strcmp(queued(), "1C/1C0D 9C"), "Enter");
    tap(SDL_SCANCODE_LEFT, 0);
    CHECK(!strcmp(queued(), "E0 4B/4B00 E0 CB"), "Left: %s", queued());
    tap(SDL_SCANCODE_RCTRL, KMOD_RCTRL);
    CHECK(!*queued(), "Right Ctrl: the host key, not the guest's");
    tap(SDL_SCANCODE_LCTRL, KMOD_LCTRL);
    CHECK(!strcmp(queued(), "1D 9D"), "Left Ctrl: %s", queued());
    /* -host-key menu (0.4.3): the Menu key is the host key, Right Ctrl the guest's */
    CHECK(ui_hostkey_set("menu") == 0, "-host-key menu");
    tap(SDL_SCANCODE_RCTRL, KMOD_RCTRL);
    CHECK(!strcmp(queued(), "E0 1D E0 9D"), "Right Ctrl with -host-key menu: the guest's (%s)", queued());
    key(SDL_SCANCODE_APPLICATION, 0, 1);
    tap(SDL_SCANCODE_P, 0);
    key(SDL_SCANCODE_APPLICATION, 0, 0);
    sdl_poll(host_ns());
    CHECK(!*queued() && ctl_paused, "Menu+P pauses; the guest sees neither (%s)", queued());
    key(SDL_SCANCODE_APPLICATION, 0, 1); tap(SDL_SCANCODE_P, 0); key(SDL_SCANCODE_APPLICATION, 0, 0); sdl_poll(host_ns());
    CHECK(!ctl_paused, "Menu+P resumes");
    ui_hostkey_set("rctrl");
    tap(SDL_SCANCODE_LSHIFT, KMOD_LSHIFT);
    CHECK(!strcmp(queued(), "2A AA"), "Left Shift");
    tap(SDL_SCANCODE_F1, 0);
    CHECK(!strcmp(queued(), "3B/3B00 BB"), "F1");
    tap(SDL_SCANCODE_F10, KMOD_LSHIFT);
    CHECK(!strcmp(queued(), "44/5D00 C4"), "Shift+F10: %s", queued());
    tap(SDL_SCANCODE_KP_7, KMOD_NUM);
    CHECK(!strcmp(queued(), "47/4737 C7"), "keypad 7, Num Lock");
    tap(SDL_SCANCODE_KP_7, 0);
    CHECK(!strcmp(queued(), "47/4700 C7"), "keypad Home");
    tap(SDL_SCANCODE_KP_ENTER, 0);
    CHECK(!strcmp(queued(), "E0 1C/1C0D E0 9C"), "keypad Enter");
    tap(SDL_SCANCODE_PRINTSCREEN, 0);
    CHECK(!strcmp(queued(), "E0 37 E0 B7"), "Print Screen: %s", queued());
    tap(SDL_SCANCODE_LGUI, KMOD_LGUI);
    CHECK(!strcmp(queued(), "E0 5B E0 DB"), "Windows key");
    tap(SDL_SCANCODE_GRAVE, KMOD_LSHIFT);
    CHECK(!strcmp(queued(), "29/297E A9"), "~");
    CHECK(rd8(0x417) == 2, "shift flags: left Shift %02X", rd8(0x417));
    /* F11 and F12 are the guest's now (owner, 2026-12-19): make and break, BIOS words 8500h/8600h */
    ATOM_XCHG(&g_reset, 0);
    tap(SDL_SCANCODE_F11, 0);
    CHECK(!g_reset && !strcmp(queued(), "57/8500 D7"), "F11 to the guest: %s", queued());
    tap(SDL_SCANCODE_F12, 0);
    CHECK(!strcmp(queued(), "58/8600 D8"), "F12 to the guest: %s", queued());
    tap(SDL_SCANCODE_V, KMOD_LCTRL | KMOD_LSHIFT);
    CHECK(strstr(queued(), "2F") != NULL, "Ctrl+Shift+V to the guest");
    /* the host key, Right Ctrl: never the guest's; + R resets on the second press within 5 s */
    key(SDL_SCANCODE_RCTRL, KMOD_RCTRL, 1);
    tap(SDL_SCANCODE_R, KMOD_RCTRL);
    key(SDL_SCANCODE_RCTRL, 0, 0);
    sdl_poll(host_ns());
    CHECK(!g_reset && !*queued() && sdl.ask.cmd == VMC_RESET, "Right Ctrl+R once: asks, no reset");
    CHECK(strstr(SDL_GetWindowTitle(sdl.win), "again within 5 s to RESET") != NULL, "title asks: %s", SDL_GetWindowTitle(sdl.win));
    tap(SDL_SCANCODE_A, 0);
    CHECK(!sdl.ask.cmd && !strcmp(queued(), "1E/1E61 9E"), "another key: no reset, the key the guest's: %s", queued());
    for (int i = 0; i < 2; i++) {
        key(SDL_SCANCODE_RCTRL, KMOD_RCTRL, 1);
        tap(SDL_SCANCODE_R, KMOD_RCTRL);
        key(SDL_SCANCODE_RCTRL, 0, 0);
        sdl_poll(host_ns());
    }
    CHECK(g_reset && !*queued() && !sdl.ask.cmd, "Right Ctrl+R twice: reset");
    ATOM_XCHG(&g_reset, 0);
    /* + P pauses and resumes; + Del sends Ctrl+Alt+Del */
    key(SDL_SCANCODE_RCTRL, KMOD_RCTRL, 1); tap(SDL_SCANCODE_P, KMOD_RCTRL); key(SDL_SCANCODE_RCTRL, 0, 0); sdl_poll(host_ns());
    CHECK(ctl_paused && strstr(SDL_GetWindowTitle(sdl.win), "Paused"), "Right Ctrl+P pauses: %s", SDL_GetWindowTitle(sdl.win));
    key(SDL_SCANCODE_RCTRL, KMOD_RCTRL, 1); tap(SDL_SCANCODE_P, KMOD_RCTRL); key(SDL_SCANCODE_RCTRL, 0, 0); sdl_poll(host_ns());
    CHECK(!ctl_paused && !*queued(), "... and resumes");
    key(SDL_SCANCODE_RCTRL, KMOD_RCTRL, 1); tap(SDL_SCANCODE_DELETE, KMOD_RCTRL); key(SDL_SCANCODE_RCTRL, 0, 0); sdl_poll(host_ns());
    CHECK(!strcmp(queued(), "1D 38 E0 53 E0 D3 B8 9D"), "Right Ctrl+Del: Ctrl+Alt+Del: %s", queued());
    SDL_SetClipboardText("hi\r\n");   /* (the dummy driver may keep no clipboard: either way, no V) */
    key(SDL_SCANCODE_RCTRL, KMOD_RCTRL, 1);
    tap(SDL_SCANCODE_V, KMOD_RCTRL);
    key(SDL_SCANCODE_RCTRL, 0, 0);
    sdl_poll(host_ns());
    char typed[512];
    snprintf(typed, sizeof typed, "%s", queued());
    CHECK(!strstr(typed, "2F"), "Right Ctrl+V: no V");
    for (int i = 0; i < 10; i++) { stub_now += 5000000ull; sdl_poll(stub_now); }
    const char *t = queued();
    snprintf(typed + strlen(typed), sizeof typed - strlen(typed), "%s%s", *typed && *t ? " " : "", t);
    CHECK(!*typed || !strcmp(typed, "23/2368 A3 17/1769 97 1C/1C0D 9C"), "paste typed: %s", typed);
    /* the mouse: a click captures (no -usb), motion goes to the PS/2 mouse, Right Ctrl alone releases */
    g_usb = 0;
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_MOUSEBUTTONDOWN; e.button.button = SDL_BUTTON_LEFT; e.button.state = SDL_PRESSED;
    SDL_PushEvent(&e);
    sdl_poll(host_ns());
    CHECK(sdl.cap == 1 && m_btn == 0, "click captures, not a click");
    acc_dx = acc_dy = 0;
    memset(&e, 0, sizeof e);
    e.type = SDL_MOUSEMOTION; e.motion.xrel = 5; e.motion.yrel = -3;
    SDL_PushEvent(&e);
    while (SDL_PollEvent(&e)) sdl_event(&e);   /* without sdl_poll's mouse_flush */
    CHECK(acc_dx == 5 && acc_dy == -3, "motion %d,%d", (int)acc_dx, (int)acc_dy);
    memset(&e, 0, sizeof e);
    e.type = SDL_MOUSEBUTTONDOWN; e.button.button = SDL_BUTTON_RIGHT; e.button.state = SDL_PRESSED;
    SDL_PushEvent(&e);
    while (SDL_PollEvent(&e)) sdl_event(&e);
    CHECK(m_btn == 2, "right button");
    CHECK(strstr(SDL_GetWindowTitle(sdl.win), "mouse captured (Right Ctrl releases)") != NULL, "title: %s", SDL_GetWindowTitle(sdl.win));
    tap(SDL_SCANCODE_RCTRL, 0);
    CHECK(sdl.cap == 0 && !*queued(), "Right Ctrl alone releases, the guest sees nothing");
    m_btn = 0; acc_dx = acc_dy = 0;
    /* mode change: the texture follows */
    vga_mode = 0x13;
    sdl.next_frame = 0;
    sdl_poll(host_ns());
    CHECK(sdl.tw == 320 && sdl.th == 200, "13h texture");
    /* the user resizes the window: it keeps that size, the picture gets
     * bars, and 300 ms later the guest is asked (virtio-gpu) */
    int keep_virtio = g_vga_virtio;
    g_vga_virtio = 1;
    memset(&e, 0, sizeof e);
    e.type = SDL_WINDOWEVENT; e.window.event = SDL_WINDOWEVENT_SIZE_CHANGED; e.window.data1 = 1000; e.window.data2 = 700;
    SDL_PushEvent(&e);
    SDL_SetWindowSize(sdl.win, 1000, 700);
    sdl_poll(stub_now);
    CHECK(sdl.user_sized && sdl.ask_at, "user's resize noted, the request waits");
    CHECK(vgpu.so[0].disp_w != 1000, "not asked at once");
    stub_now += 400000000ull;
    sdl_poll(stub_now);
    CHECK(!sdl.ask_at && vgpu.so[0].disp_w == 1000 && vgpu.so[0].disp_h == 700, "asked after 300 ms: %ux%u", vgpu.so[0].disp_w, vgpu.so[0].disp_h);
    vga_mode = 3;
    sdl.next_frame = 0;
    sdl_poll(host_ns());
    SDL_GetWindowSize(sdl.win, &ww, &wh);
    CHECK(sdl.tw == 720 && ww == 1000 && wh == 700, "mode change: the window keeps the user's size (%dx%d)", ww, wh);
    {   /* 720x400 in 1000x700: 1000x555 at y 72; black above */
        Uint32 px[2] = { 0, 0 };
        SDL_Rect r0 = { 500, 10, 1, 1 }, r1 = { 0, 72 + 3, 1, 1 };
        int a0 = SDL_RenderReadPixels(sdl.ren, &r0, SDL_PIXELFORMAT_RGB888, &px[0], 4);
        int a1 = SDL_RenderReadPixels(sdl.ren, &r1, SDL_PIXELFORMAT_RGB888, &px[1], 4);
        CHECK(a0 == 0 && a1 == 0 && (px[0] & 0xFFFFFF) == 0 && (px[1] & 0xFFFFFF) == 0xAAAAAA,
              "bar black, picture below it (%06X %06X)", (unsigned)px[0], (unsigned)px[1]);
    }
    g_vga_virtio = keep_virtio;
    /* the X (-close ask): the power button first, then off */
    memset(&e, 0, sizeof e);
    e.type = SDL_QUIT;
    SDL_PushEvent(&e);
    sdl_poll(host_ns());
    CHECK(!g_quit && sdl.close_presses == 1, "first X: not quitting");
    SDL_PushEvent(&e);
    sdl_poll(host_ns());
    CHECK(g_quit, "second X: off");
    g_quit = 0;
    sdl_close();
}
#endif

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : NULL;
    stub_machine(1);
    g_usb = 0;
    test_text(dir);
    test_13h(dir);
    test_random();
    screen_init();
    crtc_reset();
#ifdef HAVE_SDL2
    test_sdl(dir);
#endif
    printf("%d checks, %d failed%s\n", checks, fails,
#ifdef HAVE_SDL2
           " (with the SDL2 window)"
#else
           " (no SDL2: window not tested)"
#endif
           );
    return fails ? 1 : 0;
}
