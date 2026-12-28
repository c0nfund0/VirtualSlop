// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_tpm_file.c - the TPM state file's two forms (src/dev/tpm_file.c,
 * -tpm-protect): header, encryption round trip, refusals, conversion
 * decisions, hostile files. Built twice by tests/test_tpm_file.sh:
 *   POSIX, with tests/stub_tpm_crypt.h for DPAPI (also under ASan+UBSan);
 *   Windows (MinGW, -DREAL_DPAPI) with src/host/tpm_dpapi_win.c, run under
 *   Wine (Wine implements CryptProtectData) or on Windows.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/tpm_file.h"
#ifdef REAL_DPAPI
#define STUB_CRYPT 0
#define CRYPT (&host_tpm_dpapi)
#define CRYPT_NAME "DPAPI"
#else
#include "stub_tpm_crypt.h"
#define STUB_CRYPT 1
#define CRYPT (&stub_tpm_crypt)
#define CRYPT_NAME "stub"
#endif

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint8_t uuid_a[16] = { 0x6f, 0x1c, 0x2a, 0x90, 0x4b, 0xe3, 0x4a, 0x5e, 0x9d, 0x0c, 0x1b, 0x2c, 0x3d, 0x4e, 0x5f, 0x60 };
static const uint8_t uuid_b[16] = { 0x6f, 0x1c, 0x2a, 0x90, 0x4b, 0xe3, 0x4a, 0x5e, 0x9d, 0x0c, 0x1b, 0x2c, 0x3d, 0x4e, 0x5f, 0x61 };
static const uint8_t uuid_0[16];

/* a plain state as libtpms starts one: a 0 byte (its blob version), then data */
static uint8_t plain[3000];
static void make_plain(void)
{
    uint32_t x = 12345;
    for (size_t i = 0; i < sizeof plain; i++) { x = x * 1103515245u + 12345u; plain[i] = (uint8_t)(x >> 16); }
    plain[0] = 0; plain[1] = 3;
}

static int unseal_ok(const uint8_t *f, size_t n, const uint8_t *uuid, char *err, size_t errn)
{
    uint8_t *st; size_t sn;
    int ok = tpmf_unseal(CRYPT, uuid, f, n, &st, &sn, err, errn);
    if (ok) {
        ok = sn == sizeof plain && !memcmp(st, plain, sn) ? 1 : 2;
        tpmf_free(st, sn);
    }
    return ok;
}

static void round_trip(void)
{
    uint8_t *f; size_t fn;
    char err[600];
    CHECK(tpmf_seal(CRYPT, uuid_a, plain, sizeof plain, &f, &fn, err, sizeof err), "seal: %s", err);
    CHECK(fn > TPMF_HDR && tpmf_is_protected(f, fn) && !memcmp(f, "vslopTPM", 8), "header magic");
    CHECK(f[8] == 1 && !f[9] && !f[10] && !f[11], "version 1");
    CHECK(f[12] == 1 && !f[13] && !f[14] && !f[15], "flags: user");
    uint32_t bl = (uint32_t)f[16] | (uint32_t)f[17] << 8 | (uint32_t)f[18] << 16 | (uint32_t)f[19] << 24;
    CHECK(bl == fn - TPMF_HDR, "length field %u, file %zu", bl, fn);
    /* the plain bytes are not in the file */
    int found = 0;
    for (size_t i = 0; i + 32 <= fn; i++) if (!memcmp(f + i, plain + 100, 32)) found = 1;
    CHECK(!found, "the state's bytes are readable in the encrypted file");
    CHECK(unseal_ok(f, fn, uuid_a, err, sizeof err) == 1, "round trip: %s", err);
    /* another VM's UUID: refused */
    CHECK(!unseal_ok(f, fn, uuid_b, err, sizeof err), "opened with another VM's UUID");
    CHECK(!unseal_ok(f, fn, uuid_0, err, sizeof err) && strstr(err, "UUID"), "no UUID: %s", err);
    /* every byte of the file changed in turn: refused, never other data.
     * vslop's header and the encrypted data are all bound; DPAPI's own
     * blob has a few fields its check does not cover (Wine: 78 bytes of
     * its outer header and description), so a change there may still open
     * to the same state, which is harmless. In vslop's header or the stub's
     * blob, every change is refused. */
    int opened = 0, changed = 0;
    for (size_t i = 8; i < fn; i++) {
        f[i] ^= 0x40;
        int r = unseal_ok(f, fn, uuid_a, err, sizeof err);
        if (r == 2) changed++;
        if (r && (i < TPMF_HDR || STUB_CRYPT)) opened++;
        f[i] ^= 0x40;
    }
    CHECK(!changed, "%d single-byte changes opened to other data", changed);
    CHECK(!opened, "%d single-byte changes still opened", opened);
    /* the header's fields, each with its own reason */
    f[8] = 2;  CHECK(!unseal_ok(f, fn, uuid_a, err, sizeof err) && strstr(err, "newer vslop"), "version 2: %s", err); f[8] = 1;
    f[13] = 1; CHECK(!unseal_ok(f, fn, uuid_a, err, sizeof err) && strstr(err, "flags"), "flags: %s", err); f[13] = 0;
    f[16]++;   CHECK(!unseal_ok(f, fn, uuid_a, err, sizeof err) && strstr(err, "length"), "length: %s", err); f[16]--;
    /* cut short at every length: refused (a few bytes not starting with the magic are "plain") */
    int bad = 0;
    for (size_t n = 0; n < fn; n++) if (unseal_ok(f, n, uuid_a, err, sizeof err)) bad++;
    CHECK(!bad, "%d truncations opened", bad);
    CHECK(unseal_ok(f, fn, uuid_a, err, sizeof err) == 1, "the file was left changed: %s", err);
    /* a blob moved into another VM's file (header kept, blob from a seal for B) */
    uint8_t *g; size_t gn;
    CHECK(tpmf_seal(CRYPT, uuid_b, plain, sizeof plain, &g, &gn, err, sizeof err), "seal B: %s", err);
    CHECK(!unseal_ok(g, gn, uuid_a, err, sizeof err), "VM B's file opened as VM A");
    CHECK(unseal_ok(g, gn, uuid_b, err, sizeof err) == 1, "VM B's file: %s", err);
    /* the Linux build: no crypt layer, a clear refusal */
    uint8_t *st; size_t sn;
    CHECK(!tpmf_unseal(NULL, uuid_a, f, fn, &st, &sn, err, sizeof err) && strstr(err, "Windows"), "no DPAPI: %s", err);
    CHECK(!tpmf_seal(NULL, uuid_a, plain, 10, &st, &sn, err, sizeof err), "sealed without DPAPI");
    /* an empty state seals and opens */
    CHECK(tpmf_seal(CRYPT, uuid_a, plain, 0, &st, &sn, err, sizeof err), "seal empty: %s", err);
    uint8_t *e; size_t en = 99;
    CHECK(tpmf_unseal(CRYPT, uuid_a, st, sn, &e, &en, err, sizeof err) && en == 0, "empty: %s", err);
    tpmf_free(e, en);
    free(st);
    free(f); free(g);
    printf("%s: round trip; another VM's UUID, no UUID, every changed byte, each header field, every truncation and "
           "a blob from another VM refused\n", CRYPT_NAME);
}

static void decisions(void)
{
    uint8_t *f, *st; size_t fn, sn;
    int conv;
    char err[1500];
    CHECK(tpmf_seal(CRYPT, uuid_a, plain, sizeof plain, &f, &fn, err, sizeof err), "seal: %s", err);
    /* empty file: nothing to convert either way */
    CHECK(tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_a, "x.tpm", NULL, 0, &st, &sn, &conv, err, sizeof err) && !st && !sn && !conv, "empty, user");
    CHECK(tpmf_load(NULL, TPM_PROTECT_NONE, uuid_0, "x.tpm", NULL, 0, &st, &sn, &conv, err, sizeof err) && !conv, "empty, none");
    /* plain, protection off: as before */
    CHECK(tpmf_load(CRYPT, TPM_PROTECT_NONE, uuid_a, "x.tpm", plain, sizeof plain, &st, &sn, &conv, err, sizeof err) &&
          sn == sizeof plain && !memcmp(st, plain, sn) && !conv, "plain, none");
    tpmf_free(st, sn);
    CHECK(tpmf_load(NULL, TPM_PROTECT_NONE, uuid_0, "x.tpm", plain, sizeof plain, &st, &sn, &conv, err, sizeof err) && !conv,
          "plain without a crypt layer (Linux)");
    tpmf_free(st, sn);
    /* plain, protection turned on: converted */
    CHECK(tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_a, "x.tpm", plain, sizeof plain, &st, &sn, &conv, err, sizeof err) &&
          sn == sizeof plain && !memcmp(st, plain, sn) && conv, "plain, user: convert");
    tpmf_free(st, sn);
    /* protected, on: opened, no conversion */
    CHECK(tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_a, "x.tpm", f, fn, &st, &sn, &conv, err, sizeof err) &&
          sn == sizeof plain && !memcmp(st, plain, sn) && !conv, "protected, user: %s", err);
    tpmf_free(st, sn);
    /* protected, turned off: opened, converted back */
    CHECK(tpmf_load(CRYPT, TPM_PROTECT_NONE, uuid_a, "x.tpm", f, fn, &st, &sn, &conv, err, sizeof err) &&
          sn == sizeof plain && !memcmp(st, plain, sn) && conv, "protected, none: %s", err);
    tpmf_free(st, sn);
    /* protected, cannot be opened: refused with why and what to do, never an empty state */
    st = (uint8_t *)1;
    CHECK(!tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_b, "x.tpm", f, fn, &st, &sn, &conv, err, sizeof err) && !st &&
          strstr(err, "x.tpm") && strstr(err, "BitLocker") && strstr(err, "-tpm-protect none"), "other UUID: %s", err);
    {   /* the whole reason fits die()'s 512 bytes, with a 60-character path */
        const char *lp = "C:\\Users\\someone\\vslop VMs\\Windows 11 work\\tpm.state.......";
        CHECK(!tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_b, lp, f, fn, &st, &sn, &conv, err, sizeof err) && strlen(err) < 500 &&
              strstr(err, "move the file away for a new TPM"), "refusal too long for die() (%zu bytes): %s", strlen(err), err);
        CHECK(!tpmf_load(NULL, TPM_PROTECT_USER, uuid_b, lp, f, fn, &st, &sn, &conv, err, sizeof err) && strlen(err) < 500,
              "refusal (no DPAPI) too long for die() (%zu bytes)", strlen(err));
    }
    CHECK(!tpmf_load(CRYPT, TPM_PROTECT_NONE, uuid_b, "x.tpm", f, fn, &st, &sn, &conv, err, sizeof err) && !st,
          "other UUID, turning off");
    CHECK(!tpmf_load(NULL, TPM_PROTECT_NONE, uuid_a, "x.tpm", f, fn, &st, &sn, &conv, err, sizeof err) && strstr(err, "Windows"),
          "Linux, a protected file: %s", err);
#ifndef REAL_DPAPI
    stub_crypt_user = 2;   /* another Windows user */
    CHECK(!tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_a, "x.tpm", f, fn, &st, &sn, &conv, err, sizeof err), "another user opened it");
    stub_crypt_user = 1;
#endif
    /* the check made before the sandbox */
    CHECK(tpmf_check(CRYPT, uuid_a, err, sizeof err), "check: %s", err);
    CHECK(!tpmf_check(CRYPT, uuid_0, err, sizeof err) && strstr(err, "-uuid"), "check without a UUID: %s", err);
    CHECK(!tpmf_check(NULL, uuid_a, err, sizeof err) && strstr(err, "Windows"), "check without DPAPI: %s", err);
    free(f);
    printf("%s: empty, plain and encrypted files with protection on and off: kept, converted or refused as they should\n", CRYPT_NAME);
}

/* random files that start with the magic: refused or opened, never a crash
 * (ASan+UBSan build) */
static void hostile(void)
{
    uint8_t buf[512];
    uint32_t x = 777;
    int opened = 0;
    char err[600];
    for (int k = 0; k < 20000; k++) {
        size_t n = 8 + (size_t)(k % 120);
        memcpy(buf, "vslopTPM", 8);
        for (size_t i = 8; i < n; i++) { x = x * 1103515245u + 12345u; buf[i] = (uint8_t)(x >> 16); }
        if (k % 3 == 0 && n >= 20) { buf[8] = 1; buf[9] = buf[10] = buf[11] = 0; buf[12] = 1; buf[13] = buf[14] = buf[15] = 0; }
        if (k % 6 == 0 && n >= 20) { uint32_t l = (uint32_t)(n - 20); buf[16] = (uint8_t)l; buf[17] = (uint8_t)(l >> 8); buf[18] = buf[19] = 0; }
        uint8_t *st; size_t sn; int conv;
        if (tpmf_load(CRYPT, TPM_PROTECT_USER, uuid_a, "x.tpm", buf, n, &st, &sn, &conv, err, sizeof err)) { opened++; tpmf_free(st, sn); }
    }
    CHECK(!opened, "%d random files opened", opened);
    printf("%s: 20000 hostile files with the magic refused\n", CRYPT_NAME);
}

int main(void)
{
    make_plain();
    round_trip();
    decisions();
    hostile();
    uint8_t w[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    tpmf_wipe(w, sizeof w);
    CHECK(!w[0] && !w[7], "wipe");
    if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
    printf("%d checks passed\n", checks);
    return 0;
}
