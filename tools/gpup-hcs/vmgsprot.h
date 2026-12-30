/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmgsprot.h - protection for an HCS VM's guest state (docs/GPUP_PLAN.md
 * 6.12). With a vTPM, Hyper-V keeps the vTPM's state (TPM_NVRAM) in the
 * .vmgs unencrypted (run t3), so whoever reads the file has the guest's
 * BitLocker, Hello and LUKS secrets. Two layers:
 *
 * 1. prot_acl(): the file's DACL becomes protected (nothing inherited)
 *    with full access for the current user and SYSTEM only, keeping every
 *    ACE of a VM's virtual account (S-1-5-83-*, what HcsGrantVmAccess
 *    adds; S-1-5-83-0 is the "Virtual Machines" group). Check, or check
 *    and repair.
 * 2. prot_seal() / prot_unseal(): while the VM is off, FILE.vsenc holds
 *    the file encrypted with AES-256-GCM under a fresh random key; that key
 *    is wrapped by an RSA key in the host TPM ("VirtualSlop-VMGS-<NAME>",
 *    per user, decrypt only, not exportable; OAEP-SHA256, else PKCS#1),
 *    or with DPAPI (user-bound; for hosts without a TPM, and for tests).
 *    Nothing is ever lost: every file is written to a new temporary name,
 *    flushed and renamed over its target; seal reads its result back and
 *    decrypts it (through the TPM) before it reports success, and only
 *    then may the plain file be removed; unseal never overwrites a
 *    different plain file and keeps the sealed one.
 *
 * The sealed file is a user-opened file (attacker: anyone who can write
 * it): every length is bounded, the header and the wrapped key are
 * authenticated as GCM's additional data, and the plaintext's SHA-256 is
 * checked after decryption. Windows only; links -lbcrypt -lncrypt
 * -lcrypt32 -ladvapi32. Uses tpmkey.h.
 */
#ifndef VSLOP_VMGSPROT_H
#define VSLOP_VMGSPROT_H

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <sddl.h>
#include <stdint.h>
#include <stdio.h>
#include "tpmkey.h"

#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0)
#endif

/* ---- the ACL ---- */

static PSID prot_user_sid(BYTE *buf, DWORD cap)
{
    HANDLE tok;
    DWORD n;
    PSID s = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return NULL;
    if (GetTokenInformation(tok, TokenUser, buf, cap, &n))
        s = ((TOKEN_USER *)buf)->User.Sid;
    CloseHandle(tok);
    return s;
}

static int prot_sid_is_vm(PSID s)
{
    static SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    return IsValidSid(s) && !memcmp(GetSidIdentifierAuthority(s), &nt, sizeof nt) &&
           *GetSidSubAuthorityCount(s) >= 1 && *GetSidSubAuthority(s, 0) == 83;
}

static void prot_print_sid(const char *what, PSID s)
{
    wchar_t *t = NULL;
    if (ConvertSidToStringSidW(s, &t)) {
        printf("%s%ls\n", what, t);
        LocalFree(t);
    }
}

/* 0: already owner-only; 1: repaired; 2: open (REPAIR 0); -1: error */
static int prot_acl(const wchar_t *path, int repair, int verbose)
{
    BYTE ubuf[256], sysbuf[SECURITY_MAX_SID_SIZE];
    DWORD sysn = sizeof sysbuf;
    PSID user = prot_user_sid(ubuf, sizeof ubuf), sys = (PSID)sysbuf;
    PACL dacl = NULL, nacl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_DESCRIPTOR_CONTROL ctl = 0;
    DWORD rev, err;
    int open = 0, rc = -1;
    if (!user || !CreateWellKnownSid(WinLocalSystemSid, NULL, sys, &sysn))
        return -1;
    err = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl,
                                NULL, &sd);
    if (err != ERROR_SUCCESS) {
        if (verbose)
            printf("cannot read the ACL of %ls (error %lu)\n", path, err);
        return -1;
    }
    GetSecurityDescriptorControl(sd, &ctl, &rev);
    if (!dacl) {
        open = 1;
        if (verbose)
            printf("  no DACL: everyone has access\n");
    } else if (!(ctl & SE_DACL_PROTECTED)) {
        open = 1;
        if (verbose)
            printf("  the DACL inherits from the folder\n");
    }
    DWORD keep_size = sizeof(ACL) + 2 * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE);
    for (DWORD i = 0; dacl && i < dacl->AceCount; i++) {
        ACE_HEADER *h;
        if (!GetAce(dacl, i, (void **)&h) || h->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        ACCESS_ALLOWED_ACE *a = (ACCESS_ALLOWED_ACE *)h;
        PSID s = (PSID)&a->SidStart;
        if (prot_sid_is_vm(s)) {
            keep_size += h->AceSize;
            continue;
        }
        if (EqualSid(s, user) || EqualSid(s, sys))
            continue;
        open = 1;
        if (verbose)
            prot_print_sid("  access for ", s);
    }
    if (!open) {
        rc = 0;
        goto out;
    }
    if (!repair) {
        rc = 2;
        goto out;
    }
    nacl = LocalAlloc(LPTR, keep_size);
    if (!nacl || !InitializeAcl(nacl, keep_size, ACL_REVISION) ||
        !AddAccessAllowedAceEx(nacl, ACL_REVISION, 0, FILE_ALL_ACCESS, user) ||
        !AddAccessAllowedAceEx(nacl, ACL_REVISION, 0, FILE_ALL_ACCESS, sys))
        goto out;
    for (DWORD i = 0; dacl && i < dacl->AceCount; i++) {
        ACE_HEADER *h;
        if (!GetAce(dacl, i, (void **)&h) || h->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        ACCESS_ALLOWED_ACE *a = (ACCESS_ALLOWED_ACE *)h;
        if (prot_sid_is_vm((PSID)&a->SidStart) &&
            !AddAccessAllowedAceEx(nacl, ACL_REVISION, h->AceFlags & ~INHERITED_ACE, a->Mask,
                                   (PSID)&a->SidStart))
            goto out;
    }
    err = SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT,
                                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL,
                                NULL, nacl, NULL);
    if (err != ERROR_SUCCESS) {
        if (verbose)
            printf("cannot set the ACL of %ls (error %lu)\n", path, err);
        goto out;
    }
    rc = 1;
out:
    if (nacl)
        LocalFree(nacl);
    LocalFree(sd);
    if (rc == 1 && prot_acl(path, 0, 0) != 0) { /* read back: did it take? */
        if (verbose)
            printf("the new ACL of %ls did not take effect\n", path);
        return -1;
    }
    return rc;
}


#ifndef VMGSPROT_ACL_ONLY
/* ---- files: whole reads, crash-safe writes ---- */

#define PROT_MAX_PLAIN (64u << 20)

static uint8_t *prot_read(const wchar_t *path, uint32_t *n, uint32_t max)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz;
    uint8_t *p = NULL;
    DWORD got = 0;
    *n = 0;
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= max &&
        (p = malloc((size_t)sz.QuadPart))) {
        if (ReadFile(h, p, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) {
            *n = got;
        } else {
            free(p);
            p = NULL;
        }
    }
    CloseHandle(h);
    return p;
}

/* P to a new random name next to TARGET, flushed, then renamed over it */
static int prot_write(const wchar_t *target, const uint8_t *p, uint32_t n)
{
    wchar_t tmp[MAX_PATH * 2];
    uint8_t r[8];
    DWORD put = 0;
    if (BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != STATUS_SUCCESS)
        return 0;
    _snwprintf(tmp, MAX_PATH * 2 - 1, L"%ls.%02x%02x%02x%02x%02x%02x%02x%02x.tmp", target, r[0], r[1],
               r[2], r[3], r[4], r[5], r[6], r[7]);
    tmp[MAX_PATH * 2 - 1] = 0;
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    int ok = WriteFile(h, p, n, &put, NULL) && put == n && FlushFileBuffers(h);
    CloseHandle(h);
    if (ok)
        prot_acl(tmp, 1, 0);
    if (!ok || !MoveFileExW(tmp, target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp);
        return 0;
    }
    return 1;
}

static int prot_sha256(const uint8_t *p, uint32_t n, uint8_t out[32])
{
    DWORD l = 32;
    return CryptHashCertificate(0, CALG_SHA_256, 0, p, n, out, &l) && l == 32;
}

/* ---- the sealed file ----
 *  0 "VSLSEAL1"   8 u32 version 1   12 u32 wrap (1 TPM PKCS#1, 2 TPM OAEP-SHA256, 3 DPAPI)
 * 16 u32 wrapped bytes (<= 2048)    20 u32 name bytes (UTF-16, <= 2 * TPMKEY_NAME_MAX)
 * 24 u64 plain bytes (<= 64 MiB)    32 SHA-256 of the plain file
 * 64 nonce[12]   76 tag[16]   92 name, wrapped key, ciphertext
 * GCM's additional data: bytes 0..76, the name and the wrapped key. */
#define PROT_HDR 92u
#define PROT_WRAP_TPM_PKCS1 1u
#define PROT_WRAP_TPM_OAEP 2u
#define PROT_WRAP_DPAPI 3u
#define PROT_MAX_WRAPPED 2048u

static int prot_gcm(int enc, const uint8_t key[32], const uint8_t nonce[12], uint8_t tag[16],
                    const uint8_t *aad, uint32_t aad_n, const uint8_t *in, uint8_t *out, uint32_t n)
{
    BCRYPT_ALG_HANDLE a = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    ULONG got = 0;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&a, BCRYPT_AES_ALGORITHM, NULL, 0);
    if (st == STATUS_SUCCESS)
        st = BCryptSetProperty(a, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
                               sizeof(BCRYPT_CHAIN_MODE_GCM), 0);
    if (st == STATUS_SUCCESS)
        st = BCryptGenerateSymmetricKey(a, &k, NULL, 0, (PUCHAR)key, 32, 0);
    if (st == STATUS_SUCCESS) {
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
    if (k)
        BCryptDestroyKey(k);
    if (a)
        BCryptCloseAlgorithmProvider(a, 0);
    return st == STATUS_SUCCESS && got == n;
}

/* the storage key for NAME in the TPM, made when missing */
static int prot_storage_key(const wchar_t *name, NCRYPT_PROV_HANDLE *prov, NCRYPT_KEY_HANDLE *key,
                            int create)
{
    wchar_t kn[80];
    SECURITY_STATUS st;
    size_t l = wcslen(name);
    *prov = 0;
    *key = 0;
    if (!tpmkey_name(name, kn, 80)) /* NAME's rules */
        return 0;
    _snwprintf(kn, 79, L"VirtualSlop-VMGS-%.*ls", (int)l, name);
    kn[79] = 0;
    if (NCryptOpenStorageProvider(prov, tpmkey_provider(), 0) != ERROR_SUCCESS)
        return 0;
    st = NCryptOpenKey(*prov, key, kn, 0, 0);
    if (st == ERROR_SUCCESS)
        return 1;
    if (st != (SECURITY_STATUS)NTE_BAD_KEYSET || !create) {
        printf("cannot open the TPM key %ls: 0x%08lx\n", kn, (unsigned long)st);
        NCryptFreeObject(*prov);
        *prov = 0;
        return 0;
    }
    DWORD bits = 2048, usage = NCRYPT_ALLOW_DECRYPT_FLAG, export = 0;
    st = NCryptCreatePersistedKey(*prov, key, BCRYPT_RSA_ALGORITHM, kn, 0, 0);
    if (st == ERROR_SUCCESS)
        st = NCryptSetProperty(*key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof bits, 0);
    if (st == ERROR_SUCCESS)
        st = NCryptSetProperty(*key, NCRYPT_KEY_USAGE_PROPERTY, (PBYTE)&usage, sizeof usage, 0);
    if (st == ERROR_SUCCESS)
        st = NCryptSetProperty(*key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&export, sizeof export, 0);
    if (st == ERROR_SUCCESS)
        st = NCryptFinalizeKey(*key, 0);
    if (st != ERROR_SUCCESS) {
        printf("cannot make the TPM key %ls: 0x%08lx\n", kn, (unsigned long)st);
        if (*key && NCryptDeleteKey(*key, 0) != ERROR_SUCCESS)
            NCryptFreeObject(*key);
        NCryptFreeObject(*prov);
        *key = 0;
        *prov = 0;
        return 0;
    }
    printf("made the TPM key %ls (RSA 2048, decrypt only, per user)\n", kn);
    return 1;
}

/* wrap (ENC) or unwrap the 32-byte data key */
static int prot_wrap(int enc, uint32_t type, const wchar_t *name, uint8_t *key32, uint8_t *wrapped,
                     uint32_t *wrapped_n)
{
    if (type == PROT_WRAP_DPAPI) {
        DATA_BLOB in, out;
        int ok;
        if (enc) {
            in.cbData = 32;
            in.pbData = key32;
            ok = CryptProtectData(&in, L"VirtualSlop guest state", NULL, NULL, NULL,
                                  CRYPTPROTECT_UI_FORBIDDEN, &out);
            if (ok && out.cbData <= PROT_MAX_WRAPPED) {
                memcpy(wrapped, out.pbData, out.cbData);
                *wrapped_n = out.cbData;
            } else {
                ok = 0;
            }
        } else {
            in.cbData = *wrapped_n;
            in.pbData = wrapped;
            ok = CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out);
            if (ok && out.cbData == 32)
                memcpy(key32, out.pbData, 32);
            else
                ok = 0;
        }
        if (ok) {
            SecureZeroMemory(out.pbData, out.cbData);
            LocalFree(out.pbData);
        }
        return ok;
    }
    NCRYPT_PROV_HANDLE prov;
    NCRYPT_KEY_HANDLE key;
    if (!prot_storage_key(name, &prov, &key, enc))
        return 0;
    BCRYPT_OAEP_PADDING_INFO oaep = {BCRYPT_SHA256_ALGORITHM, NULL, 0};
    void *pad = type == PROT_WRAP_TPM_OAEP ? (void *)&oaep : NULL;
    DWORD flags = type == PROT_WRAP_TPM_OAEP ? BCRYPT_PAD_OAEP : BCRYPT_PAD_PKCS1;
    DWORD n = 0;
    uint8_t out[512];
    SECURITY_STATUS st = enc ? NCryptEncrypt(key, key32, 32, pad, wrapped, PROT_MAX_WRAPPED, &n, flags)
                             : NCryptDecrypt(key, wrapped, *wrapped_n, pad, out, sizeof out, &n, flags);
    tpmkey_close(prov, key);
    if (st != ERROR_SUCCESS)
        return 0;
    if (enc) {
        *wrapped_n = n;
        return 1;
    }
    if (n != 32) {
        SecureZeroMemory(out, sizeof out);
        return 0;
    }
    memcpy(key32, out, 32);
    SecureZeroMemory(out, sizeof out);
    return 1;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t get_le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* decrypts the sealed bytes S (N) into a new buffer (*PLAIN, *PN) */
static int prot_open_sealed(const uint8_t *s, uint32_t n, uint8_t **plain, uint32_t *pn)
{
    uint8_t key[32];
    *plain = NULL;
    *pn = 0;
    if (n < PROT_HDR || memcmp(s, "VSLSEAL1", 8) || get_le32(s + 8) != 1) {
        printf("not a sealed guest state (VSLSEAL1)\n");
        return 0;
    }
    uint32_t type = get_le32(s + 12), wn = get_le32(s + 16), nn = get_le32(s + 20);
    uint64_t plen = (uint64_t)get_le32(s + 24) | (uint64_t)get_le32(s + 28) << 32;
    if (type < 1 || type > 3 || !wn || wn > PROT_MAX_WRAPPED || !nn || nn > 2 * TPMKEY_NAME_MAX ||
        nn % 2 || !plen || plen > PROT_MAX_PLAIN || (uint64_t)PROT_HDR + nn + wn + plen != n) {
        printf("the sealed file's header is out of range\n");
        return 0;
    }
    wchar_t name[TPMKEY_NAME_MAX + 1];
    memcpy(name, s + PROT_HDR, nn);
    name[nn / 2] = 0;
    uint8_t wrapped[PROT_MAX_WRAPPED];
    memcpy(wrapped, s + PROT_HDR + nn, wn);
    if (!prot_wrap(0, type, name, key, wrapped, &wn)) {
        printf("cannot unwrap the key (%s)\n", type == PROT_WRAP_DPAPI ? "DPAPI: another user?"
                                                                         : "the TPM key is missing or refused");
        return 0;
    }
    uint32_t aad_n = (PROT_HDR - 16) + nn + get_le32(s + 16);
    uint8_t *aad = malloc(aad_n), *out = malloc((size_t)plen), tag[16], sum[32];
    int ok = 0;
    if (aad && out) {
        memcpy(aad, s, PROT_HDR - 16);
        memcpy(aad + PROT_HDR - 16, s + PROT_HDR, nn + get_le32(s + 16));
        memcpy(tag, s + 76, 16);
        ok = prot_gcm(0, key, s + 64, tag, aad, aad_n, s + PROT_HDR + nn + get_le32(s + 16), out,
                      (uint32_t)plen) &&
             prot_sha256(out, (uint32_t)plen, sum) && !memcmp(sum, s + 32, 32);
        if (!ok)
            printf("the sealed file does not decrypt (changed or damaged)\n");
    }
    SecureZeroMemory(key, sizeof key);
    free(aad);
    if (!ok) {
        free(out);
        return 0;
    }
    *plain = out;
    *pn = (uint32_t)plen;
    return 1;
}

/* FILE -> FILE.vsenc (replaced), verified by decrypting it again;
 * REMOVE_PLAIN: then FILE is deleted */
static int prot_seal(const wchar_t *path, const wchar_t *name, int dpapi, int remove_plain)
{
    wchar_t out_path[MAX_PATH * 2];
    uint32_t n = 0, sn = 0, back_n = 0, wn = 0, nn;
    uint8_t *plain = prot_read(path, &n, PROT_MAX_PLAIN), *s = NULL, *back = NULL, *rb = NULL;
    uint8_t key[32], wrapped[PROT_MAX_WRAPPED], sum[32];
    uint32_t type = dpapi ? PROT_WRAP_DPAPI : PROT_WRAP_TPM_OAEP;
    int rc = 1;
    wchar_t kn[80];
    if (!tpmkey_name(name, kn, 80)) {
        printf("NAME: 1 to %d of A-Z a-z 0-9 . - _\n", TPMKEY_NAME_MAX);
        free(plain);
        return 2;
    }
    if (!plain) {
        printf("cannot read %ls (in use? at most 64 MB)\n", path);
        return 1;
    }
    _snwprintf(out_path, MAX_PATH * 2 - 1, L"%ls.vsenc", path);
    out_path[MAX_PATH * 2 - 1] = 0;
    nn = (uint32_t)(wcslen(name) * 2);
    if (BCryptGenRandom(NULL, key, 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != STATUS_SUCCESS ||
        !prot_sha256(plain, n, sum))
        goto out;
    if (!prot_wrap(1, type, name, key, wrapped, &wn)) {
        if (dpapi)
            goto wrapfail;
        type = PROT_WRAP_TPM_PKCS1; /* a TPM without OAEP-SHA256 */
        if (!prot_wrap(1, type, name, key, wrapped, &wn))
            goto wrapfail;
    }
    sn = PROT_HDR + nn + wn + n;
    if (!(s = calloc(1, sn)))
        goto out;
    memcpy(s, "VSLSEAL1", 8);
    put_le32(s + 8, 1);
    put_le32(s + 12, type);
    put_le32(s + 16, wn);
    put_le32(s + 20, nn);
    put_le32(s + 24, n);
    put_le32(s + 28, 0);
    memcpy(s + 32, sum, 32);
    if (BCryptGenRandom(NULL, s + 64, 12, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != STATUS_SUCCESS)
        goto out;
    memcpy(s + PROT_HDR, name, nn);
    memcpy(s + PROT_HDR + nn, wrapped, wn);
    {
        uint32_t aad_n = (PROT_HDR - 16) + nn + wn;
        uint8_t *aad = malloc(aad_n);
        int ok = aad != NULL;
        if (ok) {
            memcpy(aad, s, PROT_HDR - 16);
            memcpy(aad + PROT_HDR - 16, s + PROT_HDR, nn + wn);
            ok = prot_gcm(1, key, s + 64, s + 76, aad, aad_n, plain, s + PROT_HDR + nn + wn, n);
        }
        free(aad);
        if (!ok) {
            printf("AES-GCM failed\n");
            goto out;
        }
    }
    if (!prot_write(out_path, s, sn)) {
        printf("cannot write %ls (error %lu)\n", out_path, GetLastError());
        goto out;
    }
    /* read it back from the disk and decrypt it the way unseal will */
    if (!(rb = prot_read(out_path, &back_n, PROT_MAX_PLAIN + 8192)) || back_n != sn ||
        !prot_open_sealed(rb, back_n, &back, &back_n) || back_n != n || memcmp(back, plain, n)) {
        printf("VERIFY FAILED: %ls does not give the file back; %ls is kept\n", out_path, path);
        goto out;
    }
    printf("sealed %ls -> %ls (%u bytes, key wrapped by %s), verified by decrypting it again\n",
           path, out_path, n,
           type == PROT_WRAP_DPAPI ? "DPAPI" : type == PROT_WRAP_TPM_OAEP ? "the TPM (OAEP)" : "the TPM (PKCS#1)");
    if (remove_plain) {
        if (!DeleteFileW(path)) {
            printf("could not delete %ls (error %lu); both files are there\n", path, GetLastError());
            goto out;
        }
        printf("deleted %ls (its old clusters stay on the disk until reused)\n", path);
    }
    rc = 0;
    goto out;
wrapfail:
    printf("cannot wrap the key (%s)\n", dpapi ? "DPAPI" : "TPM");
out:
    SecureZeroMemory(key, sizeof key);
    if (plain)
        SecureZeroMemory(plain, n);
    if (back)
        SecureZeroMemory(back, back_n);
    free(plain);
    free(back);
    free(rb);
    free(s);
    return rc;
}

/* FILE.vsenc -> OUT (default: FILE); never over a different existing file */
static int prot_unseal(const wchar_t *sealed, const wchar_t *out_arg)
{
    wchar_t out_path[MAX_PATH * 2];
    uint32_t sn = 0, pn = 0, en = 0;
    uint8_t *s = prot_read(sealed, &sn, PROT_MAX_PLAIN + 8192), *plain = NULL, *ex = NULL;
    int rc = 1;
    size_t l = wcslen(sealed);
    if (out_arg) {
        _snwprintf(out_path, MAX_PATH * 2 - 1, L"%ls", out_arg);
    } else if (l > 6 && !_wcsicmp(sealed + l - 6, L".vsenc")) {
        _snwprintf(out_path, MAX_PATH * 2 - 1, L"%.*ls", (int)(l - 6), sealed);
    } else {
        printf("give OUT, or a FILE.vsenc\n");
        free(s);
        return 2;
    }
    out_path[MAX_PATH * 2 - 1] = 0;
    if (!s) {
        printf("cannot read %ls\n", sealed);
        return 1;
    }
    if (!prot_open_sealed(s, sn, &plain, &pn))
        goto out;
    if ((ex = prot_read(out_path, &en, PROT_MAX_PLAIN))) {
        if (en == pn && !memcmp(ex, plain, pn)) {
            printf("%ls is there already and equal: nothing to do\n", out_path);
            prot_acl(out_path, 1, 0);
            rc = 0;
        } else {
            printf("%ls exists and differs: not overwritten (move it away first)\n", out_path);
        }
        goto out;
    }
    if (GetFileAttributesW(out_path) != INVALID_FILE_ATTRIBUTES) {
        printf("%ls exists but cannot be read: not overwritten\n", out_path);
        goto out;
    }
    if (!prot_write(out_path, plain, pn)) {
        printf("cannot write %ls (error %lu)\n", out_path, GetLastError());
        goto out;
    }
    printf("unsealed %ls -> %ls (%u bytes, checked); the sealed file is kept\n", sealed, out_path, pn);
    rc = 0;
out:
    if (plain)
        SecureZeroMemory(plain, pn);
    if (ex)
        SecureZeroMemory(ex, en);
    free(plain);
    free(ex);
    free(s);
    return rc;
}

#endif /* VMGSPROT_ACL_ONLY */
#endif
