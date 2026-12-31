// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_snaptree.c - libFuzzer harness for snapshots.cfg, the list of a VM's
 * disk snapshots (src/disk/disk_snap.c: dsnap_parse(), on vm.cfg's lexer).
 * A VM folder may come from anywhere, so the file is untrusted input.
 *
 * Input: the file. Besides ASan/UBSan: a file dsnap_parse() accepts must be
 * written by dsnap_format() into text that parses again and writes the
 * same text (the snapshot operations commit only what reads back), and
 * every reference in it must resolve (dsnap_image()/dsnap_snap()); and
 * (SECURITY.md AUD-02) every snapshot image is vslop's own
 * Snapshots/{UUID}.vdi, every raw image one of the disk lines (or of the
 * disks set aside, 0.7), every image a disk set aside names on its chain.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/disk_snap.h"   /* -Isrc; linked with src/disk/disk_snap.c, src/core/vslop_config.c, src/core/log.c */

/* the parts of the platform contract disk_snap.c links to (unused here) */
void die(const char *fmt, ...) { (void)fmt; abort(); }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; *ro = 0; return 0; }
void host_close(HostFile f) { (void)f; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_file_id(HostFile f, uint64_t id[2]) { (void)f; (void)id; return 0; }   /* no file ids: a reopen compares sizes and headers only */
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_path_exists(const char *path) { (void)path; return 0; }

static char buf[DSNAP_MAX_FILE + 2];

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n > DSNAP_MAX_FILE) n = DSNAP_MAX_FILE;
    memcpy(buf, d, n);
    DsTree t, t2;
    char err[400];
    if (!dsnap_parse(buf, n, &t, err, sizeof err)) return 0;
    for (int i = 0; i < t.nimg; i++) if (t.img[i].parent && !dsnap_image(&t, t.img[i].parent)) abort();
    for (int i = 0; i < t.nimg; i++) {
        const DsImage *im = &t.img[i];
        if (im->parent && (!dsnap_own_name(im) || !dsnap_path_inside("vm", im->path))) abort();
        int on = !im->raw;
        for (int d2 = 0; d2 < t.ndisk && !on; d2++) on = dsnap_same_path(im->path, t.disk[d2]);
        for (int a = 0; a < t.naside && !on; a++) on = dsnap_same_path(im->path, t.aside[a]);   /* 0.7: a disk set aside */
        if (!on) abort();
    }
    for (int d2 = 0; d2 < t.ndisk; d2++) if (!dsnap_image(&t, t.top[d2])) abort();
    for (int a = 0; a < t.naside; a++) if (!dsnap_image(&t, t.aside_top[a]) || dsnap_aside_of(&t, t.aside_top[a]) != a) abort();
    for (int i = 0; i < t.nsnap; i++) {
        if (t.snap[i].parent && !dsnap_snap(&t, t.snap[i].parent)) abort();
        for (int d2 = 0; d2 < t.ndisk; d2++) if (!dsnap_image(&t, t.snap[i].img[d2])) abort();
        for (int a = 0; a < t.naside; a++)
            if (t.snap[i].aimg[a] && (!dsnap_image(&t, t.snap[i].aimg[a]) || dsnap_aside_of(&t, t.snap[i].aimg[a]) != a)) abort();
    }
    size_t m = 0, m2 = 0;
    char *txt = dsnap_format(&t, &m);
    if (!txt) abort();
    char *again = (char *)malloc(m + 1);
    if (!again) abort();
    memcpy(again, txt, m);
    if (!dsnap_parse(again, m, &t2, err, sizeof err)) abort();   /* its own output must read back */
    char *txt2 = dsnap_format(&t2, &m2);
    if (!txt2 || m != m2 || memcmp(txt, txt2, m)) abort();
    free(txt); free(txt2); free(again);
    dsnap_free(&t); dsnap_free(&t2);
    return 0;
}
