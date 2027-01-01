/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fastaudio.h - the portable part of the HCS engine's guest sound
 * (core/fastaudio_proto.h has the wire format): the host's checks on the
 * guest's messages, and the buffer between two sound clocks that both the
 * host (the speaker) and the guest tools (the microphone) use. No host
 * calls, no lock of its own: the caller holds one around FaBuf. Tested by
 * tests/test_fastaudio.sh, fuzzed by tests/fuzz/fuzz_fastaudio.c.
 *
 * Attacker: the guest. A header longer than fa_msg_limit() is refused
 * before its body is read, every length and format is checked, and the
 * buffer has a fixed size: a guest that sends too much loses its oldest
 * sound, nothing grows.
 */
#ifndef VSLOP_CORE_FASTAUDIO_H
#define VSLOP_CORE_FASTAUDIO_H
#include <stddef.h>
#include <stdint.h>
#include "core/fastaudio_proto.h"

/* The most bytes a body of TYPE (guest to host) may have; hello: 1 once
 * FA_HELLO came (before it only an FA_HELLO may have a body at all). */
uint32_t fa_msg_limit(uint32_t type, int hello);
/* 1 = exactly a HELLO in the one format there is */
int fa_hello_parse(const uint8_t *p, uint32_t n, struct fa_hello *out);
/* 1 = exactly a switch, *on 0 or 1 */
int fa_switch_parse(const uint8_t *p, uint32_t n, int *on);
/* The frames in a PCM body of FRAME bytes each (4 speaker, 2 microphone),
 * at most MAX; 0 = refused (empty, too long, a part of a frame). */
uint32_t fa_pcm_frames(uint32_t n, uint32_t frame, uint32_t max);

/* The buffer between a sender and a player whose clocks differ. put()
 * adds 48 kHz frames as they come; take() gives exactly as many as asked:
 * resampled by a ratio a little off 1 (cubic, at most FA_DRIFT_PPM) that
 * keeps the level near the target, or silence. It starts to play once the
 * target is reached; running dry gives silence and a new start. When more
 * sound follows without an fa_buf_end() between, that was an underrun, not
 * the sound's end: the target goes up a little (it comes down slowly). More than
 * FA_MAXQ queued (the player or the connection stood still): the oldest
 * are dropped down to the target, so the delay never grows; so is what a
 * burst after a stall leaves over it for 250 ms. */
#define FA_RING 8192u         /* frames, a power of two */
#define FA_TARGET 1200u       /* 25 ms, seen just before a take(): that period, half a packet, and 10 ms that a
                               * packet can slip past a period's start as the two clocks drift */
#define FA_TARGET_MAX 2400u   /* 50 ms, after underruns */
#define FA_MAXQ 4800u         /* 100 ms */
#define FA_HIGH 1200u         /* this much over the target for FA_HIGH_FOR frames on end: cut back at once */
#define FA_HIGH_FOR 12000u    /* 250 ms */
#define FA_DRIFT_PPM 5000.0

typedef struct {
    int16_t s[FA_RING][2];
    uint32_t w, r;            /* frames written and read, modulo 2^32 */
    double frac;              /* the read position between r and r + 1 */
    uint32_t target;
    int playing;              /* past the start */
    int ending;               /* fa_buf_end(): play what is there, then stop without an underrun */
    double avg, ppm, learnt;  /* the smoothed level; the correction; its part that stays (the clocks' difference) */
    int dry;                  /* ran dry; the next put() tells whether it was an underrun */
    uint32_t high;            /* frames played with the level over target + FA_HIGH */
    uint32_t calm;            /* frames played since the last underrun (or since the target came down) */
    uint64_t underruns, dropped;
} FaBuf;

void fa_buf_init(FaBuf *b);
/* ch 2: stereo; 1: mono (both sides get it). frames <= FA_MAXQ. */
void fa_buf_put(FaBuf *b, const int16_t *in, int ch, uint32_t frames);
/* Always fills out with n stereo frames. 1 = sound, 0 = only silence. */
int fa_buf_take(FaBuf *b, int16_t *out, uint32_t n);
void fa_buf_end(FaBuf *b);
static inline uint32_t fa_buf_level(const FaBuf *b) { return b->w - b->r; }
/* nothing left to play and nothing expected */
static inline int fa_buf_idle(const FaBuf *b) { return !b->playing && b->w == b->r; }

#endif /* VSLOP_CORE_FASTAUDIO_H */
