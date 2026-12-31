/* SPDX-License-Identifier: GPL-3.0-or-later */
/* screen_core.c - see screen_core.h */
#include "screen_core.h"
#include <string.h>

#define HOLD_FIRST_MS 300u   /* nothing was lost lately */
#define HOLD_MS 1000u        /* duplications have been lost up to 0.5 s after they were made */
#define SETTLED_MS 5000u     /* live this long: a later loss starts a new count */
#define KICK_MS 500u         /* let a display change finish first */
#define KICK_GAP_MS 2000u    /* and never more often than this */

void scr_dup_init(ScrDup *s, int winlogon, uint64_t now)
{
    memset(s, 0, sizeof *s);
    s->winlogon = winlogon;
    s->how = 1;
    s->next_try = now;
}

uint64_t scr_dup_wait(const ScrDup *s, uint64_t now)
{
    return s->next_try > now ? s->next_try - now : 0;
}

void scr_dup_kick(ScrDup *s, uint64_t now)
{
    uint64_t t = now + KICK_MS;
    if (t < s->last_try + KICK_GAP_MS) t = s->last_try + KICK_GAP_MS;
    if (t < s->next_try) s->next_try = t;
}

void scr_dup_opened(ScrDup *s, uint64_t now)
{
    s->opened = s->last_try = now;
    s->got = s->live = 0;
}

static void pause_after(ScrDup *s, uint64_t now)
{
    static const uint16_t user[] = { 300, 1000, 2000, 3000, 5000 }, logon[] = { 300, 600, 5000 };
    int n = s->winlogon ? 3 : 5, i = s->losses < 1 ? 0 : s->losses - 1;
    s->next_try = now + (s->winlogon ? logon : user)[i < n ? i : n - 1];
}

void scr_dup_failed(ScrDup *s, uint64_t now)
{
    s->got = s->live = 0;
    s->losses++;
    s->how ^= 1;
    s->last_try = now;
    pause_after(s, now);
    if (s->next_try < now + 2000) s->next_try = now + 2000;
}

int scr_dup_tick(ScrDup *s, int frame, uint64_t now)
{
    if (frame) s->got = 1;
    if (s->live || !s->got || now - s->opened < (s->losses ? HOLD_MS : HOLD_FIRST_MS)) return 0;
    s->live = 1;
    s->live_since = now;
    return 1;
}

void scr_dup_lost(ScrDup *s, uint64_t now)
{
    if (s->live && now - s->live_since >= SETTLED_MS)
        s->losses = 1;
    else {
        s->losses++;
        s->how ^= 1;   /* this way did not last: the other one next */
    }
    s->got = s->live = 0;
    s->last_try = now;
    pause_after(s, now);
}

int scr_give_up(int winlogon, int losses, int ever_live, uint64_t black_ms)
{
    return !ever_live && black_ms > 3000 && losses >= (winlogon ? 3 : 10);
}
