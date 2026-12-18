// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * standalone_main.c - run fuzz target inputs without libFuzzer.
 *
 * Linked in place of libFuzzer's main() (no -fsanitize=fuzzer), so any C
 * compiler with ASan/UBSan - plain gcc included - can build a fuzz target
 * and feed it saved inputs: the reproducers in tests/fuzz/repro/ and the
 * seed corpora (tests/test_fuzz_repro.sh, part of `make test`).
 *
 *   fuzz_TARGET FILE...     each FILE once, in order; exit 0 when all ran
 *
 * A sanitizer report or abort() (the harness's die()) ends the process, as
 * it would under libFuzzer. LLVMFuzzerInitialize is called when the target
 * has one (only fuzz_vslop.c does).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerInitialize(int *argc, char ***argv) __attribute__((weak));

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    size_t cap = 4096, n = 0;
    uint8_t *buf = malloc(cap);
    for (;;) {
        if (!buf) { fclose(f); fprintf(stderr, "%s: out of memory\n", path); return NULL; }
        n += fread(buf + n, 1, cap - n, f);
        if (n < cap) break;
        uint8_t *nb = cap > SIZE_MAX / 2 ? NULL : realloc(buf, cap * 2);
        if (!nb) free(buf);
        buf = nb; cap *= 2;
    }
    int err = ferror(f);
    fclose(f);
    if (err) { fprintf(stderr, "%s: read error\n", path); free(buf); return NULL; }
    *len = n;
    return buf;
}

int main(int argc, char **argv)
{
    if (LLVMFuzzerInitialize) LLVMFuzzerInitialize(&argc, &argv);
    if (argc < 2) { fprintf(stderr, "usage: %s FILE...\n", argv[0]); return 2; }
    for (int i = 1; i < argc; i++) {
        size_t n = 0;
        uint8_t *d = read_file(argv[i], &n);
        if (!d) return 2;
        /* libFuzzer hands the target a buffer of exactly the input's size,
         * so ASan sees a read past its end: copy into one */
        uint8_t *exact = malloc(n ? n : 1);
        if (!exact) { free(d); return 2; }
        for (size_t k = 0; k < n; k++) exact[k] = d[k];
        free(d);
        fprintf(stderr, "running %s (%zu bytes)\n", argv[i], n);
        LLVMFuzzerTestOneInput(exact, n);
        free(exact);
    }
    fprintf(stderr, "%d input(s) ran clean\n", argc - 1);
    return 0;
}
