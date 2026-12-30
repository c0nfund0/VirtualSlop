// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vmgs_mok.c - vmgs-mok.exe: shim's MokList written by the host into an HCS
 * VM's guest state file (.vmgs), so a guest's own module key is trusted
 * under Secure Boot without a MokManager round (docs/GPUP_PLAN.md 6.9).
 *
 *   dump FILE            headers, file table and the UEFI variables of a
 *                        .vmgs; certificates in signature lists by subject
 *                        and SHA-1. Read only (opened shared).
 *   add FILE CERT.der    adds CERT to MokList (vendor 605dab50-...,
 *                        NV|BS) and removes a pending MokManager request
 *                        (MokNew, MokAuth). The VM must be off (the file is
 *                        opened exclusively). FILE.before-mok keeps the
 *                        first original. Crash-safe like the format's own
 *                        writer: new data and file table go to free blocks,
 *                        then the other header slot gets sequence + 1.
 *                        Adding a certificate already there writes nothing,
 *                        so it can run before every start ("ensure"); exit
 *                        code 3 when the file was never booted (no header
 *                        yet). With a vTPM (6.11) the file is v3 and still
 *                        unencrypted; this works on it unchanged.
 *   keygen DIR NAME      a module signing pair for the guest's DKMS:
 *                        DIR\MOK.der (self-signed X.509, RSA 2048, SHA-256,
 *                        codeSigning, CN=VirtualSlop MOK NAME, 10 years)
 *                        and DIR\MOK.priv (PKCS#8 PEM, unencrypted). DIR
 *                        and MOK.priv get an ACL for the current user only.
 *                        Existing files are kept. For tests: the product
 *                        model keeps the key in the TPM (below).
 *   tpm-info             what the host TPM offers: its platform string, the
 *                        signature algorithms, and whether it makes RSA
 *                        2048/3072 and ECDSA P-256/P-384 keys (each made
 *                        and deleted again).
 *   tpm-keygen DIR NAME [--bits 2048|3072] [--consent]
 *                        the VM's module signing key VirtualSlop-MOK-NAME
 *                        inside the TPM (Microsoft Platform Crypto
 *                        Provider, per user, signing only, not exportable;
 *                        --consent: the provider asks before each use) and
 *                        DIR\MOK-TPM.der, its self-signed certificate
 *                        (signed by the TPM, keygen's extensions). An
 *                        existing key and its certificate are kept.
 *   tpm-sign NAME CERT.der FILE OUT.p7s
 *                        FILE's detached module signature as the guest
 *                        gets it (modsign.h), verified again by crypt32
 *                        against CERT before it is written.
 *   tpm-delete NAME      removes the key from the TPM.
 *   protect FILE... [--check]
 *                        the .vmgs/.vmrs owner-only (vmgsprot.h): a
 *                        protected DACL for you and SYSTEM, VM accounts
 *                        (S-1-5-83-*) kept. --check only reports.
 *   seal FILE NAME [--dpapi] [--remove-plain]
 *   unseal FILE.vsenc [OUT]
 *                        the guest state encrypted at rest while the VM is
 *                        off (AES-256-GCM, the key wrapped by the TPM key
 *                        VirtualSlop-VMGS-NAME or by DPAPI); vmgsprot.h.
 *
 * The .vmgs format (VMGS v3 in a fixed VHD) and the NVRAM blob layout are
 * facts from reading microsoft/openvmm (MIT): vm/vmgs/vmgs_format,
 * vm/vmgs/vmgs/src/vmgs_impl.rs, vm/devices/firmware/
 * hcl_compat_uefi_nvram_storage. Version 1 files (Hyper-V's own worker)
 * were learned from two of the owner's files (see dump_v1). Written fresh
 * here. Encrypted files are not written. Links -lcrypt32 -ladvapi32 -lole32
 * -lncrypt -lbcrypt.
 */
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <sddl.h>
#include <objbase.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <wchar.h>
#include "modsign.h"
#include "tpmkey.h"
#include "vmgsprot.h"

#define BLOCK 4096u
#define HDR_SIZE 168u
#define SLOT 512u /* a header per sector of the VHD */
#define NFILES 64
#define FILE_TABLE 0
#define BIOS_NVRAM 1
#define VAR_NV_BS 3u /* EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS */
#define MAX_NVRAM (32768u * 4)
#define MAX_VAR_DATA 32768u

#pragma pack(push, 1)
typedef struct {
    uint32_t offset, alloc;
    uint64_t valid;
    uint8_t nonce[12], tag[16];
    uint32_t attributes;
    uint8_t reserved[16];
} file_entry;
typedef struct {
    uint64_t signature;
    uint32_t version, checksum, sequence, header_size;
    uint32_t file_table_offset, file_table_size;
    uint16_t encryption_algorithm, markers;
    uint8_t metadata_keys[2][64];
    uint32_t reserved_1;
} vmgs_header;
typedef struct {
    uint32_t type, length; /* length includes this header */
    uint32_t attributes;
    uint8_t timestamp[16];
    GUID vendor;
    uint16_t name_bytes, data_bytes;
} nv_var;
typedef struct {
    GUID type;
    uint32_t list_size, header_size, sig_size;
} sig_list;
#pragma pack(pop)

_Static_assert(sizeof(file_entry) == 64, "file entry");
_Static_assert(sizeof(vmgs_header) == HDR_SIZE, "header");
_Static_assert(sizeof(nv_var) == 48, "nvram variable");
_Static_assert(sizeof(sig_list) == 28, "signature list");

static const GUID shim_guid = /* SHIM_LOCK_GUID: MokList, MokNew, MokAuth */
    {0x605dab50, 0xe046, 0x4300, {0xab, 0xb6, 0x3d, 0xd8, 0x10, 0xdd, 0x8b, 0x23}};
static const GUID x509_guid = /* EFI_CERT_X509_GUID */
    {0xa5c059a1, 0x94e4, 0x4aa7, {0x87, 0xb5, 0xab, 0x15, 0x5c, 0x2b, 0xf0, 0x72}};
static const GUID sha256_guid = /* EFI_CERT_SHA256_GUID */
    {0xc1c41626, 0x504c, 0x4092, {0xac, 0xa9, 0x41, 0xf9, 0x36, 0x93, 0x43, 0x28}};
static const GUID global_guid = /* EFI_GLOBAL_VARIABLE */
    {0x8be4df61, 0x93ca, 0x11d2, {0xaa, 0x0d, 0x00, 0xe0, 0x98, 0x03, 0x2b, 0x8c}};
static const GUID imgsec_guid = /* EFI_IMAGE_SECURITY_DATABASE_GUID: db, dbx */
    {0xd719b2cb, 0x3d3a, 0x4596, {0xa3, 0xbc, 0xda, 0xd0, 0x0e, 0x67, 0x65, 0x6f}};

static uint32_t crc32_ieee(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *b++;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

static void guid_str(const GUID *g, char *s)
{
    sprintf(s, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g->Data1,
            g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4],
            g->Data4[5], g->Data4[6], g->Data4[7]);
}

/* ---- the file ---- */

typedef struct {
    HANDLE h;
    uint64_t data_size; /* without the VHD footer */
    uint32_t blocks;
    vmgs_header hdr;
    int active; /* header slot 0 or 1 */
    file_entry table[NFILES];
    int empty; /* no header at all: made by HcsCreateEmptyGuestStateFile, never booted */
} vmgs;

static int rd(HANDLE h, uint64_t off, void *p, DWORD n)
{
    OVERLAPPED o = {0};
    DWORD got = 0;
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    return ReadFile(h, p, n, &got, &o) && got == n;
}

static int wr(HANDLE h, uint64_t off, const void *p, DWORD n)
{
    OVERLAPPED o = {0};
    DWORD put = 0;
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    return WriteFile(h, p, n, &put, &o) && put == n;
}

static const char *header_problem(const vmgs_header *h)
{
    vmgs_header z = *h;
    if (memcmp(&h->signature, "GUESTRTS", 8))
        return "no GUESTRTS signature";
    if (h->version != 0x00030000)
        return "not version 3.0";
    if (h->header_size != HDR_SIZE)
        return "bad header size";
    if (h->file_table_offset < 2 || h->file_table_size != 1)
        return "bad file table place";
    if (h->encryption_algorithm > 1)
        return "unknown encryption algorithm";
    z.checksum = 0;
    if (crc32_ieee(&z, sizeof z) != h->checksum)
        return "bad checksum";
    return NULL;
}

/* opens and checks FILE; WRITE: exclusively, for add. 1: a v3 file,
 * 2: a v1 file (only dump_v1 reads it), 0: neither */
static int vmgs_open(vmgs *v, const wchar_t *path, int write)
{
    uint8_t first[2 * SLOT], foot[512];
    vmgs_header h[2];
    const char *bad[2];
    LARGE_INTEGER sz;
    memset(v, 0, sizeof *v);
    v->h = CreateFileW(path, GENERIC_READ | (write ? GENERIC_WRITE : 0),
                       write ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (v->h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        printf("cannot open %ls (error %lu%s)\n", path, e,
               e == ERROR_SHARING_VIOLATION ? ": in use, shut the VM down first" : "");
        return 0;
    }
    if (!GetFileSizeEx(v->h, &sz) || sz.QuadPart < 3 * BLOCK + 512 ||
        !rd(v->h, (uint64_t)sz.QuadPart - 512, foot, 512) || memcmp(foot, "conectix", 8)) {
        printf("not a fixed VHD (no footer at the end)\n");
        return 0;
    }
    v->data_size = (uint64_t)sz.QuadPart - 512;
    v->blocks = (uint32_t)(v->data_size / BLOCK);
    printf("file: %llu bytes, %u blocks of data\n", (unsigned long long)sz.QuadPart, v->blocks);
    if (!rd(v->h, 0, first, sizeof first))
        return 0;
    memcpy(&h[0], first, HDR_SIZE);
    memcpy(&h[1], first + SLOT, HDR_SIZE);
    if (!memcmp(first + 512, "EFI PART", 8)) {
        printf("a VMGS version 1 file (GPT inside)\n");
        return 2;
    }
    for (int i = 0; i < 2; i++) {
        bad[i] = header_problem(&h[i]);
        printf("header %d: %s, sequence %u\n", i, bad[i] ? bad[i] : "valid", h[i].sequence);
    }
    if (bad[0] && bad[1]) {
        printf("no valid header (an empty guest state: boot the VM once first)\n");
        v->empty = 1;
        return 0;
    }
    if (!bad[0] && !bad[1]) {
        if (h[0].sequence == h[1].sequence + 1)
            v->active = 0;
        else if (h[1].sequence == h[0].sequence + 1)
            v->active = 1;
        else {
            printf("header sequences %u and %u are not one apart\n", h[0].sequence, h[1].sequence);
            return 0;
        }
    } else {
        v->active = bad[0] ? 1 : 0;
    }
    v->hdr = h[v->active];
    printf("active header %d: file table at block %u, encryption %s\n", v->active,
           v->hdr.file_table_offset, v->hdr.encryption_algorithm ? "AES-GCM" : "none");
    if (v->hdr.file_table_offset + 1 > v->blocks ||
        !rd(v->h, (uint64_t)v->hdr.file_table_offset * BLOCK, v->table, sizeof v->table)) {
        printf("cannot read the file table\n");
        return 0;
    }
    for (int i = 0; i < NFILES; i++) {
        const file_entry *e = &v->table[i];
        if (!e->alloc)
            continue;
        if (e->offset < 2 || (uint64_t)e->offset + e->alloc > v->blocks ||
            e->valid > (uint64_t)e->alloc * BLOCK) {
            printf("file %d: entry out of range\n", i);
            return 0;
        }
    }
    return 1;
}

static uint8_t *read_file(vmgs *v, int id, uint32_t *n)
{
    const file_entry *e = &v->table[id];
    *n = 0;
    if (!e->alloc || e->valid > MAX_NVRAM * 4)
        return NULL;
    uint8_t *p = malloc(e->valid ? (size_t)e->valid : 1);
    if (p && e->valid && !rd(v->h, (uint64_t)e->offset * BLOCK, p, (DWORD)e->valid)) {
        free(p);
        return NULL;
    }
    *n = (uint32_t)e->valid;
    return p;
}

/* ---- the NVRAM blob ---- */

static void name_str(const uint8_t *p, unsigned bytes, char *s, size_t cap)
{
    size_t k = 0;
    for (unsigned i = 0; i + 1 < bytes && k + 1 < cap; i += 2) {
        unsigned c = p[i] | p[i + 1] << 8;
        if (!c)
            break;
        s[k++] = c < 0x20 || c > 0x7e ? '?' : (char)c;
    }
    s[k] = 0;
}

static int name_is(const uint8_t *p, unsigned bytes, const char *want)
{
    char s[64];
    name_str(p, bytes, s, sizeof s);
    return bytes == 2 * (strlen(want) + 1) && !strcmp(s, want);
}

/* calls back for each variable; 0 when the blob is malformed */
typedef int (*var_fn)(const nv_var *h, const uint8_t *name, const uint8_t *data, void *ctx);
static int each_var(const uint8_t *b, uint32_t n, var_fn fn, void *ctx)
{
    uint32_t at = 0;
    while (n - at >= sizeof(nv_var)) {
        nv_var h;
        memcpy(&h, b + at, sizeof h);
        if (h.type != 0 || h.length < sizeof h || h.length > n - at ||
            h.length != sizeof h + h.name_bytes + h.data_bytes)
            return 0;
        const uint8_t *name = b + at + sizeof h;
        if (fn && !fn(&h, name, name + h.name_bytes, ctx))
            return 1;
        at += h.length;
    }
    return at == n;
}

static void print_cert(const uint8_t *der, uint32_t n, const char *indent)
{
    PCCERT_CONTEXT c = CertCreateCertificateContext(X509_ASN_ENCODING, der, n);
    if (!c) {
        printf("%sX.509, %u bytes, not parsed\n", indent, n);
        return;
    }
    char subj[256] = "", iss[256] = "";
    BYTE sha1[20];
    DWORD sl = sizeof sha1;
    CertGetNameStringA(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, subj, sizeof subj);
    CertGetNameStringA(c, CERT_NAME_SIMPLE_DISPLAY_TYPE, CERT_NAME_ISSUER_FLAG, NULL, iss, sizeof iss);
    printf("%sX.509 \"%s\" (issuer \"%s\"), %u bytes, SHA-1 ", indent, subj, iss, n);
    if (CryptHashCertificate(0, CALG_SHA1, 0, der, n, sha1, &sl))
        for (DWORD i = 0; i < sl; i++)
            printf("%02x", sha1[i]);
    printf("\n");
    CertFreeCertificateContext(c);
}

/* the signature lists in DATA (db, dbx, KEK, PK, MokList, ...) */
static void print_sig_lists(const uint8_t *d, uint32_t n)
{
    uint32_t at = 0;
    while (n - at >= sizeof(sig_list)) {
        sig_list l;
        char g[40];
        memcpy(&l, d + at, sizeof l);
        if (l.list_size < sizeof l + l.header_size || l.list_size > n - at || l.sig_size < 16 ||
            (l.list_size - sizeof l - l.header_size) % l.sig_size) {
            printf("      (not a signature list at byte %u)\n", at);
            return;
        }
        uint32_t cnt = (l.list_size - sizeof l - l.header_size) / l.sig_size;
        const uint8_t *s = d + at + sizeof l + l.header_size;
        if (!memcmp(&l.type, &x509_guid, sizeof(GUID))) {
            for (uint32_t i = 0; i < cnt; i++) {
                guid_str((const GUID *)(s + i * l.sig_size), g);
                printf("      owner %s:\n", g);
                print_cert(s + i * l.sig_size + 16, l.sig_size - 16, "        ");
            }
        } else {
            guid_str(&l.type, g);
            printf("      %u entr%s of type %s%s\n", cnt, cnt == 1 ? "y" : "ies", g,
                   !memcmp(&l.type, &sha256_guid, sizeof(GUID)) ? " (SHA-256)" : "");
        }
        at += l.list_size;
    }
}

static int dump_var(const nv_var *h, const uint8_t *name, const uint8_t *data, void *ctx)
{
    char s[80], g[40];
    (void)ctx;
    name_str(name, h->name_bytes, s, sizeof s);
    guid_str(&h->vendor, g);
    printf("  %-20s %s attr 0x%02x %5u bytes\n", s, g, (unsigned)h->attributes, h->data_bytes);
    int siglists = (!memcmp(&h->vendor, &shim_guid, sizeof(GUID)) &&
                    (!strcmp(s, "MokList") || !strcmp(s, "MokListRT") || !strcmp(s, "MokListX"))) ||
                   (!memcmp(&h->vendor, &imgsec_guid, sizeof(GUID)) &&
                    (!strcmp(s, "db") || !strcmp(s, "dbx"))) ||
                   (!memcmp(&h->vendor, &global_guid, sizeof(GUID)) &&
                    (!strcmp(s, "KEK") || !strcmp(s, "PK")));
    if (siglists) {
        const uint8_t *d = data;
        uint32_t n = h->data_bytes;
        /* authenticated variables (db, KEK, PK) keep only the lists */
        print_sig_lists(d, n);
    }
    return 1;
}

static int dump_v1(vmgs *v);

/* the file ids' names (openvmm's vmgs_format, MIT: facts) */
static const char *file_name(int id)
{
    static const char *const names[] = {
        "FILE_TABLE", "BIOS_NVRAM", "TPM_PPI", "TPM_NVRAM", "RTC_SKEW", "ATTEST", "KEY_PROTECTOR",
        "VM_UNIQUE_ID", "GUEST_FIRMWARE", "CUSTOM_UEFI", "GUEST_WATCHDOG", "HW_KEY_PROTECTOR", "",
        "GUEST_SECRET_KEY", "HIBERNATION_TOKEN", "PLATFORM_SEED", "PROVENANCE_DOC",
        "TPM_NVRAM_BACKUP", "PROVISIONING_MARKER", "TPM_185_NVRAM"};
    if (id == 63)
        return "EXTENDED_FILE_TABLE";
    return id >= 0 && id < (int)(sizeof names / sizeof names[0]) && names[id][0] ? names[id] : "?";
}

/* Shannon entropy of the bytes, in bits per byte */
static double entropy(const uint8_t *p, uint32_t n)
{
    uint32_t c[256] = {0};
    double e = 0;
    for (uint32_t i = 0; i < n; i++)
        c[p[i]]++;
    for (int i = 0; i < 256; i++)
        if (c[i]) {
            double q = (double)c[i] / n;
            e -= q * log2(q);
        }
    return e;
}

static int cmd_dump(const wchar_t *path)
{
    vmgs v;
    int ok = vmgs_open(&v, path, 0);
    if (ok == 2) {
        ok = dump_v1(&v);
    } else if (ok) {
        printf("files:\n");
        for (int i = 0; i < NFILES; i++)
            if (v.table[i].alloc) {
                uint32_t fn = 0;
                uint8_t *fb = read_file(&v, i, &fn);
                printf("  %2d %-19s block %u, %u blocks, %llu bytes%s", i, file_name(i),
                       v.table[i].offset, v.table[i].alloc, (unsigned long long)v.table[i].valid,
                       v.table[i].attributes & 1 ? ", encrypted" : "");
                if (fb && fn >= 256)
                    printf(", %.2f bits/byte", entropy(fb, fn));
                printf("\n");
                free(fb);
            }
        printf("(bits/byte near 8: random or encrypted; plain data is lower)\n");
        uint32_t n;
        uint8_t *b = read_file(&v, BIOS_NVRAM, &n);
        if (!b) {
            printf("no UEFI variables (file 1)\n");
        } else if (v.table[BIOS_NVRAM].attributes & 1) {
            printf("the UEFI variables are encrypted: not shown\n");
        } else {
            printf("UEFI variables (file 1, %u bytes):\n", n);
            if (!each_var(b, n, dump_var, NULL)) {
                printf("  the variable blob does not parse as the HCL format\n");
                ok = 0;
            }
        }
        free(b);
    }
    if (v.h != INVALID_HANDLE_VALUE && v.h)
        CloseHandle(v.h);
    return ok ? 0 : 1;
}

/* ---- add ---- */

typedef struct {
    uint8_t *out;
    uint32_t n, cap;
    const uint8_t *cert;
    uint32_t cert_n;
    uint8_t *mok; /* the old MokList's data */
    uint32_t mok_n, mok_attr;
    int have_mok, has_cert, dropped;
} add_ctx;

static int put_var(add_ctx *c, uint32_t attr, const uint8_t ts[16], const GUID *vendor,
                   const uint8_t *name, uint16_t name_bytes, const uint8_t *data, uint32_t data_bytes)
{
    nv_var h;
    uint32_t len = sizeof h + name_bytes + data_bytes;
    if (data_bytes > MAX_VAR_DATA || c->n + len > c->cap)
        return 0;
    memset(&h, 0, sizeof h);
    h.length = len;
    h.attributes = attr;
    if (ts)
        memcpy(h.timestamp, ts, 16);
    h.vendor = *vendor;
    h.name_bytes = name_bytes;
    h.data_bytes = (uint16_t)data_bytes;
    memcpy(c->out + c->n, &h, sizeof h);
    memcpy(c->out + c->n + sizeof h, name, name_bytes);
    memcpy(c->out + c->n + sizeof h + name_bytes, data, data_bytes);
    c->n += len;
    return 1;
}

static int find_cert(const uint8_t *d, uint32_t n, const uint8_t *cert, uint32_t cn)
{
    uint32_t at = 0;
    while (n - at >= sizeof(sig_list)) {
        sig_list l;
        memcpy(&l, d + at, sizeof l);
        if (l.list_size < sizeof l + l.header_size || l.list_size > n - at || l.sig_size < 16)
            return 0;
        if (!memcmp(&l.type, &x509_guid, sizeof(GUID)) && l.sig_size == 16 + cn) {
            const uint8_t *s = d + at + sizeof l + l.header_size;
            for (uint32_t k = 0; k + l.sig_size <= l.list_size - sizeof l - l.header_size; k += l.sig_size)
                if (!memcmp(s + k + 16, cert, cn))
                    return 1;
        }
        at += l.list_size;
    }
    return 0;
}

static int copy_var(const nv_var *h, const uint8_t *name, const uint8_t *data, void *ctx)
{
    add_ctx *c = ctx;
    if (!memcmp(&h->vendor, &shim_guid, sizeof(GUID))) {
        if (name_is(name, h->name_bytes, "MokList")) {
            c->have_mok = 1;
            c->mok = (uint8_t *)data;
            c->mok_n = h->data_bytes;
            c->mok_attr = h->attributes;
            c->has_cert = find_cert(data, h->data_bytes, c->cert, c->cert_n);
            return 1; /* written again at the end */
        }
        if (name_is(name, h->name_bytes, "MokNew") || name_is(name, h->name_bytes, "MokAuth")) {
            char s[16];
            name_str(name, h->name_bytes, s, sizeof s);
            printf("removing %s (a pending MokManager request)\n", s);
            c->dropped++;
            return 1;
        }
    }
    if (!put_var(c, h->attributes, h->timestamp, &h->vendor, name, h->name_bytes, data, h->data_bytes)) {
        c->n = UINT32_MAX;
        return 0;
    }
    return 1;
}

/* the smallest gap of COUNT free blocks; used[] lists offset/count pairs */
static uint32_t alloc_blocks(uint32_t (*used)[2], int nused, uint32_t count, uint32_t capacity)
{
    for (int i = 1; i < nused; i++) /* sort by offset */
        for (int j = i; j > 0 && used[j][0] < used[j - 1][0]; j--) {
            uint32_t t0 = used[j][0], t1 = used[j][1];
            used[j][0] = used[j - 1][0];
            used[j][1] = used[j - 1][1];
            used[j - 1][0] = t0;
            used[j - 1][1] = t1;
        }
    uint32_t end = 2, best = 0, best_free = 0;
    for (int i = 0; i < nused; i++) {
        if (used[i][0] < end)
            return 0;
        uint32_t f = used[i][0] - end;
        if (f >= count && (!best_free || f < best_free)) {
            best = end;
            best_free = f;
        }
        end = used[i][0] + used[i][1];
    }
    if (end < capacity && capacity - end >= count && (!best_free || capacity - end < best_free))
        best = end;
    return best;
}

static uint8_t *read_all(const wchar_t *path, uint32_t *n, uint32_t max)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz;
    uint8_t *p = NULL;
    *n = 0;
    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= max) {
        p = malloc((size_t)sz.QuadPart);
        if (p && rd(h, 0, p, (DWORD)sz.QuadPart))
            *n = (uint32_t)sz.QuadPart;
        else {
            free(p);
            p = NULL;
        }
    }
    CloseHandle(h);
    return p;
}

/* ---- version 1: what Hyper-V's own worker (vmwp, not OpenHCL) writes.
 * Learned from two of the owner's files (one enrolled by MokManager, one
 * not); openvmm reads v1 only from HvGuestState's JSON export:
 * - the VHD holds a GPT with one partition, type 700f0c12-1515-4e4d-
 *   8d32-53f685bf44af, "Guest Runtime State Partition";
 * - the partition's sectors 0 and 1 are two 0x60-byte headers:
 *   "GUESTRTS", u32 version 0x00010000, u32 CRC32 (over the 0x60 bytes,
 *   itself zeroed), u32 sequence, u32 header size 0x60, u32 entry size
 *   0x20, u32 active slot, then two slot entries {u64 sector, u64
 *   sectors, u64 valid bytes, u64 0} (sectors of 512 from the partition
 *   start). The valid header with the higher sequence is current;
 * - a slot holds the VM's runtime state as UTF-16LE JSON with its NUL:
 *   {"Version":..,"Devices":{"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad":
 *   {..,"States":{"Nvram":{"Vendors":{"<guid>":{"Variables":{"<name>":
 *   {"Attributes":N,"Data":[bytes]}}}},"LastUpdateTime":..}}}}};
 * - the worker writes the other slot, then the other header with
 *   sequence + 1 naming it (the old slot and header stay valid).
 * The GPT and the VHD footer do not change. ---- */

#define V1_PART_TYPE "700f0c12-1515-4e4d-8d32-53f685bf44af"
#define V1_BIOS_DEVICE "ac6b8dc1-3257-4a70-b1b2-a9c9215659ad"
#define V1_SHIM_VENDOR "605dab50-e046-4300-abb6-3dd810dd8b23"

#pragma pack(push, 1)
typedef struct {
    uint64_t signature;
    uint32_t version, checksum, sequence, header_size, entry_size, active;
    struct {
        uint64_t sector, sectors, valid, reserved;
    } slot[2];
} v1_header;
#pragma pack(pop)
_Static_assert(sizeof(v1_header) == 0x60, "v1 header");

typedef struct {
    uint64_t part; /* the partition's byte offset */
    uint64_t part_bytes;
    v1_header hdr;
    int cur; /* the current header's sector, 0 or 1 */
    char *json; /* the active slot's JSON as ASCII */
    size_t json_n;
    int had_nul;
} v1_store;

static int v1_header_ok(const v1_header *h)
{
    v1_header z = *h;
    z.checksum = 0;
    return !memcmp(&h->signature, "GUESTRTS", 8) && h->version == 0x00010000 &&
           h->header_size == 0x60 && h->entry_size == 0x20 && h->active < 2 &&
           crc32_ieee(&z, sizeof z) == h->checksum;
}

static int v1_load(vmgs *v, v1_store *s, int verbose)
{
    uint8_t gh[512], ent[128];
    uint64_t elba;
    uint32_t ecount, esize;
    memset(s, 0, sizeof *s);
    if (!rd(v->h, 512, gh, 512) || memcmp(gh, "EFI PART", 8))
        return 0;
    memcpy(&elba, gh + 72, 8);
    memcpy(&ecount, gh + 80, 4);
    memcpy(&esize, gh + 84, 4);
    if (esize < 128 || esize > 4096 || ecount > 256)
        return 0;
    for (uint32_t i = 0; i < ecount && !s->part; i++) {
        char t[40], name[40];
        uint64_t fl, ll;
        if (!rd(v->h, elba * 512 + (uint64_t)i * esize, ent, sizeof ent))
            return 0;
        guid_str((const GUID *)ent, t);
        memcpy(&fl, ent + 32, 8);
        memcpy(&ll, ent + 40, 8);
        name_str(ent + 56, 72, name, sizeof name);
        if (strcmp(t, "00000000-0000-0000-0000-000000000000") && verbose)
            printf("partition %u: \"%s\" type %s, LBA %llu..%llu\n", i, name, t,
                   (unsigned long long)fl, (unsigned long long)ll);
        if (!strcmp(t, V1_PART_TYPE) && ll >= fl + 2 && (ll + 1) * 512 <= v->data_size) {
            s->part = fl * 512;
            s->part_bytes = (ll - fl + 1) * 512;
        }
    }
    if (!s->part) {
        printf("no guest runtime state partition (type %s)\n", V1_PART_TYPE);
        return 0;
    }
    v1_header h[2];
    int ok[2];
    for (int i = 0; i < 2; i++) {
        ok[i] = rd(v->h, s->part + 512u * i, &h[i], sizeof h[i]) && v1_header_ok(&h[i]);
        if (verbose)
            printf("header %d: %s, sequence %u, active slot %u, slots: sector %llu (%llu bytes), "
                   "sector %llu (%llu bytes)\n",
                   i, ok[i] ? "valid" : "INVALID", h[i].sequence, h[i].active,
                   (unsigned long long)h[i].slot[0].sector, (unsigned long long)h[i].slot[0].valid,
                   (unsigned long long)h[i].slot[1].sector, (unsigned long long)h[i].slot[1].valid);
    }
    if (!ok[0] && !ok[1]) {
        printf("no valid header\n");
        return 0;
    }
    s->cur = !ok[0] ? 1 : !ok[1] ? 0 : (int32_t)(h[1].sequence - h[0].sequence) > 0 ? 1 : 0;
    s->hdr = h[s->cur];
    for (int i = 0; i < 2; i++)
        if (s->hdr.slot[i].sector < 2 ||
            (s->hdr.slot[i].sector + s->hdr.slot[i].sectors) * 512 > s->part_bytes ||
            s->hdr.slot[i].valid > s->hdr.slot[i].sectors * 512) {
            printf("slot %d out of the partition\n", i);
            return 0;
        }
    for (int i = 0; i < 2; i++)
        for (int k = i + 1; k < 2; k++)
            if (s->hdr.slot[i].sector < s->hdr.slot[k].sector + s->hdr.slot[k].sectors &&
                s->hdr.slot[k].sector < s->hdr.slot[i].sector + s->hdr.slot[i].sectors) {
                printf("the slots overlap\n");
                return 0;
            }
    uint32_t a = s->hdr.active;
    uint64_t n = s->hdr.slot[a].valid;
    if (n < 4 || n % 2 || n > 16u << 20)
        return 0;
    uint8_t *u = malloc((size_t)n);
    s->json = malloc((size_t)n / 2 + 1);
    if (!u || !s->json || !rd(v->h, s->part + s->hdr.slot[a].sector * 512, u, (DWORD)n)) {
        free(u);
        return 0;
    }
    size_t k = 0;
    for (size_t i = 0; i < n; i += 2) {
        unsigned c = u[i] | u[i + 1] << 8;
        if (!c) {
            s->had_nul = 1;
            break;
        }
        if (c > 0x7e) { /* not ASCII: shown as '?', never written back */
            c = '?';
            s->had_nul = -1000;
        }
        s->json[k++] = (char)c;
    }
    s->json[k] = 0;
    s->json_n = k;
    free(u);
    if (verbose)
        printf("current: header %d, slot %u, %llu bytes of UTF-16 JSON\n", s->cur, a,
               (unsigned long long)n);
    return 1;
}

/* a tiny JSON walker over the ASCII text: positions, no copies */
static size_t js_ws(const char *s, size_t i, size_t n)
{
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
        i++;
    return i;
}

/* the index after the value at I (after white space), or 0 */
static size_t js_skip(const char *s, size_t i, size_t n, int depth)
{
    i = js_ws(s, i, n);
    if (i >= n || depth > 64)
        return 0;
    if (s[i] == '"') {
        for (i++; i < n; i++)
            if (s[i] == '\\')
                i++;
            else if (s[i] == '"')
                return i + 1;
        return 0;
    }
    if (s[i] == '{' || s[i] == '[') {
        char close = s[i] == '{' ? '}' : ']';
        i = js_ws(s, i + 1, n);
        if (i < n && s[i] == close)
            return i + 1;
        for (;;) {
            if (close == '}') {
                i = js_skip(s, i, n, depth + 1); /* the key */
                if (!i || (i = js_ws(s, i, n)) >= n || s[i] != ':')
                    return 0;
                i++;
            }
            i = js_skip(s, i, n, depth + 1);
            if (!i || (i = js_ws(s, i, n)) >= n)
                return 0;
            if (s[i] == close)
                return i + 1;
            if (s[i] != ',')
                return 0;
            i++;
        }
    }
    size_t b = i;
    while (i < n && (isalnum((unsigned char)s[i]) || s[i] == '-' || s[i] == '+' || s[i] == '.'))
        i++;
    return i > b ? i : 0;
}

typedef struct {
    size_t key, key_n; /* inside the quotes */
    size_t val, val_end;
    size_t start, end; /* the member's text, key to value */
} js_member;

/* the members of the object at OBJ ('{'), at most MAX; -1 if malformed */
static int js_members(const char *s, size_t obj, size_t n, js_member *m, int max)
{
    size_t i = js_ws(s, obj, n);
    int k = 0;
    if (i >= n || s[i] != '{')
        return -1;
    i = js_ws(s, i + 1, n);
    if (i < n && s[i] == '}')
        return 0;
    for (;;) {
        js_member t;
        if (i >= n || s[i] != '"')
            return -1;
        t.start = i;
        t.key = i + 1;
        size_t e = js_skip(s, i, n, 0);
        if (!e)
            return -1;
        t.key_n = e - 1 - t.key;
        i = js_ws(s, e, n);
        if (i >= n || s[i] != ':')
            return -1;
        t.val = js_ws(s, i + 1, n);
        t.val_end = js_skip(s, t.val, n, 0);
        if (!t.val_end)
            return -1;
        t.end = t.val_end;
        if (k < max)
            m[k] = t;
        k++;
        i = js_ws(s, t.val_end, n);
        if (i < n && s[i] == '}')
            return k > max ? -1 : k;
        if (i >= n || s[i] != ',')
            return -1;
        i = js_ws(s, i + 1, n);
    }
}

static int js_key_is(const char *s, const js_member *m, const char *key)
{
    size_t l = strlen(key);
    return m->key_n == l && !_strnicmp(s + m->key, key, l);
}

/* the value of KEY in the object at OBJ, or 0 */
static size_t js_get(const char *s, size_t obj, size_t n, const char *key)
{
    static js_member m[512];
    int k = js_members(s, obj, n, m, 512);
    for (int i = 0; i < k; i++)
        if (js_key_is(s, &m[i], key))
            return m[i].val;
    return 0;
}

/* a "Data" array of byte numbers -> malloc'ed bytes */
static uint8_t *js_bytes(const char *s, size_t i, size_t n, uint32_t *out_n)
{
    size_t end = js_skip(s, i, n, 0);
    *out_n = 0;
    if (!end || s[i] != '[')
        return NULL;
    uint8_t *b = malloc(end - i);
    uint32_t k = 0;
    if (!b)
        return NULL;
    for (i++; i < end;) {
        i = js_ws(s, i, end);
        if (s[i] == ']')
            break;
        unsigned v = 0;
        int dig = 0;
        while (i < end && s[i] >= '0' && s[i] <= '9' && v < 1000) {
            v = v * 10 + (unsigned)(s[i++] - '0');
            dig++;
        }
        if (!dig || v > 255) {
            free(b);
            return NULL;
        }
        b[k++] = (uint8_t)v;
        i = js_ws(s, i, end);
        if (s[i] == ',')
            i++;
    }
    *out_n = k;
    return b;
}

/* the Vendors object of the BIOS loader's Nvram state, or 0 */
static size_t v1_vendors(const v1_store *st)
{
    const char *s = st->json;
    size_t n = st->json_n, x = 0;
    if (!(x = js_get(s, 0, n, "Devices")) || !(x = js_get(s, x, n, V1_BIOS_DEVICE)) ||
        !(x = js_get(s, x, n, "States")) || !(x = js_get(s, x, n, "Nvram")) ||
        !(x = js_get(s, x, n, "Vendors")))
        return 0;
    return x;
}

static int v1_dump_vars(const v1_store *st)
{
    const char *s = st->json;
    size_t n = st->json_n, vendors = v1_vendors(st);
    static js_member ven[64], var[256];
    if (!vendors) {
        printf("no Devices/%s/States/Nvram/Vendors in the JSON\n", V1_BIOS_DEVICE);
        return 0;
    }
    int nv = js_members(s, vendors, n, ven, 64);
    printf("UEFI variables:\n");
    for (int i = 0; i < nv && i < 64; i++) {
        GUID g;
        char gs[40];
        snprintf(gs, sizeof gs, "%.*s", (int)ven[i].key_n, s + ven[i].key);
        size_t vars = js_get(s, ven[i].val, n, "Variables");
        int nvar = vars ? js_members(s, vars, n, var, 256) : -1;
        unsigned d1, d2, d3, b[8];
        if (sscanf(gs, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1], &b[2],
                   &b[3], &b[4], &b[5], &b[6], &b[7]) != 11) {
            printf("  vendor \"%s\": not a GUID\n", gs);
            continue;
        }
        g.Data1 = d1;
        g.Data2 = (unsigned short)d2;
        g.Data3 = (unsigned short)d3;
        for (int k = 0; k < 8; k++)
            g.Data4[k] = (unsigned char)b[k];
        for (int k = 0; k < nvar && k < 256; k++) {
            size_t at = js_get(s, var[k].val, n, "Attributes"), da = js_get(s, var[k].val, n, "Data");
            uint32_t dn = 0;
            uint8_t *data = da ? js_bytes(s, da, n, &dn) : NULL;
            uint8_t name[130];
            size_t ln = var[k].key_n > 63 ? 63 : var[k].key_n;
            nv_var h;
            memset(&h, 0, sizeof h);
            for (size_t c = 0; c < ln; c++) {
                name[2 * c] = (uint8_t)s[var[k].key + c];
                name[2 * c + 1] = 0;
            }
            name[2 * ln] = name[2 * ln + 1] = 0;
            h.attributes = at ? (uint32_t)strtoul(s + at, NULL, 10) : 0;
            h.vendor = g;
            h.name_bytes = (uint16_t)(2 * ln + 2);
            h.data_bytes = (uint16_t)(dn > 65535 ? 65535 : dn);
            dump_var(&h, name, data ? data : (const uint8_t *)"", NULL);
            free(data);
        }
    }
    return 1;
}

/* the JSON's outline: top-level keys, each device and its States, with
 * the size of each value's text (where a vTPM's state would show) */
static void put_key(const char *k, size_t n)
{
    for (size_t i = 0; i < n && i < 60; i++)
        putchar(k[i] >= 0x20 && k[i] < 0x7f ? k[i] : '?');
}

static void v1_outline(const v1_store *st)
{
    const char *s = st->json;
    size_t n = st->json_n, dev;
    static js_member top[64], devs[64], states[64];
    int nt = js_members(s, 0, n, top, 64);
    printf("JSON outline:\n");
    for (int i = 0; i < nt && i < 64; i++)
    {
        printf("  ");
        put_key(s + top[i].key, top[i].key_n);
        printf(": %llu bytes\n", (unsigned long long)(top[i].val_end - top[i].val));
    }
    if (!(dev = js_get(s, 0, n, "Devices")))
        return;
    int nd = js_members(s, dev, n, devs, 64);
    for (int i = 0; i < nd && i < 64; i++) {
        printf("  Devices/");
        put_key(s + devs[i].key, devs[i].key_n);
        printf(": %llu bytes\n", (unsigned long long)(devs[i].val_end - devs[i].val));
        size_t sts = js_get(s, devs[i].val, n, "States");
        int ns = sts ? js_members(s, sts, n, states, 64) : 0;
        for (int k = 0; k < ns && k < 64; k++)
        {
            printf("    States/");
            put_key(s + states[k].key, states[k].key_n);
            printf(": %llu bytes\n", (unsigned long long)(states[k].val_end - states[k].val));
        }
    }
}

static int dump_v1(vmgs *v)
{
    v1_store st;
    int ok = v1_load(v, &st, 1);
    if (ok)
        v1_outline(&st);
    ok = ok && v1_dump_vars(&st);
    free(st.json);
    return ok;
}

/* text buffer for the new JSON */
typedef struct {
    char *p;
    size_t n, cap;
} sbuf;

static int sb_put(sbuf *b, const char *s, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t c = (b->n + n + 1) * 2;
        char *q = realloc(b->p, c);
        if (!q)
            return 0;
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = 0;
    return 1;
}

static int sb_puts(sbuf *b, const char *s)
{
    return sb_put(b, s, strlen(s));
}

static int sb_mok_var(sbuf *b, const uint8_t *d, uint32_t n)
{
    char t[8];
    if (!sb_puts(b, "\"MokList\":{\"Attributes\":3,\"Data\":["))
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        int l = snprintf(t, sizeof t, i ? ",%u" : "%u", d[i]);
        if (!sb_put(b, t, (size_t)l))
            return 0;
    }
    return sb_put(b, "]}", 2);
}

static int add_v1(vmgs *v, const uint8_t *cert, uint32_t cn)
{
    v1_store st;
    sbuf out = {0};
    uint8_t *old_mok = NULL, *mok = NULL, *u = NULL;
    uint32_t old_n = 0;
    int rc = 1;
    static js_member ven[64], var[256];
    if (!v1_load(v, &st, 1))
        goto done;
    if (st.had_nul < 0) {
        printf("the JSON has non-ASCII text: not written\n");
        goto done;
    }
    const char *s = st.json;
    size_t n = st.json_n, vendors = v1_vendors(&st);
    if (!vendors) {
        printf("no UEFI variables in the JSON: not written\n");
        goto done;
    }
    int nv = js_members(s, vendors, n, ven, 64);
    if (nv < 0 || nv > 64) {
        printf("the Vendors object does not parse: not written\n");
        goto done;
    }
    int shim = -1;
    for (int i = 0; i < nv; i++)
        if (js_key_is(s, &ven[i], V1_SHIM_VENDOR))
            shim = i;
    size_t vars = shim >= 0 ? js_get(s, ven[shim].val, n, "Variables") : 0;
    int nvar = vars ? js_members(s, vars, n, var, 256) : 0;
    if (nvar < 0 || nvar > 256) {
        printf("shim's Variables object does not parse: not written\n");
        goto done;
    }
    int drop = 0, have = 0;
    for (int k = 0; k < nvar; k++) {
        if (js_key_is(s, &var[k], "MokList")) {
            size_t at = js_get(s, var[k].val, n, "Attributes"), da = js_get(s, var[k].val, n, "Data");
            if (!at || strtoul(s + at, NULL, 10) != VAR_NV_BS || !da ||
                !(old_mok = js_bytes(s, da, n, &old_n))) {
                printf("MokList is not NV|BS with data: not written\n");
                goto done;
            }
            have = find_cert(old_mok, old_n, cert, cn);
        } else if (js_key_is(s, &var[k], "MokNew") || js_key_is(s, &var[k], "MokAuth")) {
            printf("removing %.*s (a pending MokManager request)\n", (int)var[k].key_n, s + var[k].key);
            drop++;
        }
    }
    if (have && !drop) {
        printf("the certificate is in MokList already: nothing to do\n");
        rc = 0;
        goto done;
    }
    sig_list l;
    uint32_t add = have ? 0 : sizeof l + 16 + cn;
    mok = malloc(old_n + add + 1);
    if (!mok)
        goto done;
    if (old_n)
        memcpy(mok, old_mok, old_n);
    if (add) {
        l.type = x509_guid;
        l.list_size = add;
        l.header_size = 0;
        l.sig_size = 16 + cn;
        memcpy(mok + old_n, &l, sizeof l);
        memcpy(mok + old_n + sizeof l, &shim_guid, 16);
        memcpy(mok + old_n + sizeof l + 16, cert, cn);
    }
    /* the new text: shim's Variables (or vendor) rebuilt, the rest as it was */
    if (vars) {
        int first = 1;
        if (!sb_put(&out, s, vars) || !sb_put(&out, "{", 1))
            goto done;
        for (int k = 0; k < nvar; k++) {
            if (js_key_is(s, &var[k], "MokList") || js_key_is(s, &var[k], "MokNew") ||
                js_key_is(s, &var[k], "MokAuth"))
                continue;
            if ((!first && !sb_put(&out, ",", 1)) || !sb_put(&out, s + var[k].start, var[k].end - var[k].start))
                goto done;
            first = 0;
        }
        size_t vend = js_skip(s, vars, n, 0);
        if ((!first && !sb_put(&out, ",", 1)) || !sb_mok_var(&out, mok, old_n + add) ||
            !sb_put(&out, "}", 1) || !sb_put(&out, s + vend, n - vend))
            goto done;
    } else {
        size_t in = js_ws(s, vendors, n) + 1;
        if (!sb_put(&out, s, in) || !sb_puts(&out, "\"" V1_SHIM_VENDOR "\":{\"Variables\":{") ||
            !sb_mok_var(&out, mok, old_n + add) || !sb_put(&out, "}}", 2) ||
            (nv && !sb_put(&out, ",", 1)) || !sb_put(&out, s + in, n - in))
            goto done;
    }
    size_t whole = js_skip(out.p, 0, out.n, 0);
    if (!whole || js_ws(out.p, whole, out.n) != out.n) {
        printf("internal: the new JSON does not parse\n");
        goto done;
    }
    /* UTF-16LE with the NUL, into the other slot, then the other header */
    uint32_t b = st.hdr.active ^ 1;
    uint64_t un = (uint64_t)(out.n + (st.had_nul ? 1 : 0)) * 2, cap = st.hdr.slot[b].sectors * 512;
    if (un > cap) {
        printf("the new state (%llu bytes) does not fit the slot (%llu): not written\n",
               (unsigned long long)un, (unsigned long long)cap);
        goto done;
    }
    u = calloc(1, (size_t)cap);
    if (!u)
        goto done;
    for (size_t i = 0; i < out.n; i++)
        u[2 * i] = (uint8_t)out.p[i];
    if (!wr(v->h, st.part + st.hdr.slot[b].sector * 512, u, (DWORD)cap) || !FlushFileBuffers(v->h)) {
        printf("writing the slot failed (error %lu); the current state is untouched\n", GetLastError());
        goto done;
    }
    v1_header nh = st.hdr;
    nh.sequence = st.hdr.sequence + 1;
    nh.active = b;
    nh.slot[b].valid = un;
    nh.checksum = 0;
    nh.checksum = crc32_ieee(&nh, sizeof nh);
    int hs = st.cur ^ 1;
    if (!wr(v->h, st.part + 512u * hs, &nh, sizeof nh) || !FlushFileBuffers(v->h)) {
        printf("writing the header failed (error %lu)\n", GetLastError());
        goto done;
    }
    printf("written: slot %u (%llu bytes of UTF-16 JSON), header %d sequence %u\n", b,
           (unsigned long long)un, hs, nh.sequence);
    rc = 0;
done:
    free(st.json);
    free(out.p);
    free(old_mok);
    free(mok);
    free(u);
    return rc;
}

static int cmd_add(const wchar_t *path, const wchar_t *cert_path)
{
    uint32_t cn;
    uint8_t *cert = read_all(cert_path, &cn, 16384);
    PCCERT_CONTEXT cc = cert ? CertCreateCertificateContext(X509_ASN_ENCODING, cert, cn) : NULL;
    if (!cc) {
        printf("%ls is not a DER X.509 certificate\n", cert_path);
        return 1;
    }
    CertFreeCertificateContext(cc);
    print_cert(cert, cn, "certificate: ");

    /* the first original stays as FILE.before-mok */
    wchar_t bak[MAX_PATH * 2];
    _snwprintf(bak, MAX_PATH * 2 - 1, L"%ls.before-mok", path);
    bak[MAX_PATH * 2 - 1] = 0;
    if (GetFileAttributesW(bak) == INVALID_FILE_ATTRIBUTES) {
        if (!CopyFileW(path, bak, TRUE)) {
            DWORD e = GetLastError();
            printf("cannot copy to %ls (error %lu%s)\n", bak, e,
                   e == ERROR_SHARING_VIOLATION ? ": in use, shut the VM down first" : "");
            return 1;
        }
        printf("kept the original as %ls\n", bak);
    }

    vmgs v;
    int rc = 1;
    uint8_t *old = NULL, *blob = NULL, *mok = NULL;
    add_ctx c;
    memset(&c, 0, sizeof c);
    int kind = vmgs_open(&v, path, 1);
    if (!kind && v.empty) {
        printf("nothing written: the VM has not booted with this file yet (exit code 3)\n");
        rc = 3;
        goto out;
    }
    if (kind == 2) {
        rc = add_v1(&v, cert, cn);
        if (!rc) {
            CloseHandle(v.h);
            v.h = NULL;
            printf("\nread back:\n");
            rc = cmd_dump(path);
        }
        goto out;
    }
    if (kind != 1)
        goto out;
    if (v.hdr.encryption_algorithm || (v.table[BIOS_NVRAM].attributes & 1)) {
        printf("an encrypted guest state: not written\n");
        goto out;
    }
    uint32_t on;
    old = read_file(&v, BIOS_NVRAM, &on);
    if (!old) {
        printf("no UEFI variables in the file (boot the VM once first)\n");
        goto out;
    }
    c.cap = MAX_NVRAM;
    c.out = blob = malloc(MAX_NVRAM);
    c.cert = cert;
    c.cert_n = cn;
    if (!blob || !each_var(old, on, copy_var, &c) || c.n == UINT32_MAX) {
        printf("the UEFI variables do not parse (or no room): not written\n");
        goto out;
    }
    if (c.have_mok && c.mok_attr != VAR_NV_BS) {
        printf("MokList has attributes 0x%x, not NV|BS: not written\n", (unsigned)c.mok_attr);
        goto out;
    }
    if (c.has_cert && !c.dropped) {
        printf("the certificate is in MokList already: nothing to do\n");
        rc = 0;
        goto out;
    }
    /* MokList = the old lists + one X.509 list with this certificate */
    sig_list l;
    uint32_t keep = c.have_mok ? c.mok_n : 0, add = c.has_cert ? 0 : sizeof l + 16 + cn;
    mok = malloc(keep + add + 1);
    if (!mok)
        goto out;
    if (keep)
        memcpy(mok, c.mok, keep);
    if (add) {
        l.type = x509_guid;
        l.list_size = add;
        l.header_size = 0;
        l.sig_size = 16 + cn;
        memcpy(mok + keep, &l, sizeof l);
        memcpy(mok + keep + sizeof l, &shim_guid, 16); /* owner, as mokutil does */
        memcpy(mok + keep + sizeof l + 16, cert, cn);
    }
    static const uint8_t mok_name[] = {'M', 0, 'o', 0, 'k', 0, 'L', 0, 'i', 0, 's', 0, 't', 0, 0, 0};
    if (!put_var(&c, VAR_NV_BS, NULL, &shim_guid,
                 mok_name, sizeof mok_name, mok, keep + add)) {
        printf("MokList would exceed the size limits: not written\n");
        goto out;
    }
    if (!each_var(blob, c.n, NULL, NULL)) {
        printf("internal: the new blob does not parse\n");
        goto out;
    }

    /* new blocks for the variables and the file table, then the header */
    uint32_t used[NFILES + 1][2];
    int nu = 0;
    for (int i = 0; i < NFILES; i++)
        if (v.table[i].alloc && i != FILE_TABLE) {
            used[nu][0] = v.table[i].offset;
            used[nu++][1] = v.table[i].alloc;
        }
    used[nu][0] = v.hdr.file_table_offset;
    used[nu++][1] = 1;
    uint32_t nblk = (c.n + BLOCK - 1) / BLOCK, at_data = alloc_blocks(used, nu, nblk, v.blocks);
    if (!at_data) {
        printf("no free space in the file\n");
        goto out;
    }
    used[nu][0] = at_data;
    used[nu++][1] = nblk;
    uint32_t at_table = alloc_blocks(used, nu, 1, v.blocks);
    if (!at_table) {
        printf("no free space in the file\n");
        goto out;
    }
    file_entry table[NFILES];
    memcpy(table, v.table, sizeof table);
    memset(&table[BIOS_NVRAM], 0, sizeof table[BIOS_NVRAM]);
    table[BIOS_NVRAM].offset = at_data;
    table[BIOS_NVRAM].alloc = nblk;
    table[BIOS_NVRAM].valid = c.n;
    memset(&table[FILE_TABLE], 0, sizeof table[FILE_TABLE]);
    table[FILE_TABLE].offset = at_table;
    table[FILE_TABLE].alloc = 1;
    table[FILE_TABLE].valid = sizeof table;
    uint8_t *pad = calloc(nblk, BLOCK);
    if (!pad)
        goto out;
    memcpy(pad, blob, c.n);
    int w = wr(v.h, (uint64_t)at_data * BLOCK, pad, nblk * BLOCK) &&
            wr(v.h, (uint64_t)at_table * BLOCK, table, sizeof table) && FlushFileBuffers(v.h);
    free(pad);
    if (!w) {
        printf("writing the data failed (error %lu); the old state is untouched\n", GetLastError());
        goto out;
    }
    vmgs_header nh = v.hdr;
    nh.sequence = v.hdr.sequence + 1;
    nh.file_table_offset = at_table;
    nh.file_table_size = 1;
    nh.checksum = 0;
    nh.checksum = crc32_ieee(&nh, sizeof nh);
    int slot = v.active ? 0 : 1;
    if (!wr(v.h, (uint64_t)slot * SLOT, &nh, sizeof nh) || !FlushFileBuffers(v.h)) {
        printf("writing the header failed (error %lu)\n", GetLastError());
        goto out;
    }
    printf("written: UEFI variables %u -> %u bytes at block %u, file table at block %u, header %d "
           "sequence %u\n",
           on, c.n, at_data, at_table, slot, nh.sequence);
    CloseHandle(v.h);
    v.h = NULL;
    printf("\nread back:\n");
    rc = cmd_dump(path);
out:
    if (v.h && v.h != INVALID_HANDLE_VALUE)
        CloseHandle(v.h);
    free(old);
    free(blob);
    free(mok);
    free(cert);
    return rc;
}

/* ---- keygen ---- */

static BOOL encode(LPCSTR type, const void *in, BYTE **out, DWORD *n)
{
    return CryptEncodeObjectEx(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, type, in,
                               CRYPT_ENCODE_ALLOC_FLAG, NULL, out, n);
}

/* DER: a tag and length before N content bytes at O (O may be NULL: size only) */
static size_t der_hdr(uint8_t *o, uint8_t tag, size_t n)
{
    size_t k = 0;
    uint8_t t[6];
    if (n < 128) {
        t[k++] = tag;
        t[k++] = (uint8_t)n;
    } else {
        int b = n > 0xffffff ? 4 : n > 0xffff ? 3 : n > 0xff ? 2 : 1;
        t[k++] = tag;
        t[k++] = (uint8_t)(0x80 | b);
        while (b--)
            t[k++] = (uint8_t)(n >> (8 * b));
    }
    if (o)
        memcpy(o, t, k);
    return k;
}

/* an INTEGER from N little-endian bytes (CAPI's order) */
static size_t der_int_le(uint8_t *o, const uint8_t *le, size_t n)
{
    while (n > 1 && !le[n - 1])
        n--;
    int pad = (le[n - 1] & 0x80) != 0;
    size_t h = der_hdr(o, 0x02, n + pad);
    if (o) {
        if (pad)
            o[h] = 0;
        for (size_t i = 0; i < n; i++)
            o[h + pad + i] = le[n - 1 - i];
    }
    return h + pad + n;
}

/* CAPI PRIVATEKEYBLOB -> PKCS#8 PrivateKeyInfo (with PKCS#1 RSAPrivateKey
 * inside), in a malloc'ed buffer */
static uint8_t *pkcs8_from_blob(const uint8_t *blob, DWORD blob_n, DWORD *out_n)
{
    RSAPUBKEY rk;
    if (blob_n < 8 + sizeof rk)
        return NULL;
    memcpy(&rk, blob + 8, sizeof rk);
    size_t b8 = rk.bitlen / 8, b16 = rk.bitlen / 16;
    if (rk.magic != 0x32415352 /* RSA2 */ || blob_n < 8 + sizeof rk + b8 * 2 + b16 * 5)
        return NULL;
    uint8_t e[4];
    memcpy(e, &rk.pubexp, 4);
    const uint8_t *p = blob + 8 + sizeof rk;
    /* the blob's order: n, p, q, dp, dq, qinv, d; PKCS#1's: 0, n, e, d, p, q, dp, dq, qinv */
    const uint8_t *part[8] = {p, e, p + b8 + 5 * b16, p + b8, p + b8 + b16, p + b8 + 2 * b16,
                              p + b8 + 3 * b16, p + b8 + 4 * b16};
    size_t len[8] = {b8, 4, b8, b16, b16, b16, b16, b16};
    static const uint8_t zero = 0;
    static const uint8_t alg[] = {0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                  0x0d, 0x01, 0x01, 0x01, 0x05, 0x00}; /* rsaEncryption, NULL */
    size_t body = der_int_le(NULL, &zero, 1);
    for (int i = 0; i < 8; i++)
        body += der_int_le(NULL, part[i], len[i]);
    size_t rsa = der_hdr(NULL, 0x30, body) + body;
    size_t inner = der_int_le(NULL, &zero, 1) + sizeof alg + der_hdr(NULL, 0x04, rsa) + rsa;
    size_t total = der_hdr(NULL, 0x30, inner) + inner;
    uint8_t *o = malloc(total), *q = o;
    if (!o)
        return NULL;
    q += der_hdr(q, 0x30, inner);
    q += der_int_le(q, &zero, 1);
    memcpy(q, alg, sizeof alg);
    q += sizeof alg;
    q += der_hdr(q, 0x04, rsa);
    q += der_hdr(q, 0x30, body);
    q += der_int_le(q, &zero, 1);
    for (int i = 0; i < 8; i++)
        q += der_int_le(q, part[i], len[i]);
    *out_n = (DWORD)total;
    return o;
}

/* an ACL for the current user only (SDDL protected DACL); INHERIT for a folder */
static int owner_only_sa(SECURITY_ATTRIBUTES *sa, int inherit)
{
    HANDLE tok;
    BYTE buf[256];
    DWORD n;
    wchar_t *sid = NULL, sddl[256];
    int ok = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return 0;
    if (GetTokenInformation(tok, TokenUser, buf, sizeof buf, &n) &&
        ConvertSidToStringSidW(((TOKEN_USER *)buf)->User.Sid, &sid)) {
        _snwprintf(sddl, 255, L"D:P(A;%ls;FA;;;%ls)", inherit ? L"OICI" : L"", sid);
        sddl[255] = 0;
        sa->nLength = sizeof *sa;
        sa->bInheritHandle = FALSE;
        ok = ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1,
                                                                  &sa->lpSecurityDescriptor, NULL);
        LocalFree(sid);
    }
    CloseHandle(tok);
    return ok;
}

static int write_new(const wchar_t *path, const void *p, DWORD n, SECURITY_ATTRIBUTES *sa)
{
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD put = 0;
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    int ok = WriteFile(h, p, n, &put, NULL) && put == n;
    CloseHandle(h);
    if (!ok)
        DeleteFileW(path);
    return ok;
}

/* a self-signed module signing certificate for the key H (a CAPI
 * provider with KEYSPEC, or an NCrypt key handle), with the extensions of
 * Ubuntu's DKMS MOK: codeSigning and the module-signing OID, digital
 * signature, not a CA, a subject key identifier. SHA-256 with RSA, valid
 * from yesterday for 10 years. NULL (and a message) on failure. */
static PCCERT_CONTEXT self_signed(HCRYPTPROV_OR_NCRYPT_KEY_HANDLE h, DWORD keyspec,
                                  CERT_NAME_BLOB *subject, CRYPT_KEY_PROV_INFO *kpi, DWORD flags)
{
    BYTE *eku_enc = NULL, *ku_enc = NULL, *bc_enc = NULL, *ski_enc = NULL;
    DWORD eku_n, ku_n, bc_n, ski_n;
    CERT_PUBLIC_KEY_INFO *pki = NULL;
    PCCERT_CONTEXT cert = NULL;
    LPSTR eku_ids[] = {(LPSTR)szOID_PKIX_KP_CODE_SIGNING, (LPSTR) "1.3.6.1.4.1.2312.16.1.2"};
    CERT_ENHKEY_USAGE eku = {2, eku_ids};
    BYTE ku_bits = CERT_DIGITAL_SIGNATURE_KEY_USAGE;
    CRYPT_BIT_BLOB ku = {1, &ku_bits, 7};
    CERT_BASIC_CONSTRAINTS2_INFO bc = {FALSE, FALSE, 0};
    DWORD pki_n = 0;
    BYTE ski[20];
    DWORD ski_len = sizeof ski;
    if (!CryptExportPublicKeyInfo(h, keyspec, X509_ASN_ENCODING, NULL, &pki_n) ||
        !(pki = malloc(pki_n)) ||
        !CryptExportPublicKeyInfo(h, keyspec, X509_ASN_ENCODING, pki, &pki_n) ||
        !CryptHashCertificate(0, CALG_SHA1, 0, pki->PublicKey.pbData, pki->PublicKey.cbData, ski,
                              &ski_len)) {
        printf("cannot read the public key (error %lu)\n", GetLastError());
        goto out;
    }
    CRYPT_DATA_BLOB ski_blob = {ski_len, ski};
    if (!encode(X509_ENHANCED_KEY_USAGE, &eku, &eku_enc, &eku_n) ||
        !encode(X509_KEY_USAGE, &ku, &ku_enc, &ku_n) ||
        !encode(X509_BASIC_CONSTRAINTS2, &bc, &bc_enc, &bc_n) ||
        !encode(szOID_SUBJECT_KEY_IDENTIFIER, &ski_blob, &ski_enc, &ski_n)) {
        printf("cannot encode the extensions (error %lu)\n", GetLastError());
        goto out;
    }
    CERT_EXTENSION ext[4] = {
        {(LPSTR)szOID_BASIC_CONSTRAINTS2, TRUE, {bc_n, bc_enc}},
        {(LPSTR)szOID_KEY_USAGE, TRUE, {ku_n, ku_enc}},
        {(LPSTR)szOID_ENHANCED_KEY_USAGE, FALSE, {eku_n, eku_enc}},
        {(LPSTR)szOID_SUBJECT_KEY_IDENTIFIER, FALSE, {ski_n, ski_enc}},
    };
    CERT_EXTENSIONS exts = {4, ext};
    CRYPT_ALGORITHM_IDENTIFIER alg = {(LPSTR)szOID_RSA_SHA256RSA, {0, NULL}};
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER t = {{ft.dwLowDateTime, ft.dwHighDateTime}}, a = t, b = t;
    const ULONGLONG day = 864000000000ull;
    a.QuadPart -= day;
    b.QuadPart += day * 3652;
    FILETIME fa = {a.LowPart, a.HighPart}, fb = {b.LowPart, b.HighPart};
    SYSTEMTIME from, to;
    FileTimeToSystemTime(&fa, &from);
    FileTimeToSystemTime(&fb, &to);
    cert = CertCreateSelfSignCertificate(h, subject, flags, kpi, &alg, &from, &to, &exts);
    if (!cert)
        printf("CertCreateSelfSignCertificate failed (error %lu)\n", GetLastError());
out:
    free(pki);
    LocalFree(eku_enc);
    LocalFree(ku_enc);
    LocalFree(bc_enc);
    LocalFree(ski_enc);
    return cert;
}

static int cmd_keygen(const wchar_t *dir, const wchar_t *name)
{
    wchar_t der_path[MAX_PATH], priv_path[MAX_PATH], subj[160], cont[64];
    _snwprintf(der_path, MAX_PATH - 1, L"%ls\\MOK.der", dir);
    _snwprintf(priv_path, MAX_PATH - 1, L"%ls\\MOK.priv", dir);
    der_path[MAX_PATH - 1] = priv_path[MAX_PATH - 1] = 0;
    int have_der = GetFileAttributesW(der_path) != INVALID_FILE_ATTRIBUTES,
        have_priv = GetFileAttributesW(priv_path) != INVALID_FILE_ATTRIBUTES;
    if (have_der && have_priv) {
        printf("%ls and MOK.priv exist: kept\n", der_path);
        return 0;
    }
    if (have_der || have_priv) {
        printf("only one of MOK.der and MOK.priv is in %ls: not touched, look at it\n", dir);
        return 1;
    }
    SECURITY_ATTRIBUTES sa_dir, sa_file;
    if (!owner_only_sa(&sa_dir, 1) || !owner_only_sa(&sa_file, 0)) {
        printf("cannot build the owner-only ACL (error %lu)\n", GetLastError());
        return 1;
    }
    if (!CreateDirectoryW(dir, &sa_dir) && GetLastError() != ERROR_ALREADY_EXISTS) {
        printf("cannot create %ls (error %lu)\n", dir, GetLastError());
        return 1;
    }
    _snwprintf(subj, 159, L"CN=VirtualSlop MOK %ls", name);
    subj[159] = 0;
    BYTE nm[512];
    DWORD nl = sizeof nm;
    if (!CertStrToNameW(X509_ASN_ENCODING, subj, CERT_X500_NAME_STR | CERT_NAME_STR_NO_QUOTING_FLAG,
                        NULL, nm, &nl, NULL)) {
        printf("bad name\n");
        return 1;
    }
    CERT_NAME_BLOB subject = {nl, nm};
    GUID g;
    if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(&g, cont, 64))
        return 1;
    HCRYPTPROV prov = 0;
    HCRYPTKEY key = 0;
    int rc = 1;
    BYTE *blob = NULL, *pkcs8 = NULL;
    DWORD blob_n = 0, pkcs8_n = 0;
    PCCERT_CONTEXT cert = NULL;
    char *b64 = NULL;
    if (!CryptAcquireContextW(&prov, cont, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_NEWKEYSET)) {
        printf("CryptAcquireContext failed (error %lu)\n", GetLastError());
        return 1;
    }
    if (!CryptGenKey(prov, AT_SIGNATURE, CRYPT_EXPORTABLE | (2048u << 16), &key)) {
        printf("CryptGenKey failed (error %lu)\n", GetLastError());
        goto out;
    }
    CRYPT_KEY_PROV_INFO kpi;
    ZeroMemory(&kpi, sizeof kpi);
    kpi.pwszContainerName = cont;
    kpi.pwszProvName = (LPWSTR)MS_ENH_RSA_AES_PROV_W;
    kpi.dwProvType = PROV_RSA_AES;
    kpi.dwKeySpec = AT_SIGNATURE;
    if (!(cert = self_signed(prov, AT_SIGNATURE, &subject, &kpi, 0)))
        goto out;
    /* the private key: CAPI blob -> PKCS#8 (DER written here) -> PEM */
    if (!CryptExportKey(key, 0, PRIVATEKEYBLOB, 0, NULL, &blob_n) || !(blob = malloc(blob_n)) ||
        !CryptExportKey(key, 0, PRIVATEKEYBLOB, 0, blob, &blob_n) ||
        !(pkcs8 = pkcs8_from_blob(blob, blob_n, &pkcs8_n))) {
        printf("cannot export the private key (error %lu)\n", GetLastError());
        goto out;
    }
    DWORD b64_n = 0;
    if (!CryptBinaryToStringA(pkcs8, pkcs8_n, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCR, NULL, &b64_n) ||
        !(b64 = malloc(b64_n + 64)) ||
        !CryptBinaryToStringA(pkcs8, pkcs8_n, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCR,
                              b64 + 28, &b64_n)) {
        printf("cannot encode the private key (error %lu)\n", GetLastError());
        goto out;
    }
    memcpy(b64, "-----BEGIN PRIVATE KEY-----\n", 28);
    b64_n = 28 + (DWORD)strlen(b64 + 28);
    memcpy(b64 + b64_n, "-----END PRIVATE KEY-----\n", 27);
    b64_n += 26;
    if (!write_new(priv_path, b64, b64_n, &sa_file) ||
        !write_new(der_path, cert->pbCertEncoded, cert->cbCertEncoded, NULL)) {
        printf("cannot write MOK.priv / MOK.der in %ls (error %lu)\n", dir, GetLastError());
        DeleteFileW(priv_path);
        goto out;
    }
    print_cert(cert->pbCertEncoded, cert->cbCertEncoded, "made: ");
    printf("wrote %ls and MOK.priv (readable by the current user only)\n", der_path);
    rc = 0;
out:
    if (blob)
        SecureZeroMemory(blob, blob_n);
    if (pkcs8)
        SecureZeroMemory(pkcs8, pkcs8_n);
    if (b64)
        SecureZeroMemory(b64, strlen(b64 + 28) + 28);
    free(blob);
    free(b64);
    free(pkcs8);
    if (cert)
        CertFreeCertificateContext(cert);
    if (key)
        CryptDestroyKey(key);
    CryptReleaseContext(prov, 0);
    /* the key lived in a temporary container: gone with it */
    CryptAcquireContextW(&prov, cont, MS_ENH_RSA_AES_PROV_W, PROV_RSA_AES, CRYPT_DELETEKEYSET);
    LocalFree(sa_dir.lpSecurityDescriptor);
    LocalFree(sa_file.lpSecurityDescriptor);
    return rc;
}

/* ---- the TPM key (docs/GPUP_PLAN.md 6.10) ---- */

static void print_status(const char *what, SECURITY_STATUS st)
{
    printf("%s: 0x%08lx%s\n", what, (unsigned long)st,
           st == (SECURITY_STATUS)NTE_BAD_KEYSET         ? " (no such key)"
           : st == (SECURITY_STATUS)NTE_NOT_SUPPORTED    ? " (not supported)"
           : st == (SECURITY_STATUS)NTE_DEVICE_NOT_READY ? " (TPM not ready)"
           : st == (SECURITY_STATUS)NTE_PROV_DLL_NOT_FOUND || st == (SECURITY_STATUS)NTE_PROV_TYPE_NOT_DEF
               ? " (no TPM provider)"
               : "");
}

/* a throw-away key of ALG/BITS made and deleted, to see what the TPM takes */
static void try_key(NCRYPT_PROV_HANDLE prov, LPCWSTR alg, DWORD bits)
{
    NCRYPT_KEY_HANDLE k = 0;
    wchar_t kn[64];
    _snwprintf(kn, 63, L"VirtualSlop-probe-%lu", GetCurrentProcessId());
    kn[63] = 0;
    DWORD t0 = GetTickCount();
    SECURITY_STATUS st = NCryptCreatePersistedKey(prov, &k, alg, kn, 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (st == ERROR_SUCCESS && bits)
        st = NCryptSetProperty(k, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof bits, 0);
    if (st == ERROR_SUCCESS)
        st = NCryptFinalizeKey(k, NCRYPT_SILENT_FLAG);
    printf("  %ls", alg);
    if (bits)
        printf(" %lu", (unsigned long)bits);
    printf(": %s (%lu ms)", st == ERROR_SUCCESS ? "yes" : "no", (unsigned long)(GetTickCount() - t0));
    if (st != ERROR_SUCCESS)
        printf(", 0x%08lx", (unsigned long)st);
    if (st == ERROR_SUCCESS && !wcscmp(alg, BCRYPT_RSA_ALGORITHM)) {
        /* which digests the provider signs with PKCS#1 */
        static const LPCWSTR hs[] = {BCRYPT_SHA256_ALGORITHM, BCRYPT_SHA384_ALGORITHM,
                                     BCRYPT_SHA512_ALGORITHM};
        static const DWORD hl[] = {32, 48, 64};
        BYTE dg[64] = {1}, sig[1024];
        printf(", PKCS#1 signs:");
        for (int i = 0; i < 3; i++) {
            BCRYPT_PKCS1_PADDING_INFO pad = {hs[i]};
            DWORD n = 0;
            if (NCryptSignHash(k, &pad, dg, hl[i], sig, sizeof sig, &n, BCRYPT_PAD_PKCS1) ==
                ERROR_SUCCESS)
                printf(" %ls", hs[i]);
        }
    }
    printf("\n");
    if (k && NCryptDeleteKey(k, 0) != ERROR_SUCCESS)
        NCryptFreeObject(k);
}

static int cmd_tpm_info(void)
{
    NCRYPT_PROV_HANDLE prov = 0;
    SECURITY_STATUS st = NCryptOpenStorageProvider(&prov, tpmkey_provider(), 0);
    if (st != ERROR_SUCCESS) {
        print_status("cannot open the Platform Crypto Provider", st);
        return 1;
    }
    wchar_t pt[256] = L"";
    DWORD n = 0;
    if (NCryptGetProperty(prov, NCRYPT_PCP_PLATFORM_TYPE_PROPERTY, (PBYTE)pt, sizeof pt - 2, &n, 0) ==
        ERROR_SUCCESS)
        printf("platform: %.*ls\n", (int)(n / 2), pt);
    DWORD na = 0;
    NCryptAlgorithmName *al = NULL;
    if (NCryptEnumAlgorithms(prov, NCRYPT_SIGNATURE_OPERATION, &na, &al, 0) == ERROR_SUCCESS) {
        printf("signature algorithms:");
        for (DWORD i = 0; i < na; i++)
            printf(" %ls", al[i].pszName);
        printf("\n");
        NCryptFreeBuffer(al);
    }
    printf("keys the TPM makes (each made and deleted again):\n");
    try_key(prov, BCRYPT_RSA_ALGORITHM, 2048);
    try_key(prov, BCRYPT_RSA_ALGORITHM, 3072);
    try_key(prov, BCRYPT_ECDSA_P256_ALGORITHM, 0);
    try_key(prov, BCRYPT_ECDSA_P384_ALGORITHM, 0);
    NCryptFreeObject(prov);
    return 0;
}

/* tpm-keygen DIR NAME [--bits 2048|3072] [--consent]: the key in the TPM
 * (kept when it exists) and DIR\MOK-TPM.der, its certificate */
static int cmd_tpm_keygen(const wchar_t *dir, const wchar_t *name, DWORD bits, int consent)
{
    wchar_t kn[80], der_path[MAX_PATH], subj[160];
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS st;
    PCCERT_CONTEXT cert = NULL;
    uint8_t *old = NULL;
    uint32_t old_n = 0;
    int rc = 1;
    if (!tpmkey_name(name, kn, 80)) {
        printf("NAME: 1 to %d of A-Z a-z 0-9 . - _\n", TPMKEY_NAME_MAX);
        return 2;
    }
    _snwprintf(der_path, MAX_PATH - 1, L"%ls\\MOK-TPM.der", dir);
    der_path[MAX_PATH - 1] = 0;
    if (!CreateDirectoryW(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        printf("cannot create %ls (error %lu)\n", dir, GetLastError());
        return 1;
    }
    if (!tpmkey_open(name, &prov, &key, &st)) {
        if (st != (SECURITY_STATUS)NTE_BAD_KEYSET) {
            print_status("cannot open the key", st);
            return 1;
        }
        if ((st = NCryptOpenStorageProvider(&prov, tpmkey_provider(), 0)) != ERROR_SUCCESS) {
            print_status("cannot open the Platform Crypto Provider", st);
            return 1;
        }
        DWORD usage = NCRYPT_ALLOW_SIGNING_FLAG, export = 0;
        printf("making %ls (RSA %lu, per user, in the TPM; this can take a minute) ...\n", kn,
               (unsigned long)bits);
        st = NCryptCreatePersistedKey(prov, &key, BCRYPT_RSA_ALGORITHM, kn, 0, 0);
        if (st == ERROR_SUCCESS)
            st = NCryptSetProperty(key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&bits, sizeof bits, 0);
        if (st == ERROR_SUCCESS)
            st = NCryptSetProperty(key, NCRYPT_KEY_USAGE_PROPERTY, (PBYTE)&usage, sizeof usage, 0);
        if (st == ERROR_SUCCESS) /* the TPM provider cannot export it anyway; say it */
            st = NCryptSetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&export, sizeof export, 0);
        if (st == ERROR_SUCCESS && consent) {
            NCRYPT_UI_POLICY ui;
            ZeroMemory(&ui, sizeof ui);
            ui.dwVersion = 1;
            ui.dwFlags = NCRYPT_UI_PROTECT_KEY_FLAG;
            ui.pszDescription = L"VirtualSlop signs a driver for a virtual machine";
            st = NCryptSetProperty(key, NCRYPT_UI_POLICY_PROPERTY, (PBYTE)&ui, sizeof ui, 0);
        }
        if (st == ERROR_SUCCESS)
            st = NCryptFinalizeKey(key, 0);
        if (st != ERROR_SUCCESS) {
            print_status("making the key failed", st);
            if (key && NCryptDeleteKey(key, 0) == ERROR_SUCCESS)
                key = 0;
            goto out;
        }
        printf("made the key %ls\n", kn);
    } else {
        printf("the key %ls exists: kept\n", kn);
    }
    DWORD len = 0, n = 0, ex = 0;
    NCryptGetProperty(key, NCRYPT_LENGTH_PROPERTY, (PBYTE)&len, sizeof len, &n, 0);
    if (NCryptGetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, (PBYTE)&ex, sizeof ex, &n, 0) != ERROR_SUCCESS)
        ex = 0;
    printf("key: RSA %lu, export policy 0x%lx%s\n", (unsigned long)len, (unsigned long)ex,
           ex ? " (EXPORTABLE?)" : " (not exportable)");
    if ((old = read_all(der_path, &old_n, 64 << 10))) {
        if (tpmkey_matches_cert(key, old, old_n)) {
            print_cert(old, old_n, "kept: ");
            printf("%ls belongs to this key: kept\n", der_path);
            rc = 0;
        } else {
            printf("%ls is for another key: not touched (remove it, or use another DIR)\n", der_path);
        }
        goto out;
    }
    _snwprintf(subj, 159, L"CN=VirtualSlop TPM MOK %ls", name);
    subj[159] = 0;
    BYTE nm[512];
    DWORD nl = sizeof nm;
    if (!CertStrToNameW(X509_ASN_ENCODING, subj, CERT_X500_NAME_STR | CERT_NAME_STR_NO_QUOTING_FLAG,
                        NULL, nm, &nl, NULL)) {
        printf("bad name\n");
        goto out;
    }
    CERT_NAME_BLOB subject = {nl, nm};
    /* signed by the TPM key itself (NCryptSignHash inside crypt32) */
    if (!(cert = self_signed(key, 0, &subject, NULL, CERT_CREATE_SELFSIGN_NO_KEY_INFO)))
        goto out;
    if (!tpmkey_matches_cert(key, cert->pbCertEncoded, cert->cbCertEncoded) ||
        !write_new(der_path, cert->pbCertEncoded, cert->cbCertEncoded, NULL)) {
        printf("cannot write %ls (error %lu)\n", der_path, GetLastError());
        goto out;
    }
    print_cert(cert->pbCertEncoded, cert->cbCertEncoded, "made: ");
    printf("wrote %ls (public; the private key stays in the TPM)\n", der_path);
    rc = 0;
out:
    free(old);
    if (cert)
        CertFreeCertificateContext(cert);
    tpmkey_close(prov, key);
    return rc;
}

/* tpm-sign NAME CERT.der FILE OUT.p7s: FILE's detached module signature
 * (what the guest gets), checked again with crypt32 against CERT */
static int cmd_tpm_sign(const wchar_t *name, const wchar_t *cert_path, const wchar_t *file,
                        const wchar_t *out_path)
{
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS st;
    uint32_t cn = 0, fn = 0;
    uint8_t *cert = read_all(cert_path, &cn, 64 << 10), *data = read_all(file, &fn, 256u << 20);
    BYTE dg[32], sig[MODSIGN_MAX_SIG], p7[MODSIGN_MAX_OUT];
    DWORD dn = sizeof dg, sn = 0;
    size_t pn = 0;
    int rc = 1;
    HCRYPTMSG msg = NULL;
    PCCERT_CONTEXT cc = NULL;
    if (!cert || !data) {
        printf("cannot read %ls\n", !cert ? cert_path : file);
        goto out;
    }
    if (!tpmkey_open(name, &prov, &key, &st)) {
        print_status("cannot open the key", st);
        goto out;
    }
    if (!tpmkey_matches_cert(key, cert, cn)) {
        printf("%ls is not this key's certificate\n", cert_path);
        goto out;
    }
    if (!CryptHashCertificate(0, CALG_SHA_256, 0, data, fn, dg, &dn) || dn != 32) {
        printf("SHA-256 failed (error %lu)\n", GetLastError());
        goto out;
    }
    DWORD t0 = GetTickCount();
    if ((st = tpmkey_sign_sha256(key, dg, sig, sizeof sig, &sn)) != ERROR_SUCCESS) {
        print_status("NCryptSignHash failed", st);
        goto out;
    }
    printf("signed by the key in %lu ms (%lu-byte signature)\n", (unsigned long)(GetTickCount() - t0),
           (unsigned long)sn);
    if (!(pn = modsign_pkcs7(cert, cn, sig, sn, p7, sizeof p7))) {
        printf("cannot lay out the PKCS#7\n");
        goto out;
    }
    /* independent check: crypt32 decodes the detached message and verifies
     * the signer against the certificate's public key */
    cc = CertCreateCertificateContext(X509_ASN_ENCODING, cert, cn);
    msg = CryptMsgOpenToDecode(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, CMSG_DETACHED_FLAG, 0, 0,
                               NULL, NULL);
    CMSG_CTRL_VERIFY_SIGNATURE_EX_PARA vp;
    ZeroMemory(&vp, sizeof vp);
    vp.cbSize = sizeof vp;
    vp.dwSignerType = CMSG_VERIFY_SIGNER_PUBKEY;
    vp.pvSigner = cc ? &cc->pCertInfo->SubjectPublicKeyInfo : NULL;
    if (!cc || !msg || !CryptMsgUpdate(msg, p7, (DWORD)pn, TRUE) ||
        !CryptMsgUpdate(msg, data, fn, TRUE) ||
        !CryptMsgControl(msg, 0, CMSG_CTRL_VERIFY_SIGNATURE_EX, &vp)) {
        printf("crypt32 does NOT verify the PKCS#7 (error 0x%08lx)\n", GetLastError());
        goto out;
    }
    printf("crypt32 verifies the PKCS#7 (%lu bytes) against the certificate\n", (unsigned long)pn);
    HANDLE h = CreateFileW(out_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD put = 0;
    if (h == INVALID_HANDLE_VALUE || !WriteFile(h, p7, (DWORD)pn, &put, NULL) || put != pn) {
        printf("cannot write %ls\n", out_path);
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
        goto out;
    }
    CloseHandle(h);
    printf("wrote %ls\n", out_path);
    rc = 0;
out:
    if (msg)
        CryptMsgClose(msg);
    if (cc)
        CertFreeCertificateContext(cc);
    tpmkey_close(prov, key);
    free(cert);
    free(data);
    return rc;
}

static int cmd_tpm_delete(const wchar_t *name)
{
    NCRYPT_PROV_HANDLE prov = 0;
    NCRYPT_KEY_HANDLE key = 0;
    SECURITY_STATUS st;
    if (!tpmkey_open(name, &prov, &key, &st)) {
        print_status("cannot open the key", st);
        return 1;
    }
    st = NCryptDeleteKey(key, 0);
    if (st != ERROR_SUCCESS) {
        print_status("NCryptDeleteKey failed", st);
        tpmkey_close(prov, key);
        return 1;
    }
    tpmkey_close(prov, 0);
    printf("deleted the key (modules it signed still load while MokList trusts its certificate)\n");
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 3 && !wcscmp(argv[1], L"dump"))
        return cmd_dump(argv[2]);
    if (argc == 4 && !wcscmp(argv[1], L"add"))
        return cmd_add(argv[2], argv[3]);
    if (argc == 4 && !wcscmp(argv[1], L"keygen"))
        return cmd_keygen(argv[2], argv[3]);
    if (argc == 2 && !wcscmp(argv[1], L"tpm-info"))
        return cmd_tpm_info();
    if (argc >= 4 && !wcscmp(argv[1], L"tpm-keygen")) {
        DWORD bits = 2048;
        int consent = 0;
        for (int i = 4; i < argc; i++) {
            if (!wcscmp(argv[i], L"--bits") && i + 1 < argc &&
                (!wcscmp(argv[i + 1], L"2048") || !wcscmp(argv[i + 1], L"3072")))
                bits = (DWORD)_wtoi(argv[++i]);
            else if (!wcscmp(argv[i], L"--consent"))
                consent = 1;
            else {
                printf("tpm-keygen: unknown option %ls\n", argv[i]);
                return 2;
            }
        }
        return cmd_tpm_keygen(argv[2], argv[3], bits, consent);
    }
    if (argc == 6 && !wcscmp(argv[1], L"tpm-sign"))
        return cmd_tpm_sign(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 3 && !wcscmp(argv[1], L"tpm-delete"))
        return cmd_tpm_delete(argv[2]);
    if (argc >= 3 && !wcscmp(argv[1], L"protect")) {
        int check = argc >= 4 && !wcscmp(argv[argc - 1], L"--check"), worst = 0;
        for (int i = 2; i < argc - check; i++) {
            printf("%ls:\n", argv[i]);
            int r = prot_acl(argv[i], !check, 1);
            printf("  %s\n", r == 0 ? "owner-only (you, SYSTEM, the VM)" : r == 1 ? "REPAIRED: now owner-only"
                              : r == 2 ? "OPEN to others (not changed: --check)" : "error");
            if (r < 0 || r == 2)
                worst = 1;
        }
        return worst;
    }
    if (argc >= 4 && !wcscmp(argv[1], L"seal")) {
        int dpapi = 0, rm = 0;
        for (int i = 4; i < argc; i++) {
            if (!wcscmp(argv[i], L"--dpapi"))
                dpapi = 1;
            else if (!wcscmp(argv[i], L"--remove-plain"))
                rm = 1;
            else {
                printf("seal: unknown option %ls\n", argv[i]);
                return 2;
            }
        }
        return prot_seal(argv[2], argv[3], dpapi, rm);
    }
    if ((argc == 3 || argc == 4) && !wcscmp(argv[1], L"unseal"))
        return prot_unseal(argv[2], argc == 4 ? argv[3] : NULL);
    printf("usage: vmgs-mok dump FILE.vmgs\n"
           "       vmgs-mok add FILE.vmgs CERT.der     (the VM shut down)\n"
           "       vmgs-mok keygen DIR NAME            (DIR\\MOK.der, DIR\\MOK.priv; tests only)\n"
           "       vmgs-mok tpm-info                   (what the host TPM offers)\n"
           "       vmgs-mok tpm-keygen DIR NAME [--bits 2048|3072] [--consent]\n"
           "                                           (key VirtualSlop-MOK-NAME in the TPM,\n"
           "                                           DIR\\MOK-TPM.der its certificate)\n"
           "       vmgs-mok tpm-sign NAME CERT.der FILE OUT.p7s\n"
           "                                           (FILE's module signature, checked)\n"
           "       vmgs-mok tpm-delete NAME\n"
           "       vmgs-mok protect FILE... [--check]  (owner-only ACL: you, SYSTEM, the VM)\n"
           "       vmgs-mok seal FILE NAME [--dpapi] [--remove-plain]\n"
           "                                           (FILE.vsenc, the key wrapped by the TPM\n"
           "                                           key VirtualSlop-VMGS-NAME; VM off)\n"
           "       vmgs-mok unseal FILE.vsenc [OUT]    (never over a different file)\n");
    return 2;
}
