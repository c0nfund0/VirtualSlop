/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * host_audio.c - the host side of -audio (dev_hda.h's host contract): a
 * thread that takes the sound card's 48 kHz stereo 16-bit frames from
 * hda_audio_take() and plays them. Linked into both programs.
 *
 * Sinks (-audio SINK):
 *   host   Windows: waveOut (winmm) on the default output device. waveOut
 *          rather than WASAPI: plain C with no COM, in every Windows and in
 *          MinGW and MSVC alike, and since Windows Vista it is a shared-mode
 *          WASAPI client itself (the audio engine mixes and resamples it);
 *          what it costs is latency (four 20 ms buffers queued), which a
 *          VM's sound can afford.
 *          Linux: ALSA's "default" PCM when the build found
 *          <alsa/asoundlib.h> (HAVE_ALSA, the Makefile checks); without it
 *          "host" is refused with a note to use wav:FILE. ALSA's plugins
 *          need system calls the process sandbox does not allow, so with
 *          this sink the sandbox runs in its lite mode (host_audio_lite()).
 *   wav:FILE  the frames written to FILE as they come (RIFF/WAVE, PCM),
 *          header sizes brought up to date every second and at exit; only
 *          while the guest plays: stretches with no stream running are not
 *          in the file. Stops at 2 GB.
 *   none   frames taken and dropped.
 * Timing: the device paces itself by the host clock and never waits for
 * the sink. host_audio_tap (the screen recorder, src/host/host_record.c)
 * gets a copy of every frame taken, on this thread. A playing sink that finds the ring empty plays silence (an
 * underrun, counted in hda_sink_underruns); a sink that falls behind makes
 * the device drop frames. A stream start waits until 40 ms are queued (or
 * 100 ms have passed) so the first periods do not underrun.
 */
#include "dev/dev_hda.h"
#include "core/vslop_config.h"   /* cfg_confined() */
#include "net/net_pcap.h"        /* host_capture_create() */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <io.h>
#include <fcntl.h>
#endif
#ifdef HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

#define AU_PERIOD   960u             /* frames per write: 20 ms */
#define AU_PREFILL  1920u            /* frames queued before a stream starts playing: 40 ms */
#define WAV_MAX     0x7FFFFFFFull    /* data bytes */

enum { SINK_NONE, SINK_WAV, SINK_HOST };
static int au_kind;
void (*volatile host_audio_tap)(const int16_t *s, uint32_t frames);
static volatile atom_t au_stop, au_done, au_started;
static FILE *au_wav;
static uint64_t au_wav_bytes;
#ifdef HAVE_ALSA
static snd_pcm_t *au_pcm;
#endif
#ifdef _WIN32
static HWAVEOUT au_wo;
static HANDLE au_ev;
#endif

static void put32(uint8_t *p, uint32_t v) { for (int k = 0; k < 4; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static int wav_header(FILE *f, uint32_t data)
{
    uint8_t h[44];
    memcpy(h, "RIFF", 4); put32(h + 4, 36 + data); memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, 2); put32(h + 24, HDA_RATE); put32(h + 28, HDA_RATE * 4);
    put16(h + 32, 4); put16(h + 34, 16); memcpy(h + 36, "data", 4); put32(h + 40, data);
    return fseek(f, 0, SEEK_SET) == 0 && fwrite(h, 1, sizeof h, f) == sizeof h && fseek(f, 0, SEEK_END) == 0;
}

#if defined(HAVE_ALSA) || defined(_WIN32)
/* Wait (at most 100 ms) until a starting stream has AU_PREFILL frames queued. */
static void au_prefill(void)
{
    for (int k = 0; k < 10 && hda_audio_queued() < AU_PREFILL && hda_audio_playing() && !ATOM_LOAD(&au_stop); k++)
        host_sleep_ms(10);
}

/* One period for a real device: frames, then silence for what the ring
 * did not have while the guest plays. 0 = nothing to play (idle). */
static uint32_t au_fill(int16_t *buf, int *was_playing)
{
    int playing = hda_audio_playing();
    if (playing && !*was_playing) au_prefill();
    for (int k = 0; k < 3 && playing && hda_audio_queued() < AU_PERIOD && !ATOM_LOAD(&au_stop); k++)
        host_sleep_ms(5);                                  /* the device's next poll is due */
    uint32_t n = hda_audio_take(buf, AU_PERIOD);
    if (n && host_audio_tap) host_audio_tap(buf, n);
    *was_playing = playing;
    if (!n && !playing) return 0;
    if (n < AU_PERIOD) {
        if (playing) ATOM_XCHG(&hda_sink_underruns, ATOM_LOAD(&hda_sink_underruns) + 1);   /* this thread only adds */
        memset(buf + 2 * n, 0, (size_t)(AU_PERIOD - n) * 4);
    }
    return AU_PERIOD;
}
#endif

static void au_thread(void *arg)
{
    (void)arg;
    static int16_t buf[AU_PERIOD * 2];
    int was = 0;
    uint64_t hdr_at = host_ns();
    while (!ATOM_LOAD(&au_stop)) {
        if (au_kind == SINK_HOST) {
#ifdef HAVE_ALSA
            snd_pcm_sframes_t delay = 0;   /* the card still has 10 ms or more to play: wait for whole periods */
            if (was && hda_audio_playing() && hda_audio_queued() < AU_PERIOD &&
                snd_pcm_delay(au_pcm, &delay) == 0 && delay >= (snd_pcm_sframes_t)AU_PERIOD / 2) { host_sleep_ms(5); continue; }
            if (!au_fill(buf, &was)) { host_sleep_ms(10); continue; }
            snd_pcm_sframes_t r = snd_pcm_writei(au_pcm, buf, AU_PERIOD);   /* waits for room: paced by the card */
            if (r < 0 && snd_pcm_recover(au_pcm, (int)r, 1) < 0) {
                log_once(LOG_WARN, "audio: ALSA: %s; sound stops", snd_strerror((int)r));
                break;
            }
#elif defined(_WIN32)
            static WAVEHDR hdr[4];
            static int16_t wbuf[4][AU_PERIOD * 2];
            WaitForSingleObject(au_ev, 10);
            int queued = 0;
            for (int k = 0; k < 4; k++) queued += (hdr[k].dwFlags & WHDR_PREPARED) && !(hdr[k].dwFlags & WHDR_DONE);
            for (int k = 0; k < 4; k++) {
                WAVEHDR *h = &hdr[k];
                if (h->dwFlags & WHDR_PREPARED) {
                    if (!(h->dwFlags & WHDR_DONE)) continue;   /* still queued */
                    waveOutUnprepareHeader(au_wo, h, sizeof *h);
                    h->dwFlags = 0;
                }
                /* two buffers (40 ms) ahead are enough: more only as the ring has whole periods */
                if (queued >= 2 && hda_audio_queued() < AU_PERIOD) break;
                if (!au_fill(wbuf[k], &was)) break;
                queued++;
                memset(h, 0, sizeof *h);
                h->lpData = (LPSTR)wbuf[k];
                h->dwBufferLength = AU_PERIOD * 4;
                if (waveOutPrepareHeader(au_wo, h, sizeof *h) != MMSYSERR_NOERROR) break;
                if (waveOutWrite(au_wo, h, sizeof *h) != MMSYSERR_NOERROR) { waveOutUnprepareHeader(au_wo, h, sizeof *h); break; }
            }
#else
            (void)was;
            break;
#endif
            continue;
        }
        uint32_t n = hda_audio_take(buf, AU_PERIOD);
        if (n && host_audio_tap) host_audio_tap(buf, n);
        if (n && au_kind == SINK_WAV && au_wav) {
            if (au_wav_bytes + 4ull * n > WAV_MAX) log_once(LOG_WARN, "audio: the WAV file is at 2 GB: no more sound is written");
            else if (fwrite(buf, 4, n, au_wav) != n) log_once(LOG_WARN, "audio: cannot write the WAV file (disk full?)");
            else au_wav_bytes += 4ull * n;
        }
        if (au_wav && host_ns() - hdr_at > 1000000000ull) {   /* sizes right even if vslop is killed */
            hdr_at = host_ns();
            wav_header(au_wav, (uint32_t)au_wav_bytes);
            fflush(au_wav);
        }
        if (n < AU_PERIOD) host_sleep_ms(10);
    }
    ATOM_XCHG(&au_done, 1);
}

void host_audio_stop(void)
{
    if (!ATOM_XCHG(&au_started, 0)) return;
    ATOM_XCHG(&au_stop, 1);
    for (int k = 0; k < 100 && !ATOM_LOAD(&au_done); k++) host_sleep_ms(10);
    if (!ATOM_LOAD(&au_done)) return;   /* the thread is stuck in the device: leave it be */
    if (au_wav) {
        int16_t buf[AU_PERIOD * 2];
        uint32_t n;
        while ((n = hda_audio_take(buf, AU_PERIOD)) && au_wav_bytes + 4ull * n <= WAV_MAX && fwrite(buf, 4, n, au_wav) == n)
            au_wav_bytes += 4ull * n;
        wav_header(au_wav, (uint32_t)au_wav_bytes);
        fclose(au_wav);
        au_wav = NULL;
    }
#ifdef HAVE_ALSA
    if (au_pcm) { snd_pcm_drop(au_pcm); snd_pcm_close(au_pcm); au_pcm = NULL; }
#endif
#ifdef _WIN32
    if (au_wo) { waveOutReset(au_wo); waveOutClose(au_wo); au_wo = NULL; }
#endif
}
static void au_atexit(void) { host_audio_stop(); }

const char *host_audio_lite(const char *sink)
{
#ifdef HAVE_ALSA
    if (!strcmp(sink, "host")) return "ALSA sound";
#endif
    (void)sink;
    return NULL;
}

static int au_open_host(char *err, size_t errn)
{
#ifdef HAVE_ALSA
    int r = snd_pcm_open(&au_pcm, "default", SND_PCM_STREAM_PLAYBACK, 0);
    if (r >= 0) r = snd_pcm_set_params(au_pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, HDA_RATE, 1, 60000);
    if (r < 0) {
        snprintf(err, errn, "ALSA: cannot open the default output: %s", snd_strerror(r));
        if (au_pcm) { snd_pcm_close(au_pcm); au_pcm = NULL; }
        return 0;
    }
    snprintf(hda_sink_desc, sizeof hda_sink_desc, " (ALSA default)");
    return 1;
#elif defined(_WIN32)
    WAVEFORMATEX f;
    memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = HDA_RATE;
    f.wBitsPerSample = 16; f.nBlockAlign = 4; f.nAvgBytesPerSec = HDA_RATE * 4;
    au_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    MMRESULT r = au_ev ? waveOutOpen(&au_wo, WAVE_MAPPER, &f, (DWORD_PTR)au_ev, 0, CALLBACK_EVENT) : MMSYSERR_NOMEM;
    if (r != MMSYSERR_NOERROR) {
        snprintf(err, errn, "cannot open the default sound output (waveOutOpen error %u)", (unsigned)r);
        au_wo = NULL;
        return 0;
    }
    snprintf(hda_sink_desc, sizeof hda_sink_desc, " (waveOut, default device)");
    return 1;
#else
    snprintf(err, errn, "this build has no host sound output (built without ALSA headers): use -audio wav:FILE or none");
    return 0;
#endif
}

/* host_capture_create()'s file as a stream; NULL with err */
static FILE *wav_confined(const char *path, char *err, size_t errn)
{
    HostFile h = 0;
    uint64_t t;
    if (!host_capture_create(path, 1, &h, &t, err, errn)) return NULL;
#ifdef _WIN32
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
    FILE *f = fd >= 0 ? _fdopen(fd, "wb") : NULL;
    if (!f) { if (fd >= 0) _close(fd); else host_close(h); }
#else
    FILE *f = fdopen(h, "wb");
    if (!f) host_close(h);
#endif
    if (!f) snprintf(err, errn, "cannot write %s", path);
    return f;
}

int host_audio_start(const char *sink, char *err, size_t errn)
{
    if (ATOM_LOAD(&au_started)) return 1;
    if (!strcmp(sink, "none")) au_kind = SINK_NONE;
    else if (!strncmp(sink, "wav:", 4)) {
        au_kind = SINK_WAV;
        if (cfg_confined(sink + 4, NULL)) {   /* named in vm.cfg: made in the VM's folder, as a capture is (SEC-015) */
            if (!(au_wav = wav_confined(sink + 4, err, errn))) return 0;
        } else au_wav = fopen(sink + 4, "wb");
        if (!au_wav || !wav_header(au_wav, 0)) {
            snprintf(err, errn, "cannot write %s", sink + 4);
            if (au_wav) { fclose(au_wav); au_wav = NULL; }
            return 0;
        }
        au_wav_bytes = 0;
        snprintf(hda_sink_desc, sizeof hda_sink_desc, " (%u bytes a second)", HDA_RATE * 4);
    } else {
        au_kind = SINK_HOST;
        if (!au_open_host(err, errn)) return 0;
    }
    ATOM_XCHG(&au_stop, 0);
    ATOM_XCHG(&au_done, 0);
    if (!host_thread(au_thread, NULL)) {
        snprintf(err, errn, "cannot start the sound thread");
        return 0;
    }
    ATOM_XCHG(&au_started, 1);
    static int registered;
    if (!registered++) atexit(au_atexit);
    return 1;
}
