/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vnc.c - see vnc.h. */
#include "ctl/vnc.h"
#include "ctl/control.h"
#include "core/input.h"
#include "core/kbd_layout.h"
#include "dev/i8042.h"
#include "dev/dev_display.h"
#include "bios/bios_mouse.h"
#include "net/net_nohost.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void p32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* ------------------------------------------------------------- DES
 * FIPS 46-3, encryption of one block; bits numbered from 1 = the most
 * significant, as the standard's tables are. */
static const uint8_t DES_IP[64] = { 58,50,42,34,26,18,10,2, 60,52,44,36,28,20,12,4, 62,54,46,38,30,22,14,6, 64,56,48,40,32,24,16,8,
                                    57,49,41,33,25,17,9,1, 59,51,43,35,27,19,11,3, 61,53,45,37,29,21,13,5, 63,55,47,39,31,23,15,7 };
static const uint8_t DES_FP[64] = { 40,8,48,16,56,24,64,32, 39,7,47,15,55,23,63,31, 38,6,46,14,54,22,62,30, 37,5,45,13,53,21,61,29,
                                    36,4,44,12,52,20,60,28, 35,3,43,11,51,19,59,27, 34,2,42,10,50,18,58,26, 33,1,41,9,49,17,57,25 };
static const uint8_t DES_E[48] = { 32,1,2,3,4,5, 4,5,6,7,8,9, 8,9,10,11,12,13, 12,13,14,15,16,17,
                                   16,17,18,19,20,21, 20,21,22,23,24,25, 24,25,26,27,28,29, 28,29,30,31,32,1 };
static const uint8_t DES_P[32] = { 16,7,20,21,29,12,28,17, 1,15,23,26,5,18,31,10, 2,8,24,14,32,27,3,9, 19,13,30,6,22,11,4,25 };
static const uint8_t DES_PC1[56] = { 57,49,41,33,25,17,9, 1,58,50,42,34,26,18, 10,2,59,51,43,35,27, 19,11,3,60,52,44,36,
                                     63,55,47,39,31,23,15, 7,62,54,46,38,30,22, 14,6,61,53,45,37,29, 21,13,5,28,20,12,4 };
static const uint8_t DES_PC2[48] = { 14,17,11,24,1,5, 3,28,15,6,21,10, 23,19,12,4,26,8, 16,7,27,20,13,2,
                                     41,52,31,37,47,55, 30,40,51,45,33,48, 44,49,39,56,34,53, 46,42,50,36,29,32 };
static const uint8_t DES_SHIFT[16] = { 1,1,2,2,2,2,2,2,1,2,2,2,2,2,2,1 };
static const uint8_t DES_S[8][64] = {
    { 14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7, 0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8, 4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0, 15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13 },
    { 15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10, 3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5, 0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15, 13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9 },
    { 10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8, 13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1, 13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7, 1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12 },
    { 7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15, 13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9, 10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4, 3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14 },
    { 2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9, 14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6, 4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14, 11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3 },
    { 12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11, 10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8, 9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6, 4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13 },
    { 4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1, 13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6, 1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2, 6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12 },
    { 13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7, 1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2, 7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8, 2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11 },
};
/* out's n bits: bit i (from the top) = bit tab[i] of in's `bits` bits */
static uint64_t des_perm(uint64_t in, const uint8_t *tab, int n, int bits)
{
    uint64_t o = 0;
    for (int i = 0; i < n; i++) o = o << 1 | ((in >> (bits - tab[i])) & 1);
    return o;
}
void vnc_des_encrypt(const uint8_t key[8], const uint8_t in[8], uint8_t out[8])
{
    uint64_t k = 0, b = 0;
    for (int i = 0; i < 8; i++) { k = k << 8 | key[i]; b = b << 8 | in[i]; }
    uint64_t cd = des_perm(k, DES_PC1, 56, 64);
    uint32_t c = (uint32_t)(cd >> 28) & 0x0FFFFFFF, d = (uint32_t)cd & 0x0FFFFFFF;
    b = des_perm(b, DES_IP, 64, 64);
    uint32_t l = (uint32_t)(b >> 32), r = (uint32_t)b;
    for (int round = 0; round < 16; round++) {
        for (int s = 0; s < DES_SHIFT[round]; s++) {
            c = ((c << 1) | (c >> 27)) & 0x0FFFFFFF;
            d = ((d << 1) | (d >> 27)) & 0x0FFFFFFF;
        }
        uint64_t sub = des_perm((uint64_t)c << 28 | d, DES_PC2, 48, 56);
        uint64_t e = des_perm(r, DES_E, 48, 32) ^ sub;
        uint32_t f = 0;
        for (int s = 0; s < 8; s++) {
            unsigned six = (unsigned)(e >> (42 - 6 * s)) & 63;
            unsigned row = (six >> 4 & 2) | (six & 1), col = six >> 1 & 15;
            f = f << 4 | DES_S[s][row * 16 + col];
        }
        f = (uint32_t)des_perm(f, DES_P, 32, 32);
        uint32_t t = l ^ f;
        l = r; r = t;
    }
    b = des_perm((uint64_t)r << 32 | l, DES_FP, 64, 64);
    for (int i = 7; i >= 0; i--) { out[i] = (uint8_t)b; b >>= 8; }
}

/* ------------------------------------------------------- the protocol */
static int vnc_close(VncConn *c, const char *why)
{
    c->st = VS_CLOSED;
    snprintf(c->why, sizeof c->why, "%s", why);
    return 0;
}
static int vnc_out(VncConn *c, const void *p, size_t n) { return c->ops->send(c, p, n) ? 1 : vnc_close(c, "send failed"); }

void vnc_conn_init(VncConn *c, const VncOps *ops, void *ctx, const char *password)
{
    memset(c, 0, sizeof *c);
    c->ops = ops; c->ctx = ctx;
    c->st = VS_VERSION;
    if (password && *password) {
        c->need_auth = 1;
        for (int i = 0; i < 8 && password[i]; i++) {   /* VNC's DES key: each byte's bits reversed */
            uint8_t v = (uint8_t)password[i], r = 0;
            for (int k = 0; k < 8; k++) if (v & (1u << k)) r |= (uint8_t)(0x80u >> k);
            c->key[i] = r;
        }
    }
    /* the server's default: 32-bit little-endian RGB888 */
    c->pf = (VncPixFmt){ 32, 24, 0, 1, 255, 255, 255, 16, 8, 0 };
    vnc_out(c, "RFB 003.008\n", 12);
}

static void vnc_server_init(VncConn *c)
{
    int w = 0, h = 0;
    c->ops->init(c, &w, &h);
    static const char name[] = "vslop";
    uint8_t m[24 + sizeof name];
    p16(m, (uint32_t)w); p16(m + 2, (uint32_t)h);
    const VncPixFmt *f = &c->pf;
    m[4] = f->bpp; m[5] = f->depth; m[6] = f->big_endian; m[7] = f->true_colour;
    p16(m + 8, f->rmax); p16(m + 10, f->gmax); p16(m + 12, f->bmax);
    m[14] = f->rshift; m[15] = f->gshift; m[16] = f->bshift; m[17] = m[18] = m[19] = 0;
    p32(m + 20, (uint32_t)(sizeof name - 1));
    memcpy(m + 24, name, sizeof name - 1);
    vnc_out(c, m, 24 + sizeof name - 1);
}

/* the size of the message starting in c->in once its first bytes are in:
 * 0 = need more to tell, else bytes (headers only for the variable ones) */
static uint32_t vnc_msg_len(const VncConn *c)
{
    if (!c->in_n) return 0;
    switch (c->in[0]) {
    case 0: return 20;     /* SetPixelFormat */
    case 2: return 4;      /* SetEncodings header */
    case 3: return 10;     /* FramebufferUpdateRequest */
    case 4: return 8;      /* KeyEvent */
    case 5: return 6;      /* PointerEvent */
    case 6: return 8;      /* ClientCutText header */
    case 255: return 12;   /* QEMU client message (extended key event; the only one we offer) */
    default: return UINT32_MAX;
    }
}

static int vnc_set_pixfmt(VncConn *c, const uint8_t *m)
{
    VncPixFmt f;
    f.bpp = m[4]; f.depth = m[5]; f.big_endian = m[6] != 0; f.true_colour = m[7] != 0;
    f.rmax = g16(m + 8); f.gmax = g16(m + 10); f.bmax = g16(m + 12);
    f.rshift = m[14]; f.gshift = m[15]; f.bshift = m[16];
    if (!f.true_colour) return vnc_close(c, "the viewer asked for a colour map (not supported)");
    if (f.bpp != 8 && f.bpp != 16 && f.bpp != 32) return vnc_close(c, "the viewer asked for an unsupported pixel size");
    if (f.rshift >= f.bpp || f.gshift >= f.bpp || f.bshift >= f.bpp || !f.rmax || !f.gmax || !f.bmax)
        return vnc_close(c, "bad pixel format");
    c->pf = f;
    return 1;
}

static int vnc_message(VncConn *c)
{
    const uint8_t *m = c->in;
    switch (m[0]) {
    case 0: return vnc_set_pixfmt(c, m);
    case 2:
        c->enc_left = g16(m + 2);
        c->enc_seen = 0;
        c->hextile = c->desktop_size = c->qemu_key = 0;
        return 1;
    case 3: {
        c->update_wanted = 1;
        if (!m[1]) c->update_full = 1;   /* not incremental */
        c->ux = g16(m + 2); c->uy = g16(m + 4); c->uw = g16(m + 6); c->uh = g16(m + 8);
        return 1; }
    case 4:
        if (c->ops->key) c->ops->key(c, m[1] != 0, g32(m + 4));
        return 1;
    case 5:
        if (c->ops->pointer) c->ops->pointer(c, m[1], g16(m + 2), g16(m + 4));
        return 1;
    case 6:
        c->skip = g32(m + 4);   /* the viewer's clipboard: not used, dropped as it comes */
        return 1;
    case 255:
        if (m[1] != 0 || !c->qemu_key) return vnc_close(c, "an unknown QEMU client message");
        if (c->ops->qkey) c->ops->qkey(c, g16(m + 2) != 0, g32(m + 4), g32(m + 8));
        return 1;
    }
    return vnc_close(c, "an unknown message type");
}

int vnc_feed(VncConn *c, const uint8_t *p, size_t n)
{
    while (n && c->st != VS_CLOSED) {
        if (c->skip) {   /* cut text being dropped */
            uint32_t k = n < c->skip ? (uint32_t)n : c->skip;
            c->skip -= k; p += k; n -= k;
            continue;
        }
        uint32_t want;
        switch (c->st) {
        case VS_VERSION: want = 12; break;
        case VS_SECTYPE: want = c->minor >= 7 ? 1 : 0; break;
        case VS_AUTH: want = 16; break;
        case VS_INIT: want = 1; break;
        default:
            if (c->enc_left) want = 4;
            else { want = vnc_msg_len(c); if (!want) want = 1; }
        }
        if (want == UINT32_MAX) return vnc_close(c, "an unknown message type");
        if (want > VNC_IN_MAX) return vnc_close(c, "message too long");
        while (c->in_n < want && n) { c->in[c->in_n++] = *p++; n--; }
        if (c->in_n < want) break;
        if (c->st == VS_MSG && !c->enc_left) {   /* the type is in: the whole message now */
            uint32_t full = vnc_msg_len(c);
            if (full == UINT32_MAX) return vnc_close(c, "an unknown message type");
            if (c->in_n < full) continue;
        }
        c->in_n = 0;
        switch (c->st) {
        case VS_VERSION: {
            if (memcmp(c->in, "RFB 003.", 8) || c->in[11] != '\n') return vnc_close(c, "not a VNC viewer");
            int minor = (c->in[8] - '0') * 100 + (c->in[9] - '0') * 10 + (c->in[10] - '0');
            /* 3.3, 3.7, 3.8; others as the nearest lower (RFC 6143 7.1.1: 3.5 is 3.3, later than 3.8 is 3.8) */
            c->minor = minor >= 8 ? 8 : minor == 7 ? 7 : 3;
            uint8_t type = c->need_auth ? 2 : 1;
            if (c->minor >= 7) {
                uint8_t m[2] = { 1, type };
                if (!vnc_out(c, m, 2)) return 0;
                c->st = VS_SECTYPE;
            } else {
                uint8_t m[4] = { 0, 0, 0, type };
                if (!vnc_out(c, m, 4)) return 0;
                goto chosen;
            }
            break; }
        case VS_SECTYPE:
            if (c->in[0] != (c->need_auth ? 2 : 1)) return vnc_close(c, "the viewer chose a security type not offered");
        chosen:
            if (c->need_auth) {
                if (!host_random(c->chal, sizeof c->chal))
                    return vnc_close(c, "no random bytes for the challenge (fail closed, AUD-21)");
                if (!vnc_out(c, c->chal, 16)) return 0;
                c->st = VS_AUTH;
            } else {
                if (c->minor >= 8) { uint8_t ok[4] = { 0 }; if (!vnc_out(c, ok, 4)) return 0; }
                c->st = VS_INIT;
            }
            break;
        case VS_AUTH: {
            uint8_t want_r[16], diff = 0;
            vnc_des_encrypt(c->key, c->chal, want_r);
            vnc_des_encrypt(c->key, c->chal + 8, want_r + 8);
            for (int i = 0; i < 16; i++) diff |= (uint8_t)(want_r[i] ^ c->in[i]);
            memset(c->chal, 0, sizeof c->chal);
            if (diff) {
                static const char why[] = "wrong password";
                uint8_t m[8 + sizeof why];
                p32(m, 1);
                size_t k = 4;
                if (c->minor >= 8) { p32(m + 4, sizeof why - 1); memcpy(m + 8, why, sizeof why - 1); k = 8 + sizeof why - 1; }
                vnc_out(c, m, k);
                c->auth_failed = 1;
                return vnc_close(c, "wrong VNC password");
            }
            uint8_t ok[4] = { 0 };
            if (!vnc_out(c, ok, 4)) return 0;
            c->st = VS_INIT;
            break; }
        case VS_INIT:   /* ClientInit: the shared flag; any number of viewers share */
            c->st = VS_MSG;
            vnc_server_init(c);
            break;
        default:
            if (c->enc_left) {   /* one encoding of a SetEncodings list */
                int32_t e = (int32_t)g32(c->in);
                c->enc_left--;
                if (c->enc_seen++ < VNC_ENC_KEEP) {
                    if (e == VNC_ENC_HEXTILE) c->hextile = 1;
                    else if (e == VNC_ENC_DESKTOP_SIZE) c->desktop_size = 1;
                    else if (e == VNC_ENC_QEMU_KEY) c->qemu_key = 1;
                }
                break;
            }
            if (!vnc_message(c)) return 0;
        }
    }
    return c->st != VS_CLOSED;
}

/* --------------------------------------------------- framebuffer updates */
int vnc_pixel(const VncPixFmt *pf, uint32_t rgb, uint8_t *out)
{
    uint32_t r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    uint32_t v = (r * pf->rmax + 127) / 255 << pf->rshift | (g * pf->gmax + 127) / 255 << pf->gshift |
                 (b * pf->bmax + 127) / 255 << pf->bshift;
    int n = pf->bpp / 8;
    for (int i = 0; i < n; i++) out[pf->big_endian ? n - 1 - i : i] = (uint8_t)(v >> (8 * i));
    return n;
}

typedef struct { uint8_t *p; size_t n, cap; int ok; } VncBuf;
static uint8_t *vb_room(VncBuf *b, size_t k)
{
    if (!b->ok) return NULL;
    if (b->n + k > b->cap) {
        size_t cap = b->cap ? b->cap : 65536;
        while (cap < b->n + k) cap *= 2;
        uint8_t *q = (uint8_t *)realloc(b->p, cap);
        if (!q) { b->ok = 0; return NULL; }
        b->p = q; b->cap = cap;
    }
    uint8_t *r = b->p + b->n;
    b->n += k;
    return r;
}
static void vb_rect_head(VncBuf *b, int x, int y, int w, int h, int32_t enc)
{
    uint8_t *q = vb_room(b, 12);
    if (!q) return;
    p16(q, (uint32_t)x); p16(q + 2, (uint32_t)y); p16(q + 4, (uint32_t)w); p16(q + 6, (uint32_t)h); p32(q + 8, (uint32_t)enc);
}
static void vb_rect(VncConn *c, VncBuf *b, const uint32_t *fb, int fw, int x, int y, int w, int h)
{
    const VncPixFmt *pf = &c->pf;
    int bp = pf->bpp / 8;
    vb_rect_head(b, x, y, w, h, c->hextile ? VNC_ENC_HEXTILE : VNC_ENC_RAW);
    if (!c->hextile) {
        uint8_t *q = vb_room(b, (size_t)w * h * bp);
        if (!q) return;
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) q += vnc_pixel(pf, fb[(size_t)(y + j) * fw + x + i], q);
        return;
    }
    for (int ty = y; ty < y + h; ty += 16)
        for (int tx = x; tx < x + w; tx += 16) {
            int tw = x + w - tx < 16 ? x + w - tx : 16, th = y + h - ty < 16 ? y + h - ty : 16;
            uint32_t first = fb[(size_t)ty * fw + tx];
            int solid = 1;
            for (int j = 0; j < th && solid; j++)
                for (int i = 0; i < tw; i++) if (fb[(size_t)(ty + j) * fw + tx + i] != first) { solid = 0; break; }
            uint8_t *q = vb_room(b, solid ? 1 + (size_t)bp : 1 + (size_t)tw * th * bp);
            if (!q) return;
            if (solid) { *q++ = 2; vnc_pixel(pf, first, q); continue; }   /* BackgroundSpecified, no subrects */
            *q++ = 1;                                                       /* Raw */
            for (int j = 0; j < th; j++)
                for (int i = 0; i < tw; i++) q += vnc_pixel(pf, fb[(size_t)(ty + j) * fw + tx + i], q);
        }
}

static int tile_differs(const uint32_t *a, const uint32_t *b, int fw, int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++)
        if (memcmp(a + (size_t)(y + j) * fw + x, b + (size_t)(y + j) * fw + x, (size_t)w * 4)) return 1;
    return 0;
}

int vnc_send_update(VncConn *c, const uint32_t *cur, int w, int h, const uint32_t *prev, int pw, int ph, int *sent_any)
{
    *sent_any = 0;
    if (!c->update_wanted || c->st != VS_MSG) return 1;
    int resized = prev && (pw != w || ph != h);
    int full = c->update_full || !prev || resized;
    /* the request's rectangle, clipped (a resize: the whole new screen) */
    int x0 = c->ux, y0 = c->uy, x1 = c->ux + c->uw, y1 = c->uy + c->uh;
    if (resized || x1 > w) x1 = w;
    if (resized || y1 > h) y1 = h;
    if (resized) x0 = y0 = 0;
    if (x0 >= x1 || y0 >= y1) { x0 = y0 = 0; x1 = w; y1 = h; }
    VncBuf b = { NULL, 0, 0, 1 };
    vb_room(&b, 4);
    int nrect = 0;
    if (resized && c->desktop_size) { vb_rect_head(&b, 0, 0, w, h, VNC_ENC_DESKTOP_SIZE); nrect++; }
    for (int ty = y0; ty < y1 && b.ok; ty += 16) {
        int th = y1 - ty < 16 ? y1 - ty : 16;
        for (int tx = x0; tx < x1; ) {
            int tw = x1 - tx < 16 ? x1 - tx : 16;
            if (!full && !tile_differs(cur, prev, w, tx, ty, tw, th)) { tx += tw; continue; }
            int rx = tx, rw = 0;   /* a run of changed tiles in this band: one rectangle */
            while (tx < x1) {
                tw = x1 - tx < 16 ? x1 - tx : 16;
                if (!full && !tile_differs(cur, prev, w, tx, ty, tw, th)) break;
                rw += tw; tx += tw;
            }
            if (nrect >= 65535) { b.ok = 0; break; }
            vb_rect(c, &b, cur, w, rx, ty, rw, th);
            nrect++;
        }
    }
    if (!b.ok) {   /* out of memory or too many rectangles: one rectangle of all of it */
        free(b.p);
        b = (VncBuf){ NULL, 0, 0, 1 };
        vb_room(&b, 4);
        nrect = 0;
        if (resized && c->desktop_size) { vb_rect_head(&b, 0, 0, w, h, VNC_ENC_DESKTOP_SIZE); nrect++; }
        vb_rect(c, &b, cur, w, 0, 0, w, h);
        nrect++;
        if (!b.ok) { free(b.p); return vnc_close(c, "out of memory"); }
    }
    if (!nrect) { free(b.p); return 1; }   /* nothing changed: the request stays open */
    b.p[0] = 0; b.p[1] = 0; p16(b.p + 2, (uint32_t)nrect);
    int ok = vnc_out(c, b.p, b.n);
    free(b.p);
    c->update_wanted = c->update_full = 0;
    *sent_any = 1;
    return ok;
}

/* ------------------------------------------------- option and server */
int g_vnc_on;
static uint32_t vnc_ip;
static uint16_t vnc_port;
static char vnc_pwfile[1024];
static char vnc_password[9];
static intptr_t vnc_ls = -1;
static int vnc_head;                /* ,monitor=N: which monitor the viewers see (head N - 1; -monitors) */
static volatile atom_t vnc_clients;

int vnc_parse_opt(const char *v, char *err, size_t errn)
{
    const char *comma = strchr(v, ',');
    size_t al = comma ? (size_t)(comma - v) : strlen(v);
    if (!ctl_parse_addr(v, al, &vnc_ip, &vnc_port)) {
        snprintf(err, errn, "-vnc: [ADDR:]PORT[,monitor=N][,password=FILE] (ADDR a dotted IPv4 address)");
        return 0;
    }
    vnc_pwfile[0] = 0;
    vnc_head = 0;
    /* ,monitor=N (1-4) before ,password=FILE, which takes the rest (a file
     * name may hold commas) */
    if (comma && !strncmp(comma + 1, "monitor=", 8)) {
        const char *m = comma + 9;
        if (m[0] < '1' || m[0] > '0' + DISPLAY_HEADS || (m[1] && m[1] != ',')) {
            snprintf(err, errn, "-vnc: ,monitor=N takes 1 to %d (a monitor of -monitors)", DISPLAY_HEADS);
            return 0;
        }
        vnc_head = m[0] - '1';
        comma = m[1] ? m + 1 : NULL;
    }
    if (comma) {
        if (strncmp(comma + 1, "password=", 9) || !comma[10] || strlen(comma + 10) >= sizeof vnc_pwfile) {
            snprintf(err, errn, "-vnc: after the port only ,monitor=N and ,password=FILE");
            return 0;
        }
        strcpy(vnc_pwfile, comma + 10);
    }
    int explicit_addr = memchr(v, ':', al) != NULL;
    if (explicit_addr && vnc_ip >> 24 != 127 && !vnc_pwfile[0]) {
        snprintf(err, errn, "-vnc: a viewer on another machine would have this VM's keyboard and screen: "
                 "listening on %.*s needs ,password=FILE too (and better, an SSH tunnel to 127.0.0.1)", (int)al, v);
        return 0;
    }
    g_vnc_on = 1;
    return 1;
}

/* One viewer: its socket and what it has been sent. */
typedef struct {
    intptr_t s;
    VncConn c;
    uint32_t *prev, *cur;   /* the last picture sent; the one being looked at */
    int pw, ph;             /* prev's size (the viewer's screen size) */
    int cw, ch;             /* the viewer's size: fixed without DesktopSize */
    uint8_t mods;           /* Shift 1, Ctrl 2, Alt 4 (BIOS key words, as the control port) */
    int last_x, last_y, last_b;
} VncClient;

static int vc_send(VncConn *c, const void *p, size_t n) { return host_send_all(((VncClient *)c->ctx)->s, p, n); }

/* A key by scan code, routed as the control port routes one */
static void vc_scan(VncClient *v, uint8_t sc, int ext, int down)
{
    uint8_t bit = sc == 0x2A || sc == 0x36 ? 1 : sc == 0x1D ? 2 : sc == 0x38 ? 4 : 0;
    if (bit) v->mods = (uint8_t)(down ? v->mods | bit : v->mods & ~bit);
    LOCK();
    if (input_kbd_active()) input_kbd_scan(sc, ext, down);
    else {
        if (!down) input_kbd_release(sc, ext);
        kbd_raw(sc, ext, down, down ? ctl_key_word(sc, ext, v->mods) : 0);
    }
    UNLOCK();
    kick();
}

/* X keysym -> PC scan code (set 1) and the E0 prefix; 0 = no such key */
uint8_t vnc_keysym_scan(uint32_t ks, int *ext)
{
    static const struct { uint16_t ks; uint8_t sc, ext; } map[] = {
        { 0xff08, 0x0E, 0 }, { 0xff09, 0x0F, 0 }, { 0xff0d, 0x1C, 0 }, { 0xff1b, 0x01, 0 }, { 0xffff, 0x53, 1 },
        { 0xff50, 0x47, 1 }, { 0xff51, 0x4B, 1 }, { 0xff52, 0x48, 1 }, { 0xff53, 0x4D, 1 }, { 0xff54, 0x50, 1 },
        { 0xff55, 0x49, 1 }, { 0xff56, 0x51, 1 }, { 0xff57, 0x4F, 1 }, { 0xff63, 0x52, 1 },
        { 0xffbe, 0x3B, 0 }, { 0xffbf, 0x3C, 0 }, { 0xffc0, 0x3D, 0 }, { 0xffc1, 0x3E, 0 }, { 0xffc2, 0x3F, 0 },
        { 0xffc3, 0x40, 0 }, { 0xffc4, 0x41, 0 }, { 0xffc5, 0x42, 0 }, { 0xffc6, 0x43, 0 }, { 0xffc7, 0x44, 0 },
        { 0xffc8, 0x57, 0 }, { 0xffc9, 0x58, 0 },
        { 0xffe1, 0x2A, 0 }, { 0xffe2, 0x36, 0 }, { 0xffe3, 0x1D, 0 }, { 0xffe4, 0x1D, 1 }, { 0xffe9, 0x38, 0 },
        { 0xffea, 0x38, 1 }, { 0xfe03, 0x38, 1 }, { 0xff7e, 0x38, 1 }, { 0xffe7, 0x5B, 1 }, { 0xffeb, 0x5B, 1 },
        { 0xffec, 0x5C, 1 }, { 0xff67, 0x5D, 1 }, { 0xffe5, 0x3A, 0 }, { 0xff7f, 0x45, 0 }, { 0xff14, 0x46, 0 },
        { 0xff61, 0x37, 1 }, { 0xff13, 0x45, 1 },
        { 0xff8d, 0x1C, 1 }, { 0xffaa, 0x37, 0 }, { 0xffab, 0x4E, 0 }, { 0xffad, 0x4A, 0 }, { 0xffae, 0x53, 0 },
        { 0xffaf, 0x35, 1 }, { 0xffb0, 0x52, 0 }, { 0xffb1, 0x4F, 0 }, { 0xffb2, 0x50, 0 }, { 0xffb3, 0x51, 0 },
        { 0xffb4, 0x4B, 0 }, { 0xffb5, 0x4C, 0 }, { 0xffb6, 0x4D, 0 }, { 0xffb7, 0x47, 0 }, { 0xffb8, 0x48, 0 },
        { 0xffb9, 0x49, 0 },
        { 0xff95, 0x47, 0 }, { 0xff96, 0x4B, 0 }, { 0xff97, 0x48, 0 }, { 0xff98, 0x4D, 0 }, { 0xff99, 0x50, 0 },
        { 0xff9a, 0x49, 0 }, { 0xff9b, 0x51, 0 }, { 0xff9c, 0x4F, 0 }, { 0xff9e, 0x52, 0 }, { 0xff9f, 0x53, 0 },
    };
    *ext = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (map[i].ks == ks) { *ext = map[i].ext; return map[i].sc; }
    /* dead keys: as the character they make, which -kbd fi types with them */
    static const struct { uint16_t ks; uint16_t ch; } dead[] = {
        { 0xfe50, '`' }, { 0xfe51, 0xB4 }, { 0xfe52, '^' }, { 0xfe53, '~' }, { 0xfe57, 0xA8 },
    };
    for (size_t i = 0; i < sizeof dead / sizeof dead[0]; i++) if (dead[i].ks == ks) ks = dead[i].ch;
    if (ks == 0x20AC || ks == 0x20ac) ks = 0x20AC;
    else if (ks >= 0x01000000u) ks -= 0x01000000u;    /* Unicode keysyms */
    if (ks < 0x20 || ks > 0x10FFFF) return 0;
    if (ks == ' ') return 0x39;
    uint8_t sc;
    return kbd_char_scan(ks, &sc) ? sc : 0;
}

static void vc_key(VncConn *c, int down, uint32_t ks)
{
    int ext;
    uint8_t sc = vnc_keysym_scan(ks, &ext);
    if (sc) vc_scan((VncClient *)c->ctx, sc, ext, down);
}
static void vc_qkey(VncConn *c, int down, uint32_t ks, uint32_t code)
{
    if (!code || code > 0xFF) { vc_key(c, down, ks); return; }   /* no scan code: as a keysym */
    vc_scan((VncClient *)c->ctx, (uint8_t)(code & 0x7F), (code & 0x80) != 0, down);
}

static void vc_pointer(VncConn *c, int mask, int x, int y)
{
    VncClient *v = (VncClient *)c->ctx;
    int b = (mask & 1) | (mask & 4 ? 2 : 0) | (mask & 2 ? 4 : 0);   /* VNC: left, middle, right; ours: left, right, middle */
    int wheel = (mask & 8) && !(v->last_b & 8) ? 1 : (mask & 16) && !(v->last_b & 16) ? -1 : 0;
    v->last_b = mask;
    int sw = v->cw > 1 ? v->cw : 1, sh = v->ch > 1 ? v->ch : 1;
    if (x >= sw) x = sw - 1;
    if (y >= sh) y = sh - 1;
    if (input_tablet_present()) {
        int tx, ty;
        display_head_tablet(vnc_head, x, y, sw, sh, &tx, &ty);   /* one monitor: x * 32767 / (sw - 1) */
        LOCK();
        input_tablet_event(tx, ty, b, wheel);
        UNLOCK();
    } else {   /* PS/2: relative, by the difference from the last position */
        int dx = x - v->last_x, dy = y - v->last_y;
        ATOM_XCHG(&acc_dx, ATOM_XCHG(&acc_dx, 0) + dx);
        ATOM_XCHG(&acc_dy, ATOM_XCHG(&acc_dy, 0) + dy);
        ATOM_XCHG(&m_btn, b);
    }
    v->last_x = x; v->last_y = y;
    kick();
}

static void vc_init(VncConn *c, int *w, int *h)
{
    VncClient *v = (VncClient *)c->ctx;
    if (!display_head_size(vnc_head, w, h) || *w < 1 || *h < 1) { *w = 640; *h = 480; }   /* a monitor the guest does not use yet: black */
    v->cw = *w; v->ch = *h;
}

static const VncOps vc_ops = { vc_send, vc_key, vc_qkey, vc_pointer, vc_init };

/* The screen as the viewer sees it, into v->cur (size v->cw x v->ch). */
static int vc_capture(VncClient *v)
{
    int w, h;
    if (!display_head_size(vnc_head, &w, &h)) return 0;
    if (w < 1 || h < 1 || w > DISPLAY_MAX_W || h > DISPLAY_MAX_H) return 0;
    if (v->c.desktop_size) { v->cw = w; v->ch = h; }
    uint32_t *full = (uint32_t *)malloc((size_t)w * h * 4);
    uint32_t *cur = (uint32_t *)realloc(v->cur, (size_t)v->cw * v->ch * 4);
    if (!full || !cur) { free(full); if (cur) v->cur = cur; return 0; }
    v->cur = cur;
    display_head_render(vnc_head, full, w, h, (uint32_t)(host_ns() / 1000000));
    if (w == v->cw && h == v->ch) memcpy(cur, full, (size_t)w * h * 4);
    else {   /* a viewer without DesktopSize: cut or padded to its size */
        memset(cur, 0, (size_t)v->cw * v->ch * 4);
        int cw = w < v->cw ? w : v->cw, chh = h < v->ch ? h : v->ch;
        for (int j = 0; j < chh; j++) memcpy(cur + (size_t)j * v->cw, full + (size_t)j * w, (size_t)cw * 4);
    }
    free(full);
    return 1;
}

static void vnc_client_thread(void *arg)
{
    VncClient *v = (VncClient *)arg;
    vnc_conn_init(&v->c, &vc_ops, v, vnc_password);
    uint8_t in[4096];
    uint64_t t_handshake = host_ns(), next_frame = 0;
    while (v->c.st != VS_CLOSED) {
        if (v->c.st != VS_MSG && host_ns() - t_handshake > 30000000000ull) break;   /* 30 s to log in */
        int k = host_recv_wait(v->s, in, (int)sizeof in, 15);
        if (k == 0) break;
        if (k > 0 && !vnc_feed(&v->c, in, (size_t)k)) break;
        if (v->c.st != VS_MSG || !v->c.update_wanted) continue;
        uint64_t now = host_ns();
        if (now < next_frame) continue;
        next_frame = now + 30000000ull;   /* at most ~33 pictures a second */
        int sent;
        if (!vc_capture(v)) continue;
        if (!vnc_send_update(&v->c, v->cur, v->cw, v->ch, v->prev, v->pw, v->ph, &sent)) break;
        if (sent) {   /* what the viewer now has */
            uint32_t *t = v->prev; v->prev = v->cur; v->cur = t;
            v->pw = v->cw; v->ph = v->ch;
        }
    }
    if (v->c.auth_failed) host_sleep_ms(1000);   /* a wrong password costs a second */
    if (v->c.st == VS_CLOSED && v->c.why[0] && !v->c.auth_failed) fprintf(stderr, "vnc: viewer closed: %s\n", v->c.why);
    else if (v->c.auth_failed) fprintf(stderr, "vnc: a viewer gave a wrong password\n");
    host_sock_close(v->s);
    free(v->prev); free(v->cur);
    free(v);
    LOCK();
    vnc_clients--;
    UNLOCK();
}

static void vnc_listener(void *arg)
{
    (void)arg;
    for (;;) {
        intptr_t s = host_accept(vnc_ls);
        if (s < 0) { host_sleep_ms(100); continue; }
        LOCK();
        int full = vnc_clients >= VNC_MAX_CLIENTS;
        if (!full) vnc_clients++;
        UNLOCK();
        VncClient *v = full ? NULL : (VncClient *)calloc(1, sizeof *v);
        if (!v) {
            static const char busy[] = "RFB 003.008\n";   /* then a failure reason, as RFC 6143 7.1.2 allows */
            uint8_t m[4 + 40];
            static const char why[] = "too many VNC viewers";
            host_send_all(s, busy, 12);
            m[0] = 0; p32(m + 1, sizeof why - 1); memcpy(m + 5, why, sizeof why - 1);
            host_send_all(s, m, 5 + sizeof why - 1);
            host_sock_close(s);
            if (!full) { LOCK(); vnc_clients--; UNLOCK(); }
            continue;
        }
        v->s = s;
        if (!host_thread(vnc_client_thread, v)) {
            host_sock_close(s); free(v);
            LOCK(); vnc_clients--; UNLOCK();
        }
    }
}

/* AUD-10: without a password any local process can drive this VNC, and with
 * -net user,host the guest itself reaches 127.0.0.1 (as 10.0.2.2) - refuse that
 * combination; a passwordless loopback listener is allowed but warned about. */
int vnc_pw_required(const char *password, char *err, size_t errn)
{
    if (password && *password) return 0;
    if (g_net_nohost) return 0;
    snprintf(err, errn, "-vnc without ,password=FILE while -net user,host lets this guest reach this machine's "
             "127.0.0.1 (10.0.2.2): it would get this VM's keyboard and screen; add ,password=FILE or drop ,host");
    return 1;
}

void vnc_start(void)
{
    if (!g_vnc_on) return;
    if (vnc_pwfile[0]) {
        FILE *f = fopen(vnc_pwfile, "rb");
        if (!f) die("-vnc: cannot open the password file %s", vnc_pwfile);
        char line[64];
        if (!fgets(line, sizeof line, f)) line[0] = 0;
        fclose(f);
        line[strcspn(line, "\r\n")] = 0;
        size_t n = strlen(line);
        if (!n) die("-vnc: the password file %s is empty (its first line is the password)", vnc_pwfile);
        if (n > 8) die("-vnc: the password in %s is longer than 8 characters; VNC uses only 8 (shorten it)", vnc_pwfile);
        memcpy(vnc_password, line, n + 1);
        memset(line, 0, sizeof line);
    }
    char pw_err[300];
    if (vnc_pw_required(vnc_password, pw_err, sizeof pw_err)) die("%s", pw_err);
    uint32_t ip = vnc_ip;
    vnc_ls = host_listen(ip, vnc_port);
    if (vnc_ls < 0) die("-vnc: cannot listen on %u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, vnc_port);
    fprintf(stderr, "vnc: listening on %u.%u.%u.%u:%u (display :%d)%s\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
            vnc_port, vnc_port >= 5900 ? vnc_port - 5900 : 0, vnc_password[0] ? ", with a password" : ", no password");
    if (!vnc_password[0] && ip >> 24 == 127)
        fprintf(stderr, "vnc: WARNING: no password: every process on this machine can reach this VNC "
                "(loopback only; with -net user,host it is refused instead)\n");
    if (ip >> 24 != 127)
        fprintf(stderr, "vnc: WARNING: not a loopback address; VNC is not encrypted and its password check is weak "
                "(use an SSH tunnel to 127.0.0.1 across machines)\n");
    if (!host_thread(vnc_listener, NULL)) die("-vnc: cannot start its thread");
}
