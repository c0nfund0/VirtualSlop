/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fastaudio_proto.h - a Windows guest's sound and microphone with the HCS
 * engine (docs/HCS_ENGINE.md "Sound and microphone"): the stream between
 * the guest tools' sound process (vslop-screen.exe -sound, tools/
 * guest-agent/win/screen_sound.c) and vslop.exe (src/host/hcs_audio_win.c)
 * over a Hyper-V socket of its own, service port 50128. Not the fast
 * view's connection: a stalled sound stream never holds up a picture or
 * the input, and the reverse. Pure declarations, shared by both sides; the
 * checks on what the guest sends are in core/fastaudio.c.
 *
 * An older vslop has no such service (the guest's connect fails and is
 * tried again every 5 s); older guest tools never connect. Neither changes
 * the fast view.
 *
 * Every message: struct fa_hdr, then `len` bytes. Little-endian, packed.
 * One format, both ways: 48 kHz, 16-bit; the speaker stereo, the
 * microphone mono. Do not change a message, add new types: a side drops
 * the types it does not know.
 *
 * guest -> host
 *   FA_HELLO  struct fa_hello, the first message and only once
 *   FA_PCM    1..FA_PCM_FRAMES stereo frames, as the guest plays them
 *   FA_IDLE   empty: the guest plays nothing now (silence is not sent)
 *   FA_REC    struct fa_switch: a guest program records (1) or none does
 *             (0). Sent only while the host's microphone switch is on
 *   FA_TEXT   a line for the host's log
 * host -> guest
 *   FA_MIC    struct fa_switch: the host's microphone switch; after the
 *             HELLO and on each change
 *   FA_MICPCM 1..FA_MIC_FRAMES mono frames; only after FA_REC 1
 */
#ifndef VSLOP_CORE_FASTAUDIO_PROTO_H
#define VSLOP_CORE_FASTAUDIO_PROTO_H
#include <stdint.h>

#define FA_PORT 50128u
#define FA_MAGIC 0x31415356u /* "VSA1" */
#define FA_RATE 48000u
#define FA_PCM_FRAMES 4800u  /* 100 ms in one message at most */
#define FA_MIC_FRAMES 480u   /* 10 ms */
#define FA_TEXT_MAX 1024u    /* FA_TEXT and the types a side does not know */

enum {
    FA_HELLO = 1,
    FA_PCM = 2,
    FA_IDLE = 3,
    FA_REC = 4,
    FA_TEXT = 5,
    FA_MIC = 16,
    FA_MICPCM = 17,
};
enum { FA_F_MIC = 1 }; /* fa_hello.flags: the guest has a microphone to feed */

#pragma pack(push, 1)
struct fa_hdr {
    uint32_t magic, type, len;
};
struct fa_hello {
    uint32_t rate;           /* FA_RATE */
    uint16_t channels, bits; /* 2, 16 */
    uint32_t flags;          /* FA_F_*; unknown bits are ignored */
    uint32_t reserved;
};
struct fa_switch {
    uint32_t on; /* 0 or 1 */
};
#pragma pack(pop)

#endif
