/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * sign_key_file_win.c - the "file" module signing key provider
 * (core/sign_key.h) for vslop.exe.
 *
 * The key: RSA 2048 made by CryptoAPI in a temporary key container (deleted
 * right after), with a self-signed X.509 certificate: SHA-256, CN
 * "VirtualSlop MOK <VM name>", valid from a day ago for 10 years, the
 * extensions Ubuntu's DKMS MOK carries (basicConstraints CA:FALSE
 * critical, keyUsage digitalSignature critical, extendedKeyUsage
 * codeSigning + 1.3.6.1.4.1.2312.16.1.2 (kernel module signing), a subject
 * key identifier), so the guest's tools treat it like their own.
 *
 * In the VM's folder (paths the owner chose: the VM's own):
 *   vslop-mok.der   the certificate (public)
 *   vslop-mok.key   the private key as CryptoAPI's PRIVATEKEYBLOB,
 *                   encrypted with DPAPI for this Windows user
 *                   (host_tpm_dpapi, the same layer as -tpm-protect user,
 *                   with its own entropy so a TPM state blob and a key
 *                   blob cannot stand in for each other)
 * both written by host_save_file() and made private to this user
 * (host_file_private()). The key is decrypted only for the call that
 * needs it (sign, export) and wiped after.
 *
 * Limitation (core/sign_key.h): export_private hands the key out for the
 * guest's DKMS to sign with; the TPM provider removes that.
 *
 * Moved from tools/gpup-hcs/vmgs_mok.c's keygen (research/gpup-hcs-linux,
 * run u5: the guest's kernel accepted dxgkrnl signed with such a key).
 */
#include "core/sign_key.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <wincrypt.h>
#include <objbase.h>
#include "core/base.h"
#include "dev/tpm_file.h"   /* host_tpm_dpapi, tpmf_wipe() */

#ifdef _MSC_VER
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#endif

#define SKF_CERT "vslop-mok.der"
#define SKF_KEY  "vslop-mok.key"
#define SKF_FILE_MAX 65536u
static const uint8_t skf_entropy[] = "vslop module signing key 1";

typedef struct {
    SignKey base;
    char dir[1024];
    uint8_t *der;
    size_t dern;
    uint8_t *sealed;               /* the DPAPI blob as read */
    size_t sealedn;
} SkFile;

/* ------------------------------------------------------------ files */
static int skf_path(const char *dir, const char *name, char *out, size_t n)
{
    size_t l = strlen(dir);
    int sep = l && dir[l - 1] != '\\' && dir[l - 1] != '/';
    int k = snprintf(out, n, "%s%s%s", dir, sep ? "\\" : "", name);
    return k > 0 && (size_t)k < n;
}

static wchar_t *skf_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (w && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n)) { free(w); w = NULL; }
    return w;
}

/* the whole file (at most SKF_FILE_MAX bytes); 0 absent, 1 read, -1 error */
static int skf_read(const char *path, uint8_t **out, size_t *n)
{
    wchar_t *w = skf_wide(path);
    *out = NULL;
    *n = 0;
    if (!w) return -1;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
    LARGE_INTEGER sz;
    int r = -1;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= SKF_FILE_MAX) {
        DWORD got = 0;
        uint8_t *p = malloc((size_t)sz.QuadPart);
        if (p && ReadFile(h, p, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) {
            *out = p;
            *n = got;
            r = 1;
        } else free(p);
    }
    CloseHandle(h);
    return r;
}

/* ------------------------------------------------------------ DER */
static size_t der_hdr(uint8_t *o, uint8_t tag, size_t n)   /* o NULL: size only */
{
    uint8_t t[6];
    size_t k = 0;
    t[k++] = tag;
    if (n < 128) t[k++] = (uint8_t)n;
    else {
        int b = n > 0xffffff ? 4 : n > 0xffff ? 3 : n > 0xff ? 2 : 1;
        t[k++] = (uint8_t)(0x80 | b);
        while (b--) t[k++] = (uint8_t)(n >> (8 * b));
    }
    if (o) memcpy(o, t, k);
    return k;
}

static size_t der_int_le(uint8_t *o, const uint8_t *le, size_t n)   /* an INTEGER from little-endian bytes */
{
    while (n > 1 && !le[n - 1]) n--;
    size_t pad = (le[n - 1] & 0x80) != 0;
    size_t h = der_hdr(o, 0x02, n + pad);
    if (o) {
        if (pad) o[h] = 0;
        for (size_t i = 0; i < n; i++) o[h + pad + i] = le[n - 1 - i];
    }
    return h + pad + n;
}

/* CryptoAPI's PRIVATEKEYBLOB -> PKCS#8 PrivateKeyInfo DER (malloc'ed) */
static uint8_t *skf_pkcs8(const uint8_t *blob, size_t blobn, size_t *outn)
{
    RSAPUBKEY rk;
    if (blobn < 8 + sizeof rk) return NULL;
    memcpy(&rk, blob + 8, sizeof rk);
    size_t b8 = rk.bitlen / 8, b16 = rk.bitlen / 16;
    if (rk.magic != 0x32415352 /* RSA2 */ || rk.bitlen < 1024 || rk.bitlen > 8192 || blobn < 8 + sizeof rk + b8 * 2 + b16 * 5)
        return NULL;
    uint8_t e[4];
    memcpy(e, &rk.pubexp, 4);
    const uint8_t *p = blob + 8 + sizeof rk;
    /* the blob: n, p, q, dp, dq, qinv, d; PKCS#1: 0, n, e, d, p, q, dp, dq, qinv */
    const uint8_t *part[8] = { p, e, p + b8 + 5 * b16, p + b8, p + b8 + b16, p + b8 + 2 * b16, p + b8 + 3 * b16, p + b8 + 4 * b16 };
    size_t len[8] = { b8, 4, b8, b16, b16, b16, b16, b16 };
    static const uint8_t zero = 0;
    static const uint8_t alg[] = { 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01, 0x05, 0x00 };
    size_t body = der_int_le(NULL, &zero, 1);
    for (int i = 0; i < 8; i++) body += der_int_le(NULL, part[i], len[i]);
    size_t rsa = der_hdr(NULL, 0x30, body) + body;
    size_t inner = der_int_le(NULL, &zero, 1) + sizeof alg + der_hdr(NULL, 0x04, rsa) + rsa;
    size_t total = der_hdr(NULL, 0x30, inner) + inner;
    uint8_t *o = malloc(total), *q = o;
    if (!o) return NULL;
    q += der_hdr(q, 0x30, inner);
    q += der_int_le(q, &zero, 1);
    memcpy(q, alg, sizeof alg);
    q += sizeof alg;
    q += der_hdr(q, 0x04, rsa);
    q += der_hdr(q, 0x30, body);
    q += der_int_le(q, &zero, 1);
    for (int i = 0; i < 8; i++) q += der_int_le(q, part[i], len[i]);
    *outn = total;
    return o;
}

/* ------------------------------------------------------------ the key */
static int skf_unseal(SkFile *k, uint8_t **blob, size_t *n, char *err, size_t errn)
{
    if (!host_tpm_dpapi.unseal(k->sealed, k->sealedn, skf_entropy, sizeof skf_entropy - 1, blob, n, err, errn)) return 0;
    return 1;
}

static int skf_cert(SignKey *sk, const uint8_t **der, size_t *n, char *err, size_t errn)
{
    SkFile *k = (SkFile *)sk;
    (void)err; (void)errn;
    *der = k->der;
    *n = k->dern;
    return 1;
}

static int skf_sign(SignKey *sk, const uint8_t digest[32], uint8_t *sig, size_t cap, size_t *sign, char *err, size_t errn)
{
    SkFile *k = (SkFile *)sk;
    uint8_t *blob = NULL;
    size_t bn = 0;
    HCRYPTPROV prov = 0;
    HCRYPTKEY key = 0;
    HCRYPTHASH hash = 0;
    int ok = 0;
    if (!skf_unseal(k, &blob, &bn, err, errn)) return 0;
    DWORD sn = 0;
    if (!CryptAcquireContextW(&prov, NULL, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_VERIFYCONTEXT | CRYPT_SILENT) ||
        !CryptImportKey(prov, blob, (DWORD)bn, 0, 0, &key) ||
        !CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash) ||
        !CryptSetHashParam(hash, HP_HASHVAL, digest, 0) ||
        !CryptSignHashW(hash, AT_SIGNATURE, NULL, 0, NULL, &sn) || sn > cap || sn > SIGN_KEY_SIG_MAX ||
        !CryptSignHashW(hash, AT_SIGNATURE, NULL, 0, sig, &sn)) {
        snprintf(err, errn, "signing with the VM's module key failed (CryptoAPI error 0x%08lX)", GetLastError());
    } else {
        for (DWORD i = 0; i < sn / 2; i++) {   /* CryptoAPI gives it little-endian */
            uint8_t t = sig[i];
            sig[i] = sig[sn - 1 - i];
            sig[sn - 1 - i] = t;
        }
        *sign = sn;
        ok = 1;
    }
    if (hash) CryptDestroyHash(hash);
    if (key) CryptDestroyKey(key);
    if (prov) CryptReleaseContext(prov, 0);
    tpmf_free(blob, bn);
    return ok;
}

static void skf_describe(SignKey *sk, char *out, size_t n)
{
    SkFile *k = (SkFile *)sk;
    BYTE sha1[20];
    DWORD sl = sizeof sha1;
    char hex[41] = "?";
    if (CryptHashCertificate(0, CALG_SHA1, 0, k->der, (DWORD)k->dern, sha1, &sl) && sl == 20)
        for (int i = 0; i < 20; i++) snprintf(hex + 2 * i, 3, "%02x", sha1[i]);
    snprintf(out, n, "file key in the VM's folder (%s, encrypted for this Windows user), certificate SHA-1 %s", SKF_KEY, hex);
}

static int skf_export(SignKey *sk, char **pem, size_t *n, char *err, size_t errn)
{
    SkFile *k = (SkFile *)sk;
    uint8_t *blob = NULL, *p8 = NULL;
    size_t bn = 0, p8n = 0;
    char *b64 = NULL;
    DWORD b64n = 0;
    int ok = 0;
    *pem = NULL;
    if (!skf_unseal(k, &blob, &bn, err, errn)) return 0;
    if (!(p8 = skf_pkcs8(blob, bn, &p8n)) ||
        !CryptBinaryToStringA(p8, (DWORD)p8n, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCR, NULL, &b64n) ||
        !(b64 = malloc((size_t)b64n + 64)) ||
        !CryptBinaryToStringA(p8, (DWORD)p8n, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCR, b64 + 28, &b64n)) {
        snprintf(err, errn, "the VM's module key cannot be exported");
    } else {
        memcpy(b64, "-----BEGIN PRIVATE KEY-----\n", 28);
        size_t l = 28 + strlen(b64 + 28);
        memcpy(b64 + l, "-----END PRIVATE KEY-----\n", 27);
        *pem = b64;
        *n = l + 26;
        b64 = NULL;
        ok = 1;
    }
    tpmf_free(blob, bn);
    if (p8) tpmf_free(p8, p8n);
    if (b64) tpmf_free(b64, (size_t)b64n + 64);
    return ok;
}

static void skf_close(SignKey *sk)
{
    SkFile *k = (SkFile *)sk;
    free(k->der);
    free(k->sealed);
    free(k);
}

static const SignKeyOps skf_ops = { skf_cert, skf_sign, skf_describe, skf_export, skf_close };

/* --------------------------------------------------------- making one */
static BOOL skf_encode(LPCSTR type, const void *in, BYTE **out, DWORD *n)
{
    return CryptEncodeObjectEx(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, type, in, CRYPT_ENCODE_ALLOC_FLAG, NULL, out, n);
}

/* a key and certificate into *blob (PRIVATEKEYBLOB) and *der; 1 = ok */
static int skf_make(const char *vm_name, uint8_t **blob, size_t *blobn, uint8_t **der, size_t *dern, char *err, size_t errn)
{
    wchar_t subj[200], cont[64];
    wchar_t *wn = skf_wide(vm_name && *vm_name ? vm_name : "VM");
    if (!wn) { snprintf(err, errn, "the VM's name is not UTF-8"); return 0; }
    /* the name in quotes, as CertStrToName reads it: a name with ',' or '=' stays one RDN value */
    for (wchar_t *c = wn; *c; c++) if (*c == L'"' || *c < 0x20) *c = L'_';
    _snwprintf(subj, 199, L"CN=\"VirtualSlop MOK %.120ls\"", wn);
    subj[199] = 0;
    free(wn);
    BYTE nm[1024];
    DWORD nl = sizeof nm;
    if (!CertStrToNameW(X509_ASN_ENCODING, subj, CERT_X500_NAME_STR, NULL, nm, &nl, NULL)) {
        snprintf(err, errn, "the certificate's name cannot be encoded");
        return 0;
    }
    CERT_NAME_BLOB subject = { nl, nm };
    GUID g;
    if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(&g, cont, 64)) { snprintf(err, errn, "no key container name"); return 0; }
    HCRYPTPROV prov = 0;
    HCRYPTKEY key = 0;
    BYTE *eku_enc = NULL, *ku_enc = NULL, *bc_enc = NULL, *ski_enc = NULL;
    DWORD eku_n, ku_n, bc_n, ski_n, bn = 0, pki_n = 0;
    CERT_PUBLIC_KEY_INFO *pki = NULL;
    PCCERT_CONTEXT cert = NULL;
    uint8_t *b = NULL;
    int ok = 0;
    if (!CryptAcquireContextW(&prov, cont, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_NEWKEYSET | CRYPT_SILENT)) {
        snprintf(err, errn, "CryptAcquireContext failed (error 0x%08lX)", GetLastError());
        return 0;
    }
    LPSTR eku_ids[] = { (LPSTR)szOID_PKIX_KP_CODE_SIGNING, (LPSTR)"1.3.6.1.4.1.2312.16.1.2" };
    CERT_ENHKEY_USAGE eku = { 2, eku_ids };
    BYTE ku_bits = CERT_DIGITAL_SIGNATURE_KEY_USAGE;
    CRYPT_BIT_BLOB ku = { 1, &ku_bits, 7 };
    CERT_BASIC_CONSTRAINTS2_INFO bc = { FALSE, FALSE, 0 };
    BYTE ski[20];
    DWORD ski_len = sizeof ski;
    if (!CryptGenKey(prov, AT_SIGNATURE, CRYPT_EXPORTABLE | (2048u << 16), &key) ||
        !CryptExportPublicKeyInfo(prov, AT_SIGNATURE, X509_ASN_ENCODING, NULL, &pki_n) || !(pki = malloc(pki_n)) ||
        !CryptExportPublicKeyInfo(prov, AT_SIGNATURE, X509_ASN_ENCODING, pki, &pki_n) ||
        !CryptHashCertificate(0, CALG_SHA1, 0, pki->PublicKey.pbData, pki->PublicKey.cbData, ski, &ski_len)) {
        snprintf(err, errn, "making the key failed (error 0x%08lX)", GetLastError());
        goto out;
    }
    CRYPT_DATA_BLOB ski_blob = { ski_len, ski };
    if (!skf_encode(X509_ENHANCED_KEY_USAGE, &eku, &eku_enc, &eku_n) || !skf_encode(X509_KEY_USAGE, &ku, &ku_enc, &ku_n) ||
        !skf_encode(X509_BASIC_CONSTRAINTS2, &bc, &bc_enc, &bc_n) ||
        !skf_encode(szOID_SUBJECT_KEY_IDENTIFIER, &ski_blob, &ski_enc, &ski_n)) {
        snprintf(err, errn, "encoding the certificate's extensions failed (error 0x%08lX)", GetLastError());
        goto out;
    }
    CERT_EXTENSION ext[4] = {
        { (LPSTR)szOID_BASIC_CONSTRAINTS2, TRUE, { bc_n, bc_enc } },
        { (LPSTR)szOID_KEY_USAGE, TRUE, { ku_n, ku_enc } },
        { (LPSTR)szOID_ENHANCED_KEY_USAGE, FALSE, { eku_n, eku_enc } },
        { (LPSTR)szOID_SUBJECT_KEY_IDENTIFIER, FALSE, { ski_n, ski_enc } },
    };
    CERT_EXTENSIONS exts = { 4, ext };
    CRYPT_ALGORITHM_IDENTIFIER alg = { (LPSTR)szOID_RSA_SHA256RSA, { 0, NULL } };
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER t, a, z;
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    const ULONGLONG day = 864000000000ull;
    a.QuadPart = t.QuadPart - day;
    z.QuadPart = t.QuadPart + day * 3652;
    FILETIME fa = { a.LowPart, a.HighPart }, fz = { z.LowPart, z.HighPart };
    SYSTEMTIME from, to;
    FileTimeToSystemTime(&fa, &from);
    FileTimeToSystemTime(&fz, &to);
    CRYPT_KEY_PROV_INFO kpi;
    ZeroMemory(&kpi, sizeof kpi);
    kpi.pwszContainerName = cont;
    kpi.pwszProvName = (LPWSTR)MS_ENH_RSA_AES_PROV_W;
    kpi.dwProvType = PROV_RSA_AES;
    kpi.dwKeySpec = AT_SIGNATURE;
    cert = CertCreateSelfSignCertificate(prov, &subject, 0, &kpi, &alg, &from, &to, &exts);
    if (!cert) { snprintf(err, errn, "making the certificate failed (error 0x%08lX)", GetLastError()); goto out; }
    if (!CryptExportKey(key, 0, PRIVATEKEYBLOB, 0, NULL, &bn) || !(b = malloc(bn)) ||
        !CryptExportKey(key, 0, PRIVATEKEYBLOB, 0, b, &bn)) {
        snprintf(err, errn, "exporting the new key failed (error 0x%08lX)", GetLastError());
        goto out;
    }
    *der = malloc(cert->cbCertEncoded);
    if (!*der) { snprintf(err, errn, "out of memory"); goto out; }
    memcpy(*der, cert->pbCertEncoded, cert->cbCertEncoded);
    *dern = cert->cbCertEncoded;
    *blob = b;
    *blobn = bn;
    b = NULL;
    ok = 1;
out:
    if (b) tpmf_free(b, bn);
    free(pki);
    LocalFree(eku_enc);
    LocalFree(ku_enc);
    LocalFree(bc_enc);
    LocalFree(ski_enc);
    if (cert) CertFreeCertificateContext(cert);
    if (key) CryptDestroyKey(key);
    CryptReleaseContext(prov, 0);
    CryptAcquireContextW(&prov, cont, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_DELETEKEYSET | CRYPT_SILENT);   /* the container goes */
    return ok;
}

static int skf_open(const char *dir, const char *vm_name, int create, SignKey **out, char *err, size_t errn)
{
    char pc[1100], pk[1100];
    *out = NULL;
    if (!dir || !*dir || strlen(dir) >= 1024 || !skf_path(dir, SKF_CERT, pc, sizeof pc) || !skf_path(dir, SKF_KEY, pk, sizeof pk)) {
        snprintf(err, errn, "the VM's folder path is too long");
        return 0;
    }
    SkFile *k = calloc(1, sizeof *k);
    if (!k) { snprintf(err, errn, "out of memory"); return 0; }
    k->base.ops = &skf_ops;
    memcpy(k->dir, dir, strlen(dir) + 1);
    int rc = skf_read(pc, &k->der, &k->dern), rk = skf_read(pk, &k->sealed, &k->sealedn);
    if (rc < 0 || rk < 0) {
        snprintf(err, errn, "cannot read %s or %s in the VM's folder", SKF_CERT, SKF_KEY);
        skf_close(&k->base);
        return 0;
    }
    if (rc != rk) {
        snprintf(err, errn, "only one of %s and %s is in the VM's folder: not touched; remove the other to make a new key "
                 "(the guest then needs the new one in its MokList)", SKF_CERT, SKF_KEY);
        skf_close(&k->base);
        return 0;
    }
    if (!rc) {
        uint8_t *blob = NULL;
        size_t bn = 0;
        if (!create) { snprintf(err, errn, "the VM has no module signing key yet"); skf_close(&k->base); return 0; }
        if (!skf_make(vm_name, &blob, &bn, &k->der, &k->dern, err, errn)) { skf_close(&k->base); return 0; }
        int ok = host_tpm_dpapi.seal(blob, bn, skf_entropy, sizeof skf_entropy - 1, &k->sealed, &k->sealedn, err, errn);
        tpmf_free(blob, bn);
        if (!ok) { skf_close(&k->base); return 0; }
        /* the key first: a certificate without its key is the state skf_open refuses */
        if (!host_save_file(pk, k->sealed, k->sealedn) || !host_file_private(pk) ||
            !host_save_file(pc, k->der, k->dern) || !host_file_private(pc)) {
            snprintf(err, errn, "cannot write %s and %s in the VM's folder", SKF_KEY, SKF_CERT);
            skf_close(&k->base);
            return 0;
        }
    } else {
        PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, k->der, (DWORD)k->dern);
        if (!c) { snprintf(err, errn, "%s in the VM's folder is not a certificate", SKF_CERT); skf_close(&k->base); return 0; }
        CertFreeCertificateContext(c);
    }
    *out = &k->base;
    return 1;
}

const SignKeyProvider sign_key_file_provider = { "file", skf_open };
