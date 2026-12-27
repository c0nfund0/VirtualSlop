/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * tpm_file.h - the TPM state file's two forms (-tpm FILE, -tpm-protect).
 *
 * Plain (every vslop, and the default): libtpms' permanent-state blob as
 * libtpms writes it, no header; it starts with a 0 byte (libtpms' blob
 * version). Empty: no state yet.
 *
 * Protected (-tpm-protect user, Windows only): the same blob encrypted for
 * the current Windows user with DPAPI (CryptProtectData), behind a header:
 *   0   8  magic "vslopTPM" (never the start of a plain blob)
 *   8   4  version, little-endian: 1
 *   12  4  flags: bit 0 = DPAPI, current user; any other bit set: refused
 *   16  4  length of the DPAPI blob that follows: exactly the rest
 *   20  .. the DPAPI blob
 * DPAPI's optional entropy is TPMF_TAG (16 bytes), the VM's SMBIOS UUID
 * (-uuid, 16 bytes) and the header's first 16 bytes: a blob opens only for
 * this vslop file, this VM and this header, so a blob moved to another
 * VM's file, or a header edited, is refused as DPAPI refuses a tampered
 * blob (it authenticates what it decrypts).
 *
 * What it protects against, and what not: docs/USAGE.md "Encrypting the
 * TPM's state". The file is untrusted input on read: the header is parsed
 * with bounds, sizes are capped at TPMF_STATE_MAX, and a file that starts
 * with the magic is never taken as plain.
 *
 * The encryption itself is the platform's (TpmCrypt; host side in
 * src/host/tpm_dpapi_win.c, set by src/vslop.c). The Linux build has none:
 * tpm_crypt stays NULL, -tpm-protect user is refused, and a protected file
 * is refused with the reason.
 */
#ifndef VSLOP_DEV_TPM_FILE_H
#define VSLOP_DEV_TPM_FILE_H
#include <stddef.h>
#include <stdint.h>

#define TPMF_MAGIC      "vslopTPM"
#define TPMF_HDR        20u
#define TPMF_VERSION    1u
#define TPMF_F_USER     1u               /* DPAPI, the current Windows user */
#define TPMF_STATE_MAX  (16u << 20)      /* a plain state or a protected file, at most */
#define TPMF_TAG        "vslop TPM state"   /* 15 characters + NUL = 16 bytes of the entropy */

/* The platform's per-user encryption (Windows: DPAPI). Each returns 1 and
 * a malloc()ed *out (the caller wipes and frees it), or 0 and why in err
 * (no secret in it). ent: bytes the blob is bound to. */
typedef struct {
    int (*seal)(const uint8_t *in, size_t n, const uint8_t *ent, size_t entn,
                uint8_t **out, size_t *outn, char *err, size_t errn);
    int (*unseal)(const uint8_t *in, size_t n, const uint8_t *ent, size_t entn,
                  uint8_t **out, size_t *outn, char *err, size_t errn);
} TpmCrypt;
extern const TpmCrypt *tpm_crypt;        /* NULL: this build cannot (Linux) */
#ifdef _WIN32
extern const TpmCrypt host_tpm_dpapi;    /* src/host/tpm_dpapi_win.c */
#endif

enum { TPM_PROTECT_NONE, TPM_PROTECT_USER };
extern int g_tpm_protect;                /* -tpm-protect: TPM_PROTECT_* */

/* Zero n bytes the compiler may not leave out (SecureZeroMemory's job). */
void tpmf_wipe(void *p, size_t n);
/* free() after tpmf_wipe(); NULL is fine. */
void tpmf_free(void *p, size_t n);
/* The file starts with the magic (whether or not the rest is sound). */
int  tpmf_is_protected(const uint8_t *f, size_t n);
/* The state st[0..n) as a protected file (*out, malloc()ed). 1 = done. */
int  tpmf_seal(const TpmCrypt *c, const uint8_t uuid[16], const uint8_t *st, size_t n,
               uint8_t **out, size_t *outn, char *err, size_t errn);
/* A protected file back to the state (*st, malloc()ed; the caller wipes
 * it). 1 = done; 0 = refused, why in err. */
int  tpmf_unseal(const TpmCrypt *c, const uint8_t uuid[16], const uint8_t *f, size_t n,
                 uint8_t **st, size_t *stn, char *err, size_t errn);
/* A state file as read, to the state libtpms gets (*st, malloc()ed or
 * NULL when empty; the caller wipes it). want: g_tpm_protect. *convert = 1
 * when the file is in the other form than wanted and is to be rewritten
 * now (plain -> protected, or protected -> plain). 0 = refused: err says
 * why and what to do; never an empty TPM in place of one that cannot be
 * read (that would lose BitLocker's keys). path: for messages only. */
int  tpmf_load(const TpmCrypt *c, int want, const uint8_t uuid[16], const char *path,
               const uint8_t *f, size_t n, uint8_t **st, size_t *stn, int *convert,
               char *err, size_t errn);
/* -tpm-protect user can work here: a crypt layer, a UUID, and a seal and
 * unseal round trip that succeeds now (before the sandbox: it loads
 * crypt32 and reaches DPAPI once, so the saves after it work the same
 * way). 1 = yes; 0 = why in err. */
int  tpmf_check(const TpmCrypt *c, const uint8_t uuid[16], char *err, size_t errn);

#endif /* VSLOP_DEV_TPM_FILE_H */
