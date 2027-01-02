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
    int again;           /* times the open one was made anew at once */
    uint64_t next_try, last_try, opened, live_since;
    uint64_t begun;      /* when the last making of one began */
    uint64_t made_ms;    /* how long making the last opened one took */
} ScrDup;

void scr_dup_init(ScrDup *s, int winlogon, uint64_t now);
/* ms until the next try, 0 = now */
uint64_t scr_dup_wait(const ScrDup *s, uint64_t now);
/* the displays or the foreground program changed: worth an early try */
void scr_dup_kick(ScrDup *s, uint64_t now);
/* one is about to be made: scr_dup_opened(), scr_dup_reopened() or a failure follows */
void scr_dup_making(ScrDup *s, uint64_t now);
void scr_dup_opened(ScrDup *s, uint64_t now);
/* it could not be made */
void scr_dup_failed(ScrDup *s, uint64_t now);
/* frame: 1 one came, 0 none. Returns 1 when it has now held long enough
 * (once per opening): the picture may come from it */
int scr_dup_tick(ScrDup *s, int frame, uint64_t now);
void scr_dup_lost(ScrDup *s, uint64_t now);
/* lost before it held: ms to wait before making it anew with the same
 * device, -1 = enough of that, scr_dup_lost() */
int scr_dup_again(const ScrDup *s);
void scr_dup_reopened(ScrDup *s, uint64_t now);
/* 1: neither way gives a picture, a fresh process may (black_ms: how long
 * GDI has shown only black) */
int scr_give_up(int winlogon, int losses, int ever_live, uint64_t black_ms);

/* ---- the areas changed since the last picture that was sent */
#define SCR_RECTS 64
typedef struct { int32_t l, t, r, b; } ScrRect;
typedef struct {
    int n;               /* 0 with whole 0: nothing */
    int whole;
    ScrRect r[SCR_RECTS];
} ScrDirty;
void scr_dirty_add(ScrDirty *d, ScrRect r);   /* too many: the whole picture */

/* ---- the staging textures between the GPU's copy and the packing.
 * One picture is packed while the next is copied; at most one waits. While
 * the packing is held up (the socket), a waiting picture older than
 * SCR_STALE_US is replaced by a newer one, so none is sent late. The
 * changed areas of a replaced picture stay in ScrDirty. */
#define SCR_SLOTS 3
#define SCR_STALE_US 16000u
typedef struct {
    int wait, ready;     /* the slot copied into or copied (-1 none); readable */
    int pack;            /* the slot being packed (-1 none) */
    uint64_t wait_us;    /* when wait was filled */
} ScrRing;
enum {
    SCR_ACQUIRE,         /* wait for the next frame */
    SCR_POLL,            /* a newer frame, if there is one */
    SCR_MAP,             /* see whether the copy is done */
    SCR_GIVE,            /* hand the waiting picture to the packing */
    SCR_IDLE             /* wait for the packing */
};
void scr_ring_init(ScrRing *r);
int scr_ring_next(const ScrRing *r, uint64_t now_us, int wanted);
/* the slot for a new copy; *drop: the slot it replaces (-1 none) */
int scr_ring_copy(ScrRing *r, uint64_t now_us, int *drop);
void scr_ring_kept(ScrRing *r, uint64_t now_us);   /* SCR_POLL found nothing newer */
void scr_ring_given(ScrRing *r);

/* ---- the longest time without a new picture, for the log */
typedef struct { uint64_t last, longest; } ScrGap;
void scr_gap_sent(ScrGap *g, uint64_t now);
/* the longest since the last call, the one still open included */
uint64_t scr_gap_take(ScrGap *g, uint64_t now);

/* ---- packing: n pixels of 4 bytes at src into dst as B,G,R (bpp 3) or
 * B,G,R,x (bpp 4); rgba: src is R,G,B,x. Returns the bytes written. The
 * source may be a staging texture, which can be write-combined memory
 * (uncached for ordinary reads): with SSE4.1 it is read with streaming
 * loads, 64 bytes at a time. */
size_t scr_pack_row(uint8_t *dst, const uint8_t *src, size_t n, int bpp, int rgba);
size_t scr_pack_row_plain(uint8_t *dst, const uint8_t *src, size_t n, int bpp, int rgba);
int scr_pack_simd(void); /* 1: this CPU has SSE4.1 */

/* ---- mouse movement that waits. A gaming mouse makes 1000 events a second
 * and more; replayed one by one into a busy guest they queue up, and every
 * key and click waits behind them. Movement alone is added up instead. */
typedef struct { int32_t x, y; uint32_t buttons; int32_t wheel; } ScrMouse;   /* as struct fv_mouse */
#define SCR_MOUSE_MAX 32767
/* b (rel: a relative move) right after a, of the same kind: 1 = a holds both
 * now. held: the buttons the guest has; an event that changes one, or
 * turns the wheel, is never merged, so clicks stay where they were made. */
int scr_mouse_merge(ScrMouse *a, const ScrMouse *b, int rel, uint32_t held);
/* How late the host's messages are, in us: now and sent are clocks with an
 * unknown offset, so the quickest message seen counts as 0 (*best, INT64_MAX
 * at first; it may rise 100 us a message, for clocks that drift). */
int64_t scr_lateness(int64_t *best, int64_t now_us, int64_t sent_us);

#endif
