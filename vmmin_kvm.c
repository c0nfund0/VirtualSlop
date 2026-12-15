/*
 * vmmin_kvm - headless Linux/KVM test harness for vmmin's BIOS core.
 *
 * This is NOT a port of vmmin.c's window, disks, VGA mode 13h, mouse, or
 * device bus. It exists purely so the real-mode BIOS call semantics that
 * vmmin.c implements on top of WHP (INT 10h teletype output, INT 16h
 * keyboard read, the out-0xE0 trampoline trick, boot-sector loading) can be
 * exercised and regression-tested on Linux via KVM, without a Windows
 * machine. See AGENTS.md / ROADMAP.md Stage 0 for the acceptance test this
 * covers: "vmmin -fda bootdemo.img" prints a banner, echoes keys, ESC halts.
 *
 * Deliberate simplifications vs. vmmin.c:
 *   - INT 16h never blocks. vmmin.c's real keyboard driver returns a special
 *     "block" status so the guest spins in sti;hlt until a real key or timer
 *     interrupt wakes it (see irq_vec/inject in vmmin.c). A scripted headless
 *     test has no human at a keyboard, so INT 16h here always returns the
 *     next byte of -keys immediately (or ESC once the script is exhausted),
 *     and no interrupt injection, PIT, or async wake-up path is implemented.
 *   - Only INT 10h AH=0x0E (teletype) and INT 16h AH=0x00/0x10 are handled.
 *     Any other BIOS vector trap is a no-op IRET, same "unknown vector is
 *     harmless" policy as vmmin.c's bios_call() default case.
 *   - Only the first 512-byte boot sector of the image is loaded; no hard
 *     disk/CD/El Torito path.
 *
 * Build:   gcc -O2 -Wall -o vmmin_kvm vmmin_kvm.c
 * Run:     ./vmmin_kvm bootdemo.img [--keys "ABC\x1b"] [--expect "STRING"]
 * Requires /dev/kvm (kvm group membership or root, and a CPU with VT-x/AMD-V
 * exposed to this process - nested virtualization if this runs inside a VM).
 */
#define _GNU_SOURCE
#include <linux/kvm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define RAM_SIZE  (1u << 20)   /* 1 MiB: covers IVT, BDA, boot sector, VGA text buffer, BIOS stubs */
#define L8(x)  ((uint8_t)(x))
#define H8(x)  ((uint8_t)((x) >> 8))
#define SETL(x, v) ((x) = ((x) & ~0xFFULL) | (uint8_t)(v))
#define SETH(x, v) ((x) = ((x) & ~0xFF00ULL) | ((uint64_t)(uint8_t)(v) << 8))
#define SETW(x, v) ((x) = ((x) & ~0xFFFFULL) | (uint16_t)(v))

static uint8_t *ram;

static void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "vmmin_kvm: ");
    vfprintf(stderr, fmt, a);
    fprintf(stderr, "\n");
    va_end(a);
    exit(1);
}
#define CHECK(x, msg) do { if ((x) < 0) die("%s: %s", msg, strerror(errno)); } while (0)

/* -------------------------------------------------------- guest memory */
static void     wr16(uint32_t a, uint16_t v) { memcpy(ram + a, &v, 2); }
static uint8_t  rd8(uint32_t a) { return ram[a]; }
static void     wr8(uint32_t a, uint8_t v) { ram[a] = v; }

/* ------------------------------------------------------------------ video
 * Same BDA/VGA-text conventions as vmmin.c's tty_at()/scroll(): 80x25 text
 * at 0xB8000, cursor row/col in the BDA at 0x450/0x451. */
static uint16_t *vram(void) { return (uint16_t *)(ram + 0xB8000); }
static void get_cur(int *row, int *col) { *col = rd8(0x450); *row = rd8(0x451); }
static void set_cur(int row, int col) { wr8(0x450, (uint8_t)col); wr8(0x451, (uint8_t)row); }

static void scroll_up_one(void)
{
    uint16_t *v = vram();
    memmove(v, v + 80, 24 * 80 * sizeof(uint16_t));
    for (int c = 0; c < 80; c++) v[24 * 80 + c] = 0x0720;
}

static void tty(uint8_t ch)
{
    int row, col;
    get_cur(&row, &col);
    uint16_t *v = vram();
    switch (ch) {
    case 8: if (col) col--; break;
    case 10: row++; break;
    case 13: col = 0; break;
    default:
        v[row * 80 + col] = (uint16_t)(ch | (7 << 8));
        if (++col >= 80) { col = 0; row++; }
    }
    if (row >= 25) { scroll_up_one(); row = 24; }
    set_cur(row, col);
}

/* --------------------------------------------------------------- script
 * INT 16h never blocks here: it hands back the next byte of -keys, or ESC
 * once the script runs out, so the guest always makes forward progress. */
static const char *g_keys = "ABC\x1b";
static size_t g_key_pos;

static uint8_t next_key(void)
{
    if (g_keys[g_key_pos]) return (uint8_t)g_keys[g_key_pos++];
    return 0x1B;
}

/* ------------------------------------------------------------- bios_call
 * `regs`/`sregs` are the live KVM register state for this exit; mutate the
 * fields that matter (rax here) and let the trampoline's IRET return us to
 * the caller, exactly like vmmin.c's bios_call(). */
static void bios_call(int vec, struct kvm_regs *r)
{
    switch (vec) {
    case 0x10:
        if (H8(r->rax) == 0x0E) tty(L8(r->rax));
        break;
    case 0x16:
        if (H8(r->rax) == 0x00 || H8(r->rax) == 0x10) SETW(r->rax, next_key());
        break;
    default:
        break;  /* unknown vector: harmless no-op, same policy as vmmin.c */
    }
}

/* --------------------------------------------------------------- setup */
static void real_mode_seg(struct kvm_segment *s, uint16_t sel, int code)
{
    memset(s, 0, sizeof *s);
    s->selector = sel;
    s->base = (uint32_t)sel << 4;
    s->limit = 0xFFFF;
    s->type = code ? 0xB : 0x3;
    s->present = 1;
    s->s = 1;
    s->dpl = 0;
}

static void bios_init(void)
{
    /* out 0xE0,al ; iret ; sti ; hlt ; jmp $-7 ; nop -- same trampoline vmmin.c
     * uses at F000:0100+n*8: the OUT causes the I/O exit, the IRET (left
     * untouched by us) returns control to the caller afterwards. */
    static const uint8_t stub[8] = { 0xE6, 0xE0, 0xCF, 0xFB, 0xF4, 0xEB, 0xF9, 0x90 };
    for (int n = 0; n < 256; n++) {
        memcpy(ram + 0xF0000 + 0x100 + n * 8, stub, 8);
        wr16((uint32_t)n * 4, (uint16_t)(0x100 + n * 8));
        wr16((uint32_t)n * 4 + 2, 0xF000);
    }
    uint16_t *v = vram();
    for (int i = 0; i < 2000; i++) v[i] = 0x0720;
    set_cur(0, 0);
}

/* ------------------------------------------------------------------ main */
static void usage(void)
{
    fprintf(stderr,
        "usage: vmmin_kvm <floppy.img> [--keys STRING] [--expect STRING]\n"
        "  --keys STRING    bytes fed to INT 16h, in order (default \"ABC\\x1b\")\n"
        "                   supports \\n \\r \\t \\e \\xHH \\\\ escapes\n"
        "  --expect STRING  substring to look for in the final screen\n"
        "                   (default \"vmmin test OK\"); sets exit status\n");
}

static char *unescape(const char *s)
{
    char *out = malloc(strlen(s) + 1);
    char *o = out;
    for (const char *p = s; *p; p++) {
        if (*p != '\\' || !p[1]) { *o++ = *p; continue; }
        p++;
        switch (*p) {
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'e': *o++ = 0x1B; break;
        case '\\': *o++ = '\\'; break;
        case 'x':
            if (p[1] && p[2]) {
                *o++ = (char)strtol((char[]){ p[1], p[2], 0 }, NULL, 16);
                p += 2;
            }
            break;
        default: *o++ = *p; break;
        }
    }
    *o = 0;
    return out;
}

int main(int argc, char **argv)
{
    const char *img_path = NULL, *expect = "vmmin test OK";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--keys") && i + 1 < argc) g_keys = unescape(argv[++i]);
        else if (!strcmp(argv[i], "--expect") && i + 1 < argc) expect = argv[++i];
        else if (!img_path) img_path = argv[i];
        else { usage(); return 1; }
    }
    if (!img_path) { usage(); return 1; }

    FILE *f = fopen(img_path, "rb");
    if (!f) die("cannot open %s", img_path);
    uint8_t boot[512];
    if (fread(boot, 1, sizeof boot, f) != sizeof boot) die("%s is shorter than one sector", img_path);
    fclose(f);
    if (boot[510] != 0x55 || boot[511] != 0xAA)
        die("%s: missing 0x55AA boot signature at offset 510", img_path);

    int kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm_fd < 0) die("open /dev/kvm: %s (is KVM enabled and are you in the kvm group?)", strerror(errno));
    if (ioctl(kvm_fd, KVM_GET_API_VERSION, 0) != 12) die("unexpected KVM API version");

    int vm_fd = ioctl(kvm_fd, KVM_CREATE_VM, 0);
    CHECK(vm_fd, "KVM_CREATE_VM");

    ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ram == MAP_FAILED) die("mmap guest RAM: %s", strerror(errno));
    memcpy(ram + 0x7C00, boot, sizeof boot);
    bios_init();

    struct kvm_userspace_memory_region region = {
        .slot = 0, .guest_phys_addr = 0, .memory_size = RAM_SIZE, .userspace_addr = (uint64_t)ram
    };
    CHECK(ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &region), "KVM_SET_USER_MEMORY_REGION");

    int vcpu_fd = ioctl(vm_fd, KVM_CREATE_VCPU, 0);
    CHECK(vcpu_fd, "KVM_CREATE_VCPU");
    int mmap_size = ioctl(kvm_fd, KVM_GET_VCPU_MMAP_SIZE, NULL);
    CHECK(mmap_size, "KVM_GET_VCPU_MMAP_SIZE");
    struct kvm_run *run = mmap(NULL, (size_t)mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fd, 0);
    if (run == MAP_FAILED) die("mmap vcpu run struct: %s", strerror(errno));

    struct kvm_sregs sregs;
    CHECK(ioctl(vcpu_fd, KVM_GET_SREGS, &sregs), "KVM_GET_SREGS");
    real_mode_seg(&sregs.cs, 0x0000, 1);
    real_mode_seg(&sregs.ds, 0x0000, 0);
    real_mode_seg(&sregs.es, 0x0000, 0);
    real_mode_seg(&sregs.ss, 0x0000, 0);
    real_mode_seg(&sregs.fs, 0x0000, 0);
    real_mode_seg(&sregs.gs, 0x0000, 0);
    sregs.cr0 &= ~1u;  /* PE=0: real mode */
    CHECK(ioctl(vcpu_fd, KVM_SET_SREGS, &sregs), "KVM_SET_SREGS");

    struct kvm_regs regs;
    memset(&regs, 0, sizeof regs);
    regs.rip = 0x7C00;
    regs.rsp = 0x7C00;
    regs.rflags = 0x202;
    CHECK(ioctl(vcpu_fd, KVM_SET_REGS, &regs), "KVM_SET_REGS");

    for (;;) {
        CHECK(ioctl(vcpu_fd, KVM_RUN, 0), "KVM_RUN");
        if (run->exit_reason == KVM_EXIT_HLT) break;
        if (run->exit_reason != KVM_EXIT_IO) die("unhandled KVM exit reason %d", run->exit_reason);
        if (run->io.port != 0xE0 || run->io.direction != KVM_EXIT_IO_OUT || run->io.size != 1) {
            fprintf(stderr, "vmmin_kvm: ignoring unexpected I/O port 0x%X\n", run->io.port);
            continue;
        }
        CHECK(ioctl(vcpu_fd, KVM_GET_REGS, &regs), "KVM_GET_REGS");
        /* KVM already advances RIP past the 2-byte OUT before returning here,
         * so RIP points at the stub's IRET; the stub starts 2 bytes earlier. */
        uint32_t vec = ((uint32_t)regs.rip - 2 - 0x100) / 8;
        bios_call((int)vec, &regs);
        CHECK(ioctl(vcpu_fd, KVM_SET_REGS, &regs), "KVM_SET_REGS");
    }

    char screen[25][81];
    const uint16_t *v = vram();
    for (int row = 0; row < 25; row++) {
        for (int col = 0; col < 80; col++) {
            uint8_t ch = v[row * 80 + col] & 0xFF;
            screen[row][col] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : ' ';
        }
        screen[row][80] = 0;
        int end = 79;
        while (end >= 0 && screen[row][end] == ' ') end--;
        screen[row][end + 1] = 0;
    }

    printf("---- final screen ----\n");
    for (int row = 0; row < 25; row++) if (screen[row][0]) printf("%s\n", screen[row]);
    printf("-----------------------\n");

    int found = 0;
    for (int row = 0; row < 25 && !found; row++) if (strstr(screen[row], expect)) found = 1;
    printf("%s: %s\n", found ? "PASS" : "FAIL", expect);
    return found ? 0 : 1;
}
