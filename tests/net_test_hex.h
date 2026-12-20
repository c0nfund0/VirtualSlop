/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hex literals and generated vectors in the network tests. */
#ifndef NET_TEST_HEX_H
#define NET_TEST_HEX_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int test_hex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = strlen(s);
    if (n % 2 || n / 2 > cap || strspn(s, "0123456789abcdefABCDEF") != n) return 0;
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return 0;
        out[i] = (uint8_t)v;
    }
    return 1;
}
#endif
