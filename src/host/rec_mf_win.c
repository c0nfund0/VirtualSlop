/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * rec_mf_win.c - the recorder's MP4 encoder on Windows (host_record.h's
 * RecEncOps): H.264 video and AAC sound in an MP4 file through Media
 * Foundation's sink writer, which Windows 10 and 11 have built in (the
 * Microsoft H.264 and AAC encoder MFTs). Nothing to install, nothing
 * linked at build time but mfuuid's GUIDs: mfplat.dll and mfreadwrite.dll
 * are loaded from System32 when a recording starts, so a Windows without
 * them (the N editions without the Media Feature Pack) still runs vslop;
 * host_record.c then records AVI instead.
 *
 * Sink writer setup: no attributes, so hardware encoders stay off (the
 * sink writer's default): only Microsoft's software MFTs from System32
 * are loaded, no GPU driver code. That matters for the process sandbox
 * (src/host/sandbox_win.c), which is on before the first recording: its
 * image-load policy (no remote or low-label images, System32 first)
 * allows these DLLs, and they need neither child processes nor new
 * executable memory. If Media Foundation fails anyway, the error says
 * which call and host_record.c falls back to AVI.
 *
 * Video: the picture converted to NV12 here (BT.601, 16-235; set in the
 * media types), so the sink writer needs no colour converter. Frames that
 * repeat the one before are not encoded; the picture is written again
 * once a second and at the end, so the MP4's timing (sample times in
 * 100 ns) stays right with far less work for a still screen. Bit rate
 * about 0.12 bit per pixel and frame (1920x1080 at 30 fps: 7.5 Mbit/s).
 * Sound: 48 kHz stereo 16-bit PCM in, AAC 192 kbit/s out.
 *
 * Every COM object is made, used and released on the recorder's writer
 * thread (host_record.c), in that thread's multithreaded apartment.
 */
#include "host/host_record.h"
#include "dev/dev_hda.h"
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdlib.h>
#include <string.h>
#ifdef _MSC_VER
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#endif

#define MF_VER_WIN7 0x00020070u    /* MF_VERSION for Windows 7 and later (MF_SDK_VERSION 2, MF_API_VERSION 0x70) */

typedef HRESULT (WINAPI *Fn_Startup)(ULONG, DWORD);
typedef HRESULT (WINAPI *Fn_CreateMediaType)(IMFMediaType **);
typedef HRESULT (WINAPI *Fn_CreateMemoryBuffer)(DWORD, IMFMediaBuffer **);
typedef HRESULT (WINAPI *Fn_CreateSample)(IMFSample **);
typedef HRESULT (WINAPI *Fn_CreateSinkWriterFromURL)(LPCWSTR, IMFByteStream *, IMFAttributes *, IMFSinkWriter **);
static struct {
    int tried, ok;
    char why[160];
    Fn_Startup startup;
    Fn_CreateMediaType media_type;
    Fn_CreateMemoryBuffer buffer;
    Fn_CreateSample sample;
    Fn_CreateSinkWriterFromURL writer;
} mf;

/* Load Media Foundation once per process (from System32 only). */
static int mf_load(void)
{
    if (mf.tried) return mf.ok;
    mf.tried = 1;
    HMODULE plat = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!plat || !rw) {
        snprintf(mf.why, sizeof mf.why, "Media Foundation is not installed (%s missing, error %lu)",
                 plat ? "mfreadwrite.dll" : "mfplat.dll", GetLastError());
        return 0;
    }
    mf.startup = (Fn_Startup)(void (*)(void))GetProcAddress(plat, "MFStartup");
    mf.media_type = (Fn_CreateMediaType)(void (*)(void))GetProcAddress(plat, "MFCreateMediaType");
    mf.buffer = (Fn_CreateMemoryBuffer)(void (*)(void))GetProcAddress(plat, "MFCreateMemoryBuffer");
    mf.sample = (Fn_CreateSample)(void (*)(void))GetProcAddress(plat, "MFCreateSample");
    mf.writer = (Fn_CreateSinkWriterFromURL)(void (*)(void))GetProcAddress(rw, "MFCreateSinkWriterFromURL");
    if (!mf.startup || !mf.media_type || !mf.buffer || !mf.sample || !mf.writer) {
        snprintf(mf.why, sizeof mf.why, "Media Foundation lacks a function vslop needs");
        return 0;
    }
    HRESULT hr = mf.startup(MF_VER_WIN7, MFSTARTUP_LITE);
    if (FAILED(hr)) { snprintf(mf.why, sizeof mf.why, "MFStartup failed (HRESULT 0x%08lX)", (unsigned long)hr); return 0; }
    mf.ok = 1;   /* MFShutdown at process exit: Windows does it */
    return 1;
}

typedef struct {
    IMFSinkWriter *w;
    DWORD vs, as;                    /* stream numbers */
    RecFormat fmt;
    char path[1100];
    int com;                         /* CoInitializeEx succeeded: undo it */
    uint8_t *nv12;                   /* the last picture, converted */
    DWORD nv12_n;
    uint64_t tick, last_written;     /* ticks so far; the tick of the last written frame + 1 (0 = none) */
    uint64_t audio_frames;
    uint64_t bytes;                  /* an estimate while writing (the sink writer buffers): bit rates */
    char err[200];
} Mf;

static int mf_fail(Mf *m, const char *what, HRESULT hr)
{
    snprintf(m->err, sizeof m->err, "Media Foundation: %s failed (HRESULT 0x%08lX%s)", what, (unsigned long)hr,
             hr == (HRESULT)0x80070070 ? ", the drive is full" : "");
    return 0;
}

static void mf_rgb_to_nv12(const uint32_t *px, int w, int h, uint8_t *out)
{
    uint8_t *y = out, *uv = out + (size_t)w * (size_t)h;
    for (int r = 0; r < h; r++)
        for (int c = 0; c < w; c++) {
            uint32_t v = px[(size_t)r * (size_t)w + (size_t)c];
            int R = (int)((v >> 16) & 255), G = (int)((v >> 8) & 255), B = (int)(v & 255);
            y[(size_t)r * (size_t)w + (size_t)c] = (uint8_t)(16 + ((66 * R + 129 * G + 25 * B + 128) >> 8));
        }
    for (int r = 0; r < h; r += 2)
        for (int c = 0; c < w; c += 2) {
            int R = 0, G = 0, B = 0;
            for (int k = 0; k < 4; k++) {
                uint32_t v = px[(size_t)(r + (k >> 1)) * (size_t)w + (size_t)(c + (k & 1))];
                R += (int)((v >> 16) & 255); G += (int)((v >> 8) & 255); B += (int)(v & 255);
            }
            R /= 4; G /= 4; B /= 4;
            uint8_t *o = uv + (size_t)(r / 2) * (size_t)w + (size_t)c;
            o[0] = (uint8_t)(128 + ((-38 * R - 74 * G + 112 * B + 128) >> 8));
            o[1] = (uint8_t)(128 + ((112 * R - 94 * G - 18 * B + 128) >> 8));
        }
}

static HRESULT mf_type_video(Mf *m, IMFMediaType **out, int h264)
{
    IMFMediaType *t = NULL;
    HRESULT hr = mf.media_type(&t);
    UINT64 size = (UINT64)(uint32_t)m->fmt.w << 32 | (uint32_t)m->fmt.h;
    UINT64 rate = (UINT64)(uint32_t)m->fmt.fps << 32 | 1u, par = (UINT64)1 << 32 | 1u;
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, h264 ? &MFVideoFormat_H264 : &MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_FRAME_SIZE, size);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_FRAME_RATE, rate);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT64(t, &MF_MT_PIXEL_ASPECT_RATIO, par);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (SUCCEEDED(hr) && h264) {
        double bits = (double)m->fmt.w * m->fmt.h * m->fmt.fps * 0.12;
        if (bits < 500000) bits = 500000;
        if (bits > 20000000) bits = 20000000;
        hr = IMFMediaType_SetUINT32(t, &MF_MT_AVG_BITRATE, (UINT32)bits);
    }
    if (FAILED(hr) && t) { IMFMediaType_Release(t); t = NULL; }
    *out = t;
    return hr;
}

static HRESULT mf_type_audio(IMFMediaType **out, int aac)
{
    IMFMediaType *t = NULL;
    HRESULT hr = mf.media_type(&t);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, aac ? &MFAudioFormat_AAC : &MFAudioFormat_PCM);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, HDA_RATE);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, aac ? 24000 : HDA_RATE * 4);
    if (SUCCEEDED(hr) && !aac) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    if (FAILED(hr) && t) { IMFMediaType_Release(t); t = NULL; }
    *out = t;
    return hr;
}

static void mf_free(Mf *m)
{
    if (m->w) IMFSinkWriter_Release(m->w);
    free(m->nv12);
    if (m->com) CoUninitialize();
    free(m);
}

static void *mf_open(const char *path, FILE *f, const RecFormat *fmt, char *err, size_t errn)
{
    fclose(f);   /* the name is ours; the sink writer makes the file again */
    if (!mf_load()) { snprintf(err, errn, "%s", mf.why); return NULL; }
    Mf *m = (Mf *)calloc(1, sizeof *m);
    if (!m) { snprintf(err, errn, "out of memory"); return NULL; }
    m->fmt = *fmt;
    snprintf(m->path, sizeof m->path, "%s", path);
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    m->com = SUCCEEDED(hr);
    m->nv12_n = (DWORD)((size_t)fmt->w * (size_t)fmt->h * 3 / 2);
    m->nv12 = (uint8_t *)malloc(m->nv12_n);
    wchar_t wp[1100];
    if (!m->nv12 || !MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, (int)(sizeof wp / sizeof wp[0]))) {
        snprintf(err, errn, "out of memory or a bad file name");
        mf_free(m);
        return NULL;
    }
    IMFMediaType *out = NULL, *in = NULL;
    const char *step = "MFCreateSinkWriterFromURL";
    hr = mf.writer(wp, NULL, NULL, &m->w);
    if (SUCCEEDED(hr)) { step = "the H.264 type"; hr = mf_type_video(m, &out, 1); }
    if (SUCCEEDED(hr)) { step = "AddStream (H.264)"; hr = IMFSinkWriter_AddStream(m->w, out, &m->vs); }
    if (SUCCEEDED(hr)) { step = "the NV12 type"; hr = mf_type_video(m, &in, 0); }
    if (SUCCEEDED(hr)) { step = "SetInputMediaType (NV12 to H.264)"; hr = IMFSinkWriter_SetInputMediaType(m->w, m->vs, in, NULL); }
    if (out) { IMFMediaType_Release(out); out = NULL; }
    if (in) { IMFMediaType_Release(in); in = NULL; }
    if (SUCCEEDED(hr) && fmt->audio) {
        step = "the AAC type";
        hr = mf_type_audio(&out, 1);
        if (SUCCEEDED(hr)) { step = "AddStream (AAC)"; hr = IMFSinkWriter_AddStream(m->w, out, &m->as); }
        if (SUCCEEDED(hr)) { step = "the PCM type"; hr = mf_type_audio(&in, 0); }
        if (SUCCEEDED(hr)) { step = "SetInputMediaType (PCM to AAC)"; hr = IMFSinkWriter_SetInputMediaType(m->w, m->as, in, NULL); }
        if (out) IMFMediaType_Release(out);
        if (in) IMFMediaType_Release(in);
    }
    if (SUCCEEDED(hr)) { step = "BeginWriting"; hr = IMFSinkWriter_BeginWriting(m->w); }
    if (FAILED(hr)) {
        mf_fail(m, step, hr);
        snprintf(err, errn, "%s", m->err);
        mf_free(m);
        return NULL;
    }
    host_file_private(path);   /* the sink writer made the file anew: this user only again */
    return m;
}

/* One sample: n bytes from p at time t (100 ns), duration d. */
static int mf_write(Mf *m, DWORD stream, const void *p, DWORD n, LONGLONG t, LONGLONG d)
{
    IMFMediaBuffer *b = NULL;
    IMFSample *s = NULL;
    BYTE *dst = NULL;
    HRESULT hr = mf.buffer(n, &b);
    const char *step = "MFCreateMemoryBuffer";
    if (SUCCEEDED(hr)) { step = "Lock"; hr = IMFMediaBuffer_Lock(b, &dst, NULL, NULL); }
    if (SUCCEEDED(hr)) {
        memcpy(dst, p, n);
        IMFMediaBuffer_Unlock(b);
        hr = IMFMediaBuffer_SetCurrentLength(b, n);
    }
    if (SUCCEEDED(hr)) { step = "MFCreateSample"; hr = mf.sample(&s); }
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(s, b);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(s, t);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(s, d);
    if (SUCCEEDED(hr)) { step = "WriteSample"; hr = IMFSinkWriter_WriteSample(m->w, stream, s); }
    if (s) IMFSample_Release(s);
    if (b) IMFMediaBuffer_Release(b);
    return SUCCEEDED(hr) ? 1 : mf_fail(m, step, hr);
}

static LONGLONG mf_tick_time(const Mf *m, uint64_t tick) { return (LONGLONG)(tick * 10000000ull / (uint64_t)m->fmt.fps); }

static int mf_frame(Mf *m)
{
    int ok = mf_write(m, m->vs, m->nv12, m->nv12_n, mf_tick_time(m, m->tick), mf_tick_time(m, m->tick + 1) - mf_tick_time(m, m->tick));
    m->last_written = m->tick + 1;
    return ok;
}

static int mf_video(void *e, const uint32_t *px)
{
    Mf *m = (Mf *)e;
    int ok = 1;
    if (px) {
        mf_rgb_to_nv12(px, m->fmt.w, m->fmt.h, m->nv12);
        ok = mf_frame(m);
    } else if (m->last_written && m->tick + 1 - m->last_written >= (uint64_t)m->fmt.fps) ok = mf_frame(m);   /* once a second */
    m->tick++;
    double bits = (double)m->fmt.w * m->fmt.h * m->fmt.fps * 0.12;
    m->bytes = (uint64_t)((double)m->tick / m->fmt.fps * (bits + (m->fmt.audio ? 192000 : 0)) / 8);
    return ok;
}

static int mf_audio(void *e, const int16_t *s, uint32_t frames)
{
    Mf *m = (Mf *)e;
    if (!frames) return 1;
    LONGLONG t = (LONGLONG)(m->audio_frames * 10000000ull / HDA_RATE);
    m->audio_frames += frames;
    LONGLONG t2 = (LONGLONG)(m->audio_frames * 10000000ull / HDA_RATE);
    return mf_write(m, m->as, s, frames * 4, t, t2 - t);
}

static uint64_t mf_size(void *e) { return ((Mf *)e)->bytes; }
static const char *mf_error(void *e) { return ((Mf *)e)->err; }

static int mf_close(void *e)
{
    Mf *m = (Mf *)e;
    int ok = 1;
    if (m->last_written && m->last_written < m->tick) {   /* a still end: the picture again at the last tick */
        m->tick--;
        ok = mf_frame(m);
        m->tick++;
    }
    HRESULT hr = IMFSinkWriter_Finalize(m->w);
    if (FAILED(hr)) ok = mf_fail(m, "Finalize", hr);
    IMFSinkWriter_Release(m->w);
    m->w = NULL;
    host_file_private(m->path);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExA(m->path, GetFileExInfoStandard, &fa)) m->bytes = (uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
    mf_free(m);
    return ok;
}

const RecEncOps rec_mf_ops = {
    "H.264 + AAC, MP4 (Media Foundation)", ".mp4", 0,
    mf_open, mf_video, mf_audio, mf_size, mf_close, mf_error,
};
