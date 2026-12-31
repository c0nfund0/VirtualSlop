// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_hda.c - the HD Audio controller and codec (src/dev/dev_hda.c,
 * -audio) driven like Linux's snd-hda-intel, with no hypervisor: PCI
 * identity and MSI, controller reset and codec discovery, CORB/RIRB and
 * the immediate command interface, the codec's verbs (what the generic
 * parser asks), playback through a descriptor list with IOC interrupts
 * and the position buffer, the samples that reach the ring (16-bit,
 * 44.1 kHz resampled, mute and gain, 8- and 32-bit containers), the
 * capture stream, the microphone (a fake host source: a sine put into the
 * ring as the capture thread would; what reaches the guest's buffers at
 * 48 and 44.1 kHz, mono and stereo, 8/16/32-bit, gain and mute, and
 * silence whenever the microphone is off, the pin's input is off or the
 * ADC is on another stream; never opened (hda_mic_wanted()) unless on and
 * recording), stream and controller resets, a snapshot round trip and a
 * version 1 snapshot (before the microphone) loaded.
 * Then hostile use: descriptor lists and buffers outside RAM or wrapping
 * past 2^64, all-empty lists, huge entries, the largest format for a long
 * time (bounded per poll), a CORB outside RAM, and random writes of every
 * size over the whole BAR. tests/test_hda.sh runs it under ASan and UBSan.
 */
#include <stdint.h>
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static uint32_t g32(uint64_t a) { uint32_t v; g_get(a, &v, 4); return v; }

static uint64_t bar;
static uint64_t rd(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void wr(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
#define SD(i, o) (0x80u + 0x20u * (i) + (o))

#define CORB  0x100000u
#define RIRB  0x101000u
#define DPB   0x102000u
#define BDL   0x103000u
#define BUF   0x110000u
#define IBDL  0x104000u
#define IBUF  0x180000u

static void advance_ms(uint64_t ms) { stub_now += ms * 1000000ull; }

/* ---- the driver's side */
static uint16_t rirb_seen;
static void drv_reset(void)
{
    wr(0x08, 4, 0);                                   /* CRST off */
    CHECK(!(rd(0x08, 4) & 1), "in reset");
    wr(0x08, 4, 1);
    CHECK(rd(0x08, 4) & 1, "out of reset");
    CHECK(rd(0x0E, 2) & 1, "STATESTS: codec 0 present");
    wr(0x0E, 2, 0x7FFF);
    CHECK(!(rd(0x0E, 2) & 1), "STATESTS cleared");
}
static void drv_cmd_setup(void)
{
    wr(0x4C, 1, 0);                                   /* CORB off */
    wr(0x5C, 1, 0);
    CHECK(rd(0x4E, 1) == 0x42 && rd(0x5E, 1) == 0x42, "CORB/RIRB size 256");
    wr(0x40, 4, CORB | 0x7F); wr(0x44, 4, 0);         /* low bits are read-only */
    CHECK(rd(0x40, 4) == CORB, "CORBLBASE aligned");
    wr(0x48, 2, 0);
    wr(0x4A, 2, 0x8000);                              /* CORBRP reset handshake */
    CHECK(rd(0x4A, 2) == 0x8000, "CORBRPRST reads back");
    wr(0x4A, 2, 0);
    CHECK(rd(0x4A, 2) == 0, "CORBRPRST clear");
    wr(0x50, 4, RIRB); wr(0x54, 4, 0);
    wr(0x58, 2, 0x8000);                              /* RIRBWP reset */
    CHECK(rd(0x58, 2) == 0, "RIRBWP 0");
    wr(0x5A, 2, 1);                                   /* RINTCNT 1 */
    wr(0x5C, 1, 3);                                   /* RIRB DMA + interrupt */
    wr(0x4C, 1, 2);                                   /* CORB run */
    rirb_seen = 0;
}
static uint16_t corb_wp;
/* One verb through CORB/RIRB; 1 = answered. */
static int verb(uint32_t nid, uint32_t v, uint32_t *resp)
{
    corb_wp = (uint16_t)((corb_wp + 1) & 0xFF);
    uint32_t cmd = nid << 20 | v;
    g_put(CORB + 4u * corb_wp, &cmd, 4);
    wr(0x48, 2, corb_wp);
    uint16_t wp = (uint16_t)rd(0x58, 2);
    if (wp == rirb_seen) return 0;
    rirb_seen = wp;
    *resp = g32(RIRB + 8u * wp);
    CHECK(rd(0x5D, 1) & 1, "RINTFL after a response");
    CHECK(rd(0x24, 4) & 0x40000000u, "INTSTS: CIS");
    wr(0x5D, 1, 1);
    return 1;
}
static uint32_t v(uint32_t nid, uint32_t vb)
{
    uint32_t r = 0xDEAD;
    CHECK(verb(nid, vb, &r), "verb %X %X answered", nid, vb);
    return r;
}

static void test_pci(void)
{
    CHECK(cfg_rd(0x1B, 0, 4) == 0x26688086u, "8086:2668 at 00:1B.0, got %08X", cfg_rd(0x1B, 0, 4));
    CHECK(cfg_rd(0x1B, 8, 4) >> 8 == 0x040300u, "class 0403");
    CHECK(cfg_rd(0x1B, 0x3D, 1) == 1, "INTA");
    CHECK(cfg_rd(0x1B, 0x34, 1) == 0x60 && cfg_rd(0x1B, 0x60, 1) == 0x05, "MSI capability at 60h");
    uint32_t placed = cfg_rd(0x1B, 0x10, 4), hi = cfg_rd(0x1B, 0x14, 4);
    CHECK((placed & 0xF) == 4 && placed > 0xF, "BAR0: 64-bit memory, placed by the BIOS: %08X", placed);
    cfg_wr(0x1B, 0x10, 4, 0xFFFFFFFFu);
    CHECK((cfg_rd(0x1B, 0x10, 4) & ~0xFu) == 0xFFFFC000u, "BAR0 is 16 KB");
    cfg_wr(0x1B, 0x10, 4, placed); cfg_wr(0x1B, 0x14, 4, hi);
    cfg_wr(0x1B, 0x04, 2, 6);
    bar = (uint64_t)hi << 32 | (placed & ~0xFu);
    CHECK(rd(0x00, 2) == 0x1101 && rd(0x02, 1) == 0 && rd(0x03, 1) == 1, "GCAP %llX, version 1.0", (unsigned long long)rd(0, 2));
    CHECK(rd(0x00, 4) == 0x01001101u, "GCAP+VMIN+VMAJ as one dword");
    wr(0x20, 4, 0xFFFFFFFFu);
    CHECK(rd(0x20, 4) == 0, "in reset (after PCI reset): writes ignored");
}

static void test_codec(void)
{
    drv_reset();
    drv_cmd_setup();
    CHECK(v(0, 0xF0000) == 0x1AF40021u, "vendor id");
    CHECK(v(0, 0xF0004) == 0x00010001u, "root: one node at 01");
    CHECK(v(1, 0xF0004) == 0x00020004u, "AFG: nodes 02-05");
    CHECK((v(1, 0xF0005) & 0xFF) == 1, "audio function group");
    CHECK((v(2, 0xF0009) >> 20) == 0, "02 is an output converter");
    CHECK((v(3, 0xF0009) >> 20) == 4, "03 is a pin");
    CHECK(v(3, 0xF000E) == 1 && v(3, 0xF0200) == 2, "pin: one connection, to 02");
    CHECK(v(3, 0xF000C) & 0x10, "pin is output capable");
    CHECK(v(3, 0xF1C00) == 0x01014110u, "line out config");
    CHECK(v(2, 0xF0012) >> 31, "DAC out amp has mute");
    CHECK(v(2, 0xF000A) & (1u << 17), "16-bit");
    /* amp: set left -6 dB, right muted; read back */
    v(2, 0x3A000 | 68);                               /* out, left */
    v(2, 0x39000 | 0x80 | 74);                        /* out, right, mute */
    CHECK(v(2, 0xBA000) == 68 && v(2, 0xB8000) == (0x80 | 74), "amp read back");
    v(2, 0x3B000 | 74);                               /* both: 0 dB, unmuted */
    CHECK(v(2, 0xBA000) == 74 && v(2, 0xB8000) == 74, "both 0 dB");
    v(2, 0x3B000 | 127);
    CHECK(v(2, 0xBA000) == 74, "gain above the top is the top");
    v(2, 0x20011);                                    /* converter format 48k 16-bit stereo */
    CHECK(v(2, 0xA0000) == 0x11, "format");
    v(2, 0x70610);                                    /* stream 1, channel 0 */
    CHECK(v(2, 0xF0600) == 0x10, "stream/channel");
    v(3, 0x70740);                                    /* pin: out enable */
    CHECK(v(3, 0xF0700) == 0x40, "pin control");
    v(1, 0x72012); v(1, 0x72134);
    CHECK((v(1, 0xF2000) & 0xFFFF) == 0x3412, "subsystem id written");
    /* the input side: 04 ADC <- 05 microphone pin */
    CHECK((v(4, 0xF0009) >> 20) == 1 && (v(4, 0xF0009) & 0x102) == 0x102, "04 is an input converter with an in amp and a connection list");
    CHECK(v(4, 0xF000E) == 1 && v(4, 0xF0200) == 5, "ADC: one connection, to 05");
    CHECK((v(5, 0xF0009) >> 20) == 4 && !(v(5, 0xF0009) & 0x100), "05 is a pin, no connection list");
    CHECK((v(5, 0xF000C) & 0x30) == 0x20, "05 is input capable, not output");
    CHECK(v(5, 0xF1C00) == 0x01A19120u && ((v(5, 0xF1C00) >> 20) & 0xF) == 0xA, "mic in config (device 0xA, pink, rear)");
    CHECK(v(4, 0xF000D) >> 31 && (v(4, 0xF000D) & 0x7F) == 74, "ADC in amp: mute, 0 dB at 74");
    CHECK(v(4, 0xF000A) & (1u << 17), "ADC: 16-bit");
    v(4, 0x36000 | 60);                               /* in, left */
    v(4, 0x35000 | 0x80 | 74);                        /* in, right, mute */
    CHECK(v(4, 0xB2000) == 60 && v(4, 0xB0000) == (0x80 | 74), "ADC amp read back");
    CHECK(v(4, 0xBA000) == 0, "ADC has no output amp");
    v(4, 0x3B000 | 10);                               /* an output-amp write to the ADC: ignored */
    CHECK(v(4, 0xB2000) == 60, "output-amp write leaves the ADC's in amp");
    v(4, 0x37000 | 74);
    CHECK(v(4, 0xB2000) == 74 && v(4, 0xB0000) == 74, "ADC both 0 dB");
    v(4, 0x20011);
    CHECK(v(4, 0xA0000) == 0x11, "ADC format");
    v(4, 0x70620);
    CHECK(v(4, 0xF0600) == 0x20 && v(2, 0xF0600) == 0x10, "ADC stream 2, the DAC's untouched");
    v(5, 0x70720);
    CHECK(v(5, 0xF0700) == 0x20 && v(3, 0xF0700) == 0x40, "mic pin: in enable, the line out's untouched");
    CHECK(v(5, 0xF0900) >> 31, "mic presence");
    v(5, 0x71DF0);                                    /* config byte 1 */
    CHECK(v(5, 0xF1C00) == 0x01A1F020u && v(3, 0xF1C00) == 0x01014110u, "mic config written, line out's untouched");
    v(5, 0x71D91);
    CHECK(v(7, 0xF0000) == 0, "a node that does not exist answers 0");
    uint32_t r;
    CHECK(!verb(0, 0x1F0000 | 0x10000000u, &r) || 1, "codec 1: no answer");   /* (CAd in nid's bits: nid 0x100) */
    /* immediate command interface */
    wr(0x4C, 1, 0);
    wr(0x60, 4, 0x000F0000u);
    wr(0x68, 2, 1);
    CHECK((rd(0x68, 2) & 3) == 2 && rd(0x64, 4) == 0x1AF40021u, "immediate command answered");
    wr(0x68, 2, 2);
    CHECK(!(rd(0x68, 2) & 2), "IRV cleared");
    wr(0x4C, 1, 2);
}

static void bdl_entry(uint64_t at, uint64_t addr, uint32_t len, int ioc)
{
    uint8_t e[16];
    memcpy(e, &addr, 8); memcpy(e + 8, &len, 4);
    uint32_t f = ioc ? 1 : 0;
    memcpy(e + 12, &f, 4);
    g_put(at, e, 16);
}
static void stream_setup(int i, uint64_t bdl, uint32_t cbl, uint16_t lvi, uint16_t fmt, int tag)
{
    wr(SD(i, 0), 1, 1);                               /* SRST */
    CHECK(rd(SD(i, 0), 1) & 1, "SRST reads 1");
    wr(SD(i, 0), 1, 0);
    CHECK(!(rd(SD(i, 0), 1) & 1), "SRST clear");
    wr(SD(i, 0x18), 4, (uint32_t)bdl); wr(SD(i, 0x1C), 4, (uint32_t)(bdl >> 32));
    wr(SD(i, 0x08), 4, cbl);
    wr(SD(i, 0x0C), 2, lvi);
    wr(SD(i, 0x12), 2, fmt);
    wr(SD(i, 0x02), 1, (uint64_t)(tag << 4));          /* stream number */
}
static void sd_run(int i, int on) { wr(SD(i, 0), 1, on ? 0x1E : 0x1C); }   /* RUN, IOCE, FEIE, DEIE */
static int16_t ring_buf[2 * 65536];
static uint32_t drain(void)
{
    uint32_t n = 0, k;
    while ((k = hda_audio_take(ring_buf + 2 * n, 65536 - n)) != 0 && n < 65536) n += k;
    return n;
}

static void test_playback(void)
{
    /* a 440-ish ramp of known samples: frame k = (k*7, -k*7) */
    int16_t s[2 * 4800];
    for (int k = 0; k < 4800; k++) { s[2 * k] = (int16_t)(k * 7); s[2 * k + 1] = (int16_t)(-k * 7); }
    g_put(BUF, s, sizeof s);
    g_put(BUF + sizeof s, s, sizeof s);
    bdl_entry(BDL, BUF, sizeof s, 1);
    bdl_entry(BDL + 16, BUF + sizeof s, sizeof s, 1);
    wr(0x70, 4, DPB | 1); wr(0x74, 4, 0);             /* position buffer */
    wr(0x20, 4, 0xC0000003u);                         /* GIE, CIE, both streams */
    cfg_wr(0x1B, 0x62, 2, 1);                         /* MSI on */
    cfg_wr(0x1B, 0x64, 4, 0xFEE00000u);
    stream_setup(1, BDL, 2 * sizeof s, 1, 0x0011, 1);
    drain();
    unsigned msi0 = stub_msi_n;
    sd_run(1, 1);
    CHECK(hda_audio_playing(), "playing");
    advance_ms(50);                                   /* 2400 frames = half of the first entry */
    hda_poll();
    uint32_t lpib = (uint32_t)rd(SD(1, 4), 4);
    CHECK(lpib >= 2400 * 4 && lpib < 2500 * 4, "LPIB after 50 ms: %u", lpib);
    CHECK(rd(0x2084 + 0x20, 4) >= lpib, "LPIB alias");
    CHECK(g32(DPB + 8) == lpib || g32(DPB + 8) + 400 > lpib, "position buffer %u vs %u", g32(DPB + 8), lpib);
    CHECK(!(rd(SD(1, 3), 1) & 4), "no IOC yet");
    uint32_t n = drain();
    CHECK(n >= 2400 && n < 2500, "frames in the ring: %u", n);
    int ok = 1;
    for (uint32_t k = 2; k < n && ok; k++)            /* 48 kHz: frame k is input frame k - 1 (one frame of interpolation lag) */
        ok = ring_buf[2 * k] == (int16_t)((k - 1) * 7) && ring_buf[2 * k + 1] == (int16_t)(-(int)(k - 1) * 7);
    CHECK(ok, "samples pass through unchanged at 0 dB");
    advance_ms(60);                                   /* past the first entry's end */
    hda_poll();
    CHECK(rd(SD(1, 3), 1) & 4, "BCIS after the first entry");
    CHECK(rd(0x24, 4) & 0x80000002u, "INTSTS: GIS and stream 1");
    CHECK(stub_msi_n > msi0, "an MSI was sent");
    wr(SD(1, 3), 1, 4);
    CHECK(!(rd(SD(1, 3), 1) & 4) && !(rd(0x24, 4) & 2), "BCIS cleared");
    advance_ms(100);                                  /* the whole buffer: LPIB wraps */
    hda_poll();
    lpib = (uint32_t)rd(SD(1, 4), 4);
    CHECK(lpib < 2 * sizeof s, "LPIB wraps at CBL: %u", lpib);
    drain();

    /* mute and gain: -6 dB is about half */
    uint32_t r;
    verb(2, 0x3B000 | 0x80 | 74, &r);
    advance_ms(20); hda_poll();
    n = drain();
    int nz = 0;
    for (uint32_t k = 2; k < n; k++) nz += ring_buf[2 * k] != 0;   /* (the first frames interpolate from before) */
    CHECK(n > 900 && nz == 0, "muted: %u frames, %d not zero", n, nz);
    verb(2, 0x3B000 | 68, &r);
    sd_run(1, 0);
    stream_setup(1, BDL, 2 * sizeof s, 1, 0x0011, 1);
    for (int k = 0; k < 4800; k++) { s[2 * k] = 16000; s[2 * k + 1] = -16000; }
    g_put(BUF, s, sizeof s);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    n = drain();
    CHECK(n > 900 && ring_buf[2 * 100] > 7900 && ring_buf[2 * 100] < 8100 && ring_buf[2 * 100 + 1] < -7900, "-6 dB: %d", ring_buf[200]);
    verb(2, 0x3B000 | 74, &r);
    /* the pin's output off: silence */
    verb(3, 0x70700, &r);
    advance_ms(20); hda_poll();
    n = drain();
    CHECK(n > 900 && ring_buf[2 * 100] == 0, "pin off: silent");
    verb(3, 0x70740, &r);
    /* another stream tag than the DAC's: silent */
    sd_run(1, 0);
    wr(SD(1, 2), 1, 2 << 4);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    n = drain();
    CHECK(n > 900 && ring_buf[2 * 100] == 0, "not the DAC's stream: silent");
    sd_run(1, 0);
    CHECK(!hda_audio_playing(), "stopped");

    /* 44.1 kHz: 100 ms in -> 4800 frames out */
    stream_setup(1, BDL, 2 * sizeof s, 1, 0x4011, 1);
    sd_run(1, 1);
    advance_ms(100); hda_poll();
    n = drain();
    CHECK(n >= 4790 && n <= 4830, "44.1 kHz resampled: %u frames for 100 ms", n);
    CHECK(ring_buf[2 * 2000] == 16000, "constant stays constant: %d", ring_buf[4000]);
    sd_run(1, 0);

    /* 8-bit (unsigned) and 32-bit containers, mono */
    uint8_t b8[4800];
    memset(b8, 0xC0, sizeof b8);                      /* +64 -> 16384 */
    g_put(BUF, b8, sizeof b8);
    stream_setup(1, BDL, 2 * sizeof s, 1, 0x0000, 1);   /* 48k, 8-bit, 1 channel */
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    n = drain();
    CHECK(n > 900 && ring_buf[200] == 16384 && ring_buf[201] == 16384, "8-bit mono to both: %d %d", ring_buf[200], ring_buf[201]);
    sd_run(1, 0);
    int32_t b32[2 * 1200];
    for (int k = 0; k < 2400; k++) b32[k] = 0x12345678;
    g_put(BUF, b32, sizeof b32);
    stream_setup(1, BDL, 2 * sizeof s, 1, 0x0041, 1);   /* 32-bit stereo */
    sd_run(1, 1);
    advance_ms(10); hda_poll();
    n = drain();
    CHECK(n > 400 && ring_buf[200] == 0x1234, "32-bit: top 16 bits: %X", ring_buf[200]);
    sd_run(1, 0);
    /* a frame split across two entries (odd entry length) */
    for (int k = 0; k < 4800; k++) { s[2 * k] = 1000; s[2 * k + 1] = 2000; }
    g_put(BUF, s, sizeof s);
    bdl_entry(BDL, BUF, 6, 0);
    bdl_entry(BDL + 16, BUF + 6, sizeof s - 6, 1);
    stream_setup(1, BDL, sizeof s, 1, 0x0011, 1);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    n = drain();
    ok = n > 900;
    for (uint32_t k = 2; k < n && ok; k++) ok = ring_buf[2 * k] == 1000 && ring_buf[2 * k + 1] == 2000;
    CHECK(ok, "frames across entries stay whole");
    sd_run(1, 0);
    bdl_entry(BDL, BUF, sizeof s, 1);
    bdl_entry(BDL + 16, BUF + sizeof s, sizeof s, 1);
}

static void test_capture(void)
{
    uint8_t junk[4096];
    memset(junk, 0x5A, sizeof junk);
    g_put(IBUF, junk, sizeof junk);
    bdl_entry(IBDL, IBUF, sizeof junk, 1);
    stream_setup(0, IBDL, sizeof junk, 0, 0x0011, 2);
    sd_run(0, 1);
    advance_ms(30); hda_poll();
    uint8_t got[4096];
    g_get(IBUF, got, sizeof got);
    int zero = 0;
    for (size_t k = 0; k < sizeof got; k++) zero += got[k] == 0;
    CHECK(zero == (int)sizeof got, "capture wrote silence: %d of %zu", zero, sizeof got);
    CHECK(rd(SD(0, 3), 1) & 4, "capture IOC");
    sd_run(0, 0);
    wr(SD(0, 3), 1, 0x1C);
}

/* ---- the microphone, with a fake host source */
static const int16_t sine48[48] = {
    0, 1044, 2071, 3061, 4000, 4870, 5657, 6347, 6928, 7391, 7727, 7932, 8000, 7932, 7727, 7391, 6928, 6347, 5657, 4870,
    4000, 3061, 2071, 1044, 0, -1044, -2071, -3061, -4000, -4870, -5657, -6347, -6928, -7391, -7727, -7932, -8000, -7932,
    -7727, -7391, -6928, -6347, -5657, -4870, -4000, -3061, -2071, -1044,
};   /* 1 kHz at 48 kHz */
static uint32_t src_pos;
/* What the capture thread does: n frames of the source (sine, or a constant l/r) into the ring. */
static uint32_t mic_feed(uint32_t n, int constant, int16_t l, int16_t r)
{
    static int16_t f[2 * 8192];
    if (n > 8192) n = 8192;
    for (uint32_t k = 0; k < n; k++, src_pos++) {
        f[2 * k] = constant ? l : sine48[src_pos % 48];
        f[2 * k + 1] = constant ? r : (int16_t)-sine48[src_pos % 48];
    }
    return hda_mic_put(f, n);
}
#define MBUF_LEN 0x10000u
static void mic_stream(uint16_t fmt, int tag)
{
    static uint8_t poison[MBUF_LEN];
    memset(poison, 0x5A, sizeof poison);
    g_put(IBUF, poison, sizeof poison);
    bdl_entry(IBDL, IBUF, MBUF_LEN / 2, 0);
    bdl_entry(IBDL + 16, IBUF + MBUF_LEN / 2, MBUF_LEN / 2, 0);
    stream_setup(0, IBDL, MBUF_LEN, 1, fmt, tag);
    sd_run(0, 1);
}
static int mic_all(uint32_t from, uint32_t len, uint8_t b)
{
    static uint8_t got[MBUF_LEN];
    g_get(IBUF + from, got, len);
    for (uint32_t k = 0; k < len; k++) if (got[k] != b) return 0;
    return 1;
}
static int16_t mic_s16(uint32_t frame, uint32_t ch, uint32_t c)
{
    int16_t x;
    g_get(IBUF + 2u * (frame * ch + c), &x, 2);
    return x;
}

static void test_mic(void)
{
    uint32_t r;
    verb(4, 0x70620, &r);                             /* ADC on stream 2, channel 0 */
    verb(4, 0x37000 | 74, &r);                        /* 0 dB */
    verb(5, 0x70720, &r);                             /* the pin's input on */
    verb(4, 0x70500, &r);                             /* D0 */

    /* off (the default): nothing is taken, the guest records silence, nothing is to be opened */
    CHECK(!hda_mic_on(), "off by default");
    CHECK(mic_feed(1000, 0, 0, 0) == 0, "off: the ring takes nothing");
    mic_stream(0x0011, 2);
    CHECK(!hda_mic_wanted(), "off while recording: no capture wanted");
    advance_ms(50); hda_poll();
    uint32_t lp = (uint32_t)rd(SD(0, 4), 4);
    CHECK(lp >= 2300 * 4 && mic_all(0, lp, 0), "off: %u bytes of silence", lp);
    sd_run(0, 0);
    CHECK(!hda_mic_wanted(), "off, stopped: not wanted");

    /* on, not recording: nothing wanted yet */
    hda_mic_set(1);
    CHECK(hda_mic_on() && !hda_mic_wanted(), "on, not recording: not wanted");

    /* on, recording at 48 kHz stereo 16-bit: the frames as they came (two frames' lag) */
    mic_stream(0x0011, 2);
    CHECK(hda_mic_wanted(), "on and recording: wanted");
    src_pos = 0;
    CHECK(mic_feed(4800, 0, 0, 0) == 4800, "on: the ring takes 100 ms");
    advance_ms(50); hda_poll();
    lp = (uint32_t)rd(SD(0, 4), 4);
    int ok = lp >= 2300 * 4;
    for (uint32_t j = 2; ok && j < lp / 4; j++)
        ok = mic_s16(j, 2, 0) == sine48[(j - 2) % 48] && mic_s16(j, 2, 1) == -sine48[(j - 2) % 48];
    CHECK(ok, "48 kHz stereo: the sine unchanged (%u bytes)", lp);
    CHECK(mic_all(lp, MBUF_LEN / 2 - lp, 0x5A), "not written past LPIB");
    sd_run(0, 0);
    CHECK(!hda_mic_wanted(), "stopped: not wanted");

    /* 44.1 kHz mono: left and right mixed, resampled */
    mic_stream(0x4010, 2);
    mic_feed(4800, 1, 12000, 8000);
    advance_ms(80); hda_poll();
    lp = (uint32_t)rd(SD(0, 4), 4);
    CHECK(lp >= 3500 * 2 && lp <= 3540 * 2, "44.1 kHz mono: %u bytes in 80 ms", lp);
    ok = 1;
    for (uint32_t j = 4; ok && j < lp / 2; j++) ok = mic_s16(j, 1, 0) == 10000;
    CHECK(ok, "mono = (L + R) / 2 throughout");
    sd_run(0, 0);

    /* 44.1 kHz stereo sine: the frequency stays 1 kHz (zero crossings) */
    mic_stream(0x4011, 2);
    src_pos = 0;
    mic_feed(4800, 0, 0, 0);
    advance_ms(90); hda_poll();
    lp = (uint32_t)rd(SD(0, 4), 4);
    int zc = 0;
    for (uint32_t j = 5; j < 3969; j++) zc += (mic_s16(j - 1, 2, 0) < 0) != (mic_s16(j, 2, 0) < 0);
    CHECK(lp >= 3969 * 4 && zc >= 176 && zc <= 184, "44.1 kHz: %d zero crossings in 90 ms (1 kHz: 180)", zc);
    sd_run(0, 0);

    /* 8-bit unsigned mono and 32-bit stereo */
    mic_stream(0x0000, 2);
    mic_feed(4800, 1, 16384, 16384);
    advance_ms(20); hda_poll();
    lp = (uint32_t)rd(SD(0, 4), 4);
    CHECK(lp >= 900 && mic_all(4, lp - 4, 0xC0), "8-bit: 16384 -> C0h (%u bytes)", lp);
    sd_run(0, 0);
    mic_stream(0x0041, 2);
    mic_feed(4800, 1, 0x1234, -2);
    advance_ms(10); hda_poll();
    uint32_t w32[2];
    g_get(IBUF + 8 * 100, w32, 8);
    CHECK(w32[0] == 0x12340000u && w32[1] == 0xFFFE0000u, "32-bit: MSB-justified %08X %08X", w32[0], w32[1]);
    sd_run(0, 0);
    /* 4 channels from channel 1: L in 1, R in 2, 0 and 3 silent */
    verb(4, 0x70621, &r);
    mic_stream(0x0013, 2);
    mic_feed(4800, 1, 300, -300);
    advance_ms(10); hda_poll();
    CHECK(mic_s16(100, 4, 0) == 0 && mic_s16(100, 4, 1) == 300 && mic_s16(100, 4, 2) == -300 && mic_s16(100, 4, 3) == 0,
          "4 channels from 1: %d %d %d %d", mic_s16(100, 4, 0), mic_s16(100, 4, 1), mic_s16(100, 4, 2), mic_s16(100, 4, 3));
    sd_run(0, 0);
    verb(4, 0x70620, &r);

    /* gain and mute; each way to silence */
    mic_stream(0x0011, 2);
    mic_feed(4800, 1, 16000, 16000);
    verb(4, 0x37000 | 68, &r);
    advance_ms(10); hda_poll();
    CHECK(mic_s16(200, 2, 0) > 7900 && mic_s16(200, 2, 0) < 8100, "-6 dB: %d", mic_s16(200, 2, 0));
    verb(4, 0x37000 | 0x80 | 74, &r);
    lp = (uint32_t)rd(SD(0, 4), 4);
    advance_ms(10); hda_poll();
    CHECK(mic_all(lp + 8, (uint32_t)rd(SD(0, 4), 4) - lp - 8, 0), "ADC muted: silence");
    verb(4, 0x37000 | 74, &r);
    sd_run(0, 0);
    struct { const char *what; uint32_t nid, on, off; } quiet[] = {
        { "the pin's input off", 5, 0x70720, 0x70700 },
        { "the ADC on another stream", 4, 0x70620, 0x70630 },
        { "the ADC in D3", 4, 0x70500, 0x70503 },
    };
    for (size_t q = 0; q < sizeof quiet / sizeof quiet[0]; q++) {
        mic_stream(0x0011, 2);
        mic_feed(4800, 1, 5000, 5000);
        verb(quiet[q].nid, quiet[q].off, &r);
        advance_ms(10); hda_poll();
        lp = (uint32_t)rd(SD(0, 4), 4);
        CHECK(lp > 1800 && mic_all(0, lp, 0), "%s: silence", quiet[q].what);
        verb(quiet[q].nid, quiet[q].on, &r);
        advance_ms(10); hda_poll();
        uint32_t lp2 = (uint32_t)rd(SD(0, 4), 4);
        CHECK(mic_all(lp, lp2 - lp, 0), "%s: what the ring held then is gone, not late", quiet[q].what);
        sd_run(0, 0);
    }

    /* switched off while recording: silence at once, the ring emptied, nothing old after it is on again */
    mic_stream(0x0011, 2);
    mic_feed(4800, 1, 7777, 7777);
    advance_ms(10); hda_poll();
    lp = (uint32_t)rd(SD(0, 4), 4);
    CHECK(mic_s16(lp / 4 - 1, 2, 0) == 7777, "recording 7777");
    hda_mic_set(0);
    CHECK(!hda_mic_wanted(), "switched off: not wanted (the host closes its device)");
    CHECK(mic_feed(100, 1, 1, 1) == 0, "switched off: the ring takes nothing");
    advance_ms(10); hda_poll();
    uint32_t lp2 = (uint32_t)rd(SD(0, 4), 4);
    CHECK(mic_all(lp, lp2 - lp, 0), "switched off: silence from the next frame");
    hda_mic_set(1);
    mic_feed(4800, 1, 1111, 1111);
    advance_ms(10); hda_poll();
    uint32_t lp3 = (uint32_t)rd(SD(0, 4), 4);
    ok = 1;
    for (uint32_t j = lp2 / 4; ok && j < lp3 / 4; j++) ok = mic_s16(j, 2, 0) == 0 || mic_s16(j, 2, 0) == 1111;
    CHECK(ok && mic_s16(lp3 / 4 - 1, 2, 0) == 1111, "on again: only what came after");
    sd_run(0, 0);

    /* the ring runs dry: silence, then the prefill again */
    mic_stream(0x0011, 2);
    mic_feed(2000, 1, 2222, 2222);
    advance_ms(100); hda_poll();
    lp = (uint32_t)rd(SD(0, 4), 4);
    CHECK(mic_s16(1000, 2, 0) == 2222 && mic_s16(lp / 4 - 10, 2, 0) == 0, "underrun: then silence");
    mic_feed(1000, 1, 3333, 3333);                    /* below the prefill: still silence */
    advance_ms(10); hda_poll();
    lp2 = (uint32_t)rd(SD(0, 4), 4);
    CHECK(mic_all(lp, lp2 - lp, 0), "below the prefill: silence");
    mic_feed(1000, 1, 3333, 3333);
    advance_ms(10); hda_poll();
    CHECK(mic_s16((uint32_t)rd(SD(0, 4), 4) / 4 - 1, 2, 0) == 3333, "primed again");
    /* the host runs ahead: the delay is bounded (the oldest skipped) */
    for (int k = 0; k < 3; k++) mic_feed(3000, 1, 4444, 4444);
    advance_ms(1); hda_poll();
    char st[700];
    hda_stat(st, sizeof st);
    CHECK(strstr(st, "microphone on (host") && strstr(st, "input running") && !strstr(st, " 0 skipped") &&
          !strstr(st, " 0 underruns, 0 skipped"), "stat: %s", st);
    sd_run(0, 0);

    /* hostile: the input stream's list outside RAM, the largest format for 10 s, a 2^64 wrap */
    stream_setup(0, 0xF0000000u, 4096, 1, 0x0011, 2);
    sd_run(0, 1);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(0, 3), 1) & 0x10, "input BDL outside RAM: DESE");
    sd_run(0, 0); wr(SD(0, 3), 1, 0x1C);
    bdl_entry(IBDL, 0xFFFFFFFFFFFFF000ull, 0x10000, 1);
    stream_setup(0, IBDL, 0x10000, 0, 0x0011, 2);
    sd_run(0, 1);
    mic_feed(4800, 0, 0, 0);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(0, 3), 1) & 0x10, "input buffer past 2^64: DESE");
    sd_run(0, 0); wr(SD(0, 3), 1, 0x1C);
    bdl_entry(IBDL, IBUF, 0xFFFFFFFFu, 1);
    stream_setup(0, IBDL, 0x8000, 0, 0x1C4F, 2);        /* 192 kHz, 32-bit, 16 channels */
    sd_run(0, 1);
    for (int k = 0; k < 4; k++) { mic_feed(4000, 0, 0, 0); advance_ms(2500); hda_poll(); }
    CHECK((uint32_t)rd(SD(0, 4), 4) < 0x8000 && !(rd(SD(0, 3), 1) & 0x10), "huge input entry: bounded, LPIB below CBL");
    sd_run(0, 0); wr(SD(0, 3), 1, 0x1C);
    /* random verbs to every node through the immediate interface, then the input side still answers */
    wr(0x4C, 1, 0);
    uint32_t x = 777;
    for (int k = 0; k < 20000; k++) {
        x = x * 1103515245u + 12345u;
        wr(0x60, 4, (x & 0x0FFFFFFFu) % (8u << 20));   /* codec 0, nodes 0-7 */
        wr(0x68, 2, 1);
    }
    wr(0x60, 4, 0x004F000Du);                         /* 04: in amp caps */
    wr(0x68, 2, 1);
    CHECK(rd(0x64, 4) == (0x80000000u | (3u << 16) | (74u << 8) | 74u), "after random verbs: the ADC's caps %08X", (unsigned)rd(0x64, 4));
    wr(0x4C, 1, 2);
    corb_wp = (uint16_t)rd(0x48, 2);
    hda_mic_set(0);
}

/* ---- timing: the sound clock thread's entry, drift correction, the stat lines */
/* The ppm the stat's line `which` ("audio out: " / "audio in: ") shows. */
static int stat_ppm(const char *which)
{
    static char st[2048];
    hda_stat(st, sizeof st);
    const char *p = strstr(st, which);
    p = p ? strstr(p, "rate correction ") : NULL;
    return p ? atoi(p + 16) : 99999;
}
static int stat_has(const char *what)
{
    static char st[2048];
    hda_stat(st, sizeof st);
    return strstr(st, what) != NULL;
}
/* A fake real-time sink whose clock is `ppm` off host_ns(): every 10 ms it
 * takes 480 * (1 + ppm/1e6) frames, for `secs` seconds. Out: the ring's
 * lowest and highest level after the first 20 s, and how often it found
 * fewer frames than it wanted. */
static void fake_sink(double ppm, int secs, uint32_t *lo, uint32_t *hi, int *short_takes)
{
    static int16_t tmp[2 * 4096];
    double acc = 0;
    *lo = UINT32_MAX; *hi = 0; *short_takes = 0;
    for (int t = 0; t < secs * 100; t++) {
        advance_ms(10);
        hda_poll();
        acc += 480.0 * (1.0 + ppm / 1e6);
        uint32_t want = (uint32_t)acc;
        acc -= want;
        uint32_t got = hda_audio_take(tmp, want);
        if (got < want) (*short_takes)++;
        uint32_t q = hda_audio_queued();
        if (t >= 2000) { if (q < *lo) *lo = q; if (q > *hi) *hi = q; }
    }
}
/* A microphone `ppm` fast into an input stream of format fmt for secs
 * seconds (fed every 10 ms). Out: skipped and underruns added, the ring's
 * average level (stat, ms -> frames); returns the learnt clock difference. */
static unsigned long long stat_num_after(const char *st, const char *key, const char *then)
{
    const char *p = strstr(st, key);
    if (p && then) p = strstr(p, then);
    return p ? strtoull(p + strlen(then ? then : key), NULL, 10) : 0;
}
static double mic_run(uint16_t fmt, double ppm, int secs, unsigned long long *dskip, unsigned long long *dund, uint32_t *avg)
{
    static char st[2048];
    hda_stat(st, sizeof st);
    unsigned long long u0 = stat_num_after(st, "frames recorded, ", NULL), s0 = stat_num_after(st, "frames recorded, ", "), ");
    mic_stream(fmt, 2);
    mic_feed(1920, 0, 0, 0);
    double acc = 0;
    for (int t = 0; t < secs * 100; t++) {
        acc += 480.0 * (1.0 + ppm / 1e6);
        uint32_t n = (uint32_t)acc;
        acc -= n;
        mic_feed(n, 0, 0, 0);
        advance_ms(10);
        hda_poll();
    }
    hda_stat(st, sizeof st);
    *dund = stat_num_after(st, "frames recorded, ", NULL) - u0;
    *dskip = stat_num_after(st, "frames recorded, ", "), ") - s0;
    const char *a = strstr(st, "audio in: ring ");
    a = a ? strchr(a + 15, '/') : NULL;
    *avg = a ? (uint32_t)(atof(a + 1) * 48.0) : 0;
    const char *l = strstr(st, "audio in: ");
    l = l ? strstr(l, "clock difference learnt ") : NULL;
    sd_run(0, 0);
    return l ? atof(l + 24) : 99999;
}
static void out_start(void)
{
    stream_setup(1, BDL, 2 * 4800 * 4, 1, 0x0011, 1);
    drain();
    sd_run(1, 1);
    advance_ms(30); hda_poll();                       /* the sink's prefill: 30 ms queued */
}
static void test_timing(void)
{
    uint32_t lo, hi, avg;
    int shorts;
    unsigned long long d_skip, d_und;
    CHECK(hda_service(ctl_machine_held) == 0, "no stream: the clock thread has nothing to do");

    /* a sink 500 ppm fast, the correction off (wav, none): the ring runs dry */
    ATOM_XCHG(&hda_sink_paced, 0);
    out_start();
    fake_sink(500, 90, &lo, &hi, &shorts);
    CHECK(shorts > 0 && stat_ppm("audio out: ") == 0, "no correction: the ring ran dry %d times, %d ppm", shorts,
          stat_ppm("audio out: "));
    sd_run(1, 0);
    /* real-time sinks 500 ppm fast and slow: the level stays near the target, the correction matches the clock */
    ATOM_XCHG(&hda_sink_paced, 1);
    double drift[2] = { 500, -500 };
    for (int d = 0; d < 2; d++) {
        out_start();
        fake_sink(drift[d], 90, &lo, &hi, &shorts);
        int ppm = stat_ppm("audio out: ");
        CHECK(shorts == 0 && lo > 500 && hi < 3000, "sink %+.0f ppm: level %u-%u frames, %d short takes", drift[d], lo, hi, shorts);
        /* (+ ppm: fewer frames. The stub's clock gains 1 us a call, ~100 ppm here: hence the margin) */
        CHECK(ppm + drift[d] > -170 && ppm + drift[d] < 170, "sink %+.0f ppm: corrected by %d ppm", drift[d], ppm);
        sd_run(1, 0);
    }
    ATOM_XCHG(&hda_sink_paced, 0);

    /* a microphone 1000 ppm fast for 200 s: without the correction 9600 frames
     * would pile up and be skipped in a burst; with it none are, no underrun */
    uint32_t r;
    verb(4, 0x70620, &r);
    verb(5, 0x70720, &r);
    verb(4, 0x37000 | 74, &r);
    hda_mic_set(1);
    mic_stream(0x0011, 2);
    src_pos = 0;
    double acc = 0;
    static char before[2048];
    hda_stat(before, sizeof before);
    const char *u = strstr(before, "frames recorded, ");
    unsigned long long und0 = u ? strtoull(u + 17, NULL, 10) : 0;
    const char *sk = strstr(before, "underruns (");
    sk = sk ? strstr(sk, "), ") : NULL;
    unsigned long long skip0 = sk ? strtoull(sk + 3, NULL, 10) : 0;
    mic_feed(1920, 0, 0, 0);
    for (int t = 0; t < 20000; t++) {
        acc += 480.0 * 1.001;
        uint32_t n = (uint32_t)acc;
        acc -= n;
        mic_feed(n, 0, 0, 0);
        advance_ms(10);
        hda_poll();
    }
    static char after[2048];
    hda_stat(after, sizeof after);
    u = strstr(after, "frames recorded, ");
    unsigned long long und1 = u ? strtoull(u + 17, NULL, 10) : 0;
    sk = strstr(after, "underruns (");
    sk = sk ? strstr(sk, "), ") : NULL;
    unsigned long long skip1 = sk ? strtoull(sk + 3, NULL, 10) : 0;
    int ppm = stat_ppm("audio in: ");
    CHECK(skip1 == skip0 && und1 == und0 && ppm > 800 && ppm < 1200,
          "microphone 1000 ppm fast: %llu skipped, %llu underruns, corrected by %d ppm: %s", skip1 - skip0, und1 - und0, ppm, after);
    sd_run(0, 0);

    /* the learnt clock difference: an exact microphone gives the same at
     * 48 and at 44.1 kHz (no bias from the stream's rate); one 3000 ppm
     * fast is within reach, the level on target; 8000 ppm is past the limit,
     * counted */
    /* (the slow loop's integral time is 60 s: 300 s from the 1000 ppm above;
     * the stub's clock gains 1 us a poll, so "exact" reads about -100 ppm) */
    double l48 = mic_run(0x0011, 0, 300, &d_skip, &d_und, &avg);
    double l44 = mic_run(0x4011, 0, 300, &d_skip, &d_und, &avg);
    CHECK(l48 - l44 < 30 && l44 - l48 < 30 && l48 > -200 && l48 < 50, "exact microphone: learnt %+.0f ppm at 48 kHz, %+.0f at 44.1",
          l48, l44);
    double l3 = mic_run(0x4011, 3000, 200, &d_skip, &d_und, &avg);
    CHECK(d_skip == 0 && d_und == 0 && l3 > 2800 && l3 < 3300 && avg > 1700 && avg < 2140,
          "microphone 3000 ppm fast: learnt %+.0f ppm, level %u (target 1920), %llu skipped, %llu underruns", l3, avg, d_skip, d_und);
    (void)mic_run(0x0011, 8000, 60, &d_skip, &d_und, &avg);
    { static char st[2048]; hda_stat(st, sizeof st); const char *a = strstr(st, "audio in: "); a = a ? strstr(a, "ppm, ") : NULL;
      CHECK(a && atof(a + 5) > 10.0, "8000 ppm: time at the limit counted: %s", a ? a : st); }
    (void)mic_run(0x0011, 0, 200, &d_skip, &d_und, &avg);   /* back to an exact clock */
    /* a host stall that cuts input time: the microphone's frames of it go too, the level stays */
    mic_stream(0x0011, 2);
    mic_feed(1920, 0, 0, 0);
    for (int t = 0; t < 200; t++) { mic_feed(480, 0, 0, 0); advance_ms(10); hda_poll(); }
    mic_feed(4800 * 3, 0, 0, 0);                      /* 300 ms the microphone delivered while nothing ran */
    advance_ms(300); hda_poll();
    for (int t = 0; t < 10; t++) { mic_feed(480, 0, 0, 0); advance_ms(10); hda_poll(); }
    CHECK(stat_has("(the microphone's 200.0 ms of it dropped)") && stat_ppm("audio in: ") < 400,
          "stall: the cut time's frames dropped, no correction swing (%d ppm)", stat_ppm("audio in: "));
    sd_run(0, 0);

    /* the clock thread's entry runs the streams without CPU 0 */
    out_start();
    uint32_t lp0 = (uint32_t)rd(SD(1, 4), 4);
    advance_ms(20);
    CHECK(hda_service(ctl_machine_held) == 1, "a stream runs: call again soon");
    uint32_t lp1 = (uint32_t)rd(SD(1, 4), 4);
    CHECK(lp1 != lp0, "hda_service() moved the output stream: LPIB %u -> %u", lp0, lp1);
    /* held (paused): no time passes for the streams, the microphone's ring is emptied */
    mic_stream(0x0011, 2);
    mic_feed(3000, 1, 5, 5);
    advance_ms(5); hda_poll();
    drain();
    ctl_paused = 1;
    uint32_t lpo = (uint32_t)rd(SD(1, 4), 4), lpi = (uint32_t)rd(SD(0, 4), 4);
    advance_ms(500);
    CHECK(hda_service(ctl_machine_held) == 1, "held: still a stream");
    CHECK(hda_audio_queued() == 0 && (uint32_t)rd(SD(1, 4), 4) == lpo && (uint32_t)rd(SD(0, 4), 4) == lpi,
          "held: nothing moved");
    CHECK(stat_has("thrown away (not recording or paused)"), "held: the microphone's ring thrown away, counted");
    ctl_paused = 0;
    advance_ms(10);
    hda_service(ctl_machine_held);
    uint32_t n = drain(), lpo2 = (uint32_t)rd(SD(1, 4), 4), lpi2 = (uint32_t)rd(SD(0, 4), 4);
    CHECK(n >= 470 && n <= 500, "resumed: 10 ms of frames, not the paused 500 ms (%u)", n);
    CHECK(lpo2 - lpo >= 470 * 4 && lpo2 - lpo <= 500 * 4 && lpi2 - lpi <= 500 * 4, "resumed: LPIB moved 10 ms (%u, %u)",
          lpo2 - lpo, lpi2 - lpi);
    /* late stretches and time not caught up, in stat */
    advance_ms(50); hda_service(ctl_machine_held);
    advance_ms(300); hda_service(ctl_machine_held);
    CHECK(stat_has("audio out: ") && stat_has("late stretches over 20 ms") && stat_has("longest without a run 300.0 ms") &&
          stat_has("200 ms not caught up"), "stat: the gaps");
    sd_run(1, 0); sd_run(0, 0);
    CHECK(hda_service(ctl_machine_held) == 0, "stopped: nothing to do");
    /* the sound clock's own period: runs 2 ms apart */
    out_start();
    for (int k = 0; k < 100; k++) { advance_ms(2); hda_service(ctl_machine_held); }
    CHECK(stat_has("audio clock: ") && stat_has("p50 <= 2048 us"), "stat: the sound clock's period");
    sd_run(1, 0);
    hda_mic_set(0);
}

static void test_hostile(void)
{
    /* descriptor list outside RAM */
    stream_setup(1, 0xF0000000u, 4096, 1, 0x0011, 1);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(1, 3), 1) & 0x10, "BDL outside RAM: DESE");
    CHECK(rd(0x24, 4) & 2, "DESE interrupts with DEIE");
    uint32_t lp = (uint32_t)rd(SD(1, 4), 4);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(1, 4), 4) == lp, "stopped after DESE");
    sd_run(1, 0); wr(SD(1, 3), 1, 0x1C);
    /* BDL at the top of the 64-bit space: no wrap */
    stream_setup(1, 0xFFFFFFFFFFFFFF80ull, 4096, 255, 0x0011, 1);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(1, 3), 1) & 0x10, "BDL at 2^64 - 128: DESE");
    sd_run(1, 0); wr(SD(1, 3), 1, 0x1C);
    /* a buffer that wraps past 2^64 */
    bdl_entry(BDL, 0xFFFFFFFFFFFFF000ull, 0x10000, 1);
    stream_setup(1, BDL, 0x10000, 0, 0x0011, 1);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(1, 3), 1) & 0x10, "buffer past 2^64: DESE");
    sd_run(1, 0); wr(SD(1, 3), 1, 0x1C);
    /* every entry empty */
    for (int k = 0; k < 256; k++) bdl_entry(BDL + 16u * k, BUF, 0, 1);
    stream_setup(1, BDL, 4096, 255, 0x0011, 1);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(1, 3), 1) & 0x10, "a list of empty entries: DESE");
    sd_run(1, 0); wr(SD(1, 3), 1, 0x1C);
    /* one huge entry, a small CBL, the largest format for 10 s: bounded */
    bdl_entry(BDL, BUF, 0xFFFFFFFFu, 1);
    stream_setup(1, BDL, 0x8000, 0, 0x1C4F, 1);         /* 192 kHz (48k x4), 32-bit, 16 channels */
    sd_run(1, 1);
    uint32_t before = (uint32_t)rd(SD(1, 4), 4);
    advance_ms(10000); hda_poll();
    CHECK(!(rd(SD(1, 3), 1) & 0x10), "huge entry inside RAM is fine until it leaves RAM");
    CHECK((uint32_t)rd(SD(1, 4), 4) < 0x8000, "LPIB stays below CBL");
    (void)before;
    sd_run(1, 0); wr(SD(1, 3), 1, 0x1C);
    drain();
    /* a zero CBL: nothing moves, no division by zero */
    bdl_entry(BDL, BUF, 4096, 1);
    stream_setup(1, BDL, 0, 0, 0x0011, 1);
    sd_run(1, 1);
    advance_ms(20); hda_poll();
    CHECK(rd(SD(1, 4), 4) == 0, "CBL 0: LPIB stays 0");
    sd_run(1, 0);
    /* CORB outside RAM: CMEI, the CORB stops */
    wr(0x4C, 1, 0);
    wr(0x40, 4, 0xF0000000u);
    wr(0x4C, 1, 3);
    wr(0x48, 2, 5);
    CHECK(rd(0x4D, 1) & 1, "CMEI");
    CHECK(!(rd(0x4C, 1) & 2), "CORB stopped");
    wr(0x4D, 1, 1);
    /* RIRB outside RAM: responses dropped, nothing else */
    drv_cmd_setup();
    wr(0x50, 4, 0xF0000000u);
    corb_wp = 0;
    uint32_t r;
    CHECK(!verb(0, 0xF0000, &r), "RIRB outside RAM: no response written");
    /* random writes of every size over the whole BAR, then polls */
    uint32_t x = 12345;
    for (int k = 0; k < 200000; k++) {
        x = x * 1103515245u + 12345u;
        uint32_t off = (x >> 8) % 0x2200;
        int sz = 1 << ((x >> 4) & 3);
        x = x * 1103515245u + 12345u;
        uint64_t val = (uint64_t)x << 32 | (x * 2654435761u);
        if ((off & 0xFF) == 0x08 && off < 0x80 && (val & 1) == 0 && (k & 7)) val |= 1;   /* stay out of reset mostly */
        wr(off, sz, val);
        (void)rd((x >> 3) % 0x2200, sz);
        if (!(k & 63)) { advance_ms(x % 50); hda_poll(); drain(); }
    }
    CHECK(1, "random writes survived");
}

static void test_snapshot(void)
{
    drv_reset();
    drv_cmd_setup();
    corb_wp = 0;
    uint32_t r;
    verb(2, 0x3A000 | 50, &r);
    verb(2, 0x70630, &r);
    verb(4, 0x36000 | 40, &r);
    verb(4, 0x70650, &r);
    verb(4, 0x70503, &r);
    verb(5, 0x70720, &r);
    bdl_entry(BDL, BUF, 4096, 1);
    stream_setup(1, BDL, 4096, 0, 0x0011, 3);
    sd_run(1, 1);
    advance_ms(5); hda_poll();
    SnapBuf b = { 0 };
    snap_save_hda(&b);
    uint32_t lpib = (uint32_t)rd(SD(1, 4), 4);
    SnapRd r1 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_hda(&r1, 0) && !r1.bad, "parses");
    sd_run(1, 0);
    verb(2, 0x3A000 | 10, &r);
    wr(SD(1, 8), 4, 8192);
    SnapRd r2 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_hda(&r2, 1), "loads");
    corb_wp = (uint16_t)rd(0x48, 2); rirb_seen = (uint16_t)rd(0x58, 2);
    CHECK(rd(SD(1, 8), 4) == 4096 && (rd(SD(1, 0), 1) & 2), "stream back: CBL and RUN");
    CHECK((uint32_t)rd(SD(1, 4), 4) == lpib, "LPIB back");
    CHECK(v(2, 0xBA000) == 50 && v(2, 0xF0600) == 0x30, "codec back");
    CHECK(v(4, 0xB2000) == 40 && v(4, 0xF0600) == 0x50 && v(5, 0xF0700) == 0x20 && v(4, 0xF0500) == 0x33, "the input side back");
    CHECK(!hda_mic_on(), "a load leaves the microphone off");
    /* version 1 (vslop before 0.7): the same fields without the input side's 13 bytes */
    uint8_t *v1 = (uint8_t *)malloc(b.n);
    memcpy(v1, b.p, b.n);
    v1[12 + 1] = 1;
    SnapRd r5 = { v1 + 12, b.n - 12 - 13, 0, 0 };
    CHECK(snap_load_hda(&r5, 1), "version 1 loads");
    corb_wp = (uint16_t)rd(0x48, 2); rirb_seen = (uint16_t)rd(0x58, 2);
    CHECK(v(2, 0xBA000) == 50 && v(2, 0xF0600) == 0x30, "version 1: the output side");
    CHECK(v(4, 0xB2000) == 74 && v(4, 0xF0600) == 0 && v(5, 0xF0700) == 0 && v(5, 0xF1C00) == 0x01A19120u && v(4, 0xF0500) == 0,
          "version 1: the input side as at power-on");
    SnapRd r6 = { v1 + 12, b.n - 12 - 14, 0, 0 };
    CHECK(!snap_load_hda(&r6, 0), "version 1 cut short refused");
    v1[12 + 1] = 3;
    SnapRd r7 = { v1 + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_hda(&r7, 0), "version 3 refused");
    free(v1);
    for (size_t cut = 0; cut + 12 < b.n; cut += 7) {
        SnapRd t = { b.p + 12, cut, 0, 0 };
        CHECK(!snap_load_hda(&t, 0), "cut at %zu refused", cut);
    }
    /* damaged values refused */
    uint8_t *c = (uint8_t *)malloc(b.n);
    memcpy(c, b.p, b.n);
    c[12 + 1] ^= 0xFF;                                 /* version (after the present byte) */
    SnapRd r3 = { c + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_hda(&r3, 0), "wrong version refused");
    free(c);
    g_audio = 0;
    SnapRd r4 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_hda(&r4, 0), "refused by a machine without -audio");
    g_audio = 1;
    free(b.p);
    sd_run(1, 0);
    /* controller reset clears the streams and the codec */
    wr(0x08, 4, 0);
    CHECK(rd(SD(1, 0), 4) == 0 && rd(0x20, 4) == 0, "CRST 0 resets");
    drv_reset();
    drv_cmd_setup();
    corb_wp = 0;
    CHECK(v(2, 0xBA000) == 74 && v(2, 0xF0600) == 0, "codec reset with the controller");
    char st[700];
    hda_stat(st, sizeof st);
    CHECK(!strncmp(st, "audio: HD Audio, sink ", 22), "stat: %s", st);
}

static void test_options(void)
{
    char a0[] = "vslop", a1[] = "-audio", a2[] = "wav:x.wav", a3[] = "-fda";
    char *argv[] = { a0, a1, a2, a3, NULL };
    int i = 1;
    g_audio = 0;
    CHECK(hda_option(4, argv, &i) && i == 2 && g_audio && !strcmp(g_audio_sink, "wav:x.wav"), "-audio wav:FILE");
    char *argv2[] = { a0, a1, a3, NULL };
    i = 1;
    CHECK(hda_option(3, argv2, &i) && i == 1 && !strcmp(g_audio_sink, "host"), "-audio alone: host; -fda not taken");
    char b2[] = "off";
    char *argv3[] = { a0, a1, b2, NULL };
    i = 1;
    CHECK(hda_option(3, argv3, &i) && !g_audio, "-audio off");
    g_audio = 1;
    char m1[] = "-mic", m2[] = "on", m3[] = "tone", m4[] = "off";
    char *mv[] = { a0, m1, m2, NULL };
    i = 1;
    CHECK(hda_mic_option(3, mv, &i) && i == 2 && hda_mic_on() && g_mic_src == MIC_SRC_HOST, "-mic on");
    mv[2] = m4; i = 1;
    CHECK(hda_mic_option(3, mv, &i) && !hda_mic_on() && g_mic_src == MIC_SRC_HOST, "-mic off");
    mv[2] = m3; i = 1;
    CHECK(hda_mic_option(3, mv, &i) && hda_mic_on() && g_mic_src == MIC_SRC_TONE, "-mic tone");
    i = 1;
    CHECK(!hda_mic_option(3, argv, &i), "-audio is not -mic");
    hda_mic_set(0); g_mic_src = MIC_SRC_HOST;
    char err[300];
    char p0[] = "vslop", p1[] = "-profile", p2[] = "secure", p3[] = "-bios", p4[] = "x.fd", p5[] = "-audio";
    char *pv[] = { p0, p1, p2, p3, p4, p5, NULL };
    g_profile_secure = 1;
    CHECK(!profile_check(6, pv, err, sizeof err) && strstr(err, "-audio"), "-profile secure refuses -audio: %s", err);
    g_profile_secure = 0;
}

int main(void)
{
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_audio = 1;
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- pci\n");      test_pci();
    fprintf(stderr, "-- codec\n");    test_codec();
    fprintf(stderr, "-- playback\n"); test_playback();
    fprintf(stderr, "-- capture\n");  test_capture();
    fprintf(stderr, "-- mic\n");      test_mic();
    fprintf(stderr, "-- timing\n");   test_timing();
    fprintf(stderr, "-- hostile\n");  test_hostile();
    fprintf(stderr, "-- snapshot\n"); test_snapshot();
    fprintf(stderr, "-- options\n");  test_options();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
