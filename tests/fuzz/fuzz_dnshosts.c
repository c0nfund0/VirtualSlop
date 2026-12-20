// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_dnshosts.c - libFuzzer harness for the dns-hosts= file's parser and
 * lookups (src/net/net_dnshosts.c): the input is the file. A file that
 * parses has at most NDC_HOSTS_MAX names; lookups of names cut from the
 * input (made plain: lower case, letters, digits, '-', '_', dots) answer
 * 0, 1 or 2 and never read past the name.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "net/net_dnshosts.h"   /* -Isrc; linked with src/net/net_dnshosts.c */

static char buf[NDC_FILE_MAX + 1];
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n > NDC_FILE_MAX + 1) n = NDC_FILE_MAX + 1;
    memcpy(buf, d, n);
    uint32_t v6 = 0, dups = 0;
    char err[300];
    NdcHosts *h = ndc_hosts_parse(buf, n, &v6, &dups, err, sizeof err);
    if (!h) {
        if (!err[0] || strlen(err) >= sizeof err) abort();
        return 0;
    }
    if (n > NDC_FILE_MAX || ndc_hosts_count(h) > NDC_HOSTS_MAX) abort();
    /* names cut from the input: every run of up to 253 bytes after a space */
    for (size_t i = 0; i < n; i++) {
        if (i && buf[i - 1] != ' ' && buf[i - 1] != '\t') continue;
        char *name = (char *)malloc(254);   /* exactly the name: ASan sees a read past it */
        if (!name) break;
        uint32_t len = 0;
        for (size_t k = i; k < n && len < 253; k++) {
            char c = buf[k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) break;
            name[len++] = c;
        }
        uint32_t ip = 0;
        int r = len ? ndc_hosts_find(h, name, len, &ip) : 0;
        free(name);
        if (r < 0 || r > 2) abort();
    }
    ndc_hosts_free(h);
    return 0;
}
