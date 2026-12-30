/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * utf16_path.h - the parent paths in VHD and VHDX differencing disks:
 * UTF-16 (little-endian there; a VHD's parent name is big-endian) to and
 * from UTF-8, refusing what no path vslop follows may hold: NUL and other
 * control characters, unpaired surrogates, overlong UTF-8. Bounded: at
 * most UTF16_PATH_UNITS units. Shared by disk_vhd.c and disk_vhdx.c.
 */
#ifndef VSLOP_DISK_UTF16_PATH_H
#define VSLOP_DISK_UTF16_PATH_H
#include <stddef.h>
#include <stdint.h>

#define UTF16_PATH_UNITS 1024
#define UTF16_PATH_MAX   (3 * UTF16_PATH_UNITS + 1)   /* UTF-8 bytes with the NUL */

/* n units at u (little-endian) -> out (UTF16_PATH_MAX bytes). 1 = ok. */
static inline int utf16_path_to8(const uint8_t *u, uint32_t n, char *out)
{
    size_t o = 0;
    if (n > UTF16_PATH_UNITS) return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = (uint32_t)u[2 * i] | (uint32_t)u[2 * i + 1] << 8;
        if (c >= 0xDC00 && c < 0xE000) return 0;
        if (c >= 0xD800 && c < 0xDC00) {
            if (i + 1 >= n) return 0;
            uint32_t d = (uint32_t)u[2 * i + 2] | (uint32_t)u[2 * i + 3] << 8;
            if (d < 0xDC00 || d >= 0xE000) return 0;
            c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
            i++;
        }
        if (c < 0x20 || (c >= 0x7F && c < 0xA0)) return 0;   /* C0, DEL, C1: never reach a terminal */
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = (char)(0xC0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { out[o++] = (char)(0xE0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
        else { out[o++] = (char)(0xF0 | c >> 18); out[o++] = (char)(0x80 | (c >> 12 & 63)); out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63)); }
    }
    out[o] = 0;
    return 1;
}
/* UTF-8 s -> little-endian UTF-16 units at out (room for UTF16_PATH_UNITS): the count, or -1 */
static inline int utf16_path_from8(const char *s, uint8_t *out)
{
    int n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t c;
        int k;
        if (*p < 0x80) { c = *p; k = 1; }
        else if ((*p & 0xE0) == 0xC0) { c = *p & 0x1Fu; k = 2; }
        else if ((*p & 0xF0) == 0xE0) { c = *p & 0x0Fu; k = 3; }
        else if ((*p & 0xF8) == 0xF0) { c = *p & 0x07u; k = 4; }
        else return -1;
        for (int i = 1; i < k; i++) {
            if ((p[i] & 0xC0) != 0x80) return -1;
            c = c << 6 | (p[i] & 0x3Fu);
        }
        if (c < 0x20 || (c >= 0x7F && c < 0xA0) || (c >= 0xD800 && c < 0xE000) || c > 0x10FFFF) return -1;
        if ((k == 2 && c < 0x80) || (k == 3 && c < 0x800) || (k == 4 && c < 0x10000)) return -1;   /* overlong */
        p += k;
        uint32_t w[2];
        int m = 1;
        if (c >= 0x10000) { c -= 0x10000; w[0] = 0xD800 + (c >> 10); w[1] = 0xDC00 + (c & 0x3FF); m = 2; }
        else w[0] = c;
        if (n + m > UTF16_PATH_UNITS) return -1;
        for (int i = 0; i < m; i++) { out[2 * n] = (uint8_t)w[i]; out[2 * n + 1] = (uint8_t)(w[i] >> 8); n++; }
    }
    return n;
}

#endif /* VSLOP_DISK_UTF16_PATH_H */
