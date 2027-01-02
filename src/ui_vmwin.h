/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_vmwin.h - the VM window's commands, host key and title, shared by the
 * Windows window (src/vslop.c + src/vmwin_win.h: menu bar, dialogs) and
 * the Linux SDL window (src/ui_sdl.h). Platform-free; unit test
 * tests/test_vmwin.c.
 *
 * The host key (owner, 2026-12-19: "F11 reset is a little dangerous"; the
 * hotkeys in the title bar go under menus): every key goes to the guest -
 * F11, F12, Alt, Ctrl+Shift+V included - except the HOST KEY, Right Ctrl,
 * as in VirtualBox (whose users this replaces it for, AGENTS.md). Held
 * down, it turns the next key into a window command (Host+R reset...,
 * Host+P pause, Host+Del Ctrl+Alt+Del, ui_hostkey_keys[] below); pressed
 * and let go alone, it releases a captured mouse. Neither it nor the keys
 * pressed with it reach the guest. Right Ctrl because a guest rarely needs
 * it (left Ctrl does the same), it is a single key, and VirtualBox users
 * know it; Alt (menus in DOS and Windows programs) and the F keys (F11:
 * browser full screen, Windows setup) stay the guest's. Another key can
 * be the host key (0.4.3, owner: "Choose another host key", for laptops
 * without Right Ctrl): -host-key / vm.cfg "host-key", ui_hostkey_defs[].
 *
 * The Windows window's menu bar (owner, 2026-12-19: "show only when the
 * Ctrl key is pressed"): hidden by default (-menu auto), the window is the
 * title bar and the picture; the host key tapped alone shows it and opens
 * it for the keyboard (src/vmwin_win.h). -menu always keeps it shown
 * (ui_menu_parse()). The title says "Right Ctrl: menu" for the first
 * seconds (UiTitle.menu_hint).
 *
 * Reset and Power off ask first (ui_cmd_asks()): Windows with a dialog
 * whose default is Cancel; SDL, which cannot show one (its window runs on
 * CPU 0's thread with the lock held), with a second press: the title says
 * "press Right Ctrl+R again within 5 s to reset" (UiConfirm).
 */
#ifndef VSLOP_UI_VMWIN_H
#define VSLOP_UI_VMWIN_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "version.h"
#include "core/engine.h"

#define VMC_DISK_GROWS 9     /* hard disks a machine can have (CTL_DISKS_MAX) */
/* The window's commands. The Windows menu's ids are VMW_ID(cmd). */
enum {
    VMC_NONE = 0,
    /* Machine */
    VMC_PAUSE, VMC_RESET, VMC_POWER_BUTTON, VMC_POWEROFF, VMC_SNAP_SAVE, VMC_SNAP_LOAD, VMC_CLOSE,
    VMC_SAVESTATE,           /* save state and switch off (0.4; a -config VM) */
    /* Input */
    VMC_CAD, VMC_PASTE, VMC_KBD_US, VMC_KBD_FI, VMC_KBD_TOGGLE, VMC_RELEASE_MOUSE,
    /* Devices */
    VMC_RECEIVED, VMC_SEND_FILES,
    /* View */
    VMC_FIT, VMC_FULLSCREEN, VMC_SCREENSHOT, VMC_RECORD,
    /* Help */
    VMC_SHORTCUTS, VMC_ABOUT, VMC_WEBSITE,
    /* the menu as a pop-up (full screen has no menu bar) */
    VMC_MENU,
    VMC_SEND_WIN,            /* the Windows key, pressed and let go, to the guest (0.5) */
    VMC_CD_TOOLS, VMC_CD_EJECT,   /* Devices > Guest Tools CD (a tick: in or out, kept in vm.cfg; control.c ctl_tools_toggle()) / Eject CD */
    VMC_DISK_ATTACH,         /* Devices > Attach disk... (0.6; control.c ctl_disk_attach()) */
    VMC_DISK_DETACH0,        /* Devices > Detach disk > the disk on AHCI port N: VMC_DISK_DETACH0 + N */
    VMC_DISK_DETACH_LAST = VMC_DISK_DETACH0 + 5,
    VMC_LOCK,                /* Input > Lock the guest (0.7; the engine's ECAP_LOCK) */
    VMC_VIEW_FAST, VMC_VIEW_RDP,  /* View > Fast view / Boot view (RDP) (0.7; ECAP_DISPLAY_SWITCH) */
    VMC_CD_INSERT,           /* Devices > Insert disc... (0.7): any ISO the user picks into the CD drive */
    VMC_SEAMLESS,            /* View > Seamless mode (0.7; Windows hosts, docs/SEAMLESS_DESIGN.md) */
    VMC_MIC,                 /* Devices > Microphone: the sound card's microphone on/off (0.7; dev_hda.h hda_mic_set()) */
    VMC_MONITOR0,            /* Devices > Monitors > Monitor K + 1: VMC_MONITOR0 + K (K 1-3), connect / disconnect (0.7) */
    VMC_MONITOR_LAST = VMC_MONITOR0 + 3,
    VMC_NET_CABLE0,          /* Devices > Network cable > card N: VMC_NET_CABLE0 + N toggles its cable (0.7.0;
                              * control.c ctl_nic_link()) */
    VMC_NET_CABLE_LAST = VMC_NET_CABLE0 + 3,
    VMC_DISK_GROW0,          /* Devices > Grow disk > the menu's disk N (ctl/ctl_disk.h) */
    VMC_DISK_GROW_LAST = VMC_DISK_GROW0 + VMC_DISK_GROWS - 1,
    VMC_CPUS,                /* Machine > CPUs... (0.7; live_cpu_win.h) */
    VMC_MEMORY,              /* Machine > Memory... (ctl/ctl_memory.h) */
    VMC_TAB_GUEST,           /* Input > Alt+Tab goes to the guest (0.7; Windows hosts) */
    VMC_COUNT
};

#define UI_PROJECT_URL "https://c0nfund0.github.io/VirtualSlop/"

/* The keys that can be the host key (-host-key NAME, vm.cfg "host-key").
 * sc/ext: the PC set-1 scan code and its E0 prefix (Windows' key
 * messages carry them); sdl: the USB HID usage SDL names it by (its
 * SDL_Scancode). A combination (0.5) has a second key (sc2/ext2/sdl2,
 * sdl2 0 = none): both held together are the host key, and each alone
 * still goes to the guest (AltGr types @ and the like). "win": the
 * Windows key; the Windows window takes it before Windows does while it
 * has the focus (vmwin_win.h, a low-level keyboard hook), so Win+P is
 * vslop's; Win+L and Ctrl+Alt+Del stay Windows' own. typing: also used
 * for typing (Shift makes capitals: a capital P typed with it would pause
 * the VM), so the manager and vslop warn. */
typedef struct {
    const char *opt, *name;
    uint8_t sc, ext; uint16_t sdl;
    uint8_t sc2, ext2; uint16_t sdl2;
    uint8_t typing;
} UiHostKeyDef;
static const UiHostKeyDef ui_hostkey_defs[] = {
    { "rctrl",       "Right Ctrl",        0x1D, 1, 228, 0, 0, 0, 0 },   /* the default */
    { "win",         "Windows",           0x5B, 1, 227, 0, 0, 0, 0 },   /* the left Windows key */
    { "ralt+rshift", "AltGr+Right Shift", 0x38, 1, 230, 0x36, 0, 229, 0 },
    { "ralt",        "Right Alt",         0x38, 1, 230, 0, 0, 0, 0 },   /* AltGr: its made-up left Ctrl is dropped (vslop.c) */
    { "menu",        "Menu",              0x5D, 1, 101, 0, 0, 0, 0 },   /* the context menu (Application) key */
    { "scrolllock",  "Scroll Lock",       0x46, 0, 71,  0, 0, 0, 0 },
    { "rshift",      "Right Shift",       0x36, 0, 229, 0, 0, 0, 1 },
    { "lctrl",       "Left Ctrl",         0x1D, 0, 224, 0, 0, 0, 0 },
    { "lalt",        "Left Alt",          0x38, 0, 226, 0, 0, 0, 0 },
};
#define UI_HOSTKEY_NDEFS ((int)(sizeof ui_hostkey_defs / sizeof ui_hostkey_defs[0]))
static inline int *ui_hostkey_selp(void) { static int sel; return &sel; }
static inline const UiHostKeyDef *ui_hostkey_def(void) { return &ui_hostkey_defs[*ui_hostkey_selp()]; }
#define UI_HOSTKEY_NAME (ui_hostkey_def()->name)
/* -host-key / "host-key": a name from ui_hostkey_defs[] (case ignored).
 * 0 = set, -1 = not one of them (the setting is unchanged). */
static inline int ui_hostkey_set(const char *v)
{
    for (int i = 0; v && i < UI_HOSTKEY_NDEFS; i++) {
        const char *a = v, *b = ui_hostkey_defs[i].opt;
        while (*a && *b && (*a | 0x20) == *b) a++, b++;
        if (!*a && !*b) { *ui_hostkey_selp() = i; return 0; }
    }
    return -1;
}
/* "rctrl, ralt, ..." for messages */
static inline const char *ui_hostkey_choices(void)
{
    static char b[200];
    size_t o = 0;
    b[0] = 0;
    for (int i = 0; i < UI_HOSTKEY_NDEFS && o < sizeof b; i++) {
        int k = snprintf(b + o, sizeof b - o, "%s%s", i ? ", " : "", ui_hostkey_defs[i].opt);
        if (k > 0) o += (size_t)k;
    }
    return b;
}
/* Is this key (one of) the host key: 1 its first key, 2 a combination's
 * second, 0 neither; by its scan code (Windows) or SDL usage */
static inline int ui_hostkey_is_sc(int sc, int ext)
{
    const UiHostKeyDef *d = ui_hostkey_def();
    if (sc == d->sc && !ext == !d->ext) return 1;
    return d->sdl2 && sc == d->sc2 && !ext == !d->ext2 ? 2 : 0;
}
static inline int ui_hostkey_is_sdl(int usage)
{
    const UiHostKeyDef *d = ui_hostkey_def();
    return usage == d->sdl ? 1 : d->sdl2 && usage == d->sdl2 ? 2 : 0;
}
/* A combination's key other than MEMBER (1 or 2): its scan code, E0, SDL usage */
static inline void ui_hostkey_other(int member, int *sc, int *ext, int *usage)
{
    const UiHostKeyDef *d = ui_hostkey_def();
    int two = member == 1;
    *sc = two ? d->sc2 : d->sc; *ext = two ? d->ext2 : d->ext; *usage = two ? d->sdl2 : d->sdl;
}
/* A warning for a host key that is also a typing key, or NULL */
static inline const char *ui_hostkey_warning(void)
{
    static char b[200];
    if (!ui_hostkey_def()->typing) return NULL;
    snprintf(b, sizeof b, "%s is also used for typing: a capital letter typed with it runs a shortcut "
             "(P pauses, R resets); ralt+rshift or win avoids that", ui_hostkey_def()->name);
    return b;
}

/* Keys named by the platforms: letters and digits as their upper-case
 * ASCII, these for the rest. */
enum { UIK_OTHER = 0, UIK_DEL = 0x100, UIK_HOME, UIK_ENTER };

typedef struct { int key, cmd; const char *name, *what; } UiHostKey;
static const UiHostKey ui_hostkey_keys[] = {
    { 'R',      VMC_RESET,        "R",      "Reset the machine (asks first)" },
    { 'P',      VMC_PAUSE,        "P",      "Pause / resume" },
    { 'H',      VMC_POWER_BUTTON, "H",      "Press the power button (the guest shuts down)" },
    { 'Q',      VMC_CLOSE,        "Q",      "Close the window (as its X)" },
    { UIK_DEL,  VMC_CAD,          "Del",    "Send Ctrl+Alt+Del" },
    { 'V',      VMC_PASTE,        "V",      "Type the clipboard's text into the guest" },
    { 'K',      VMC_KBD_TOGGLE,   "K",      "Switch the typing layout (US / Finnish)" },
    { 'F',      VMC_FULLSCREEN,   "F",      "Full screen on / off" },
    { 'A',      VMC_FIT,          "A",      "Fit the window to the guest screen" },
    { 'E',      VMC_SCREENSHOT,   "E",      "Save a screenshot" },
    { 'C',      VMC_RECORD,       "C",      "Start / stop recording the screen and sound" },
    { 'T',      VMC_SNAP_SAVE,    "T",      "Save a snapshot (pauses first)" },
    { UIK_HOME, VMC_MENU,         "Home",   "Show the menu (also in full screen)" },
    { 'W',      VMC_SEND_WIN,     "W",      "Send the Windows key to the guest (its Start menu)" },
    { 'D',      VMC_CD_TOOLS,     "D",      "Guest tools disc in the CD drive: in or out" },
    { 'L',      VMC_LOCK,         "L",      "Lock the guest (Win+L locks the host)" },
    { 'S',      VMC_SEAMLESS,     "S",      "Seamless mode on / off (the guest's windows on the host's desktop)" },
};
#define UI_HOSTKEY_N ((int)(sizeof ui_hostkey_keys / sizeof ui_hostkey_keys[0]))

static inline int ui_hostkey_cmd(int key)
{
    for (int i = 0; i < UI_HOSTKEY_N; i++) if (ui_hostkey_keys[i].key == key) return ui_hostkey_keys[i].cmd;
    return VMC_NONE;
}
/* "Right Ctrl+R" for a command, or "" */
static inline const char *ui_hostkey_of(int cmd)
{
    static char b[VMC_COUNT][24];
    for (int i = 0; i < UI_HOSTKEY_N; i++)
        if (ui_hostkey_keys[i].cmd == cmd && cmd > 0 && cmd < VMC_COUNT) {
            snprintf(b[cmd], sizeof b[cmd], "%s+%s", UI_HOSTKEY_NAME, ui_hostkey_keys[i].name);
            return b[cmd];
        }
    return "";
}
/* -menu / "menu =": 0 auto (the menu bar only after a host-key tap), 1
 * always (shown, as before 2026-12-19), -1 neither */
#define UI_MENU_AUTO 0
#define UI_MENU_ALWAYS 1
static inline int ui_menu_parse(const char *v)
{
    if (!v) return -1;
    if (!strcmp(v, "auto")) return UI_MENU_AUTO;
    if (!strcmp(v, "always")) return UI_MENU_ALWAYS;
    return -1;
}
/* " - Right Ctrl: menu" */
static inline const char *ui_menu_hint(void)
{
    static char b[40];
    snprintf(b, sizeof b, " - %s: menu", UI_HOSTKEY_NAME);
    return b;
}

/* The engine capability (core/engine.h) a command needs, or -1 for none:
 * the window greys the command when its engine lacks it and says why. */
static inline int ui_cmd_cap(int cmd)
{
    switch (cmd) {
    case VMC_PAUSE: return ECAP_PAUSE;
    case VMC_RESET: return ECAP_RESET;
    case VMC_POWER_BUTTON: return ECAP_POWER_BUTTON;
    case VMC_POWEROFF: return ECAP_POWEROFF;
    case VMC_SAVESTATE: return ECAP_SAVESTATE;
    case VMC_SNAP_SAVE: case VMC_SNAP_LOAD: return ECAP_SNAPSHOT;
    case VMC_CAD: case VMC_SEND_WIN: return ECAP_SEND_KEYS;
    case VMC_PASTE: return ECAP_TYPE_TEXT;
    case VMC_KBD_US: case VMC_KBD_FI: case VMC_KBD_TOGGLE: return ECAP_KBD_LAYOUT;
    case VMC_LOCK: return ECAP_LOCK;
    case VMC_SEAMLESS: return ECAP_SEAMLESS;
    case VMC_MIC: return ECAP_MIC;
    case VMC_RECEIVED: case VMC_SEND_FILES: return ECAP_FILES;
    case VMC_SCREENSHOT: return ECAP_SCREENSHOT;
    case VMC_RECORD: return ECAP_RECORD;
    case VMC_CD_INSERT: case VMC_CD_EJECT: return ECAP_CDROM;   /* VMC_CD_TOOLS: every engine, VmwState.tools_next */
    case VMC_VIEW_FAST: case VMC_VIEW_RDP: return ECAP_DISPLAY_SWITCH;
    case VMC_CPUS: return ECAP_CPU_LIMIT;
    case VMC_MEMORY: return ECAP_MEMORY;
    default:
        if (cmd == VMC_DISK_ATTACH || (cmd >= VMC_DISK_DETACH0 && cmd <= VMC_DISK_DETACH_LAST)) return ECAP_DISK_HOTPLUG;
        if (cmd >= VMC_NET_CABLE0 && cmd <= VMC_NET_CABLE_LAST) return ECAP_NET_CABLE;
        if (cmd >= VMC_MONITOR0 && cmd <= VMC_MONITOR_LAST) return ECAP_MONITORS;
        if (cmd >= VMC_DISK_GROW0 && cmd <= VMC_DISK_GROW_LAST) return ECAP_DISK_GROW;
        return -1;
    }
}
/* 1: CAPS (NULL: every capability) let CMD run; else *why says why not */
static inline int ui_cmd_allowed(const EngineCaps *caps, int cmd, const char **why)
{
    int cap = ui_cmd_cap(cmd);
    if (!caps || cap < 0 || engine_can(caps, cap)) return 1;
    if (why) *why = caps->why[cap];
    return 0;
}

/* Commands that ask before they run */
static inline int ui_cmd_asks(int cmd) { return cmd == VMC_RESET || cmd == VMC_POWEROFF; }

/* ---- the host key
 * Feed every key event to ui_hostkey(): IS_HOST for the host key itself
 * (ui_hostkey_is_sc()/_sdl(): 1, or 2 for a combination's second key);
 * KEY the UIK_/ASCII name; ID a number unique per physical key (0..511)
 * so its key-up is eaten too; REPEAT an auto-repeated key-down.
 * Returns UI_HK_PASS (give the key to the guest), UI_HK_EAT, or a command
 * (> 0) to run, the key eaten. */
enum { UI_HK_PASS = 0, UI_HK_EAT = -1,
       UI_HK_COMBO = -2 };   /* eaten; a combination is complete: the other key of it (ui_hostkey_other())
                              * went down to the guest, send its key-up there */
typedef struct {
    int down;                /* the host key is held */
    int used;                /* ... and another key was pressed with it */
    int held;                /* a combination's keys held: bit 0 the first, bit 1 the second */
    int swallow;             /* ... whose key-up is ours (it went up to the guest already, or never went down) */
    uint8_t eaten[512 / 8];  /* keys that went down with the host key: their key-up is ours too */
} UiHostKeyState;

static inline void ui_hostkey_reset(UiHostKeyState *k) { memset(k, 0, sizeof *k); }
/* The key ID (as ui_hostkey()'s) is the window's until it is let go */
static inline void ui_hostkey_eat(UiHostKeyState *k, int id) { if (id >= 0 && id < 512) k->eaten[id >> 3] |= (uint8_t)(1u << (id & 7)); }
/* The host key used with a mouse button: letting it go is no tap. HELD: it
 * is held although its key-down went elsewhere (another window had the
 * focus): taken over, so its repeats and key-up are eaten. 1: it is held. */
static inline int ui_hostkey_click(UiHostKeyState *k, int held)
{
    if (!k->down) {
        if (!held) return 0;
        k->down = 1;
        if (ui_hostkey_def()->sdl2) k->held = k->swallow = 3;
    }
    k->used = 1;
    return 1;
}

static inline int ui_hostkey(UiHostKeyState *k, int is_host, int key, int id, int down, int repeat)
{
    if (id < 0 || id >= 512) id = 511;
    uint8_t bit = (uint8_t)(1u << (id & 7));
    if (is_host && ui_hostkey_def()->sdl2) {   /* a combination: IS_HOST is which of its keys (1, 2) */
        int m = is_host == 2 ? 2 : 1;
        if (down) {
            k->held |= m;
            if (k->down) return UI_HK_EAT;             /* a repeat, or pressed again while held */
            if (k->held != 3) return UI_HK_PASS;       /* one of them alone: the guest's (AltGr types) */
            k->down = 1; k->used = 0;
            k->swallow = 3;                            /* this one's down eaten, the other's up sent now */
            return UI_HK_COMBO;
        }
        k->held &= ~m;
        int sw = k->swallow & m;
        k->swallow &= ~m;
        if (k->down) {
            k->down = 0;
            return k->used ? UI_HK_EAT : VMC_RELEASE_MOUSE;
        }
        return sw ? UI_HK_EAT : UI_HK_PASS;
    }
    if (is_host) {
        if (down) {
            if (!k->down) { k->down = 1; k->used = 0; }
            return UI_HK_EAT;
        }
        int alone = k->down && !k->used;
        k->down = 0;
        return alone ? VMC_RELEASE_MOUSE : UI_HK_EAT;
    }
    if (!down) {
        if (k->eaten[id >> 3] & bit) { k->eaten[id >> 3] &= (uint8_t)~bit; return UI_HK_EAT; }
        return UI_HK_PASS;
    }
    if (!k->down) {
        if (k->eaten[id >> 3] & bit) return UI_HK_EAT;   /* still held from a host-key chord (repeat) */
        return UI_HK_PASS;
    }
    k->used = 1;
    k->eaten[id >> 3] |= bit;
    if (repeat) return UI_HK_EAT;
    int c = ui_hostkey_cmd(key);
    return c ? c : UI_HK_EAT;
}

/* ---- asking by pressing twice (the SDL window) */
#define UI_CONFIRM_NS 5000000000ull
typedef struct { int cmd; uint64_t until; } UiConfirm;
/* 1: run CMD now (the second press in time); 0: armed, the title asks */
static inline int ui_confirm_press(UiConfirm *c, int cmd, uint64_t now)
{
    if (c->cmd == cmd && now < c->until) { c->cmd = 0; return 1; }
    c->cmd = cmd;
    c->until = now + UI_CONFIRM_NS;
    return 0;
}
/* The command waiting for its second press, or 0 (expired ones cleared) */
static inline int ui_confirm_pending(UiConfirm *c, uint64_t now)
{
    if (c->cmd && now >= c->until) c->cmd = 0;
    return c->cmd;
}

/* ---- the window's name
 * The VM's name for the title: a -config file's folder when the file is
 * vm.cfg (vslop-manager's "vslop VMs\NAME\vm.cfg"), else the file's name;
 * without -config the first of the disk, CD, kernel and floppy; extension
 * dropped. "" if none. */
static inline void ui_vm_name(const char *cfg, const char *hda, const char *cdrom, const char *kernel,
                              const char *fda, char *out, size_t n)
{
    const char *p = cfg ? cfg : hda ? hda : cdrom ? cdrom : kernel ? kernel : fda;
    if (!n) return;
    out[0] = 0;
    if (!p || !*p) return;
    size_t len = strlen(p);
    while (len && (p[len - 1] == '/' || p[len - 1] == '\\')) len--;
    size_t b = len;
    while (b && p[b - 1] != '/' && p[b - 1] != '\\' && !(b == 2 && p[1] == ':')) b--;
    const char *base = p + b;
    size_t bl = len - b;
    if (cfg && bl == 6 && b && (base[0] | 0x20) == 'v' && (base[1] | 0x20) == 'm' && base[2] == '.' &&
        (base[3] | 0x20) == 'c' && (base[4] | 0x20) == 'f' && (base[5] | 0x20) == 'g') {
        size_t e = b;   /* the folder: vm.cfg's parent */
        while (e && (p[e - 1] == '/' || p[e - 1] == '\\')) e--;
        size_t s = e;
        while (s && p[s - 1] != '/' && p[s - 1] != '\\' && !(s == 2 && p[1] == ':')) s--;
        if (e > s) { base = p + s; bl = e - s; }
    } else {
        for (size_t i = bl; i > 1; i--) if (base[i - 1] == '.') { bl = i - 1; break; }
    }
    if (bl >= n) bl = n - 1;
    memcpy(out, base, bl);
    out[bl] = 0;
}

/* ---- the title
 * "NAME - vslop VERSION", then what is going on: Crashed (why), Paused (why),
 * shutting down, the mouse captured (and how to let it go), a command
 * waiting for its second press. Everything the window has to say is here
 * (owner, 2026-12-19: no status line below the picture). */
typedef struct {
    const char *name;        /* ui_vm_name(); "" for none */
    int crashed;             /* vm_crash.h */
    const char *crash_why;
    int paused;              /* the window's or the control port's pause */
    const char *held;        /* a held disk write's message (disk_guard.h), or NULL */
    int mouse_cap;
    const char *note;        /* " - shutting down (...)" or "" */
    int asking;              /* a command waiting for its second press (SDL) */
    int recording;           /* host_record.h: "[REC] " in front */
    int menu_hint;           /* the hidden menu bar: ui_menu_hint() at the end (first seconds) */
} UiTitle;

static inline void ui_title(const UiTitle *t, char *out, size_t n)
{
    size_t o = 0;
    int k = snprintf(out, n, "%s%s%svslop " VSLOP_VERSION, t->recording ? "[REC] " : "", t->name && *t->name ? t->name : "",
                     t->name && *t->name ? " - " : "");
    o = k > 0 ? (size_t)k : 0;
#define UI_T_ADD(...) do { if (o < n) { int r_ = snprintf(out + o, n - o, __VA_ARGS__); if (r_ > 0) o += (size_t)r_; } } while (0)
    if (t->crashed) UI_T_ADD(" - CRASHED: %s (%s+R resets)", t->crash_why ? t->crash_why : "", UI_HOSTKEY_NAME);
    else if (t->held) UI_T_ADD(" - PAUSED: %s", t->held);
    else if (t->paused) UI_T_ADD(" - Paused (%s+P resumes)", UI_HOSTKEY_NAME);
    if (t->asking == VMC_RESET) UI_T_ADD(" - press %s+R again within 5 s to RESET the machine", UI_HOSTKEY_NAME);
    if (t->note) UI_T_ADD("%s", t->note);
    if (t->mouse_cap && !t->crashed) UI_T_ADD(" - mouse captured (%s releases)", UI_HOSTKEY_NAME);
    else if (t->menu_hint) UI_T_ADD("%s", ui_menu_hint());
#undef UI_T_ADD
}

#endif /* VSLOP_UI_VMWIN_H */
