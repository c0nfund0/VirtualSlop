/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_hda.h - sound (-audio): an Intel High Definition Audio controller
 * with one codec that has a DAC and a line-out jack, the way QEMU's
 * intel-hda + hda-output look to a guest, so Linux's snd-hda-intel (with
 * the generic codec parser) and Windows' inbox HD Audio drivers bind
 * without extra drivers. Written from Intel's "High Definition Audio
 * Specification" rev. 1.0a; no code from other emulators.
 *
 * What the guest sees:
 *   PCI 00:1B.0 (the slot Intel's chipsets use), 8086:2668 (ICH6 HD Audio,
 *   as QEMU's intel-hda on its i440FX machine), class 0403h, BAR0 16 KB of
 *   memory, MSI capability at 60h, INTx pin A.
 *   Controller: GCAP 1 input + 1 output stream, 64-bit addresses; GCTL
 *   (CRST, UNSOL ignored), WAKEEN/STATESTS (codec 0 present after reset),
 *   GSTS, INTCTL/INTSTS, WALCLK (24 MHz, from the host clock), SSYNC,
 *   CORB/RIRB with 256 entries each (RINTCNT, CMEI on a CORB address that
 *   is not RAM), the immediate command interface (ICOI/ICII/ICIS), the DMA
 *   position buffer, and per stream SDCTL/SDSTS/LPIB/CBL/LVI/FIFOW/FIFOS/
 *   FMT/BDPL/BDPU, plus the LPIB and WALCLK aliases at 2000h+.
 *   Stream 0 (input): runs and writes silence into the guest's buffers.
 *   Stream 1 (output): read from the guest's buffer descriptor list at the
 *   rate its format says, timed by the host clock (LPIB advances with it;
 *   the guest's buffers are read in whole frames). Any PCM format the
 *   guest writes in SDFMT is decoded (8 bit unsigned, 16, 20/24/32 bit in
 *   32-bit containers, 1-16 channels, 5.5-192 kHz); the codec advertises
 *   16-bit at 44.1 and 48 kHz.
 *   Codec 0: 00 root, 01 audio function group, 02 DAC (stereo, output
 *   amplifier with mute and 75 steps of 1 dB, format/amp override), 03 pin
 *   (line out jack, green, rear; output only, no presence detection,
 *   connection list = the DAC). Verbs: get parameter, connection
 *   select/list, power state, converter stream/channel and format, amp
 *   gain/mute, pin control, unsolicited enable, pin sense, EAPD, config
 *   default (read and write), subsystem ID, converter channel count,
 *   processing state/coefficients (read as 0), function reset. Any other
 *   verb answers 0.
 *   Not implemented: unsolicited responses (no jack sensing), wake events,
 *   stream striping and traffic priority, a capture source (the input
 *   stream exists for drivers that expect one), digital (SPDIF/HDMI)
 *   outputs, more codecs, CORB/RIRB sizes other than 256, RIRB overrun
 *   detection (the device cannot know where the guest has read to).
 *
 * The sound path: the output stream's frames, after the DAC's gain and
 * mute (and silent while the pin's output is off or the DAC is not on the
 * stream's tag), are resampled (linear) to 48 kHz stereo 16-bit and put in
 * a ring of HDA_RING frames. The host sink (host_audio_start(), in the
 * platform layer) takes them from another thread with hda_audio_take().
 * The device never waits for the host: a full ring drops the newest
 * frames (counted), an empty one is the sink's to fill with silence.
 *
 * Bounded work (SECURITY.md "Sound"): per poll and per stream at most
 * HDA_POLL_BYTES of guest buffer and 2 * 256 + 2 descriptor steps; time a
 * stream could not run (vslop paused, more than 100 ms) is skipped, not
 * caught up. A CORBWP write runs at most the 256 commands the ring holds.
 * Descriptor lists and buffers are read through guest_mem.h, a copy at a
 * time; an entry outside RAM (or wrapping) sets DESE and stops the
 * stream until the guest starts it again; zero-length entries are skipped,
 * and a whole list of them is a descriptor error too.
 *
 * Snapshots: section HDA0 (snap_save_hda()): controller, streams (with
 * their place in the descriptor list) and codec; the ring is not saved
 * (at most HDA_RING frames of sound are lost across a load).
 */
#ifndef VSLOP_DEV_DEV_HDA_H
#define VSLOP_DEV_DEV_HDA_H
#include "core/base.h"
#include "core/snap_fmt.h"

#define HDA_SLOT        0x1B
#define HDA_RATE        48000u      /* what the host sink plays: 48 kHz, stereo, 16-bit */
#define HDA_RING        16384u      /* frames between the device and the sink (341 ms; a power of two) */
#define HDA_POLL_BYTES  (256u << 10)

extern int g_audio;                 /* -audio: the controller exists */
extern const char *g_audio_sink;    /* "host", "none" or "wav:FILE" */
int hda_option(int argc, char **argv, int *i);   /* -audio [SINK] (options.c's hook) */
#define HDA_USAGE \
    "  -audio [S]  sound card: Intel HD Audio (PCI 00:1B.0, Linux snd-hda-intel and\n" \
    "            Windows' own driver). S: host (default: the host's speakers), none (the\n" \
    "            card works, the sound is dropped) or wav:FILE (the sound written to\n" \
    "            FILE, 48 kHz 16-bit stereo; silent stretches between streams left out)\n"

void hda_register(void);
void hda_poll(void);                /* from machine_poll(), under LOCK() */
void hda_stat(char *out, size_t n); /* the control port's stat line */

/* ---- the host sink's side (any one thread, no lock) */
uint32_t hda_audio_take(int16_t *out, uint32_t frames);   /* interleaved L/R; frames taken */
int hda_audio_playing(void);        /* the output stream runs */
uint32_t hda_audio_queued(void);    /* frames waiting in the ring */

/* ---- the host contract for the sink: src/host/host_audio.c, called by the
 * platform files only (never by the machine). host_audio_start() opens the
 * sink g_audio_sink names and starts its thread: 1 = ok, else err says why
 * (vslop then runs on without sound). host_audio_stop() ends the thread
 * and finishes a WAV file; also registered with atexit(). */
int host_audio_start(const char *sink, char *err, size_t errn);
void host_audio_stop(void);
/* Not NULL: this sink needs the process sandbox's lite mode (the
 * platform sets g_sandbox_lite to it before the sandbox is prepared). */
const char *host_audio_lite(const char *sink);
/* Set by the screen recorder (src/host/host_record.c): called on the sink's
 * thread with every frame it takes from the card (never while the
 * recorder's own ring is full: it drops what does not fit). */
extern void (*volatile host_audio_tap)(const int16_t *s, uint32_t frames);
/* what the sink tells hda_stat(): its name (set once, before the thread
 * starts) and how often it had to play silence because the ring ran dry */
extern char hda_sink_desc[96];
extern volatile atom_t hda_sink_underruns;

void snap_save_hda(SnapBuf *out);
int snap_load_hda(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_HDA_H */
