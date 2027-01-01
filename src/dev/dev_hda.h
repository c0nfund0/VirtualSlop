/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_hda.h - sound (-audio): an Intel High Definition Audio controller
 * with one codec that has a DAC and a line-out jack, and an ADC and a
 * microphone jack, laid out as QEMU's intel-hda + hda-duplex look to a
 * guest (one converter per pin, each pin on its own association), so
 * Linux's snd-hda-intel (with the generic codec parser) and Windows'
 * inbox HD Audio drivers bind without extra drivers and show a line out
 * and a microphone. Written from Intel's "High Definition Audio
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
 *   Stream 0 (input): written into the guest's buffers at the rate its
 *   format says, timed by the host clock like the output: the ADC's frames
 *   (the microphone, below) in any PCM format SDFMT names (8 bit unsigned,
 *   16, 32-bit containers; one channel gets left and right mixed), or
 *   silence.
 *   Stream 1 (output): read from the guest's buffer descriptor list at the
 *   rate its format says, timed by the host clock (LPIB advances with it;
 *   the guest's buffers are read in whole frames). Any PCM format the
 *   guest writes in SDFMT is decoded (8 bit unsigned, 16, 20/24/32 bit in
 *   32-bit containers, 1-16 channels, 5.5-192 kHz); the codec advertises
 *   16-bit at 44.1 and 48 kHz.
 *   Codec 0 (vendor 1AF4:0021): 00 root, 01 audio function group, 02 DAC
 *   (stereo, output amplifier with mute and 75 steps of 1 dB, format/amp
 *   override), 03 pin (line out jack, green, rear; output only, no
 *   presence detection, connection list = the DAC), 04 ADC (stereo, input
 *   amplifier like the DAC's, connection list = 05), 05 pin (microphone
 *   jack, pink, rear; input only, no presence detection, no VRef). Verbs:
 *   get parameter, connection
 *   select/list, power state, converter stream/channel and format, amp
 *   gain/mute, pin control, unsolicited enable, pin sense, EAPD, config
 *   default (read and write), subsystem ID, converter channel count,
 *   processing state/coefficients (read as 0), function reset. Any other
 *   verb answers 0.
 *   Not implemented: unsolicited responses (no jack sensing), wake events,
 *   stream striping and traffic priority, digital (SPDIF/HDMI)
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
 * Who runs the streams (2026-12-29): both streams move by the host clock
 * whenever sd_advance() runs - CPU 0's machine_poll(), a guest read of
 * LPIB, and the sound clock thread (hda_service(), started by
 * host_audio_start(), every 2 ms while a stream runs, under the device
 * lock as the AHCI worker and the USB/IP receiver do). Before, only CPU 0
 * moved them, so a guest that kept CPU 0 busy or idle without exits
 * starved the rings for tens of milliseconds at a time: the sink played
 * silence (underruns) and the microphone's ring overflowed (dropped) or
 * was cut back (skipped). While the machine is held (paused, a snapshot,
 * the debugger) no time passes for the streams, and what the microphone
 * captured meanwhile is thrown away (counted apart).
 * Clock drift: the host's sound devices run on their own crystals, the
 * guest's streams on host_ns(). Every 10 ms the device looks at each
 * ring's level; after a stream's first second it corrects its resampler's
 * ratio by up to HDA_DRIFT_MAX ppm from how far the smoothed level is
 * from the target (HDA_OUT_TARGET, HDA_MIC_PREFILL): a fast proportional
 * part and a slow integral one that learns the device's clock difference
 * (kept across streams), so the rings neither run dry nor fill up over a
 * long stream (the output only with a real-time sink: hda_sink_paced).
 * When a host stall cuts more than 100 ms off the input stream, the
 * microphone's frames of that time are dropped too, so the level does not
 * jump. stat shows per direction the level (min/avg/max), the correction,
 * the learnt clock difference and how long the stream went without being
 * run, and the sound clock thread's own period and device-lock waits
 * (hda_stat()).
 *
 * The microphone (-mic, off by default): the host's capture thread puts
 * 48 kHz stereo 16-bit frames into a second ring of HDA_MIC_RING frames
 * with hda_mic_put(); the input stream takes them through the ADC (its
 * stream tag, gain and mute, the pin's input enabled, the ADC powered),
 * resampled (linear) to the stream's rate. The guest gets them only while
 * the microphone is on (hda_mic_set(), checked for every frame): off, it
 * records silence and whatever the ring holds is thrown away, and
 * hda_mic_put() takes nothing. hda_mic_wanted() is what the host side
 * opens its capture device by: the microphone on AND the input stream
 * running; the device is closed again when either ends
 * (src/host/host_audio.c). A stream start, the microphone switched off
 * and a ring that ran dry start over after HDA_MIC_PREFILL frames; the
 * drift correction keeps the level there; only if more than HDA_MIC_MAXQ
 * pile up anyway (the input stream was not run for that long) are the
 * oldest skipped down to the prefill, so the delay stays under 200 ms.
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
 * their place in the descriptor list) and codec; the rings are not saved
 * (at most HDA_RING frames of sound are lost across a load). Version 2
 * (0.7) adds the ADC's and the microphone pin's state after version 1's
 * fields; a version 1 snapshot loads with them as at power-on. Whether
 * the microphone is on is the owner's choice, not the guest's: it is not
 * in a snapshot, and a load never switches it on.
 */
#ifndef VSLOP_DEV_DEV_HDA_H
#define VSLOP_DEV_DEV_HDA_H
#include "core/base.h"
#include "core/snap_fmt.h"

#define HDA_SLOT        0x1B
#define HDA_RATE        48000u      /* what the host sink plays: 48 kHz, stereo, 16-bit */
#define HDA_RING        16384u      /* frames between the device and the sink (341 ms; a power of two) */
#define HDA_POLL_BYTES  (256u << 10)
#define HDA_OUT_TARGET  1440u       /* the output ring's level the drift correction keeps (30 ms, on average) */
#define HDA_MIC_RING    16384u      /* frames from the host's microphone to the device (341 ms; a power of two) */
#define HDA_MIC_PREFILL 1920u       /* frames queued before the input stream takes them, and the level kept: 40 ms */
#define HDA_MIC_MAXQ    9600u       /* more queued than this (200 ms): the oldest are skipped down to the prefill */
#define HDA_DRIFT_MAX   5000        /* the largest rate correction, ppm (0.5 %: 8.6 cents, inaudible in speech) */

extern int g_audio;                 /* -audio: the controller exists */
extern const char *g_audio_sink;    /* "host", "none" or "wav:FILE" */
int hda_option(int argc, char **argv, int *i);   /* -audio [SINK] (options.c's hook) */
#define HDA_USAGE \
    "  -audio [S]  sound card: Intel HD Audio (PCI 00:1B.0, Linux snd-hda-intel and\n" \
    "            Windows' own driver). S: host (default: the host's speakers), none (the\n" \
    "            card works, the sound is dropped) or wav:FILE (the sound written to\n" \
    "            FILE, 48 kHz 16-bit stereo; silent stretches between streams left out)\n"

/* -mic on|off|tone: the microphone (the input stream's source), off by
 * default; on: the host's default capture device, tone: a 1 kHz sine made
 * by vslop (tests; no host device is opened). Needs -audio. */
enum { MIC_SRC_HOST, MIC_SRC_TONE };
extern int g_mic_src;
int hda_mic_option(int argc, char **argv, int *i);
#define HDA_MIC_USAGE \
    "  -mic on|off  the sound card's microphone input (needs -audio; off by default):\n" \
    "            on: the guest hears this computer's default microphone, which vslop\n" \
    "            opens only while the guest records and closes when it stops; off:\n" \
    "            the guest records silence. tone: a 1 kHz test tone instead of a device\n"

void hda_register(void);
void hda_poll(void);                /* from machine_poll(), under LOCK() */
void hda_stat(char *out, size_t n); /* the control port's stat lines (four, joined by newlines) */
/* The sound clock thread (src/host/host_audio.c), no lock held: runs the
 * streams up to now under the lock, unless held() (asked under the lock;
 * the platform's ctl_machine_held()) says the machine stands still. 1 = a
 * stream runs (call again in a few ms), 0 = none (look again later). */
int hda_service(int (*held)(void));

/* ---- the host sink's side (any one thread, no lock) */
uint32_t hda_audio_take(int16_t *out, uint32_t frames);   /* interleaved L/R; frames taken */
int hda_audio_playing(void);        /* the output stream runs */
uint32_t hda_audio_queued(void);    /* frames waiting in the ring */

/* ---- the microphone (any thread, no lock) */
void hda_mic_set(int on);           /* the owner switches it (-mic, the VM window, the control port) */
int hda_mic_on(void);
int hda_mic_wanted(void);           /* on, and the guest's input stream runs: the host may capture */
uint32_t hda_mic_put(const int16_t *s, uint32_t frames);   /* the capture thread only: 48 kHz interleaved L/R;
                                                            * frames taken (0 while off; a full ring drops) */
/* the capture side tells hda_stat(): its source (set before it opens),
 * whether a device is open now, and how often one was opened */
extern char hda_mic_desc[96];
extern volatile atom_t hda_mic_open, hda_mic_opens;

/* ---- the host contract for the sink: src/host/host_audio.c, called by the
 * platform files only (never by the machine). host_audio_start() opens the
 * sink g_audio_sink names and starts its thread: 1 = ok, else err says why
 * (vslop then runs on without sound). host_audio_stop() ends the thread
 * and finishes a WAV file; also registered with atexit(). */
int host_audio_start(const char *sink, char *err, size_t errn);
void host_audio_stop(void);
/* The microphone's source (g_mic_src: the host's default microphone or the
 * test tone) without a card, for the HCS engine's guests (src/host/
 * hcs_audio_win.c): 48 kHz interleaved L/R to put(), called from
 * host_mic_pump(). One thread for all three (Windows: in a COM apartment);
 * never together with host_audio_start(). open: 1 = ok, else err; pump:
 * frames moved, -1 = the device failed. */
int host_mic_open(uint32_t (*put)(const int16_t *s, uint32_t frames), char *err, size_t errn);
int64_t host_mic_pump(void);
void host_mic_close(void);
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
extern volatile atom_t hda_sink_silence;   /* frames of silence it played in those underruns */
/* Set by a sink that plays in real time on a device of its own (host):
 * the output's drift correction is on. 0 (none, wav:FILE): the ratio
 * stays exact. */
extern volatile atom_t hda_sink_paced;

void snap_save_hda(SnapBuf *out);
int snap_load_hda(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_HDA_H */
