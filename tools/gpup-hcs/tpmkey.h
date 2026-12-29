/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * tpmkey.h - a VM's module signing key inside the host's TPM
 * (docs/GPUP_PLAN.md 6.9, 6.10), shared by vmgs-mok.exe (makes the key
 * and its certificate) and gpup_hcs_probe.exe (signs for the guest).
 *
 * CNG's "Microsoft Platform Crypto Provider" (NCrypt) keeps the key in the
 * TPM: a per-user key of the account running the tool, named
 * "VirtualSlop-MOK-<NAME>", RSA, signing only. The private part never
 * leaves the TPM (the provider cannot export it). Signing is PKCS#1 v1.5
 * over a SHA-256 digest (NCryptSignHash).
 *
 * VSLOP_TPM_PROVIDER=software uses the "Microsoft Software Key Storage
 * Provider" instead: for tests without a TPM (Wine) only; every tool says
 * so loudly when it is set. Windows only; links -lncrypt -lcrypt32.
 */
#ifndef VSLOP_TPMKEY_H
#define VSLOP_TPMKEY_H

#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef MS_PLATFORM_CRYPTO_PROVIDER
#define MS_PLATFORM_CRYPTO_PROVIDER L"Microsoft Platform Crypto Provider"
#endif
#ifndef MS_KEY_STORAGE_PROVIDER
#define MS_KEY_STORAGE_PROVIDER L"Microsoft Software Key Storage Provider"
#endif
#ifndef NCRYPT_PCP_PLATFORM_TYPE_PROPERTY
#define NCRYPT_PCP_PLATFORM_TYPE_PROPERTY L"PCP_PLATFORM_TYPE"
#endif

#ifndef NTE_INVALID_PARAMETER
#define NTE_INVALID_PARAMETER ((HRESULT)0x80090027L)
#endif
#ifndef NTE_NOT_SUPPORTED
#define NTE_NOT_SUPPORTED ((HRESULT)0x80090029L)
#endif
#ifndef NTE_DEVICE_NOT_READY
#define NTE_DEVICE_NOT_READY ((HRESULT)0x80090030L)
#endif

#define TPMKEY_NAME_MAX 48 /* the NAME part: [A-Za-z0-9._-] */

static const wchar_t *tpmkey_provider(void)
{
    const char *e = getenv("VSLOP_TPM_PROVIDER");
    if (e && !strcmp(e, "software")) {
        fprintf(stderr, "TEST: VSLOP_TPM_PROVIDER=software, the key is NOT in the TPM\n");
        return MS_KEY_STORAGE_PROVIDER;
    }
    return MS_PLATFORM_CRYPTO_PROVIDER;
}

/* the key's name in the provider; 0 when NAME is not plain */
static int tpmkey_name(const wchar_t *name, wchar_t *out, size_t cap)
{
    size_t n = wcslen(name);
    if (!n || n > TPMKEY_NAME_MAX || cap < n + 20)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (!((name[i] >= L'a' && name[i] <= L'z') || (name[i] >= L'A' && name[i] <= L'Z') ||
              (name[i] >= L'0' && name[i] <= L'9') || name[i] == L'.' || name[i] == L'-' ||
              name[i] == L'_'))
            return 0;
    _snwprintf(out, cap - 1, L"VirtualSlop-MOK-%ls", name);
    out[cap - 1] = 0;
    return 1;
}

/* opens NAME's key (per user); 0 and an HRESULT-ish status in *st if not */
static int tpmkey_open(const wchar_t *name, NCRYPT_PROV_HANDLE *prov, NCRYPT_KEY_HANDLE *key,
                       SECURITY_STATUS *st)
{
    wchar_t kn[80];
    *prov = 0;
    *key = 0;
    if (!tpmkey_name(name, kn, 80)) {
        *st = NTE_INVALID_PARAMETER;
        return 0;
    }
    *st = NCryptOpenStorageProvider(prov, tpmkey_provider(), 0);
    if (*st != ERROR_SUCCESS)
        return 0;
    *st = NCryptOpenKey(*prov, key, kn, 0, 0);
    if (*st != ERROR_SUCCESS) {
        NCryptFreeObject(*prov);
        *prov = 0;
        *key = 0;
        return 0;
    }
    return 1;
}

static void tpmkey_close(NCRYPT_PROV_HANDLE prov, NCRYPT_KEY_HANDLE key)
{
    if (key)
        NCryptFreeObject(key);
    if (prov)
        NCryptFreeObject(prov);
}

/* RSA PKCS#1 v1.5 over a SHA-256 digest; the signature big-endian in SIG */
static SECURITY_STATUS tpmkey_sign_sha256(NCRYPT_KEY_HANDLE key, const BYTE digest[32], BYTE *sig,
                                          DWORD cap, DWORD *n)
{
    BCRYPT_PKCS1_PADDING_INFO pad = {BCRYPT_SHA256_ALGORITHM};
    *n = 0;
    return NCryptSignHash(key, &pad, (PBYTE)digest, 32, sig, cap, n, BCRYPT_PAD_PKCS1);
}

/* does the certificate carry this key's public key? */
static int tpmkey_matches_cert(NCRYPT_KEY_HANDLE key, const BYTE *der, DWORD der_n)
{
    DWORD n = 0;
    CERT_PUBLIC_KEY_INFO *pki = NULL;
    PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, der, der_n);
    int ok = 0;
    if (c && CryptExportPublicKeyInfo(key, AT_SIGNATURE, X509_ASN_ENCODING, NULL, &n) &&
        (pki = malloc(n)) && CryptExportPublicKeyInfo(key, AT_SIGNATURE, X509_ASN_ENCODING, pki, &n))
        ok = CertComparePublicKeyInfo(X509_ASN_ENCODING, pki, &c->pCertInfo->SubjectPublicKeyInfo);
    free(pki);
    if (c)
        CertFreeCertificateContext(c);
    return ok;
}

#endif
