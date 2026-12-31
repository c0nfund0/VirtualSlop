/* SPDX-License-Identifier: GPL-3.0-or-later */
/* deflate.c - see deflate.h. Written for vslop from RFC 1950 and 1951. */
#include "disk/deflate.h"
#include <stdlib.h>
#include <string.h>

#define DW_SIZE  32768u           /* the window: the largest distance */
#define DW_MASK  (DW_SIZE - 1)
#define DH_BITS  15
#define DH_SIZE  (1u << DH_BITS)
#define D_NIL    0xFFFFFFFFu
#define D_MINM   3
#define D_MAXM   258

struct DeflWork {
    uint32_t head[DH_SIZE];       /* the last position with each hash */
    uint32_t prev[DW_SIZE];       /* the position before it with the same hash (by position mod window) */
};

DeflWork *defl_new(void) { return (DeflWork *)malloc(sizeof(DeflWork)); }
void defl_free(DeflWork *w) { free(w); }

uint32_t defl_adler32(uint32_t a, const uint8_t *p, size_t n)
{
    uint32_t s1 = a & 0xFFFF, s2 = a >> 16;
    while (n) {
        size_t k = n < 5552 ? n : 5552;   /* the most bytes before s2 can pass 2^32 */
        n -= k;
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521;
        s2 %= 65521;
    }
    return s2 << 16 | s1;
}

/* ------------------------------------------------------------ bits */
typedef struct { uint8_t *o; size_t n, max; uint64_t bits; unsigned nb; int over; } DBits;
static void db_put(DBits *b, uint32_t v, unsigned n)   /* LSB first */
{
    b->bits |= (uint64_t)v << b->nb;
    b->nb += n;
    while (b->nb >= 8) {
        if (b->n < b->max) b->o[b->n++] = (uint8_t)b->bits;
        else b->over = 1;
        b->bits >>= 8;
        b->nb -= 8;
    }
}
static uint32_t d_rev(uint32_t c, unsigned n)   /* a Huffman code goes MSB first */
{
    uint32_t r = 0;
    for (unsigned i = 0; i < n; i++) { r = r << 1 | (c & 1); c >>= 1; }
    return r;
}
/* a literal/length symbol in the fixed code (RFC 1951 3.2.6) */
static void d_sym(DBits *b, unsigned s)
{
    if (s < 144) db_put(b, d_rev(0x30 + s, 8), 8);
    else if (s < 256) db_put(b, d_rev(0x190 + (s - 144), 9), 9);
    else if (s < 280) db_put(b, d_rev(s - 256, 7), 7);
    else db_put(b, d_rev(0xC0 + (s - 280), 8), 8);
}
static const uint16_t d_lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                      67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t d_lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t d_dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                      1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t d_dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static void d_match(DBits *b, unsigned len, unsigned dist)   /* 3..258, 1..32768 */
{
    unsigned l = 28, d = 29;
    while (d_lbase[l] > len) l--;
    while (d_dbase[d] > dist) d--;
    d_sym(b, 257 + l);
    if (d_lext[l]) db_put(b, len - d_lbase[l], d_lext[l]);
    db_put(b, d_rev(d, 5), 5);
    if (d_dext[d]) db_put(b, dist - d_dbase[d], d_dext[d]);
}

/* ------------------------------------------------------------ LZ77 */
static uint32_t d_hash(const uint8_t *p)
{
    uint32_t x = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
    return (x * 2654435761u) >> (32 - DH_BITS);
}
static void d_insert(DeflWork *w, const uint8_t *in, uint32_t p)
{
    uint32_t h = d_hash(in + p);
    w->prev[p & DW_MASK] = w->head[h];
    w->head[h] = p;
}
/* in[0..n) as one fixed-Huffman block into b; b->over when it did not fit */
static void d_fixed(DeflWork *w, const uint8_t *in, uint32_t n, DBits *b)
{
    memset(w->head, 0xFF, sizeof w->head);
    db_put(b, 1, 1);   /* BFINAL */
    db_put(b, 1, 2);   /* BTYPE 01: fixed codes */
    uint32_t p = 0;
    while (p < n && !b->over) {
        unsigned best = 0, bdist = 0;
        if (n - p >= D_MINM) {
            unsigned maxl = n - p < D_MAXM ? n - p : D_MAXM;
            uint32_t cand = w->head[d_hash(in + p)];
            for (int chain = DEFL_CHAIN; cand != D_NIL && cand < p && p - cand <= DW_SIZE && chain > 0; chain--) {
                if (in[cand + best] == in[p + best]) {   /* best < maxl: both inside the input */
                    unsigned l = 0;
                    while (l < maxl && in[cand + l] == in[p + l]) l++;
                    if (l > best) { best = l; bdist = p - cand; if (l == maxl) break; }
                }
                uint32_t nc = w->prev[cand & DW_MASK];
                if (nc == D_NIL || nc >= cand) break;   /* the chain's end (or a slot reused: never newer) */
                cand = nc;
            }
            d_insert(w, in, p);
        }
        if (best >= D_MINM) {
            d_match(b, best, bdist);
            for (uint32_t q = p + 1; q < p + best && n - q >= D_MINM; q++) d_insert(w, in, q);
            p += best;
        } else {
            d_sym(b, in[p]);
            p++;
        }
    }
    d_sym(b, 256);   /* the block's end */
    if (b->nb) db_put(b, 0, 8 - b->nb);
}

size_t defl_zlib(DeflWork *w, const uint8_t *in, size_t n, uint8_t *out, size_t outmax)
{
    if (!w || n > DEFL_MAX_IN || outmax < defl_bound(n)) return 0;
    size_t blocks = n ? (n + 65534) / 65535 : 1, stored = 2 + n + 5 * blocks + 4;
    out[0] = 0x78;   /* deflate, a 32 KB window */
    out[1] = 0x01;   /* no dictionary, "fastest"; (0x78 << 8 | 0x01) % 31 == 0 */
    DBits b;
    memset(&b, 0, sizeof b);
    b.o = out + 2;
    b.max = stored > 6 ? stored - 6 : 0;   /* the fixed block must be smaller than stored blocks */
    d_fixed(w, in, (uint32_t)n, &b);
    size_t len;
    if (!b.over && b.n < b.max) len = 2 + b.n;
    else {   /* stored blocks: header byte (BFINAL on the last, BTYPE 00), LEN, NLEN, the bytes */
        len = 2;
        size_t at = 0;
        for (size_t i = 0; i < blocks; i++) {
            size_t k = n - at < 65535 ? n - at : 65535;
            out[len++] = i + 1 == blocks ? 1 : 0;
            out[len++] = (uint8_t)k;
            out[len++] = (uint8_t)(k >> 8);
            out[len++] = (uint8_t)~k;
            out[len++] = (uint8_t)(~k >> 8);
            if (k) memcpy(out + len, in + at, k);
            len += k;
            at += k;
        }
    }
    uint32_t a = defl_adler32(1, in, n);
    out[len++] = (uint8_t)(a >> 24);
    out[len++] = (uint8_t)(a >> 16);
    out[len++] = (uint8_t)(a >> 8);
    out[len++] = (uint8_t)a;
    return len;
}
