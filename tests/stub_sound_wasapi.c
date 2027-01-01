/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stub_sound_wasapi.c - stands in for tools/guest-agent/win/sound_wasapi.c
 * in the guest's program under Wine (tests/test_sound_wine.sh): a tone
 * generator for the output, counters for the microphone, told what to do
 * through sound_stub.h's mapping. No sound device is opened.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "sound_wasapi.h"
#include "sound_stub.h"

static struct snd_stub *sh(void)
{
    static struct snd_stub none, *p;
    if (!p) {
        HANDLE m = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, SND_STUB_MAP);
        p = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *p) : NULL;
        if (!p)
            p = &none;
    }
    return p;
}
static double now_s(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart / (double)f.QuadPart;
}

struct snd_loop {
    HANDLE timer, ev, quit, thread;
    double next, phase;
    int was;
};
static DWORD WINAPI ticker(void *arg) /* the device's event, every 10 ms */
{
    struct snd_loop *l = arg;
    while (WaitForSingleObject(l->quit, 10) == WAIT_TIMEOUT)
        if (sh()->play)
            SetEvent(l->ev);
    return 0;
}
struct snd_loop *snd_loop_open(HANDLE ev, long *err)
{
    struct snd_loop *l = calloc(1, sizeof *l);
    *err = 0;
    l->ev = ev;
    l->quit = CreateEventW(NULL, TRUE, FALSE, NULL);
    l->thread = CreateThread(NULL, 0, ticker, l, 0, NULL);
    InterlockedIncrement(&sh()->loops);
    return l;
}
int snd_loop_read(struct snd_loop *l, int16_t *out, int max)
{
    int play = sh()->play;
    double t = now_s();
    if (InterlockedExchange(&sh()->lose, 0))
        return -1;
    if (play != l->was) {
        l->was = play;
        l->next = t;
        l->phase = 0;
    }
    if (!play || t < l->next || max < 480)
        return 0;
    if (t - l->next > 0.1) /* the real one has 100 ms of room */
        l->next = t;
    if (play == 1 && l->phase == 0) {
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        InterlockedExchange64(&sh()->tone_qpc, c.QuadPart);
    }
    for (int i = 0; i < 480; i++, l->phase += 440.0 / 48000)
        out[2 * i] = out[2 * i + 1] = play == 1 ? (int16_t)(10000 * sin(2 * M_PI * l->phase)) : 0;
    l->next += 0.010;
    return 480;
}
int snd_loop_moved(struct snd_loop *l)
{
    (void)l;
    return 0;
}
void snd_loop_close(struct snd_loop *l)
{
    if (!l)
        return;
    SetEvent(l->quit);
    WaitForSingleObject(l->thread, INFINITE);
    CloseHandle(l->thread);
    CloseHandle(l->quit);
    free(l);
}

struct snd_rec {
    int x;
};
struct snd_rec *snd_rec_open(void) { return calloc(1, sizeof(struct snd_rec)); }
int snd_rec_active(struct snd_rec *r)
{
    (void)r;
    return sh()->rec != 0;
}
void snd_rec_close(struct snd_rec *r) { free(r); }
int snd_mic_present(void) { return 1; }
int snd_mic_write(const int16_t *s, int frames, unsigned long *err)
{
    *err = 0;
    if (!frames)
        InterlockedIncrement(&sh()->mic_resets);
    InterlockedExchangeAdd(&sh()->mic_frames, frames);
    for (int i = 0; i < frames; i++)
        if (s[i] > 1000) {
            InterlockedIncrement(&sh()->mic_loud);
            break;
        }
    return 1;
}
int snd_mic_level(void) { return 0; }
void snd_mic_close(void) {}
