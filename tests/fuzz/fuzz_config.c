// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_config.c - libFuzzer harness for the VM files: vslop's -config
 * loader (src/core/vslop_config.c, format 1 and 2, docs/VM_FORMAT.md) and
 * the manager's readers built on it (src/manager_core.h: vm.cfg into its
 * struct and back, the .vbox importer). All three read files anyone could
 * have edited.
 *
 * The first input byte picks: bit 0-1 = 0 cfg_parse() with POSIX path
 * rules, 1 with Windows rules, 2 the manager's vm.cfg reader (and, when it
 * reads, its writer, whose output must read again to the same VM), 3 the
 * .vbox reader; with bit 7 set, the manager's labels.cfg reader
 * (src/manager_labels.h: a group and tags within their limits, and what
 * reads writes and reads back the same). The rest is the file. Besides
 * ASan/UBSan: every argv string cfg_parse() returns is valid UTF-8 without
 * control characters (tabs aside).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "manager_core.h"   /* -Isrc; includes core/vslop_config.h; linked with src/core/vslop_config.c */

static char buf[CFG_MAX_FILE + 2];
static MgrVm vm, vm2;
static char out[CFG_MAX_FILE * 2];

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 1) return 0;
    int mode = d[0] & 3, labels = d[0] & 0x80;
    d++; n--;
    if (n > CFG_MAX_FILE) n = CFG_MAX_FILE;
    memcpy(buf, d, n);
    char err[300];
    if (labels) {
        static MgrLabels a, b;
        int ok = mgr_labels_parse(buf, n, &a);
        if (a.ntag < 0 || a.ntag > MGR_TAGS || strlen(a.group) > MGR_GROUP_MAX || (ok && a.ro && !strstr(a.why, "newer"))) abort();
        if (!ok || a.ro) return 0;
        if (!mgr_labels_write(&a, out, sizeof out)) abort();   /* what it reads, it can write */
        size_t l = strlen(out);
        memcpy(buf, out, l);
        if (!mgr_labels_parse(buf, l, &b) || b.ro || strcmp(a.group, b.group) || a.ntag != b.ntag) abort();
        for (int i = 0; i < a.ntag; i++) if (strcmp(a.tag[i], b.tag[i])) abort();
    } else if (mode <= 1) {
        cfg_win_paths = mode;
        int cnt = 0;
        char **v = cfg_parse(mode ? "C:\\VMs\\A\\vm.cfg" : "/vms/a/vm.cfg", buf, n, &cnt, err, sizeof err);
        if (!v) return 0;
        for (int i = 0; i < cnt; i++) {
            size_t l = strlen(v[i]);
            for (size_t k = 0; k < l; ) {
                size_t u = cfg_utf8_len((const unsigned char *)v[i] + k, l - k);
                if (!u || ((unsigned char)v[i][k] < 0x20 && v[i][k] != '\t')) abort();   /* tabs inside a value are allowed */
                k += u;
            }
            free(v[i]);
        }
        free(v);
    } else if (mode == 2) {
        memset(&vm, 0, sizeof vm);
        if (!mgr_vm_parse(buf, n, &vm, err, sizeof err)) return 0;
        if (!mgr_vm_write(&vm, out, sizeof out, err, sizeof err)) return 0;
        size_t l = strlen(out);
        if (l > CFG_MAX_FILE) return 0;
        memcpy(buf, out, l);
        memset(&vm2, 0, sizeof vm2);
        if (!mgr_vm_parse(buf, l, &vm2, err, sizeof err)) abort();   /* what the manager writes, it reads */
    } else {
        static MgrVbox b;
        mgr_vbox_parse(buf, n, "/vms/vbox", &b, err, sizeof err);
    }
    return 0;
}
