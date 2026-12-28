// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_ovf.c - libFuzzer harness for an appliance's OVF descriptor
 * (src/disk/ovf.c on src/disk/xml_lite.c): `vslop import` and
 * vslop-manager's Import > Appliance read it from the package, untrusted.
 *
 * Input: the descriptor. Besides ASan/UBSan, what ovf_parse() accepts must
 * keep ovf.h's promises, since vmlib.c builds file names and vm.cfg from it:
 * every file name a plain one (no folder, "..", drive or URL), counts and
 * numbers inside their bounds, every string terminated.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/ovf.h"   /* -Isrc; linked with src/disk/ovf.c, src/disk/xml_lite.c */

static char buf[(1u << 20) + 1];
static OvfVm vm;

static void terminated(const char *s, size_t n) { if (!memchr(s, 0, n)) abort(); }

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n > sizeof buf - 1) n = sizeof buf - 1;   /* OVF_MAX_FILE is larger; the bound itself is tested in tests/test_ova.c */
    memcpy(buf, d, n);
    char err[400];
    if (!ovf_parse(buf, n, &vm, err, sizeof err)) { if (!err[0]) abort(); return 0; }
    terminated(vm.name, sizeof vm.name);
    terminated(vm.os_text, sizeof vm.os_text);
    terminated(vm.notes, sizeof vm.notes);
    if (vm.ndisk < 0 || vm.ndisk > OVF_DISKS || vm.nnic < 0 || vm.nnic > OVF_NICS) abort();
    if (vm.cpus < 0 || vm.cpus > OVF_CPUS_MAX || vm.ram_mb > (1ull << 24) || (vm.ram_mb && vm.ram_mb < 4)) abort();
    if (vm.os < OVF_OS_OTHER || vm.os > OVF_OS_LINUX || (vm.secure_boot && !vm.efi)) abort();
    for (int i = 0; i < vm.nnic; i++) if (strcmp(vm.nic_model[i], "virtio") && strcmp(vm.nic_model[i], "e1000e")) abort();
    for (int i = 0; i < vm.ndisk; i++) {
        const OvfDisk *k = &vm.disk[i];
        terminated(k->href, sizeof k->href);
        terminated(k->bus, sizeof k->bus);
        if (k->href[0] && !ovf_plain_name(k->href)) abort();
        if (k->capacity > OVF_CAP_MAX) abort();
        if (strcmp(k->bus, "ide") && strcmp(k->bus, "ahci") && strcmp(k->bus, "nvme") && strcmp(k->bus, "virtio")) abort();
        if (!k->cdrom && !k->href[0] && !k->capacity) abort();
    }
    return 0;
}
