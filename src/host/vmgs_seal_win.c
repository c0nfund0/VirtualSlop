/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * vmgs_seal_win.c - an HCS VM's guest state file sealed at rest
 * (vmgs_seal_win.h; docs/HCS_ENGINE.md "The virtual TPM"). With a vTPM,
 * Hyper-V keeps the vTPM's state unencrypted in the .vmgs, so whoever reads
 * the file has what the guest sealed to its TPM (BitLocker's key). Where
 * the file cannot be made private (a volume without access lists: FAT,
 * exFAT), it is kept sealed: FILE.vsenc holds it encrypted with AES-256-GCM
 * under a fresh random key, that key wrapped by an RSA key in the host's
 * TPM ("VirtualSlop-VMGS-<name>", this Windows user's, decrypt only, not
 * exportable; OAEP-SHA256, else PKCS#1), or with DPAPI on a host without
 * a TPM.
 *
 * Nothing is lost: every file goes to a new temporary name, is flushed and
 * renamed over its target; a seal is read back from the disk and
 * decrypted before it counts. The sealed file is untrusted input (anyone
 * who can write the volume): every length is bounded, the header and the
 * wrapped key are GCM's additional data, the plaintext's SHA-256 is
 * checked after decryption.
 *
 * Moved from tools/gpup-hcs/vmgsprot.h (research/hcs-tpm, run hcs-t4 on
 * the owner's PC: seal, unseal elsewhere, remove-plain + unseal: equal).
 * VSLOP_TPM_PROVIDER=software (tests): the software key storage provider.
 */
#include "host/vmgs_seal_win.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include <wincrypt.h>

#ifdef _MSC_VER
#pragma comment(lib, "ncrypt.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#endif

#ifndef MS_PLATFORM_CRYPTO_PROVIDER
#define MS_PLATFORM_CRYPTO_PROVIDER L"Microsoft Platform Crypto Provider"
#endif
#ifndef MS_KEY_STORAGE_PROVIDER
#define MS_KEY_STORAGE_PROVIDER L"Microsoft Software Key Storage Provider"
#endif
#ifndef NTE_BAD_KEYSET
#define NTE_BAD_KEYSET ((SECURITY_STATUS)0x80090016L)
#endif
#define VS_OK ((NTSTATUS)0)

#define VS_MAX_PLAIN (256u << 20)
#define VS_HDR 92u
#define VS_WRAP_TPM_PKCS1 1u
#define VS_WRAP_TPM_OAEP 2u
#define VS_WRAP_DPAPI 3u
#define VS_MAX_WRAPPED 2048u
#define VS_NAME_MAX 48

static const wchar_t *vs_provider(void)
{
    const char *e = getenv("VSLOP_TPM_PROVIDER");
    return e && !strcmp(e, "software") ? MS_KEY_STORAGE_PROVIDER : MS_PLATFORM_CRYPTO_PROVIDER;
}

static uint8_t *vs_read(const wchar_t *path, uint32_t *n, uint32_t max)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    LARGE_INTEGER sz;
    uint8_t *p = NULL;
    DWORD got = 0;
    *n = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= max && (p = malloc((size_t)sz.QuadPart))) {
        if (ReadFile(h, p, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) *n = got;
        else { free(p); p = NULL; }
    }
    CloseHandle(h);
    return p;
}

/* p to a new random name next to target, flushed, then renamed over it */
static int vs_write(const wchar_t *target, const uint8_t *p, uint32_t n)
{
    wchar_t tmp[1100];
    uint8_t r[8];
    DWORD put = 0;
    if (BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != VS_OK) return 0;
    if (_snwprintf(tmp, 1099, L"%ls.%02x%02x%02x%02x%02x%02x%02x%02x.tmp", target, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]) < 0)
        return 0;
    tmp[1099] = 0;
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = WriteFile(h, p, n, &put, NULL) && put == n && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp, target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return 0;
    }
    return 1;
}

static int vs_sha256(const uint8_t *p, uint32_t n, uint8_t out[32])
{
    DWORD l = 32;
    return CryptHashCertificate(0, CALG_SHA_256, 0, p, n, out, &l) && l == 32;
}

/* ---- the sealed file ----
 *  0 "VSLSEAL1"   8 u32 version 1   12 u32 wrap (1 TPM PKCS#1, 2 TPM OAEP-SHA256, 3 DPAPI)
 * 16 u32 wrapped bytes (<= 2048)    20 u32 name bytes (UTF-16, <= 2 * 48)
 * 24 u64 plain bytes                32 SHA-256 of the plain file
 * 64 nonce[12]   76 tag[16]   92 name, wrapped key, ciphertext
 * GCM's additional data: bytes 0..76, the name and the wrapped key.
 * (The research tool's format: files it sealed open here.) */
static int vs_gcm(int enc, const uint8_t key[32], const uint8_t nonce[12], uint8_t tag[16], const uint8_t *aad, uint32_t aad_n,
                  const uint8_t *in, uint8_t *out, uint32_t n)
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    ULONG got = 0;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, NULL, 0);
    if (st == VS_OK) st = BCryptSetProperty(a, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
    if (st == VS_OK) st = BCryptGenerateSymmetricKey(a, &k, NULL, 0, (PUCHAR)key, 32, 0);
    if (st == VS_OK) {
        BCRYPT_INIT_AUTH_MODE_INFO(ai);
        ai.pbNonce = (PUCHAR)nonce;
        ai.cbNonce = 12;
        ai.pbAuthData = (PUCHAR)aad;
        ai.cbAuthData = aad_n;
        ai.pbTag = tag;
        ai.cbTag = 16;
        st = enc ? BCryptEncrypt(k, (PUCHAR)in, n, &ai, NULL, 0, out, n, &got, 0)
                 : BCryptDecrypt(k, (PUCHAR)in, n, &ai, NULL, 0, out, n, &got, 0);
    }
    if (k) BCryptDestroyKey(k);
    if (a) BCryptCloseAlgorithmProvider(a, 0);
    return st == VS_OK && got == n;
}

static int vs_name_ok(const wchar_t *s)
{
    size_t n = wcslen(s);
    if (!n || n > VS_NAME_MAX) return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= L'A' && s[i] <= L'Z') || (s[i] >= L'a' && s[i] <= L'z') || (s[i] >= L'0' && s[i] <= L'9') || s[i] == L'.' ||
              s[i] == L'-' || s[i] == L'_'))
            return 0;
    return 1;
}

/* the storage key for name in the TPM, made when missing and create */
static int vs_storage_key(const wchar_t *name, NCRYPT_PROV_HANDLE *prov, NCRYPT_KEY_HANDLE *key, int create, char *err, size_t errn)
{
    wchar_t kn[80];
    *prov = 0;
    *key = 0;
    _snwprintf(kn, 79, L"VirtualSlop-VMGS-%ls", name);
    kn[79] = 0;
    SECURITY_STATUS st = NCryptOpenStorageProvider(prov, vs_provider(), 0);
    if (st != ERROR_SUCCESS) { snprintf(err, errn, "no TPM key provider (0x%08lX)", (unsigned long)st); return 0; }
    st = NCryptOpenKey(*prov, key, kn, 0, 0);
    if (st == ERROR_SUCCESS) return 1;
    if (st != NTE_BAD_KEYSET || !create) {
        snprintf(err, errn, "the TPM key %ls cannot be opened (0x%08lX): another Windows user or PC, or the TPM was cleared", kn,
                 (unsigned long)st);
        NCryptFreeObject(*prov);
        *prov = 0;
        return 0;
    }
    DWORD bits = 2048, usage = NCRYPT_ALLOW_DECRYPT_FLAG, export_policy = 0;
    st = NCryptCreatePersistedKey(*prov, key, BCRYPT_RSA_ALGORITHM, kn, 0, 0);
    if (st == ERROR_SUCCESS) st = NCryptSetProperty(*key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof bits, 0);
    if (st == ERROR_SUCCESS) st = NCryptSetProperty(*key, NCRYPT_KEY_USAGE_PROPERTY, (PBYTE)&usage, sizeof usage, 0);
    if (st == ERROR_SUCCESS) st = NCryptSetProperty(*key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&export_policy, sizeof export_policy, 0);
    if (st == ERROR_SUCCESS) st = NCryptFinalizeKey(*key, 0);
    if (st != ERROR_SUCCESS) {
        snprintf(err, errn, "the TPM key %ls cannot be made (0x%08lX)", kn, (unsigned long)st);
        if (*key && NCryptDeleteKey(*key, 0) != ERROR_SUCCESS) NCryptFreeObject(*key);
        NCryptFreeObject(*prov);
        *key = 0;
        *prov = 0;
        return 0;
    }
    return 1;
}

/* wrap (enc) or unwrap the 32-byte data key */
static int vs_wrap(int enc, uint32_t type, const wchar_t *name, uint8_t *key32, uint8_t *wrapped, uint32_t *wrapped_n, char *err,
                   size_t errn)
{
    if (type == VS_WRAP_DPAPI) {
        DATA_BLOB in, out = { 0, NULL };
        int ok;
        if (enc) {
            in.cbData = 32;
            in.pbData = key32;
            ok = CryptProtectData(&in, L"VirtualSlop guest state", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out);
            if (ok && out.cbData <= VS_MAX_WRAPPED) { memcpy(wrapped, out.pbData, out.cbData); *wrapped_n = out.cbData; }
            else ok = 0;
        } else {
            in.cbData = *wrapped_n;
            in.pbData = wrapped;
            ok = CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out);
            if (ok && out.cbData == 32) memcpy(key32, out.pbData, 32);
            else ok = 0;
        }
        if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); }
        if (!ok) snprintf(err, errn, "DPAPI refused the key (another Windows user?)");
        return ok;
    }
    NCRYPT_PROV_HANDLE prov;
    NCRYPT_KEY_HANDLE key;
    if (!vs_storage_key(name, &prov, &key, enc, err, errn)) return 0;
    BCRYPT_OAEP_PADDING_INFO oaep = { BCRYPT_SHA256_ALGORITHM, NULL, 0 };
    void *pad = type == VS_WRAP_TPM_OAEP ? (void *)&oaep : NULL;
    DWORD flags = type == VS_WRAP_TPM_OAEP ? BCRYPT_PAD_OAEP : BCRYPT_PAD_PKCS1;
    DWORD n = 0;
    uint8_t out[512];
    SECURITY_STATUS st = enc ? NCryptEncrypt(key, key32, 32, pad, wrapped, VS_MAX_WRAPPED, &n, flags)
                             : NCryptDecrypt(key, wrapped, *wrapped_n, pad, out, sizeof out, &n, flags);
    NCryptFreeObject(key);
    NCryptFreeObject(prov);
    if (st != ERROR_SUCCESS) {
        snprintf(err, errn, "the TPM refused to %s the key (0x%08lX)", enc ? "wrap" : "unwrap", (unsigned long)st);
        return 0;
    }
    if (enc) { *wrapped_n = n; return 1; }
    int ok = n == 32;
    if (ok) memcpy(key32, out, 32);
    else snprintf(err, errn, "the unwrapped key has %lu bytes", (unsigned long)n);
    SecureZeroMemory(out, sizeof out);
    return ok;
}

static void vs_put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t vs_get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* the sealed bytes s (n) decrypted into a new buffer */
static int vs_open(const uint8_t *s, uint32_t n, uint8_t **plain, uint32_t *pn, char *err, size_t errn)
{
    uint8_t key[32];
    *plain = NULL;
    *pn = 0;
    if (n < VS_HDR || memcmp(s, "VSLSEAL1", 8) || vs_get32(s + 8) != 1) { snprintf(err, errn, "not a sealed guest state"); return 0; }
    uint32_t type = vs_get32(s + 12), wn = vs_get32(s + 16), nn = vs_get32(s + 20);
    uint64_t plen = (uint64_t)vs_get32(s + 24) | (uint64_t)vs_get32(s + 28) << 32;
    if (type < 1 || type > 3 || !wn || wn > VS_MAX_WRAPPED || !nn || nn > 2 * VS_NAME_MAX || nn % 2 || !plen || plen > VS_MAX_PLAIN ||
        (uint64_t)VS_HDR + nn + wn + plen != n) {
        snprintf(err, errn, "the sealed file's header is out of range");
        return 0;
    }
    wchar_t name[VS_NAME_MAX + 1];
    memcpy(name, s + VS_HDR, nn);
    name[nn / 2] = 0;
    if (type != VS_WRAP_DPAPI && !vs_name_ok(name)) { snprintf(err, errn, "the sealed file names no VirtualSlop key"); return 0; }
    uint8_t wrapped[VS_MAX_WRAPPED];
    memcpy(wrapped, s + VS_HDR + nn, wn);
    if (!vs_wrap(0, type, name, key, wrapped, &wn, err, errn)) return 0;
    uint32_t wn0 = vs_get32(s + 16), aad_n = (VS_HDR - 16) + nn + wn0;
    uint8_t *aad = malloc(aad_n), *out = malloc((size_t)plen), tag[16], sum[32];
    int ok = 0;
    if (aad && out) {
        memcpy(aad, s, VS_HDR - 16);
        memcpy(aad + VS_HDR - 16, s + VS_HDR, nn + wn0);
        memcpy(tag, s + 76, 16);
        ok = vs_gcm(0, key, s + 64, tag, aad, aad_n, s + VS_HDR + nn + wn0, out, (uint32_t)plen) && vs_sha256(out, (uint32_t)plen, sum) &&
             !memcmp(sum, s + 32, 32);
        if (!ok) snprintf(err, errn, "the sealed file does not decrypt (changed or damaged)");
    }
    SecureZeroMemory(key, sizeof key);
    free(aad);
    if (!ok) {
        if (out) SecureZeroMemory(out, (size_t)plen);
        free(out);
        return 0;
    }
    *plain = out;
    *pn = (uint32_t)plen;
    return 1;
}

int vmgs_seal(const wchar_t *plain_path, const wchar_t *sealed_path, const wchar_t *name, char *err, size_t errn)
{
    uint32_t n = 0, sn = 0, back_n = 0, rbn = 0, wn = 0, nn;
    uint8_t *plain = NULL, *s = NULL, *back = NULL, *rb = NULL;
    uint8_t key[32], wrapped[VS_MAX_WRAPPED], sum[32];
    uint32_t type = VS_WRAP_TPM_OAEP;
    int ok = 0;
    if (!vs_name_ok(name)) { snprintf(err, errn, "the key's name is not usable"); return 0; }
    if (!(plain = vs_read(plain_path, &n, VS_MAX_PLAIN))) { snprintf(err, errn, "cannot read the guest state (in use? over 256 MB?)"); return 0; }
    nn = (uint32_t)(wcslen(name) * 2);
    if (BCryptGenRandom(NULL, key, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != VS_OK || !vs_sha256(plain, n, sum)) {
        snprintf(err, errn, "no random key");
        goto out;
    }
    if (!vs_wrap(1, type, name, key, wrapped, &wn, err, errn)) {
        char e2[300];
        type = VS_WRAP_TPM_PKCS1;   /* a TPM without OAEP-SHA256 */
        if (!vs_wrap(1, type, name, key, wrapped, &wn, e2, sizeof e2)) {
            type = VS_WRAP_DPAPI;   /* no TPM */
            if (!vs_wrap(1, type, name, key, wrapped, &wn, e2, sizeof e2)) goto out;
        }
    }
    sn = VS_HDR + nn + wn + n;
    if (sn < n || !(s = calloc(1, sn))) { snprintf(err, errn, "out of memory"); goto out; }
    memcpy(s, "VSLSEAL1", 8);
    vs_put32(s + 8, 1);
    vs_put32(s + 12, type);
    vs_put32(s + 16, wn);
    vs_put32(s + 20, nn);
    vs_put32(s + 24, n);
    vs_put32(s + 28, 0);
    memcpy(s + 32, sum, 32);
    if (BCryptGenRandom(NULL, s + 64, 12, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != VS_OK) { snprintf(err, errn, "no random nonce"); goto out; }
    memcpy(s + VS_HDR, name, nn);
    memcpy(s + VS_HDR + nn, wrapped, wn);
    {
        uint32_t aad_n = (VS_HDR - 16) + nn + wn;
        uint8_t *aad = malloc(aad_n);
        int g = aad != NULL;
        if (g) {
            memcpy(aad, s, VS_HDR - 16);
            memcpy(aad + VS_HDR - 16, s + VS_HDR, nn + wn);
            g = vs_gcm(1, key, s + 64, s + 76, aad, aad_n, plain, s + VS_HDR + nn + wn, n);
        }
        free(aad);
        if (!g) { snprintf(err, errn, "AES-GCM failed"); goto out; }
    }
    if (!vs_write(sealed_path, s, sn)) { snprintf(err, errn, "cannot write the sealed file (error %lu)", GetLastError()); goto out; }
    /* read back from the disk and decrypted as an unseal will */
    if (!(rb = vs_read(sealed_path, &rbn, VS_MAX_PLAIN + 8192)) || rbn != sn || !vs_open(rb, rbn, &back, &back_n, err, errn) || back_n != n ||
        memcmp(back, plain, n)) {
        snprintf(err, errn, "the sealed file does not give the guest state back: the plain file is kept");
        goto out;
    }
    snprintf(err, errn, "%s", type == VS_WRAP_DPAPI ? "DPAPI (no TPM)" : type == VS_WRAP_TPM_OAEP ? "the TPM (OAEP)" : "the TPM (PKCS#1)");
    ok = 1;
out:
    SecureZeroMemory(key, sizeof key);
    if (plain) SecureZeroMemory(plain, n);
    if (back) SecureZeroMemory(back, back_n);
    free(plain);
    free(back);
    free(rb);
    free(s);
    return ok;
}

int vmgs_unseal(const wchar_t *sealed_path, const wchar_t *plain_path, char *err, size_t errn)
{
    uint32_t sn = 0, pn = 0;
    uint8_t *s = vs_read(sealed_path, &sn, VS_MAX_PLAIN + 8192), *plain = NULL;
    if (!s) { snprintf(err, errn, "cannot read the sealed file"); return 0; }
    int ok = vs_open(s, sn, &plain, &pn, err, errn);
    if (ok && !vs_write(plain_path, plain, pn)) {
        snprintf(err, errn, "cannot write the guest state (error %lu)", GetLastError());
        ok = 0;
    }
    if (plain) SecureZeroMemory(plain, pn);
    free(plain);
    free(s);
    return ok;
}
