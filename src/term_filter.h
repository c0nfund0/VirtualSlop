/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * term_filter.h - what a guest may send to the host's terminal (SEC-010).
 *
 * With -kernel and -bios on the Linux build, and -kernel on Windows, the
 * guest's COM1 output goes to vslop's own terminal, and port E9h's debug
 * console goes to stderr. A terminal acts on escape sequences, and some of
 * them reach beyond the text on screen: OSC sets the window title or writes
 * the host's clipboard (OSC 52), DCS/APC/PM/SOS strings drive terminal
 * extensions, and some CSI sequences report state back as typed input
 * (window title reports, CSI 21 t) or resize and move the window (CSI t).
 *
 * term_filter() passes what a guest's console needs - text, UTF-8, tab,
 * newline, carriage return, backspace, bell, CSI sequences (colours, cursor
 * moves, erasing, scroll regions, private modes such as the alternate
 * screen) and two-character escapes (ESC 7/8, ESC M, character sets) - and
 * drops the rest: OSC, DCS, APC, PM and SOS strings whole (to their BEL or
 * ST, or after TF_STRING_MAX bytes), CSI ... t, CSI sequences longer than
 * TF_SEQ_MAX, the C1 controls written as UTF-8 (C2 80..C2 9F, which a UTF-8
 * terminal takes as 8-bit CSI, OSC ...) and stray bytes 80h-9Fh outside a
 * UTF-8 sequence (the same controls to an 8-bit terminal), other C0
 * controls (SO/SI switch the character set until reset) and DEL.
 *
 * One TermFilter per output stream; no host calls (vslop_core.h includes
 * it for port E9h, the platform files for COM1). tests/test_term_filter.c
 * tests it.
 */
#ifndef TERM_FILTER_H
#define TERM_FILTER_H
#include <stdint.h>
#include <string.h>

#define TF_SEQ_MAX    64          /* longest CSI sequence passed on */
#define TF_STRING_MAX 4096        /* an unterminated OSC/DCS... ends here */

typedef struct {
    int st;                       /* TF_TEXT ... */
    uint8_t seq[TF_SEQ_MAX];      /* the escape sequence so far */
    int n;
    int cont;                     /* UTF-8 continuation bytes still expected */
    uint32_t str;                 /* bytes of a dropped string so far */
} TermFilter;

enum { TF_TEXT, TF_ESC, TF_ESC_INTER, TF_CSI, TF_SEQ_DROP, TF_STRING, TF_STRING_ESC, TF_C2 };

/* Feed one byte; the bytes to write now go to out (at most TF_SEQ_MAX + 1),
 * their count is returned. */
static size_t term_filter(TermFilter *f, uint8_t c, uint8_t *out)
{
    switch (f->st) {
    case TF_C2:                                   /* after C2: U+0080..U+00BF */
        f->st = TF_TEXT;
        if (c >= 0xA0 && c <= 0xBF) { out[0] = 0xC2; out[1] = c; return 2; }
        if (c >= 0x80 && c <= 0x9F) return 0;      /* a C1 control: both dropped */
        return term_filter(f, c, out);              /* not UTF-8: the C2 is dropped (never sent alone) */
    case TF_ESC:
        if (c == '[') { f->seq[f->n++] = c; f->st = TF_CSI; return 0; }
        if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') { f->st = TF_STRING; f->str = 0; return 0; }
        if (c >= 0x20 && c <= 0x2F) { f->seq[f->n++] = c; f->st = TF_ESC_INTER; return 0; }   /* ESC ( B ... */
        if (c >= 0x30 && c <= 0x7E) {               /* ESC 7, ESC M, ESC c ... */
            f->st = TF_TEXT;
            out[0] = 0x1B; out[1] = c;
            return 2;
        }
        f->st = TF_TEXT;                            /* ESC then a control: drop the ESC */
        return term_filter(f, c, out);
    case TF_ESC_INTER:
        if (c >= 0x20 && c <= 0x2F) {
            if (f->n < TF_SEQ_MAX - 1) f->seq[f->n++] = c; else f->st = TF_SEQ_DROP;
            return 0;
        }
        f->st = TF_TEXT;
        if (c >= 0x30 && c <= 0x7E) {
            out[0] = 0x1B; memcpy(out + 1, f->seq, (size_t)f->n); out[1 + f->n] = c;
            return (size_t)f->n + 2;
        }
        return term_filter(f, c, out);
    case TF_CSI:
        if (c >= 0x20 && c <= 0x3F) {
            if (f->n < TF_SEQ_MAX - 1) f->seq[f->n++] = c; else f->st = TF_SEQ_DROP;   /* too long */
            return 0;
        }
        f->st = TF_TEXT;
        if (c >= 0x40 && c <= 0x7E) {
            if (c == 't') return 0;                 /* window operations and reports */
            out[0] = 0x1B; memcpy(out + 1, f->seq, (size_t)f->n); out[1 + f->n] = c;
            return (size_t)f->n + 2;
        }
        return term_filter(f, c, out);              /* cut short by a control: dropped */
    case TF_SEQ_DROP:                               /* the rest of a sequence too long to pass */
        if (c >= 0x20 && c <= 0x3F) return 0;
        f->st = TF_TEXT;
        if (c >= 0x40 && c <= 0x7E) return 0;
        return term_filter(f, c, out);
    case TF_STRING:
    case TF_STRING_ESC:
        if (c == 0x07 || c == 0x18 || c == 0x1A || (f->st == TF_STRING_ESC && c == '\\') || ++f->str >= TF_STRING_MAX) {
            f->st = TF_TEXT;                        /* BEL, ST, CAN, SUB or the cap: done */
            return 0;
        }
        f->st = c == 0x1B ? TF_STRING_ESC : TF_STRING;
        return 0;
    default:
        break;
    }
    /* TF_TEXT. UTF-8 is followed only far enough to tell continuation
     * bytes from stray 80h..9Fh, which are dropped (in an 8-bit terminal
     * they are the C1 controls themselves). */
    if (f->cont && c >= 0x80 && c <= 0xBF) { f->cont--; out[0] = c; return 1; }
    f->cont = 0;
    if (c == 0x1B) { f->st = TF_ESC; f->n = 0; return 0; }
    if (c == 0xC2) { f->st = TF_C2; return 0; }
    if (c >= 0xC3 && c <= 0xF4) f->cont = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
    if (c >= 0x80 && c <= 0x9F) return 0;
    if ((c >= 0x20 && c != 0x7F) || c == '\n' || c == '\r' || c == '\t' || c == '\b' || c == 0x07) { out[0] = c; return 1; }
    return 0;
}

#endif
