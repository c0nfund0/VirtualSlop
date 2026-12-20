/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmwin.c - src/ui_vmwin.h, the VM window's platform-free part: the
 * host key (Right Ctrl) and what it eats, the commands its chords give,
 * asking by pressing twice (SDL), the VM's name and the title, -menu; the
 * Devices > USB devices menu's items (src/ui_usbmenu.h). Run by
 * tests/test_vmwin.sh.
 */
#include <stdio.h>
#include "ui_vmwin.h"
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"   /* manager_core.h: a header of static functions */
#endif
#include "ui_usbmenu.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define HOST 1
#define R_ID 0x13
static int hk(UiHostKeyState *k, int host, int key, int id, int down) { return ui_hostkey(k, host, key, id, down, 0); }

static void usbmenu_tests(void)
{
    static MgrUsbHost d[MGR_USBIPD_DEVS + 8];
    static UiUsbItem it[UIU_MAX];
    int here[MGR_USBIPD_DEVS + 8] = { 0 };
    memset(d, 0, sizeof d);
    snprintf(d[0].busid, 32, "1-4"); snprintf(d[0].vid, 5, "0781"); snprintf(d[0].pid, 5, "5581"); snprintf(d[0].desc, MGR_USB_DESC, "Stick & Co");
    d[0].shared = 1;
    snprintf(d[1].busid, 32, "1-7"); snprintf(d[1].vid, 5, "10c4"); snprintf(d[1].pid, 5, "ea60"); snprintf(d[1].desc, MGR_USB_DESC, "UART \x1b[2J");
    snprintf(d[2].busid, 32, "2-1"); snprintf(d[2].vid, 5, "046d"); snprintf(d[2].pid, 5, "c52b"); d[2].shared = d[2].attached = 1;
    snprintf(d[3].vid, 5, "090c"); snprintf(d[3].pid, 5, "1000"); d[3].shared = 1;   /* not plugged in */
    snprintf(d[4].busid, 32, "1-5"); snprintf(d[4].vid, 5, "1234"); snprintf(d[4].pid, 5, "5678"); d[4].shared = d[4].attached = 1;
    here[4] = 1;   /* attached here: usbipd lists it as a client's too */
    int n = ui_usb_menu(d, 5, here, UIU_LIST_OK, NULL, NULL, it);
    CHECK(n == 4, "usb menu: 4 plugged-in devices (%d)", n);
    CHECK(!strcmp(it[0].label, "Stick && Co  [0781:5581, 1-4]") && it[0].enabled && !it[0].checked && it[0].action == UIU_ATTACH &&
          !strcmp(it[0].busid, "1-4"), "shared: attach, '&' escaped: %s", it[0].label);
    CHECK(!strcmp(it[1].label, "UART ?[2J  [10c4:ea60, 1-7]  (share and attach)") && it[1].enabled && it[1].action == UIU_SHARE_ATTACH,
          "not shared: share and attach, cleaned: %s", it[1].label);
    CHECK(strstr(it[2].label, "USB device  [046d:c52b, 2-1]  (in use by another VM or computer)") && !it[2].enabled && it[2].action == UIU_NONE,
          "another client's: greyed: %s", it[2].label);
    CHECK(it[3].checked && it[3].enabled && it[3].action == UIU_DETACH && !strstr(it[3].label, "in use"), "here: ticked, detach: %s", it[3].label);
    n = ui_usb_menu(d, 5, here, UIU_LIST_MISSING, NULL, NULL, it);
    CHECK(n == 4 && it[0].kind == UIU_INFO && !it[0].enabled && strstr(it[0].label, "not installed") && it[1].action == UIU_DO_INSTALL &&
          it[2].action == UIU_DO_URL && it[3].action == UIU_DO_CHECK && it[1].enabled, "usbipd-win missing: install, manual, check again");
    n = ui_usb_menu(d, 5, here, UIU_LIST_FAILED, "usbipd did not answer \x1b]0;x\x07", NULL, it);
    CHECK(n == 2 && strstr(it[0].label, "usbipd did not answer ?]0;x?") && !it[0].enabled && it[1].action == UIU_DO_CHECK, "failed: %s", it[0].label);
    n = ui_usb_menu(d, 5, here, UIU_LIST_OK, NULL, "attaching 1-4", it);
    CHECK(n == 1 && !it[0].enabled && !strcmp(it[0].label, "Working: attaching 1-4"), "busy: %s", it[0].label);
    n = ui_usb_menu(d, 0, here, UIU_LIST_OK, NULL, NULL, it);
    CHECK(n == 1 && !it[0].enabled && strstr(it[0].label, "No USB devices"), "none");
    /* long names: cut at a character, '&'s doubled, never past the label */
    char longd[MGR_USB_DESC];
    memset(longd, 0, sizeof longd);
    for (int i = 0; i + 2 < MGR_USB_DESC - 1; i += 2) { longd[i] = (char)0xC3; longd[i + 1] = (char)0xA4; }   /* "ä" repeated */
    memcpy(d[0].desc, longd, sizeof longd);
    n = ui_usb_menu(d, 1, here, UIU_LIST_OK, NULL, NULL, it);
    size_t l = strlen(it[0].label);
    int valid = l < UIU_LABEL;
    for (size_t i = 0; i < l && valid; ) { size_t k = cfg_utf8_len((const unsigned char *)it[0].label + i, l - i); valid = k > 0; i += k ? k : 1; }
    CHECK(n == 1 && valid, "a long UTF-8 name: whole characters only (%zu bytes)", l);
    memset(d[0].desc, '&', MGR_USB_DESC - 1); d[0].desc[MGR_USB_DESC - 1] = 0;
    n = ui_usb_menu(d, 1, here, UIU_LIST_OK, NULL, NULL, it);
    CHECK(n == 1 && strlen(it[0].label) < UIU_LABEL && strspn(it[0].label, "&") % 2 == 0, "'&' doubled within the label");
    snprintf(d[0].busid, 32, "1;rm");
    n = ui_usb_menu(d, 1, here, UIU_LIST_OK, NULL, NULL, it);
    CHECK(n == 1 && it[0].kind == UIU_INFO, "a bad bus ID is not offered");
    for (int i = 0; i < MGR_USBIPD_DEVS + 8; i++) { snprintf(d[i].busid, 32, "1-%d", i + 1); snprintf(d[i].vid, 5, "1234"); snprintf(d[i].pid, 5, "5678"); d[i].shared = 1; }
    n = ui_usb_menu(d, MGR_USBIPD_DEVS + 8, NULL, UIU_LIST_OK, NULL, NULL, it);
    CHECK(n == UIU_MAX, "at most UIU_MAX items (%d)", n);
}

int main(void)
{
    usbmenu_tests();
    UiHostKeyState k;
    ui_hostkey_reset(&k);
    /* plain keys, F11 among them, pass */
    CHECK(hk(&k, 0, UIK_OTHER, 0x57, 1) == UI_HK_PASS && hk(&k, 0, UIK_OTHER, 0x57, 0) == UI_HK_PASS, "F11 to the guest");
    CHECK(hk(&k, 0, 'R', R_ID, 1) == UI_HK_PASS && hk(&k, 0, 'R', R_ID, 0) == UI_HK_PASS, "R alone to the guest");
    /* Right Ctrl+R: the reset command; neither key reaches the guest, its key-up neither */
    CHECK(hk(&k, HOST, 0, 0x11D, 1) == UI_HK_EAT, "host down eaten");
    CHECK(ui_hostkey(&k, HOST, 0, 0x11D, 1, 1) == UI_HK_EAT, "host repeat eaten");
    CHECK(hk(&k, 0, 'R', R_ID, 1) == VMC_RESET, "host+R: reset");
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
    CHECK(!strcmp(t, "DEV - vslop"), "plain: %s", t);
    ut.mouse_cap = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop - mouse captured (Right Ctrl releases)"), "captured: %s", t);
    ut.mouse_cap = 0; ut.paused = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop - Paused (Right Ctrl+P resumes)"), "paused: %s", t);
    ut.crashed = 1; ut.crash_why = "WHvRunVirtualProcessor failed"; ut.mouse_cap = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop - CRASHED: WHvRunVirtualProcessor failed (Right Ctrl+R resets)"), "crashed: %s", t);
    memset(&ut, 0, sizeof ut);
    ut.asking = VMC_RESET;
    ut.note = " - shutting down";
    ui_title(&ut, t, sizeof t);
    CHECK(strstr(t, "vslop - press Right Ctrl+R again within 5 s to RESET") == t && strstr(t, "shutting down"), "asking: %s", t);
    memset(&ut, 0, sizeof ut);
    ut.name = "DEV";
    ut.menu_hint = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strcmp(t, "DEV - vslop - Right Ctrl: menu"), "menu hint: %s", t);
    ut.mouse_cap = 1;
    ui_title(&ut, t, sizeof t);
    CHECK(!strstr(t, ": menu") && strstr(t, "Right Ctrl releases"), "captured: the capture's note instead: %s", t);
    /* -menu */
    CHECK(ui_menu_parse("auto") == UI_MENU_AUTO && ui_menu_parse("always") == UI_MENU_ALWAYS, "-menu auto|always");
    CHECK(ui_menu_parse("on") < 0 && ui_menu_parse("") < 0 && ui_menu_parse(NULL) < 0, "-menu: others refused");
    ui_title(&ut, t, 10);
    CHECK(strlen(t) == 9, "short buffer");
    printf("%s: vmwin (host key, chords, asking twice, name, title): %d checks\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0;
}
