/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * sign_key_tpm_win.c - the "tpm" module signing key provider
 * (core/sign_key.h) for vslop.exe: the VM's key made inside the host's TPM
 * by CNG's "Microsoft Platform Crypto Provider" (NCrypt), RSA 2048,
 * signing only, a per-user key of the Windows user running vslop, never
 * exportable (the provider cannot export a TPM key). The guest never gets
 * it: it asks the host to sign a module's digest (ctl/sign_svc.h).
 *
 * In the VM's folder (public, written by host_save_file(), made private
 * to this user all the same):
 *   vslop-mok-tpm.id   the key's name in the provider: "VirtualSlop-MOK-"
 *                      and 16 random hex digits (the VM's own: a moved or
 *                      renamed VM keeps its key; a copied one shares it)
 *   vslop-mok-tpm.der  its certificate: self-signed by the TPM key, SHA-256,
 *                      CN "VirtualSlop TPM MOK <VM name>", the extensions of
 *                      the "file" key's certificate (codeSigning + the
 *                      kernel module signing OID), valid 10 years
 * The certificate is checked against the key at every open
 * (CertComparePublicKeyInfo); a pair that does not match is refused.
 *
 * VSLOP_TPM_PROVIDER=software (tests without a TPM, Wine only) uses the
 * "Microsoft Software Key Storage Provider" and says so in the log.
 *
 * Moved from tools/gpup-hcs/vmgs_mok.c tpm-keygen and tpmkey.h
 * (research/hcs-tpm, run hcs-u6: dxgkrnl signed in the TPM loaded).
 */
#include "core/sign_key.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <wincrypt.h>
#include <ncrypt.h>
#include "core/base.h"

#ifdef _MSC_VER
#pragma comment(lib, "ncrypt.lib")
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

#define SKT_ID   "vslop-mok-tpm.id"
#define SKT_CERT "vslop-mok-tpm.der"
#define SKT_FILE_MAX 65536u
#define SKT_PREFIX L"VirtualSlop-MOK-"

typedef struct {
    SignKey base;
    NCRYPT_PROV_HANDLE prov;
    NCRYPT_KEY_HANDLE key;
    wchar_t name[48];
    uint8_t *der;
    size_t dern;
    int software;
} SkTpm;

static const wchar_t *skt_provider(int *software)
{
    const char *e = getenv("VSLOP_TPM_PROVIDER");
    *software = e && !strcmp(e, "software");
    return *software ? MS_KEY_STORAGE_PROVIDER : MS_PLATFORM_CRYPTO_PROVIDER;
}

int sign_key_tpm_available(void)
{
    int sw;
    NCRYPT_PROV_HANDLE p = 0;
    if (NCryptOpenStorageProvider(&p, skt_provider(&sw), 0) != ERROR_SUCCESS) return 0;
    NCryptFreeObject(p);
    return 1;
}

/* ------------------------------------------------------------ files */
static int skt_path(const char *dir, const char *name, char *out, size_t n)
{
    size_t l = strlen(dir);
    int sep = l && dir[l - 1] != '\\' && dir[l - 1] != '/';
    int k = snprintf(out, n, "%s%s%s", dir, sep ? "\\" : "", name);
    return k > 0 && (size_t)k < n;
}
static wchar_t *skt_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (w && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n)) { free(w); w = NULL; }
    return w;
}
/* the whole file (at most SKT_FILE_MAX); 0 absent, 1 read, -1 error */
static int skt_read(const char *path, uint8_t **out, size_t *n)
{
    wchar_t *w = skt_wide(path);
    *out = NULL;
    *n = 0;
    if (!w) return -1;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? 0 : -1;
    LARGE_INTEGER sz;
    int r = -1;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= SKT_FILE_MAX) {
        DWORD got = 0;
        uint8_t *p = malloc((size_t)sz.QuadPart + 1);
        if (p && ReadFile(h, p, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) {
            p[got] = 0;
            *out = p;
            *n = got;
            r = 1;
        } else free(p);
    }
    CloseHandle(h);
    return r;
}
/* "VirtualSlop-MOK-" and 16 hex digits, nothing else (the id file is the VM folder's: checked) */
static int skt_name_ok(const char *s, size_t n, wchar_t *out)
{
    static const char pre[] = "VirtualSlop-MOK-";
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    if (n != sizeof pre - 1 + 16 || memcmp(s, pre, sizeof pre - 1)) return 0;
    for (size_t i = sizeof pre - 1; i < n; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    for (size_t i = 0; i < n; i++) out[i] = (wchar_t)s[i];
    out[n] = 0;
    return 1;
}

/* ------------------------------------------------------------ the key */
/* the RSA key's public part as a certificate's SubjectPublicKeyInfo: the
 * RSAPublicKey DER built here from NCryptExportKey's BCRYPT_RSAPUBLIC_BLOB
 * (allowed for a non-exportable key), rather than through
 * CryptExportPublicKeyInfo, which not every crypt32 takes an NCrypt
 * handle in (Wine). pki->PublicKey.pbData points into der[]. */
typedef struct {
    CERT_PUBLIC_KEY_INFO pki;
    BYTE der[600];
} SktPub;
static size_t skt_der_int(BYTE *o, const BYTE *v, size_t n)
{
    while (n > 1 && !v[0]) { v++; n--; }
    size_t lead = (v[0] & 0x80) ? 1 : 0, len = n + lead, h = 0;
    o[h++] = 0x02;
    if (len < 0x80) o[h++] = (BYTE)len;
    else if (len < 0x100) { o[h++] = 0x81; o[h++] = (BYTE)len; }
    else { o[h++] = 0x82; o[h++] = (BYTE)(len >> 8); o[h++] = (BYTE)len; }
    if (lead) o[h++] = 0;
    memcpy(o + h, v, n);
    return h + n;
}
static int skt_public(NCRYPT_KEY_HANDLE key, SktPub *p)
{
    BYTE blob[1024], body[600];
    DWORD n = 0;
    if (NCryptExportKey(key, 0, BCRYPT_RSAPUBLIC_BLOB, NULL, blob, sizeof blob, &n, 0) != ERROR_SUCCESS ||
        n < sizeof(BCRYPT_RSAKEY_BLOB))
        return 0;
    BCRYPT_RSAKEY_BLOB h;
    memcpy(&h, blob, sizeof h);
    if (h.Magic != BCRYPT_RSAPUBLIC_MAGIC || !h.cbPublicExp || h.cbPublicExp > 8 || !h.cbModulus || h.cbModulus > 512 ||
        sizeof h + h.cbPublicExp + h.cbModulus > n)
        return 0;
    const BYTE *e = blob + sizeof h, *m = e + h.cbPublicExp;
    size_t bl = skt_der_int(body, m, h.cbModulus);
    bl += skt_der_int(body + bl, e, h.cbPublicExp);
    size_t o = 0;
    p->der[o++] = 0x30;   /* SEQUENCE { modulus, publicExponent } */
    if (bl < 0x80) p->der[o++] = (BYTE)bl;
    else if (bl < 0x100) { p->der[o++] = 0x81; p->der[o++] = (BYTE)bl; }
    else { p->der[o++] = 0x82; p->der[o++] = (BYTE)(bl >> 8); p->der[o++] = (BYTE)bl; }
    memcpy(p->der + o, body, bl);
    static BYTE null_params[2] = { 0x05, 0x00 };
    memset(&p->pki, 0, sizeof p->pki);
    p->pki.Algorithm.pszObjId = (LPSTR)szOID_RSA_RSA;
    p->pki.Algorithm.Parameters.cbData = 2;
    p->pki.Algorithm.Parameters.pbData = null_params;
    p->pki.PublicKey.cbData = (DWORD)(o + bl);
    p->pki.PublicKey.pbData = p->der;
    return 1;
}

static int skt_matches(NCRYPT_KEY_HANDLE key, const uint8_t *der, size_t dern)
{
    SktPub pub;
    PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, der, (DWORD)dern);
    int ok = 0;
    if (c && skt_public(key, &pub)) {   /* the modulus and exponent compared, as DER */
        const CRYPT_BIT_BLOB *cb = &c->pCertInfo->SubjectPublicKeyInfo.PublicKey;
        ok = !strcmp(c->pCertInfo->SubjectPublicKeyInfo.Algorithm.pszObjId, szOID_RSA_RSA) &&
             cb->cbData == pub.pki.PublicKey.cbData && !memcmp(cb->pbData, pub.der, cb->cbData);
    }
    if (c) CertFreeCertificateContext(c);
    return ok;
}

static int skt_cert(SignKey *sk, const uint8_t **der, size_t *n, char *err, size_t errn)
{
    SkTpm *k = (SkTpm *)sk;
    (void)err; (void)errn;
    *der = k->der;
    *n = k->dern;
    return 1;
}

static int skt_sign(SignKey *sk, const uint8_t digest[32], uint8_t *sig, size_t cap, size_t *sig_n, char *err, size_t errn)
{
    SkTpm *k = (SkTpm *)sk;
    BCRYPT_PKCS1_PADDING_INFO pad = { BCRYPT_SHA256_ALGORITHM };
    DWORD n = 0;
    if (cap > SIGN_KEY_SIG_MAX) cap = SIGN_KEY_SIG_MAX;
    SECURITY_STATUS st = NCryptSignHash(k->key, &pad, (PBYTE)digest, 32, sig, (DWORD)cap, &n, BCRYPT_PAD_PKCS1);
    if (st != ERROR_SUCCESS || !n || n > cap) {   /* CNG's signature is big-endian already */
        snprintf(err, errn, "the TPM did not sign (0x%08lX)", (unsigned long)st);
        return 0;
    }
    *sig_n = n;
    return 1;
}

static void skt_describe(SignKey *sk, char *out, size_t n)
{
    SkTpm *k = (SkTpm *)sk;
    BYTE sha1[20];
    DWORD sl = sizeof sha1;
    char hex[41] = "?";
    if (CryptHashCertificate(0, CALG_SHA1, 0, k->der, (DWORD)k->dern, sha1, &sl) && sl == 20)
        for (int i = 0; i < 20; i++) snprintf(hex + 2 * i, 3, "%02x", sha1[i]);
    snprintf(out, n, "%s key %ls (this Windows user, never exported), certificate SHA-1 %s",
             k->software ? "SOFTWARE (test) key, NOT in the TPM:" : "TPM", k->name, hex);
}

static void skt_close(SignKey *sk)
{
    SkTpm *k = (SkTpm *)sk;
    if (k->key) NCryptFreeObject(k->key);
    if (k->prov) NCryptFreeObject(k->prov);
    free(k->der);
    free(k);
}

static const SignKeyOps skt_ops = { skt_cert, skt_sign, skt_describe, NULL, skt_close };

/* --------------------------------------------------------- making one */
static BOOL skt_encode(LPCSTR type, const void *in, BYTE **out, DWORD *n)
{
    return CryptEncodeObjectEx(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, type, in, CRYPT_ENCODE_ALLOC_FLAG, NULL, out, n);
}

/* the certificate of k->key, self-signed by it, into k->der */
static int skt_certify(SkTpm *k, const char *vm_name, char *err, size_t errn)
{
    wchar_t subj[200];
    wchar_t *wn = skt_wide(vm_name && *vm_name ? vm_name : "VM");
    if (!wn) { snprintf(err, errn, "the VM's name is not UTF-8"); return 0; }
    for (wchar_t *c = wn; *c; c++) if (*c == L'"' || *c < 0x20) *c = L'_';
    _snwprintf(subj, 199, L"CN=\"VirtualSlop TPM MOK %.120ls\"", wn);
    subj[199] = 0;
    free(wn);
    BYTE nm[1024];
    DWORD nl = sizeof nm;
    if (!CertStrToNameW(X509_ASN_ENCODING, subj, CERT_X500_NAME_STR, NULL, nm, &nl, NULL)) {
        snprintf(err, errn, "the certificate's name cannot be encoded");
        return 0;
    }
    CERT_NAME_BLOB subject = { nl, nm };
    BYTE *eku_enc = NULL, *ku_enc = NULL, *bc_enc = NULL, *ski_enc = NULL;
    DWORD eku_n, ku_n, bc_n, ski_n;
    SktPub pub;
    PCCERT_CONTEXT cert = NULL;
    int ok = 0;
    LPSTR eku_ids[] = { (LPSTR)szOID_PKIX_KP_CODE_SIGNING, (LPSTR)"1.3.6.1.4.1.2312.16.1.2" };
    CERT_ENHKEY_USAGE eku = { 2, eku_ids };
    BYTE ku_bits = CERT_DIGITAL_SIGNATURE_KEY_USAGE;
    CRYPT_BIT_BLOB ku = { 1, &ku_bits, 7 };
    CERT_BASIC_CONSTRAINTS2_INFO bc = { FALSE, FALSE, 0 };
    BYTE ski[20];
    DWORD ski_len = sizeof ski;
    if (!skt_public(k->key, &pub) ||
        !CryptHashCertificate(0, CALG_SHA1, 0, pub.pki.PublicKey.pbData, pub.pki.PublicKey.cbData, ski, &ski_len)) {
        snprintf(err, errn, "the TPM key's public part cannot be read (error 0x%08lX)", GetLastError());
        goto out;
    }
    CRYPT_DATA_BLOB ski_blob = { ski_len, ski };
    if (!skt_encode(X509_ENHANCED_KEY_USAGE, &eku, &eku_enc, &eku_n) || !skt_encode(X509_KEY_USAGE, &ku, &ku_enc, &ku_n) ||
        !skt_encode(X509_BASIC_CONSTRAINTS2, &bc, &bc_enc, &bc_n) ||
        !skt_encode(szOID_SUBJECT_KEY_IDENTIFIER, &ski_blob, &ski_enc, &ski_n)) {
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
    /* signed by the TPM key itself (crypt32 calls NCryptSignHash) */
    cert = CertCreateSelfSignCertificate(k->key, &subject, CERT_CREATE_SELFSIGN_NO_KEY_INFO, NULL, &alg, &from, &to, &exts);
    if (!cert) { snprintf(err, errn, "making the certificate failed (error 0x%08lX)", GetLastError()); goto out; }
    if (!(k->der = malloc(cert->cbCertEncoded))) { snprintf(err, errn, "out of memory"); goto out; }
    memcpy(k->der, cert->pbCertEncoded, cert->cbCertEncoded);
    k->dern = cert->cbCertEncoded;
    ok = 1;
out:
    LocalFree(eku_enc);
    LocalFree(ku_enc);
    LocalFree(bc_enc);
    LocalFree(ski_enc);
    if (cert) CertFreeCertificateContext(cert);
    return ok;
}

static int skt_make(SkTpm *k, char *err, size_t errn)
{
    uint8_t r[8];
    if (!host_random(r, sizeof r)) { snprintf(err, errn, "no random bytes for the key's name"); return 0; }
    _snwprintf(k->name, 47, SKT_PREFIX L"%02x%02x%02x%02x%02x%02x%02x%02x", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    k->name[47] = 0;
    DWORD bits = 2048, usage = NCRYPT_ALLOW_SIGNING_FLAG, export_policy = 0;
    SECURITY_STATUS st = NCryptCreatePersistedKey(k->prov, &k->key, BCRYPT_RSA_ALGORITHM, k->name, 0, 0);
    if (st == ERROR_SUCCESS) st = NCryptSetProperty(k->key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof bits, 0);
    if (st == ERROR_SUCCESS) st = NCryptSetProperty(k->key, NCRYPT_KEY_USAGE_PROPERTY, (PBYTE)&usage, sizeof usage, 0);
    if (st == ERROR_SUCCESS)   /* the TPM provider cannot export anyway; the software one (tests) must not either */
        st = NCryptSetProperty(k->key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&export_policy, sizeof export_policy, 0);
    if (st == ERROR_SUCCESS) st = NCryptFinalizeKey(k->key, 0);
    if (st != ERROR_SUCCESS) {
        snprintf(err, errn, "making the key in the TPM failed (0x%08lX)", (unsigned long)st);
        if (k->key && NCryptDeleteKey(k->key, 0) == ERROR_SUCCESS) k->key = 0;
        return 0;
    }
    return 1;
}

static int skt_open(const char *dir, const char *vm_name, int create, SignKey **out, char *err, size_t errn)
{
    char pi[1100], pc[1100];
    *out = NULL;
    if (!dir || !*dir || strlen(dir) >= 1024 || !skt_path(dir, SKT_ID, pi, sizeof pi) || !skt_path(dir, SKT_CERT, pc, sizeof pc)) {
        snprintf(err, errn, "the VM's folder path is too long");
        return 0;
    }
    SkTpm *k = calloc(1, sizeof *k);
    if (!k) { snprintf(err, errn, "out of memory"); return 0; }
    k->base.ops = &skt_ops;
    SECURITY_STATUS st = NCryptOpenStorageProvider(&k->prov, skt_provider(&k->software), 0);
    if (st != ERROR_SUCCESS) {
        snprintf(err, errn, "the TPM's key provider is not there (0x%08lX): no TPM, or it is off", (unsigned long)st);
        skt_close(&k->base);
        return 0;
    }
    if (k->software) vlog(LOG_WARN, "TEST: VSLOP_TPM_PROVIDER=software: the module signing key is NOT in the TPM");
    uint8_t *id = NULL;
    size_t idn = 0;
    int ri = skt_read(pi, &id, &idn), rc = skt_read(pc, &k->der, &k->dern);
    if (ri < 0 || rc < 0) {
        snprintf(err, errn, "cannot read %s or %s in the VM's folder", SKT_ID, SKT_CERT);
        free(id);
        skt_close(&k->base);
        return 0;
    }
    if (ri != rc) {
        snprintf(err, errn, "only one of %s and %s is in the VM's folder: not touched; remove the other to make a new key "
                 "(the guest then needs the new one in its MokList)", SKT_ID, SKT_CERT);
        free(id);
        skt_close(&k->base);
        return 0;
    }
    if (ri) {
        int ok = skt_name_ok((const char *)id, idn, k->name);
        free(id);
        if (!ok) { snprintf(err, errn, "%s in the VM's folder does not name a VirtualSlop key", SKT_ID); skt_close(&k->base); return 0; }
        st = NCryptOpenKey(k->prov, &k->key, k->name, 0, 0);
        if (st != ERROR_SUCCESS) {
            snprintf(err, errn, "the VM's module signing key %ls is not in this computer's TPM for this Windows user (0x%08lX): "
                     "another user or computer, or the TPM was cleared", k->name, (unsigned long)st);
            skt_close(&k->base);
            return 0;
        }
        if (!skt_matches(k->key, k->der, k->dern)) {
            snprintf(err, errn, "%s in the VM's folder is not the certificate of the TPM key %ls", SKT_CERT, k->name);
            skt_close(&k->base);
            return 0;
        }
    } else {
        if (!create) { snprintf(err, errn, "the VM has no TPM module signing key yet"); skt_close(&k->base); return 0; }
        if (!skt_make(k, err, errn)) { skt_close(&k->base); return 0; }
        if (!skt_certify(k, vm_name, err, errn)) {
            NCryptDeleteKey(k->key, 0);   /* frees the handle too */
            k->key = 0;
            skt_close(&k->base);
            return 0;
        }
        char line[64];
        int ln = snprintf(line, sizeof line, "%ls\n", k->name);
        /* the name first: a certificate without it is the state skt_open refuses */
        if (ln <= 0 || !host_save_file(pi, line, (size_t)ln) || !host_file_private(pi) || !host_save_file(pc, k->der, k->dern) ||
            !host_file_private(pc)) {
            snprintf(err, errn, "cannot write %s and %s in the VM's folder", SKT_ID, SKT_CERT);
            NCryptDeleteKey(k->key, 0);
            k->key = 0;
            skt_close(&k->base);
            return 0;
        }
    }
    *out = &k->base;
    return 1;
}

const SignKeyProvider sign_key_tpm_provider = { "tpm", skt_open };
