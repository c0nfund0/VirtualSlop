/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * screen_dup.h - the desktop duplication's own thread (screen_dup.c), and
 * what it uses from vslop-screen.c.
 *
 * Making a duplication takes 0.3 to 2 s, and one can be lost the moment it
 * is made, again and again. So a thread of its own makes them and watches
 * each for a moment (screen_core.h ScrDup) while the capture thread goes
 * on with GDI. dup_live() then says that the picture may come from it.
 */
#ifndef VSLOP_SCREEN_DUP_H
#define VSLOP_SCREEN_DUP_H
#include "screen_dxgi.h"
#include "screen_core.h"

struct dup_frame {
    const unsigned char *px; /* readable until dup_done() */
    size_t pitch;
    int rgba;                /* R,G,B,x instead of B,G,R,x */
    struct dxs_info out;     /* the output it shows */
    RECT rects[SCR_RECTS];
    int nr;                  /* 0: the whole picture */
    uint64_t present_t;
    uint32_t acc;
    uint64_t copy_us;        /* its copy into readable memory took so long */
};

/* All but the counters are the capture thread's calls. dup_stop() does not
 * wait for a thread that Windows holds in a call: it ends by itself, and
 * the next one waits for it (one process may duplicate an output once). */
void dup_start(int winlogon);
void dup_stop(void);
/* 0: not usable now; else a number, another one for each duplication */
unsigned dup_live(void);
/* the next frame, waiting ms at most: 1 = *f is filled, call dup_done() soon
 * (the pixels are the GPU's memory) */
int dup_take(struct dup_frame *f, unsigned ms);
void dup_done(void);
int dup_losses(void);   /* tries lost since one lasted */
int dup_ever_live(void);
unsigned dup_dropped(void); /* pictures replaced by newer ones before they were sent, since the last call */
void dup_kick(void);    /* any thread: the displays changed */

void scr_nap(HANDLE *timer, unsigned us); /* timer: the calling thread's, NULL at first */

/* ---- in vslop-screen.c */
void logf_(const char *fmt, ...);
uint64_t qpc(void);
int send_msg(uint32_t type, const void *a, size_t an, const void *b, size_t bn);
int sync_desktop(void);
void boost_thread(const char *who);
HDESK desk_take(void);  /* this thread's desktop handle, to close after its end */
void loss_context(char *out, size_t n); /* what was on the screen, for the log */

#endif
