/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_usbmenu.h - what the VM window's Devices > USB devices menu shows
 * (task 0.4/U, owner 2026-12-20), platform-free: from this computer's USB
 * devices as usbipd-win lists them (manager_usb.h MgrUsbHost) and which of
 * them this VM has, the menu's items; from an item, what a click does.
 * src/vmwin_usb_win.h draws them and carries the clicks out; unit test
 * tests/test_vmwin.c.
 *
 *   attached to this VM       ticked; click: detach (back to Windows)
 *   shared, free              click: attach
 *   not shared yet            "(share and attach)"; click: ask once, share
 *                             (usbipd bind, Windows asks for administrator
 *                             rights), then attach
 *   in use by another client  greyed, "(in use by another VM or computer)"
 *   not plugged in            not shown
 * With usbipd-win missing: a greyed line saying so, "Install usbipd-win"
 * (winget; without it the releases page), "Manual install (download
 * page)..." and "Check again". usbipd failing: its reason, greyed, and
 * "Check again". While a click's work runs: one greyed "working" line.
 *
 * Labels hold the device's description, which comes from the USB device
 * through usbipd (untrusted): it was cleaned by usbipd's parser
 * (mgr_usb_clean()) and is cleaned again here, '&' doubled so it is no
 * menu accelerator, and cut to fit (the name to 96 bytes first, so the
 * IDs and the state after it always show).
 */
#ifndef VSLOP_UI_USBMENU_H
#define VSLOP_UI_USBMENU_H
#include "manager_usb.h"

#define UIU_MAX   (MGR_USBIPD_DEVS + 4)    /* items: every device, or the few lines without them */
#define UIU_LABEL 200

enum { UIU_INFO = 0, UIU_DEVICE, UIU_INSTALL, UIU_MANUAL, UIU_CHECK };          /* item kinds */
enum { UIU_NONE = 0, UIU_ATTACH, UIU_DETACH, UIU_SHARE_ATTACH, UIU_DO_INSTALL, UIU_DO_URL, UIU_DO_CHECK };  /* what a click does */
enum { UIU_LIST_OK = 0, UIU_LIST_MISSING = 1, UIU_LIST_FAILED = 2 };              /* how reading the list went */

typedef struct {
    int kind, enabled, checked;
    int action;                 /* UIU_ATTACH... for a click on it */
    char busid[MGR_USB_BUSID];  /* UIU_DEVICE */
    char label[UIU_LABEL];      /* UTF-8, accelerators escaped */
} UiUsbItem;

/* s into out[n] with '&' doubled (a menu shows "&&" as "&"), cleaned again
 * (mgr_usb_clean), cut at a character boundary */
static inline void uiu_menu_text(const char *s, char *out, size_t n)
{
    char t[UIU_LABEL + 128];
    size_t o = 0;
    if (!n) return;
    snprintf(t, sizeof t, "%s", s);
    mgr_usb_clean(t);   /* a cut in the middle of a character became '?' too */
    size_t len = strlen(t);
    for (size_t i = 0; i < len; ) {   /* whole characters only: valid UTF-8 after mgr_usb_clean() */
        size_t l = cfg_utf8_len((const unsigned char *)t + i, len - i);
        if (!l) l = 1;
        size_t w = t[i] == '&' ? 2 : l;
        if (o + w >= n) break;
        if (t[i] == '&') out[o++] = '&';
        memcpy(out + o, t + i, l);
        o += l; i += l;
    }
    out[o] = 0;
}

/* The menu's items into it[0..UIU_MAX). state: UIU_LIST_OK with d[0..n),
 * UIU_LIST_MISSING, or UIU_LIST_FAILED with why; here[i]: d[i] is attached
 * to this VM; busy: a click's work still runs (what). Count. */
static inline int ui_usb_menu(const MgrUsbHost *d, int n, const int *here, int state, const char *why, const char *busy,
                              UiUsbItem *it)
{
    int k = 0;
    char t[UIU_LABEL + 128];
    memset(it, 0, sizeof *it * UIU_MAX);
#define UIU_ADD(kind_, en_, act_, ...) do { if (k < UIU_MAX) { snprintf(t, sizeof t, __VA_ARGS__); it[k].kind = (kind_); \
        it[k].enabled = (en_); it[k].action = (act_); uiu_menu_text(t, it[k].label, sizeof it[k].label); k++; } } while (0)
    if (busy) { UIU_ADD(UIU_INFO, 0, UIU_NONE, "Working: %s", busy); return k; }
    if (state == UIU_LIST_MISSING) {
        UIU_ADD(UIU_INFO, 0, UIU_NONE, "usbipd-win is not installed (it lends USB devices to VMs)");
        UIU_ADD(UIU_INSTALL, 1, UIU_DO_INSTALL, "Install usbipd-win...");
        UIU_ADD(UIU_MANUAL, 1, UIU_DO_URL, "Manual install (download page)...");
        UIU_ADD(UIU_CHECK, 1, UIU_DO_CHECK, "Check again");
        return k;
    }
    if (state != UIU_LIST_OK) {
        UIU_ADD(UIU_INFO, 0, UIU_NONE, "Cannot list the USB devices: %s", why ? why : "");
        UIU_ADD(UIU_CHECK, 1, UIU_DO_CHECK, "Check again");
        return k;
    }
    for (int i = 0; i < n && k < UIU_MAX; i++) {
        const MgrUsbHost *x = &d[i];
        if (!x->busid[0] || !mgr_usb_busid_ok(x->busid)) continue;   /* not plugged in */
        const char *name = x->desc[0] ? x->desc : "USB device";
        int mine = here && here[i];
        const char *tail = mine ? "" : x->attached ? "  (in use by another VM or computer)" : !x->shared ? "  (share and attach)" : "";
        UIU_ADD(UIU_DEVICE, mine || !x->attached, mine ? UIU_DETACH : !x->shared ? UIU_SHARE_ATTACH : UIU_ATTACH,
                "%.96s  [%s:%s, %s]%s", name, x->vid, x->pid, x->busid, tail);
        it[k - 1].checked = mine;
        if (x->attached && !mine) it[k - 1].action = UIU_NONE;
        mgr_copy(it[k - 1].busid, sizeof it[k - 1].busid, x->busid);   /* fits: checked above */
    }
    if (!k) UIU_ADD(UIU_INFO, 0, UIU_NONE, "No USB devices found");
#undef UIU_ADD
    return k;
}

#endif /* VSLOP_UI_USBMENU_H */
