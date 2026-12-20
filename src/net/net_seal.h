/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * net_seal.h - the two primitives the internal network (net_inet.h) seals
 * its datagrams with, written from their specifications, no library:
 *
 *  - ChaCha20 (RFC 8439 section 2.4: 256-bit key, 96-bit nonce, 32-bit
 *    block counter) for confidentiality;
 *  - SipHash-2-4 (Aumasson and Bernstein, 2012: 128-bit key, 64-bit tag)
 *    as the message authentication code, over the header and the
 *    ciphertext (encrypt-then-MAC).
 *
 * Both are checked against published vectors and against OpenSSL's
 * output in tests/test_net_inet.c. No state, no host calls, no locks.
 * Not for anything that needs more than a 64-bit tag: an attacker gets
 * one guess per datagram, and a wrong one is only counted and dropped.
 */
#ifndef VSLOP_NET_NET_SEAL_H
#define VSLOP_NET_NET_SEAL_H
#include <stddef.h>
#include <stdint.h>

/* out = in XOR the ChaCha20 key stream from block `counter` on (in and
 * out may be the same buffer). n at most 256 GB, far more than any use. */
void seal_chacha20(const uint8_t key[32], const uint8_t nonce[12], uint32_t counter,
                   const uint8_t *in, uint8_t *out, size_t n);
/* SipHash-2-4 of p[0..n) under key */
uint64_t seal_siphash(const uint8_t key[16], const uint8_t *p, size_t n);
/* 1 = the n bytes are equal; the time does not depend on where they differ */
int seal_equal(const uint8_t *a, const uint8_t *b, size_t n);

#endif /* VSLOP_NET_NET_SEAL_H */
