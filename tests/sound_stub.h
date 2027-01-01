/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sound_stub.h - what tests/test_hcs_audio_win.c (the host's end) and
 * tests/stub_sound_wasapi.c (in the guest's program) share, a named file
 * mapping: what the pretended guest plays and records, and what it saw. */
#ifndef VSLOP_TEST_SOUND_STUB_H
#define VSLOP_TEST_SOUND_STUB_H
#include <windows.h>
#define SND_STUB_MAP L"VslopSoundStub"
struct snd_stub {
    volatile LONG play;             /* 0 nothing, 1 a 440 Hz tone, 2 a stream of silence */
    volatile LONG rec;              /* a program records */
    volatile LONG lose;             /* the output device goes away once */
    volatile LONG loops;            /* outputs opened */
    volatile LONGLONG tone_qpc;     /* when the first frame of the last tone was there */
    volatile LONG mic_frames, mic_loud, mic_resets; /* written to the virtual microphone; not zero; resets */
};
#endif
