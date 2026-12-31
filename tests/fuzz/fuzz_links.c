// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_links.c - libFuzzer harness for a VM folder's linked-clones.cfg
 * (src/disk/linked_clones.h, dsnap_links_parse(); 0.4): an untrusted file
 * (a VM folder may come from anywhere) that vslop and vslop-manager read
 * before a snapshot delete or restore and before deleting a VM.
 *
 * The input is the file. Invariants (abort() = a finding): the count is
 * -1 or 0..DSNAP_LINKS_MAX; every record's ID is 1..1000000 and its NAME
 * a bare folder name - not empty, NUL-terminated inside its buffer, no
 * '/', '\\', ':' or control character, not starting with '.', so that
 * "next to this VM's folder" is the only place it can name; and a file
 * written from the records (the way vslop writes it) parses back to the
 * same records.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "disk/linked_clones.h"   /* -Isrc; header-only */

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static DsLink l[DSNAP_LINKS_MAX], l2[DSNAP_LINKS_MAX];
    char err[300];
    int k = dsnap_links_parse((const char *)d, n, l, err, sizeof err);
    if (k < -1 || k > DSNAP_LINKS_MAX) abort();
    if (k < 0) { if (!memchr(err, 0, sizeof err)) abort(); return 0; }
    static char out[DSNAP_LINKS_MAX * 230 + 32];
    size_t o = (size_t)snprintf(out, sizeof out, "format = %d\n", DSNAP_LINKS_FORMAT);
    for (int i = 0; i < k; i++) {
        size_t nl = strnlen(l[i].name, sizeof l[i].name);
        if (nl >= sizeof l[i].name || l[i].snap < 1 || l[i].snap > 1000000 || !dsnap_link_name_ok(l[i].name, nl)) abort();
        if (strpbrk(l[i].name, "/\\:") || l[i].name[0] == '.') abort();
        o += (size_t)snprintf(out + o, sizeof out - o, "clone = %d,%s\n", l[i].snap, l[i].name);
        if (o >= sizeof out) abort();
    }
    if (dsnap_links_parse(out, o, l2, err, sizeof err) != k) abort();
    for (int i = 0; i < k; i++)
        if (l2[i].snap != l[i].snap || strcmp(l2[i].name, l[i].name)) abort();
    return 0;
}
