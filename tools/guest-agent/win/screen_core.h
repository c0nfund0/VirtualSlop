/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * screen_core.h - the decisions of the guest's screen capture
 * (vslop-screen.c), without a Windows call, so that they are tested on
 * Linux with a clock of the test's own (tests/test_screen_core.sh).
 * Times are milliseconds of any steady clock.
 */
#ifndef VSLOP_SCREEN_CORE_H
#define VSLOP_SCREEN_CORE_H
#include <stddef.h>
#include <stdint.h>

/* ---- when to try a desktop duplication, and when to trust it.
 * GDI captures the whole time; the duplication's own thread opens one,
 * watches it for a moment and only then takes the picture over. */
typedef struct {
    int winlogon;        /* the Winlogon desktop (logon, lock, UAC) */
    int losses;          /* tries lost or failed since one lasted */
    int got;             /* the open one delivered a frame */
    int live;            /* it held: the picture comes from it */
    int how;             /* 1 DuplicateOutput1, 0 DuplicateOutput: the next try's */
    uint64_t next_try, last_try, opened, live_since;
} ScrDup;

void scr_dup_init(ScrDup *s, int winlogon, uint64_t now);
/* ms until the next try, 0 = now */
uint64_t scr_dup_wait(const ScrDup *s, uint64_t now);
/* the displays or the foreground program changed: worth an early try */
void scr_dup_kick(ScrDup *s, uint64_t now);
void scr_dup_opened(ScrDup *s, uint64_t now);
/* it could not be made */
void scr_dup_failed(ScrDup *s, uint64_t now);
/* frame: 1 one came, 0 none. Returns 1 when it has now held long enough
 * (once per opening): the picture may come from it */
int scr_dup_tick(ScrDup *s, int frame, uint64_t now);
void scr_dup_lost(ScrDup *s, uint64_t now);
/* 1: neither way gives a picture, a fresh process may (black_ms: how long
 * GDI has shown only black) */
int scr_give_up(int winlogon, int losses, int ever_live, uint64_t black_ms);

#endif
