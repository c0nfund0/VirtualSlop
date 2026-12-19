// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_update.c - libFuzzer harness for vslop-manager's update check
 * (src/manager_update_core.h): what GitHub's API answers is untrusted.
 *
 * The first input byte picks: bit 0-1 = 0 or 1 the release reader (JSON),
 * then every channel's choice against two running versions; 2 the version
 * parser and order on the rest's lines; 3 the settings file reader and
 * writer. Besides ASan/UBSan: the reader's strings are NUL-terminated
 * within their fields, notes hold no control characters but LF and tab, a
 * kept link starts with the repository's release page, and the version
 * order is antisymmetric.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "manager_update_core.h"

static UpdRelease rel[UPD_MAX_REL];

static void check_release(const UpdRelease *r)
{
    if (memchr(r->tag, 0, sizeof r->tag) == NULL || memchr(r->url, 0, sizeof r->url) == NULL ||
        memchr(r->notes, 0, sizeof r->notes) == NULL || memchr(r->build, 0, sizeof r->build) == NULL) abort();
    if (strncmp(r->url, UPD_PAGE, strlen(UPD_PAGE))) abort();
    for (const unsigned char *p = (const unsigned char *)r->notes; *p; p++)
        if ((*p < 0x20 && *p != '\n' && *p != '\t') || *p == 0x7F) abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 1) return 0;
    int mode = d[0] & 3;
    d++; n--;
    if (mode <= 1) {
        int count = 0;
        char err[200];
        if (!upd_parse_releases((const char *)d, n, rel, mode ? 2 : UPD_MAX_REL, &count, err, sizeof err)) return 0;
        for (int i = 0; i < count; i++) check_release(&rel[i]);
        for (int c = 0; c < UPD_NCHAN; c++) {
            int a = upd_pick(rel, count, c, "v0.1.0", NULL);
            int b = upd_pick(rel, count, c, "v0.2.0-rc1-3-gabcd", count ? upd_release_id(&rel[0]) : NULL);
            if (a >= count || b >= count) abort();
        }
    } else if (mode == 2) {
        char a[64] = "", b[64] = "";
        size_t i = 0, k = 0;
        while (i < n && d[i] != '\n' && k < sizeof a - 1) a[k++] = (char)d[i++];
        while (i < n && d[i] != '\n') i++;
        i++;
        k = 0;
        while (i < n && d[i] != '\n' && k < sizeof b - 1) b[k++] = (char)d[i++];
        UpdVer x, y;
        if (upd_ver_parse(a, &x) && upd_ver_parse(b, &y)) {
            int p = upd_ver_cmp(&x, &y), q = upd_ver_cmp(&y, &x);
            if ((p > 0) != (q < 0) || (p == 0) != (q == 0)) abort();
        }
    } else {
        UpdSettings s, t;
        char out[512];
        memset(&s, 0, sizeof s);
        upd_settings_parse((const char *)d, n, &s);
        if (!upd_settings_write(&s, out, sizeof out)) abort();
        memset(&t, 0, sizeof t);
        upd_settings_parse(out, strlen(out), &t);
        if (t.asked != s.asked || t.enabled != s.enabled || t.channel != s.channel || t.last != s.last || strcmp(t.skip, s.skip)) abort();
    }
    return 0;
}
