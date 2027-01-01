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
 *          what it costs is latency (three 20 ms buffers queued, AU_QUEUE,
 *          and about 30 ms in the card's ring), which a VM's sound can
 *          afford.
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
 * the sink. A thread of its own, the sound clock (au_clock_thread()), runs
 * the card's streams every 2 ms while one runs (hda_service(): under the
 * device lock, so the rings fill and the guest's interrupts come on time
 * however long CPU 0 stays in the guest); the sink's thread never takes
 * the device lock, so a vCPU holding it cannot hold up the speakers.
 * host_audio_tap (the screen recorder, src/host/host_record.c) gets a
 * copy of every frame taken, on this thread. A stream start waits until
 * AU_PREFILL frames are queued (or 200 ms have passed). A playing sink
 * that finds the ring empty plays silence (an underrun, counted in
 * hda_sink_underruns, the frames in hda_sink_silence) and then waits for
 * the ring to refill to AU_RELEASE before it plays again - one gap rather
 * than a run of short ones; a sink that falls behind makes the device drop
 * frames. The device's drift correction (dev_hda.h) keeps the ring near
 * HDA_OUT_TARGET for a real-time sink (hda_sink_paced). On Windows the
 * sink's, the clock's and the capture thread run at THREAD_PRIORITY_HIGHEST:
 * they wake every few milliseconds and do little, and must not wait
 * behind the guest's CPUs.
 *
 * The microphone (-mic, dev_hda.h): a capture thread of its own, started
 * by the sink's thread when hda_mic_wanted() says so (the microphone on
 * AND the guest records) and ending when it no longer does - the capture
 * device is opened by that thread and closed before it ends, so no device
 * is open while the guest does not record or the microphone is off
 * (hda_mic_open says whether one is). It reads 48 kHz stereo 16-bit
 * frames and gives them to hda_mic_put(). Sources:
 *   host   Windows: WASAPI, shared mode, on the default capture device
 *          (eCapture, eConsole) with the audio engine converting to 48 kHz
 *          stereo 16-bit (AUTOCONVERTPCM); read every 5 ms. Windows shows
 *          its microphone-in-use icon while it is open. Windows' privacy
 *          setting for desktop apps is obeyed: a refusal (E_ACCESSDENIED)
 *          is reported and the guest records silence.
 *          Linux: ALSA's "default" capture PCM, non-blocking, with
 *          ALSA converting. Only when the process sandbox runs in its lite
 *          mode (host_audio_lite(): -mic on at start, or -audio host);
 *          a microphone switched on later under the full sandbox is not
 *          opened (a note; the guest records silence).
 *   tone   a 1 kHz sine at -12 dBFS made here, paced by the host clock
 *          (tests: no device is opened, hda_mic_opens still counts).
 * A source that cannot be opened is tried again every 2 s while wanted.
 * The HCS engine's guests have no card here; their sound (src/host/
 * hcs_audio_win.c) uses the same sources through host_mic_open().
 */
#include "dev/dev_hda.h"
#include "core/vslop_config.h"   /* cfg_confined() */
#include "net/net_pcap.h"        /* host_capture_create() */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/sandbox.h"   /* g_sandbox_lite: ALSA's capture needs the lite sandbox */
#include "ctl/control.h"    /* ctl_machine_held(): the sound clock leaves a held machine be */
#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")   /* CoCreateInstance: WASAPI's capture */
#endif
#include <io.h>
#include <fcntl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#ifdef HAVE_ALSA
#include <alsa/asoundlib.h>
#endif

#define AU_PERIOD   960u             /* frames per write: 20 ms */
#define AU_QUEUE    3                /* waveOut buffers queued at most: 60 ms */
/* frames queued before a stream starts playing: after AU_QUEUE periods go
 * to the device, the ring is half a period below its target (80 ms) */
#define AU_PREFILL  (HDA_OUT_TARGET - AU_PERIOD / 2 + AU_QUEUE * AU_PERIOD)
#define AU_RELEASE  (HDA_OUT_TARGET + AU_PERIOD)   /* after an underrun: play again from this level */
#define WAV_MAX     0x7FFFFFFFull    /* data bytes */

enum { SINK_NONE, SINK_WAV, SINK_HOST };
static int au_kind;
void (*volatile host_audio_tap)(const int16_t *s, uint32_t frames);
static volatile atom_t au_stop, au_done, au_started, clk_done;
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

static void thread_prio_high(void)
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
}

/* The sound clock: the card's streams run every 2 ms while one runs,
 * whatever CPU 0 does (dev_hda.h "Who runs the streams"). */
static void au_clock_thread(void *arg)
{
    (void)arg;
    thread_prio_high();
    while (!ATOM_LOAD(&au_stop)) host_sleep_ms(hda_service(ctl_machine_held) ? 2 : 10);
    ATOM_XCHG(&clk_done, 1);
}

#if defined(HAVE_ALSA) || defined(_WIN32)
/* Wait (at most 200 ms) until a starting stream has AU_PREFILL frames queued. */
static void au_prefill(void)
{
    for (int k = 0; k < 20 && hda_audio_queued() < AU_PREFILL && hda_audio_playing() && !ATOM_LOAD(&au_stop); k++)
        host_sleep_ms(10);
}

/* One period for a real device: frames, then silence for what the ring
 * did not have while the guest plays; after such an underrun, silence
 * until the ring is back at AU_RELEASE (au_dry). 0 = nothing to play
 * (idle). */
static int au_dry;
static uint32_t au_fill(int16_t *buf, int *was_playing)
{
    int playing = hda_audio_playing();
    if (playing && !*was_playing) { au_prefill(); au_dry = 0; }
    if (!playing) au_dry = 0;
    for (int k = 0; k < 3 && playing && !au_dry && hda_audio_queued() < AU_PERIOD && !ATOM_LOAD(&au_stop); k++)
        host_sleep_ms(5);                                  /* the sound clock's next run is due */
    uint32_t n = 0;
    if (!au_dry || hda_audio_queued() >= AU_RELEASE) { au_dry = 0; n = hda_audio_take(buf, AU_PERIOD); }
    if (n && host_audio_tap) host_audio_tap(buf, n);
    *was_playing = playing;
    if (!n && !playing) return 0;
    if (n < AU_PERIOD) {
        if (playing) {                                     /* this thread only adds to both */
            if (!au_dry) ATOM_XCHG(&hda_sink_underruns, ATOM_LOAD(&hda_sink_underruns) + 1);
            au_dry = 1;
            ATOM_XCHG(&hda_sink_silence, ATOM_LOAD(&hda_sink_silence) + (atom_t)(AU_PERIOD - n));
        }
        memset(buf + 2 * n, 0, (size_t)(AU_PERIOD - n) * 4);
    }
    return AU_PERIOD;
}
#endif

/* ------------------------------------------------------------ the microphone */
#define MIC_CHUNK   480u             /* frames per read: 10 ms */
#define MIC_RETRY   200              /* a source that did not open: tried again after 200 x 10 ms */
static volatile atom_t mic_running;  /* the capture thread runs (started by au_thread, cleared by it as it ends) */

/* where captured frames go: the card, or host_mic_open()'s caller (-engine hcs: no card, and au_thread does not run) */
static uint32_t (*mic_put)(const int16_t *s, uint32_t frames) = hda_mic_put;

static int64_t tone_t0;
static uint64_t tone_n;
static const int16_t tone48[48] = {  /* 1 kHz at 48 kHz, amplitude 8000 */
    0, 1044, 2071, 3061, 4000, 4870, 5657, 6347, 6928, 7391, 7727, 7932, 8000, 7932, 7727, 7391, 6928, 6347, 5657, 4870,
    4000, 3061, 2071, 1044, 0, -1044, -2071, -3061, -4000, -4870, -5657, -6347, -6928, -7391, -7727, -7932, -8000, -7932,
    -7727, -7391, -6928, -6347, -5657, -4870, -4000, -3061, -2071, -1044,
};
#ifdef HAVE_ALSA
static snd_pcm_t *mic_pcm;
#endif
#ifdef _WIN32
static IAudioClient *mic_ac;
static IAudioCaptureClient *mic_cc;
static const GUID mic_clsid_enum = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };   /* MMDeviceEnumerator */
static const GUID mic_iid_enum = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };     /* IMMDeviceEnumerator */
static const GUID mic_iid_client = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };   /* IAudioClient */
static const GUID mic_iid_capture = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };  /* IAudioCaptureClient */
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif

static void mic_wasapi_close(void)
{
    if (mic_ac) IAudioClient_Stop(mic_ac);
    if (mic_cc) { IAudioCaptureClient_Release(mic_cc); mic_cc = NULL; }
    if (mic_ac) { IAudioClient_Release(mic_ac); mic_ac = NULL; }
}
static int mic_wasapi_open(char *err, size_t errn)
{
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    const char *step = "the device list";
    HRESULT hr = CoCreateInstance(&mic_clsid_enum, NULL, CLSCTX_ALL, &mic_iid_enum, (void **)&en);
    if (SUCCEEDED(hr)) { step = "the default microphone"; hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, eConsole, &dev); }
    if (SUCCEEDED(hr)) { step = "the audio client"; hr = IMMDevice_Activate(dev, &mic_iid_client, CLSCTX_ALL, NULL, (void **)&mic_ac); }
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX f;
        memset(&f, 0, sizeof f);
        f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = HDA_RATE;
        f.wBitsPerSample = 16; f.nBlockAlign = 4; f.nAvgBytesPerSec = HDA_RATE * 4;
        step = "48 kHz stereo capture";
        hr = IAudioClient_Initialize(mic_ac, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     1000000 /* 100 ms, in 100 ns */, 0, &f, NULL);
    }
    if (SUCCEEDED(hr)) { step = "the capture client"; hr = IAudioClient_GetService(mic_ac, &mic_iid_capture, (void **)&mic_cc); }
    if (SUCCEEDED(hr)) { step = "starting capture"; hr = IAudioClient_Start(mic_ac); }
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (SUCCEEDED(hr)) {
        snprintf(hda_mic_desc, sizeof hda_mic_desc, ", WASAPI, default device");
        return 1;
    }
    mic_wasapi_close();
    if (hr == E_ACCESSDENIED)
        snprintf(err, errn, "Windows refused the microphone (Settings > Privacy & security > Microphone: "
                 "\"Let desktop apps access your microphone\")");
    else if (hr == (HRESULT)0x80070490L)   /* E_NOTFOUND */
        snprintf(err, errn, "this computer has no microphone (no default capture device)");
    else snprintf(err, errn, "WASAPI: %s failed (HRESULT %08lX)", step, (unsigned long)hr);
    return 0;
}
/* What WASAPI has captured, to the card: frames moved, -1 on an error. */
static int64_t mic_wasapi_pump(void)
{
    static const int16_t zero[2 * MIC_CHUNK];
    int64_t moved = 0;
    for (int packets = 0; packets < 16; packets++) {       /* 16 packets (about 160 ms) at most per call */
        UINT32 n = 0;
        if (FAILED(IAudioCaptureClient_GetNextPacketSize(mic_cc, &n))) return -1;
        if (!n) break;
        BYTE *d = NULL;
        DWORD flags = 0;
        HRESULT hr = IAudioCaptureClient_GetBuffer(mic_cc, &d, &n, &flags, NULL, NULL);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) break;
        if (FAILED(hr)) return -1;
        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !d) {
            for (UINT32 k = 0; k < n; k += MIC_CHUNK) mic_put(zero, n - k < MIC_CHUNK ? n - k : MIC_CHUNK);
        } else mic_put((const int16_t *)(const void *)d, n);   /* the format asked for: 16-bit stereo */
        moved += n;
        if (FAILED(IAudioCaptureClient_ReleaseBuffer(mic_cc, n))) return -1;
    }
    return moved;
}
#endif

static int mic_open(char *err, size_t errn)
{
    if (g_mic_src == MIC_SRC_TONE) {
        tone_t0 = (int64_t)host_ns();
        tone_n = 0;
        snprintf(hda_mic_desc, sizeof hda_mic_desc, ", 1 kHz");
        return 1;
    }
#ifdef HAVE_ALSA
    if (!g_sandbox_lite) {
        snprintf(err, errn, "the microphone was switched on after start under the full process sandbox, where ALSA "
                 "cannot run: start vslop with -mic on");
        return 0;
    }
    int r = snd_pcm_open(&mic_pcm, "default", SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
    if (r >= 0) r = snd_pcm_set_params(mic_pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, HDA_RATE, 1, 50000);
    if (r >= 0) r = snd_pcm_start(mic_pcm);
    if (r < 0) {
        snprintf(err, errn, "ALSA: cannot open the default capture device: %s", snd_strerror(r));
        if (mic_pcm) { snd_pcm_close(mic_pcm); mic_pcm = NULL; }
        return 0;
    }
    snprintf(hda_mic_desc, sizeof hda_mic_desc, ", ALSA default");
    return 1;
#elif defined(_WIN32)
    return mic_wasapi_open(err, errn);
#else
    snprintf(err, errn, "this build has no host microphone (built without ALSA headers)");
    return 0;
#endif
}

static void mic_close(void)
{
#ifdef HAVE_ALSA
    if (mic_pcm) { snd_pcm_drop(mic_pcm); snd_pcm_close(mic_pcm); mic_pcm = NULL; }
#endif
#ifdef _WIN32
    mic_wasapi_close();
#endif
}

/* Captured frames to the card: frames moved (0: none yet), -1 on an error. */
static int64_t mic_pump(int16_t *buf)
{
    if (g_mic_src == MIC_SRC_TONE) {
        uint64_t due = ((uint64_t)((int64_t)host_ns() - tone_t0)) / 1000u * HDA_RATE / 1000000u;
        if (due <= tone_n) return 0;
        uint64_t n = due - tone_n;
        if (n > HDA_MIC_RING) { tone_n = due - HDA_MIC_RING; n = HDA_MIC_RING; }   /* behind (a pause): not caught up */
        int64_t moved = 0;
        while (n) {
            uint32_t k = n < MIC_CHUNK ? (uint32_t)n : MIC_CHUNK;
            for (uint32_t i = 0; i < k; i++) buf[2 * i] = buf[2 * i + 1] = tone48[(tone_n + i) % 48];
            mic_put(buf, k);
            tone_n += k; n -= k; moved += k;
        }
        return moved;
    }
#ifdef HAVE_ALSA
    snd_pcm_sframes_t r = snd_pcm_readi(mic_pcm, buf, MIC_CHUNK);
    if (r == -EAGAIN) return 0;
    if (r < 0) {
        if (snd_pcm_recover(mic_pcm, (int)r, 1) < 0) return -1;
        (void)snd_pcm_start(mic_pcm);
        return 0;
    }
    if (r > (snd_pcm_sframes_t)MIC_CHUNK) r = MIC_CHUNK;
    mic_put(buf, (uint32_t)r);
    return r;
#elif defined(_WIN32)
    (void)buf;
    return mic_wasapi_pump();
#else
    (void)buf;
    return -1;
#endif
}

int host_mic_open(uint32_t (*put)(const int16_t *s, uint32_t frames), char *err, size_t errn)
{
    mic_put = put;
    return mic_open(err, errn);
}
int64_t host_mic_pump(void)
{
    static int16_t buf[MIC_CHUNK * 2];   /* one caller: its capture thread */
    return mic_pump(buf);
}
void host_mic_close(void) { mic_close(); }

static void mic_thread(void *arg)
{
    (void)arg;
    static int16_t buf[MIC_CHUNK * 2];
    char err[300] = "";
    thread_prio_high();
#ifdef _WIN32
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
#endif
    if (mic_open(err, sizeof err)) {
        ATOM_XCHG(&hda_mic_open, 1);
        ATOM_XCHG(&hda_mic_opens, ATOM_LOAD(&hda_mic_opens) + 1);   /* this thread only adds */
        log_limit(20, LOG_NOTE, "microphone: open (the guest records)");
        while (!ATOM_LOAD(&au_stop) && hda_mic_wanted()) {   /* checked again after every read */
            int64_t n = mic_pump(buf);
            if (n < 0) { log_limit(4, LOG_WARN, "microphone: the capture device failed; it is opened again while the guest records"); break; }
            if (n < (int64_t)MIC_CHUNK) host_sleep_ms(5);
        }
        mic_close();
        ATOM_XCHG(&hda_mic_open, 0);
        log_limit(20, LOG_NOTE, "microphone: closed");
    } else {
        log_limit(4, LOG_WARN, "microphone: %s; the guest records silence", err);
        for (int k = 0; k < MIC_RETRY && !ATOM_LOAD(&au_stop) && hda_mic_wanted(); k++) host_sleep_ms(10);
    }
#ifdef _WIN32
    if (SUCCEEDED(co)) CoUninitialize();
#endif
    ATOM_XCHG(&mic_running, 0);
}

/* From the sink's thread, every pass: the capture thread when the guest
 * records with the microphone on (at most one at a time). */
static void mic_poll(void)
{
    if (ATOM_LOAD(&mic_running) || ATOM_LOAD(&au_stop) || !hda_mic_wanted()) return;
    ATOM_XCHG(&mic_running, 1);
    if (!host_thread(mic_thread, NULL)) {
        ATOM_XCHG(&mic_running, 0);
        log_limit(4, LOG_WARN, "microphone: cannot start the capture thread; the guest records silence");
    }
}

static void au_thread(void *arg)
{
    (void)arg;
    static int16_t buf[AU_PERIOD * 2];
    int was = 0;
    uint64_t hdr_at = host_ns();
    if (au_kind == SINK_HOST) thread_prio_high();
    while (!ATOM_LOAD(&au_stop)) {
        mic_poll();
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
                /* at most AU_QUEUE; past two (40 ms ahead) only as the ring has whole periods */
                if (queued >= AU_QUEUE || (queued >= 2 && hda_audio_queued() < AU_PERIOD)) break;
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
    ATOM_XCHG(&hda_sink_paced, 0);
    for (int k = 0; k < 100 && !ATOM_LOAD(&au_done); k++) host_sleep_ms(10);
    for (int k = 0; k < 5 && !ATOM_LOAD(&clk_done); k++) host_sleep_ms(10);   /* (it may wait for the device lock: not longer) */
    for (int k = 0; k < 100 && ATOM_LOAD(&mic_running); k++) host_sleep_ms(10);   /* the capture thread closes its device */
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
    if (hda_mic_on() && g_mic_src == MIC_SRC_HOST) return "ALSA microphone (-mic on)";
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

/* -audio wav:FILE as named on the command line: made or replaced, for this user */
static FILE *wav_create(const char *path)
{
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, _O_BINARY);
    if (fd < 0) { CloseHandle(h); return NULL; }
    FILE *f = _fdopen(fd, "wb");
    if (!f) _close(fd);
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "wb");
    if (!f) close(fd);
#endif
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
        } else au_wav = wav_create(sink + 4);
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
    ATOM_XCHG(&clk_done, 0);
    ATOM_XCHG(&hda_sink_paced, au_kind == SINK_HOST);
    if (!host_thread(au_thread, NULL)) {
        snprintf(err, errn, "cannot start the sound thread");
        ATOM_XCHG(&hda_sink_paced, 0);
        return 0;
    }
    if (!host_thread(au_clock_thread, NULL)) {
        ATOM_XCHG(&clk_done, 1);                           /* CPU 0's poll still runs the streams, as before */
        log_once(LOG_WARN, "audio: cannot start the sound clock thread; the streams run from CPU 0 only");
    }
    ATOM_XCHG(&au_started, 1);
    static int registered;
    if (!registered++) atexit(au_atexit);
    return 1;
}
