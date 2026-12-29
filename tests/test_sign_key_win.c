/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_sign_key_win.c - the "file" module signing key provider
 * (src/host/sign_key_file_win.c) under Wine: core/sign_key.c's table, a key
 * made in a folder, the files written private, the same certificate after
 * reopening, a SHA-256 digest signed, the private key exported, the
 * refusals (no key without create, one of the two files missing). Writes
 * cert.der, sig.bin, digest.bin and key.pem into argv[1] for
 * tests/test_vmgs.sh, which checks them with OpenSSL.
 *
 * Host contract stand-ins: host_save_file() and host_file_private() (the
 * real ones live in src/vslop.c and src/host/host_win.c, tested by their
 * own tests).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "core/sign_key.h"
#include "core/base.h"

static int fails, checks, saves, privates;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#include <io.h>
#include <fcntl.h>
/* a file for writing through CreateFile (no CRT creation mode; this user's
 * default access), as a stdio stream; append: at its end, kept */
static FILE *t_open(const char *path, int append)
{
    HANDLE h = CreateFileA(path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL, append ? OPEN_ALWAYS : CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, append ? _O_APPEND : 0);
    if (fd < 0) { CloseHandle(h); return NULL; }
    FILE *f = _fdopen(fd, append ? "ab" : "wb");
    if (!f) _close(fd);
    return f;
}

int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    FILE *f = t_open(path, 0);
    if (!f) return 0;
    for (int i = 0; i < nv; i++) if (fwrite(v[i].p, 1, v[i].n, f) != v[i].n) { fclose(f); return 0; }
    saves++;
    return fclose(f) == 0;
}
int host_file_private(const char *path) { (void)path; privates++; return 1; }

static void put(const char *dir, const char *name, const void *p, size_t n)
{
    char path[600];
    snprintf(path, sizeof path, "%s\\%s", dir, name);
    FILE *f = t_open(path, 0);
    if (f) { fwrite(p, 1, n, f); fclose(f); }
}

static int dummy_open(const char *d, const char *n, int c, SignKey **o, char *e, size_t en)
{ (void)d; (void)n; (void)c; (void)o; snprintf(e, en, "dummy"); return 0; }

int main(int argc, char **argv)
{
    char err[400], dir[512], path[600];
    const char *out = argc > 1 ? argv[1] : ".";
    snprintf(dir, sizeof dir, "%s\\vm", out);
    CreateDirectoryA(dir, NULL);
    snprintf(path, sizeof path, "%s\\vslop-mok.der", dir); DeleteFileA(path);
    snprintf(path, sizeof path, "%s\\vslop-mok.key", dir); DeleteFileA(path);

    static const SignKeyProvider dummy = { "file", dummy_open }, other = { "tpm", dummy_open };
    CHECK(sign_key_register(&sign_key_file_provider));
    CHECK(!sign_key_register(&dummy));               /* the name is taken */
    CHECK(sign_key_register(&other));
    CHECK(sign_key_provider("file") == &sign_key_file_provider && !sign_key_provider("none"));
    SignKey *k = NULL;
    CHECK(!sign_key_open("none", dir, "x", 1, &k, err, sizeof err) && strstr(err, "no module signing key provider"));
    CHECK(!sign_key_open("file", dir, "x", 0, &k, err, sizeof err) && strstr(err, "no module signing key yet"));

    CHECK(sign_key_open("file", dir, "ubuntu, \"test\"", 1, &k, err, sizeof err));
    if (!k) { printf("FAIL: no key: %s\n", err); return 1; }
    CHECK(saves == 2 && privates == 2);
    const uint8_t *der;
    size_t dern;
    CHECK(k->ops->cert(k, &der, &dern, err, sizeof err) && dern > 500 && der[0] == 0x30);
    put(out, "cert.der", der, dern);
    uint8_t *der1 = malloc(dern);
    memcpy(der1, der, dern);
    size_t der1n = dern;
    char line[300];
    k->ops->describe(k, line, sizeof line);
    CHECK(strstr(line, "certificate SHA-1 ") != NULL);
    uint8_t digest[32], sig[SIGN_KEY_SIG_MAX];
    for (int i = 0; i < 32; i++) digest[i] = (uint8_t)(i * 9 + 1);
    size_t sn = 0;
    CHECK(k->ops->sign_sha256(k, digest, sig, sizeof sig, &sn, err, sizeof err) && sn == 256);
    if (sn != 256) printf("  sign: %s\n", err);
    put(out, "digest.bin", digest, 32);
    put(out, "sig.bin", sig, sn);
    char *pem = NULL;
    size_t pn = 0;
    CHECK(k->ops->export_private(k, &pem, &pn, err, sizeof err) && pn > 1000 && !strncmp(pem, "-----BEGIN PRIVATE KEY-----\n", 28));
    if (pem) { put(out, "key.pem", pem, pn); SecureZeroMemory(pem, pn); free(pem); }
    CHECK(!k->ops->sign_sha256(k, digest, sig, 10, &sn, err, sizeof err));   /* no room */
    sign_key_close(k);

    /* again: the same key, nothing written */
    CHECK(sign_key_open("file", dir, "ignored", 0, &k, err, sizeof err));
    if (k) {
        CHECK(k->ops->cert(k, &der, &dern, err, sizeof err) && dern == der1n && !memcmp(der, der1, dern));
        CHECK(k->ops->sign_sha256(k, digest, sig, sizeof sig, &sn, err, sizeof err) && sn == 256);
        sign_key_close(k);
    }
    CHECK(saves == 2);
    /* the key file gone: refused, nothing made */
    snprintf(path, sizeof path, "%s\\vslop-mok.key", dir);
    DeleteFileA(path);
    CHECK(!sign_key_open("file", dir, "x", 1, &k, err, sizeof err) && strstr(err, "only one of"));
    free(der1);
    if (fails) { printf("FAIL: sign key: %d of %d checks failed\n", fails, checks); return 1; }
    printf("PASS: sign key (file provider, under Wine): %d checks\n", checks);
    return 0;
}
