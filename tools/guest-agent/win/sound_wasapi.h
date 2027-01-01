/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sound_wasapi.h - what screen_sound.c needs of Windows' sound
 * (sound_wasapi.c): what the guest's default output plays (WASAPI
 * loopback), and the virtual microphone - whether a program records from
 * it, and samples into it. Each function pair is used by one thread, in a
 * COM apartment. tests/stub_sound_wasapi.c stands in for it under Wine:
 * no test touches a sound device.
 */
#ifndef VSLOP_SOUND_WASAPI_H
#define VSLOP_SOUND_WASAPI_H
#include <stdint.h>
#include <stddef.h>
#include <windows.h>

/* ---- the speaker, 48 kHz stereo 16-bit */
struct snd_loop;
/* ev (auto-reset) is set when there is something to read. NULL: *err, an HRESULT */
struct snd_loop *snd_loop_open(HANDLE ev, long *err);
/* One packet: its frames (at most max; the rest with the next call), 0 none, -1 the device is gone */
int snd_loop_read(struct snd_loop *l, int16_t *out, int max);
int snd_loop_moved(struct snd_loop *l);   /* 1: another device is the default now */
void snd_loop_close(struct snd_loop *l);

/* ---- the microphone's reader side: does a program record? */
struct snd_rec;
struct snd_rec *snd_rec_open(void);       /* NULL: no virtual microphone */
int snd_rec_active(struct snd_rec *r);    /* 1 yes, 0 no, -1 the device is gone */
void snd_rec_close(struct snd_rec *r);

/* ---- ... and its feeding side, 48 kHz mono 16-bit. Needs SeTcbPrivilege
 * (the service starts the process as SYSTEM). */
int snd_mic_present(void);
/* frames 1..480; 0 = the samples queued before are thrown away. 1 ok, 0 failed (*err) */
int snd_mic_write(const int16_t *s, int frames, unsigned long *err);
int snd_mic_level(void);                  /* frames queued in the driver, -1 unknown */
void snd_mic_close(void);

#endif
