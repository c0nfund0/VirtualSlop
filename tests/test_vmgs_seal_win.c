/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmgs_seal_win.c - src/host/vmgs_seal_win.c under Wine (or on
 * Windows): a guest state file sealed and unsealed equal; the sealed file
 * as untrusted input (a flipped byte anywhere, cut short, grown, another
 * magic, a header out of range) refused without writing the plain file; a
 * bad key name refused. Under Wine there is no TPM key provider, so the key
 * is wrapped by DPAPI (the fallback a host without a TPM takes); with
 * --tpm on Windows, by the TPM (the test key is deleted at the end).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <ncrypt.h>
#include "host/vmgs_seal_win.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static unsigned char *get(const wchar_t *p, DWORD *n)
{
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    unsigned char *b = NULL;
    *n = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    DWORD sz = GetFileSize(h, NULL), r = 0;
    if (sz != INVALID_FILE_SIZE && (b = malloc(sz + 1)) && ReadFile(h, b, sz, &r, NULL)) *n = r;
    CloseHandle(h);
    return b;
}
static void put(const wchar_t *p, const void *b, DWORD n)
{
    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD w;
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, b, n, &w, NULL); CloseHandle(h); }
}

int main(int argc, char **argv)
{
    wchar_t dir[600], plain[700], sealed[700], back[700];
    char err[400];
    int real = argc > 2 && !strcmp(argv[2], "--tpm");
    MultiByteToWideChar(CP_UTF8, 0, argc > 1 ? argv[1] : ".", -1, dir, 600);
    _snwprintf(plain, 699, L"%ls\\g.vmgs", dir);
    _snwprintf(sealed, 699, L"%ls\\g.vmgs.vsenc", dir);
    _snwprintf(back, 699, L"%ls\\back.vmgs", dir);
    DeleteFileW(sealed);
    DeleteFileW(back);
    static unsigned char data[300000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (unsigned char)(i * 131 + (i >> 9));
    put(plain, data, sizeof data);
    const wchar_t *name = L"test0123456789ab";

    CHECK(!vmgs_seal(plain, sealed, L"bad/name", err, sizeof err));
    CHECK(vmgs_seal(plain, sealed, name, err, sizeof err));
    printf("  wrapped by %s\n", err);
    CHECK(!real || strstr(err, "TPM"));
    DWORD sn = 0, bn = 0;
    unsigned char *s = get(sealed, &sn), *b;
    CHECK(s && sn > sizeof data + 92 && !memcmp(s, "VSLSEAL1", 8));
    CHECK(vmgs_unseal(sealed, back, err, sizeof err));
    b = get(back, &bn);
    CHECK(b && bn == sizeof data && !memcmp(b, data, bn));
    free(b);
    /* hostile sealed files: refused, back.vmgs not written */
    unsigned char *t = malloc(sn + 16);
    const DWORD at[] = { 0, 9, 13, 17, 21, 25, 40, 70, 80, 95, sn / 2, sn - 1 };
    for (size_t i = 0; s && i < sizeof at / sizeof at[0]; i++) {
        memcpy(t, s, sn);
        t[at[i]] ^= 0x41;
        put(sealed, t, sn);
        DeleteFileW(back);
        CHECK(!vmgs_unseal(sealed, back, err, sizeof err) && GetFileAttributesW(back) == INVALID_FILE_ATTRIBUTES);
    }
    if (s) {
        put(sealed, s, sn - 1);
        CHECK(!vmgs_unseal(sealed, back, err, sizeof err));
        memcpy(t, s, sn);
        memset(t + sn, 0, 16);
        put(sealed, t, sn + 16);
        CHECK(!vmgs_unseal(sealed, back, err, sizeof err) && strstr(err, "out of range"));
        put(sealed, s, 50);
        CHECK(!vmgs_unseal(sealed, back, err, sizeof err) && strstr(err, "not a sealed"));
        put(sealed, s, sn);
        CHECK(vmgs_unseal(sealed, back, err, sizeof err));   /* the original still opens */
    }
    DeleteFileW(L"nonexistent-dir\\x.vmgs");
    CHECK(!vmgs_seal(L"nonexistent-dir\\x.vmgs", sealed, name, err, sizeof err));
    free(t);
    free(s);
    if (real) {   /* the test key goes again */
        NCRYPT_PROV_HANDLE p = 0;
        NCRYPT_KEY_HANDLE k = 0;
        if (NCryptOpenStorageProvider(&p, L"Microsoft Platform Crypto Provider", 0) == ERROR_SUCCESS) {
            if (NCryptOpenKey(p, &k, L"VirtualSlop-VMGS-test0123456789ab", 0, 0) == ERROR_SUCCESS) NCryptDeleteKey(k, 0);
            NCryptFreeObject(p);
        }
    }
    if (fails) { printf("FAIL: vmgs seal: %d of %d checks failed\n", fails, checks); return 1; }
    printf("PASS: guest state sealing (%s): %d checks\n", real ? "the TPM" : "DPAPI, no TPM key provider here", checks);
    return 0;
}
