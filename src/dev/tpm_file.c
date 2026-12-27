/* SPDX-License-Identifier: GPL-3.0-or-later */
/* tpm_file.c - see tpm_file.h. */
#include "dev/tpm_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const TpmCrypt *tpm_crypt;
int g_tpm_protect;

void tpmf_wipe(void *p, size_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (p && n--) *v++ = 0;
}
void tpmf_free(void *p, size_t n)
{
    tpmf_wipe(p, n);
    free(p);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static int uuid_set(const uint8_t u[16]) { for (int i = 0; i < 16; i++) if (u[i]) return 1; return 0; }

int tpmf_is_protected(const uint8_t *f, size_t n)
{
    return n >= 8 && !memcmp(f, TPMF_MAGIC, 8);
}

/* DPAPI's entropy: the tag, the VM's UUID, the header's first 16 bytes */
static void tpmf_entropy(uint8_t ent[48], const uint8_t uuid[16], const uint8_t hdr[16])
{
    memcpy(ent, TPMF_TAG, 16);
    memcpy(ent + 16, uuid, 16);
    memcpy(ent + 32, hdr, 16);
}

int tpmf_seal(const TpmCrypt *c, const uint8_t uuid[16], const uint8_t *st, size_t n,
              uint8_t **out, size_t *outn, char *err, size_t errn)
{
    uint8_t hdr[16], ent[48], *blob = NULL;
    size_t bn = 0;
    *out = NULL; *outn = 0;
    if (!c) { snprintf(err, errn, "this build of vslop cannot encrypt (no DPAPI: only the Windows build can)"); return 0; }
    if (n > TPMF_STATE_MAX) { snprintf(err, errn, "the TPM's state is too large (%zu bytes)", n); return 0; }
    memcpy(hdr, TPMF_MAGIC, 8);
    put32(hdr + 8, TPMF_VERSION);
    put32(hdr + 12, TPMF_F_USER);
    tpmf_entropy(ent, uuid, hdr);
    if (!c->seal(st, n, ent, sizeof ent, &blob, &bn, err, errn)) return 0;
    if (bn > TPMF_STATE_MAX - TPMF_HDR) {
        snprintf(err, errn, "the encrypted state is too large (%zu bytes)", bn);
        free(blob);
        return 0;
    }
    uint8_t *f = (uint8_t *)malloc(TPMF_HDR + bn);
    if (!f) { snprintf(err, errn, "out of memory"); free(blob); return 0; }
    memcpy(f, hdr, 16);
    put32(f + 16, (uint32_t)bn);
    memcpy(f + TPMF_HDR, blob, bn);
    free(blob);   /* ciphertext: nothing to wipe */
    *out = f; *outn = TPMF_HDR + bn;
    return 1;
}

int tpmf_unseal(const TpmCrypt *c, const uint8_t uuid[16], const uint8_t *f, size_t n,
                uint8_t **st, size_t *stn, char *err, size_t errn)
{
    uint8_t ent[48];
    *st = NULL; *stn = 0;
    if (!tpmf_is_protected(f, n)) { snprintf(err, errn, "not an encrypted TPM state file"); return 0; }
    if (n < TPMF_HDR) { snprintf(err, errn, "the file is cut short (%zu bytes, the header alone is %u)", n, TPMF_HDR); return 0; }
    if (n > TPMF_STATE_MAX) { snprintf(err, errn, "the file is too large (%zu bytes)", n); return 0; }
    uint32_t ver = get32(f + 8), flags = get32(f + 12), bn = get32(f + 16);
    if (ver != TPMF_VERSION) { snprintf(err, errn, "the file is in format %u, written by a newer vslop (this one reads %u)", ver, TPMF_VERSION); return 0; }
    if (flags != TPMF_F_USER) { snprintf(err, errn, "the file's flags (%08X) are not ones this vslop knows (written by a newer vslop, or damaged)", flags); return 0; }
    if (bn != n - TPMF_HDR) { snprintf(err, errn, "the file's length field (%u) does not match its size (%zu bytes): cut short or damaged", bn, n); return 0; }
    if (!c) { snprintf(err, errn, "only vslop on Windows, as the user who encrypted it, can (DPAPI)"); return 0; }
    if (!uuid_set(uuid)) { snprintf(err, errn, "it is bound to the VM's UUID, and this machine has none (-uuid)"); return 0; }
    tpmf_entropy(ent, uuid, f);
    uint8_t *p = NULL;
    size_t pn = 0;
    if (!c->unseal(f + TPMF_HDR, bn, ent, sizeof ent, &p, &pn, err, errn)) return 0;
    if (pn > TPMF_STATE_MAX) { snprintf(err, errn, "the decrypted state is too large (%zu bytes)", pn); tpmf_free(p, pn); return 0; }
    *st = p; *stn = pn;
    return 1;
}

int tpmf_load(const TpmCrypt *c, int want, const uint8_t uuid[16], const char *path,
              const uint8_t *f, size_t n, uint8_t **st, size_t *stn, int *convert,
              char *err, size_t errn)
{
    *st = NULL; *stn = 0; *convert = 0;
    if (!n) return 1;                      /* no state yet: written in the wanted form */
    if (tpmf_is_protected(f, n)) {
        char why[300];
        if (!tpmf_unseal(c, uuid, f, n, st, stn, why, sizeof why)) {
            /* short enough for die()'s 512 bytes with a long path */
            snprintf(err, errn,
                     "%s: the TPM's state is encrypted and does not open here: %s. vslop does not start: a new, empty TPM "
                     "would lose its keys (BitLocker, Windows Hello). Start the VM as the Windows user who encrypted it, on "
                     "that computer (-tpm-protect none there decrypts it); if the keys are not needed, move the file away "
                     "for a new TPM", path, why);
            return 0;
        }
        *convert = want != TPM_PROTECT_USER;
        return 1;
    }
    if (n > TPMF_STATE_MAX) { snprintf(err, errn, "%s: too large for a TPM state file", path); return 0; }
    uint8_t *p = (uint8_t *)malloc(n);
    if (!p) { snprintf(err, errn, "%s: out of memory", path); return 0; }
    memcpy(p, f, n);
    *st = p; *stn = n;
    *convert = want == TPM_PROTECT_USER;
    return 1;
}

int tpmf_check(const TpmCrypt *c, const uint8_t uuid[16], char *err, size_t errn)
{
    static const uint8_t probe[16] = "vslop TPM probe";
    uint8_t *f = NULL, *back = NULL;
    size_t fn = 0, bn = 0;
    if (!c) { snprintf(err, errn, "only vslop on Windows can encrypt the TPM's state (with Windows' DPAPI, for the Windows user)"); return 0; }
    if (!uuid_set(uuid)) {
        snprintf(err, errn, "the encrypted state is bound to the VM's UUID, and this machine has none: give it one "
                 "(-uuid, vm.cfg uuid; vslop-manager gives every VM one)");
        return 0;
    }
    if (!tpmf_seal(c, uuid, probe, sizeof probe, &f, &fn, err, errn)) return 0;
    int ok = tpmf_unseal(c, uuid, f, fn, &back, &bn, err, errn);
    if (ok && (bn != sizeof probe || memcmp(back, probe, bn))) {
        snprintf(err, errn, "DPAPI gave back other bytes than it was given");
        ok = 0;
    }
    free(f);
    tpmf_free(back, bn);
    return ok;
}
