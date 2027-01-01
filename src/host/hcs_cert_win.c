/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   /* Windows 10 and later: HCS is no older */
#endif
/*
 * hcs_cert_win.c - the TLS certificate of the VM worker's basic-session
 * RDP server (hcs_win.h). `vslop -hcs-cert check|create|remove`:
 *
 *   check   lists the certificates with the extension (read only)
 *   create  adds one: subject CN=<computer name>, server authentication,
 *           key and data encipherment, the extension (INTEGER 4), an RSA
 *           2048 key (not exportable) in a machine key container of the
 *           Schannel provider, valid 10 years, friendly name "VirtualSlop
 *           HCS basic session", its key file readable by S-1-5-83-0.
 *           A persistent change to the host: never made without this
 *           command (the HCS mode only checks, and says how).
 *   remove  deletes the certificates with that friendly name, and their keys
 *
 * create and remove need an elevated vslop. Written fresh from facts read
 * in NanaBox (github.com/M2Team/NanaBox, MIT, VmmsCertificate.cpp: the
 * extension, the store, the key's access); moved from
 * tools/gpup-hcs/vmms_cert.c (research/gpup-hcs 51d33ef, run 8 on the
 * owner's host with it).
 */
#include "host/hcs_win.h"
#include <wincrypt.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#ifdef _MSC_VER
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#endif

static const GUID hcs_folder_program_data = /* FOLDERID_ProgramData */
    {0x62ab5d82, 0xfdc1, 0x4dc3, {0xa9, 0xdd, 0x07, 0x0d, 0x1d, 0x49, 0x5d, 0x97}};

#define HCS_CERT_OID  "1.3.6.1.4.1.311.62.1.1.1"
#define HCS_CERT_NAME L"VirtualSlop HCS basic session"

static HCERTSTORE hcs_store(int write)
{
    return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG |
                             (write ? 0 : CERT_STORE_READONLY_FLAG),
                         L"MY");
}

static int hcs_cert_is_ours(PCCERT_CONTEXT c)
{
    return CertFindExtension(HCS_CERT_OID, c->pCertInfo->cExtension, c->pCertInfo->rgExtension) != NULL;
}

/* The friendly name as printable ASCII (another program may have set it). */
static void hcs_cert_friendly(PCCERT_CONTEXT c, wchar_t *w, DWORD wn, char *out, size_t n)
{
    DWORD sz = wn * sizeof(wchar_t);
    w[0] = 0;
    if (!CertGetCertificateContextProperty(c, CERT_FRIENDLY_NAME_PROP_ID, w, &sz)) w[0] = 0;
    w[wn - 1] = 0;
    size_t j = 0;
    for (size_t i = 0; w[i] && j + 1 < n; i++) out[j++] = w[i] >= 0x20 && w[i] < 0x7f ? (char)w[i] : '.';
    out[j] = 0;
}

int hcs_cert_usable(int quiet)
{
    HCERTSTORE st = hcs_store(0);
    if (!st) {
        if (!quiet) printf("hcs-cert: cannot open LocalMachine\\My (error %lu)\n", (unsigned long)GetLastError());
        return -1;
    }
    int n = 0, usable = 0;
    PCCERT_CONTEXT c = NULL;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    while ((c = CertEnumCertificatesInStore(st, c)) != NULL) {
        if (!hcs_cert_is_ours(c)) continue;
        wchar_t fw[128];
        char fn[128];
        hcs_cert_friendly(c, fw, 128, fn, sizeof fn);
        DWORD sz = 0;
        int key = CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, NULL, &sz) != 0;
        int valid = CompareFileTime(&now, &c->pCertInfo->NotAfter) < 0 &&
                    CompareFileTime(&now, &c->pCertInfo->NotBefore) >= 0;
        SYSTEMTIME na;
        FileTimeToSystemTime(&c->pCertInfo->NotAfter, &na);
        if (!quiet)
            printf("hcs-cert: found one%s%s%s: valid until %04u-%02u-%02u%s, %s\n", fn[0] ? " \"" : "", fn,
                   fn[0] ? "\"" : "", na.wYear, na.wMonth, na.wDay, valid ? "" : " (EXPIRED or not yet valid)",
                   key ? "private key present" : "NO private key");
        n++;
        usable += valid && key;
    }
    CertCloseStore(st, 0);
    if (!quiet && !n)
        printf("hcs-cert: none in LocalMachine\\My: the VM worker's basic session has no certificate, and the\n"
               "  window's every connection would end at once. `vslop -hcs-cert create` (elevated) adds one.\n");
    fflush(stdout);
    return usable;
}

/* The key container's file readable by NT VIRTUAL MACHINE\Virtual Machines */
static BOOL hcs_cert_grant_vms(HCRYPTPROV prov)
{
    char uniq[MAX_PATH];
    DWORD len = sizeof uniq;
    if (!CryptGetProvParam(prov, PP_UNIQUE_CONTAINER, (BYTE *)uniq, &len, 0)) return FALSE;
    uniq[MAX_PATH - 1] = 0;
    for (const char *p = uniq; *p; p++)   /* a file name in MachineKeys: no path parts */
        if (*p == '\\' || *p == '/' || *p == ':') return FALSE;
    wchar_t *pd = NULL;
    if (FAILED(SHGetKnownFolderPath(&hcs_folder_program_data, 0, NULL, &pd))) return FALSE;
    wchar_t path[MAX_PATH * 2];
    int pn = _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\Microsoft\\Crypto\\RSA\\MachineKeys\\%hs", pd, uniq);
    path[MAX_PATH * 2 - 1] = 0;
    CoTaskMemFree(pd);
    if (pn < 0) return FALSE;
    PSID vms = NULL;
    if (!ConvertStringSidToSidW(L"S-1-5-83-0", &vms)) return FALSE;
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    BOOL ok = FALSE;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL, &sd) == ERROR_SUCCESS) {
        EXPLICIT_ACCESSW ea;
        ZeroMemory(&ea, sizeof ea);
        ea.grfAccessPermissions = FILE_GENERIC_READ;
        ea.grfAccessMode = GRANT_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        BuildTrusteeWithSidW(&ea.Trustee, vms);
        if (SetEntriesInAclW(1, &ea, old, &acl) == ERROR_SUCCESS) {
            ok = SetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL) == ERROR_SUCCESS;
            LocalFree(acl);
        }
        LocalFree(sd);
    }
    LocalFree(vms);
    return ok;
}

static BOOL hcs_cert_encode(LPCSTR type, const void *in, BYTE **out, DWORD *n)
{
    *n = 0;
    *out = NULL;
    if (!CryptEncodeObject(X509_ASN_ENCODING, type, in, NULL, n) || !*n) return FALSE;
    *out = (BYTE *)LocalAlloc(LPTR, *n);
    return *out && CryptEncodeObject(X509_ASN_ENCODING, type, in, *out, n);
}

static int hcs_cert_create(void)
{
    wchar_t host[MAX_COMPUTERNAME_LENGTH + 1], subj[MAX_COMPUTERNAME_LENGTH + 8];
    DWORD hl = MAX_COMPUTERNAME_LENGTH + 1;
    if (!GetComputerNameW(host, &hl)) return 0;
    _snwprintf(subj, MAX_COMPUTERNAME_LENGTH + 7, L"CN=%ls", host);
    subj[MAX_COMPUTERNAME_LENGTH + 7] = 0;
    BYTE name[512];
    DWORD nl = sizeof name;
    if (!CertStrToNameW(X509_ASN_ENCODING, subj, CERT_X500_NAME_STR, NULL, name, &nl, NULL)) return 0;
    CERT_NAME_BLOB subject = { nl, name };

    LPSTR eku_ids[] = { (LPSTR)szOID_PKIX_KP_SERVER_AUTH };
    CERT_ENHKEY_USAGE eku = { 1, eku_ids };
    BYTE ku_bits = CERT_KEY_ENCIPHERMENT_KEY_USAGE | CERT_DATA_ENCIPHERMENT_KEY_USAGE;
    CRYPT_BIT_BLOB ku = { 1, &ku_bits, 4 };
    BYTE *eku_enc = NULL, *ku_enc = NULL;
    DWORD eku_n, ku_n;
    static BYTE vmms_val[] = { 0x02, 0x01, 0x04 };   /* INTEGER 4 */
    int ok = 0;
    if (!hcs_cert_encode(X509_ENHANCED_KEY_USAGE, &eku, &eku_enc, &eku_n) ||
        !hcs_cert_encode(X509_KEY_USAGE, &ku, &ku_enc, &ku_n)) {
        LocalFree(eku_enc);
        LocalFree(ku_enc);
        return 0;
    }
    CERT_EXTENSION ext[3] = {
        { (LPSTR)szOID_ENHANCED_KEY_USAGE, FALSE, { eku_n, eku_enc } },
        { (LPSTR)szOID_KEY_USAGE, FALSE, { ku_n, ku_enc } },
        { (LPSTR)HCS_CERT_OID, FALSE, { sizeof vmms_val, vmms_val } },
    };
    CERT_EXTENSIONS exts = { 3, ext };

    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER a, b;
    a.LowPart = b.LowPart = ft.dwLowDateTime;
    a.HighPart = b.HighPart = ft.dwHighDateTime;
    const ULONGLONG day = 864000000000ull;
    a.QuadPart -= day;
    b.QuadPart += day * 3652;
    FILETIME fa = { a.LowPart, a.HighPart }, fb = { b.LowPart, b.HighPart };
    SYSTEMTIME from, to;
    FileTimeToSystemTime(&fa, &from);
    FileTimeToSystemTime(&fb, &to);

    GUID g;
    wchar_t cont[64];
    HCRYPTPROV prov = 0;
    if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(&g, cont, 64)) goto out;
    if (!CryptAcquireContextW(&prov, cont, MS_DEF_RSA_SCHANNEL_PROV_W, PROV_RSA_SCHANNEL,
                              CRYPT_NEWKEYSET | CRYPT_MACHINE_KEYSET)) {
        printf("hcs-cert: cannot make a machine key (error %lu): run vslop elevated\n", (unsigned long)GetLastError());
        goto out;
    }
    HCRYPTKEY key = 0;
    if (CryptGenKey(prov, AT_KEYEXCHANGE, 2048u << 16, &key)) {
        CRYPT_KEY_PROV_INFO kpi;
        ZeroMemory(&kpi, sizeof kpi);
        kpi.pwszContainerName = cont;
        kpi.pwszProvName = (LPWSTR)MS_DEF_RSA_SCHANNEL_PROV_W;
        kpi.dwProvType = PROV_RSA_SCHANNEL;
        kpi.dwFlags = CRYPT_MACHINE_KEYSET;
        kpi.dwKeySpec = AT_KEYEXCHANGE;
        PCCERT_CONTEXT c = CertCreateSelfSignCertificate(prov, &subject, 0, &kpi, NULL, &from, &to, &exts);
        if (c) {
            CRYPT_DATA_BLOB fn = { (DWORD)sizeof HCS_CERT_NAME, (BYTE *)HCS_CERT_NAME };
            CertSetCertificateContextProperty(c, CERT_FRIENDLY_NAME_PROP_ID, 0, &fn);
            if (!hcs_cert_grant_vms(prov)) {
                printf("hcs-cert: could not let the virtual machines group read the key\n");
            } else {
                HCERTSTORE st = hcs_store(1);
                if (st) {
                    ok = CertAddCertificateContextToStore(st, c, CERT_STORE_ADD_ALWAYS, NULL) != 0;
                    CertCloseStore(st, 0);
                }
            }
            CertFreeCertificateContext(c);
        }
        CryptDestroyKey(key);
    }
    CryptReleaseContext(prov, 0);
    if (!ok) {   /* no key left behind without its certificate */
        HCRYPTPROV d;
        CryptAcquireContextW(&d, cont, MS_DEF_RSA_SCHANNEL_PROV_W, PROV_RSA_SCHANNEL,
                             CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET);
    }
out:
    LocalFree(eku_enc);
    LocalFree(ku_enc);
    printf("hcs-cert: create %s\n", ok ? "done (LocalMachine\\My, \"VirtualSlop HCS basic session\")" : "FAILED");
    return ok;
}

static int hcs_cert_remove(void)
{
    HCERTSTORE st = hcs_store(1);
    if (!st) {
        printf("hcs-cert: cannot open LocalMachine\\My for writing (error %lu): run vslop elevated\n", (unsigned long)GetLastError());
        return -1;
    }
    PCCERT_CONTEXT found[16];   /* collected first, deleted after the enumeration */
    int nf = 0, n = 0;
    PCCERT_CONTEXT c = NULL;
    while (nf < 16 && (c = CertEnumCertificatesInStore(st, c)) != NULL) {
        wchar_t fw[128];
        char fn[128];
        hcs_cert_friendly(c, fw, 128, fn, sizeof fn);
        if (hcs_cert_is_ours(c) && !wcscmp(fw, HCS_CERT_NAME)) found[nf++] = CertDuplicateCertificateContext(c);
    }
    if (c) CertFreeCertificateContext(c);
    for (int i = 0; i < nf; i++) {
        union { BYTE b[1024]; CRYPT_KEY_PROV_INFO k; } buf;
        DWORD sz = sizeof buf;
        if (CertGetCertificateContextProperty(found[i], CERT_KEY_PROV_INFO_PROP_ID, buf.b, &sz)) {
            HCRYPTPROV d;
            CryptAcquireContextW(&d, buf.k.pwszContainerName, buf.k.pwszProvName, buf.k.dwProvType,
                                 CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET);
        }
        if (CertDeleteCertificateFromStore(found[i])) n++;   /* frees found[i] */
    }
    CertCloseStore(st, 0);
    printf("hcs-cert: removed %d of vslop's\n", n);
    return n;
}

int hcs_cert_command(const char *what)
{
    if (!strcmp(what, "check")) return hcs_cert_usable(0) > 0 ? 0 : 1;
    if (!strcmp(what, "create")) {
        int r = hcs_cert_create();
        hcs_cert_usable(0);
        return r ? 0 : 1;
    }
    if (!strcmp(what, "remove")) {
        int r = hcs_cert_remove();
        hcs_cert_usable(0);
        return r >= 0 ? 0 : 1;
    }
    fprintf(stderr, "vslop: -hcs-cert check|create|remove\n");
    return 1;
}
