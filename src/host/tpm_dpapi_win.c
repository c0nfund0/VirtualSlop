/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * tpm_dpapi_win.c - -tpm-protect user's encryption: DPAPI for the current
 * Windows user (dev/tpm_file.h's TpmCrypt), set by src/vslop.c.
 *
 * CryptProtectData / CryptUnprotectData with CRYPTPROTECT_UI_FORBIDDEN (a
 * prompt can never appear; a key that needs one fails instead) and without
 * CRYPTPROTECT_LOCAL_MACHINE (the user's key, not every user's on this
 * computer). crypt32.dll is loaded from System32 at the first call, which
 * tpm_register() makes before the process sandbox applies
 * (tpmf_check()): after that the DLL is in, and DPAPI's calls to the
 * local security authority need no privilege, no child process and no
 * new executable memory, so the saves made under the sandbox work the
 * same way.
 */
#include "dev/tpm_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <wincrypt.h>
#include <dpapi.h>

typedef BOOL (WINAPI *ProtectFn)(DATA_BLOB *, LPCWSTR, DATA_BLOB *, PVOID, CRYPTPROTECT_PROMPTSTRUCT *, DWORD, DATA_BLOB *);
typedef BOOL (WINAPI *UnprotectFn)(DATA_BLOB *, LPWSTR *, DATA_BLOB *, PVOID, CRYPTPROTECT_PROMPTSTRUCT *, DWORD, DATA_BLOB *);
static ProtectFn dp_protect;
static UnprotectFn dp_unprotect;
static volatile LONG dp_loaded;   /* 1: looked up (found or not); the first call is before any thread uses it */

static int dp_load(char *err, size_t errn)
{
    if (!InterlockedCompareExchange(&dp_loaded, 0, 0)) {
        HMODULE m = LoadLibraryExW(L"crypt32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (m) {
            dp_protect = (ProtectFn)(void (*)(void))GetProcAddress(m, "CryptProtectData");
            dp_unprotect = (UnprotectFn)(void (*)(void))GetProcAddress(m, "CryptUnprotectData");
        }
        InterlockedExchange(&dp_loaded, 1);
    }
    if (dp_protect && dp_unprotect) return 1;
    snprintf(err, errn, "Windows' DPAPI (crypt32.dll) is not available (error %lu)", GetLastError());
    return 0;
}

/* why a DPAPI call failed, in words; no data in it */
static void dp_why(char *err, size_t errn, const char *what, DWORD e)
{
    const char *why = e == ERROR_INVALID_DATA || e == (DWORD)NTE_BAD_DATA ?
                          "not this Windows user's or this VM's (another user, computer or VM, or damaged)" :
                      e == (DWORD)NTE_BAD_KEY_STATE ? "it was encrypted by another Windows user, or this user's password was reset by an administrator" :
                      e == ERROR_PASSWORD_RESTRICTION || e == ERROR_ACCESS_DENIED ? "Windows refused it for this user" : NULL;
    if (why) snprintf(err, errn, "%s: %s, error 0x%08lX", what, why, e);
    else snprintf(err, errn, "%s failed, error 0x%08lX", what, e);
}

static int dp_copy_out(DATA_BLOB *o, uint8_t **out, size_t *outn, int secret, char *err, size_t errn)
{
    uint8_t *p = (uint8_t *)malloc(o->cbData ? o->cbData : 1);
    if (p) memcpy(p, o->pbData, o->cbData);
    if (secret) SecureZeroMemory(o->pbData, o->cbData);
    LocalFree(o->pbData);
    if (!p) { snprintf(err, errn, "out of memory"); return 0; }
    *out = p; *outn = o->cbData;
    return 1;
}

static int dp_seal(const uint8_t *in, size_t n, const uint8_t *ent, size_t entn,
                   uint8_t **out, size_t *outn, char *err, size_t errn)
{
    if (!dp_load(err, errn)) return 0;
    if (n > 0xFFFFFFFFu || entn > 0xFFFFFFFFu) { snprintf(err, errn, "too large"); return 0; }
    DATA_BLOB i = { (DWORD)n, (BYTE *)(uintptr_t)in }, e = { (DWORD)entn, (BYTE *)(uintptr_t)ent }, o = { 0, NULL };
    if (!dp_protect(&i, L"vslop TPM state", &e, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &o)) {
        dp_why(err, errn, "DPAPI encryption", GetLastError());
        return 0;
    }
    return dp_copy_out(&o, out, outn, 0, err, errn);
}

static int dp_unseal(const uint8_t *in, size_t n, const uint8_t *ent, size_t entn,
                     uint8_t **out, size_t *outn, char *err, size_t errn)
{
    if (!dp_load(err, errn)) return 0;
    if (n > 0xFFFFFFFFu || entn > 0xFFFFFFFFu) { snprintf(err, errn, "too large"); return 0; }
    DATA_BLOB i = { (DWORD)n, (BYTE *)(uintptr_t)in }, e = { (DWORD)entn, (BYTE *)(uintptr_t)ent }, o = { 0, NULL };
    if (!dp_unprotect(&i, NULL, &e, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &o)) {
        dp_why(err, errn, "DPAPI", GetLastError());
        return 0;
    }
    return dp_copy_out(&o, out, outn, 1, err, errn);
}

const TpmCrypt host_tpm_dpapi = { dp_seal, dp_unseal };
