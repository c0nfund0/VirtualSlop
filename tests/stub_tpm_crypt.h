/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stub_tpm_crypt.h - a stand-in for DPAPI (dev/tpm_file.h's TpmCrypt) for
 * the POSIX tests: not encryption, but it behaves as DPAPI does where the
 * tests look. The blob is "STUB", the entropy's FNV-1a hash, the data
 * XORed with 0xA5 and an FNV-1a check over all of it: opened only with the
 * same entropy, a changed byte refused, the data not readable as it was.
 * stub_crypt_user: the "Windows user" the blob belongs to (a blob made for
 * another one is refused, as another user's key would be).
 */
#ifndef VSLOP_TESTS_STUB_TPM_CRYPT_H
#define VSLOP_TESTS_STUB_TPM_CRYPT_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/tpm_file.h"

static uint8_t stub_crypt_user = 1;
static int stub_crypt_calls;

static uint64_t stub_fnv(uint64_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}
static int stub_seal(const uint8_t *in, size_t n, const uint8_t *ent, size_t entn,
                     uint8_t **out, size_t *outn, char *err, size_t errn)
{
    stub_crypt_calls++;
    uint8_t *p = (uint8_t *)malloc(n + 21);
    if (!p) { snprintf(err, errn, "out of memory"); return 0; }
    uint64_t e = stub_fnv(0xCBF29CE484222325ull, ent, entn);
    memcpy(p, "STUB", 4);
    p[4] = stub_crypt_user;
    memcpy(p + 5, &e, 8);
    for (size_t i = 0; i < n; i++) p[13 + i] = in[i] ^ 0xA5;
    uint64_t c = stub_fnv(0xCBF29CE484222325ull, p, n + 13);
    memcpy(p + 13 + n, &c, 8);
    *out = p; *outn = n + 21;
    return 1;
}
static int stub_unseal(const uint8_t *in, size_t n, const uint8_t *ent, size_t entn,
                       uint8_t **out, size_t *outn, char *err, size_t errn)
{
    stub_crypt_calls++;
    uint64_t e = stub_fnv(0xCBF29CE484222325ull, ent, entn), c;
    if (n < 21 || memcmp(in, "STUB", 4)) { snprintf(err, errn, "stub: not a blob"); return 0; }
    memcpy(&c, in + n - 8, 8);
    if (c != stub_fnv(0xCBF29CE484222325ull, in, n - 8)) { snprintf(err, errn, "stub: damaged"); return 0; }
    if (in[4] != stub_crypt_user) { snprintf(err, errn, "stub: another user's"); return 0; }
    if (memcmp(in + 5, &e, 8)) { snprintf(err, errn, "stub: other entropy"); return 0; }
    uint8_t *p = (uint8_t *)malloc(n - 21 ? n - 21 : 1);
    if (!p) { snprintf(err, errn, "out of memory"); return 0; }
    for (size_t i = 0; i < n - 21; i++) p[i] = in[13 + i] ^ 0xA5;
    *out = p; *outn = n - 21;
    return 1;
}
static const TpmCrypt stub_tpm_crypt = { stub_seal, stub_unseal };

#endif
