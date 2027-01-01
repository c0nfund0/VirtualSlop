/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sound_wasapi.c - see sound_wasapi.h.
 *
 * The virtual sound card is App Sandbox Virtual Audio (tools/guest-tools.lock
 * `vad`): a speaker whose samples go nowhere, and a microphone that plays
 * what a program with SeTcbPrivilege writes through a KS property of its
 * filter: set {745275d6-cb59-43e3-b812-93742ff06d01}, 1 write, 2 reset, 4
 * level; 48 kHz mono 16-bit, 2..960 bytes a write; it keeps at most
 * 160 ms, starts after 40 ms, and takes data only while a program records.
 */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define COBJMACROS
#include "sound_wasapi.h"
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <setupapi.h>
#include <winioctl.h>
#include <stdlib.h>
#include <string.h>

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif

static const GUID clsid_enum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID iid_enum = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID iid_client = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const GUID iid_capture = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
static const GUID iid_sessions = {0x77AA99A0, 0x1BD6, 0x484F, {0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F}};

/* ---- the speaker */
struct snd_loop {
    IMMDeviceEnumerator *en;
    IAudioClient *ac;
    IAudioCaptureClient *cc;
    LPWSTR id;
    int16_t *pkt; /* a packet longer than the caller's buffer */
    UINT32 size, have, off;
};

void snd_loop_close(struct snd_loop *l)
{
    if (!l)
        return;
    if (l->ac)
        IAudioClient_Stop(l->ac);
    if (l->cc)
        IAudioCaptureClient_Release(l->cc);
    if (l->ac)
        IAudioClient_Release(l->ac);
    if (l->en)
        IMMDeviceEnumerator_Release(l->en);
    if (l->id)
        CoTaskMemFree(l->id);
    free(l->pkt);
    free(l);
}

struct snd_loop *snd_loop_open(HANDLE ev, long *err)
{
    IMMDevice *dev = NULL;
    struct snd_loop *l = calloc(1, sizeof *l);
    HRESULT hr = l ? CoCreateInstance(&clsid_enum, NULL, CLSCTX_ALL, &iid_enum, (void **)&l->en) : E_OUTOFMEMORY;
    if (SUCCEEDED(hr))
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(l->en, eRender, eConsole, &dev);
    if (SUCCEEDED(hr))
        hr = IMMDevice_GetId(dev, &l->id);
    if (SUCCEEDED(hr))
        hr = IMMDevice_Activate(dev, &iid_client, CLSCTX_ALL, NULL, (void **)&l->ac);
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX f = {.wFormatTag = WAVE_FORMAT_PCM, .nChannels = 2, .nSamplesPerSec = 48000,
                          .nAvgBytesPerSec = 192000, .nBlockAlign = 4, .wBitsPerSample = 16};
        /* 100 ms of room, read every period: room is no delay */
        hr = IAudioClient_Initialize(l->ac, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                         AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                     1000000, 0, &f, NULL);
    }
    if (SUCCEEDED(hr))
        hr = IAudioClient_SetEventHandle(l->ac, ev);
    if (SUCCEEDED(hr))
        hr = IAudioClient_GetBufferSize(l->ac, &l->size);
    if (SUCCEEDED(hr) && !(l->pkt = malloc((size_t)l->size * 4)))
        hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr))
        hr = IAudioClient_GetService(l->ac, &iid_capture, (void **)&l->cc);
    if (SUCCEEDED(hr))
        hr = IAudioClient_Start(l->ac);
    if (dev)
        IMMDevice_Release(dev);
    if (SUCCEEDED(hr))
        return l;
    *err = hr;
    snd_loop_close(l);
    return NULL;
}

int snd_loop_read(struct snd_loop *l, int16_t *out, int max)
{
    if (!l->have) {
        BYTE *d = NULL;
        UINT32 n = 0;
        DWORD fl = 0;
        HRESULT hr = IAudioCaptureClient_GetBuffer(l->cc, &d, &n, &fl, NULL, NULL);
        if (FAILED(hr))
            return -1;
        if (hr == AUDCLNT_S_BUFFER_EMPTY || !n)
            return 0;
        UINT32 k = n < l->size ? n : l->size;
        if (fl & AUDCLNT_BUFFERFLAGS_SILENT)
            memset(l->pkt, 0, (size_t)k * 4);
        else
            memcpy(l->pkt, d, (size_t)k * 4);
        if (FAILED(IAudioCaptureClient_ReleaseBuffer(l->cc, n)))
            return -1;
        l->have = k;
        l->off = 0;
    }
    UINT32 k = l->have < (UINT32)max ? l->have : (UINT32)max;
    memcpy(out, l->pkt + (size_t)l->off * 2, (size_t)k * 4);
    l->off += k;
    l->have -= k;
    return (int)k;
}

int snd_loop_moved(struct snd_loop *l)
{
    IMMDevice *dev = NULL;
    LPWSTR id = NULL;
    int moved = 0;
    if (FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(l->en, eRender, eConsole, &dev)))
        return 0;
    if (SUCCEEDED(IMMDevice_GetId(dev, &id)))
        moved = wcscmp(id, l->id) != 0;
    if (id)
        CoTaskMemFree(id);
    IMMDevice_Release(dev);
    return moved;
}

/* ---- the microphone: its filter */
static const GUID kscat_capture = {0x65E8773D, 0x8F56, 0x11D0, {0xA3, 0xB9, 0x00, 0xA0, 0xC9, 0x22, 0x31, 0x96}};
static const GUID mic_set = {0x745275d6, 0xcb59, 0x43e3, {0xb8, 0x12, 0x93, 0x74, 0x2f, 0xf0, 0x6d, 0x01}};
enum { MIC_WRITE = 1, MIC_RESET = 2, MIC_LEVEL = 4 };
struct ks_prop { /* KSPROPERTY (ks.h) */
    GUID set;
    ULONG id, flags;
};
#define KS_GET 1u
#define KS_SET 2u
#define KS_IOCTL_PROPERTY CTL_CODE(0x2f /* FILE_DEVICE_KS */, 0, METHOD_NEITHER, FILE_ANY_ACCESS)

static HANDLE mic_h = INVALID_HANDLE_VALUE; /* one thread's: snd_mic_write() */

/* The capture interface whose reference string is WaveMicrophone: the
 * virtual microphone's. access 0: only whether it is there */
static HANDLE mic_filter(DWORD access, int *there)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    *there = 0;
    HDEVINFO set = SetupDiGetClassDevsW(&kscat_capture, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE)
        return h;
    SP_DEVICE_INTERFACE_DATA di = {.cbSize = sizeof di};
    for (DWORD i = 0; !*there && SetupDiEnumDeviceInterfaces(set, NULL, &kscat_capture, i, &di); i++) {
        union {
            SP_DEVICE_INTERFACE_DETAIL_DATA_W d;
            wchar_t room[600];
        } u;
        u.d.cbSize = sizeof u.d;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &di, &u.d, sizeof u, NULL, NULL))
            continue;
        const wchar_t *ref = wcsrchr(u.d.DevicePath, L'\\');
        if (!ref || _wcsicmp(ref + 1, L"WaveMicrophone"))
            continue;
        *there = 1;
        if (access)
            h = CreateFileW(u.d.DevicePath, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    }
    SetupDiDestroyDeviceInfoList(set);
    return h;
}

int snd_mic_present(void)
{
    int there;
    mic_filter(0, &there);
    return there;
}

void snd_mic_close(void)
{
    if (mic_h != INVALID_HANDLE_VALUE)
        CloseHandle(mic_h);
    mic_h = INVALID_HANDLE_VALUE;
}

static int mic_prop(ULONG id, ULONG flags, void *data, DWORD n, unsigned long *err)
{
    struct ks_prop p = {mic_set, id, flags};
    DWORD done = 0;
    if (DeviceIoControl(mic_h, KS_IOCTL_PROPERTY, &p, sizeof p, data, n, &done, NULL))
        return 1;
    *err = GetLastError();
    return 0;
}

int snd_mic_write(const int16_t *s, int frames, unsigned long *err)
{
    int16_t b[480] = {0};
    int there;
    if (frames < 0 || frames > 480)
        return 0;
    if (mic_h == INVALID_HANDLE_VALUE && (mic_h = mic_filter(GENERIC_READ | GENERIC_WRITE, &there)) == INVALID_HANDLE_VALUE) {
        *err = there ? GetLastError() : ERROR_FILE_NOT_FOUND;
        return 0;
    }
    if (frames)
        memcpy(b, s, (size_t)frames * 2);
    if (mic_prop(frames ? MIC_WRITE : MIC_RESET, KS_SET, b, frames ? (DWORD)frames * 2 : 2, err))
        return 1;
    snd_mic_close();
    return 0;
}

int snd_mic_level(void)
{
    ULONG v = 0;
    unsigned long err;
    if (mic_h == INVALID_HANDLE_VALUE || !mic_prop(MIC_LEVEL, KS_GET, &v, sizeof v, &err))
        return -1;
    return (int)(v & 0xffff); /* above: underrun and overrun flags */
}

/* ---- the microphone: who records */
struct snd_rec {
    IAudioSessionManager2 *sm;
};

/* PKEY_Device_FriendlyName and PKEY_DeviceInterface_FriendlyName */
static const PROPERTYKEY names[2] = {
    {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14},
    {{0x026e516e, 0xb814, 0x414b, {0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22}}, 2},
};

static int is_virtual_mic(IMMDevice *dev)
{
    IPropertyStore *ps = NULL;
    int yes = 0;
    if (FAILED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)))
        return 0;
    for (int i = 0; i < 2 && !yes; i++) {
        PROPVARIANT v;
        memset(&v, 0, sizeof v);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &names[i], &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            yes = wcsstr(v.pwszVal, L"App Sandbox Virtual") != NULL;
        PropVariantClear(&v);
    }
    IPropertyStore_Release(ps);
    return yes;
}

struct snd_rec *snd_rec_open(void)
{
    IMMDeviceEnumerator *en = NULL;
    IMMDeviceCollection *c = NULL;
    struct snd_rec *r = calloc(1, sizeof *r);
    UINT n = 0;
    if (r && SUCCEEDED(CoCreateInstance(&clsid_enum, NULL, CLSCTX_ALL, &iid_enum, (void **)&en)) &&
        SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &c)) &&
        SUCCEEDED(IMMDeviceCollection_GetCount(c, &n)))
        for (UINT i = 0; i < n && !r->sm; i++) {
            IMMDevice *dev = NULL;
            if (FAILED(IMMDeviceCollection_Item(c, i, &dev)))
                continue;
            if (is_virtual_mic(dev) &&
                FAILED(IMMDevice_Activate(dev, &iid_sessions, CLSCTX_ALL, NULL, (void **)&r->sm)))
                r->sm = NULL;
            IMMDevice_Release(dev);
        }
    if (c)
        IMMDeviceCollection_Release(c);
    if (en)
        IMMDeviceEnumerator_Release(en);
    if (r && r->sm)
        return r;
    free(r);
    return NULL;
}

int snd_rec_active(struct snd_rec *r)
{
    IAudioSessionEnumerator *e = NULL;
    int n = 0, on = 0;
    if (FAILED(IAudioSessionManager2_GetSessionEnumerator(r->sm, &e)))
        return -1;
    if (FAILED(IAudioSessionEnumerator_GetCount(e, &n)))
        on = -1;
    for (int i = 0; i < n && !on; i++) {
        IAudioSessionControl *s = NULL;
        AudioSessionState st = AudioSessionStateInactive;
        if (FAILED(IAudioSessionEnumerator_GetSession(e, i, &s)))
            continue;
        if (SUCCEEDED(IAudioSessionControl_GetState(s, &st)) && st == AudioSessionStateActive)
            on = 1;
        IAudioSessionControl_Release(s);
    }
    IAudioSessionEnumerator_Release(e);
    return on;
}

void snd_rec_close(struct snd_rec *r)
{
    if (!r)
        return;
    IAudioSessionManager2_Release(r->sm);
    free(r);
}
