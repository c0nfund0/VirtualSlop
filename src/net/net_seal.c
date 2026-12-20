/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_seal.c - see net_seal.h. */
#include "net/net_seal.h"

static uint32_t seal_ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t seal_ld64(const uint8_t *p) { return (uint64_t)seal_ld32(p) | (uint64_t)seal_ld32(p + 4) << 32; }
static uint32_t seal_rol32(uint32_t v, unsigned n) { return v << n | v >> (32u - n); }
static uint64_t seal_rol64(uint64_t v, unsigned n) { return v << n | v >> (64u - n); }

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

#define SIP_ROUND do { \
    v0 += v1; v1 = seal_rol64(v1, 13); v1 ^= v0; v0 = seal_rol64(v0, 32); \
    v2 += v3; v3 = seal_rol64(v3, 16); v3 ^= v2;                        \
    v0 += v3; v3 = seal_rol64(v3, 21); v3 ^= v0;                        \
    v2 += v1; v1 = seal_rol64(v1, 17); v1 ^= v2; v2 = seal_rol64(v2, 32); \
} while (0)

uint64_t seal_siphash(const uint8_t key[16], const uint8_t *p, size_t n)
{
    uint64_t k0 = seal_ld64(key), k1 = seal_ld64(key + 8);
    uint64_t v0 = k0 ^ 0x736f6d6570736575ull, v1 = k1 ^ 0x646f72616e646f6dull;
    uint64_t v2 = k0 ^ 0x6c7967656e657261ull, v3 = k1 ^ 0x7465646279746573ull;
    size_t whole = n & ~(size_t)7;
    for (size_t i = 0; i < whole; i += 8) {
        uint64_t m = seal_ld64(p + i);
        v3 ^= m; SIP_ROUND; SIP_ROUND; v0 ^= m;
    }
    uint64_t b = (uint64_t)n << 56;
    for (size_t i = 0; i < (n & 7); i++) b |= (uint64_t)p[whole + i] << (8 * i);
    v3 ^= b; SIP_ROUND; SIP_ROUND; v0 ^= b;
    v2 ^= 0xff;
    SIP_ROUND; SIP_ROUND; SIP_ROUND; SIP_ROUND;
    return v0 ^ v1 ^ v2 ^ v3;
}

int seal_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}
