/* SPDX-License-Identifier: GPL-3.0-or-later */
/* term_filter.c - see term_filter.h. */
#include "core/term_filter.h"

#define TF_STRING_MAX 4096        /* an unterminated OSC/DCS... ends here */

enum { TF_TEXT, TF_ESC, TF_ESC_INTER, TF_CSI, TF_SEQ_DROP, TF_STRING, TF_STRING_ESC, TF_C2 };

/* Feed one byte; the bytes to write now go to out (at most TF_SEQ_MAX + 1),
 * their count is returned. */
size_t term_filter(TermFilter *f, uint8_t c, uint8_t *out)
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
