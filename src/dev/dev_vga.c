/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_vga.c - see dev_vga.h. */
#include "dev/dev_vga.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "bios/bios_video.h"
#include "bios/bios_disk.h"

#define DISPI_GETCAPS    0x02
#define DISPI_8BIT_DAC   0x20
#define DISPI_NOCLEARMEM 0x80
#define DISPI_MAX_XRES   16000
#define DISPI_MAX_YRES   12000

struct vga_state vga;

/* Set by dev_virtio_gpu.h for -vga virtio: called when the function is made
 * (at every reset) and after every configuration write. */
void (*vga_pci_hook)(PciFn *f);
void (*vga_cfg_hook)(PciFn *f);

static int vga_bytespp(int bpp) { return bpp == 15 ? 2 : bpp / 8; }

/* Make the registers describe a mode that fits, as QEMU does. */
static void dispi_fixup(void)
{
    uint16_t *r = vga.reg;
    if (!(r[DISPI_ENABLE] & DISPI_ENABLED)) return;
    switch (r[DISPI_BPP]) { case 8: case 15: case 16: case 24: case 32: break; default: r[DISPI_BPP] = 8; }
    int bpp = r[DISPI_BPP];
    r[DISPI_XRES] &= (uint16_t)~7u;
    if (!r[DISPI_XRES]) r[DISPI_XRES] = 8;
    if (r[DISPI_XRES] > DISPI_MAX_XRES) r[DISPI_XRES] = DISPI_MAX_XRES;
    r[DISPI_VIRT_WIDTH] &= (uint16_t)~7u;
    if (r[DISPI_VIRT_WIDTH] > DISPI_MAX_XRES) r[DISPI_VIRT_WIDTH] = DISPI_MAX_XRES;
    if (r[DISPI_VIRT_WIDTH] < r[DISPI_XRES]) r[DISPI_VIRT_WIDTH] = r[DISPI_XRES];
    uint32_t line = (uint32_t)r[DISPI_VIRT_WIDTH] * (uint32_t)vga_bytespp(bpp);
    uint32_t maxy = VGA_FB_SIZE / line;
    if (!r[DISPI_YRES]) r[DISPI_YRES] = 1;
    if (r[DISPI_YRES] > DISPI_MAX_YRES) r[DISPI_YRES] = DISPI_MAX_YRES;
    if (r[DISPI_YRES] > maxy) {   /* does not fit: fall back to 640x480 */
        r[DISPI_VIRT_WIDTH] = r[DISPI_XRES] = 640; r[DISPI_YRES] = 480;
        line = 640u * (uint32_t)vga_bytespp(bpp);
        maxy = VGA_FB_SIZE / line;
    }
    uint32_t off = (uint32_t)r[DISPI_X_OFFSET] * (uint32_t)vga_bytespp(bpp) + (uint32_t)r[DISPI_Y_OFFSET] * line;
    if (r[DISPI_X_OFFSET] > DISPI_MAX_XRES || off + r[DISPI_YRES] * line > VGA_FB_SIZE) {
        r[DISPI_X_OFFSET] = 0;
        off = (uint32_t)r[DISPI_Y_OFFSET] * line;
        if (off + r[DISPI_YRES] * line > VGA_FB_SIZE) r[DISPI_Y_OFFSET] = 0;
    }
    r[DISPI_VIRT_HEIGHT] = (uint16_t)(maxy > 0xFFFF ? 0xFFFF : maxy);
}

static uint16_t dispi_read(uint16_t i)
{
    if (i == DISPI_VIDEO_MEMORY_64K) return (uint16_t)(VGA_FB_SIZE >> 16);
    if (i >= DISPI_NREGS) return 0;
    if (vga.reg[DISPI_ENABLE] & DISPI_GETCAPS) {   /* capabilities instead of the mode */
        if (i == DISPI_XRES) return DISPI_MAX_XRES;
        if (i == DISPI_YRES) return DISPI_MAX_YRES;
        if (i == DISPI_BPP) return 32;
    }
    return vga.reg[i];
}

static void dispi_write(uint16_t i, uint16_t v)
{
    uint16_t *r = vga.reg;
    switch (i) {
    case DISPI_ID: if (v >= 0xB0C0 && v <= 0xB0C5) r[i] = v; return;
    case DISPI_XRES: case DISPI_YRES: case DISPI_BPP: case DISPI_VIRT_WIDTH:
    case DISPI_X_OFFSET: case DISPI_Y_OFFSET: case DISPI_BANK:
        r[i] = v; dispi_fixup(); return;
    case DISPI_ENABLE:
        if ((v & DISPI_ENABLED) && !(r[DISPI_ENABLE] & DISPI_ENABLED)) {
            r[DISPI_VIRT_WIDTH] = r[DISPI_XRES];
            r[DISPI_X_OFFSET] = r[DISPI_Y_OFFSET] = 0;
            r[DISPI_ENABLE] = v;
            dispi_fixup();
            if (!(v & DISPI_NOCLEARMEM) && vga.fb)
                memset(vga.fb, 0, (size_t)r[DISPI_YRES] * r[DISPI_VIRT_WIDTH] * (size_t)vga_bytespp(r[DISPI_BPP]));
        }
        r[DISPI_ENABLE] = v;
        dispi_fixup();
        return;
    default: return;   /* VIRT_HEIGHT and VIDEO_MEMORY_64K are read-only */
    }
}

/* ---- the VGA's own ports, 3C0h-3CFh (3D4h/3D5h/3DAh are the video section's) */
static uint8_t vga_port_in(uint16_t port)
{
    switch (port) {
    case 0x3C0: return vga.ar_idx;
    case 0x3C1: return vga.ar[vga.ar_idx & 0x1F];
    case 0x3C2: return 0;                       /* input status 0 */
    case 0x3C4: return vga.seq_idx;
    case 0x3C5: return vga.seq[vga.seq_idx & 7];
    case 0x3C6: return vga.pel_mask;
    case 0x3C7: return 3;                       /* DAC state: reading */
    case 0x3C8: return vga.dac_w;
    case 0x3C9: {
        uint8_t v = dac[vga.dac_r][vga.dac_c];
        if (vga.reg[DISPI_ENABLE] & DISPI_8BIT_DAC) v = (uint8_t)(v << 2 | v >> 4);
        if (++vga.dac_c == 3) { vga.dac_c = 0; vga.dac_r++; }
        return v; }
    case 0x3CA: return 0;
    case 0x3CC: return vga.misc;
    case 0x3CE: return vga.gr_idx;
    case 0x3CF: return vga.gr[vga.gr_idx & 15];
    case 0x3DA: vga.ar_data = 0; return (uint8_t)crtc_in(NULL, port, 1);   /* also resets 3C0h's flip-flop */
    case 0x3D4: case 0x3D5: return (uint8_t)crtc_in(NULL, port, 1);
    }
    return 0xFF;
}
static void vga_port_out(uint16_t port, uint8_t v)
{
    switch (port) {
    case 0x3C0:   /* index and data alternate */
        if (!vga.ar_data) vga.ar_idx = v;
        else {
            vga.ar[vga.ar_idx & 0x1F] = v;
            if ((vga.ar_idx & 0x1F) < 16) vga.ar_set |= 1;
            else if ((vga.ar_idx & 0x1F) == 0x10) vga.ar_set |= 2;
        }
        vga.ar_data ^= 1;
        return;
    case 0x3C2: vga.misc = v; return;
    case 0x3C4: vga.seq_idx = v; return;
    case 0x3C5: vga.seq[vga.seq_idx & 7] = v; return;
    case 0x3C6: vga.pel_mask = v; return;
    case 0x3C7: vga.dac_r = v; vga.dac_c = 0; return;
    case 0x3C8: vga.dac_w = v; vga.dac_c = 0; return;
    case 0x3C9:
        dac[vga.dac_w][vga.dac_c] = (vga.reg[DISPI_ENABLE] & DISPI_8BIT_DAC) ? (uint8_t)(v >> 2) : (uint8_t)(v & 63);
        if (++vga.dac_c == 3) { vga.dac_c = 0; vga.dac_w++; }
        return;
    case 0x3CE: vga.gr_idx = v; return;
    case 0x3CF: vga.gr[vga.gr_idx & 15] = v; return;
    case 0x3D4: case 0x3D5: crtc_out(NULL, port, 1, v); return;
    }
}
static uint32_t vga_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx;
    uint32_t v = 0;
    for (int i = 0; i < sz; i++) v |= (uint32_t)vga_port_in((uint16_t)(port + i)) << (8 * i);
    return v;
}
static void vga_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    for (int i = 0; i < sz; i++) vga_port_out((uint16_t)(port + i), (uint8_t)(v >> (8 * i)));
}

/* ---- DISPI at ports 1CEh/1CFh (1D0h: the old data port) */
static uint32_t dispi_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx; (void)sz;
    return port == 0x1CE ? vga.idx : dispi_read(vga.idx);
}
static void dispi_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    if (port == 0x1CE) vga.idx = (uint16_t)v; else dispi_write(vga.idx, (uint16_t)v);
}

/* ---- BAR2 */
static uint64_t vga_mmio_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    uint32_t off = (uint32_t)(a - pci_bar_addr(vga.pci, 2)) & (VGA_MMIO_SIZE - 1);
    uint64_t v = 0;
    if (off >= 0x400 && off < 0x420) {
        for (int i = 0; i < sz; i++) v |= (uint64_t)vga_port_in((uint16_t)(0x3C0 + off - 0x400 + i)) << (8 * i);
    } else if (off >= 0x500 && off < 0x500 + 2 * DISPI_NREGS) {
        for (int i = 0; i < sz; i += 2) v |= (uint64_t)dispi_read((uint16_t)((off - 0x500 + i) / 2)) << (8 * i);
        if (off & 1) v >>= 8;
    } else if (off >= 0x600 && off < 0x608) {
        uint64_t q = 8 | (uint64_t)0x1E1E1E1Eu << 32;   /* size; little-endian framebuffer */
        v = q >> (8 * (off - 0x600));
    }
    return sz >= 8 ? v : v & ((1ull << (8 * sz)) - 1);
}
static void vga_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    uint32_t off = (uint32_t)(a - pci_bar_addr(vga.pci, 2)) & (VGA_MMIO_SIZE - 1);
    if (off >= 0x400 && off < 0x420) {
        for (int i = 0; i < sz; i++) vga_port_out((uint16_t)(0x3C0 + off - 0x400 + i), (uint8_t)(v >> (8 * i)));
    } else if (off >= 0x500 && off < 0x500 + 2 * DISPI_NREGS && !(off & 1)) {
        if (sz == 1) return;   /* byte writes to a 16-bit register: ignored */
        for (int i = 0; i < sz; i += 2) dispi_write((uint16_t)((off - 0x500 + i) / 2), (uint16_t)(v >> (8 * i)));
    }
}

/* The framebuffer BAR moved (or decoding changed): map it there, if it is a
 * sensible place (not over RAM, the firmware or the APICs - a BAR can pass
 * through such places while an OS sizes it). */
static void vga_place_fb(uint64_t at)
{
    if (at > UINT64_MAX - VGA_FB_SIZE) at = 0;  /* end must not wrap (second review NEW-4) */
    uint64_t end = at + VGA_FB_SIZE;
    if (at && ((at < ram_size) || (at < 0x100000000ull && end > 0xFEC00000ull) ||
               (ram_high && end > RAM_HIGH_BASE && at < RAM_HIGH_BASE + ram_high) ||
               (gpa_hot.size && end > gpa_hot.base && at < gpa_hot.base + gpa_hot.size)))   /* -mem-max's, there or not */
        at = 0;
    if (at == vga.fb_at) return;
    vga.fb_at = hv_map_ram(VGA_MAP_ID, vga.fb, at, at ? VGA_FB_SIZE : 0) && at ? at : 0;
}
static void vga_cfg_written(PciFn *f)
{
    vga_place_fb(pci_bar_addr(f, 0));
    uint64_t m = pci_bar_addr(f, 2);
    if (m) bus_move_mmio(vga.mmio, m, m + VGA_MMIO_SIZE - 1); else bus_move_mmio(vga.mmio, 1, 0);
    if (vga_cfg_hook) vga_cfg_hook(f);
}

/* Power-on state; called by pci_reset() */
static void vga_pci_add(void)
{
    PciFn *f = pci_fn_new(2, 0, 0x1234, 0x1111, 0x03000002u, 0x00);
    pci_put16(f, 0x2C, 0x1AF4);                /* subsystem: Red Hat, QEMU (as QEMU sets it) */
    pci_put16(f, 0x2E, 0x1100);
    pci_bar_mem(f, 0, VGA_FB_SIZE, 0, 1);
    pci_bar_mem(f, 2, VGA_MMIO_SIZE, 0, 0);
    f->cfg_written = vga_cfg_written;
    vga.pci = f;
    vga_place_fb(0);                           /* unmapped until placed again */
    bus_move_mmio(vga.mmio, 1, 0);
    memset(vga.reg, 0, sizeof vga.reg);
    vga.reg[DISPI_ID] = 0xB0C5;
    vga.reg[DISPI_XRES] = 640; vga.reg[DISPI_YRES] = 480; vga.reg[DISPI_BPP] = 32;
    vga.idx = 0;
    vga.seq_idx = vga.gr_idx = vga.ar_idx = vga.ar_data = vga.ar_set = 0;
    vga.dac_w = vga.dac_r = vga.dac_c = 0;
    vga.pel_mask = 0xFF;
    vga.misc = 0x67;
    if (vga_pci_hook) { vga_pci_hook(f); f->cfg_written = vga_cfg_written; }
}

void vga_register(void)
{
    vga.fb = (uint8_t *)host_ram_alloc(VGA_FB_SIZE);
    vga.mmio = bus_add_mmio(1, 0, vga_mmio_rd, vga_mmio_wr, NULL);
    bus_add_port(0x3C0, 0x3CF, vga_in, vga_out, NULL);
    bus_add_port(0x1CE, 0x1D0, dispi_in, dispi_out, NULL);
    pci_add_device(vga_pci_add);
}

/* ---- for the displays */
/* The mode the screen shows: 1 and its size if the framebuffer (DISPI) is
 * on, else 0. */
int vga_fb_mode(int *w, int *h)
{
    LOCK();   /* (review D25: the registers as one set, not torn by a vCPU's write) */
    int on = (vga.reg[DISPI_ENABLE] & DISPI_ENABLED) != 0;
    if (on) { *w = vga.reg[DISPI_XRES]; *h = vga.reg[DISPI_YRES]; }
    UNLOCK();
    return on;
}
/* Which bytes of the framebuffer the screen shows, for displays that
 * redraw only when the guest changed something (hv dirty-page tracking):
 * the guest address of the framebuffer (0: not mapped), the offset of the
 * first shown byte, bytes per line and lines. *sig changes whenever any
 * mode register does (size, depth, panning), which no dirty page shows.
 * 0 if the framebuffer is off. May run on any thread: it only reads. */
int vga_fb_span(uint64_t *gpa, uint64_t *off, uint32_t *line, int *h, uint32_t *sig)
{
    uint16_t r[DISPI_NREGS];
    LOCK();   /* the registers copied as one set (review D25) */
    memcpy(r, vga.reg, sizeof r);
    *gpa = vga.fb_at;
    UNLOCK();
    if (!(r[DISPI_ENABLE] & DISPI_ENABLED)) return 0;
    uint32_t bp = (uint32_t)vga_bytespp(r[DISPI_BPP]);
    *line = (uint32_t)r[DISPI_VIRT_WIDTH] * bp;
    *off = (uint64_t)r[DISPI_Y_OFFSET] * *line + (uint64_t)r[DISPI_X_OFFSET] * bp;
    *h = r[DISPI_YRES];
    uint32_t x = 2166136261u;   /* FNV-1a over the registers */
    for (int i = 0; i < DISPI_NREGS; i++) x = (x ^ r[i]) * 16777619u;
    *sig = x;
    return 1;
}
/* Draw the framebuffer into out (w * h pixels, 0x00RRGGBB, as vga_fb_mode()
 * gave them). May run on any thread: the registers and the palette are
 * copied under the lock (review D25), the pixels read without it (a guest
 * drawing meanwhile can tear a frame, as on real hardware). */
void vga_fb_render(uint32_t *out, int w, int h)
{
    uint16_t r[DISPI_NREGS];
    uint8_t pal[256][3];
    LOCK();
    memcpy(r, vga.reg, sizeof r);
    if (r[DISPI_BPP] == 8) memcpy(pal, dac, sizeof pal);
    UNLOCK();
    int bpp = r[DISPI_BPP], bp = vga_bytespp(bpp);
    if (bp < 1 || bp > 4 || w > r[DISPI_VIRT_WIDTH] || w > r[DISPI_XRES] || h > r[DISPI_YRES]) {
        memset(out, 0, (size_t)w * (size_t)h * 4);
        return;
    }
    uint32_t line = (uint32_t)r[DISPI_VIRT_WIDTH] * (uint32_t)bp;
    uint32_t start = (uint32_t)r[DISPI_Y_OFFSET] * line + (uint32_t)r[DISPI_X_OFFSET] * (uint32_t)bp;
    for (int y = 0; y < h; y++) {
        uint32_t *o = out + (size_t)y * (size_t)w;
        uint64_t at = start + (uint64_t)y * line;
        if (at + (uint64_t)w * (uint64_t)bp > VGA_FB_SIZE) { memset(o, 0, (size_t)w * 4); continue; }
        const uint8_t *p = vga.fb + at;
        switch (bpp) {
        case 32: for (int x = 0; x < w; x++) o[x] = rd32_p(p + 4 * x) & 0xFFFFFF; break;
        case 24: for (int x = 0; x < w; x++) o[x] = (uint32_t)p[3 * x] | (uint32_t)p[3 * x + 1] << 8 | (uint32_t)p[3 * x + 2] << 16; break;
        case 16: for (int x = 0; x < w; x++) {
                     uint32_t c = rd16_p(p + 2 * x), R = c >> 11, G = (c >> 5) & 63, B = c & 31;
                     o[x] = (R << 3 | R >> 2) << 16 | (G << 2 | G >> 4) << 8 | (B << 3 | B >> 2); }
                 break;
        case 15: for (int x = 0; x < w; x++) {
                     uint32_t c = rd16_p(p + 2 * x), R = (c >> 10) & 31, G = (c >> 5) & 31, B = c & 31;
                     o[x] = (R << 3 | R >> 2) << 16 | (G << 3 | G >> 2) << 8 | (B << 3 | B >> 2); }
                 break;
        default: for (int x = 0; x < w; x++) {
                     const uint8_t *d = pal[p[x]];
                     o[x] = (uint32_t)(d[0] << 2 | d[0] >> 4) << 16 | (uint32_t)(d[1] << 2 | d[1] >> 4) << 8 |
                            (uint32_t)(d[2] << 2 | d[2] >> 4); }
                 break;
        }
    }
}

/* ---- screenshots (-screenshot FILE, the control port's "screen"): the
 * the encoder; dev_display.h draws the picture. */
static uint32_t png_crc(uint32_t c, const uint8_t *p, size_t n)
{
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) {
        uint32_t k = i;
        for (int j = 0; j < 8; j++) k = (k & 1) ? 0xEDB88320u ^ (k >> 1) : k >> 1;
        t[i] = k;
    }
    c = ~c;
    while (n--) c = t[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
static uint8_t *be32_put(uint8_t *o, uint32_t v)
{
    o[0] = (uint8_t)(v >> 24); o[1] = (uint8_t)(v >> 16); o[2] = (uint8_t)(v >> 8); o[3] = (uint8_t)v;
    return o + 4;
}
static uint8_t *png_chunk(uint8_t *o, const char *type, const uint8_t *d, uint32_t n)
{
    o = be32_put(o, n);
    memcpy(o, type, 4);
    if (n) memcpy(o + 4, d, n);
    uint32_t c = png_crc(png_crc(0, (const uint8_t *)type, 4), d, n);
    return be32_put(o + 4 + n, c);
}

/* Pixels as a PNG file image (RGB, 8 bits, no filtering, zlib with stored
 * blocks) or, ppm = 1, a binary PPM. Returns malloc'd bytes, *n their count;
 * NULL if out of memory. */
uint8_t *img_encode(const uint32_t *px, int w, int h, int ppm, size_t *n)
{
    size_t npx = (size_t)w * (size_t)h;
    if (ppm) {
        char hd[48];
        int k = snprintf(hd, sizeof hd, "P6\n%d %d\n255\n", w, h);
        uint8_t *b = (uint8_t *)malloc((size_t)k + 3 * npx), *o;
        if (!b) return NULL;
        memcpy(b, hd, (size_t)k);
        o = b + k;
        for (size_t i = 0; i < npx; i++) { *o++ = (uint8_t)(px[i] >> 16); *o++ = (uint8_t)(px[i] >> 8); *o++ = (uint8_t)px[i]; }
        *n = (size_t)(o - b);
        return b;
    }
    size_t row = 1 + 3 * (size_t)w, raw_n = row * (size_t)h;
    size_t nblk = (raw_n + 65534) / 65535, z_n = 2 + raw_n + 5 * nblk + 4;
    uint8_t *z = (uint8_t *)malloc(z_n), *raw = (uint8_t *)malloc(raw_n);
    uint8_t *out = (uint8_t *)malloc(8 + 25 + 12 + z_n + 12);
    if (!z || !raw || !out) { free(z); free(raw); free(out); return NULL; }
    for (int y = 0; y < h; y++) {
        uint8_t *o = raw + row * (size_t)y;
        *o++ = 0;
        for (int x = 0; x < w; x++) {
            uint32_t c = px[(size_t)y * (size_t)w + (size_t)x];
            *o++ = (uint8_t)(c >> 16); *o++ = (uint8_t)(c >> 8); *o++ = (uint8_t)c;
        }
    }
    uint8_t *q = z;
    *q++ = 0x78; *q++ = 0x01;
    uint32_t a1 = 1, a2 = 0;
    for (size_t i = 0; i < raw_n; i++) { a1 = (a1 + raw[i]) % 65521; a2 = (a2 + a1) % 65521; }
    for (size_t at = 0; at < raw_n; ) {
        size_t len = raw_n - at > 65535 ? 65535 : raw_n - at;
        *q++ = at + len == raw_n ? 1 : 0;      /* last block? */
        *q++ = (uint8_t)len; *q++ = (uint8_t)(len >> 8);
        *q++ = (uint8_t)~len; *q++ = (uint8_t)(~len >> 8);
        memcpy(q, raw + at, len); q += len; at += len;
    }
    q = be32_put(q, a2 << 16 | a1);
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    uint8_t ihdr[13] = { 0, 0, 0, 0, 0, 0, 0, 0, 8, 2, 0, 0, 0 };
    be32_put(ihdr, (uint32_t)w); be32_put(ihdr + 4, (uint32_t)h);
    uint8_t *o = out;
    memcpy(o, sig, 8); o += 8;
    o = png_chunk(o, "IHDR", ihdr, 13);
    o = png_chunk(o, "IDAT", z, (uint32_t)(q - z));
    o = png_chunk(o, "IEND", NULL, 0);
    free(z); free(raw);
    *n = (size_t)(o - out);
    return out;
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ----------------------------------------------------------------- VGA
 * Registers, and the framebuffer up to its last non-zero 4 KB page (the
 * rest is zero: most of the 16 MB is unused at any one mode). */
void snap_save_vga(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu16(&b, vga.idx);
    snap_pu32(&b, DISPI_NREGS);
    for (int i = 0; i < DISPI_NREGS; i++) snap_pu16(&b, vga.reg[i]);
    snap_pu8(&b, vga.seq_idx); snap_pbytes(&b, vga.seq, sizeof vga.seq);
    snap_pu8(&b, vga.gr_idx); snap_pbytes(&b, vga.gr, sizeof vga.gr);
    snap_pu8(&b, vga.ar_idx); snap_pu8(&b, vga.ar_data); snap_pbytes(&b, vga.ar, sizeof vga.ar);
    snap_pu8(&b, vga.misc); snap_pu8(&b, vga.ar_set);
    snap_pu8(&b, vga.dac_w); snap_pu8(&b, vga.dac_r); snap_pu8(&b, vga.dac_c); snap_pu8(&b, vga.pel_mask);
    uint32_t n = 0;
    if (vga.fb) {
        uint32_t end = VGA_FB_SIZE;
        while (end > 0) {
            const uint8_t *pg = vga.fb + end - 4096;
            int z = 1;
            for (int i = 0; i < 4096 && z; i += 8) { uint64_t q; memcpy(&q, pg + i, 8); z = q == 0; }
            if (!z) break;
            end -= 4096;
        }
        n = end;
    }
    snap_pbytes(&b, vga.fb, n);
    snap_section(out, SNAP_T_VGA, &b);
}
int snap_load_vga(SnapRd *r, int apply)
{
    uint16_t idx, reg[DISPI_NREGS]; uint32_t nr, n;
    uint8_t si, seq[8], gi, gr[16], ai, ad, ar[32], misc, as, dw, dr, dc, pm;
    if (!snap_gu16(r, &idx) || !snap_gu32(r, &nr) || nr != DISPI_NREGS) return 0;
    for (int i = 0; i < DISPI_NREGS; i++) if (!snap_gu16(r, &reg[i])) return 0;
    if (!snap_gu8(r, &si) || !snap_gfixed(r, seq, sizeof seq) || !snap_gu8(r, &gi) || !snap_gfixed(r, gr, sizeof gr) ||
        !snap_gu8(r, &ai) || !snap_gu8(r, &ad) || !snap_gfixed(r, ar, sizeof ar) || !snap_gu8(r, &misc) || !snap_gu8(r, &as) ||
        !snap_gu8(r, &dw) || !snap_gu8(r, &dr) || !snap_gu8(r, &dc) || !snap_gu8(r, &pm) || !snap_gu32(r, &n)) return 0;
    if (n > VGA_FB_SIZE || (n && !vga.fb) || n > r->n - r->i) return 0;
    const uint8_t *fb = r->p + r->i;
    r->i += n;
    if (!apply) return 1;
    vga.idx = idx; memcpy(vga.reg, reg, sizeof reg);
    vga.seq_idx = si; memcpy(vga.seq, seq, sizeof seq); vga.gr_idx = gi; memcpy(vga.gr, gr, sizeof gr);
    vga.ar_idx = ai; vga.ar_data = ad; memcpy(vga.ar, ar, sizeof ar); vga.misc = misc; vga.ar_set = as;
    vga.dac_w = dw; vga.dac_r = dr; vga.dac_c = dc; vga.pel_mask = pm;
    if (vga.fb) { memcpy(vga.fb, fb, n); memset(vga.fb + n, 0, VGA_FB_SIZE - n); }
    return 1;
}
