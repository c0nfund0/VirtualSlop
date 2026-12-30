/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_sign_key_tpm_win.c - the "tpm" module signing key provider
 * (src/host/sign_key_tpm_win.c) under Wine, with VSLOP_TPM_PROVIDER=software
 * (Wine has no TPM; the code paths are the same NCrypt calls): a key made
 * with its name and certificate in the VM's folder, the same key and
 * certificate after reopening, a SHA-256 digest signed (big-endian, as
 * the module signature wants it), no export, the refusals (no key without
 * create, a name file that names no VirtualSlop key, one of the two files
 * missing, a certificate of another key). Writes cert.der, sig.bin and
 * digest.bin into argv[1] for tests/test_vmgs.sh (OpenSSL checks them).
 * Wine's NCrypt has no key storage provider: there it says SKIP. On
 * Windows, `test_sign_key_tpm.exe DIR --tpm` uses the real TPM; the keys
 * it made are deleted at the end either way.
 *
 * Host contract stand-ins: host_save_file() (through host_save_pieces_ex),
 * host_file_private(), host_random(), vlog().
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <bcrypt.h>
#include <ncrypt.h>
#include "core/sign_key.h"
#include "core/base.h"

static int fails, checks, saves, privates;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = 1;
    for (int i = 0; i < nv && ok; i++) {
        DWORD w = 0;
        ok = WriteFile(h, v[i].p, (DWORD)v[i].n, &w, NULL) && w == v[i].n;
    }
    CloseHandle(h);
    saves += ok;
    return ok;
}
int host_file_private(const char *path) { (void)path; privates++; return 1; }
int host_random(void *p, size_t n) { return BCryptGenRandom(NULL, p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0; }
void vlog(int level, const char *fmt, ...)
{
    va_list a;
    (void)level;
    va_start(a, fmt);
    vfprintf(stdout, fmt, a);
    va_end(a);
    fputc('\n', stdout);
}

static void put(const char *dir, const char *name, const void *p, size_t n)
{
    char path[600];
    snprintf(path, sizeof path, "%s\\%s", dir, name);
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w;
    if (h != INVALID_HANDLE_VALUE) { WriteFile(h, p, (DWORD)n, &w, NULL); CloseHandle(h); }
}
static size_t get(const char *path, char *b, size_t cap)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD r = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ReadFile(h, b, (DWORD)cap, &r, NULL);
    CloseHandle(h);
    return r;
}

int main(int argc, char **argv)
{
    char err[400], dir[512], dir2[512], path[600], idp[600], name[80];
    const char *out = argc > 1 ? argv[1] : ".";
    int real = argc > 2 && !strcmp(argv[2], "--tpm");
    if (!real) _putenv("VSLOP_TPM_PROVIDER=software");
    if (!sign_key_tpm_available()) {
        printf("SKIP: sign key (tpm provider): no %s key storage provider here (Wine has none)\n", real ? "TPM" : "software");
        return 0;
    }
    snprintf(dir, sizeof dir, "%s\\vmt", out);
    snprintf(dir2, sizeof dir2, "%s\\vmt2", out);
    CreateDirectoryA(dir, NULL);
    CreateDirectoryA(dir2, NULL);
    snprintf(idp, sizeof idp, "%s\\vslop-mok-tpm.id", dir);
    DeleteFileA(idp);
    snprintf(path, sizeof path, "%s\\vslop-mok-tpm.der", dir); DeleteFileA(path);
    CHECK(sign_key_tpm_available());
    CHECK(sign_key_register(&sign_key_tpm_provider));
    SignKey *k = NULL;
    CHECK(!sign_key_open("tpm", dir, "x", 0, &k, err, sizeof err) && strstr(err, "no TPM module signing key yet"));
    int made = sign_key_open("tpm", dir, "ubuntu, \"test\"", 1, &k, err, sizeof err);
    if (!made && !real && GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version") && strstr(err, "making the certificate")) {
        printf("SKIP: sign key (tpm provider): this Wine's crypt32 cannot self-sign with an NCrypt key (%s)\n", err);
        return 0;
    }
    CHECK(made);
    if (!k) { printf("FAIL: no TPM key: %s\n", err); return 1; }
    CHECK(saves == 2 && privates == 2);
    CHECK(k->ops->export_private == NULL);
    size_t idn = get(idp, name, sizeof name - 1);
    name[idn] = 0;
    CHECK(idn == 33 && !strncmp(name, "VirtualSlop-MOK-", 16) && name[32] == '\n');
    const uint8_t *der;
    size_t dern;
    CHECK(k->ops->cert(k, &der, &dern, err, sizeof err) && dern > 500 && der[0] == 0x30);
    put(out, "tcert.der", der, dern);
    uint8_t *der1 = malloc(dern);
    memcpy(der1, der, dern);
    size_t der1n = dern;
    char line[300];
    k->ops->describe(k, line, sizeof line);
    CHECK((strstr(line, "NOT in the TPM") == NULL) == real && strstr(line, "certificate SHA-1 "));
    uint8_t digest[32], sig[SIGN_KEY_SIG_MAX];
    for (int i = 0; i < 32; i++) digest[i] = (uint8_t)(i * 7 + 3);
    size_t sn = 0;
    CHECK(k->ops->sign_sha256(k, digest, sig, sizeof sig, &sn, err, sizeof err) && sn == 256);
    if (sn != 256) printf("  sign: %s\n", err);
    put(out, "tdigest.bin", digest, 32);
    put(out, "tsig.bin", sig, sn);
    CHECK(!k->ops->sign_sha256(k, digest, sig, 10, &sn, err, sizeof err));   /* no room */
    sign_key_close(k);

    CHECK(sign_key_open("tpm", dir, "ignored", 0, &k, err, sizeof err));   /* again: the same key, nothing written */
    if (k) {
        CHECK(k->ops->cert(k, &der, &dern, err, sizeof err) && dern == der1n && !memcmp(der, der1, dern));
        CHECK(k->ops->sign_sha256(k, digest, sig, sizeof sig, &sn, err, sizeof err) && sn == 256);
        sign_key_close(k);
    }
    CHECK(saves == 2);
    /* another VM's certificate in this folder: refused */
    CHECK(sign_key_open("tpm", dir2, "other", 1, &k, err, sizeof err));
    if (k) {
        const uint8_t *d2;
        size_t d2n;
        k->ops->cert(k, &d2, &d2n, err, sizeof err);
        put(dir, "vslop-mok-tpm.der", d2, d2n);
        sign_key_close(k);
        CHECK(!sign_key_open("tpm", dir, "x", 1, &k, err, sizeof err) && strstr(err, "is not the certificate"));
        put(dir, "vslop-mok-tpm.der", der1, der1n);
    }
    put(dir, "vslop-mok-tpm.id", "VirtualSlop-MOK-../../x\n", 24);
    CHECK(!sign_key_open("tpm", dir, "x", 1, &k, err, sizeof err) && strstr(err, "does not name"));
    put(dir, "vslop-mok-tpm.id", "VirtualSlop-MOK-0000000000000000\n", 33);
    CHECK(!sign_key_open("tpm", dir, "x", 1, &k, err, sizeof err) && strstr(err, "is not in this computer's TPM"));
    DeleteFileA(idp);
    CHECK(!sign_key_open("tpm", dir, "x", 1, &k, err, sizeof err) && strstr(err, "only one of"));
    free(der1);
    /* the keys made go again (both VMs' names are in their id files; dir's was rewritten above, so by its first name) */
    char id2[80], p2[600];
    snprintf(p2, sizeof p2, "%s\\vslop-mok-tpm.id", dir2);
    size_t n2 = get(p2, id2, sizeof id2 - 1);
    id2[n2] = 0;
    const char *names[2] = { name, id2 };
    NCRYPT_PROV_HANDLE pv = 0;
    int deleted = 0;
    if (NCryptOpenStorageProvider(&pv, real ? MS_PLATFORM_CRYPTO_PROVIDER : MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS) {
        for (int i = 0; i < 2; i++) {
            wchar_t w[48];
            NCRYPT_KEY_HANDLE kh = 0;
            int j = 0;
            for (; j < 32 && names[i][j] && names[i][j] != '\n'; j++) w[j] = (wchar_t)names[i][j];
            w[j] = 0;
            if (j && NCryptOpenKey(pv, &kh, w, 0, 0) == ERROR_SUCCESS && NCryptDeleteKey(kh, 0) == ERROR_SUCCESS) deleted++;
        }
        NCryptFreeObject(pv);
    }
    CHECK(deleted == 2);
    if (fails) { printf("FAIL: TPM sign key: %d of %d checks failed\n", fails, checks); return 1; }
    printf("PASS: sign key (tpm provider, %s): %d checks\n", real ? "the TPM" : "the software key storage", checks);
    return 0;
}
