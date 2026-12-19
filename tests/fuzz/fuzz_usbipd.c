// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_usbipd.c - libFuzzer harness for vslop-manager's reader of
 * "usbipd state" (src/manager_usb.h: mgr_usbipd_state_parse(), then
 * mgr_usb_resolve() for a VM with four usb-device entries). The input is
 * the program's output, which carries strings from USB devices.
 * Besides ASan/UBSan: every device read has a well-formed bus ID (or
 * none), a description without control characters, and every bus ID
 * found is one of the devices'.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "manager_usb.h"   /* -Isrc; manager_core.h, core/vslop_config.h; linked with src/core/vslop_config.c */

static MgrUsbHost h[MGR_USBIPD_DEVS];

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    char err[200], notes[1024] = "";
    if (n > MGR_USBIPD_MAX + 1) n = MGR_USBIPD_MAX + 1;
    int m = mgr_usbipd_state_parse((const char *)d, n, h, MGR_USBIPD_DEVS, err, sizeof err);
    if (m < 0) return 0;
    if (m > MGR_USBIPD_DEVS) abort();
    for (int i = 0; i < m; i++) {
        if (h[i].busid[0] && !mgr_usb_busid_ok(h[i].busid)) abort();
        if (strlen(h[i].vid) != 4 || strlen(h[i].pid) != 4) abort();
        if (h[i].serial[0] && !mgr_usb_serial_ok(h[i].serial)) abort();
        for (const char *q = h[i].desc; *q; q++) if ((unsigned char)*q < 0x20 || *q == 0x7F) abort();
    }
    static MgrVm vm;
    memset(&vm, 0, sizeof vm);
    vm.nusb = 4;
    mgr_usb_parse("usb-device", "0781:5581", &vm.usbd[0]);
    mgr_usb_parse("usb-device", "0781:5581,serial=AB", &vm.usbd[1]);
    mgr_usb_parse("usb-device", "10c4:ea60", &vm.usbd[2]);
    mgr_usb_parse("usbdev", "1-4", &vm.usbd[3]);
    mgr_usb_resolve(&vm, h, m, -1, notes, sizeof notes);
    for (int i = 0; i < vm.nusb; i++) {
        if (!vm.usbd[i].at[0]) continue;
        int ok = 0;
        for (int k = 0; k < m; k++) ok |= !strcmp(h[k].busid, vm.usbd[i].at);
        if (!ok || !mgr_usb_busid_ok(vm.usbd[i].at)) abort();
    }
    return 0;
}
