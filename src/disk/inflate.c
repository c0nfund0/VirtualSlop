/* SPDX-License-Identifier: GPL-3.0-or-later */
/* inflate.c - see inflate.h. Written for vslop from RFC 1950-1952, with a
 * 9-bit lookup table in front of the canonical decoder for speed. The code
 * tables are built and checked, and decoded bit by bit, as in Mark Adler's
 * puff.c (zlib's contrib/puff, version 2.3): if_build() is adapted from its
 * construct(), if_decode()'s loop after the table from its decode(), and
 * the rule for incomplete codes in if_dynamic() from its dynamic(). These
 * parts are altered from the original (marked here, as its licence asks);
 * its notice, which is kept with them:
 *
 *   Copyright (C) 2002-2013 Mark Adler, all rights reserved
 *   version 2.3, 21 Jan 2013
 *
 *   This software is provided 'as-is', without any express or implied
 *   warranty.  In no event will the author be held liable for any damages
 *   arising from the use of this software.
 *
 *   Permission is granted to anyone to use this software for any purpose,
 *   including commercial applications, and to alter it and redistribute it
 *   freely, subject to the following restrictions:
 *
 *   1. The origin of this software must not be misrepresented; you must not
 *      claim that you wrote the original software. If you use this software
 *      in a product, an acknowledgment in the product documentation would be
 *      appreciated but is not required.
 *   2. Altered source versions must be plainly marked as such, and must not be
 *      misrepresented as being the original software.
 *   3. This notice may not be removed or altered from any source distribution.
 */
#include "disk/inflate.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IF_IN    65536u
#define IF_OUT   (2u * INFL_WIN)
#define IF_MAXB  15
#define IF_FAST  9

typedef struct {
    int16_t count[IF_MAXB + 1];   /* codes of each length */
    int16_t symbol[288];          /* the symbols, ordered by code */
    uint16_t fast[1u << IF_FAST]; /* next IF_FAST bits -> (length << 9) | symbol; 0: a longer code */
} IfHuff;

typedef struct {
    InflIo *io;
    char *err; size_t errn;
    size_t inpos, inlen; int eof;
    uint64_t bitbuf; unsigned bitcnt;
    size_t pos, flushed;          /* in win[]: the last INFL_WIN bytes are kept for distances */
    uint64_t total;               /* output of this stream (gzip: this member) */
    uint32_t adler, crc;
    /* not cleared at the start (if_build() sets what it reads) */
    IfHuff lit, dist;
    uint8_t in[IF_IN];
    uint8_t win[IF_OUT];
} Infl;

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 2, 3)))
#elif defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static int if_fail(Infl *s, const char *fmt, ...);
static int if_fail(Infl *s, const char *fmt, ...)
{
    if (s->err[0]) return 0;   /* the first reason stays (a write callback may have set it) */
    va_list a;
    va_start(a, fmt);
    vsnprintf(s->err, s->errn, fmt, a);
    va_end(a);
    return 0;
}

/* ------------------------------------------------------------ checksums */
/* the CRC-32 table (polynomial 0xEDB88320), constant: no state shared between threads */
static const uint32_t if_crc_tab[256] = {
    0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u, 0x706AF48Fu,
    0xE963A535u, 0x9E6495A3u, 0x0EDB8832u, 0x79DCB8A4u, 0xE0D5E91Eu, 0x97D2D988u,
    0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u, 0x90BF1D91u, 0x1DB71064u, 0x6AB020F2u,
    0xF3B97148u, 0x84BE41DEu, 0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u,
    0x136C9856u, 0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u,
    0xFA0F3D63u, 0x8D080DF5u, 0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u, 0xA2677172u,
    0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu, 0x35B5A8FAu, 0x42B2986Cu,
    0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u, 0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u,
    0x26D930ACu, 0x51DE003Au, 0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u,
    0xCFBA9599u, 0xB8BDA50Fu, 0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u,
    0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du, 0x76DC4190u, 0x01DB7106u,
    0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu, 0x9FBFE4A5u, 0xE8B8D433u,
    0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu, 0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du,
    0x91646C97u, 0xE6635C01u, 0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu,
    0x6C0695EDu, 0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u, 0x65B0D9C6u, 0x12B7E950u,
    0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u, 0xFBD44C65u,
    0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u, 0x4ADFA541u, 0x3DD895D7u,
    0xA4D1C46Du, 0xD3D6F4FBu, 0x4369E96Au, 0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u,
    0x44042D73u, 0x33031DE5u, 0xAA0A4C5Fu, 0xDD0D7CC9u, 0x5005713Cu, 0x270241AAu,
    0xBE0B1010u, 0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
    0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u, 0x2EB40D81u,
    0xB7BD5C3Bu, 0xC0BA6CADu, 0xEDB88320u, 0x9ABFB3B6u, 0x03B6E20Cu, 0x74B1D29Au,
    0xEAD54739u, 0x9DD277AFu, 0x04DB2615u, 0x73DC1683u, 0xE3630B12u, 0x94643B84u,
    0x0D6D6A3Eu, 0x7A6A5AA8u, 0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u,
    0xF00F9344u, 0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu,
    0x196C3671u, 0x6E6B06E7u, 0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au, 0x67DD4ACCu,
    0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u, 0xD6D6A3E8u, 0xA1D1937Eu,
    0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u, 0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu,
    0xD80D2BDAu, 0xAF0A1B4Cu, 0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u,
    0x316E8EEFu, 0x4669BE79u, 0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u,
    0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu, 0xC5BA3BBEu, 0xB2BD0B28u,
    0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u, 0x2CD99E8Bu, 0x5BDEAE1Du,
    0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu, 0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu,
    0x72076785u, 0x05005713u, 0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u,
    0x92D28E9Bu, 0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u, 0x86D3D2D4u, 0xF1D4E242u,
    0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u, 0x18B74777u,
    0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu, 0x8F659EFFu, 0xF862AE69u,
    0x616BFFD3u, 0x166CCF45u, 0xA00AE278u, 0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u,
    0xA7672661u, 0xD06016F7u, 0x4969474Du, 0x3E6E77DBu, 0xAED16A4Au, 0xD9D65ADCu,
    0x40DF0B66u, 0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
    0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u, 0xCDD70693u,
    0x54DE5729u, 0x23D967BFu, 0xB3667A2Eu, 0xC4614AB8u, 0x5D681B02u, 0x2A6F2B94u,
    0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu, 0x2D02EF8Du,
};
uint32_t infl_crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) crc = if_crc_tab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
static uint32_t if_adler(uint32_t adler, const uint8_t *p, size_t n)
{
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (n) {
        size_t k = n < 5552 ? n : 5552;   /* no overflow of b before the modulo */
        n -= k;
        while (k--) { a += *p++; b += a; }
        a %= 65521u; b %= 65521u;
    }
    return b << 16 | a;
}

/* ------------------------------------------------------------ input */
static int if_byte(Infl *s)
{
    if (s->inpos == s->inlen) {
        if (s->eof) return -1;
        size_t got = 0;
        if (!s->io->read(s->io->rctx, s->in, IF_IN, &got) || got > IF_IN) { s->eof = 1; if_fail(s, "cannot read the compressed data"); return -1; }
        if (!got) { s->eof = 1; return -1; }
        s->inpos = 0; s->inlen = got;
    }
    return s->in[s->inpos++];
}
/* at least n (<= 32) bits in bitbuf; 0 = the input ended first */
static int if_need(Infl *s, unsigned n)
{
    while (s->bitcnt < n) {
        int c = if_byte(s);
        if (c < 0) return 0;
        s->bitbuf |= (uint64_t)c << s->bitcnt;
        s->bitcnt += 8;
    }
    return 1;
}
static int if_bits(Infl *s, unsigned n, unsigned *v)
{
    if (!if_need(s, n)) return if_fail(s, "the compressed data ends early");
    *v = (unsigned)(s->bitbuf & ((1ull << n) - 1));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return 1;
}
static void if_align(Infl *s) { unsigned k = s->bitcnt & 7; s->bitbuf >>= k; s->bitcnt -= k; }

/* ------------------------------------------------------------ output */
static int if_flush(Infl *s)
{
    size_t n = s->pos - s->flushed;
    if (!n) return 1;
    const uint8_t *p = s->win + s->flushed;
    InflIo *io = s->io;
    if (n > io->out_max || io->out_n > io->out_max - n)
        return if_fail(s, "the compressed data holds more than the %llu bytes it may", (unsigned long long)io->out_max);
    s->adler = if_adler(s->adler, p, n);
    s->crc = infl_crc32(s->crc, p, n);
    if (!io->write(io->wctx, p, n)) return if_fail(s, "the output cannot be written");
    io->out_n += n;
    s->flushed = s->pos;
    return 1;
}
static int if_put(Infl *s, uint8_t c)
{
    s->win[s->pos++] = c;
    s->total++;
    if (s->pos < IF_OUT) return 1;
    if (!if_flush(s)) return 0;
    memmove(s->win, s->win + INFL_WIN, INFL_WIN);   /* keep the window */
    s->pos = s->flushed = INFL_WIN;
    return 1;
}
static int if_copy(Infl *s, unsigned len, unsigned dist)
{
    if (dist > s->total || dist > INFL_WIN) return if_fail(s, "a distance too far back in the compressed data");
    while (len) {
        if (dist >= len && s->pos + len < IF_OUT) {   /* no overlap, no slide: one copy */
            memcpy(s->win + s->pos, s->win + s->pos - dist, len);
            s->pos += len; s->total += len;
            return 1;
        }
        if (!if_put(s, s->win[s->pos - dist])) return 0;   /* pos >= dist: the window keeps INFL_WIN after a slide */
        len--;
    }
    return 1;
}

/* ------------------------------------------------------------ codes */
/* 0 = complete; > 0 incomplete; < 0 over-subscribed (puff's construct()) */
static int if_build(IfHuff *h, const uint8_t *length, int n)
{
    int16_t offs[IF_MAXB + 1];
    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (int i = 0; i < n; i++) h->count[length[i]]++;
    if (h->count[0] == n) return 0;   /* no codes: decoding any fails */
    int left = 1;
    for (int len = 1; len <= IF_MAXB; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (int len = 1; len < IF_MAXB; len++) offs[len + 1] = (int16_t)(offs[len] + h->count[len]);
    for (int i = 0; i < n; i++) if (length[i]) h->symbol[offs[length[i]]++] = (int16_t)i;
    /* the lookup table: canonical codes in symbol[] order, bit-reversed (deflate sends codes MSB first) */
    unsigned code = 0, idx = 0;
    for (unsigned len = 1; len <= IF_FAST; len++) {
        for (int k = 0; k < h->count[len]; k++, code++) {
            unsigned rev = 0;
            for (unsigned b = 0; b < len; b++) rev |= ((code >> b) & 1u) << (len - 1 - b);
            uint16_t e = (uint16_t)(len << 9 | (unsigned)h->symbol[idx++]);
            for (unsigned f = rev; f < (1u << IF_FAST); f += 1u << len) h->fast[f] = e;
        }
        code <<= 1;
    }
    return left;
}
/* the next symbol, or -1 */
static int if_decode(Infl *s, const IfHuff *h)
{
    if (if_need(s, IF_FAST)) {
        unsigned e = h->fast[s->bitbuf & ((1u << IF_FAST) - 1)];
        if (e) {
            s->bitbuf >>= e >> 9;
            s->bitcnt -= e >> 9;
            return (int)(e & 511);
        }
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= IF_MAXB; len++) {
        unsigned b;
        if (!if_bits(s, 1, &b)) return -1;
        code |= (int)b;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    if_fail(s, "a bad code in the compressed data");
    return -1;
}

static const uint16_t if_lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t if_lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t if_dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const uint8_t if_dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int if_codes(Infl *s)
{
    for (;;) {
        int sym = if_decode(s, &s->lit);
        if (sym < 0) return 0;
        if (sym < 256) { if (!if_put(s, (uint8_t)sym)) return 0; continue; }
        if (sym == 256) return 1;
        sym -= 257;
        if (sym >= 29) return if_fail(s, "a bad length code in the compressed data");
        unsigned x, len, dist;
        if (!if_bits(s, if_lext[sym], &x)) return 0;
        len = if_lbase[sym] + x;
        int d = if_decode(s, &s->dist);
        if (d < 0) return 0;
        if (d >= 30) return if_fail(s, "a bad distance code in the compressed data");
        if (!if_bits(s, if_dext[d], &x)) return 0;
        dist = if_dbase[d] + x;
        if (!if_copy(s, len, dist)) return 0;
    }
}
static int if_stored(Infl *s)
{
    unsigned len, nlen;
    if_align(s);
    if (!if_bits(s, 16, &len) || !if_bits(s, 16, &nlen)) return 0;
    if (len != (~nlen & 0xFFFF)) return if_fail(s, "a stored block's length does not check");
    while (len && s->bitcnt) {   /* whole bytes still in the bit buffer */
        unsigned c;
        if (!if_bits(s, 8, &c) || !if_put(s, (uint8_t)c)) return 0;
        len--;
    }
    while (len) {
        int c = if_byte(s);
        if (c < 0) return if_fail(s, "the compressed data ends early");
        if (!if_put(s, (uint8_t)c)) return 0;
        len--;
    }
    return 1;
}
static int if_fixed(Infl *s)
{
    uint8_t l[320];
    int i = 0;
    for (; i < 144; i++) l[i] = 8;
    for (; i < 256; i++) l[i] = 9;
    for (; i < 280; i++) l[i] = 7;
    for (; i < 288; i++) l[i] = 8;
    if_build(&s->lit, l, 288);
    for (i = 0; i < 30; i++) l[i] = 5;
    if_build(&s->dist, l, 30);
    return if_codes(s);
}
static int if_dynamic(Infl *s)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t l[320];
    unsigned nlen, ndist, ncode, v;
    if (!if_bits(s, 5, &nlen) || !if_bits(s, 5, &ndist) || !if_bits(s, 4, &ncode)) return 0;
    nlen += 257; ndist += 1; ncode += 4;
    if (nlen > 286 || ndist > 30) return if_fail(s, "a bad code count in the compressed data");
    memset(l, 0, sizeof l);
    for (unsigned i = 0; i < ncode; i++) { if (!if_bits(s, 3, &v)) return 0; l[order[i]] = (uint8_t)v; }
    if (if_build(&s->lit, l, 19) != 0) return if_fail(s, "an incomplete code-length code in the compressed data");
    unsigned i = 0;
    while (i < nlen + ndist) {
        int sym = if_decode(s, &s->lit);
        if (sym < 0) return 0;
        if (sym < 16) { l[i++] = (uint8_t)sym; continue; }
        unsigned rep, val = 0;
        if (sym == 16) {
            if (!i) return if_fail(s, "a repeat with no length before it in the compressed data");
            val = l[i - 1];
            if (!if_bits(s, 2, &rep)) return 0;
            rep += 3;
        } else if (sym == 17) { if (!if_bits(s, 3, &rep)) return 0; rep += 3; }
        else { if (!if_bits(s, 7, &rep)) return 0; rep += 11; }
        if (i + rep > nlen + ndist) return if_fail(s, "too many lengths in the compressed data");
        while (rep--) l[i++] = (uint8_t)val;
    }
    if (!l[256]) return if_fail(s, "no end-of-block code in the compressed data");
    int e = if_build(&s->lit, l, (int)nlen);
    if (e && (e < 0 || (int)nlen != s->lit.count[0] + s->lit.count[1])) return if_fail(s, "a bad literal/length code in the compressed data");
    e = if_build(&s->dist, l + nlen, (int)ndist);
    if (e && (e < 0 || (int)ndist != s->dist.count[0] + s->dist.count[1])) return if_fail(s, "a bad distance code in the compressed data");
    return if_codes(s);
}
static int if_blocks(Infl *s)
{
    unsigned last, type;
    s->total = 0;
    do {
        if (!if_bits(s, 1, &last) || !if_bits(s, 2, &type)) return 0;
        int ok = type == 0 ? if_stored(s) : type == 1 ? if_fixed(s) : type == 2 ? if_dynamic(s)
                                                                       : if_fail(s, "a bad block type in the compressed data");
        if (!ok) return 0;
    } while (!last);
    return if_flush(s);
}
/* a whole byte-aligned little- or big-endian number of k bytes */
static int if_num(Infl *s, int k, int big, uint32_t *v)
{
    uint32_t r = 0;
    for (int i = 0; i < k; i++) {
        unsigned c;
        if (!if_bits(s, 8, &c)) return 0;
        r = big ? r << 8 | c : r | (uint32_t)c << (8 * i);
    }
    *v = r;
    return 1;
}
static int if_gzip_member(Infl *s)
{
    uint32_t id, cm, flg, x;
    if (!if_num(s, 2, 0, &id) || !if_num(s, 1, 0, &cm) || !if_num(s, 1, 0, &flg)) return 0;
    if (id != 0x8B1F || cm != 8 || (flg & 0xE0)) return if_fail(s, "not gzip data");
    if (!if_num(s, 4, 0, &x) || !if_num(s, 2, 0, &x)) return 0;   /* time, flags, OS */
    if (flg & 4) {   /* FEXTRA */
        uint32_t xl;
        if (!if_num(s, 2, 0, &xl)) return 0;
        while (xl--) if (!if_num(s, 1, 0, &x)) return 0;
    }
    for (int f = 8; f <= 16; f <<= 1)   /* FNAME, FCOMMENT: up to a zero byte */
        if (flg & (uint32_t)f) do { if (!if_num(s, 1, 0, &x)) return 0; } while (x);
    if ((flg & 2) && !if_num(s, 2, 0, &x)) return 0;   /* FHCRC */
    s->crc = 0;
    uint64_t before = s->io->out_n;
    if (!if_blocks(s)) return 0;
    if_align(s);
    uint32_t crc, isize;
    if (!if_num(s, 4, 0, &crc) || !if_num(s, 4, 0, &isize)) return 0;
    if (crc != s->crc) return if_fail(s, "the gzip data's CRC-32 does not match: the file is damaged");
    if (isize != (uint32_t)(s->io->out_n - before)) return if_fail(s, "the gzip data's length does not match: the file is damaged");
    return 1;
}

int infl_run(InflIo *io, int wrap, char *err, size_t errn)
{
    Infl *s = (Infl *)malloc(sizeof *s);
    char dummy[8];
    if (!err || !errn) { err = dummy; errn = sizeof dummy; }
    err[0] = 0;
    if (!s) { snprintf(err, errn, "out of memory"); return 0; }
    memset(s, 0, offsetof(Infl, lit));
    s->io = io; s->err = err; s->errn = errn;
    s->adler = 1;
    io->out_n = 0;
    int ok;
    if (wrap == INFL_GZIP) {
        ok = if_gzip_member(s);
        while (ok) {   /* more members, until the input ends */
            if_align(s);
            if (!s->bitcnt && !if_need(s, 8)) break;
            ok = if_gzip_member(s);
        }
    } else if (wrap == INFL_ZLIB) {
        uint32_t cmf, flg, chk;
        ok = if_num(s, 1, 0, &cmf) && if_num(s, 1, 0, &flg);
        if (ok && ((cmf & 15) != 8 || (cmf >> 4) > 7 || (cmf << 8 | flg) % 31)) ok = if_fail(s, "not zlib data");
        if (ok && (flg & 0x20)) ok = if_fail(s, "zlib data with a preset dictionary is not supported");
        ok = ok && if_blocks(s);
        if (ok) { if_align(s); ok = if_num(s, 4, 1, &chk); }
        if (ok && chk != s->adler) ok = if_fail(s, "the zlib data's Adler-32 does not match: the data is damaged");
    } else {
        ok = if_blocks(s);
    }
    if (!ok && !err[0]) snprintf(err, errn, "bad compressed data");
    free(s);
    return ok;
}

typedef struct { const uint8_t *p; size_t n, at; uint8_t *out; size_t outn, o; } IfMem;
static int if_mem_read(void *ctx, uint8_t *buf, size_t max, size_t *got)
{
    IfMem *m = (IfMem *)ctx;
    size_t k = m->n - m->at < max ? m->n - m->at : max;
    memcpy(buf, m->p + m->at, k);
    m->at += k;
    *got = k;
    return 1;
}
static int if_mem_write(void *ctx, const uint8_t *p, size_t n)
{
    IfMem *m = (IfMem *)ctx;
    if (n > m->outn - m->o) return 0;
    memcpy(m->out + m->o, p, n);
    m->o += n;
    return 1;
}
int infl_mem(const uint8_t *in, size_t n, int wrap, uint8_t *out, size_t outmax, size_t *outn, char *err, size_t errn)
{
    IfMem m = { in, n, 0, out, outmax, 0 };
    InflIo io;
    memset(&io, 0, sizeof io);
    io.read = if_mem_read; io.rctx = &m;
    io.write = if_mem_write; io.wctx = &m;
    io.out_max = outmax;
    int ok = infl_run(&io, wrap, err, errn);
    *outn = m.o;
    return ok;
}
