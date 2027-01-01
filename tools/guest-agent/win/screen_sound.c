/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * screen_sound.c - vslop-screen.exe -sound: the guest's sound to the host
 * and the host's microphone to the guest, over a Hyper-V socket of its own
 * (src/core/fastaudio_proto.h; the host: src/host/hcs_audio_win.c).
 *
 * The VSlopScreen service starts it as SYSTEM in the console session, a
 * process beside the capture's: neither waits for the other, and a crash
 * here costs no picture. Three threads while connected: this one reads
 * what the guest plays and sends it, the reader takes the host's messages
 * and feeds the virtual microphone, the watcher asks, only while the
 * host's microphone switch is on, whether a program records.
 *
 * Sound that the host does not take at once is thrown away, never queued:
 * late sound is worse than none. Silence is not sent: after SS_QUIET_MS
 * of it an FA_IDLE, then nothing until there is sound again.
 *
 *   VSLOP_FA_TCP=PORT: TCP to 127.0.0.1:PORT instead of the Hyper-V
 *   socket (tests/test_sound_wine.sh).
 */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <stdlib.h>
#include <string.h>
#include "screen_sound.h"
#include "sound_wasapi.h"
#include "core/fastaudio_proto.h"

#define SS_QUIET_MS 200
#define SS_RETRY_MS 5000     /* an older vslop, or one without -audio: nobody listens */
#define SS_READ_FRAMES 960   /* 20 ms in one message at most */
#define SS_MIC_HIGH 3840     /* 80 ms queued in the driver: the host's clock is faster, a packet is left out */

static SOCKET ss_s = INVALID_SOCKET;
static volatile LONG ss_dead, ss_mic_on, ss_recording;
static HANDLE ss_wake;       /* the watcher: the switch changed or the end */
static CRITICAL_SECTION ss_lock; /* sending */

static SOCKET ss_connect(void)
{
    const char *tcp = getenv("VSLOP_FA_TCP");
    SOCKET s;
    int bad;
    if (tcp) {
        struct sockaddr_in in;
        memset(&in, 0, sizeof in);
        in.sin_family = AF_INET;
        in.sin_port = htons((u_short)atoi(tcp));
        in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        bad = s == INVALID_SOCKET || connect(s, (struct sockaddr *)&in, sizeof in);
    } else {
        struct {
            USHORT family, reserved;
            GUID vm, service;
        } a = {34 /* AF_HYPERV */, 0,
               {0xa42e7cda, 0xd03f, 0x480c, {0x9c, 0xc2, 0xa4, 0xde, 0x20, 0xab, 0xb8, 0x78}}, /* HV_GUID_PARENT */
               {FA_PORT, 0xfacb, 0x11e6, {0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3}}};
        s = socket(34, SOCK_STREAM, 1 /* HV_PROTOCOL_RAW */);
        bad = s == INVALID_SOCKET || connect(s, (struct sockaddr *)&a, sizeof a);
    }
    if (bad) {
        if (s != INVALID_SOCKET)
            closesocket(s);
        return INVALID_SOCKET;
    }
    int small_buf = 32 << 10; /* 170 ms at the very most can wait here; the host cuts it back */
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&small_buf, sizeof small_buf);
    return s;
}

static void ss_end(void)
{
    if (!InterlockedExchange(&ss_dead, 1))
        shutdown(ss_s, SD_BOTH);
    SetEvent(ss_wake);
}

/* skip: 1 = not sent at all when the host takes nothing now */
static void ss_send(uint32_t type, const void *p, uint32_t n, int skip)
{
    static struct {
        struct fa_hdr h;
        uint8_t b[SS_READ_FRAMES * 4];
    } m; /* under ss_lock */
    if (n > sizeof m.b)
        return;
    EnterCriticalSection(&ss_lock);
    fd_set w;
    FD_ZERO(&w);
    FD_SET(ss_s, &w);
    struct timeval now = {0, 0};
    if (!ss_dead && (!skip || select(0, NULL, &w, NULL, &now) == 1)) {
        m.h.magic = FA_MAGIC;
        m.h.type = type;
        m.h.len = n;
        if (n)
            memcpy(m.b, p, n);
        const char *c = (const char *)&m;
        int left = (int)(sizeof m.h + n);
        while (left > 0) {
            int k = send(ss_s, c, left, 0);
            if (k <= 0) {
                ss_end();
                break;
            }
            c += k;
            left -= k;
        }
    }
    LeaveCriticalSection(&ss_lock);
}

static int ss_recv(void *p, int n)
{
    char *c = p;
    while (n > 0) {
        int k = recv(ss_s, c, n, 0);
        if (k <= 0)
            return 0;
        c += k;
        n -= k;
    }
    return 1;
}

static DWORD WINAPI ss_reader(void *arg)
{
    (void)arg;
    boost_thread("sound: microphone");
    union {
        uint8_t b[FA_TEXT_MAX];
        int16_t s[FA_MIC_FRAMES];
        struct fa_switch sw;
    } u;
    struct fa_hdr h;
    unsigned long err = 0, said = 0;
    while (ss_recv(&h, sizeof h)) {
        if (h.magic != FA_MAGIC || h.len > sizeof u || !ss_recv(&u, (int)h.len))
            break;
        if (h.type == FA_MIC && h.len == sizeof u.sw) {
            LONG on = u.sw.on != 0;
            if (InterlockedExchange(&ss_mic_on, on) != on)
                logf_("sound: the host's microphone switch is %s\n", on ? "on" : "off");
            if (!on)
                snd_mic_write(NULL, 0, &err); /* nothing said before the switch is heard after it */
            SetEvent(ss_wake);
        } else if (h.type == FA_MICPCM && h.len && h.len % 2 == 0 && h.len <= sizeof u.s) {
            if (!ss_mic_on || !ss_recording || snd_mic_level() > SS_MIC_HIGH)
                continue;
            if (!snd_mic_write(u.s, (int)(h.len / 2), &err) && err != said)
                logf_("sound: the virtual microphone takes no samples: error %lu\n", said = err);
        }
    }
    snd_mic_write(NULL, 0, &err);
    snd_mic_close();
    ss_end();
    return 0;
}

static void ss_rec(int on)
{
    if (InterlockedExchange(&ss_recording, on) == on)
        return;
    struct fa_switch s = {(uint32_t)on};
    ss_send(FA_REC, &s, sizeof s, 0);
    logf_("sound: %s\n", on ? "a program records" : "no program records any more");
}

static DWORD WINAPI ss_watcher(void *arg)
{
    (void)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    struct snd_rec *r = NULL;
    while (!ss_dead) {
        WaitForSingleObject(ss_wake, ss_mic_on ? (r ? 200 : 2000) : INFINITE);
        int on = 0;
        if (ss_mic_on && !ss_dead) {
            if (!r)
                r = snd_rec_open();
            if (r && (on = snd_rec_active(r)) < 0) {
                snd_rec_close(r);
                r = NULL;
                on = 0;
            }
        }
        ss_rec(on);
    }
    snd_rec_close(r);
    if (SUCCEEDED(co))
        CoUninitialize();
    return 0;
}

/* What the guest plays, until the connection or the time ends */
static void ss_play(ULONGLONG end)
{
    static int16_t b[SS_READ_FRAMES * 2];
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    struct snd_loop *l = NULL;
    ULONGLONG next_open = 0, looked = 0, heard = 0;
    long said = 0;
    int idle = 1;
    while (ev && !ss_dead && (!end || GetTickCount64() < end)) {
        ULONGLONG now = GetTickCount64();
        if (!l && now >= next_open) {
            long err = 0;
            l = snd_loop_open(ev, &err);
            looked = now;
            next_open = now + 2000;
            if (l)
                logf_("sound: reading what the default output plays\n");
            else if (err != said)
                logf_("sound: no output to read (0x%08lx), looking every 2 s\n", (unsigned long)err);
            said = l ? 0 : err;
        }
        WaitForSingleObject(ev, 100);
        now = GetTickCount64();
        int n = 0;
        while (l && !ss_dead && (n = snd_loop_read(l, b, SS_READ_FRAMES)) > 0) {
            int i = 0;
            while (i < n * 2 && !b[i])
                i++;
            if (i < n * 2) {
                heard = now;
                idle = 0;
            }
            if (!idle && now - heard < SS_QUIET_MS) /* short silences are part of the sound */
                ss_send(FA_PCM, b, (uint32_t)n * 4, 1);
        }
        if (!idle && now - heard >= SS_QUIET_MS) {
            idle = 1;
            ss_send(FA_IDLE, NULL, 0, 0);
        }
        if (l && (n < 0 || (now - looked > 1000 && (looked = now, snd_loop_moved(l))))) {
            logf_("sound: the output %s\n", n < 0 ? "is gone" : "is another one now");
            snd_loop_close(l);
            l = NULL;
            next_open = now + (n < 0 ? 300 : 0);
        }
    }
    snd_loop_close(l);
    if (ev)
        CloseHandle(ev);
}

int sound_main(int seconds)
{
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd))
        return 1;
    InitializeCriticalSection(&ss_lock);
    ss_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    boost_thread("sound");
    ULONGLONG end = seconds > 0 ? GetTickCount64() + (ULONGLONG)seconds * 1000u : 0;
    int said = 0;
    while (!end || GetTickCount64() < end) {
        ss_s = ss_connect();
        if (ss_s == INVALID_SOCKET) {
            if (!said++)
                logf_("sound: the host takes no sound (an older vslop, or its sound is off): asking every %d s\n",
                      SS_RETRY_MS / 1000);
            Sleep(end ? 300 : SS_RETRY_MS);
            continue;
        }
        said = 0;
        int mic = snd_mic_present();
        logf_("sound: connected to the host (%s)\n", mic ? "with the virtual microphone" : "no virtual microphone");
        ss_dead = ss_mic_on = ss_recording = 0;
        ResetEvent(ss_wake);
        struct fa_hello hello = {FA_RATE, 2, 16, mic ? FA_F_MIC : 0, 0};
        ss_send(FA_HELLO, &hello, sizeof hello, 0);
        HANDLE t[2] = {CreateThread(NULL, 0, ss_reader, NULL, 0, NULL), CreateThread(NULL, 0, ss_watcher, NULL, 0, NULL)};
        if (t[0] && t[1])
            ss_play(end);
        ss_end();
        for (int i = 0; i < 2; i++)
            if (t[i]) {
                WaitForSingleObject(t[i], INFINITE); /* both end with the socket */
                CloseHandle(t[i]);
            }
        closesocket(ss_s);
        logf_("sound: connection ended\n");
        Sleep(500);
    }
    return 0;
}
