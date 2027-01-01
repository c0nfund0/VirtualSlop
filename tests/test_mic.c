// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_mic.c - the microphone's host side (src/host/host_audio.c's capture
 * thread) with the HD Audio card (src/dev/dev_hda.c), real threads and
 * the real clock, no hypervisor. The source is -mic tone (a 1 kHz sine
 * made in host_audio.c), so no host device is needed; what is checked is
 * when a capture device would be open:
 *   - the microphone off and the guest recording: never opened, silence;
 *   - on and not recording: never opened;
 *   - on and recording: opened once, the tone in the guest's buffer;
 *   - the recording stops: closed; starts again: opened again;
 *   - switched off while recording: closed, and silence from then on;
 *   - the sound clock thread (hda_service()) records on its own for a
 *     second while CPU 0 does not poll;
 *   - host_audio_stop(): nothing left open.
 * The main thread is CPU 0 (hda_poll() under the lock). tests/test_hda.sh
 * runs it plainly and under TSan.
 */
#define _GNU_SOURCE
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#define STUB_REAL_SOCKETS
#define STUB_REAL_TIME
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define IBDL 0x104000u
#define IBUF 0x180000u
#define IBUF_LEN 0x10000u   /* 16384 frames of 48 kHz stereo 16-bit: 341 ms */
static uint64_t bar;
static uint64_t rd(uint32_t off, int sz) { LOCK(); uint64_t v = mmio_read(bar + off, sz); UNLOCK(); return v; }
static void wr(uint32_t off, int sz, uint64_t v) { LOCK(); mmio_write(bar + off, sz, v); UNLOCK(); }
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)0x1B << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void imm(uint32_t cmd)   /* one verb through the immediate command interface */
{
    wr(0x60, 4, cmd);
    wr(0x68, 2, 1);
}
static void run_ms(unsigned ms)   /* CPU 0: the device's poll every 2 ms */
{
    uint64_t end = host_ns() + (uint64_t)ms * 1000000u;
    while (host_ns() < end) { LOCK(); hda_poll(); UNLOCK(); host_sleep_ms(2); }
}
/* wait (polling) until the capture device is open (want 1) or closed (0): 1 = it was */
static int wait_open(int want, unsigned ms)
{
    for (unsigned t = 0; t < ms; t += 2) {
        if ((ATOM_LOAD(&hda_mic_open) != 0) == want) return 1;
        run_ms(2);
    }
    return (ATOM_LOAD(&hda_mic_open) != 0) == want;
}
static void rec(int on)
{
    if (!on) { wr(0x80, 1, 0x1C); return; }
    wr(0x80, 1, 1); wr(0x80, 1, 0);                   /* stream 0: reset */
    uint8_t e[32] = { 0 };
    uint64_t a0 = IBUF, a1 = IBUF + IBUF_LEN / 2;
    uint32_t l = IBUF_LEN / 2;
    memcpy(e, &a0, 8); memcpy(e + 8, &l, 4); memcpy(e + 16, &a1, 8); memcpy(e + 24, &l, 4);
    gpa_write(IBDL, e, sizeof e);
    wr(0x98, 4, IBDL); wr(0x9C, 4, 0);
    wr(0x88, 4, IBUF_LEN); wr(0x8C, 2, 1); wr(0x92, 2, 0x0011);   /* 48 kHz 16-bit stereo */
    wr(0x82, 1, 1 << 4);                              /* stream tag 1 */
    wr(0x80, 1, 0x1E);                                /* RUN */
}
/* stat's "frames recorded" */
static unsigned long long rec_frames(void)
{
    static char st[2048];
    LOCK(); hda_stat(st, sizeof st); UNLOCK();
    const char *p = strstr(st, " times), ");
    return p ? strtoull(p + 9, NULL, 10) : 0;
}
static uint8_t buf[IBUF_LEN];
static void grab(void) { LOCK(); gpa_read(IBUF, buf, sizeof buf); UNLOCK(); }
static int silent(uint32_t from, uint32_t len)
{
    for (uint32_t k = 0; k < len; k++) if (buf[(from + k) % IBUF_LEN]) return 0;
    return 1;
}

int main(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_audio = 1;
    g_audio_sink = "none";
    g_mic_src = MIC_SRC_TONE;
    hda_mic_set(0);
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)0x1B << 11 | 0x04);
    bus_out(0xCFC, 2, 6);                             /* memory on */
    wr(0x08, 4, 0); wr(0x08, 4, 1);                   /* out of reset */
    imm(0x00470610); imm(0x0043704A); imm(0x00570720);   /* ADC on tag 1, 0 dB; the mic pin's input on */
    char err[300];
    CHECK(host_audio_start("none", err, sizeof err), "the sink thread: %s", err);

    fprintf(stderr, "-- off, recording\n");
    rec(1);
    run_ms(300);
    uint32_t lp = (uint32_t)rd(0x84, 4);
    grab();
    CHECK(ATOM_LOAD(&hda_mic_opens) == 0 && !ATOM_LOAD(&hda_mic_open), "off: no capture opened (%ld)", (long)ATOM_LOAD(&hda_mic_opens));
    CHECK(lp > 0 && silent(0, IBUF_LEN), "off: the guest recorded silence");
    rec(0);

    fprintf(stderr, "-- on, not recording\n");
    hda_mic_set(1);
    run_ms(200);
    CHECK(ATOM_LOAD(&hda_mic_opens) == 0, "on, not recording: no capture opened");

    fprintf(stderr, "-- on, recording\n");
    rec(1);
    CHECK(wait_open(1, 5000), "on and recording: the capture device opens");
    run_ms(400);
    grab();
    CHECK(ATOM_LOAD(&hda_mic_opens) == 1, "opened once: %ld", (long)ATOM_LOAD(&hda_mic_opens));
    int peak = 0, zc = 0;
    for (uint32_t f = 1; f < IBUF_LEN / 4; f++) {
        int16_t a, b;
        memcpy(&a, buf + 4 * (f - 1), 2); memcpy(&b, buf + 4 * f, 2);
        if (b > peak) peak = b;
        zc += (a < 0) != (b < 0);
    }
    CHECK(peak > 7500 && peak <= 8000, "the tone's level: %d", peak);
    CHECK(zc > 620 && zc < 700, "1 kHz: %d zero crossings in 341 ms (682)", zc);
    char st[2048];
    LOCK(); hda_stat(st, sizeof st); UNLOCK();
    CHECK(strstr(st, "microphone on (tone, 1 kHz)") && strstr(st, "device open (opened 1 times)"), "stat: %s", st);

    fprintf(stderr, "-- recording stops\n");
    rec(0);
    CHECK(wait_open(0, 5000), "stopped: the capture device closes");
    run_ms(100);
    CHECK(ATOM_LOAD(&hda_mic_opens) == 1 && !ATOM_LOAD(&hda_mic_open), "stopped: stays closed");

    fprintf(stderr, "-- again, then switched off while recording\n");
    rec(1);
    CHECK(wait_open(1, 5000) && ATOM_LOAD(&hda_mic_opens) == 2, "recording again: opened again (%ld)", (long)ATOM_LOAD(&hda_mic_opens));
    run_ms(100);
    hda_mic_set(0);
    LOCK(); hda_poll(); UNLOCK();
    uint32_t at = (uint32_t)rd(0x84, 4);
    CHECK(wait_open(0, 5000), "switched off: the capture device closes");
    run_ms(150);
    uint32_t to = (uint32_t)rd(0x84, 4);
    grab();
    uint32_t len = (to + IBUF_LEN - at) % IBUF_LEN;
    CHECK(len > 4800 * 4 && silent(at + 64, len - 64), "switched off: silence from then on (%u bytes)", len);
    CHECK(!hda_mic_wanted() && ATOM_LOAD(&hda_mic_opens) == 2, "switched off: not wanted, not opened again");
    rec(0);

    fprintf(stderr, "-- the sound clock runs the stream while CPU 0 stays away\n");
    hda_mic_set(1);
    rec(1);
    CHECK(wait_open(1, 5000), "recording: open");
    unsigned long long f0 = rec_frames();
    host_sleep_ms(1000);                              /* no hda_poll(): only the sound clock thread */
    unsigned long long f1 = rec_frames();
    grab();
    int pk = 0;
    for (uint32_t f = 0; f < IBUF_LEN / 4; f++) { int16_t a; memcpy(&a, buf + 4 * f, 2); if (a > pk) pk = a; }
    CHECK(f1 - f0 > 38400 && f1 - f0 < 52800, "1 s without CPU 0: %llu frames recorded (48000)", f1 - f0);
    CHECK(pk > 7500, "the tone reached the guest's buffer: peak %d", pk);
    rec(0);
    CHECK(wait_open(0, 5000), "stopped: closed");

    fprintf(stderr, "-- stop\n");
    hda_mic_set(1);
    rec(1);
    CHECK(wait_open(1, 5000), "open before the stop");
    host_audio_stop();
    CHECK(!ATOM_LOAD(&hda_mic_open), "host_audio_stop(): the capture device closed");
    rec(0);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
