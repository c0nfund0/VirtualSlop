/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_hcs_audio_win.c - a Windows guest's sound with the HCS engine, the
 * host's side (src/host/hcs_audio_win.c, all its threads) against the
 * guest's own program (vslop-screen.exe -sound) under Wine, over TCP on
 * 127.0.0.1 in place of the Hyper-V socket, with pretended sound devices
 * on both ends. Run by tests/test_sound_wine.sh:
 *   test_hcs_audio GUEST.EXE GUEST.LOG
 */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
static SOCKET tcp_socket(int af, int type, int proto);
static int tcp_bind(SOCKET s, const struct sockaddr *a, int n);
#define socket tcp_socket
#define bind tcp_bind
#include "../src/host/hcs_audio_win.c"
#undef socket
#undef bind
#include <math.h>
#include <stdlib.h>
#include "sound_stub.h"

static unsigned short g_port;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int debug_on(const char *name, int *seen, int *on) { (void)name; *seen = *on = 1; return 1; }   /* core/base.c */
static SOCKET tcp_socket(int af, int type, int proto) { (void)af; (void)proto; return socket(AF_INET, type, IPPROTO_TCP); }
static int tcp_bind(SOCKET s, const struct sockaddr *a, int n)
{
    struct sockaddr_in in;
    int len = sizeof in;
    (void)n;
    CHECK(((const HaSockaddrHv *)(const void *)a)->ServiceId.Data1 == 50128 && ((const HaSockaddrHv *)(const void *)a)->VmId.Data1 == 0x12345678,
          "bound to the service and the VM");
    memset(&in, 0, sizeof in);
    in.sin_family = AF_INET;
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&in, sizeof in) || getsockname(s, (struct sockaddr *)&in, &len)) return -1;
    g_port = ntohs(in.sin_port);
    return 0;
}

static double now_ms(void)
{
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (double)c.QuadPart * 1000 / (double)f.QuadPart;
}

/* ---- the pretended output: 22 ms, played by the clock, an event each 10 ms */
#define OUT_SIZE 1056
struct WasapiOut { HANDLE ev, quit, thread; double t0; uint64_t written; };
static volatile LONG out_live, out_lose, out_jumps, out_sound, out_no_dev;
static double out_first_ms;   /* when the first sound after a reset will be heard */
static int16_t out_last;
static DWORD WINAPI out_ticker(void *arg)
{
    WasapiOut *o = (WasapiOut *)arg;
    while (WaitForSingleObject(o->quit, 10) == WAIT_TIMEOUT) SetEvent(o->ev);
    return 0;
}
WasapiOut *wout_open(HANDLE ev, char *err, size_t errn)
{
    if (out_no_dev) { snprintf(err, errn, "this computer has no sound output"); return NULL; }
    WasapiOut *o = (WasapiOut *)calloc(1, sizeof *o);
    o->ev = ev;
    o->quit = CreateEventW(NULL, TRUE, FALSE, NULL);
    o->t0 = now_ms();
    o->written = OUT_SIZE;
    o->thread = CreateThread(NULL, 0, out_ticker, o, 0, NULL);
    InterlockedIncrement(&out_live);
    return o;
}
uint32_t wout_size(const WasapiOut *o) { (void)o; return OUT_SIZE; }
static int64_t out_padding(WasapiOut *o)
{
    int64_t played = (int64_t)((now_ms() - o->t0) * 48) / 480 * 480, pad = (int64_t)o->written - played;
    if (pad < 0) { o->written = (uint64_t)played; pad = 0; }
    return pad;
}
int wout_room(WasapiOut *o) { return InterlockedExchange(&out_lose, 0) ? -1 : (int)(OUT_SIZE - out_padding(o)); }
int wout_write(WasapiOut *o, const int16_t *s, uint32_t frames)
{
    int64_t pad = out_padding(o);
    CHECK(pad + frames <= OUT_SIZE, "more written than there is room for");
    for (uint32_t i = 0; i < frames; i++) {
        int16_t v = s ? s[2 * (size_t)i] : 0;
        if (v && !out_first_ms) out_first_ms = now_ms() + (double)(pad + i) / 48;
        if (v) InterlockedIncrement(&out_sound);
        if (abs(v - out_last) > 620) InterlockedIncrement(&out_jumps);   /* the tone moves 576 a frame at most */
        out_last = v;
    }
    o->written += frames;
    return 1;
}
int wout_moved(WasapiOut *o) { (void)o; return 0; }
void wout_close(WasapiOut *o)
{
    SetEvent(o->quit);
    WaitForSingleObject(o->thread, INFINITE);
    CloseHandle(o->thread);
    CloseHandle(o->quit);
    free(o);
    InterlockedDecrement(&out_live);
}

/* ---- the pretended microphone: loud, by the clock */
static uint32_t (*mic_to)(const int16_t *, uint32_t);
static volatile LONG mic_live, mic_opened;
static double mic_t0;
static uint64_t mic_n;
int host_mic_open(uint32_t (*put)(const int16_t *s, uint32_t frames), char *err, size_t errn)
{
    (void)err;
    (void)errn;
    mic_to = put;
    mic_t0 = now_ms();
    mic_n = 0;
    InterlockedIncrement(&mic_live);
    InterlockedIncrement(&mic_opened);
    return 1;
}
int64_t host_mic_pump(void)
{
    int16_t b[441 * 2];   /* not the message's size */
    if ((now_ms() - mic_t0) * 48 < (double)(mic_n + 441)) return 0;
    for (int i = 0; i < 441 * 2; i++) b[i] = 5000;
    mic_to(b, 441);
    mic_n += 441;
    return 441;
}
void host_mic_close(void) { InterlockedDecrement(&mic_live); }

/* ---- */
static struct snd_stub *sh;
#define WAIT_FOR(cond, ms) wait_for_((ms), __LINE__) ; for (;;) { if (cond) break; if (!wait_more()) { CHECK(0, "not within %d ms: %s", (ms), #cond); break; } }
static double wait_end;
static void wait_for_(int ms, int line) { (void)line; wait_end = now_ms() + ms; }
static int wait_more(void) { Sleep(5); return now_ms() < wait_end; }

static double qpc_ms(LONGLONG q)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double)q * 1000 / (double)f.QuadPart;
}

/* a connection that says something else than the guest's program: closed by the host */
static void hostile(const char *name, const void *p, int n)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in in;
    char c[64];
    DWORD ms = 4000;
    memset(&in, 0, sizeof in);
    in.sin_family = AF_INET;
    in.sin_port = htons(g_port);
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
    CHECK(!connect(s, (struct sockaddr *)&in, sizeof in), "%s: connect", name);
    send(s, (const char *)p, n, 0);
    int k;
    do k = recv(s, c, sizeof c, 0); while (k > 0);   /* the switch after a HELLO */
    CHECK(k == 0 || WSAGetLastError() == WSAECONNRESET, "%s: the host keeps the connection", name);
    closesocket(s);
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 3) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof *sh, SND_STUB_MAP);
    sh = m ? (struct snd_stub *)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *sh) : NULL;
    if (!sh || !hcs_audio_start(L"12345678-1234-1234-1234-123456789abc", 0)) { printf("FAIL: start\n"); return 1; }

    struct { struct fa_hdr h; struct fa_hello e; struct fa_hdr h2; uint8_t b[8]; } x =
        { { FA_MAGIC, FA_HELLO, sizeof(struct fa_hello) }, { FA_RATE, 2, 16, 0, 0 }, { FA_MAGIC, FA_PCM, 6 }, { 1, 2, 3, 4, 5, 6 } };
    hostile("a part of a frame", &x, sizeof x);
    x.h2.len = 0xfffffff0u;
    hostile("a huge length", &x, sizeof x);
    x.e.channels = 8;
    hostile("another format", &x, sizeof x);
    hostile("no HELLO", &x.h2, sizeof x.h2);
    hostile("noise", "GET / HTTP/1.1\r\n\r\n", 18);
    CHECK(!ha.conn_up && !out_sound && !out_live, "nothing of it played");

    wchar_t cmd[1200], port[16];
    _snwprintf(port, 16, L"%u", g_port);
    SetEnvironmentVariableW(L"VSLOP_FA_TCP", port);
    _snwprintf(cmd, 1199, L"\"%ls\" -sound -seconds 90 -log \"%ls\"", argv[1], argv[2]);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("FAIL: the guest's program\n"); return 1; }
    WAIT_FOR(ha.conn_up, 20000);
    WAIT_FOR(sh->loops == 1, 5000);
    CHECK(ha.guest_mic == 1, "its HELLO names the microphone");
    Sleep(300);
    CHECK(!out_live, "nothing played: no output device open");

    /* a tone: soon heard, and smooth */
    double delay[4];
    for (int r = 0; r < 3; r++) {
        out_first_ms = 0;
        sh->play = 1;
        WAIT_FOR(out_first_ms != 0, 3000);
        delay[r] = out_first_ms - qpc_ms(sh->tone_qpc);
        Sleep(700);   /* past the start's own step */
        LONG j = out_jumps;
        Sleep(1300);
        printf("  tone %d: heard after %.0f ms (10 ms of it the packet, 22 ms the device); %ld breaks in 1.3 s\n", r + 1, delay[r], out_jumps - j);
        CHECK(delay[r] < 100, "late sound");
        CHECK(out_jumps - j <= 2, "broken sound");
        sh->play = 0;
        WAIT_FOR(fa_buf_idle(&ha.buf), 1500);
    }
    CHECK(ha.out_opens == 1, "one output for sounds close together (%ld)", ha.out_opens);
    WAIT_FOR(!out_live, 6000);

    /* a stream of silence: not sent, no device */
    sh->play = 2;
    Sleep(1000);
    CHECK(!out_live && ha.out_opens == 1, "silence opened the output");

    /* the receiver stands still for a second (the worst case of a busy host): afterwards the delay is back */
    sh->play = 1;
    Sleep(1000);
    SuspendThread(ha.recv_thread);
    Sleep(1000);
    ResumeThread(ha.recv_thread);
    Sleep(1500);
    EnterCriticalSection(&ha.lock);
    double lvl = (double)fa_buf_level(&ha.buf) / 48;
    LeaveCriticalSection(&ha.lock);
    LONG got = out_sound;
    Sleep(500);
    printf("  after a 1 s stall: %.0f ms in the buffer, %ld frames played in 0.5 s\n", lvl, out_sound - got);
    CHECK(lvl <= 75 && out_sound - got > 18000, "the delay after a stall");

    /* both devices go away for a moment */
    LONG opens = ha.out_opens;
    InterlockedExchange(&out_lose, 1);
    WAIT_FOR(ha.out_opens == opens + 1 && out_live == 1, 3000);
    InterlockedExchange(&sh->lose, 1);
    WAIT_FOR(sh->loops >= 2, 3000);
    Sleep(600);
    got = out_sound;
    Sleep(500);
    CHECK(out_sound - got > 15000, "sound after the devices came back");

    /* the microphone: only with the switch on and a program recording */
    sh->rec = 1;
    Sleep(1500);
    CHECK(!mic_opened && !sh->mic_frames && !ha.rec, "the switch is off: never opened, nothing sent, not even that the guest records");
    hcs_audio_mic_set(1);
    WAIT_FOR(mic_live == 1, 4000);
    WAIT_FOR(sh->mic_loud > 20, 4000);
    LONG f0 = sh->mic_frames;
    Sleep(1000);
    LONG rate = sh->mic_frames - f0;
    printf("  microphone: %ld frames in a second\n", rate);
    CHECK(rate > 40000 && rate < 56000, "the microphone's rate");
    char stat[600];
    hcs_audio_stat(stat, sizeof stat);
    printf("%s", stat);
    CHECK(strstr(stat, "playing") && strstr(stat, "microphone: on, open"), "stat");
    sh->rec = 0;
    WAIT_FOR(!mic_live, 1500);
    sh->rec = 1;
    WAIT_FOR(mic_live == 1, 4000);
    LONG resets = sh->mic_resets;
    hcs_audio_mic_set(0);
    WAIT_FOR(!mic_live, 300);
    WAIT_FOR(sh->mic_resets > resets, 1000);
    f0 = sh->mic_frames;
    Sleep(1000);
    CHECK(sh->mic_frames == f0 && !mic_live && mic_opened == 2, "off: nothing more reaches the guest");

    /* the guest's program dies while it records: the microphone closes; a new one goes on */
    hcs_audio_mic_set(1);
    WAIT_FOR(mic_live == 1, 4000);
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 5000);
    WAIT_FOR(!mic_live && !ha.conn_up, 2000);
    sh->mic_loud = 0;
    CHECK(CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi), "again");
    WAIT_FOR(ha.conn_up && mic_live == 1 && sh->mic_loud > 5, 15000);

    double t = now_ms();
    hcs_audio_stop();
    t = now_ms() - t;
    printf("  stop: %.0f ms\n", t);
    CHECK(t < 1500 && !mic_live && !out_live, "stopped, both devices closed (%ld %ld)", mic_live, out_live);
    TerminateProcess(pi.hProcess, 0);
    printf("%s: the guest's sound under Wine\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
