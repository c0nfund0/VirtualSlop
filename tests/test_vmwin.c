/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmwin.c - src/ui_vmwin.h, the VM window's platform-free part: the
 * host key (Right Ctrl) and what it eats, the commands its chords give,
 * asking by pressing twice (SDL), the VM's name and the title, -menu;
 * src/ui_altgr.h, AltGr's made-up left Ctrl kept from the guest.
 * Run by tests/test_vmwin.sh.
 */
#include <stdio.h>
#include "ui_vmwin.h"
#include "ui_altgr.h"
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"   /* manager_core.h: a header of static functions */
#endif

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define HOST 1
#define R_ID 0x13
static int hk(UiHostKeyState *k, int host, int key, int id, int down) { return ui_hostkey(k, host, key, id, down, 0); }

/* ---- AltGr (ui_altgr.h): what the guest is sent, as text: "C+" left Ctrl
 * down, "A-" right Alt up, "7+" any other key (its scan code's name here) */
static char ag_log[256];
static void ag_put(const UiAltGrKey *o, int n)
{
    for (int i = 0; i < n; i++) {
        size_t l = strlen(ag_log);
        snprintf(ag_log + l, sizeof ag_log - l, "%s%c%c", l ? " " : "",
                 o[i].kind == UI_AG_LCTRL ? 'C' : o[i].kind == UI_AG_RALT ? 'A' : (char)o[i].wp, o[i].down ? '+' : '-');
    }
}
/* one key: K 'C' left Ctrl, 'A' right Alt, 'R' right Ctrl, else a key named by its character */
static void ag(UiAltGr *g, char k, int down, uint32_t t, int queued)
{
    int sc = k == 'C' || k == 'R' ? 0x1D : k == 'A' ? 0x38 : 0x08, ext = k == 'A' || k == 'R';
    UiAltGrKey e = { ui_altgr_kind(sc, ext), down, t, 0, (uintptr_t)(unsigned char)k, 0 }, o[2];
    int n = ui_altgr_feed(g, &e, queued, o);
    if (n < 0 || n > 2) { printf("FAIL: %d events\n", n); fails++; return; }
    ag_put(o, n);
}
static void ag_timer(UiAltGr *g) { UiAltGrKey o; ag_put(&o, ui_altgr_flush(g, &o)); }
#define AG_CHECK(want, what) do { CHECK(!strcmp(ag_log, want), "altgr %s: guest saw \"%s\", want \"%s\"", what, ag_log, want); \
                                   ag_log[0] = 0; } while (0)

static void test_altgr(void)
{
    UiAltGr g;
    memset(&g, 0, sizeof g);
    ag_log[0] = 0;
    CHECK(ui_altgr_kind(0x1D, 0) == UI_AG_LCTRL && ui_altgr_kind(0x1D, 1) == UI_AG_OTHER &&
          ui_altgr_kind(0x38, 1) == UI_AG_RALT && ui_altgr_kind(0x38, 0) == UI_AG_OTHER, "altgr: which key is which");
    /* AltGr+7 ({ on a Finnish layout), right Alt already queued behind the made-up Ctrl both ways */
    ag(&g, 'C', 1, 100, UI_AG_Q_RALT); ag(&g, 'A', 1, 100, UI_AG_Q_NONE);
    ag(&g, '7', 1, 150, UI_AG_Q_NONE); ag(&g, '7', 0, 200, UI_AG_Q_NONE);
    ag(&g, 'C', 0, 250, UI_AG_Q_RALT); ag(&g, 'A', 0, 250, UI_AG_Q_NONE);
    AG_CHECK("A+ 7+ 7- A-", "queued");
    CHECK(!g.pending && !g.guest_ctrl && g.dropped == 2, "altgr: both Ctrls dropped");
    /* a low-level hook in between: the Ctrl read before its right Alt is queued, both ways
     * (before: the Ctrl went down to the guest, Ctrl+AltGr+7 typed nothing) */
    ag(&g, 'C', 1, 300, UI_AG_Q_NONE);
    CHECK(g.pending, "altgr: a lone left Ctrl is held back");
    AG_CHECK("", "held back");
    ag(&g, 'A', 1, 300, UI_AG_Q_NONE); ag(&g, '<', 1, 350, UI_AG_Q_NONE); ag(&g, '<', 0, 400, UI_AG_Q_NONE);
    ag(&g, 'C', 0, 450, UI_AG_Q_NONE); ag(&g, 'A', 0, 450, UI_AG_Q_NONE);
    AG_CHECK("A+ <+ <- A-", "hook in between");
    CHECK(!g.pending && !g.guest_ctrl, "altgr: nothing held after");
    /* held back at the press, queued at the release (before: the key-up dropped, the guest's Ctrl stuck) */
    ag(&g, 'C', 1, 500, UI_AG_Q_NONE); ag(&g, 'A', 1, 500, UI_AG_Q_NONE);
    ag(&g, 'C', 0, 600, UI_AG_Q_RALT); ag(&g, 'A', 0, 600, UI_AG_Q_NONE);
    AG_CHECK("A+ A-", "mixed");
    /* right Alt later than the timer: the Ctrl went on, so its key-up does too (never stuck) */
    ag(&g, 'C', 1, 700, UI_AG_Q_NONE); ag_timer(&g); ag(&g, 'A', 1, 700, UI_AG_Q_NONE);
    ag(&g, 'C', 0, 800, UI_AG_Q_RALT); ag(&g, 'A', 0, 800, UI_AG_Q_NONE);
    AG_CHECK("C+ A+ C- A-", "right Alt too late");
    /* AltGr held: the repeats come as pairs too */
    ag(&g, 'C', 1, 900, UI_AG_Q_RALT); ag(&g, 'A', 1, 900, UI_AG_Q_NONE);
    ag(&g, 'C', 1, 1400, UI_AG_Q_NONE); ag(&g, 'A', 1, 1400, UI_AG_Q_NONE);
    ag(&g, 'C', 1, 1430, UI_AG_Q_RALT); ag(&g, 'A', 1, 1430, UI_AG_Q_NONE);
    ag(&g, 'C', 0, 1500, UI_AG_Q_RALT); ag(&g, 'A', 0, 1500, UI_AG_Q_NONE);
    AG_CHECK("A+ A+ A+ A-", "repeats");
    /* a real left Ctrl: Ctrl+C typed - held back, then sent before the C, in order */
    ag(&g, 'C', 1, 2000, UI_AG_Q_NONE); ag(&g, 'c', 1, 2080, UI_AG_Q_NONE); ag(&g, 'c', 0, 2120, UI_AG_Q_NONE);
    ag(&g, 'C', 0, 2200, UI_AG_Q_NONE);
    AG_CHECK("C+ c+ c- C-", "Ctrl+C");
    /* ... with the C already queued behind it: at once */
    ag(&g, 'C', 1, 2300, UI_AG_Q_OTHER);
    AG_CHECK("C+", "Ctrl, C queued");
    ag(&g, 'c', 1, 2301, UI_AG_Q_NONE); ag(&g, 'c', 0, 2350, UI_AG_Q_NONE); ag(&g, 'C', 0, 2400, UI_AG_Q_NONE);
    AG_CHECK("c+ c- C-", "Ctrl, C queued: the rest");
    /* left Ctrl alone, held: the timer sends it; its repeats go at once */
    ag(&g, 'C', 1, 3000, UI_AG_Q_NONE); ag_timer(&g); ag_timer(&g);
    ag(&g, 'C', 1, 3500, UI_AG_Q_NONE); ag(&g, 'C', 1, 3530, UI_AG_Q_NONE);
    CHECK(!g.pending, "altgr: a held left Ctrl's repeats are not held back");
    ag(&g, 'C', 0, 3600, UI_AG_Q_NONE);
    AG_CHECK("C+ C+ C+ C-", "Ctrl alone");
    /* a real left Ctrl, then AltGr (Ctrl+AltGr pressed on purpose): a right Alt with another time is no made-up one */
    ag(&g, 'C', 1, 4000, UI_AG_Q_NONE); ag(&g, 'A', 1, 4100, UI_AG_Q_NONE);
    ag(&g, 'A', 0, 4200, UI_AG_Q_NONE); ag(&g, 'C', 0, 4300, UI_AG_Q_NONE);
    AG_CHECK("C+ A+ A- C-", "Ctrl then AltGr");
    /* a quick tap of the left Ctrl: down held back, the up sends both */
    ag(&g, 'C', 1, 4400, UI_AG_Q_NONE); ag(&g, 'C', 0, 4410, UI_AG_Q_NONE);
    AG_CHECK("C+ C-", "Ctrl tapped");
    /* the focus lost while one is held back: forgotten, and its key-up (if it comes) dropped */
    ag(&g, 'C', 1, 4500, UI_AG_Q_NONE); ui_altgr_unfocus(&g); ag_timer(&g); ag(&g, 'C', 0, 4600, UI_AG_Q_NONE);
    AG_CHECK("", "focus lost");
    /* right Ctrl (the host key), right Alt alone and other keys: untouched */
    ag(&g, 'R', 1, 5000, UI_AG_Q_NONE); ag(&g, 'R', 0, 5050, UI_AG_Q_NONE);
    ag(&g, 'A', 1, 5100, UI_AG_Q_NONE); ag(&g, 'A', 0, 5150, UI_AG_Q_NONE);
    AG_CHECK("R+ R- A+ A-", "others");
    CHECK(!g.pending && !g.guest_ctrl, "altgr: nothing held at the end");
}

int main(void)
{
    UiHostKeyState k;
    ui_hostkey_reset(&k);
    /* plain keys, F11 among them, pass */
    CHECK(hk(&k, 0, UIK_OTHER, 0x57, 1) == UI_HK_PASS && hk(&k, 0, UIK_OTHER, 0x57, 0) == UI_HK_PASS, "F11 to the guest");
    CHECK(hk(&k, 0, 'R', R_ID, 1) == UI_HK_PASS && hk(&k, 0, 'R', R_ID, 0) == UI_HK_PASS, "R alone to the guest");
    /* Right Ctrl+R: the reset command; neither key reaches the guest, its key-up neither */
    CHECK(hk(&k, HOST, 0, 0x11D, 1) == UI_HK_EAT, "host down eaten");
    CHECK(ui_hostkey(&k, HOST, 0, 0x11D, 1, 1) == UI_HK_EAT, "host repeat eaten");
    CHECK(hk(&k, 0, 'R', R_ID, 1) == VMC_RESET, "host+R: reset");
    CHECK(ui_hostkey_cmd('S') == VMC_SEAMLESS && ui_hostkey_cmd('L') == VMC_LOCK, "host+S: seamless mode, host+L: lock");
    CHECK(ui_hostkey(&k, 0, 'R', R_ID, 1, 1) == UI_HK_EAT, "host+R repeat: eaten, no second command");
    CHECK(hk(&k, HOST, 0, 0x11D, 0) == UI_HK_EAT, "host up after a chord: no release");
    CHECK(hk(&k, 0, 'R', R_ID, 0) == UI_HK_EAT, "R's key-up after the host key went up: eaten too");
    CHECK(hk(&k, 0, 'R', R_ID, 1) == UI_HK_PASS, "R again alone: the guest's");
    hk(&k, 0, 'R', R_ID, 0);
    /* host alone: release the mouse */
    hk(&k, HOST, 0, 0x11D, 1);
    CHECK(hk(&k, HOST, 0, 0x11D, 0) == VMC_RELEASE_MOUSE, "host alone releases the mouse");
    /* a key held before the host key: its key-up still the guest's */
    CHECK(hk(&k, 0, UIK_OTHER, 0x2A, 1) == UI_HK_PASS, "shift down");
    hk(&k, HOST, 0, 0x11D, 1);
    CHECK(hk(&k, 0, UIK_OTHER, 0x2A, 0) == UI_HK_PASS, "shift up during host: passes (it went down to the guest)");
    CHECK(hk(&k, 0, UIK_OTHER, 0x44, 1) == UI_HK_EAT, "host+unbound key: eaten");
    CHECK(hk(&k, 0, UIK_DEL, 0x153, 1) == VMC_CAD, "host+Del: Ctrl+Alt+Del");
    CHECK(hk(&k, 0, UIK_HOME, 0x147, 1) == VMC_MENU, "host+Home: the menu");
    hk(&k, HOST, 0, 0x11D, 0);
    CHECK(hk(&k, 0, UIK_OTHER, 0x44, 0) == UI_HK_EAT && hk(&k, 0, UIK_DEL, 0x153, 0) == UI_HK_EAT, "their key-ups eaten");
    /* every chord in the table gives its command, each command at most once */
    int seen[VMC_COUNT] = { 0 };
    for (int i = 0; i < UI_HOSTKEY_N; i++) {
        ui_hostkey_reset(&k);
        hk(&k, HOST, 0, 0x11D, 1);
        int c = hk(&k, 0, ui_hostkey_keys[i].key, 100 + i, 1);
        CHECK(c == ui_hostkey_keys[i].cmd && c > 0, "chord %s", ui_hostkey_keys[i].name);
        CHECK(c > 0 && c < VMC_COUNT && !seen[c]++, "one key per command: %s", ui_hostkey_keys[i].name);
    }
    CHECK(!strcmp(ui_hostkey_of(VMC_RESET), "Right Ctrl+R"), "menu text: %s", ui_hostkey_of(VMC_RESET));
    CHECK(!strcmp(ui_hostkey_of(VMC_POWEROFF), ""), "power off: no shortcut");
    CHECK(ui_cmd_asks(VMC_RESET) && ui_cmd_asks(VMC_POWEROFF) && !ui_cmd_asks(VMC_PAUSE), "which ask");
    /* asking by pressing twice */
    UiConfirm a = { 0, 0 };
    CHECK(!ui_confirm_press(&a, VMC_RESET, 1000) && ui_confirm_pending(&a, 1001) == VMC_RESET, "first press arms");
    CHECK(ui_confirm_press(&a, VMC_RESET, 1000 + UI_CONFIRM_NS - 1) && !ui_confirm_pending(&a, 0), "second in time runs");
    CHECK(!ui_confirm_press(&a, VMC_RESET, 5000), "armed again");
    CHECK(!ui_confirm_pending(&a, 5000 + UI_CONFIRM_NS), "expired");
    CHECK(!ui_confirm_press(&a, VMC_RESET, 6000 + 2 * UI_CONFIRM_NS), "late press arms, does not run");
    /* the name */
    char n[64];
    ui_vm_name("C:\\Users\\o\\vslop VMs\\My VM\\vm.cfg", "x.img", NULL, NULL, NULL, n, sizeof n);
    CHECK(!strcmp(n, "My VM"), "manager VM: %s", n);
    ui_vm_name("/home/o/vms/dev.cfg", NULL, NULL, NULL, NULL, n, sizeof n);
    CHECK(!strcmp(n, "dev"), "config: %s", n);
    ui_vm_name("VM.CFG", NULL, NULL, NULL, NULL, n, sizeof n);
    CHECK(!strcmp(n, "VM"), "bare vm.cfg: %s", n);
    ui_vm_name(NULL, "D:\\VirtualVM\\DEV\\DEV.vbox", "x.iso", NULL, NULL, n, sizeof n);
    CHECK(!strcmp(n, "DEV"), "disk: %s", n);
    ui_vm_name(NULL, NULL, "alpine-3.20.iso", NULL, NULL, n, sizeof n);
    CHECK(!strcmp(n, "alpine-3.20"), "cd: %s", n);
    ui_vm_name(NULL, NULL, NULL, NULL, "tests/bootdemo.img", n, sizeof n);
    CHECK(!strcmp(n, "bootdemo"), "floppy: %s", n);
    ui_vm_name(NULL, NULL, NULL, NULL, NULL, n, sizeof n);
    CHECK(!*n, "none");
    ui_vm_name(NULL, "/x/a-very-long-disk-name-that-goes-on.img", NULL, NULL, NULL, n, 8);
    CHECK(!strcmp(n, "a-very-"), "cut: %s", n);
    /* the title */
    char t[400];
    UiTitle ut;
    memset(&ut, 0, sizeof ut);
    ut.name = "DEV";
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION), "plain: %s", t);
    ut.mouse_cap = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION " - mouse captured (Right Ctrl releases)"), "captured: %s", t);
    ut.mouse_cap = 0; ut.paused = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION " - Paused (Right Ctrl+P resumes)"), "paused: %s", t);
    ut.crashed = 1; ut.crash_why = "WHvRunVirtualProcessor failed"; ut.mouse_cap = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION " - CRASHED: WHvRunVirtualProcessor failed (Right Ctrl+R resets)"), "crashed: %s", t);
    memset(&ut, 0, sizeof ut);
    ut.asking = VMC_RESET;
    ut.note = " - shutting down";
    ui_title(&ut, t, sizeof t);
    CHECK(strstr(t, "vslop " VSLOP_VERSION " - press Right Ctrl+R again within 5 s to RESET") == t && strstr(t, "shutting down"), "asking: %s", t);
    memset(&ut, 0, sizeof ut);
    ut.name = "DEV";
    ut.menu_hint = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION " - Right Ctrl: menu"), "menu hint: %s", t);
    ut.mouse_cap = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strstr(t, ": menu") && strstr(t, "Right Ctrl releases"), "captured: the capture's note instead: %s", t);
    /* -menu */
    CHECK(ui_menu_parse("auto") == UI_MENU_AUTO && ui_menu_parse("always") == UI_MENU_ALWAYS, "-menu auto|always");
    CHECK(ui_menu_parse("on") < 0 && ui_menu_parse("") < 0 && ui_menu_parse(NULL) < 0, "-menu: others refused");
    ui_title(&ut, t, 10);
    CHECK(strlen(t) == 9, "short buffer");
    /* -host-key (0.4.3): another key's name everywhere, and the key itself */
    CHECK(ui_hostkey_is_sc(0x1D, 1) && !ui_hostkey_is_sc(0x1D, 0) && ui_hostkey_is_sdl(228), "default: Right Ctrl");
    CHECK(ui_hostkey_set("bogus") < 0 && ui_hostkey_set("") < 0 && ui_hostkey_set(NULL) < 0 && ui_hostkey_set("rctrlx") < 0 &&
          ui_hostkey_is_sc(0x1D, 1), "-host-key: others refused, the key unchanged");
    CHECK(strstr(ui_hostkey_choices(), "rctrl, win, ralt+rshift, ralt") == ui_hostkey_choices() && strstr(ui_hostkey_choices(), "scrolllock") &&
          strstr(ui_hostkey_choices(), "lalt"),
          "choices: %s", ui_hostkey_choices());
    CHECK(ui_hostkey_set("Menu") == 0 && ui_hostkey_is_sc(0x5D, 1) && !ui_hostkey_is_sc(0x1D, 1) && ui_hostkey_is_sdl(101) &&
          !ui_hostkey_is_sdl(228), "-host-key menu (case ignored)");
    CHECK(!strcmp(ui_hostkey_of(VMC_RESET), "Menu+R"), "menu text: %s", ui_hostkey_of(VMC_RESET));
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION " - mouse captured (Menu releases)"), "captured: %s", t);
    ut.mouse_cap = 0;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop " VSLOP_VERSION " - Menu: menu"), "menu hint: %s", t);
    CHECK(ui_hostkey_set("rshift") == 0 && ui_hostkey_is_sc(0x36, 0) && !ui_hostkey_is_sc(0x2A, 0), "rshift");
    CHECK(ui_hostkey_set("ralt") == 0 && ui_hostkey_is_sc(0x38, 1) && !ui_hostkey_is_sc(0x38, 0) && ui_hostkey_is_sdl(230), "ralt");
    for (int i = 0; i < UI_HOSTKEY_NDEFS; i++) {
        CHECK(ui_hostkey_set(ui_hostkey_defs[i].opt) == 0 && ui_hostkey_def() == &ui_hostkey_defs[i], "%s", ui_hostkey_defs[i].opt);
    }
    /* 0.5: warnings - only a typing key */
    ui_hostkey_set("rshift");
    CHECK(ui_hostkey_warning() && strstr(ui_hostkey_warning(), "Right Shift is also used for typing"), "rshift warns");
    ui_hostkey_set("rctrl");
    CHECK(!ui_hostkey_warning(), "rctrl: no warning");
    /* the Windows key: one key, E0 5B, SDL usage 227 (Left GUI) */
    CHECK(ui_hostkey_set("WIN") == 0 && ui_hostkey_is_sc(0x5B, 1) == 1 && !ui_hostkey_is_sc(0x5B, 0) && ui_hostkey_is_sdl(227) == 1 &&
          !ui_hostkey_warning() && !strcmp(ui_hostkey_of(VMC_PAUSE), "Windows+P"), "win");
    ui_hostkey_reset(&k);
    CHECK(hk(&k, 1, 0, 0x15B, 1) == UI_HK_EAT && hk(&k, 0, 'P', 0x19, 1) == VMC_PAUSE && hk(&k, 0, 'P', 0x19, 0) == UI_HK_EAT &&
          hk(&k, 1, 0, 0x15B, 0) == UI_HK_EAT, "Windows+P pauses, all eaten");
    CHECK(hk(&k, 1, 0, 0x15B, 1) == UI_HK_EAT && hk(&k, 1, 0, 0x15B, 0) == VMC_RELEASE_MOUSE, "Windows tapped: the menu");
    CHECK(hk(&k, 1, 0, 0x15B, 1) == UI_HK_EAT && hk(&k, 0, 'W', 0x11, 1) == VMC_SEND_WIN && hk(&k, 0, 'W', 0x11, 0) == UI_HK_EAT &&
          hk(&k, 1, 0, 0x15B, 0) == UI_HK_EAT, "Host+W: the Windows key to the guest");
    /* a mouse button pressed with it (seamless mode's drag): no tap when it is let go */
    hk(&k, 1, 0, 0x15B, 1);
    CHECK(ui_hostkey_click(&k, 0) && hk(&k, 1, 0, 0x15B, 1) == UI_HK_EAT && hk(&k, 1, 0, 0x15B, 0) == UI_HK_EAT, "host key + button: not a tap");
    CHECK(!ui_hostkey_click(&k, 0) && !k.down, "not held: not the host key's click");
    CHECK(ui_hostkey_click(&k, 1) && hk(&k, 1, 0, 0x15B, 1) == UI_HK_EAT && hk(&k, 1, 0, 0x15B, 0) == UI_HK_EAT, "held since before the focus came: taken over");
    ui_hostkey_eat(&k, 1);
    CHECK(hk(&k, 0, 0, 1, 1) == UI_HK_EAT && hk(&k, 0, 0, 1, 0) == UI_HK_EAT && hk(&k, 0, 0, 1, 1) == UI_HK_PASS && hk(&k, 0, 0, 1, 0) == UI_HK_PASS,
          "an eaten key: up to its key-up");
    /* a combination: AltGr + Right Shift */
    CHECK(ui_hostkey_set("ralt+rshift") == 0 && ui_hostkey_is_sc(0x38, 1) == 1 && ui_hostkey_is_sc(0x36, 0) == 2 &&
          !ui_hostkey_is_sc(0x2A, 0) && !ui_hostkey_is_sc(0x38, 0) && ui_hostkey_is_sdl(230) == 1 && ui_hostkey_is_sdl(229) == 2 &&
          !ui_hostkey_warning() && !strcmp(ui_hostkey_of(VMC_PAUSE), "AltGr+Right Shift+P"), "ralt+rshift: %s", ui_hostkey_of(VMC_PAUSE));
    int sc, e, u;
    ui_hostkey_other(2, &sc, &e, &u);
    CHECK(sc == 0x38 && e == 1 && u == 230, "the other of Right Shift: AltGr");
    ui_hostkey_other(1, &sc, &e, &u);
    CHECK(sc == 0x36 && e == 0 && u == 229, "the other of AltGr: Right Shift");
    ui_hostkey_reset(&k);
    /* AltGr alone types (AltGr+2 = @ on a Finnish keyboard): all to the guest */
    CHECK(hk(&k, 1, 0, 0x138, 1) == UI_HK_PASS && hk(&k, 0, '2', 0x03, 1) == UI_HK_PASS && hk(&k, 0, '2', 0x03, 0) == UI_HK_PASS &&
          hk(&k, 1, 0, 0x138, 0) == UI_HK_PASS, "AltGr+2 is the guest's");
    /* Right Shift alone types capitals: a capital P is not a pause */
    CHECK(hk(&k, 2, 0, 0x36, 1) == UI_HK_PASS && hk(&k, 0, 'P', 0x19, 1) == UI_HK_PASS && hk(&k, 0, 'P', 0x19, 0) == UI_HK_PASS &&
          hk(&k, 2, 0, 0x36, 0) == UI_HK_PASS, "Right Shift+P types P");
    /* both, then P: AltGr went down to the guest; the combination says let it go there; P pauses */
    CHECK(hk(&k, 1, 0, 0x138, 1) == UI_HK_PASS, "AltGr down: the guest's");
    CHECK(hk(&k, 2, 0, 0x36, 1) == UI_HK_COMBO, "then Right Shift: the combination");
    CHECK(hk(&k, 2, 0, 0x36, 1) == UI_HK_EAT, "its repeat eaten");
    CHECK(hk(&k, 0, 'P', 0x19, 1) == VMC_PAUSE && hk(&k, 0, 'P', 0x19, 0) == UI_HK_EAT, "P: pause");
    CHECK(hk(&k, 1, 0, 0x138, 0) == UI_HK_EAT, "AltGr up: eaten (its up went to the guest already)");
    CHECK(hk(&k, 2, 0, 0x36, 0) == UI_HK_EAT, "Right Shift up: eaten (its down was)");
    CHECK(hk(&k, 0, 'P', 0x19, 1) == UI_HK_PASS && hk(&k, 0, 'P', 0x19, 0) == UI_HK_PASS, "after: P is the guest's");
    /* the other order, held and tapped: the menu */
    CHECK(hk(&k, 2, 0, 0x36, 1) == UI_HK_PASS && hk(&k, 1, 0, 0x138, 1) == UI_HK_COMBO && hk(&k, 2, 0, 0x36, 0) == VMC_RELEASE_MOUSE &&
          hk(&k, 1, 0, 0x138, 0) == UI_HK_EAT, "Right Shift then AltGr, nothing else: the menu");
    CHECK(hk(&k, 1, 0, 0x138, 1) == UI_HK_PASS && hk(&k, 1, 0, 0x138, 0) == UI_HK_PASS, "then AltGr alone again: the guest's");
    /* focus lost mid-way: all forgotten */
    hk(&k, 1, 0, 0x138, 1); hk(&k, 2, 0, 0x36, 1);
    ui_hostkey_reset(&k);
    CHECK(hk(&k, 0, 'P', 0x19, 1) == UI_HK_PASS && hk(&k, 0, 'P', 0x19, 0) == UI_HK_PASS, "reset: P the guest's");
    ui_hostkey_reset(&k);
    CHECK(ui_hostkey_click(&k, 1) && hk(&k, 2, 0, 0x36, 1) == UI_HK_EAT && hk(&k, 1, 0, 0x138, 0) == UI_HK_EAT && hk(&k, 2, 0, 0x36, 0) == UI_HK_EAT &&
          hk(&k, 1, 0, 0x138, 1) == UI_HK_PASS && hk(&k, 1, 0, 0x138, 0) == UI_HK_PASS, "both held at a click, taken over: eaten until let go");
    /* Host+W in the chord list */
    CHECK(ui_hostkey_cmd('W') == VMC_SEND_WIN, "W: send the Windows key");
    ui_hostkey_set("rctrl");
    test_altgr();
    printf("%s: vmwin (host key, chords, asking twice, name, title, AltGr): %d checks\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0;
}
