/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_seal.c - see net_seal.h. */
#include "net/net_seal.h"

static uint32_t seal_ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint32_t seal_rol32(uint32_t v, unsigned n) { return v << n | v >> (32u - n); }

#define SEAL_QR(a, b, c, d) do { \
    x[a] += x[b]; x[d] ^= x[a]; x[d] = seal_rol32(x[d], 16); \
    x[c] += x[d]; x[b] ^= x[c]; x[b] = seal_rol32(x[b], 12); \
    x[a] += x[b]; x[d] ^= x[a]; x[d] = seal_rol32(x[d], 8);  \
    x[c] += x[d]; x[b] ^= x[c]; x[b] = seal_rol32(x[b], 7);  \
} while (0)

/* One 64-byte block of key stream for state s (RFC 8439 2.3). */
static void seal_block(const uint32_t s[16], uint8_t out[64])
{
    uint32_t x[16];
    for (int i = 0; i < 16; i++) x[i] = s[i];
    for (int r = 0; r < 10; r++) {
        SEAL_QR(0, 4, 8, 12); SEAL_QR(1, 5, 9, 13); SEAL_QR(2, 6, 10, 14); SEAL_QR(3, 7, 11, 15);
        SEAL_QR(0, 5, 10, 15); SEAL_QR(1, 6, 11, 12); SEAL_QR(2, 7, 8, 13); SEAL_QR(3, 4, 9, 14);
    }
    for (int i = 0; i < 16; i++) {
        uint32_t v = x[i] + s[i];
        out[4 * i] = (uint8_t)v; out[4 * i + 1] = (uint8_t)(v >> 8);
        out[4 * i + 2] = (uint8_t)(v >> 16); out[4 * i + 3] = (uint8_t)(v >> 24);
    }
}

void seal_chacha20(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                   const uint8_t *in, uint8_t *out, size_t n)
{
    uint32_t s[16] = { 0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u };   /* "expand 32-byte k" */
    for (int i = 0; i < 8; i++) s[4 + i] = seal_ld32(key + 4 * i);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13 + i] = seal_ld32(nonce + 4 * i);
    uint8_t ks[64];
    for (size_t off = 0; off < n; off += 64) {
        seal_block(s, ks);
        s[12]++;
        size_t k = n - off < 64 ? n - off : 64;
        for (size_t i = 0; i < k; i++) out[off + i] = (uint8_t)(in[off + i] ^ ks[i]);
    }
}

/* ---------------------------------------------------------- Poly1305
 * RFC 8439 2.5, in five 26-bit limbs: h = (h + block) * r mod 2^130 - 5,
 * then tag = (h + s) mod 2^128. */
typedef struct { uint32_t r[5], h[5], s[4]; } SealPoly;
static void seal_poly_init(SealPoly *p, const uint8_t key[32])
{
    p->r[0] = seal_ld32(key) & 0x3ffffffu;              /* r clamped (2.5.1) */
    p->r[1] = (seal_ld32(key + 3) >> 2) & 0x3ffff03u;
    p->r[2] = (seal_ld32(key + 6) >> 4) & 0x3ffc0ffu;
    p->r[3] = (seal_ld32(key + 9) >> 6) & 0x3f03fffu;
    p->r[4] = (seal_ld32(key + 12) >> 8) & 0x00fffffu;
    for (int i = 0; i < 5; i++) p->h[i] = 0;
    for (int i = 0; i < 4; i++) p->s[i] = seal_ld32(key + 16 + 4 * i);
}
/* one 16-byte block; hibit 1 << 24 for a whole block (its 2^128 bit) */
static void seal_poly_block(SealPoly *p, const uint8_t m[16], uint32_t hibit)
{
    const uint32_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], r3 = p->r[3], r4 = p->r[4];
    const uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;
    uint32_t h0 = p->h[0] + (seal_ld32(m) & 0x3ffffffu);
    uint32_t h1 = p->h[1] + ((seal_ld32(m + 3) >> 2) & 0x3ffffffu);
    uint32_t h2 = p->h[2] + ((seal_ld32(m + 6) >> 4) & 0x3ffffffu);
    uint32_t h3 = p->h[3] + ((seal_ld32(m + 9) >> 6) & 0x3ffffffu);
    uint32_t h4 = p->h[4] + ((seal_ld32(m + 12) >> 8) | hibit);
    uint64_t d0 = (uint64_t)h0 * r0 + (uint64_t)h1 * s4 + (uint64_t)h2 * s3 + (uint64_t)h3 * s2 + (uint64_t)h4 * s1;
    uint64_t d1 = (uint64_t)h0 * r1 + (uint64_t)h1 * r0 + (uint64_t)h2 * s4 + (uint64_t)h3 * s3 + (uint64_t)h4 * s2;
    uint64_t d2 = (uint64_t)h0 * r2 + (uint64_t)h1 * r1 + (uint64_t)h2 * r0 + (uint64_t)h3 * s4 + (uint64_t)h4 * s3;
    uint64_t d3 = (uint64_t)h0 * r3 + (uint64_t)h1 * r2 + (uint64_t)h2 * r1 + (uint64_t)h3 * r0 + (uint64_t)h4 * s4;
    uint64_t d4 = (uint64_t)h0 * r4 + (uint64_t)h1 * r3 + (uint64_t)h2 * r2 + (uint64_t)h3 * r1 + (uint64_t)h4 * r0;
    uint32_t c;
    c = (uint32_t)(d0 >> 26); h0 = (uint32_t)d0 & 0x3ffffffu; d1 += c;
    c = (uint32_t)(d1 >> 26); h1 = (uint32_t)d1 & 0x3ffffffu; d2 += c;
    c = (uint32_t)(d2 >> 26); h2 = (uint32_t)d2 & 0x3ffffffu; d3 += c;
    c = (uint32_t)(d3 >> 26); h3 = (uint32_t)d3 & 0x3ffffffu; d4 += c;
    c = (uint32_t)(d4 >> 26); h4 = (uint32_t)d4 & 0x3ffffffu;
    h0 += c * 5; c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2; p->h[3] = h3; p->h[4] = h4;
}
/* m[0..n) as whole blocks, a last part zero-padded to 16 bytes (the
 * AEAD's pad16: the padding is part of the message, hibit set) */
static void seal_poly_pad16(SealPoly *p, const uint8_t *m, size_t n)
{
    size_t i = 0;
    for (; i + 16 <= n; i += 16) seal_poly_block(p, m + i, 1u << 24);
    if (i < n) {
        uint8_t b[16] = { 0 };
        for (size_t j = 0; i + j < n; j++) b[j] = m[i + j];
        seal_poly_block(p, b, 1u << 24);
    }
}
static void seal_poly_finish(SealPoly *p, uint8_t tag[SEAL_TAG])
{
    uint32_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2], h3 = p->h[3], h4 = p->h[4], c;
    c = h1 >> 26; h1 &= 0x3ffffffu; h2 += c;
    c = h2 >> 26; h2 &= 0x3ffffffu; h3 += c;
    c = h3 >> 26; h3 &= 0x3ffffffu; h4 += c;
    c = h4 >> 26; h4 &= 0x3ffffffu; h0 += c * 5;
    c = h0 >> 26; h0 &= 0x3ffffffu; h1 += c;
    /* g = h + 5 - 2^130: h if g < 0, else g (no branch on the value) */
    uint32_t g0 = h0 + 5; c = g0 >> 26; g0 &= 0x3ffffffu;
    uint32_t g1 = h1 + c; c = g1 >> 26; g1 &= 0x3ffffffu;
    uint32_t g2 = h2 + c; c = g2 >> 26; g2 &= 0x3ffffffu;
    uint32_t g3 = h3 + c; c = g3 >> 26; g3 &= 0x3ffffffu;
    uint32_t g4 = h4 + c - (1u << 26);
    uint32_t keep_g = (g4 >> 31) - 1u;   /* all ones when g >= 0 */
    h0 = (h0 & ~keep_g) | (g0 & keep_g); h1 = (h1 & ~keep_g) | (g1 & keep_g);
    h2 = (h2 & ~keep_g) | (g2 & keep_g); h3 = (h3 & ~keep_g) | (g3 & keep_g);
    h4 = (h4 & ~keep_g) | (g4 & keep_g);
    uint32_t w[4] = { h0 | h1 << 26, h1 >> 6 | h2 << 20, h2 >> 12 | h3 << 14, h3 >> 18 | h4 << 8 };
    uint64_t f = 0;
    for (int i = 0; i < 4; i++) {
        f += (uint64_t)w[i] + p->s[i];
        tag[4 * i] = (uint8_t)f; tag[4 * i + 1] = (uint8_t)(f >> 8);
        tag[4 * i + 2] = (uint8_t)(f >> 16); tag[4 * i + 3] = (uint8_t)(f >> 24);
        f >>= 32;
    }
    for (int i = 0; i < 5; i++) p->h[i] = p->r[i] = 0;
}

void seal_poly1305(uint8_t tag[SEAL_TAG], const uint8_t key[32], const uint8_t *m, size_t n)
{
    SealPoly p;
    seal_poly_init(&p, key);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) seal_poly_block(&p, m + i, 1u << 24);
    if (i < n) {   /* the last part: a 1 byte after it, then zeros, no 2^128 bit */
        uint8_t b[16] = { 0 };
        size_t j = 0;
        for (; i + j < n; j++) b[j] = m[i + j];
        b[j] = 1;
        seal_poly_block(&p, b, 0);
    }
    seal_poly_finish(&p, tag);
}

/* ------------------------------------------------- the AEAD (2.8) */
static void seal_aead_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t an,
                          const uint8_t *ct, size_t n, uint8_t tag[SEAL_TAG])
{
    static const uint8_t zero[32] = { 0 };
    uint8_t otk[32], len[16];
    seal_chacha20(key, nonce, 0, zero, otk, sizeof otk);   /* the one-time key: block 0 (2.6) */
    SealPoly p;
    seal_poly_init(&p, otk);
    seal_poly_pad16(&p, aad, an);
    seal_poly_pad16(&p, ct, n);
    for (int i = 0; i < 8; i++) { len[i] = (uint8_t)((uint64_t)an >> (8 * i)); len[8 + i] = (uint8_t)((uint64_t)n >> (8 * i)); }
    seal_poly_block(&p, len, 1u << 24);
    seal_poly_finish(&p, tag);
    for (int i = 0; i < 32; i++) otk[i] = 0;
}
void seal_aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t an,
                    const uint8_t *pt, size_t n, uint8_t *ct, uint8_t tag[SEAL_TAG])
{
    seal_chacha20(key, nonce, 1, pt, ct, n);
    seal_aead_tag(key, nonce, aad, an, ct, n, tag);
}
int seal_aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t an,
                   const uint8_t *ct, size_t n, const uint8_t tag[SEAL_TAG], uint8_t *pt)
{
    uint8_t want[SEAL_TAG];
    seal_aead_tag(key, nonce, aad, an, ct, n, want);
    if (!seal_equal(want, tag, SEAL_TAG)) return 0;
    seal_chacha20(key, nonce, 1, ct, pt, n);
    return 1;
}

int seal_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}
