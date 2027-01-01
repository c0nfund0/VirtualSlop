/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wasapi_out_win.c - see wasapi_out.h. */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define COBJMACROS
#include "host/wasapi_out.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/fastaudio_proto.h"   /* FA_RATE */

#define WO_BUFFER_HNS 200000   /* 20 ms asked for; Windows gives a period or two (about 22 ms) */
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif

/* the interfaces' ids, here so no import library is needed */
static const GUID wo_clsid_enum = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID wo_iid_enum = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID wo_iid_client = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID wo_iid_render = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };

struct WasapiOut {
    IMMDeviceEnumerator *en;
    IAudioClient *ac;
    IAudioRenderClient *rc;
    LPWSTR id;
    UINT32 size;
};

void wout_close(WasapiOut *o)
{
    if (!o) return;
    if (o->ac) IAudioClient_Stop(o->ac);
    if (o->rc) IAudioRenderClient_Release(o->rc);
    if (o->ac) IAudioClient_Release(o->ac);
    if (o->en) IMMDeviceEnumerator_Release(o->en);
    if (o->id) CoTaskMemFree(o->id);
    free(o);
}

WasapiOut *wout_open(HANDLE ev, char *err, size_t errn)
{
    IMMDevice *dev = NULL;
    const char *step = "the device list";
    WasapiOut *o = (WasapiOut *)calloc(1, sizeof *o);
    if (!o) { snprintf(err, errn, "out of memory"); return NULL; }
    HRESULT hr = CoCreateInstance(&wo_clsid_enum, NULL, CLSCTX_ALL, &wo_iid_enum, (void **)&o->en);
    if (SUCCEEDED(hr)) { step = "the default output"; hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(o->en, eRender, eConsole, &dev); }
    if (SUCCEEDED(hr)) hr = IMMDevice_GetId(dev, &o->id);
    if (SUCCEEDED(hr)) { step = "the audio client"; hr = IMMDevice_Activate(dev, &wo_iid_client, CLSCTX_ALL, NULL, (void **)&o->ac); }
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX f;
        memset(&f, 0, sizeof f);
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = 2;
        f.nSamplesPerSec = FA_RATE;
        f.wBitsPerSample = 16;
        f.nBlockAlign = 4;
        f.nAvgBytesPerSec = FA_RATE * 4;
        step = "48 kHz stereo playback";
        hr = IAudioClient_Initialize(o->ac, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     WO_BUFFER_HNS, 0, &f, NULL);
    }
    if (SUCCEEDED(hr)) { step = "the event"; hr = IAudioClient_SetEventHandle(o->ac, ev); }
    if (SUCCEEDED(hr)) { step = "the buffer"; hr = IAudioClient_GetBufferSize(o->ac, &o->size); }
    if (SUCCEEDED(hr)) { step = "the render client"; hr = IAudioClient_GetService(o->ac, &wo_iid_render, (void **)&o->rc); }
    if (SUCCEEDED(hr) && !wout_write(o, NULL, o->size)) { step = "the first buffer"; hr = E_FAIL; }   /* full of silence: then it asks for a period at a time */
    if (SUCCEEDED(hr)) { step = "starting playback"; hr = IAudioClient_Start(o->ac); }
    if (dev) IMMDevice_Release(dev);
    if (SUCCEEDED(hr)) return o;
    if (hr == (HRESULT)0x80070490L) snprintf(err, errn, "this computer has no sound output (no default device)");   /* E_NOTFOUND */
    else snprintf(err, errn, "WASAPI: %s failed (HRESULT %08lX)", step, (unsigned long)hr);
    wout_close(o);
    return NULL;
}

uint32_t wout_size(const WasapiOut *o) { return o->size; }

int wout_room(WasapiOut *o)
{
    UINT32 pad = 0;
    if (FAILED(IAudioClient_GetCurrentPadding(o->ac, &pad))) return -1;
    return pad < o->size ? (int)(o->size - pad) : 0;
}

int wout_write(WasapiOut *o, const int16_t *s, uint32_t frames)
{
    BYTE *d = NULL;
    if (!frames) return 1;
    if (FAILED(IAudioRenderClient_GetBuffer(o->rc, frames, &d))) return 0;
    if (s) memcpy(d, s, (size_t)frames * 4);
    return SUCCEEDED(IAudioRenderClient_ReleaseBuffer(o->rc, frames, s ? 0 : AUDCLNT_BUFFERFLAGS_SILENT));
}

int wout_moved(WasapiOut *o)
{
    IMMDevice *dev = NULL;
    LPWSTR id = NULL;
    int moved = 0;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(o->en, eRender, eConsole, &dev))) return 0;
    if (SUCCEEDED(IMMDevice_GetId(dev, &id))) moved = wcscmp(id, o->id) != 0;
    if (id) CoTaskMemFree(id);
    IMMDevice_Release(dev);
    return moved;
}
