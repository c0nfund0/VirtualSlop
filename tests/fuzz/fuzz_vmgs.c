// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vmgs.c - libFuzzer harness for the guest state file reader and
 * writer (src/disk/vmgs.c, src/core/uefi_vars.c): a .vmgs is a file the
 * user opens, and a guest that ran on it wrote its variables.
 *
 * Input: the file's data (padded with zeros to 16 KB, then a fixed-VHD
 * footer is appended, so the fuzzer works on the headers and contents).
 * Each input is opened and its variables walked; then MokList gets a
 * certificate and is written back in memory; a write that succeeded must
 * read back with the certificate in MokList and nothing pending.
 * Seeds: tests/fuzz/make_vmgs_seeds.py.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/vmgs.h"
#include "core/uefi_vars.h"

typedef struct { uint8_t *p; size_t n; } FzMem;
static int fz_rd(void *c, uint64_t off, void *b, uint32_t n)
{
    FzMem *m = c;
    if (off > m->n || n > m->n - off) return 0;
    memcpy(b, m->p + off, n);
    return 1;
}
static int fz_wr(void *c, uint64_t off, const void *b, uint32_t n)
{
    FzMem *m = c;
    if (off > m->n || n > m->n - off) return 0;
    memcpy(m->p + off, b, n);
    return 1;
}
static int fz_fl(void *c) { (void)c; return 1; }

static const uint8_t fz_cert[] = { 0x30, 0x06, 0x02, 0x01, 0x05, 0x02, 0x01, 0x07 };

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n > (2u << 20)) return 0;
    size_t body = n < 16384 ? 16384 : (n + 511) & ~(size_t)511;
    FzMem m = { calloc(1, body + 512), body + 512 };
    if (!m.p) return 0;
    memcpy(m.p, d, n);
    memcpy(m.p + body, "conectix", 8);
    VmgsIo io = { &m, fz_rd, fz_wr, fz_fl, m.n };
    char err[400];
    (void)vmgs_encrypted(&io, err, sizeof err);
    UefiVars uv;
    if (uefi_vars_open_vmgs(&uv, &io, err, sizeof err)) {
        char name[64];
        uint32_t attr, len;
        UefiGuid g;
        for (size_t i = 0; uefi_vars_at(&uv, i, &g, name, sizeof name, &attr, &len); i++) {}
        int r = uefi_mok_add(&uv, fz_cert, sizeof fz_cert, err, sizeof err), ch = 0;
        if (r == 0 && !err[0]) abort();
        if (r == 1 && uefi_vars_commit(&uv, &ch, err, sizeof err)) {
            uefi_vars_close(&uv);
            if (!uefi_vars_open_vmgs(&uv, &io, err, sizeof err)) abort();   /* what was written reads back */
            const uint8_t *ml;
            if (!uefi_vars_get(&uv, &UEFI_GUID_SHIM_LOCK, "MokList", &attr, &ml, &len) ||
                uefi_siglist_has_x509(ml, len, fz_cert, sizeof fz_cert) != 1 ||
                uefi_vars_get(&uv, &UEFI_GUID_SHIM_LOCK, "MokNew", NULL, NULL, NULL)) abort();
        }
        uefi_vars_close(&uv);
    }
    free(m.p);
    return 0;
}
