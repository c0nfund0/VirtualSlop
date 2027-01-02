/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * screen_dup.c - see screen_dup.h.
 *
 * Who owns what: a struct dupt belongs to its thread, except quit, live,
 * losses, ever_live and box (atomic) and `frame`, which belongs to the
 * duplication's thread except while box is BOX_READING: then the capture
 * thread reads it, and nothing is unmapped or closed. g_dt and g_old are
 * the capture thread's (one at a time; the next starts after the last has
 * ended).
 */
#include "screen_dup.h"
#include "screen_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { BOX_IDLE, BOX_WANTED, BOX_FULL, BOX_READING };

struct dupt {
    HANDLE thread, before; /* before: the thread that must end first */
    HANDLE ev_frame, ev_free, ev_quit;
    HDESK desk;            /* set as the thread ends */
    volatile LONG quit, live, losses, ever_live, box;
    struct dup_frame frame;
    ScrDup pol;
    int winlogon;
    HANDLE timer;
    /* the pointer as last reported; sent once the duplication is live */
    struct fv_pointer ptr;
    struct fv_shape shape;
    unsigned char *shape_px;
    size_t shape_n;
    int ptr_new, shape_new;
    struct dupt *next;
};
static struct dupt *g_dt, *g_old;
static volatile LONG g_gen, g_kicks, g_dropped;

static void keep_pointer(struct dupt *t, const struct dxs_frame *f)
{
    if (f->pointer) {
        t->ptr = f->ptr;
        t->ptr_new = 1;
    }
    if (f->shape_n) {
        unsigned char *p = realloc(t->shape_px, f->shape_n);
        if (p) {
            memcpy(p, f->shape_px, f->shape_n);
            t->shape_px = p;
            t->shape_n = f->shape_n;
            t->shape = f->shape;
            t->shape_new = 1;
        }
    }
    if (!t->live)
        return;
    if (t->ptr_new)
        send_msg(FV_POINTER, &t->ptr, sizeof t->ptr, NULL, 0);
    if (t->shape_new)
        send_msg(FV_SHAPE, &t->shape, sizeof t->shape, t->shape_px, t->shape_n);
    t->ptr_new = t->shape_new = 0;
}

/* the capture thread reads the pixels only for a moment (never while it
 * waits for the socket) */
static void wait_box(struct dupt *t)
{
    InterlockedCompareExchange(&t->box, BOX_IDLE, BOX_FULL); /* taken back */
    while (t->box == BOX_READING)
        WaitForSingleObject(t->ev_free, 100);
}

static int primary_moved(const struct dxs_info *info)
{
    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    POINT z = {0, 0};
    return GetMonitorInfoW(MonitorFromPoint(z, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO *)&mi) &&
           wcscmp(mi.szDevice, info->name) != 0;
}

/* 0.5 ms (Windows 10 1803; else a tick of the system timer) */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif
void scr_nap(HANDLE *timer, unsigned us)
{
    if (!*timer)
        *timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)us * 10;
    if (*timer && SetWaitableTimer(*timer, &due, 0, NULL, NULL, FALSE))
        WaitForSingleObject(*timer, 20);
    else
        Sleep(us < 1000 ? 1 : us / 1000);
}

static uint64_t now_us(void)
{
    static uint64_t freq; /* the same from every thread */
    if (!freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = (uint64_t)f.QuadPart;
    }
    uint64_t t = qpc();
    return t / freq * 1000000u + t % freq * 1000000u / freq;
}

/* a duplication while it gives the picture: what waits to be sent */
struct flow {
    ScrRing ring;
    ScrDirty dirty;       /* since the last picture given */
    uint32_t acc;         /* presents in them */
    uint64_t present_t, copy_us;
    const unsigned char *px; /* of the waiting picture, once it is ready */
    size_t pitch;
    int rgba;
};

/* the acquired frame into a staging texture; 0 = the copy failed */
static int flow_copy(struct flow *w, struct dxs *d, const struct dxs_frame *f)
{
    if (!f->nr)
        w->dirty.whole = 1;
    for (int i = 0; i < f->nr; i++) {
        ScrRect r = {f->rects[i].left, f->rects[i].top, f->rects[i].right, f->rects[i].bottom};
        scr_dirty_add(&w->dirty, r);
    }
    w->acc += f->acc;
    w->present_t = f->present_t;
    int drop, was_ready = w->ring.ready, k = scr_ring_copy(&w->ring, now_us(), &drop);
    if (drop >= 0) {
        InterlockedIncrement(&g_dropped);
        if (was_ready)
            dxs_unmap(d, drop);
    }
    return dxs_copy(d, k);
}

/* the waiting picture into the box */
static void flow_give(struct flow *w, struct dupt *t, const struct dxs_info *info)
{
    struct dup_frame *o = &t->frame;
    o->px = w->px;
    o->pitch = w->pitch;
    o->rgba = w->rgba;
    o->out = *info;
    o->present_t = w->present_t;
    o->acc = w->acc;
    o->copy_us = w->copy_us;
    o->nr = w->dirty.whole ? 0 : w->dirty.n;
    for (int i = 0; i < o->nr; i++) {
        const ScrRect *r = &w->dirty.r[i];
        SetRect(&o->rects[i], r->l, r->t, r->r, r->b);
    }
    if (InterlockedCompareExchange(&t->box, BOX_FULL, BOX_WANTED) != BOX_WANTED)
        return; /* the capture thread is ending */
    scr_ring_given(&w->ring);
    memset(&w->dirty, 0, sizeof w->dirty);
    w->acc = 0;
    SetEvent(t->ev_frame);
}

/* Lost before it gave the picture. Windows can end one duplication after
 * another while a game has the screen; the sooner the next is there, the
 * shorter GDI, which is slower, has to do. 1: a new one is open */
static int dup_again(struct dupt *t, struct dxs *d, struct dxs_info *info, long *err, int frames)
{
    int ms = scr_dup_again(&t->pol);
    if (ms < 0 || (HRESULT)*err != DXGI_ERROR_ACCESS_LOST)
        return 0;
    ULONGLONG lived = GetTickCount64() - t->pol.opened;
    if (WaitForSingleObject(t->ev_quit, (DWORD)ms) == WAIT_OBJECT_0 || primary_moved(info))
        return 0;
    uint64_t a = now_us();
    scr_dup_making(&t->pol, GetTickCount64());
    int ok = dxs_again(d, t->pol.how ^ 1, info, err);
    logf_("duplication lost after %llu ms, %d frames; made again at once: %s in %llu ms (0x%08lX)\n", lived, frames,
          info->how ? "DuplicateOutput1" : "DuplicateOutput", (unsigned long long)(now_us() - a) / 1000,
          (unsigned long)*err);
    if (ok) {
        t->pol.how = info->how;
        scr_dup_reopened(&t->pol, GetTickCount64());
    }
    return ok;
}

/* one duplication, from the opening to its loss */
static void run_one(struct dupt *t)
{
    struct dxs_info info;
    struct dxs_frame f;
    struct flow w;
    long err = 0;
    ULONGLONG next_check = 0;
    scr_dup_making(&t->pol, GetTickCount64());
    struct dxs *d = dxs_open(t->pol.how, &info, &err);
    ULONGLONG now = GetTickCount64();
    if (!d) {
        scr_dup_failed(&t->pol, now);
        t->losses = t->pol.losses;
        logf_("desktop duplication: 0x%08lX; again in %llu ms\n", (unsigned long)err, scr_dup_wait(&t->pol, now));
        return;
    }
    scr_dup_opened(&t->pol, now);
    memset(&w, 0, sizeof w);
    scr_ring_init(&w.ring);
    w.dirty.whole = 1; /* the first picture */
    int frames = 0;
    const char *why = "lost";
    while (!t->quit) {
        uint64_t step = now_us();
        if (w.ring.pack >= 0 && t->box != BOX_FULL && t->box != BOX_READING) { /* packed */
            dxs_unmap(d, w.ring.pack);
            w.ring.pack = -1;
        }
        int act = scr_ring_next(&w.ring, now_us(), t->box == BOX_WANTED);
        if (act == SCR_ACQUIRE || act == SCR_POLL) {
            int r = dxs_acquire(d, act == SCR_POLL ? 0 : 50, &f, &err);
            if (r < 0) {
                if (!dup_again(t, d, &info, &err, frames))
                    break;
                frames = 0;
                continue;
            }
            if (r) {
                frames++;
                keep_pointer(t, &f);
            }
            now = GetTickCount64();
            if (scr_dup_tick(&t->pol, r, now)) {
                logf_("duplication: held for %llu ms with %d frames (%s, made in %llu ms): the picture comes from it "
                      "now\n", now - t->pol.opened, frames, info.how ? "DuplicateOutput1" : "DuplicateOutput",
                      (unsigned long long)t->pol.made_ms);
                t->ever_live = 1;
                LONG g = InterlockedIncrement(&g_gen);
                InterlockedExchange(&t->live, g ? g : InterlockedIncrement(&g_gen));
                if (r)
                    keep_pointer(t, &f);
            }
            if (r && f.image && t->live) {
                if (!flow_copy(&w, d, &f)) {
                    why = "a frame could not be copied";
                    break;
                }
            } else if (act == SCR_POLL) {
                scr_ring_kept(&w.ring, now_us());
            }
        } else if (act == SCR_MAP) {
            int r = dxs_map(d, w.ring.wait, 0, &w.px, &w.pitch, &w.rgba);
            if (r < 0) {
                why = "a frame could not be read";
                break;
            }
            if (r) {
                w.ring.ready = 1;
                w.copy_us = now_us() - w.ring.wait_us;
            } else {
                scr_nap(&t->timer, 500);
            }
        } else if (act == SCR_GIVE) {
            flow_give(&w, t, &info);
        } else {
            WaitForSingleObject(t->ev_free, 4);
        }
        static const char *const acts[] = {"waiting for a frame", "asking for a newer frame", "asking for the copy",
                                           "handing a picture over", "waiting for the packing"};
        uint64_t took = now_us() - step;
        if (took > 150000) /* 50 ms is the longest wait in it: a freeze has its place in the log */
            logf_("duplication: stood still for %llu ms while %s%s\n", took / 1000, acts[act],
                  act <= SCR_POLL ? " or starting its copy" : "");
        now = GetTickCount64();
        if (now >= next_check) { /* the primary display changed: the new one */
            next_check = now + 250;
            if (primary_moved(&info)) {
                why = "the primary display is another one";
                break;
            }
        }
    }
    InterlockedExchange(&t->live, 0);
    wait_box(t);
    if (w.ring.pack >= 0)
        dxs_unmap(d, w.ring.pack);
    if (w.ring.ready)
        dxs_unmap(d, w.ring.wait);
    dxs_close(d);
    if (t->quit)
        return;
    ULONGLONG opened = t->pol.opened;
    now = GetTickCount64();
    scr_dup_lost(&t->pol, now);
    t->losses = t->pol.losses;
    char ctx[200];
    loss_context(ctx, sizeof ctx);
    logf_("duplication ended (%s, 0x%08lX) %llu ms after it was made (%s, in %llu ms), %d frames, %d in a row; again in "
          "%llu ms; %s\n", why, (unsigned long)err, now - opened, info.how ? "DuplicateOutput1" : "DuplicateOutput",
          (unsigned long long)t->pol.made_ms, frames, t->pol.losses, scr_dup_wait(&t->pol, now), ctx);
}

static DWORD WINAPI dup_thread(void *arg)
{
    struct dupt *t = arg;
    if (t->before) { /* one duplication per output and process */
        WaitForSingleObject(t->before, 5000);
        CloseHandle(t->before);
    }
    sync_desktop(); /* first: only a thread on the input desktop may duplicate it */
    boost_thread("duplication");
    scr_dup_init(&t->pol, t->winlogon, GetTickCount64());
    LONG kicks = g_kicks;
    HWND fg = GetForegroundWindow();
    while (!t->quit) {
        ULONGLONG now = GetTickCount64(), w = scr_dup_wait(&t->pol, now);
        if (!w) {
            run_one(t);
            continue;
        }
        if (kicks != g_kicks || fg != GetForegroundWindow()) {
            kicks = g_kicks;
            fg = GetForegroundWindow();
            scr_dup_kick(&t->pol, now);
        }
        WaitForSingleObject(t->ev_quit, w < 100 ? (DWORD)w : 100);
    }
    if (t->timer)
        CloseHandle(t->timer);
    t->desk = desk_take();
    return 0;
}

static void reap(void)
{
    for (struct dupt **p = &g_old; *p;) {
        struct dupt *t = *p;
        if (WaitForSingleObject(t->thread, 0) != WAIT_OBJECT_0) {
            p = &t->next;
            continue;
        }
        *p = t->next;
        CloseHandle(t->thread);
        CloseHandle(t->ev_frame);
        CloseHandle(t->ev_free);
        CloseHandle(t->ev_quit);
        if (t->desk)
            CloseDesktop(t->desk);
        free(t->shape_px);
        free(t);
    }
}

void dup_start(int winlogon)
{
    reap();
    struct dupt *t = calloc(1, sizeof *t);
    if (!t)
        return;
    t->winlogon = winlogon;
    t->ev_frame = CreateEventW(NULL, FALSE, FALSE, NULL);
    t->ev_free = CreateEventW(NULL, FALSE, FALSE, NULL);
    t->ev_quit = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_old)
        DuplicateHandle(GetCurrentProcess(), g_old->thread, GetCurrentProcess(), &t->before, 0, FALSE,
                        DUPLICATE_SAME_ACCESS);
    if (t->ev_frame && t->ev_free && t->ev_quit)
        t->thread = CreateThread(NULL, 0, dup_thread, t, 0, NULL);
    if (!t->thread) {
        logf_("no thread for the duplication (%lu): GDI capture only\n", (unsigned long)GetLastError());
        if (t->ev_frame)
            CloseHandle(t->ev_frame);
        if (t->ev_free)
            CloseHandle(t->ev_free);
        if (t->ev_quit)
            CloseHandle(t->ev_quit);
        if (t->before)
            CloseHandle(t->before);
        free(t);
        return;
    }
    g_dt = t;
}

void dup_stop(void)
{
    struct dupt *t = g_dt;
    if (!t)
        return;
    g_dt = NULL;
    InterlockedExchange(&t->quit, 1);
    InterlockedExchange(&t->box, BOX_IDLE);
    SetEvent(t->ev_quit);
    SetEvent(t->ev_free);
    WaitForSingleObject(t->thread, 150);
    t->next = g_old;
    g_old = t;
    reap();
}

unsigned dup_live(void)
{
    return g_dt ? (unsigned)g_dt->live : 0;
}

int dup_losses(void)
{
    return g_dt ? (int)g_dt->losses : 0;
}

int dup_ever_live(void)
{
    return g_dt && g_dt->ever_live;
}

unsigned dup_dropped(void)
{
    return (unsigned)InterlockedExchange(&g_dropped, 0);
}

void dup_kick(void)
{
    InterlockedIncrement(&g_kicks);
}

int dup_take(struct dup_frame *f, unsigned ms)
{
    struct dupt *t = g_dt;
    if (!t)
        return 0;
    if (InterlockedCompareExchange(&t->box, BOX_WANTED, BOX_IDLE) == BOX_IDLE)
        SetEvent(t->ev_free);
    WaitForSingleObject(t->ev_frame, ms);
    if (InterlockedCompareExchange(&t->box, BOX_READING, BOX_FULL) != BOX_FULL)
        return 0; /* still wanted: the next call takes it */
    *f = t->frame;
    return 1;
}

void dup_done(void)
{
    struct dupt *t = g_dt;
    if (!t)
        return;
    InterlockedExchange(&t->box, BOX_IDLE);
    SetEvent(t->ev_free);
}
