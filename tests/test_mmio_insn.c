// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_mmio_insn.c - the device-access instruction decoder
 * (src/core/mmio_insn.c), driven by tests/test_mmio_insn.sh:
 *
 *   test_mmio_insn check < CASES   each line "MODE HEX... = EXPECT" (the
 *       bytes made by the GNU assembler from tests/mmio_insn_cases.txt, or
 *       given there as hex): EXPECT is "refuse" or
 *       "KIND SIZE REG OPSIZE [IMM]" with REG as a name (eax, ah, r9b...)
 *       or "-" and IMM in hex; every prefix of the bytes shorter than the
 *       instruction must be refused, and extra bytes after it ignored.
 *   test_mmio_insn random MODE N SEED   N random byte strings the decoder
 *       accepts, one per line "HEX = KIND SIZE REG OPSIZE IMM" - compared
 *       with objdump's reading by the script (a known answer from another
 *       decoder).
 *   test_mmio_insn semantics       the load/store value helpers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "core/mmio_insn.h"

static int fails;
#define FAIL(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); fails++; } while (0)

static const char *const kinds[] = { "?", "store", "storeimm", "load", "loadzx", "loadsx" };
static const char *const r64[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                     "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
static const char *const r32[16] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
                                     "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d" };
static const char *const r16[16] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
                                     "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w" };
static const char *const r8l[16] = { "al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil",
                                     "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b" };
static const char *const r8h[4] = { "ah", "ch", "dh", "bh" };

/* The register operand's name, at the width the instruction uses it. */
static const char *reg_name(const MmioInsn *m)
{
    if (m->kind == MI_STORE_IMM) return "-";
    if (m->high8) return m->reg < 4 ? r8h[m->reg] : "?";
    unsigned w = m->kind == MI_STORE_REG ? m->size : m->opsize;
    if (m->reg > 15) return "?";
    return w == 8 ? r64[m->reg] : w == 4 ? r32[m->reg] : w == 2 ? r16[m->reg] : w == 1 ? r8l[m->reg] : "?";
}

static void describe(const MmioInsn *m, char *out, size_t cap)
{
    snprintf(out, cap, "%s %u %s %u %llx", kinds[m->kind < 6 ? m->kind : 0], m->size, reg_name(m), m->opsize,
             (unsigned long long)m->imm);
}

/* Invariants that hold for every accepted decode. */
static void sane(const MmioInsn *m, unsigned n, const char *what)
{
    if (m->len < 2 || m->len > 15 || m->len > n) FAIL("%s: length %u of %u bytes", what, m->len, n);
    if (m->size != 1 && m->size != 2 && m->size != 4 && m->size != 8) FAIL("%s: size %u", what, m->size);
    if (m->kind < MI_STORE_REG || m->kind > MI_LOAD_SX) FAIL("%s: kind %u", what, m->kind);
    if (m->write != (m->kind == MI_STORE_REG || m->kind == MI_STORE_IMM)) FAIL("%s: write flag", what);
    if (m->reg > 15 || (m->high8 && m->reg > 3)) FAIL("%s: register %u", what, m->reg);
    if (m->size < 8 && (m->imm >> (8 * m->size))) FAIL("%s: immediate wider than the access", what);
    if ((m->kind == MI_LOAD_ZX || m->kind == MI_LOAD_SX) && m->opsize < m->size) FAIL("%s: extends to a narrower register", what);
}

static int parse_hex(const char *s, uint8_t *b, unsigned cap)
{
    unsigned n = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s || *s == '=') break;
        char *e;
        unsigned long v = strtoul(s, &e, 16);
        if (e == s || v > 0xFF || n >= cap) return -1;
        b[n++] = (uint8_t)v;
        s = e;
    }
    return (int)n;
}

static int check_cases(void)
{
    char line[512];
    int cases = 0;
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) { FAIL("no '=' in: %s", line); continue; }
        *eq = 0;
        const char *expect = eq + 1;
        while (*expect == ' ') expect++;
        int mode = atoi(line) == 64 ? MI_MODE64 : MI_MODE32;
        const char *hex = strchr(line, ' ');
        uint8_t b[32];
        int n = hex ? parse_hex(hex, b, sizeof b - 4) : -1;
        if (n < 1) { FAIL("bad bytes: %s", line); continue; }
        cases++;
        MmioInsn m;
        int ok = mmio_insn_decode(b, (unsigned)n, mode, &m);
        if (!strcmp(expect, "refuse")) {
            if (ok) { char d[96]; describe(&m, d, sizeof d); FAIL("%s: decoded as %s, expected refuse", line, d); }
            continue;
        }
        if (!ok) { FAIL("%s: refused, expected %s", line, expect); continue; }
        sane(&m, (unsigned)n, line);
        if (m.len != n) FAIL("%s: length %u, the assembler made %d bytes", line, m.len, n);
        char d[96];
        describe(&m, d, sizeof d);
        /* the expectation may leave out the immediate (then 0) */
        char want[96];
        snprintf(want, sizeof want, "%s", expect);
        if (strncmp(d, want, strlen(want)) || (strlen(d) > strlen(want) && strcmp(d + strlen(want), " 0")))
            FAIL("%s: decoded %s, expected %s", line, d, want);
        /* every shorter prefix is refused; trailing bytes are not read into the decode */
        for (int k = 0; k < n; k++) {
            MmioInsn t;
            uint8_t *c = malloc((size_t)(k ? k : 1));   /* exactly k bytes: ASan sees a read past them */
            if (!c) abort();
            memcpy(c, b, (size_t)k);
            if (mmio_insn_decode(c, (unsigned)k, mode, &t)) FAIL("%s: accepted when cut to %d bytes", line, k);
            free(c);
        }
        uint8_t more[48];
        memcpy(more, b, (size_t)n);
        memset(more + n, 0x90, sizeof more - (size_t)n);
        MmioInsn t;
        if (!mmio_insn_decode(more, sizeof more, mode, &t) || memcmp(&t, &m, sizeof t))
            FAIL("%s: decodes differently with bytes after it", line);
    }
    printf("%d cases\n", cases);
    return cases;
}

static uint64_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

/* Random byte strings biased toward the decoded forms, so that most are
 * accepted and every branch is taken. */
static void random_cases(int mode, int count, uint64_t seed)
{
    static const uint8_t pfx[] = { 0x66, 0x67, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0xF0, 0xF2, 0xF3 };
    static const uint8_t ops[] = { 0x88, 0x89, 0x8A, 0x8B, 0xC6, 0xC7, 0x0F };
    static const uint8_t ops2[] = { 0xB6, 0xB7, 0xBE, 0xBF };
    rng = seed * 2654435761u + 1;
    int got = 0;
    for (long tries = 0; got < count && tries < 100L * count; tries++) {
        uint8_t b[20];
        unsigned n = 0;
        unsigned np = rnd() % 4;
        for (unsigned k = 0; k < np; k++) b[n++] = pfx[rnd() % (rnd() % 8 ? 8 : sizeof pfx)];
        if (mode == MI_MODE64 && rnd() % 2) b[n++] = (uint8_t)(0x40 | (rnd() & 15));
        b[n++] = ops[rnd() % sizeof ops];
        if (b[n - 1] == 0x0F) b[n++] = ops2[rnd() % sizeof ops2];
        while (n < sizeof b) b[n++] = (uint8_t)rnd();
        MmioInsn m;
        if (!mmio_insn_decode(b, sizeof b, mode, &m)) continue;
        sane(&m, sizeof b, "random");
        for (unsigned k = 0; k < m.len; k++) printf("%02x ", b[k]);
        char d[96];
        describe(&m, d, sizeof d);
        printf("= %s\n", d);
        got++;
    }
    if (got < count) FAIL("only %d of %d random cases accepted", got, count);
}

/* Pure random bytes: whatever is accepted is sane (no expectation). */
static void random_noise(void)
{
    rng = 12345;
    long acc = 0;
    for (long i = 0; i < 2000000; i++) {
        uint8_t b[16];
        for (int k = 0; k < 16; k++) b[k] = (uint8_t)rnd();
        unsigned n = rnd() % 17;
        MmioInsn m;
        for (int mode = MI_MODE32; mode <= MI_MODE64; mode++)
            if (mmio_insn_decode(b, n, mode, &m)) { sane(&m, n, "noise"); acc++; }
    }
    if (!acc) FAIL("noise: nothing accepted");
    MmioInsn m;
    if (mmio_insn_decode((const uint8_t *)"\x89\x07", 2, 0, &m)) FAIL("mode 0 (16-bit code) accepted");
    if (mmio_insn_decode(NULL, 2, MI_MODE64, &m)) FAIL("NULL bytes accepted");
}

static void semantics(void)
{
    MmioInsn m;
    memset(&m, 0, sizeof m);
    /* loads */
    m.kind = MI_LOAD; m.size = 4; m.opsize = 4;
    if (mmio_insn_load_result(&m, 0xFFFFFFFF12345678ull, 0xAABBCCDDEEFF0011ull) != 0xEEFF0011ull) FAIL("32-bit load must clear bits 32-63");
    m.size = 8; m.opsize = 8;
    if (mmio_insn_load_result(&m, 1, 0xAABBCCDDEEFF0011ull) != 0xAABBCCDDEEFF0011ull) FAIL("64-bit load");
    m.size = 2; m.opsize = 2;
    if (mmio_insn_load_result(&m, 0x1122334455667788ull, 0xABCD) != 0x112233445566ABCDull) FAIL("16-bit load keeps the rest");
    m.size = 1; m.opsize = 1;
    if (mmio_insn_load_result(&m, 0x1122334455667788ull, 0x1EF) != 0x11223344556677EFull) FAIL("8-bit load keeps the rest");
    m.high8 = 1;
    if (mmio_insn_load_result(&m, 0x1122334455667788ull, 0xEF) != 0x112233445566EF88ull) FAIL("AH load");
    m.high8 = 0;
    /* zero and sign extension */
    m.kind = MI_LOAD_ZX; m.size = 1; m.opsize = 4;
    if (mmio_insn_load_result(&m, ~0ull, 0x80) != 0x80) FAIL("movzx byte");
    m.kind = MI_LOAD_SX;
    if (mmio_insn_load_result(&m, ~0ull, 0x80) != 0xFFFFFF80ull) FAIL("movsx byte to 32");
    m.opsize = 8;
    if (mmio_insn_load_result(&m, 0, 0x80) != 0xFFFFFFFFFFFFFF80ull) FAIL("movsx byte to 64");
    if (mmio_insn_load_result(&m, 0, 0x7F) != 0x7F) FAIL("movsx positive byte");
    m.size = 2; m.opsize = 2;
    if (mmio_insn_load_result(&m, 0x1111222233334444ull, 0x8001) != 0x1111222233338001ull) FAIL("movsx word to 16");
    m.opsize = 4;
    if (mmio_insn_load_result(&m, ~0ull, 0x8001) != 0xFFFF8001ull) FAIL("movsx word to 32");
    m.kind = MI_LOAD_ZX; m.size = 1; m.opsize = 2;
    if (mmio_insn_load_result(&m, 0x1111222233334444ull, 0xF0) != 0x11112222333300F0ull) FAIL("movzx byte to 16");
    /* stores */
    memset(&m, 0, sizeof m);
    m.kind = MI_STORE_REG; m.size = 2;
    if (mmio_insn_store_data(&m, 0x1122334455667788ull) != 0x7788) FAIL("16-bit store");
    m.size = 1; m.high8 = 1;
    if (mmio_insn_store_data(&m, 0x1122334455667788ull) != 0x77) FAIL("AH store");
    m.high8 = 0; m.size = 8;
    if (mmio_insn_store_data(&m, 0x1122334455667788ull) != 0x1122334455667788ull) FAIL("64-bit store");
    m.kind = MI_STORE_IMM; m.size = 4; m.imm = 0x12345678;
    if (mmio_insn_store_data(&m, ~0ull) != 0x12345678) FAIL("immediate store ignores the register");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "check")) {
        if (check_cases() < 1) FAIL("no cases read");
    } else if (argc >= 5 && !strcmp(argv[1], "random")) {
        random_cases(atoi(argv[2]) == 64 ? MI_MODE64 : MI_MODE32, atoi(argv[3]), strtoull(argv[4], NULL, 10));
    } else if (argc >= 2 && !strcmp(argv[1], "semantics")) {
        semantics();
        random_noise();
        if (!fails) printf("semantics and noise OK\n");
    } else {
        fprintf(stderr, "usage: %s check | random 32|64 N SEED | semantics\n", argv[0]);
        return 2;
    }
    return fails ? 1 : 0;
}
