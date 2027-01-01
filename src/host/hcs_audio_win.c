/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * hcs_audio_win.c - a Windows guest's sound and microphone with -engine
 * hcs (hcs_win.h, docs/HCS_ENGINE.md "Sound and microphone").
 *
 * Hyper-V gives a VM no sound card. The guest tools install a virtual one
 * (a signed driver), and their sound process sends what the guest plays
 * over a Hyper-V socket of its own, port 50128 (core/fastaudio_proto.h),
 * bound here to the one VM's id. It is played on the host's default
 * output; the host's microphone goes the other way.
 *
 * Attacker: the guest. Every message goes through core/fastaudio.c's
 * checks; a refusal ends the connection. The buffer has a fixed size, and
 * nothing here waits for the guest longer than HA_SEND_MS.
 *
 * The microphone is opened only while the owner's switch is on (-mic, the
 * window's Devices > Microphone, off by default), the guest is connected
 * and says that one of its programs records; each of the three ending
 * closes it. Whether a program records is the guest's word, as with the
 * native sound card: the switch is what protects the owner.
 *
 * Threads: the receiver (accept, read, into the buffer); the player (owns
 * the output device, opened with the first sound and closed after
 * HA_LINGER_MS without any); the microphone's (owns the capture device and
 * is the only one that sends). None of them is the fast view's or the
 * window's. The buffer is under ha.lock, the socket's life under
 * ha.conn_lock.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>   /* before objbase.h's users: WIN32_LEAN_AND_MEAN leaves it out */
#include <objbase.h>
#include <stdio.h>
#include <string.h>
#include "host/hcs_win.h"
#include "host/wasapi_out.h"
#include "core/base.h"
#include "core/fastaudio.h"
#include "core/hcs_doc.h"
#include "dev/dev_hda.h"   /* host_mic_open() */

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")
#endif

typedef char ha_port_is_the_guests[HCS_PORT_SOUND == FA_PORT ? 1 : -1];

#define HA_AF_HYPERV 34
#define HA_HV_PROTOCOL_RAW 1
typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} HaSockaddrHv;

#define HA_PERIOD 480u       /* 10 ms */
#define HA_LINGER_MS 3000    /* the output device stays open this long after the last sound */
#define HA_SEND_MS 200       /* a guest that takes nothing for this long is disconnected */
#define HA_MIC_GAP_MS 500    /* between closing the microphone and opening it again */
#define HA_MIC_RETRY_MS 2000 /* after a microphone that did not open */

static struct {
    SOCKET listener;
    HANDLE recv_thread, play_thread, mic_thread;
    HANDLE ev_stop;              /* manual reset */
    HANDLE ev_sound, ev_mic, ev_dev;
    CRITICAL_SECTION lock;       /* buf */
    CRITICAL_SECTION conn_lock;  /* conn, for closing it: the microphone's thread sends with it held */
    FaBuf buf;
    SOCKET conn;
    volatile LONG on;            /* hcs_audio_start() ran and hcs_audio_stop() did not */
    volatile LONG conn_up, conn_nr, rec, mic_on, mic_open, out_open, out_opens, mic_opens, guest_mic;
} ha;

static int ha_stopped(DWORD ms) { return WaitForSingleObject(ha.ev_stop, ms) == WAIT_OBJECT_0; }

/* ---- the socket (non-blocking; only the microphone's thread sends) */
static int ha_wait(SOCKET s, int write, DWORD ms)
{
    fd_set f, e;
    FD_ZERO(&f);
    FD_ZERO(&e);
    FD_SET(s, &f);
    FD_SET(s, &e);
    struct timeval tv = { (long)(ms / 1000), (long)(ms % 1000) * 1000 };
    return select(0, write ? NULL : &f, write ? &f : NULL, &e, &tv);
}

/* The whole of it: 1; 0 = the connection ended or vslop stops */
static int ha_recv(SOCKET s, void *p, uint32_t n)
{
    char *c = (char *)p;
    while (n) {
        int k = recv(s, c, (int)n, 0);
        if (k > 0) {
            c += k;
            n -= (uint32_t)k;
            continue;
        }
        if (k == 0 || WSAGetLastError() != WSAEWOULDBLOCK) return 0;
        if (ha_wait(s, 0, 250) < 0 || ha_stopped(0)) return 0;
    }
    return 1;
}

/* A message to the guest, or the connection's end: a part of a message is
 * never left behind, and a guest that takes nothing is not waited for. */
static void ha_send(uint32_t type, const void *p, uint32_t n)
{
    struct { struct fa_hdr h; uint8_t b[FA_MIC_FRAMES * 2]; } m;
    if (n > sizeof m.b) return;
    m.h.magic = FA_MAGIC;
    m.h.type = type;
    m.h.len = n;
    memcpy(m.b, p, n);
    const char *c = (const char *)&m;
    int left = (int)(sizeof m.h + n);
    ULONGLONG end = GetTickCount64() + HA_SEND_MS;
    EnterCriticalSection(&ha.conn_lock);
    while (ha.conn != INVALID_SOCKET && left) {
        int k = send(ha.conn, c, left, 0);
        if (k > 0) {
            c += k;
            left -= k;
            continue;
        }
        ULONGLONG now = GetTickCount64();
        if (WSAGetLastError() != WSAEWOULDBLOCK || now >= end || ha_wait(ha.conn, 1, (DWORD)(end - now)) < 0) {
            shutdown(ha.conn, SD_BOTH);   /* the receiver sees it and closes */
            break;
        }
    }
    LeaveCriticalSection(&ha.conn_lock);
}

/* ---- the receiver */
static void ha_set_rec(int on)
{
    InterlockedExchange(&ha.rec, on);
    SetEvent(ha.ev_mic);
}

/* One message: 1 = fine, 0 = refused */
static int ha_message(uint32_t type, const uint8_t *p, uint32_t n, int *hello)
{
    static int16_t pcm[FA_PCM_FRAMES * 2];   /* the receiver's alone (aligned, unlike p) */
    struct fa_hello h;
    int on;
    if (!*hello || type == FA_HELLO) {
        if (*hello || type != FA_HELLO || !fa_hello_parse(p, n, &h)) return 0;
        *hello = 1;
        InterlockedExchange(&ha.guest_mic, (h.flags & FA_F_MIC) != 0);
        log_debug("hcs", "hcs sound: the guest's sound process says hello (%s)",
                  h.flags & FA_F_MIC ? "sound and a microphone" : "sound, no microphone to feed");
        InterlockedIncrement(&ha.conn_nr);
        InterlockedExchange(&ha.conn_up, 1);
        SetEvent(ha.ev_mic);   /* it tells the guest the switch */
        return 1;
    }
    switch (type) {
    case FA_PCM: {
        uint32_t f = fa_pcm_frames(n, 4, FA_PCM_FRAMES);
        if (!f) return 0;
        memcpy(pcm, p, n);
        EnterCriticalSection(&ha.lock);
        fa_buf_put(&ha.buf, pcm, 2, f);
        LeaveCriticalSection(&ha.lock);
        if (!ha.out_open) SetEvent(ha.ev_sound);
        return 1;
    }
    case FA_IDLE:
        EnterCriticalSection(&ha.lock);
        fa_buf_end(&ha.buf);
        LeaveCriticalSection(&ha.lock);
        return 1;
    case FA_REC:
        if (!fa_switch_parse(p, n, &on)) return 0;
        ha_set_rec(on);
        return 1;
    case FA_TEXT: {
        char line[200];
        size_t k = 0;
        for (; k < n && k < sizeof line - 1; k++) line[k] = p[k] >= 32 && p[k] < 127 ? (char)p[k] : '?';
        line[k] = 0;
        log_debug("hcs", "hcs sound: the guest says: %s", line);
        return 1;
    }
    default: return 1;   /* a newer type: dropped */
    }
}

static void ha_serve(SOCKET s)
{
    static uint8_t body[FA_PCM_FRAMES * 4];   /* the longest fa_msg_limit() */
    int hello = 0;
    for (;;) {
        struct fa_hdr h;
        if (!ha_recv(s, &h, sizeof h)) return;
        if (h.magic != FA_MAGIC || h.len > fa_msg_limit(h.type, hello) || h.len > sizeof body) {
            log_debug("hcs", "hcs sound: refused a header (type %u, %u bytes): disconnecting", (unsigned)h.type, (unsigned)h.len);
            return;
        }
        if (h.len && !ha_recv(s, body, h.len)) return;
        if (!ha_message(h.type, body, h.len, &hello)) {
            log_debug("hcs", "hcs sound: refused message type %u (%u bytes): disconnecting", (unsigned)h.type, (unsigned)h.len);
            return;
        }
    }
}

static DWORD WINAPI ha_receiver(void *arg)
{
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);   /* wakes every 10 ms, does little */
    while (!ha_stopped(0)) {
        SOCKET s = accept(ha.listener, NULL, NULL);
        if (s == INVALID_SOCKET) {   /* hcs_audio_stop() closed the listener, or a failed connection */
            if (ha_stopped(500)) break;
            continue;
        }
        u_long nb = 1;
        int small_buf = 32 << 10;    /* old sound does not pile up here */
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&small_buf, sizeof small_buf);
        if (ioctlsocket(s, FIONBIO, &nb) == 0) {
            EnterCriticalSection(&ha.conn_lock);
            ha.conn = s;
            LeaveCriticalSection(&ha.conn_lock);
            ha_serve(s);
            InterlockedExchange(&ha.conn_up, 0);
            InterlockedExchange(&ha.guest_mic, 0);
            ha_set_rec(0);
            EnterCriticalSection(&ha.lock);
            fa_buf_end(&ha.buf);
            LeaveCriticalSection(&ha.lock);
            EnterCriticalSection(&ha.conn_lock);
            ha.conn = INVALID_SOCKET;
            LeaveCriticalSection(&ha.conn_lock);
            log_debug("hcs", "hcs sound: the guest's sound process disconnected");
        }
        closesocket(s);
        if (ha_stopped(250)) break;  /* a guest that reconnects at once all the time */
    }
    return 0;
}

/* ---- the player */
/* What the device has room for: silence for what it ran out of, then a
 * period of sound. Kept full, it delays by its own size only. 1 = sound
 * or its pauses, 0 = nothing to play, -1 = the device is gone. */
static int ha_fill(WasapiOut *o)
{
    static int16_t pcm[HA_PERIOD * 2];
    int room = wout_room(o), idle = 1;
    if (room < 0) return -1;
    if ((uint32_t)room >= wout_size(o) && (uint32_t)room > HA_PERIOD) {   /* it ran dry: this thread came late */
        if (!wout_write(o, NULL, (uint32_t)room - HA_PERIOD)) return -1;
        room = (int)HA_PERIOD;
    }
    while (room > 0) {
        uint32_t n = (uint32_t)room < HA_PERIOD ? (uint32_t)room : HA_PERIOD;
        EnterCriticalSection(&ha.lock);
        int sound = fa_buf_take(&ha.buf, pcm, n);
        if (!fa_buf_idle(&ha.buf)) idle = 0;
        LeaveCriticalSection(&ha.lock);
        if (!wout_write(o, sound ? pcm : NULL, n)) return -1;
        room -= (int)n;
    }
    return !idle;
}

static DWORD WINAPI ha_player(void *arg)
{
    (void)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);   /* a period of work every 10 ms: a game must not starve it */
    HANDLE idle_ev[2], dev_ev[2];
    idle_ev[0] = dev_ev[0] = ha.ev_stop;
    idle_ev[1] = ha.ev_sound;
    dev_ev[1] = ha.ev_dev;
    while (WaitForMultipleObjects(2, idle_ev, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        char err[200] = "";
        WasapiOut *o = wout_open(ha.ev_dev, err, sizeof err);
        if (!o) {
            log_limit(4, LOG_WARN, "-engine hcs: sound: %s; tried again while the guest plays", err);
            if (ha_stopped(2000)) break;
            continue;            /* the next packet sets ev_sound */
        }
        InterlockedIncrement(&ha.out_opens);
        InterlockedExchange(&ha.out_open, 1);
        ULONGLONG last = GetTickCount64(), looked = last;
        for (;;) {
            DWORD w = WaitForMultipleObjects(2, dev_ev, FALSE, 200);
            if (w == WAIT_OBJECT_0) break;
            ULONGLONG now = GetTickCount64();
            int r = ha_fill(o);
            if (r < 0) break;    /* unplugged: opened again with the next packet */
            if (r) last = now;
            if (now - last > HA_LINGER_MS) break;
            if (now - looked > 1000) {
                looked = now;
                if (wout_moved(o)) break;
            }
        }
        InterlockedExchange(&ha.out_open, 0);
        wout_close(o);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* ---- the microphone */
static int ha_mic_wanted(void) { return ha.mic_on && ha.rec && ha.conn_up && !ha_stopped(0); }

static struct { int16_t s[FA_MIC_FRAMES]; uint32_t n; } ha_pkt;   /* the microphone thread's alone */

static uint32_t ha_mic_put(const int16_t *s, uint32_t frames)   /* host_mic_pump(): stereo, any number */
{
    for (uint32_t i = 0; i < frames; i++) {
        ha_pkt.s[ha_pkt.n++] = (int16_t)((s[2 * (size_t)i] + s[2 * (size_t)i + 1]) / 2);
        if (ha_pkt.n < FA_MIC_FRAMES) continue;
        ha_pkt.n = 0;
        if (ha_mic_wanted()) ha_send(FA_MICPCM, ha_pkt.s, sizeof ha_pkt.s);   /* looked at for every 10 ms */
    }
    return frames;
}

static DWORD WINAPI ha_mic(void *arg)
{
    (void)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE ev[2];
    ev[0] = ha.ev_stop;
    ev[1] = ha.ev_mic;
    int told = -1;   /* what connection number nr was told */
    LONG nr = 0;
    DWORD wait = INFINITE;
    while (WaitForMultipleObjects(2, ev, FALSE, wait) != WAIT_OBJECT_0) {
        wait = INFINITE;
        if (!ha.conn_up) continue;
        if (nr != ha.conn_nr) {
            nr = ha.conn_nr;
            told = -1;
        }
        int on = ha.mic_on != 0;
        if (on != told) {
            struct fa_switch s;
            s.on = (uint32_t)on;
            ha_send(FA_MIC, &s, sizeof s);
            told = on;
        }
        if (!ha_mic_wanted()) continue;
        char err[300] = "";
        ha_pkt.n = 0;
        if (!host_mic_open(ha_mic_put, err, sizeof err)) {
            log_limit(4, LOG_WARN, "microphone: %s; the guest records silence", err);
            wait = HA_MIC_RETRY_MS;
            continue;
        }
        InterlockedIncrement(&ha.mic_opens);
        InterlockedExchange(&ha.mic_open, 1);
        log_limit(20, LOG_NOTE, "microphone: open (the guest records)");
        while (ha_mic_wanted()) {
            int64_t n = host_mic_pump();
            if (n < 0) { log_limit(4, LOG_WARN, "microphone: the capture device failed; it is opened again while the guest records"); break; }
            if (n < (int64_t)FA_MIC_FRAMES) Sleep(3);
        }
        host_mic_close();
        InterlockedExchange(&ha.mic_open, 0);
        log_limit(20, LOG_NOTE, "microphone: closed");
        if (ha_stopped(HA_MIC_GAP_MS)) break;
        wait = 0;            /* the switch or the guest changed meanwhile */
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

/* ---- the interface (hcs_win.h) */
static SOCKET ha_listen(const GUID *vm)
{
    SOCKET s = socket(HA_AF_HYPERV, SOCK_STREAM, HA_HV_PROTOCOL_RAW);
    HaSockaddrHv a;
    memset(&a, 0, sizeof a);
    a.Family = HA_AF_HYPERV;
    a.VmId = *vm;   /* only this VM can connect */
    a.ServiceId.Data1 = HCS_PORT_SOUND;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const uint8_t d4[8] = { 0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3 };
    memcpy(a.ServiceId.Data4, d4, 8);
    if (s != INVALID_SOCKET && !bind(s, (struct sockaddr *)&a, sizeof a) && !listen(s, 1)) return s;
    vlog(LOG_WARN, "-engine hcs: the guest's sound cannot listen on its Hyper-V socket (error %d): no sound, no microphone", WSAGetLastError());
    if (s != INVALID_SOCKET) closesocket(s);
    return INVALID_SOCKET;
}

int hcs_audio_start(const wchar_t *vm_id, int mic_on)
{
    wchar_t braced[48];
    GUID vm;
    WSADATA wd;
    if (ha.on) return 1;
    _snwprintf(braced, 47, L"{%ls}", vm_id);
    braced[47] = 0;
    if (FAILED(CLSIDFromString(braced, &vm)) || WSAStartup(MAKEWORD(2, 2), &wd)) return 0;
    memset(&ha, 0, sizeof ha);
    ha.conn = INVALID_SOCKET;
    ha.listener = ha_listen(&vm);
    if (ha.listener == INVALID_SOCKET) return 0;
    InitializeCriticalSection(&ha.lock);
    InitializeCriticalSection(&ha.conn_lock);
    fa_buf_init(&ha.buf);
    ha.mic_on = mic_on != 0;
    ha.ev_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    ha.ev_sound = CreateEventW(NULL, FALSE, FALSE, NULL);
    ha.ev_mic = CreateEventW(NULL, FALSE, FALSE, NULL);
    ha.ev_dev = CreateEventW(NULL, FALSE, FALSE, NULL);
    InterlockedExchange(&ha.on, 1);
    if (ha.ev_stop && ha.ev_sound && ha.ev_mic && ha.ev_dev) {
        ha.play_thread = CreateThread(NULL, 0, ha_player, NULL, 0, NULL);
        ha.mic_thread = CreateThread(NULL, 0, ha_mic, NULL, 0, NULL);
        if (ha.play_thread && ha.mic_thread) ha.recv_thread = CreateThread(NULL, 0, ha_receiver, NULL, 0, NULL);
    }
    if (!ha.recv_thread) {
        vlog(LOG_WARN, "-engine hcs: the guest's sound: no threads (error %lu): no sound, no microphone", GetLastError());
        hcs_audio_stop();
        return 0;
    }
    return 1;
}

void hcs_audio_stop(void)
{
    if (!InterlockedExchange(&ha.on, 0)) return;
    if (ha.ev_stop) SetEvent(ha.ev_stop);
    closesocket(ha.listener);   /* accept() returns; a connection being served sees ev_stop within 250 ms */
    HANDLE t[3];
    DWORD n = 0;
    if (ha.mic_thread) t[n++] = ha.mic_thread;   /* each closes its own device */
    if (ha.play_thread) t[n++] = ha.play_thread;
    if (ha.recv_thread) t[n++] = ha.recv_thread;
    if (n && WaitForMultipleObjects(n, t, TRUE, 3000) == WAIT_TIMEOUT)
        vlog(LOG_WARN, "-engine hcs: the guest's sound: a thread did not end in 3 s: left to the process's end");
    for (DWORD i = 0; i < n; i++) CloseHandle(t[i]);
    /* the events and locks stay: a thread that hangs in a driver may still use them, and this runs once */
}

int hcs_audio_on(void) { return ha.on != 0; }
int hcs_audio_mic(void) { return ha.on && ha.mic_on; }
void hcs_audio_mic_set(int on)
{
    if (!ha.on) return;
    InterlockedExchange(&ha.mic_on, on ? 1 : 0);   /* the capture loop looks at it every few ms */
    SetEvent(ha.ev_mic);
}

void hcs_audio_stat(char *out, size_t n)
{
    if (!ha.on) { snprintf(out, n, "sound: off\n"); return; }
    EnterCriticalSection(&ha.lock);
    double lvl = ha.buf.avg / (FA_RATE / 1000.0), drift = ha.buf.learnt;
    unsigned long long under = ha.buf.underruns, drop = ha.buf.dropped;
    LeaveCriticalSection(&ha.lock);
    snprintf(out, n, "sound: %s, %s, buffer %.0f ms, clocks %+.0f ppm, gaps %llu, dropped %llu ms\n"
                     "microphone: %s%s\n",
             ha.conn_up ? "guest connected" : "waiting for the guest tools", ha.out_open ? "playing" : "silent", lvl, drift, under,
             drop / (FA_RATE / 1000), ha.mic_on ? "on" : "off",
             ha.mic_open ? ", open (the guest records)" : ha.conn_up && !ha.guest_mic ? ", the guest has no virtual microphone" : ", closed");
}
