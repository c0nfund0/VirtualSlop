/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Unit test of src/core/term_filter.c (SEC-010): what a guest's console output
 * may reach the host terminal with. Built with ASan + UBSan by
 * tests/test_term_filter.sh. Last, a random byte soup: output never holds
 * an OSC/DCS/APC/PM/SOS introducer, a UTF-8 C1 control, a CSI ... t or a
 * C0 control outside the allowed set, and never more than the buffer size
 * per byte.
 */
#include <stdio.h>
#include <stdlib.h>
#include "core/term_filter.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static size_t run(const char *in, size_t n, char *out)
{
    TermFilter f;
    memset(&f, 0, sizeof f);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t b[TF_SEQ_MAX + 2];
        size_t k = term_filter(&f, (uint8_t)in[i], b);
        CHECK(k <= TF_SEQ_MAX + 1, "%zu bytes for one", k);
        memcpy(out + o, b, k);
        o += k;
    }
    out[o] = 0;
    return o;
}
#define T(in, want) do { static char o_[8192]; size_t l_ = run(in, sizeof in - 1, o_); \
    CHECK(l_ == sizeof want - 1 && !memcmp(o_, want, l_), "%s: got [%s]", #in, o_); } while (0)

int main(void)
{
    T("hello, world\r\n\tx\b!\a", "hello, world\r\n\tx\b!\a");
    T("J\xC3\xA4rvi \xE2\x82\xAC \xF0\x9F\x92\xBE \xC2\xA9", "J\xC3\xA4rvi \xE2\x82\xAC \xF0\x9F\x92\xBE \xC2\xA9");
    /* CSI: colours, cursor, erase, private modes */
    T("\x1b[1;31mred\x1b[0m\x1b[2J\x1b[H\x1b[?1049h\x1b[?25l\x1b[10;20r", "\x1b[1;31mred\x1b[0m\x1b[2J\x1b[H\x1b[?1049h\x1b[?25l\x1b[10;20r");
    /* two-character escapes and character sets */
    T("\x1b" "7a\x1b" "8\x1bM\x1b(B\x1b)0", "\x1b" "7a\x1b" "8\x1bM\x1b(B\x1b)0");
    /* OSC: title and clipboard, BEL or ST, dropped whole */
    T("a\x1b]0;owned\x07" "b\x1b]52;c;ZXZpbA==\x1b\\c", "abc");
    /* DCS, APC, PM, SOS */
    T("a\x1bP+q544e\x1b\\b\x1b_x\x1b\\c\x1b^y\x07" "d\x1bXz\x07" "e", "abcde");
    /* unterminated OSC ends at CAN or the cap */
    T("a\x1b]2;xx\x18" "b", "ab");
    /* window operations and title reports */
    T("a\x1b[8;1;1t\x1b[21tb\x1b[3;0;0tc", "abc");
    /* C1 controls as UTF-8: 8-bit CSI, OSC, DCS */
    T("a\xC2\x9B" "2Jb\xC2\x9D" "0;t\xC2\x9C" "c", "a2Jb0;tc");
    /* C0 controls that are not passed: SO/SI, NUL, DEL, VT, FF, ESC + control */
    /* stray 80h-9Fh (8-bit C1) outside UTF-8; inside it they are kept */
    T("a\x9b" "2Jb\x85" "c\xE2\x80\x9C" "d", "a2Jbc\xE2\x80\x9C" "d");
    T("a\x0e" "b\x0f" "c\x00" "d\x7f" "e\x0b\x0c" "f\x1b\x01g", "abcdefg");
    /* a CSI cut short by a control, or too long */
    {
        static char in[300], out[600];
        int n = 0;
        in[n++] = 'a'; in[n++] = 0x1b; in[n++] = '[';
        for (int i = 0; i < 200; i++) in[n++] = '1';
        in[n++] = 'm'; in[n++] = 'b';
        size_t l = run(in, (size_t)n, out);
        CHECK(l == 2 && !memcmp(out, "ab", 2), "long CSI: got %zu [%s]", l, out);
    }
    T("a\x1b[12\nb", "a\nb");
    /* random input: nothing dangerous comes out */
    srand(7);
    static char in[1 << 16], out[1 << 18];
    for (int round = 0; round < 200; round++) {
        size_t n = 0;
        while (n < sizeof in - 8) {
            int r = rand() % 16;
            if (r < 4) in[n++] = 0x1b;
            else if (r < 5) in[n++] = (char)0xC2;
            else if (r < 6) { const char *s = "[]P_^X\\t;?0179"; in[n++] = s[rand() % 14]; }
            else in[n++] = (char)(rand() & 0xFF);
        }
        size_t l = run(in, n, out);
        int bad = 0;
        for (size_t i = 0; i < l && !bad; i++) {
            uint8_t c = (uint8_t)out[i];
            if (c == 0x1b) {
                uint8_t d = i + 1 < l ? (uint8_t)out[i + 1] : 0;
                if (d == ']' || d == 'P' || d == '_' || d == '^' || d == 'X') bad = 1;
                if (d == '[') {   /* the CSI's final byte is not 't' */
                    size_t j = i + 2;
                    while (j < l && (uint8_t)out[j] >= 0x20 && (uint8_t)out[j] <= 0x3F) j++;
                    if (j >= l || out[j] == 't') bad = 2;
                }
            } else if (c == 0xC2 && (i + 1 >= l || (uint8_t)out[i + 1] < 0xA0 || (uint8_t)out[i + 1] > 0xBF)) bad = 3;
            else if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\b' && c != 0x07) bad = 4;
            else if (c == 0x7F) bad = 5;
            if (bad) CHECK(0, "random round %d: bad output (%d) at %zu", round, bad, i);
        }
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
