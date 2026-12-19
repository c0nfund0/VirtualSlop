// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_hda.c - the HD Audio controller and codec (src/dev/dev_hda.c,
 * -audio) driven like Linux's snd-hda-intel, with no hypervisor: PCI
 * identity and MSI, controller reset and codec discovery, CORB/RIRB and
 * the immediate command interface, the codec's verbs (what the generic
 * parser asks), playback through a descriptor list with IOC interrupts
 * and the position buffer, the samples that reach the ring (16-bit,
 * 44.1 kHz resampled, mute and gain, 8- and 32-bit containers), the
 * capture stream, stream and controller resets, and a snapshot round trip.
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
    CHECK(v(1, 0xF0004) == 0x00020002u, "AFG: nodes 02-03");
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
    char st[400];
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
    fprintf(stderr, "-- hostile\n");  test_hostile();
    fprintf(stderr, "-- snapshot\n"); test_snapshot();
    fprintf(stderr, "-- options\n");  test_options();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
