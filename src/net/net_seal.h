/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_seal.h - the AEAD the internal network (net_inet.h) seals its
 * datagrams with: ChaCha20-Poly1305 as RFC 8439 defines it (section 2.8),
 * written from the RFC, no library:
 *
 *  - ChaCha20 (2.4): 256-bit key, 96-bit nonce, 32-bit block counter;
 *  - Poly1305 (2.5): a one-time 256-bit key, 128-bit tag;
 *  - the AEAD (2.8): the one-time key from block 0, the plaintext
 *    encrypted from block 1, the tag over AAD || pad16 || ciphertext ||
 *    pad16 || len(AAD) || len(ciphertext) (64-bit little-endian each).
 *
 * The caller must never use one nonce twice under one key (net_inet.h
 * says how it does not). Checked against RFC 8439's test vectors and
 * Python's cryptography (tests/test_net_inet.c). No state, no host calls,
 * no locks.
 */
#ifndef VSLOP_NET_NET_SEAL_H
#define VSLOP_NET_NET_SEAL_H
#include <stddef.h>
#include <stdint.h>

#define SEAL_TAG 16u

/* out = in XOR the ChaCha20 key stream from block `counter` on (in and
 * out may be the same buffer). */
void seal_chacha20(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                   const uint8_t *in, uint8_t *out, size_t n);
/* Poly1305 of m[0..n) under the one-time key */
void seal_poly1305(uint8_t tag[SEAL_TAG], const uint8_t key[32], const uint8_t *m, size_t n);
/* AEAD_CHACHA20_POLY1305: pt[0..n) encrypted into ct (may be the same
 * buffer), tag over aad[0..an) and ct. */
void seal_aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t an,
                    const uint8_t *pt, size_t n, uint8_t *ct, uint8_t tag[SEAL_TAG]);
/* The tag is checked (constant time) before anything is decrypted: 1 =
 * authentic and pt[0..n) = the plaintext; 0 = refused, pt untouched. */
int seal_aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t an,
                   const uint8_t *ct, size_t n, const uint8_t tag[SEAL_TAG], uint8_t *pt);
/* 1 = the n bytes are equal; the time does not depend on where they differ */
int seal_equal(const uint8_t *a, const uint8_t *b, size_t n);

#endif /* VSLOP_NET_NET_SEAL_H */
