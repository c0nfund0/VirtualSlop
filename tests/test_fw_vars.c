/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_fw_vars.c - src/dev_fw.h's -bios-vars persistence: fw_load() overlays
 * a persisted vars file onto a fresh -bios image when one exists and matches
 * its size, leaves the fresh image alone when none exists yet, refuses a
 * size mismatch instead of reading the wrong thing into the wrong amount of
 * memory, and fw_vars_save() writes fw_mem's current bytes back out - with
 * real file I/O (tests/test_tpm.c's pattern for exactly this reason), not
 * tests/control_stub.h's always-fails/always-no-op stubs.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef O_BINARY
#define O_BINARY 0
#endif

/* ---- what dev_fw.h needs from vslop_core.h and the platform */
typedef int HostFile;
#define MAYBE_UNUSED __attribute__((unused))
static jmp_buf die_jmp;
static int die_expected;
static char die_msg[512];
static void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(die_msg, sizeof die_msg, fmt, a);
    va_end(a);
    if (die_expected) longjmp(die_jmp, 1);
    fprintf(stderr, "test_fw_vars: %s\n", die_msg);
    exit(1);
}
static int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int h = open(path, (rw ? O_RDWR : O_RDONLY) | O_BINARY);
    if (h < 0) return 0;
    *f = h;
    return 1;
}
static uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
static int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{ return lseek(f, (off_t)off, SEEK_SET) == (off_t)off && read(f, buf, n) == (int)n; }
static void host_close(HostFile f) { close(f); }
static int host_path_exists(const char *path) { (void)path; return 0; }
static int host_save_file(const char *path, const void *p, uint32_t n)
{
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0600);
    if (f < 0) return 0;
    int ok = write(f, p, n) == (int)n;
    close(f);
    return ok && rename(tmp, path) == 0;
}
/* fw_init() references these; this test never calls fw_init() itself, only
 * fw_load()/fw_vars_save(), so these just need to exist to link. */
static uint8_t *gpa_fixed(uint64_t a, uint64_t n) { (void)a; (void)n; abort(); }
static void cmos_mem_sizes(void) { abort(); }

static uint8_t *fw_img, *fw_mem;
static uint32_t fw_size;
#include "../src/dev_fw.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void write_file(const char *path, const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(p, 1, n, f) != n) { fprintf(stderr, "setup: cannot write %s\n", path); exit(2); }
    fclose(f);
}
static int read_file(const char *path, void *p, size_t n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t got = fread(p, 1, n, f);
    fclose(f);
    return got == n;
}

#define IMG_SIZE (128u << 10)   /* the minimum fw_load() accepts */

static void test_fresh_load_no_vars_file(const char *dir)
{
    char bios[512], vars[512];
    snprintf(bios, sizeof bios, "%s/bios1.fd", dir);
    snprintf(vars, sizeof vars, "%s/vars1.fd", dir);
    uint8_t img[IMG_SIZE];
    memset(img, 0xAA, sizeof img);
    write_file(bios, img, sizeof img);
    remove(vars);   /* make sure it does not exist from a previous run */

    g_bios_vars = vars;
    fw_load(bios);
    CHECK(fw_size == IMG_SIZE, "fw_size set from the image: got %u", fw_size);
    CHECK(!memcmp(fw_img, img, sizeof img), "no vars file yet: fw_img is -bios's own image, untouched");
    free(fw_img); fw_img = NULL;
}

static void test_vars_file_overlays(const char *dir)
{
    char bios[512], vars[512];
    snprintf(bios, sizeof bios, "%s/bios2.fd", dir);
    snprintf(vars, sizeof vars, "%s/vars2.fd", dir);
    uint8_t img[IMG_SIZE], saved[IMG_SIZE];
    memset(img, 0x11, sizeof img);
    memset(saved, 0x22, sizeof saved);   /* as if OVMF had changed every byte since */
    write_file(bios, img, sizeof img);
    write_file(vars, saved, sizeof saved);

    g_bios_vars = vars;
    fw_load(bios);
    CHECK(!memcmp(fw_img, saved, sizeof saved), "a matching vars file overlays -bios's fresh image");
    free(fw_img); fw_img = NULL;
}

static void test_vars_size_mismatch_refused(const char *dir)
{
    char bios[512], vars[512];
    snprintf(bios, sizeof bios, "%s/bios3.fd", dir);
    snprintf(vars, sizeof vars, "%s/vars3.fd", dir);
    uint8_t img[IMG_SIZE];
    memset(img, 0x33, sizeof img);
    write_file(bios, img, sizeof img);
    write_file(vars, img, sizeof img / 2);   /* half the size: from a different -bios image */

    g_bios_vars = vars;
    die_expected = 1;
    int died = setjmp(die_jmp) != 0;
    if (!died) fw_load(bios);
    die_expected = 0;
    CHECK(died, "a size-mismatched vars file is refused, not read into the wrong amount of memory");
    free(fw_img); fw_img = NULL;
}

static void test_no_bias_vars_option_unaffected(const char *dir)
{
    char bios[512], vars[512];
    snprintf(bios, sizeof bios, "%s/bios4.fd", dir);
    snprintf(vars, sizeof vars, "%s/vars4.fd", dir);
    uint8_t img[IMG_SIZE], other[IMG_SIZE];
    memset(img, 0x44, sizeof img);
    memset(other, 0x55, sizeof other);
    write_file(bios, img, sizeof img);
    write_file(vars, other, sizeof other);   /* present, but -bios-vars was not given */

    g_bios_vars = NULL;
    fw_load(bios);
    CHECK(!memcmp(fw_img, img, sizeof img), "without -bios-vars, a vars file lying around is ignored");
    free(fw_img); fw_img = NULL;
}

static void test_save_roundtrip(const char *dir)
{
    char vars[512];
    snprintf(vars, sizeof vars, "%s/vars5.fd", dir);
    remove(vars);
    uint8_t mem[IMG_SIZE];
    memset(mem, 0x66, sizeof mem);
    fw_mem = mem;
    fw_size = sizeof mem;
    g_bios_vars = vars;
    fw_vars_save();
    uint8_t back[IMG_SIZE];
    CHECK(read_file(vars, back, sizeof back) && !memcmp(back, mem, sizeof mem),
          "fw_vars_save() writes fw_mem's current bytes to -bios-vars's file");

    /* And fw_load() picks that exact file back up, same as a real next run. */
    char bios[512];
    snprintf(bios, sizeof bios, "%s/bios5.fd", dir);
    uint8_t fresh[IMG_SIZE];
    memset(fresh, 0x77, sizeof fresh);   /* -bios's own template: must not win over the saved vars */
    write_file(bios, fresh, sizeof fresh);
    fw_load(bios);
    CHECK(!memcmp(fw_img, mem, sizeof mem), "a round trip through fw_vars_save() then fw_load() preserves the bytes");
    free(fw_img); fw_img = NULL;
}

static void test_no_op_without_option(void)
{
    uint8_t mem[IMG_SIZE];
    memset(mem, 0x88, sizeof mem);
    fw_mem = mem;
    fw_size = sizeof mem;
    g_bios_vars = NULL;
    fw_vars_save();   /* must not crash, must not create anything - nothing to check a path against */
    checks++;   /* reaching here without a crash is the check */
}

int main(void)
{
    char dir[] = "/tmp/vslop-test-fw-vars-XXXXXX";
    if (!mkdtemp(dir)) { fprintf(stderr, "cannot create a temp dir\n"); return 2; }
    test_fresh_load_no_vars_file(dir);
    test_vars_file_overlays(dir);
    test_vars_size_mismatch_refused(dir);
    test_no_bias_vars_option_unaffected(dir);
    test_save_roundtrip(dir);
    test_no_op_without_option();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
