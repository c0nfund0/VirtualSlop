// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_hda.c - libFuzzer harness for the HD Audio controller and codec
 * (-audio: src/dev/dev_hda.c), on the machine model with no hypervisor
 * (tests/control_stub.h).
 *
 * Each input starts from a PCI reset (the controller in reset), then runs
 * operations:
 *
 *   0  BAR0 write: u16 offset (below 2200h, the aliases included), u8 size, u64 value
 *   1  BAR0 read: u16 offset, u8 size
 *   2  driver set-up: out of reset, CORB/RIRB/position buffer in RAM,
 *      both streams on descriptor lists in RAM (u8: stream tag, u16 format)
 *   3  a descriptor list entry: u8 stream, u8 index, u64 address (inside
 *      RAM + 64 KB, or anywhere with the top bit of the index), u32 length, u8 IOC
 *   4  a codec command into the CORB and CORBWP moved: u32 command
 *   5  time passes: u16 ms, then the poll (hda_poll)
 *   6  PCI configuration write: u8 offset, u8 size, u32 value
 *   7  snapshot of the section, loaded back (check pass, then applied)
 *   8  the host sink takes u16 frames
 *   9  a stream started or stopped: u8 stream, u8 control byte
 *  10  the microphone: u8 (bit 0: on), u16 frames the capture thread puts
 *      (their samples from the input, zero past its end)
 */
#include "../control_stub.h"

#define F_CORB 0x100000u
#define F_RIRB 0x101000u
#define F_DPB  0x102000u
#define F_BDL  0x103000u      /* stream i's list at F_BDL + 0x1000 * i */
#define F_BUF  0x110000u

static uint64_t bar;
static uint16_t corb_wp;
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)0x1B << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)0x1B << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void w(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }

static const uint8_t *p, *end;
static int more(size_t n) { return (size_t)(end - p) >= n; }
static uint8_t g8(void) { return more(1) ? *p++ : 0; }
static uint16_t g16(void) { uint16_t v = 0; if (more(2)) { memcpy(&v, p, 2); p += 2; } return v; }
static uint32_t g32(void) { uint32_t v = 0; if (more(4)) { memcpy(&v, p, 4); p += 4; } return v; }
static uint64_t g64(void) { uint64_t v = 0; if (more(8)) { memcpy(&v, p, 8); p += 8; } return v; }

static void setup(uint8_t tag, uint16_t fmt)
{
    w(0x08, 4, 0); w(0x08, 4, 1);
    w(0x4C, 1, 0); w(0x5C, 1, 0);
    w(0x40, 4, F_CORB); w(0x44, 4, 0); w(0x48, 2, 0); w(0x4A, 2, 0x8000); w(0x4A, 2, 0);
    w(0x50, 4, F_RIRB); w(0x54, 4, 0); w(0x58, 2, 0x8000); w(0x5A, 2, 1); w(0x5C, 1, 3); w(0x4C, 1, 2);
    w(0x70, 4, F_DPB | 1); w(0x74, 4, 0);
    w(0x20, 4, 0xC0000003u);
    corb_wp = 0;
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t sd = 0x80 + 0x20 * i;
        w(sd, 1, 1); w(sd, 1, 0);
        w(sd + 0x18, 4, F_BDL + 0x1000 * i); w(sd + 0x1C, 4, 0);
        w(sd + 0x08, 4, 0x4000); w(sd + 0x0C, 2, 1); w(sd + 0x12, 2, fmt);
        w(sd + 0x02, 1, (uint64_t)(tag & 0xF0));
        for (uint32_t k = 0; k < 2; k++) {
            uint8_t e[16] = { 0 };
            uint64_t a = F_BUF + 0x8000 * i + 0x2000 * k;
            uint32_t l = 0x2000, f = 1;
            memcpy(e, &a, 8); memcpy(e + 8, &l, 4); memcpy(e + 12, &f, 4);
            gpa_write(F_BDL + 0x1000 * i + 16 * k, e, 16);
        }
    }
    /* the DAC on tag 1, pin out, 0 dB, format; the ADC on tag 1, the mic pin's input, 0 dB, format */
    static const uint32_t cmds[] = { 0x00270610, 0x00370740, 0x0023B04A, 0x00220011, 0x00470610, 0x00570720, 0x0043704A, 0x00420011 };
    for (size_t k = 0; k < sizeof cmds / sizeof cmds[0]; k++) {
        corb_wp = (uint16_t)((corb_wp + 1) & 0xFF);
        uint32_t c = cmds[k];
        if (k == 0 || k == 4) c = (c & ~0xF0u) | (tag & 0xF0u);
        gpa_write(F_CORB + 4u * corb_wp, &c, 4);
        w(0x48, 2, corb_wp);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    static int16_t sink[2 * 4096], mic[2 * 4096];
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        g_audio = 1;
        legacy_devices_register();
        inited = 1;
    }
    pci_reset();
    pci_bios_place();
    hda_mic_set(0);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    p = data; end = data + size;
    for (int ops = 0; ops < 256 && more(1); ops++) {
        switch (g8() % 11) {
        case 0: { uint32_t off = g16() % 0x2200u; int sz = 1 << (g8() & 3); w(off, sz, g64()); break; }
        case 1: { uint32_t off = g16() % 0x2200u; int sz = 1 << (g8() & 3); (void)mmio_read(bar + off, sz); break; }
        case 2: { uint8_t t = g8(); setup(t, g16()); break; }
        case 3: {
            uint8_t s = g8() & 1, i = g8();
            uint64_t a = g64();
            uint32_t l = g32();
            uint8_t e[16] = { 0 };
            if (!(i & 0x80)) { a %= (uint64_t)ram_size + 0x10000; l %= 0x40000; }
            uint32_t f = g8() & 1;
            memcpy(e, &a, 8); memcpy(e + 8, &l, 4); memcpy(e + 12, &f, 4);
            gpa_write(F_BDL + 0x1000u * s + 16u * (i & 0x7Fu), e, 16);
            break; }
        case 4: {
            corb_wp = (uint16_t)((corb_wp + 1) & 0xFF);
            uint32_t c = g32();
            gpa_write(F_CORB + 4u * corb_wp, &c, 4);
            w(0x48, 2, corb_wp);
            break; }
        case 5: stub_now += (uint64_t)(g16() % 2000) * 1000000ull; hda_poll(); break;
        case 6: { uint8_t off = g8(); int sz = 1 << (g8() % 3); cfg_wr(off, sz, g32());
            bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32; break; }
        case 7: {
            SnapBuf b = { 0 };
            snap_save_hda(&b);
            if (b.n > 12) {
                SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
                if (snap_load_hda(&r, 0)) { SnapRd r2 = { b.p + 12, b.n - 12, 0, 0 }; snap_load_hda(&r2, 1); }
            }
            free(b.p);
            break; }
        case 8: { uint32_t n = g16() % 4096u; (void)hda_audio_take(sink, n); break; }
        case 9: { uint32_t s = g8() & 1; w(0x80 + 0x20 * s, 1, g8()); break; }
        case 10: {
            hda_mic_set(g8() & 1);
            uint32_t n = g16() % 4096u;
            memset(mic, 0, sizeof mic);
            size_t have = (size_t)(end - p) < 4u * n ? (size_t)(end - p) : 4u * n;
            memcpy(mic, p, have);
            p += have;
            (void)hda_mic_put(mic, n);
            break; }
        }
    }
    stub_now += 50000000ull;
    hda_poll();
    while (hda_audio_take(sink, 4096)) {}
    return 0;
}
