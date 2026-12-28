/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_fw_vars.c - -bios-vars (src/dev/dev_fw.c) and the flash chip under it
 * (src/dev/dev_pflash.c), with real file I/O in a temp directory, no
 * hypervisor:
 *  - without -bios-vars, an image with its own store gets a flash chip kept
 *    in memory (0.4.3); one without a store loads whole, as memory;
 *  - one image with a variable store: the store becomes the flash, the file
 *    is created from the image's own store, and reused on the next load;
 *  - split CODE + VARS: laid out VARS then CODE, as QEMU's two chips;
 *  - the command sequences OVMF's QemuFlash.c uses (detection, byte
 *    program, block erase) and CFI/identifier reads;
 *  - saves come a second after the last write (or ten seconds after the
 *    first), and at exit; a failing save is reported once, not retried
 *    in a loop;
 *  - wrong files are refused: the wrong size, no store header, an old
 *    whole-image file, a VARS file given as -bios, split code with no file;
 *  - hostile accesses: past the end, odd sizes, every command byte;
 *  - ROMD: the store mapped read-only while the chip is in read-array mode,
 *    unmapped by a write that leaves it, mapped again on the next read
 *    that exits in array mode, after a reset and after a snapshot load in
 *    array mode; every access still exits correctly when the platform
 *    refuses the mapping (a stub platform counts the calls), or
 *    VSLOP_DEBUG=noromd turns it off;
 *  - 0.6.5: without -bios-vars the guest's first variable write says the
 *    variables are not kept; an existing FILE that cannot be read is
 *    refused, never replaced; VSLOP_DEBUG=fwvars traces the store.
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

#include "core/vslop_core.h"   /* -Isrc; linked with src/dev/dev_fw.c and dev_pflash.c */

/* ---- what dev_fw.c needs from the rest of the machine and the platform */
static jmp_buf die_jmp;
static int die_expected;
static char die_msg[1024];
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(die_msg, sizeof die_msg, fmt, a);
    va_end(a);
    if (die_expected) longjmp(die_jmp, 1);
    fprintf(stderr, "test_fw_vars: %s\n", die_msg);
    exit(1);
}
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int h = open(path, (rw ? O_RDWR : O_RDONLY) | O_BINARY);
    if (h < 0) return 0;
    *f = h;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{ return lseek(f, (off_t)off, SEEK_SET) == (off_t)off && read(f, buf, n) == (int)n; }
void host_close(HostFile f) { close(f); }
static int saves;
int host_path_exists(const char *path) { return access(path, F_OK) == 0; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0600);
    if (f < 0) return 0;
    int ok = 1;
    for (int i = 0; ok && i < nv; i++) ok = write(f, v[i].p, v[i].n) == (int)v[i].n;
    close(f);
    saves++;
    return ok && rename(tmp, path) == 0;
}
static uint64_t now_ns = 1;
uint64_t host_ns(void) { return now_ns; }
typedef struct { uint64_t lo, hi; uint64_t (*rd)(void *, uint64_t, int); void (*wr)(void *, uint64_t, int, uint64_t); } Mmio;
static Mmio mm;
static int nmm;
int bus_add_mmio(uint64_t lo, uint64_t hi, uint64_t (*rd)(void *, uint64_t, int),
                        void (*wr)(void *, uint64_t, int, uint64_t), void *ctx)
{ (void)ctx; mm.lo = lo; mm.hi = hi; mm.rd = rd; mm.wr = wr; return nmm++; }
/* fw_init() (a machine reset) needs these: E0000h-FFFFFh's copy goes to a scratch buffer. */
static uint8_t low_fw[0x20000];
uint8_t *gpa_fixed(uint64_t a, uint64_t n) { if (a != 0xE0000 || n != sizeof low_fw) abort(); return low_fw; }
void cmos_mem_sizes(void) {}
static char last_note[512];   /* vlog()'s last LOG_NOTE line */
static int notes, dbg_lines;
void vlog(int level, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    if (level == LOG_NOTE) { vsnprintf(last_note, sizeof last_note, fmt, a); notes++; }
    else if (level == LOG_DEBUG) { char b[512]; vsnprintf(b, sizeof b, fmt, a); dbg_lines++; }
    va_end(a);
}
/* VSLOP_DEBUG: dbg_on turns every trace on (the lines are formatted, counted) */
static int dbg_on;
volatile int dbg_gen;
static int dbg_noromd;   /* VSLOP_DEBUG=noromd, apart from the traces */
int debug_on(const char *name, int *seen, int *on)
{
    int r = !strcmp(name, "noromd") ? dbg_noromd : dbg_on;
    *seen = dbg_gen; *on = r;
    return r;
}
void *host_ram_alloc(uint64_t size)
{   /* the platforms' is page-aligned; the mapping needs that */
    void *p = NULL;
    if (posix_memalign(&p, 4096, (size_t)size)) die("host_ram_alloc");
    memset(p, 0, (size_t)size);
    return p;
}
/* The platform's read-only mapping (HV_MAP_READONLY), recorded: what is
 * mapped now, and how many calls were made; map_refuse makes it fail as
 * KVM without KVM_CAP_READONLY_MEM does. */
static struct { int calls, on, ro, refuse; void *host; uint64_t gpa, size; } hvm;
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size)
{
    hvm.calls++;
    if ((id & ~HV_MAP_READONLY) != FW_FLASH_MAP_ID) abort();
    if (size && hvm.refuse) { hvm.on = 0; return 0; }
    hvm.on = size != 0; hvm.ro = (id & HV_MAP_READONLY) != 0; hvm.host = host; hvm.gpa = gpa; hvm.size = size;
    return 1;
}

uint8_t *fw_img, *fw_mem;
uint32_t fw_size, fw_flash_len;

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static char dir[] = "/tmp/vslop-test-fw-vars-XXXXXX";
static const char *path(const char *name)
{
    static char b[8][512];
    static int i;
    i = (i + 1) & 7;
    snprintf(b[i], sizeof b[i], "%s/%s", dir, name);
    return b[i];
}
static void write_file(const char *p, const void *d, size_t n)
{
    FILE *f = fopen(p, "wb");
    if (!f || fwrite(d, 1, n, f) != n) { fprintf(stderr, "setup: cannot write %s\n", p); exit(2); }
    fclose(f);
}
static long read_file(const char *p, void *d, size_t n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    long got = (long)fread(d, 1, n, f);
    fclose(f);
    return got;
}

/* A fake firmware image: optionally a variable store volume header at the
 * start (nv bytes long), the rest code-like bytes. */
static uint8_t *make_img(uint32_t size, uint32_t nv, uint8_t fill)
{
    static const uint8_t guid[16] = { 0x8D, 0x2B, 0xF1, 0xFF, 0x96, 0x76, 0x8B, 0x4C,
                                      0xA9, 0x85, 0x27, 0x47, 0x07, 0x5B, 0x4F, 0x50 };
    uint8_t *p = malloc(size);
    memset(p, fill, size);
    if (nv) {
        memset(p, 0, 64);
        memcpy(p + 16, guid, 16);
        for (int i = 0; i < 8; i++) p[32 + i] = (uint8_t)((uint64_t)nv >> (8 * i));
        memcpy(p + 40, "_FVH", 4);
        memset(p + 64, 0xFF, nv - 64);   /* an empty store */
        p[100] = 0x5A;                    /* a probe byte, not 00/50/70 */
    }
    return p;
}
static void reset_fw(void)
{
    free(fw_img); fw_img = NULL; fw_size = 0;
    if (fw_vars && fw_vars != fw_img) free(fw_vars);
    fw_vars = NULL; fw_flash_len = 0;
    fw_vars_first = fw_vars_last = 0; fw_vars_create = 0; fw_vars_failed = 0;
    nmm = 0; memset(&mm, 0, sizeof mm);
    g_bios_vars = NULL; g_bios_vars_from = NULL;
    memset(&hvm, 0, sizeof hvm);
}
static int load_dies(const char *bios)
{
    die_expected = 1;
    int died = setjmp(die_jmp) != 0;
    if (!died) fw_load(bios);
    die_expected = 0;
    return died;
}
#define RD(off, sz) mm.rd(NULL, mm.lo + (off), (sz))
#define WR(off, sz, v) mm.wr(NULL, mm.lo + (off), (sz), (v))

#define IMG (256u << 10)
#define NV  (64u << 10)

static void test_no_option(void)
{
    /* one image with its own store, no -bios-vars (0.4.3): a flash chip in
     * memory for the run - OVMF must detect FLASH, or (edk2 2024 and later,
     * no \NvVars fallback) its variables do not survive a reset and shim's
     * fallback loops: create the boot entry, reset, entry gone */
    uint8_t *img = make_img(IMG, NV, 0x44);
    write_file(path("a.fd"), img, IMG);
    write_file(path("a.vars"), img, NV);   /* lying around, not asked for */
    fw_load(path("a.fd"));
    CHECK(fw_size == IMG && !memcmp(fw_img, img, IMG), "without -bios-vars: the image is all there");
    CHECK(fw_flash_len == NV && nmm == 1 && mm.lo == FW_BASE && mm.hi == FW_BASE + NV - 1,
          "without -bios-vars: the image's own store is a flash chip (%u bytes, %d devices)", fw_flash_len, nmm);
    CHECK(!memcmp(fw_vars, img, NV), "the chip starts as the image's store");
    /* QemuFlashDetected(): 50h then read, 70h then read, program the byte back */
    uint8_t orig = (uint8_t)RD(100, 1);
    WR(100, 1, 0x50);
    CHECK(RD(100, 1) == orig, "after 50h: the array (not RAM)");
    WR(100, 1, 0x70);
    CHECK(RD(100, 1) == 0x00, "after 70h: cleared status, so FLASH");
    WR(100, 1, 0x10); WR(100, 1, orig); WR(100, 1, 0x70);
    CHECK((RD(100, 1) & 0x10) == 0, "programming the byte back: no error, so writable");
    WR(100, 1, 0xFF);
    WR(300, 1, 0x40); WR(300, 1, 0xA5); WR(300, 1, 0xFF);
    CHECK(fw_vars[300] == 0xA5 && RD(300, 1) == 0xA5, "a variable write lands in the chip");
    pflash_reset(&fw_flash);
    CHECK(RD(300, 1) == 0xA5, "a guest reset keeps it (the boot entry shim's fallback made)");
    CHECK(!fw_vars_first && !fw_vars_create, "without -bios-vars: nothing pending to save");
    fw_vars_poll();
    fw_vars_save();
    CHECK(saves == 0, "without -bios-vars: no file written");
    {
        uint8_t *back = malloc(NV);
        CHECK(read_file(path("a.vars"), back, NV) == NV && !memcmp(back, img, NV), "the stray a.vars is untouched");
        free(back);
    }
    free(img);
    reset_fw();
}

static void test_no_option_no_store(void)
{
    /* no store of its own (a CODE image, or something else): as before, all memory */
    uint8_t *img = make_img(IMG, 0, 0x44);
    write_file(path("a2.fd"), img, IMG);
    fw_load(path("a2.fd"));
    CHECK(fw_size == IMG && !memcmp(fw_img, img, IMG) && fw_flash_len == 0 && nmm == 0,
          "no store, no -bios-vars: the whole image as memory, no flash device");
    free(img);
    reset_fw();
}

static void test_single_image(void)
{
    uint8_t *img = make_img(IMG, NV, 0x11);
    write_file(path("b.fd"), img, IMG);
    remove(path("b.vars"));
    g_bios_vars = path("b.vars");
    fw_load(path("b.fd"));
    CHECK(fw_size == IMG && fw_flash_len == NV, "one image: flash is the store (%u), image size %u", fw_flash_len, fw_size);
    CHECK(nmm == 1 && mm.lo == FW_BASE && mm.hi == FW_BASE + NV - 1, "flash on the bus over the store's addresses");
    CHECK(!memcmp(fw_vars, img, NV), "no file yet: the flash starts as the image's own store");

    /* OVMF's detection (QemuFlashDetected) */
    uint8_t orig = (uint8_t)RD(100, 1);
    CHECK(orig == 0x5A, "array read");
    WR(100, 1, 0x50);
    CHECK(RD(100, 1) == orig, "after 50h (clear status) reads give the array again (RAM would give 50h)");
    WR(100, 1, 0x70);
    CHECK(RD(100, 1) == 0x00, "after 70h: the cleared status, 00h - OVMF's 'behaves as FLASH'");
    WR(100, 1, 0xFF);
    CHECK(RD(100, 1) == orig, "FFh: read array");
    CHECK(saves == 0 && !fw_vars_first, "no data written by detection, nothing to save");

    /* QemuFlashWrite: 10h + byte per byte, FFh at the end */
    const char *msg = "hello";
    for (int i = 0; i < 5; i++) { WR(200 + i, 1, 0x10); WR(200 + i, 1, (uint8_t)msg[i]); }
    CHECK((RD(204, 1) & 0x80) == 0x80, "after programming, reads return the status (ready)");
    WR(204, 1, 0xFF);
    CHECK(!memcmp(fw_vars + 200, "hello", 5), "bytes programmed into the store");
    CHECK(RD(200, 4) == 0x6C6C6568u, "4-byte read, little-endian");
    CHECK(RD(200, 8) == 0xFFFFFF6F6C6C6568ull, "8-byte read");

    /* debounced save */
    CHECK(fw_vars_first != 0, "a write marks the store unsaved");
    now_ns += 500000000ull;
    fw_vars_poll();
    CHECK(saves == 0, "half a second after the last write: not saved yet");
    now_ns += 600000000ull;
    fw_vars_poll();
    CHECK(saves == 1, "a second after the last write: saved");
    uint8_t back[NV];
    CHECK(read_file(path("b.vars"), back, NV) == NV && !memcmp(back, fw_vars, NV), "the file holds the store, %u bytes", NV);
    fw_vars_poll();
    CHECK(saves == 1, "nothing new: no second save");

    /* steady writes: saved after ten seconds anyway */
    for (int s = 0; s < 12; s++) {
        WR(300, 1, 0x10); WR(300, 1, (uint8_t)s); WR(300, 1, 0xFF);
        now_ns += 900000000ull;
        fw_vars_poll();
    }
    CHECK(saves == 2, "a guest that never stops writing is saved after ten seconds (%d saves)", saves);

    /* block erase: 20h, D0h, then status */
    memset(fw_vars + 4096, 0x00, 4096);
    fw_vars[4095] = 0x00; fw_vars[8192] = 0x00;
    WR(4096 + 17, 1, 0x20);
    WR(4096 + 17, 1, 0xD0);
    CHECK(RD(4096, 1) == 0x80, "after erase: status ready");
    WR(0, 1, 0xFF);
    int erased = 1;
    for (int i = 0; i < 4096; i++) erased &= fw_vars[4096 + i] == 0xFF;
    CHECK(erased, "the whole 4 KB block containing the address is erased");
    CHECK(fw_vars[4095] == 0x00 && fw_vars[8192] == 0x00, "only that block");
    /* erase not confirmed: nothing erased, back to array */
    fw_vars[8192] = 0x12;
    WR(8192, 1, 0x20); WR(8192, 1, 0x77);
    CHECK(fw_vars[8192] == 0x12 && RD(8192, 1) == 0x12, "erase without D0h confirm: no erase, read array");

    /* CFI and identifier */
    WR(0, 1, 0x98);
    CHECK(RD(0x10, 1) == 'Q' && RD(0x11, 1) == 'R' && RD(0x12, 1) == 'Y', "CFI query: QRY");
    CHECK(RD(0x27, 1) == 16, "CFI device size 2^16 (%u)", (unsigned)RD(0x27, 1));
    CHECK(RD(0x2D, 1) == NV / 4096 - 1 && RD(0x2F, 1) == 0x10 && RD(0x30, 1) == 0, "CFI erase block region");
    WR(0, 1, 0xFF);
    WR(0, 1, 0x90);
    CHECK(RD(0, 1) == 0x89 && RD(1, 1) == 0x18, "identifier");
    WR(0, 1, 0xF0);
    CHECK(RD(100, 1) == orig, "F0h: read array");

    /* reset: back to array mode, bytes kept */
    WR(0, 1, 0x70);
    pflash_reset(&fw_flash);
    CHECK(RD(200, 1) == 'h', "reset: read array, contents kept");

    /* exit save, then a new load picks the file up */
    WR(500, 1, 0x40); WR(500, 1, 0xAB);
    fw_vars_save();
    CHECK(saves == 3, "exit: unsaved writes saved");
    free(img);
    uint8_t keep[NV];
    memcpy(keep, fw_vars, NV);
    reset_fw();
    g_bios_vars = path("b.vars");
    fw_load(path("b.fd"));
    CHECK(fw_flash_len == NV && !memcmp(fw_vars, keep, NV), "next run: the store comes from the file");
    fw_vars_save();
    CHECK(saves == 3, "nothing written: exit does not rewrite the file");
    reset_fw();
}

static void test_create_at_exit(void)
{
    uint8_t *img = make_img(IMG, NV, 0x22);
    write_file(path("c.fd"), img, IMG);
    remove(path("c.vars"));
    g_bios_vars = path("c.vars");
    fw_load(path("c.fd"));
    int s0 = saves;
    fw_vars_save();
    uint8_t back[NV];
    CHECK(saves == s0 + 1 && read_file(path("c.vars"), back, NV) == NV && !memcmp(back, img, NV),
          "no writes at all: the file is still created at exit, from the image's store");
    free(img);
    reset_fw();
}

static void test_split(void)
{
    uint8_t *code = make_img(IMG, 0, 0x33);
    uint8_t *vars = make_img(NV, NV, 0);
    write_file(path("code.fd"), code, IMG);
    remove(path("d.vars"));
    g_bios_vars = path("d.vars");
    CHECK(load_dies(path("code.fd")) && strstr(die_msg, "copy the OVMF_VARS"), "code only, no vars file: refused, says to copy one: %s", die_msg);
    reset_fw();
    write_file(path("d.vars"), vars, NV);
    g_bios_vars = path("d.vars");
    fw_load(path("code.fd"));
    CHECK(fw_size == IMG + NV && fw_flash_len == NV, "split: vars below code (%u + %u)", fw_flash_len, fw_size);
    CHECK(!memcmp(fw_img, vars, NV) && !memcmp(fw_img + NV, code, IMG), "split: image is VARS then CODE");
    CHECK(mm.lo == FW_BASE && mm.hi == FW_BASE + NV - 1, "split: flash at the bottom");
    WR(64, 1, 0x10); WR(64, 1, 0x99); WR(64, 1, 0xFF);
    fw_vars_save();
    uint8_t back[NV];
    CHECK(read_file(path("d.vars"), back, NV) == NV && back[64] == 0x99, "split: writes saved to the vars file");
    reset_fw();
    /* the vars file given as -bios */
    uint8_t *big = make_img(IMG, IMG, 0);
    write_file(path("big.vars"), big, IMG);
    free(big);
    g_bios_vars = path("x.vars");
    CHECK(load_dies(path("big.vars")) && strstr(die_msg, "not firmware"), "OVMF_VARS as -bios: refused");
    reset_fw();
    free(code); free(vars);
}

/* -bios-vars-from: the VM's store created from a template (a manager that
 * can name files but not copy them; Microsoft's keys for Secure Boot). */
static void test_from_template(void)
{
    uint8_t *code = make_img(IMG, 0, 0x33);
    uint8_t *tmpl = make_img(NV, NV, 0);
    tmpl[200] = 0x4B;                       /* "keys" in the template */
    write_file(path("code.fd"), code, IMG);
    write_file(path("ms.vars"), tmpl, NV);
    remove(path("e.vars"));
    g_bios_vars = path("e.vars"); g_bios_vars_from = path("ms.vars");
    fw_load(path("code.fd"));
    uint8_t back[NV];
    CHECK(read_file(path("e.vars"), back, NV) == NV && back[200] == 0x4B, "split: FILE created at once from the template");
    CHECK(fw_flash_len == NV && fw_img[200] == 0x4B, "split: the guest sees the template's store");
    WR(64, 1, 0x10); WR(64, 1, 0x77); WR(64, 1, 0xFF);
    fw_vars_save();
    uint8_t t2[NV];
    CHECK(read_file(path("e.vars"), back, NV) == NV && back[64] == 0x77, "split: writes go to FILE");
    CHECK(read_file(path("ms.vars"), t2, NV) == NV && !memcmp(t2, tmpl, NV), "the template is never written");
    reset_fw();
    /* FILE exists: the template is not used again */
    tmpl[200] = 0x99;
    write_file(path("ms.vars"), tmpl, NV);
    g_bios_vars = path("e.vars"); g_bios_vars_from = path("ms.vars");
    fw_load(path("code.fd"));
    CHECK(fw_img[64] == 0x77 && fw_img[200] == 0x4B, "second run: FILE's own store, not the template");
    reset_fw();
    /* a template that is not a store, or missing: refused */
    write_file(path("junk.tmpl"), code, 4096);
    remove(path("f2.vars"));
    g_bios_vars = path("f2.vars"); g_bios_vars_from = path("junk.tmpl");
    CHECK(load_dies(path("code.fd")) && strstr(die_msg, "not a UEFI variable store"), "junk template refused: %s", die_msg);
    reset_fw();
    g_bios_vars = path("f2.vars"); g_bios_vars_from = path("no-such.tmpl");
    CHECK(load_dies(path("code.fd")), "missing template refused");
    CHECK(read_file(path("f2.vars"), back, 1) < 0, "nothing created after a refusal");
    reset_fw();
    /* one image with its own store: the template's size must match */
    uint8_t *one = make_img(IMG, NV, 0x44);
    write_file(path("one.fd"), one, IMG);
    remove(path("g2.vars"));
    g_bios_vars = path("g2.vars"); g_bios_vars_from = path("ms.vars");
    fw_load(path("one.fd"));
    CHECK(fw_vars[200] == 0x99 && RD(200, 1) == 0x99 && read_file(path("g2.vars"), back, NV) == NV && back[200] == 0x99,
          "one image: the template replaces the image's empty store");
    reset_fw();
    uint8_t *small = make_img(NV / 2, NV / 2, 0);
    write_file(path("small.tmpl"), small, NV / 2);
    remove(path("h2.vars"));
    g_bios_vars = path("h2.vars"); g_bios_vars_from = path("small.tmpl");
    CHECK(load_dies(path("one.fd")) && strstr(die_msg, "different firmware") && strstr(die_msg, "small.tmpl"),
          "template of another size refused, naming the template: %s", die_msg);
    reset_fw();
    free(code); free(tmpl); free(one); free(small);
}

/* 0.6.5: why a VM lost its boot entries at every start (DEV on WHP; not ROMD:
 * a build without it did too). Without -bios-vars an image's own store is a
 * flash chip for the run only - now said at the guest's first variable
 * write; a -bios-vars FILE that
 * exists but cannot be read is refused, never replaced by a fresh store from
 * the template or the image; VSLOP_DEBUG=fwvars shows where the store came
 * from, the flash writes and each save. */
static void test_persistence_paths(void)
{
    uint8_t *one = make_img(IMG, NV, 0x21);
    write_file(path("p.fd"), one, IMG);
    /* no -bios-vars: the guest's first variable write is noted, once */
    notes = 0; last_note[0] = 0;
    fw_load(path("p.fd"));
    WR(0, 1, 0x70); WR(0, 1, 0xFF); (void)RD(0, 1);   /* the firmware's probe: no variable written */
    CHECK(fw_flash_len == NV && notes == 0, "no -bios-vars: nothing said while nothing is written (%d)", notes);
    WR(64, 1, 0x10); WR(64, 1, 0x33); WR(64, 1, 0xFF);
    CHECK(notes == 1 && strstr(last_note, "not kept") && strstr(last_note, "bios-vars"),
          "no -bios-vars: the first variable write says the variables are not kept (%d: %s)", notes, last_note);
    WR(65, 1, 0x10); WR(65, 1, 0x34); WR(65, 1, 0xFF);
    CHECK(notes == 1, "said once per run (%d)", notes);
    now_ns += 20000000000ull;
    int s0 = saves;
    fw_vars_poll(); fw_vars_save();
    CHECK(saves == s0 && !fw_vars_first, "no -bios-vars: nothing is written");
    reset_fw();
    /* with -bios-vars: no note; the trace on: written, read back next run */
    dbg_on = 1; dbg_lines = 0; notes = 0;
    remove(path("p.vars"));
    g_bios_vars = path("p.vars");
    fw_load(path("p.fd"));
    CHECK(notes == 0 && dbg_lines == 1, "-bios-vars: no note; the trace says where the store comes from (%d lines)", dbg_lines);
    WR(64, 1, 0x10); WR(64, 1, 0x33); WR(64, 1, 0xFF);
    (void)RD(64, 1);
    CHECK(dbg_lines >= 5, "the trace shows the flash writes and reads (%d lines)", dbg_lines);
    now_ns += 2000000000ull;
    s0 = saves;
    fw_vars_poll();
    CHECK(saves == s0 + 1, "saved a second after the last write");
    fw_vars_save();
    CHECK(saves == s0 + 1, "nothing unsaved at exit: not written twice");
    reset_fw();
    g_bios_vars = path("p.vars");
    fw_load(path("p.fd"));
    CHECK(RD(64, 1) == 0x33, "the next run reads the store back");
    reset_fw();
    dbg_on = 0;
    /* FILE exists but cannot be read: refused, and FILE is untouched */
    if (geteuid() != 0) {   /* root reads any file */
        uint8_t back[NV], mine[NV];
        CHECK(read_file(path("p.vars"), mine, NV) == NV, "the store before");
        uint8_t *tmpl = make_img(NV, NV, 0);
        write_file(path("p.tmpl"), tmpl, NV);
        free(tmpl);
        chmod(path("p.vars"), 0);
        g_bios_vars = path("p.vars"); g_bios_vars_from = path("p.tmpl");   /* a valid template: was copied over FILE */
        CHECK(load_dies(path("p.fd")) && strstr(die_msg, "cannot be read"), "an unreadable FILE is refused: %s", die_msg);
        chmod(path("p.vars"), 0600);
        CHECK(read_file(path("p.vars"), back, NV) == NV && !memcmp(back, mine, NV), "FILE untouched by the refusal");
        reset_fw();
    }
    free(one);
}

static void test_refusals(void)
{
    uint8_t *img = make_img(IMG, NV, 0x55);
    write_file(path("e.fd"), img, IMG);
    /* old style: the whole image */
    write_file(path("old.vars"), img, IMG);
    g_bios_vars = path("old.vars");
    CHECK(load_dies(path("e.fd")) && strstr(die_msg, "older vslop"), "an old whole-image file: refused with a note: %s", die_msg);
    reset_fw();
    /* a store of another size */
    uint8_t *small = make_img(32768, 32768, 0);
    write_file(path("small.vars"), small, 32768);
    g_bios_vars = path("small.vars");
    CHECK(load_dies(path("e.fd")) && strstr(die_msg, "different firmware"), "store size mismatch: refused");
    reset_fw();
    /* right size, no header */
    uint8_t junk[NV];
    memset(junk, 0xAA, sizeof junk);
    write_file(path("junk.vars"), junk, NV);
    g_bios_vars = path("junk.vars");
    CHECK(load_dies(path("e.fd")) && strstr(die_msg, "not a UEFI variable store"), "no header: refused");
    reset_fw();
    /* header says a different length than the file */
    uint8_t *trunc = make_img(NV, NV, 0);
    write_file(path("trunc.vars"), trunc, NV - 4096);
    g_bios_vars = path("trunc.vars");
    CHECK(load_dies(path("e.fd")), "truncated store: refused");
    reset_fw();
    /* empty file */
    write_file(path("empty.vars"), "", 0);
    g_bios_vars = path("empty.vars");
    CHECK(load_dies(path("e.fd")), "empty file: refused");
    reset_fw();
    free(img); free(small); free(trunc);
}

static void test_save_failure(void)
{
    uint8_t *img = make_img(IMG, NV, 0x66);
    write_file(path("f.fd"), img, IMG);
    g_bios_vars = path("no-such-dir/f.vars");
    fw_load(path("f.fd"));
    int s0 = saves;
    WR(70, 1, 0x10); WR(70, 1, 1);
    now_ns += 2000000000ull;
    fw_vars_poll();
    fw_vars_poll();
    fw_vars_poll();
    CHECK(saves == s0 && fw_vars_failed == 1 && fw_vars_first, "a failing save is tried once, not every poll, and kept for later");
    now_ns += 3000000000ull;
    fw_vars_poll();
    CHECK(fw_vars_failed == 1, "no new try within 5 s");
    now_ns += 3000000000ull;
    fw_vars_poll();
    CHECK(fw_vars_failed == 2, "tried again after 5 s (a full host drive frees up)");
    WR(71, 1, 0x10); WR(71, 1, 1);
    now_ns += 7000000000ull;
    fw_vars_poll();
    CHECK(fw_vars_failed == 3, "the next write tries again");
    free(img);
    reset_fw();
}

static void test_hostile(void)
{
    uint8_t *img = make_img(IMG, NV, 0x77);
    write_file(path("g.fd"), img, IMG);
    remove(path("g.vars"));
    g_bios_vars = path("g.vars");
    fw_load(path("g.fd"));
    /* 8-byte program at the last byte: one byte in range, the rest dropped */
    WR(NV - 1, 8, 0x10);
    WR(NV - 1, 8, 0x1122334455667788ull);
    CHECK(fw_vars[NV - 1] == 0x88 && (RD(0, 1) & 0x10), "program past the end: clipped, programming error set");
    WR(0, 1, 0x50);
    CHECK(RD(NV - 1, 8) == 0xFFFFFFFFFFFFFF88ull, "read past the end: FFh for the missing bytes");
    /* odd sizes */
    (void)RD(0, 0); (void)RD(0, 9); WR(0, 0, 0xFF); WR(0, 77, 0xFF);
    /* every command byte, then every second byte, at several places */
    uint32_t offs[] = { 0, 1, 4095, 4096, NV - 4096, NV - 1 };
    for (int c = 0; c < 256; c++)
        for (int d = 0; d < 256; d += 15)
            for (unsigned o = 0; o < sizeof offs / sizeof offs[0]; o++) {
                WR(offs[o], 1, (uint64_t)c);
                WR(offs[o], 1, (uint64_t)d);
                (void)RD(offs[o], 8);
                WR(offs[o], 1, 0xFF);
            }
    CHECK(fw_flash.cmd == 0xFF && !fw_flash.wcycle, "after every command: read array again");
    /* direct pflash calls with offsets far outside (the bus never sends these) */
    pflash_write(&fw_flash, 0xFFFFFFF0u, 8, 0x20);
    pflash_write(&fw_flash, 0xFFFFFFF0u, 8, 0xD0);
    pflash_write(&fw_flash, 0xFFFFFFFFu, 8, 0x10);
    pflash_write(&fw_flash, 0xFFFFFFFFu, 8, ~0ull);
    pflash_write(&fw_flash, 0, 1, 0xFF);
    CHECK(pflash_read(&fw_flash, 0xFFFFFFFFu, 8) == ~0ull, "far outside: all ones, nothing touched");
    free(img);
    reset_fw();
}

/* ROMD: the store is mapped read-only (no exits for reads) only while the
 * chip is in read-array mode, and the mapped bytes are always the chip's. */
static void test_romd(void)
{
    uint8_t *img = make_img(IMG, NV, 0x12);
    write_file(path("r.fd"), img, IMG);
    remove(path("r.vars"));
    g_bios_vars = path("r.vars");
    fw_load(path("r.fd"));
    CHECK(((uintptr_t)fw_vars & 4095) == 0 && NV % 4096 == 0, "the store is page-aligned, whole pages");
    CHECK(hvm.calls == 0, "fw_load() maps nothing (the VM is made later)");
    fw_mem = malloc(fw_size);
    fw_init();                              /* machine reset, after vm_create() */
    CHECK(hvm.calls == 1 && hvm.on && hvm.ro && hvm.host == fw_vars && hvm.gpa == FW_BASE && hvm.size == NV && fw_flash_mapped,
          "reset: the store mapped read-only over the flash (%d calls, ro %d)", hvm.calls, hvm.ro);
    CHECK(RD(100, 1) == 0x5A && hvm.calls == 1, "array read: no new mapping call");
    /* read status: unmapped before the write's exit returns */
    WR(100, 1, 0x70);
    CHECK(!hvm.on && hvm.calls == 2 && !fw_flash_mapped, "70h (read status): unmapped, reads exit again");
    CHECK(RD(100, 1) == 0x80 && hvm.calls == 2, "the status register is read, still unmapped");
    WR(100, 1, 0xFF);
    CHECK(!hvm.on && hvm.calls == 2, "FFh: array mode, mapped lazily (not yet)");
    CHECK(RD(100, 1) == 0x5A && hvm.on && hvm.calls == 3, "the first array read that exits maps it again");
    /* a whole variable write: one unmap, one map */
    const char *msg = "romd!";
    for (int i = 0; i < 5; i++) { WR(400 + i, 1, 0x10); WR(400 + i, 1, (uint8_t)msg[i]); }
    WR(404, 1, 0xFF);
    CHECK(hvm.calls == 4 && !hvm.on, "five byte programs: one unmap (%d calls)", hvm.calls);
    CHECK(RD(400, 4) == 0x646D6F72u && hvm.on && hvm.calls == 5, "then one map; the mapped bytes are the programmed ones");
    CHECK(!memcmp((uint8_t *)hvm.host + 400, "romd!", 5), "the mapping shows fw_vars itself");
    /* a write while mapped that stays in array mode (FFh, 50h, unknown) keeps the mapping */
    WR(0, 1, 0xFF); WR(0, 1, 0x50); WR(0, 1, 0xE8);
    CHECK(hvm.on && hvm.calls == 5, "array-mode writes: the mapping stays");
    /* CFI query, identifier, erase, lock: each unmaps */
    const uint8_t cmds[] = { 0x98, 0x90, 0x20, 0x28, 0x60, 0x40 };
    for (unsigned i = 0; i < sizeof cmds; i++) {
        (void)RD(0, 1);   /* array: mapped */
        int c0 = hvm.calls;
        WR(4096, 1, cmds[i]);
        CHECK(!hvm.on && hvm.calls == c0 + 1, "command %02Xh: unmapped", cmds[i]);
        WR(4096, 1, 0xFF);
    }
    WR(0, 1, 0x98);
    CHECK(RD(0x10, 1) == 'Q' && !hvm.on, "CFI query reads exit: QRY");
    /* reset in a command mode: array mode, mapped */
    WR(0, 1, 0x90);
    CHECK(!hvm.on, "identifier mode: unmapped");
    fw_init();
    CHECK(hvm.on && fw_flash_mapped && RD(400, 1) == 'r', "reset: mapped again, bytes kept");
    /* snapshots: the mapping follows the loaded mode */
    WR(0, 1, 0x70);
    SnapBuf sb = { 0 };
    snap_save_fwvars(&sb);
    WR(0, 1, 0xFF); (void)RD(0, 1);
    CHECK(hvm.on, "mapped before the load");
    SnapRd r = { sb.p + 12, sb.n - 12, 0, 0 };   /* past the tag and length */
    CHECK(snap_load_fwvars(&r, 1) && !hvm.on && RD(0, 1) == 0x80, "a snapshot taken in status mode loads unmapped");
    WR(0, 1, 0xFF);
    free(sb.p);
    memset(&sb, 0, sizeof sb);
    snap_save_fwvars(&sb);
    WR(0, 1, 0x90);
    CHECK(!hvm.on, "unmapped before the load");
    r = (SnapRd){ sb.p + 12, sb.n - 12, 0, 0 };
    CHECK(snap_load_fwvars(&r, 1) && hvm.on && fw_flash_mapped, "a snapshot taken in array mode loads mapped");
    free(sb.p);
    /* the guest can only change the store through commands: with the mapping
     * read-only, a plain write is a command, never data */
    uint8_t before = fw_vars[400];
    WR(400, 1, 0x00);
    CHECK(fw_vars[400] == before && hvm.on, "a write of 00h in array mode: a command (read array), the byte is untouched");
    fw_vars_save();
    free(fw_mem); fw_mem = NULL;
    reset_fw();

    /* the platform refuses: one note, every access exits, all still right */
    g_bios_vars = path("r.vars");
    fw_load(path("r.fd"));
    hvm.refuse = 1;
    fw_mem = malloc(fw_size);
    fw_init();
    CHECK(!hvm.on && fw_flash_romd_off && !fw_flash_mapped, "refused: not mapped, ROMD off");
    int c0 = hvm.calls;
    WR(100, 1, 0x70);
    CHECK(RD(100, 1) == 0x80, "refused: status by exits");
    WR(100, 1, 0xFF);
    CHECK(RD(400, 1) == 'r' && hvm.calls == c0, "refused: array by exits, no more mapping calls");
    fw_init();
    CHECK(hvm.calls == c0, "refused: a reset does not try again");
    free(fw_mem); fw_mem = NULL;
    reset_fw();
    hvm.refuse = 0;

    /* VSLOP_DEBUG=noromd: never mapped, said once, every access exits */
    dbg_noromd = 1; notes = 0;
    g_bios_vars = path("r.vars");
    fw_load(path("r.fd"));
    fw_mem = malloc(fw_size);
    c0 = hvm.calls;
    fw_init();
    CHECK(hvm.calls == c0 && !fw_flash_mapped && fw_flash_romd_off && notes == 1 && strstr(last_note, "noromd"),
          "noromd: not mapped, one note (%d calls, %d notes)", hvm.calls - c0, notes);
    WR(100, 1, 0x70); WR(100, 1, 0xFF);
    CHECK(RD(400, 1) == 'r' && hvm.calls == c0, "noromd: reads by exits, no mapping calls");
    free(fw_mem); fw_mem = NULL;
    dbg_noromd = 0;
    free(img);
    reset_fw();
}

int main(void)
{
    if (!mkdtemp(dir)) { fprintf(stderr, "cannot create a temp dir\n"); return 2; }
    test_no_option();
    test_no_option_no_store();
    test_single_image();
    test_create_at_exit();
    test_split();
    test_from_template();
    test_refusals();
    test_save_failure();
    test_hostile();
    test_romd();
    test_persistence_paths();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
