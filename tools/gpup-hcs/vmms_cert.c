// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vmms_cert.c - the TLS certificate a VM worker's basic-session RDP server
 * needs (Option C step 5b, docs/GPUP_PLAN.md 5.14).
 *
 * The VM worker (vmwp) serves VideoMonitor's ConnectionOptions pipe as RDP
 * over TLS with the "VMMS" certificate: a certificate in the machine's
 * Personal store (LocalMachine\My) that carries the extension
 * 1.3.6.1.4.1.311.62.1.1.1, whose private key the virtual machines group
 * (NT VIRTUAL MACHINE\Virtual Machines, S-1-5-83-0) may read. Hyper-V's
 * management service creates it; a host that runs VMs only through HCS may
 * have none, and then every connection ends at once with disconnect reason
 * 4 ("internal error"). NanaBox (github.com/M2Team/NanaBox, MIT,
 * VmmsCertificate.cpp, read for facts) creates one when it sees reason 4.
 * Written fresh here.
 *
 *   check   lists the certificates with that extension (read only)
 *   create  adds one: subject CN=<computer name>, server authentication,
 *           key and data encipherment, RSA 2048 in a machine key container
 *           of the Schannel provider, valid 10 years, friendly name
 *           "VirtualSlop HCS basic session", the key file readable by
 *           S-1-5-83-0. A persistent change to the host: only on request.
 *   remove  deletes the certificates with that friendly name and their keys
 *
 * Needs an elevated prompt for create/remove. Links -lcrypt32 -ladvapi32
 * -lshell32 -lole32.
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static const GUID folder_program_data = /* FOLDERID_ProgramData */
    {0x62ab5d82, 0xfdc1, 0x4dc3, {0xa9, 0xdd, 0x07, 0x0d, 0x1d, 0x49, 0x5d, 0x97}};

#define VMMS_OID "1.3.6.1.4.1.311.62.1.1.1"
#define OUR_NAME L"VirtualSlop HCS basic session"

static HCERTSTORE open_my(int write)
{
    return CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0,
                         CERT_SYSTEM_STORE_LOCAL_MACHINE | CERT_STORE_OPEN_EXISTING_FLAG |
                             (write ? 0 : CERT_STORE_READONLY_FLAG),
                         L"MY");
}

static int is_vmms(PCCERT_CONTEXT c)
{
    return CertFindExtension(VMMS_OID, c->pCertInfo->cExtension, c->pCertInfo->rgExtension) != NULL;
}

static void friendly(PCCERT_CONTEXT c, wchar_t *out, DWORD n)
{
    DWORD sz = n * sizeof(wchar_t);
    out[0] = 0;
    if (!CertGetCertificateContextProperty(c, CERT_FRIENDLY_NAME_PROP_ID, out, &sz))
        out[0] = 0;
}

/* returns the number of usable (not expired, with a private key) ones */
int vmms_cert_check(void)
{
    HCERTSTORE st = open_my(0);
    if (!st) {
        printf("vmms-cert: cannot open LocalMachine\\My (error %lu)\n", GetLastError());
        return -1;
    }
    int n = 0, usable = 0;
    PCCERT_CONTEXT c = NULL;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    while ((c = CertEnumCertificatesInStore(st, c)) != NULL) {
        if (!is_vmms(c))
            continue;
        wchar_t fn[128];
        friendly(c, fn, 128);
        DWORD sz = 0;
        int key = CertGetCertificateContextProperty(c, CERT_KEY_PROV_INFO_PROP_ID, NULL, &sz);
        int valid = CompareFileTime(&now, &c->pCertInfo->NotAfter) < 0 &&
                    CompareFileTime(&now, &c->pCertInfo->NotBefore) >= 0;
        SYSTEMTIME na;
        FileTimeToSystemTime(&c->pCertInfo->NotAfter, &na);
        printf("vmms-cert: found one%s%ls%s: valid until %04u-%02u-%02u%s, %s\n",
               fn[0] ? " \"" : "", fn, fn[0] ? "\"" : "", na.wYear, na.wMonth, na.wDay,
               valid ? "" : " (EXPIRED or not yet valid)", key ? "private key present" : "NO private key");
        n++;
        usable += valid && key;
    }
    CertCloseStore(st, 0);
    fflush(stdout);
    if (!n)
        printf("vmms-cert: none in LocalMachine\\My: the VM worker's basic session RDP server has no "
               "certificate (disconnect reason 4); `gpup_hcs_probe vmms-cert create` adds one\n");
    fflush(stdout);
    return usable;
}

static BOOL grant_vm_read(HCRYPTPROV prov)
{
    char uniq[MAX_PATH];
    DWORD len = sizeof uniq;
    if (!CryptGetProvParam(prov, PP_UNIQUE_CONTAINER, (BYTE *)uniq, &len, 0))
        return FALSE;
    wchar_t *pd = NULL;
    if (FAILED(SHGetKnownFolderPath(&folder_program_data, 0, NULL, &pd)))
        return FALSE;
    wchar_t path[MAX_PATH * 2];
    _snwprintf(path, MAX_PATH * 2 - 1, L"%ls\\Microsoft\\Crypto\\RSA\\MachineKeys\\%hs", pd, uniq);
    path[MAX_PATH * 2 - 1] = 0;
    CoTaskMemFree(pd);
    PSID vms = NULL;
    if (!ConvertStringSidToSidW(L"S-1-5-83-0", &vms))
        return FALSE;
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    BOOL ok = FALSE;
    if (GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old,
                              NULL, &sd) == ERROR_SUCCESS) {
        EXPLICIT_ACCESSW ea;
        ZeroMemory(&ea, sizeof ea);
        ea.grfAccessPermissions = FILE_GENERIC_READ;
        ea.grfAccessMode = GRANT_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        BuildTrusteeWithSidW(&ea.Trustee, vms);
        if (SetEntriesInAclW(1, &ea, old, &acl) == ERROR_SUCCESS) {
            ok = SetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL,
                                       acl, NULL) == ERROR_SUCCESS;
            LocalFree(acl);
        }
        LocalFree(sd);
    }
    LocalFree(vms);
    return ok;
}

static BOOL encode(LPCSTR type, const void *in, BYTE **out, DWORD *n)
{
    *n = 0;
    if (!CryptEncodeObject(X509_ASN_ENCODING, type, in, NULL, n) || !*n)
        return FALSE;
    *out = LocalAlloc(LPTR, *n);
    return *out && CryptEncodeObject(X509_ASN_ENCODING, type, in, *out, n);
}

int vmms_cert_create(void)
{
    wchar_t host[MAX_COMPUTERNAME_LENGTH + 1], subj[MAX_COMPUTERNAME_LENGTH + 8];
    DWORD hl = MAX_COMPUTERNAME_LENGTH + 1;
    if (!GetComputerNameW(host, &hl))
        return 0;
    _snwprintf(subj, MAX_COMPUTERNAME_LENGTH + 7, L"CN=%ls", host);
    subj[MAX_COMPUTERNAME_LENGTH + 7] = 0;
    BYTE name[512];
    DWORD nl = sizeof name;
    if (!CertStrToNameW(X509_ASN_ENCODING, subj, CERT_X500_NAME_STR, NULL, name, &nl, NULL))
        return 0;
    CERT_NAME_BLOB subject = {nl, name};

    LPSTR eku_ids[] = {(LPSTR)szOID_PKIX_KP_SERVER_AUTH};
    CERT_ENHKEY_USAGE eku = {1, eku_ids};
    BYTE ku_bits = CERT_KEY_ENCIPHERMENT_KEY_USAGE | CERT_DATA_ENCIPHERMENT_KEY_USAGE;
    CRYPT_BIT_BLOB ku = {1, &ku_bits, 4};
    BYTE *eku_enc = NULL, *ku_enc = NULL;
    DWORD eku_n, ku_n;
    static BYTE vmms_val[] = {0x02, 0x01, 0x04}; /* INTEGER 4 */
    if (!encode(X509_ENHANCED_KEY_USAGE, &eku, &eku_enc, &eku_n) ||
        !encode(X509_KEY_USAGE, &ku, &ku_enc, &ku_n))
        return 0;
    CERT_EXTENSION ext[3] = {
        {(LPSTR)szOID_ENHANCED_KEY_USAGE, FALSE, {eku_n, eku_enc}},
        {(LPSTR)szOID_KEY_USAGE, FALSE, {ku_n, ku_enc}},
        {(LPSTR)VMMS_OID, FALSE, {sizeof vmms_val, vmms_val}},
    };
    CERT_EXTENSIONS exts = {3, ext};

    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER t = {{ft.dwLowDateTime, ft.dwHighDateTime}};
    const ULONGLONG day = 864000000000ull;
    SYSTEMTIME from, to;
    ULARGE_INTEGER a = t, b = t;
    a.QuadPart -= day;
    b.QuadPart += day * 3652;
    FILETIME fa = {a.LowPart, a.HighPart}, fb = {b.LowPart, b.HighPart};
    FileTimeToSystemTime(&fa, &from);
    FileTimeToSystemTime(&fb, &to);

    GUID g;
    wchar_t cont[64];
    if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(&g, cont, 64))
        return 0;
    int ok = 0;
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, cont, MS_DEF_RSA_SCHANNEL_PROV_W, PROV_RSA_SCHANNEL,
                              CRYPT_NEWKEYSET | CRYPT_MACHINE_KEYSET)) {
        printf("vmms-cert: CryptAcquireContext failed (error %lu; elevated?)\n", GetLastError());
        return 0;
    }
    HCRYPTKEY key = 0;
    if (CryptGenKey(prov, AT_KEYEXCHANGE, CRYPT_EXPORTABLE | (2048u << 16), &key)) {
        CRYPT_KEY_PROV_INFO kpi;
        ZeroMemory(&kpi, sizeof kpi);
        kpi.pwszContainerName = cont;
        kpi.pwszProvName = (LPWSTR)MS_DEF_RSA_SCHANNEL_PROV_W;
        kpi.dwProvType = PROV_RSA_SCHANNEL;
        kpi.dwFlags = CRYPT_MACHINE_KEYSET;
        kpi.dwKeySpec = AT_KEYEXCHANGE;
        PCCERT_CONTEXT c = CertCreateSelfSignCertificate(prov, &subject, 0, &kpi, NULL, &from, &to, &exts);
        if (c) {
            CRYPT_DATA_BLOB fn = {(DWORD)sizeof OUR_NAME, (BYTE *)OUR_NAME};
            CertSetCertificateContextProperty(c, CERT_FRIENDLY_NAME_PROP_ID, 0, &fn);
            if (!grant_vm_read(prov)) {
                printf("vmms-cert: could not let the virtual machines group read the key\n");
            } else {
                HCERTSTORE st = open_my(1);
                if (st) {
                    ok = CertAddCertificateContextToStore(st, c, CERT_STORE_ADD_ALWAYS, NULL);
                    CertCloseStore(st, 0);
                }
            }
            CertFreeCertificateContext(c);
        }
        CryptDestroyKey(key);
    }
    CryptReleaseContext(prov, 0);
    if (!ok) {
        HCRYPTPROV d;
        CryptAcquireContextW(&d, cont, MS_DEF_RSA_SCHANNEL_PROV_W, PROV_RSA_SCHANNEL,
                             CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET);
    }
    LocalFree(eku_enc);
    LocalFree(ku_enc);
    printf("vmms-cert: create %s\n", ok ? "done (LocalMachine\\My, \"" "VirtualSlop HCS basic session\")" : "FAILED");
    return ok;
}

int vmms_cert_remove(void)
{
    HCERTSTORE st = open_my(1);
    if (!st) {
        printf("vmms-cert: cannot open LocalMachine\\My (error %lu)\n", GetLastError());
        return -1;
    }
    /* collect first, delete after the enumeration */
    PCCERT_CONTEXT found[16];
    int nf = 0, n = 0;
    PCCERT_CONTEXT c = NULL;
    while (nf < 16 && (c = CertEnumCertificatesInStore(st, c)) != NULL) {
        wchar_t fn[128];
        friendly(c, fn, 128);
        if (is_vmms(c) && !wcscmp(fn, OUR_NAME))
            found[nf++] = CertDuplicateCertificateContext(c);
    }
    if (c)
        CertFreeCertificateContext(c);
    for (int i = 0; i < nf; i++) {
        BYTE buf[1024];
        DWORD sz = sizeof buf;
        if (CertGetCertificateContextProperty(found[i], CERT_KEY_PROV_INFO_PROP_ID, buf, &sz)) {
            CRYPT_KEY_PROV_INFO *k = (CRYPT_KEY_PROV_INFO *)buf;
            HCRYPTPROV d;
            CryptAcquireContextW(&d, k->pwszContainerName, k->pwszProvName, k->dwProvType,
                                 CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET);
        }
        if (CertDeleteCertificateFromStore(found[i])) /* frees found[i] */
            n++;
    }
    CertCloseStore(st, 0);
    printf("vmms-cert: removed %d of ours\n", n);
    return n;
}
