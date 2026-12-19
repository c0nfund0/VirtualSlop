/* SPDX-License-Identifier: GPL-3.0-or-later */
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
#ifndef VSLOP_CORE_TERM_FILTER_H
#define VSLOP_CORE_TERM_FILTER_H
#include "core/base.h"
#include <stdint.h>
#include <string.h>

#define TF_SEQ_MAX    64          /* longest CSI sequence passed on */

typedef struct {
    int st;                       /* TF_TEXT ... */
    uint8_t seq[TF_SEQ_MAX];      /* the escape sequence so far */
    int n;
    int cont;                     /* UTF-8 continuation bytes still expected */
    uint32_t str;                 /* bytes of a dropped string so far */
} TermFilter;
size_t term_filter(TermFilter *f, uint8_t c, uint8_t *out);

#endif /* VSLOP_CORE_TERM_FILTER_H */
