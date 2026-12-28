/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * kernel.c - vslbench64, the benchmark OS: a small 64-bit kernel that
 * finds the machine (ACPI: MADT, FADT, HPET), sets up identity paging,
 * interrupts, the local APIC and every CPU, calibrates the TSC, runs the
 * benchmark set and prints the results block (bench64.h) on the screen
 * and on COM1.
 *
 *   paging   identity, 2 MB pages up to max(4 GB, end of RAM), at most
 *            64 GB; one 64 MB region with 4 KB pages (the TLB test);
 *            PML4 entry 1 (512 GB) left empty (the page-fault test)
 *   APIC     x2APIC when the CPU has it, else xAPIC; timer on vector 40h
 *   CPUs     from the MADT, started with INIT-SIPI-SIPI one at a time
 *   time     the TSC, calibrated against the ACPI PM timer (else the PIT);
 *            checked over the whole run against the CMOS clock's seconds
 *   output   VGA text (BIOS) or the GOP framebuffer (UEFI), and COM1
 *
 * Not here: a scheduler, user mode, any driver beyond the above. Each test
 * runs under bp_try(): an exception or the APIC-timer watchdog ends that
 * test (reported as fault/timeout) and the run goes on.
 */
#include "kernel.h"
#include "../../src/dev/font_vga16.h"

#ifndef B64_SECONDS
#define B64_SECONDS 2.0
#endif

static struct bootinfo bi;
double tsc_hz, apic_hz;
uint16_t pm_port;
uint32_t pm_mask = 0xFFFFFF;
volatile uint64_t *hpet;
uint64_t ioapic_base;
int tsc_deadline;
uint8_t *pages4k_va;
volatile int ap_idle_hlt = 1;     /* idle APs halt (spin only for ipi_rt_spin) */
static uint64_t tsc0;
static double ns_per_tick;
static const char *tsc_ref = "none";
static uint16_t pm1a_cnt, pm1b_cnt;
static uint16_t slp_typa = 0, slp_typb = 0;
static int have_s5;
static uint64_t lapic_phys = 0xFEE00000;

extern char _kernel_end[];
uint8_t bsp_stack[65536] __attribute__((aligned(16)));
extern uint8_t bsp_stack_top[];
__asm__(".globl bsp_stack_top\n.set bsp_stack_top, bsp_stack + 65536");

/* ------------------------------------------------------------ libc bits */

void *kmemset(void *d, int c, size_t n) { uint8_t *p = d; while (n--) *p++ = (uint8_t)c; return d; }
void *memset(void *d, int c, size_t n);
void *memset(void *d, int c, size_t n) { __asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory"); return d; }
void *memcpy(void *d, const void *s, size_t n);
void *memcpy(void *d, const void *s, size_t n) { void *r = d; __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory"); return r; }
void *memmove(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n)
{
    uint8_t *a = d; const uint8_t *b = s;
    if (a < b) while (n--) *a++ = *b++;
    else { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}
static int kmemcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return x[i] - y[i];
    return 0;
}

/* ------------------------------------------------------------ serial */

static int com1;
static void serial_init(void)
{
    outb(0x3FF, 0x5A);
    if (inb(0x3FF) != 0x5A) return;          /* no UART at 3F8h */
    outb(0x3F9, 0x00);                       /* no interrupts */
    outb(0x3FB, 0x80);                       /* 115200 8N1 */
    outb(0x3F8, 0x01);
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x03);
    outb(0x3FA, 0x07);                       /* FIFO on, cleared */
    outb(0x3FC, 0x03);
    com1 = 1;
}
static void serial_putc(char c)
{
    if (!com1) return;
    for (int i = 0; i < 200000 && !(inb(0x3FD) & 0x20); i++) cpu_relax();
    outb(0x3F8, (uint8_t)c);
}

/* ------------------------------------------------------------ screen */

#define MAXCOLS 160
#define MAXROWS 64
static int cols = 80, rows = 25, cx, cy;
static char shadow[MAXROWS][MAXCOLS];
static volatile uint16_t *vga = (volatile uint16_t *)0xB8000;
static int use_fb;

static void fb_glyph(int x, int y, unsigned char c)
{
    uint8_t *fb = (uint8_t *)(uintptr_t)bi.fb_base;
    for (int r = 0; r < 16; r++) {
        uint32_t *px = (uint32_t *)(fb + (uint64_t)(y * 16 + r) * bi.fb_pitch + (uint64_t)x * 8 * 4);
        uint8_t bits = font_vga16[c][r];
        for (int b = 0; b < 8; b++) px[b] = (bits & (0x80 >> b)) ? 0x00D0D0D0 : 0;
    }
}

static void scr_put(int x, int y, char c)
{
    shadow[y][x] = c;
    if (use_fb) fb_glyph(x, y, (unsigned char)c);
    else vga[y * 80 + x] = (uint16_t)(0x0700 | (uint8_t)c);
}

static void scr_clear(void)
{
    for (int y = 0; y < rows; y++) for (int x = 0; x < cols; x++) scr_put(x, y, ' ');
    cx = cy = 0;
}

static void scr_scroll(void)
{
    for (int y = 1; y < rows; y++)
        for (int x = 0; x < cols; x++)
            if (shadow[y - 1][x] != shadow[y][x]) scr_put(x, y - 1, shadow[y][x]);
    for (int x = 0; x < cols; x++) if (shadow[rows - 1][x] != ' ') scr_put(x, rows - 1, ' ');
}

static void scr_putc(char c)
{
    if (c == '\n') { cx = 0; if (++cy >= rows) { scr_scroll(); cy = rows - 1; } return; }
    if (c == '\r') { cx = 0; return; }
    if (cx >= cols) scr_putc('\n');
    scr_put(cx++, cy, c);
}

static void scr_init(void)
{
    if (bi.fb_base && bi.fb_bpp == 32 && bi.fb_w >= 640 && bi.fb_h >= 400) {
        use_fb = 1;
        cols = (int)(bi.fb_w / 8); rows = (int)(bi.fb_h / 16);
        if (cols > MAXCOLS) cols = MAXCOLS;
        if (rows > MAXROWS) rows = MAXROWS;
    } else if (bi.type == 2) {
        rows = 0;                                /* UEFI without a usable framebuffer */
        return;
    }
    for (int y = 0; y < rows; y++) for (int x = 0; x < cols; x++) shadow[y][x] = 0;
    scr_clear();
    if (!use_fb) { outb(0x3D4, 0x0A); outb(0x3D5, 0x20); }   /* hide the cursor */
}

enum { OUT_SCREEN = 1, OUT_SERIAL = 2 };
static int out_mask = OUT_SCREEN | OUT_SERIAL;

void bp_out(const char *s)
{
    for (; *s; s++) {
        if (out_mask & OUT_SERIAL) { if (*s == '\n') serial_putc('\r'); serial_putc(*s); }
        if ((out_mask & OUT_SCREEN) && rows) scr_putc(*s);
    }
}

void kprintf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    b_vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    bp_out(buf);
}

static void halt_forever(void) { for (;;) __asm__ volatile("cli; hlt"); }

void panic_frame(const struct frame *f)
{
    guard_active = 0;
    out_mask = OUT_SCREEN | OUT_SERIAL;
    uint64_t cr2;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
    kprintf("\nPANIC: exception %llu err %llx rip %llx cr2 %llx rsp %llx\n",
            (unsigned long long)f->vec, (unsigned long long)f->err, (unsigned long long)f->rip,
            (unsigned long long)cr2, (unsigned long long)f->rsp);
    kprintf("VSLBENCH64 v%s panic exception %llu rip %llx\n", B64_VERSION,
            (unsigned long long)f->vec, (unsigned long long)f->rip);
    halt_forever();
    __builtin_unreachable();
}

static void die(const char *why)
{
    out_mask = OUT_SCREEN | OUT_SERIAL;
    kprintf("\nvslbench64 stopped: %s\nVSLBENCH64 v%s panic %s\n", why, B64_VERSION, why);
    halt_forever();
}

/* ------------------------------------------------------------ CPU setup */

static uint64_t gdt[3] = { 0, 0x00AF9A000000FFFFULL, 0x00CF92000000FFFFULL };
static struct __attribute__((packed)) { uint16_t lim; uint64_t base; } gdtr, idtr;
static struct __attribute__((packed)) { uint16_t lo, sel; uint8_t ist, type; uint16_t mid; uint32_t hi, zero; } idt[256];

static void idt_init(void)
{
    for (int i = 0; i < 256; i++) {
        uint64_t a = isr_table[i];
        idt[i].lo = (uint16_t)a; idt[i].sel = 0x08; idt[i].ist = 0; idt[i].type = 0x8E;
        idt[i].mid = (uint16_t)(a >> 16); idt[i].hi = (uint32_t)(a >> 32); idt[i].zero = 0;
    }
    idtr.lim = sizeof idt - 1; idtr.base = (uint64_t)(uintptr_t)idt;
}

/* per CPU: GDT, IDT, FPU/SSE, AVX state */
static void cpu_setup(void)
{
    gdtr.lim = sizeof gdt - 1; gdtr.base = (uint64_t)(uintptr_t)gdt;
    gdt_load(&gdtr);
    __asm__ volatile("lidt %0" : : "m"(idtr));
    uint64_t cr0, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ULL << 2) | (1ULL << 3) | (1ULL << 29) | (1ULL << 30));   /* EM, TS, NW, CD off */
    cr0 |= (1ULL << 1) | (1ULL << 5) | (1ULL << 16);                     /* MP, NE, WP */
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 9) | (1ULL << 10);                                   /* OSFXSR, OSXMMEXCPT */
    uint32_t r[4];
    b_cpuid(1, 0, r);
    if ((r[2] >> 26) & 1) cr4 |= 1ULL << 18;                             /* OSXSAVE */
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
    if ((r[2] >> 26) & 1) {
        uint32_t x = 3;                                                  /* x87, SSE */
        if ((r[2] >> 28) & 1) x |= 4;                                    /* AVX */
        __asm__ volatile("xsetbv" : : "c"(0), "a"(x), "d"(0));
    }
    __asm__ volatile("fninit");
    uint32_t mxcsr = 0x1F80;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
}

/* ------------------------------------------------------------ ACPI */

static int sum_ok(const uint8_t *p, uint32_t n) { uint8_t s = 0; while (n--) s += *p++; return s == 0; }
static uint64_t map_limit = 4ULL << 30;   /* what the identity map covers */

static const uint8_t *acpi_ptr(uint64_t a, uint32_t need)
{
    if (!a || a + need > map_limit || a + need < a) return 0;
    return (const uint8_t *)(uintptr_t)a;
}

static uint64_t rsdp_find(void)
{
    if (bi.rsdp) return bi.rsdp;
    /* the BIOS data area's EBDA segment at 0x40E; the address goes through an
     * empty asm so newer GCC (-Warray-bounds on constant low addresses) does
     * not treat it as a null-page object of size 0 */
    uintptr_t bda = 0x40E;
    __asm__("" : "+r"(bda));
    uint64_t ebda = (uint64_t)(*(volatile uint16_t *)bda) << 4;
    if (ebda >= 0x80000 && ebda < 0xA0000)
        for (uint64_t a = ebda; a < ebda + 1024; a += 16)
            if (!kmemcmp((void *)(uintptr_t)a, "RSD PTR ", 8) && sum_ok((void *)(uintptr_t)a, 20)) return a;
    for (uint64_t a = 0xE0000; a < 0x100000; a += 16)
        if (!kmemcmp((void *)(uintptr_t)a, "RSD PTR ", 8) && sum_ok((void *)(uintptr_t)a, 20)) return a;
    return 0;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static const uint8_t *acpi_table(uint64_t a)
{
    const uint8_t *h = acpi_ptr(a, 36);
    if (!h) return 0;
    uint32_t len = rd32(h + 4);
    if (len < 36 || len > (1u << 20) || !acpi_ptr(a, len)) return 0;
    return h;
}

/* \_S5's sleep type from the DSDT's AML: Name(_S5_, Package(){a, b, ...}) */
static void s5_parse(const uint8_t *d)
{
    uint32_t len = rd32(d + 4);
    for (uint32_t i = 36; i + 12 < len; i++) {
        if (kmemcmp(d + i, "_S5_", 4) || d[i + 4] != 0x12) continue;
        uint32_t j = i + 5;
        j += 1 + ((d[j] >> 6) & 3);                      /* PkgLength */
        j++;                                             /* NumElements */
        uint16_t v[2];
        for (int k = 0; k < 2; k++) {
            if (d[j] == 0x0A) { v[k] = d[j + 1]; j += 2; }   /* BytePrefix */
            else if (d[j] == 0x00 || d[j] == 0x01) { v[k] = d[j]; j++; }
            else if (d[j] == 0xFF) { v[k] = 0xFF; j++; }
            else return;
        }
        slp_typa = v[0] & 7; slp_typb = v[1] & 7; have_s5 = 1;
        return;
    }
}

static void acpi_scan(void)
{
    uint64_t ra = rsdp_find();
    const uint8_t *rsdp = acpi_ptr(ra, 36);
    if (!rsdp) { kprintf("ACPI: no RSDP (one CPU, no PM timer)\n"); return; }
    int x = rsdp[15] >= 2 && rd64(rsdp + 24);
    const uint8_t *sdt = acpi_table(x ? rd64(rsdp + 24) : rd32(rsdp + 16));
    if (!sdt) { kprintf("ACPI: bad RSDT/XSDT\n"); return; }
    uint32_t n = (rd32(sdt + 4) - 36) / (x ? 8 : 4);
    for (uint32_t i = 0; i < n && i < 256; i++) {
        const uint8_t *t = acpi_table(x ? rd64(sdt + 36 + 8 * i) : rd32(sdt + 36 + 4 * i));
        if (!t) continue;
        uint32_t len = rd32(t + 4);
        if (!kmemcmp(t, "APIC", 4) && len >= 44) {
            lapic_phys = rd32(t + 36);
            for (uint32_t o = 44; o + 2 <= len; ) {
                uint8_t ty = t[o], l = t[o + 1];
                if (l < 2 || o + l > len) break;
                if (ty == 0 && l >= 8 && (rd32(t + o + 4) & 3) && ncpu_found < B64_MAXCPU)
                    cpu_apic[ncpu_found++] = t[o + 3];
                else if (ty == 9 && l >= 16 && (rd32(t + o + 8) & 3) && ncpu_found < B64_MAXCPU)
                    cpu_apic[ncpu_found++] = rd32(t + o + 4);
                else if (ty == 1 && l >= 12 && !ioapic_base) ioapic_base = rd32(t + o + 4);
                else if (ty == 5 && l >= 12) lapic_phys = rd64(t + o + 4);
                o += l;
            }
        } else if (!kmemcmp(t, "FACP", 4) && len >= 116) {
            pm1a_cnt = (uint16_t)rd32(t + 64);
            pm1b_cnt = (uint16_t)rd32(t + 68);
            pm_port = (uint16_t)rd32(t + 76);
            if (t[91] < 4) pm_port = 0;                                  /* PM_TMR_LEN */
            if ((rd32(t + 112) >> 8) & 1) pm_mask = 0xFFFFFFFF;          /* TMR_VAL_EXT */
            if (!pm_port && len >= 220 && t[208] == 1) pm_port = (uint16_t)rd64(t + 212);
            uint64_t dsdt = rd32(t + 40);
            if (len >= 148 && rd64(t + 140)) dsdt = rd64(t + 140);
            const uint8_t *d = acpi_table(dsdt);
            if (d) s5_parse(d);
        } else if (!kmemcmp(t, "HPET", 4) && len >= 56 && t[40] == 0) {
            uint64_t a = rd64(t + 44);
            if (a && a < map_limit) hpet = (volatile uint64_t *)(uintptr_t)a;
        }
    }
}

/* ------------------------------------------------------------ paging */

static uint64_t pml4[512] __attribute__((aligned(4096)));
static uint64_t pdpt[512] __attribute__((aligned(4096)));
static uint64_t pd[64][512] __attribute__((aligned(4096)));
static uint64_t pt4k[32][512] __attribute__((aligned(4096)));
#define P4K_BYTES (64ULL << 20)

static uint64_t arena_lo, arena_hi, arena_cur, p4k_cur;

static void paging_init(void)
{
    uint64_t top = 4ULL << 30;
    for (uint32_t i = 0; i < bi.nmem; i++) {
        uint64_t e = bi.mem[i].base + bi.mem[i].len;
        if (bi.mem[i].type == 1 && e > top) top = e;
    }
    if (bi.fb_base && bi.fb_base + (uint64_t)bi.fb_pitch * bi.fb_h > top) top = bi.fb_base + (uint64_t)bi.fb_pitch * bi.fb_h;
    uint64_t gb = (top + (1ULL << 30) - 1) >> 30;
    if (gb > 64) gb = 64;
    map_limit = gb << 30;
    for (uint64_t g = 0; g < gb; g++) {
        for (uint64_t j = 0; j < 512; j++) {
            uint64_t a = (g << 30) | (j << 21);
            uint64_t f = 0x83;                                  /* present, writable, 2 MB */
            if (a >= 0xFEC00000ULL && a < 0xFF000000ULL) f |= 0x18;  /* APICs, HPET: uncached */
            pd[g][j] = a | f;
        }
        pdpt[g] = (uint64_t)(uintptr_t)pd[g] | 3;
    }
    pml4[0] = (uint64_t)(uintptr_t)pdpt | 3;
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint64_t)(uintptr_t)pml4) : "memory");
}

/* the largest usable range above the kernel: the test memory */
static void arena_init(void)
{
    uint64_t kend = ((uint64_t)(uintptr_t)_kernel_end + 0x1FFFFF) & ~0x1FFFFFULL;
    uint64_t best_lo = 0, best_hi = 0;
    for (uint32_t i = 0; i < bi.nmem; i++) {
        if (bi.mem[i].type != 1) continue;
        uint64_t lo = bi.mem[i].base, hi = lo + bi.mem[i].len;
        if (hi > map_limit) hi = map_limit;
        if (lo < kend) lo = kend;
        lo = (lo + 0x1FFFFF) & ~0x1FFFFFULL;
        hi &= ~0x1FFFFFULL;
        if (hi > lo && hi - lo > best_hi - best_lo) { best_lo = lo; best_hi = hi; }
    }
    arena_lo = best_lo; arena_hi = best_hi;
    if (arena_hi - arena_lo >= P4K_BYTES + (64ULL << 20)) {
        uint64_t r = arena_lo;
        for (uint64_t k = 0; k < 32; k++) {
            uint64_t base = r + (k << 21);
            for (uint64_t j = 0; j < 512; j++) pt4k[k][j] = (base + (j << 12)) | 3;
            pd[base >> 30][(base >> 21) & 511] = (uint64_t)(uintptr_t)pt4k[k] | 3;
        }
        __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
        pages4k_va = (uint8_t *)(uintptr_t)r;
        arena_lo += P4K_BYTES;
    }
    arena_cur = arena_lo;
}

void *bp_mem(uint64_t bytes, int pages4k)
{
    bytes = (bytes + 4095) & ~4095ULL;
    if (pages4k) {
        if (!pages4k_va || p4k_cur + bytes > P4K_BYTES) return 0;
        void *p = pages4k_va + p4k_cur;
        p4k_cur += bytes;
        return p;
    }
    if (bytes > arena_hi - arena_cur) return 0;
    void *p = (void *)(uintptr_t)arena_cur;
    arena_cur += bytes;
    return p;
}
void bp_mem_reset(void) { arena_cur = arena_lo; p4k_cur = 0; }

void *kalloc_keep(uint64_t bytes)
{
    bytes = (bytes + 4095) & ~4095ULL;
    if (arena_hi - arena_lo < bytes + (256ULL << 20)) return 0;   /* the tests keep 256 MB */
    arena_hi -= bytes;
    if (arena_cur > arena_hi) arena_cur = arena_hi;
    return kmemset((void *)(uintptr_t)arena_hi, 0, bytes);
}

/* device memory: uncached (PCD|PWT); beyond the identity map in a 1 GB
 * window at PML4 entry 2 (entry 1 stays empty for the page-fault test) */
static uint64_t mmio_pdpt[512] __attribute__((aligned(4096)));
static uint64_t mmio_pd[512] __attribute__((aligned(4096)));
static unsigned mmio_used;
#define MMIO_WIN (2ULL << 39)

void *mmio_map(uint64_t phys, uint64_t len)
{
    if (!len || len > (256ULL << 20) || phys >= (1ULL << 46)) return 0;
    uint64_t lo = phys & ~0x1FFFFFULL, hi = (phys + len + 0x1FFFFF) & ~0x1FFFFFULL;
    void *r;
#ifndef B64_TEST_MMIO_WINDOW            /* a test build maps every device through the window */
    if (hi <= map_limit) {
#else
    if (0) {
#endif
        for (uint64_t a = lo; a < hi; a += 0x200000) {
            uint64_t *e = &pd[a >> 30][(a >> 21) & 511];
            if (*e & 0x80) *e |= 0x18;
        }
        r = (void *)(uintptr_t)phys;
    } else {
        uint64_t n = (hi - lo) >> 21;
        if (n > 512 - mmio_used) return 0;
        mmio_pdpt[0] = (uint64_t)(uintptr_t)mmio_pd | 3;
        pml4[2] = (uint64_t)(uintptr_t)mmio_pdpt | 3;
        for (uint64_t i = 0; i < n; i++) mmio_pd[mmio_used + i] = (lo + (i << 21)) | 0x9B;   /* 2 MB, uncached */
        r = (void *)(uintptr_t)(MMIO_WIN + ((uint64_t)mmio_used << 21) + (phys - lo));
        mmio_used += (unsigned)n;
    }
    __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    return r;
}
int bp_mem_bigpages(void) { return 1; }

/* ------------------------------------------------------------ time */

uint64_t bp_ns(void) { return (uint64_t)((double)(rdtsc() - tsc0) * ns_per_tick); }

static uint32_t pm_read(void) { return inl(pm_port) & pm_mask; }

/* TSC ticks over `ms` of the PM timer (else the PIT's channel 2) */
static double tsc_measure(int ms)
{
    if (pm_port) {
        uint32_t want = (uint32_t)(3579545ULL * (uint64_t)ms / 1000), p0 = pm_read(), p1;
        uint64_t t0 = rdtsc(), t1, lim = t0 + 30000000000ULL;   /* a timer that never ticks */
        do { p1 = pm_read(); t1 = rdtsc(); } while (((p1 - p0) & pm_mask) < want && t1 < lim);
        if (t1 >= lim) return 0;
        return (double)(t1 - t0) * 3579545.0 / (double)((p1 - p0) & pm_mask);
    }
    uint32_t cnt = (uint32_t)(1193182ULL * (uint64_t)ms / 1000);
    if (cnt > 0xFFFF) cnt = 0xFFFF;
    outb(0x61, (uint8_t)((inb(0x61) & ~0x02) | 0x01));   /* gate on, speaker off */
    outb(0x43, 0xB0);                                     /* ch2, lo/hi, mode 0 */
    outb(0x42, (uint8_t)cnt); outb(0x42, (uint8_t)(cnt >> 8));
    uint64_t t0 = rdtsc(), t1;
    uint64_t lim = t0 + 20000000000ULL;
    while (!(inb(0x61) & 0x20)) if (rdtsc() > lim) return 0;
    t1 = rdtsc();
    return (double)(t1 - t0) * 1193182.0 / (double)cnt;
}

static void tsc_calibrate(void)
{
    double v[3];
    tsc_ref = pm_port ? "acpi-pm-timer" : "pit";
    for (int i = 0; i < 3; i++) v[i] = tsc_measure(pm_port ? 100 : 50);
    if (pm_port && (v[0] == 0 || v[1] == 0 || v[2] == 0)) {
        kprintf("the ACPI PM timer does not tick: calibrating with the PIT\n");
        pm_port = 0;
        tsc_ref = "pit";
        for (int i = 0; i < 3; i++) v[i] = tsc_measure(50);
    }
    /* median of three */
    double a = v[0], b = v[1], c = v[2], m = a > b ? (b > c ? b : (a > c ? c : a)) : (a > c ? a : (b > c ? c : b));
    if (m < 1e8) die("could not calibrate the TSC");
    tsc_hz = m;
    ns_per_tick = 1e9 / tsc_hz;
    tsc0 = rdtsc();
}

void delay_us(uint64_t us)
{
    uint64_t e = rdtsc() + (uint64_t)((double)us * tsc_hz / 1e6);
    while (rdtsc() < e) cpu_relax();
}

/* CMOS clock: the TSC at the next change of the seconds, and the time of day */
static uint8_t cmos(uint8_t r) { outb(0x70, r); return inb(0x71); }
static int rtc_sec(void)
{
    uint8_t s = cmos(0), m = cmos(2), h = cmos(4), b = cmos(0x0B);
    if (!(b & 4)) { s = (uint8_t)((s >> 4) * 10 + (s & 15)); m = (uint8_t)((m >> 4) * 10 + (m & 15));
                    h = (uint8_t)(((h & 0x70) >> 4) * 10 + (h & 15)) | (h & 0x80); }
    if (!(b & 2) && (h & 0x80)) h = (uint8_t)(((h & 0x7F) % 12) + 12);
    else if (!(b & 2) && (h & 0x7F) == 12) h = 0;
    return (h & 0x7F) * 3600 + m * 60 + s;
}
static int rtc_edge(uint64_t *tsc)
{
    int s0 = cmos(0);
    uint64_t lim = rdtsc() + (uint64_t)(tsc_hz * 2.5);
    while (cmos(0) == s0) if (rdtsc() > lim) return -1;
    *tsc = rdtsc();
    return rtc_sec();
}

/* ------------------------------------------------------------ APIC */

static void apic_enable_this(void)
{
    uint64_t base = rdmsr(0x1B);
    if (!(base & (1ULL << 11))) wrmsr(0x1B, base |= 1ULL << 11);       /* xAPIC first, */
    if (apic_x2 && !(base & (1ULL << 10))) wrmsr(0x1B, base | 1ULL << 10);   /* then x2APIC */
    apic_wr(0x80, 0);                        /* TPR */
    apic_wr(0x320, 0x10000 | V_TIMER);       /* timer masked */
    apic_wr(0xF0, 0x100 | V_SPUR);           /* enabled, spurious vector */
}

static void pic_off(void)
{
    outb(0x20, 0x11); outb(0xA0, 0x11);      /* remap to 20h/28h, then mask */
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 4); outb(0xA1, 2);
    outb(0x21, 1); outb(0xA1, 1);
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
}

static void apic_timer_calibrate(void)
{
    apic_wr(0x3E0, 0xB);                     /* divide by 1 */
    apic_wr(0x320, 0x10000 | V_TIMER);
    apic_wr(0x380, 0xFFFFFFFF);
    uint64_t t0 = rdtsc();
    delay_us(20000);
    uint32_t left = apic_rd(0x390);
    uint64_t t1 = rdtsc();
    apic_wr(0x380, 0);
    apic_hz = (double)(0xFFFFFFFFu - left) * tsc_hz / (double)(t1 - t0);
}

/* the watchdog: one-shot at divide 128 */
static void watchdog_arm(double s)
{
    double c = s * apic_hz / 128;
    if (c > 4e9) c = 4e9;
    if (c < 1) c = 1;
    timer_mode = TM_WATCHDOG;
    apic_wr(0x3E0, 0xA);
    apic_wr(0x320, V_TIMER);
    apic_wr(0x380, (uint32_t)c);
}
static void watchdog_off(void)
{
    apic_wr(0x380, 0);
    apic_wr(0x320, 0x10000 | V_TIMER);
    timer_mode = TM_OFF;
}

/* ------------------------------------------------------------ SMP */

struct apjob {
    volatile uint64_t seq, done;
    void (*fn)(int, void *);
    void *arg;
    int idx;
    volatile int ready;
};
static struct apjob jobs[B64_MAXCPU];
static volatile int ap_started[B64_MAXCPU];
static volatile int par_go;
static int run_cpu[B64_MAXCPU], nrun = 1;    /* CPUs usable for jobs: index into cpu_apic */
static uint8_t ap_stacks[B64_MAXCPU][16384] __attribute__((aligned(16)));
static volatile int ap_booting = -1;

void ap_main(void);
void ap_main(void)
{
    cpu_setup();
    apic_enable_this();
    int me = ap_booting;
    ap_started[me] = 1;
    sti();
    struct apjob *j = &jobs[me];
    for (;;) {
        if (j->seq != j->done) {
            j->ready = 1;
            while (!par_go) cpu_relax();
            j->fn(j->idx, j->arg);
            j->ready = 0;
            __atomic_store_n(&j->done, j->seq, __ATOMIC_SEQ_CST);
            continue;
        }
        if (ap_idle_hlt) {                   /* no wake-up lost between the check and HLT */
            cli();
            if (j->seq == j->done && ap_idle_hlt) __asm__ volatile("sti; hlt" ::: "memory");
            else sti();
        } else cpu_relax();
    }
}

static void smp_start(void)
{
    uint32_t me = apic_id();
    /* the BSP first in the list */
    for (int i = 0; i < ncpu_found; i++)
        if (cpu_apic[i] == me && i) { cpu_apic[i] = cpu_apic[0]; cpu_apic[0] = me; break; }
    if (!ncpu_found) { cpu_apic[0] = me; ncpu_found = 1; }
    run_cpu[0] = 0;
    if (ncpu_found < 2) return;
    if (!bi.tramp || bi.tramp >= 0x100000 || (bi.tramp & 0xFFF)) { kprintf("SMP: no trampoline page\n"); return; }
    uint8_t *t = (uint8_t *)(uintptr_t)bi.tramp;
    memcpy(t, tramp_start, (size_t)(tramp_end - tramp_start));
    *(uint64_t *)(t + (tramp_cr3 - tramp_start)) = (uint64_t)(uintptr_t)pml4;
    *(uint64_t *)(t + (tramp_entry - tramp_start)) = (uint64_t)(uintptr_t)ap_entry64;
    for (int i = 1; i < ncpu_found; i++) {
        *(uint64_t *)(t + (tramp_stack - tramp_start)) = (uint64_t)(uintptr_t)(ap_stacks[i] + sizeof ap_stacks[i]);
        ap_booting = i;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t d = cpu_apic[i];
        apic_icr(d, 0x4500);                             /* INIT */
        delay_us(10000);
        apic_icr(d, 0x4600 | (bi.tramp >> 12));          /* SIPI */
        uint64_t lim = rdtsc() + (uint64_t)(tsc_hz * 0.01);
        while (!ap_started[i] && rdtsc() < lim) cpu_relax();
        if (!ap_started[i]) {
            apic_icr(d, 0x4600 | (bi.tramp >> 12));      /* second SIPI */
            lim = rdtsc() + (uint64_t)(tsc_hz * 0.5);
            while (!ap_started[i] && rdtsc() < lim) cpu_relax();
        }
        if (ap_started[i]) run_cpu[nrun++] = i;
        else kprintf("SMP: CPU %d (APIC id %u) did not start\n", i, cpu_apic[i]);
    }
    ap_booting = -1;
}

int ap_count(void) { return nrun - 1; }
void ap_wake_all(void)
{
    for (int i = 1; i < nrun; i++) apic_icr(cpu_apic[run_cpu[i]], V_WAKE);
}
int bp_ncpu(void) { return nrun; }

int bp_parallel(int n, void (*fn)(int, void *), void *arg)
{
    if (n < 1 || n > nrun) return -1;
    par_go = 0;
    for (int i = 1; i < n; i++) {
        struct apjob *j = &jobs[run_cpu[i]];
        j->fn = fn; j->arg = arg; j->idx = i;
        __atomic_store_n(&j->seq, j->seq + 1, __ATOMIC_SEQ_CST);
        apic_icr(cpu_apic[run_cpu[i]], V_WAKE);           /* in case it halted */
    }
    uint64_t lim = rdtsc() + (uint64_t)tsc_hz;           /* all ready within a second */
    for (int i = 1; i < n; i++)
        while (!jobs[run_cpu[i]].ready && jobs[run_cpu[i]].seq != jobs[run_cpu[i]].done)
            if (rdtsc() > lim) break;
    par_go = 1;
    fn(0, arg);
    lim = rdtsc() + (uint64_t)(tsc_hz * (b_seconds * 20 + 10));
    int bad = 0;
    for (int i = 1; i < n; i++) {
        struct apjob *j = &jobs[run_cpu[i]];
        while (j->done != j->seq && rdtsc() < lim && !ap_fault[run_cpu[i]]) cpu_relax();
        if (j->done != j->seq) bad = 1;
    }
    par_go = 0;
    if (bad) {                                            /* drop CPUs that hung or faulted */
        int k = 1;
        for (int i = 1; i < nrun; i++)
            if (jobs[run_cpu[i]].done == jobs[run_cpu[i]].seq && !ap_fault[run_cpu[i]]) run_cpu[k++] = run_cpu[i];
        nrun = k;
        return -1;
    }
    return 0;
}

/* the first AP, for the IPI tests (-1: none) */
int ap_first(void);
int ap_first(void) { return nrun > 1 ? (int)cpu_apic[run_cpu[1]] : -1; }

/* ------------------------------------------------------------ bp_try */

int bp_try(void (*t)(void *), void *arg, double max_s, char *why, size_t whyn)
{
    if (k_setjmp(guard_jb)) {
        watchdog_off();
        sti();
        for (size_t i = 0; i < whyn; i++) { why[i] = guard_why[i]; if (!why[i]) break; }
        why[whyn - 1] = 0;
        ap_idle_hlt = 1;
        ap_wake_all();
        cpu_setup();                                   /* FPU state as new */
        return -1;
    }
    guard_active = 1;
    watchdog_arm(max_s);
    t(arg);
    guard_active = 0;
    watchdog_off();
    return 0;
}

/* ------------------------------------------------------------ power */

static void acpi_off(void)
{
    if (!pm1a_cnt) return;
    outw(pm1a_cnt, (uint16_t)((slp_typa << 10) | (1 << 13)));
    if (pm1b_cnt) outw(pm1b_cnt, (uint16_t)((slp_typb << 10) | (1 << 13)));
    delay_us(500000);
}

/* after the run: S powers off, R resets (PS/2 keyboard, if there is one) */
static void wait_keys(void)
{
    kprintf("\nDone. S = power off, R = restart (PS/2 keyboard); results also on COM1.\n");
    for (;;) {
        if (inb(0x64) & 1) {
            uint8_t sc = inb(0x60);
            if (sc == 0x1F) { acpi_off(); kprintf("ACPI power off did not work\n"); }
            if (sc == 0x13) { outb(0xCF9, 0x06); outb(0x64, 0xFE); }
        }
        delay_us(20000);
    }
}

/* ------------------------------------------------------------ main */

static void summary(void)
{
    if (!rows) return;
    out_mask = OUT_SCREEN;
    scr_clear();
    char t[96];
    int n = b_nresults(), colw = 44, ncol = cols / colw;
    if (ncol < 1) ncol = 1;
    int per = (n + ncol - 1) / ncol;
    if (per > rows - 3) per = rows - 3;
    kprintf("vslbench64 v%s results (lower ns / higher /s is better)\n", B64_VERSION);
    for (int r = 0; r < per; r++) {
        cx = 0; cy = r + 1;
        for (int c = 0; c < ncol; c++) {
            int i = c * per + r;
            if (i >= n || b_result_text(i, t, sizeof t)) continue;
            cx = c * colw;
            for (int k = 0; k < colw - 1 && t[k]; k++) scr_putc(t[k]);
        }
    }
    cx = 0; cy = per + 1;
    out_mask = OUT_SCREEN | OUT_SERIAL;
}

void kmain(struct bootinfo *in);
void kmain(struct bootinfo *in)
{
    if (in->magic != BI_MAGIC) halt_forever();
    memcpy(&bi, in, sizeof bi);
    if (bi.nmem > BI_MAXMEM) bi.nmem = BI_MAXMEM;
    serial_init();
    scr_init();
    kprintf("vslbench64 v%s - %s boot\n", B64_VERSION, bi.type == 2 ? "UEFI" : "BIOS");
    idt_init();
    cpu_setup();
    pic_off();
    acpi_scan();
    paging_init();
    arena_init();
    kprintf("memory: %llu MB for tests%s\n", (unsigned long long)((arena_hi - arena_lo) >> 20),
            pages4k_va ? ", 64 MB with 4 KB pages" : "");

    uint32_t r[4];
    b_cpuid(1, 0, r);
    apic_x2 = (r[2] >> 21) & 1;
    tsc_deadline = (r[2] >> 24) & 1;
    if (!apic_x2) apic_mmio = (volatile uint32_t *)(uintptr_t)lapic_phys;
    tsc_calibrate();
    apic_enable_this();
    apic_timer_calibrate();
    if (hpet) hpet[2] |= 1;                               /* main counter on */
    sti();
    b_seconds = B64_SECONDS;

    uint64_t rtc_t0 = 0, rtc_t1 = 0;
    int rtc0 = rtc_edge(&rtc_t0);
    smp_start();

    char cpu[64], hv[16];
    b_cpu_name(cpu, sizeof cpu);
    b_hv_vendor(hv, sizeof hv);
    kprintf("CPU: %s, %d of %d started, TSC %.1f MHz (%s), %s, APIC timer %.1f MHz\n", cpu, nrun, ncpu_found,
            tsc_hz / 1e6, tsc_ref, apic_x2 ? "x2APIC" : "xAPIC", apic_hz / 1e6);
    kprintf("hypervisor bit %d, leaf 40000000h \"%s\"; PM timer %s, HPET %s, IOAPIC %s\n", b_hv_bit(), hv,
            pm_port ? "yes" : "no", hpet ? "yes" : "no", ioapic_base ? "yes" : "no");

#ifdef B64_MONITOR
    run_lost_monitor();
#endif
    b_run_common();
    run_vm_tests();
    b_run_smp();
    run_net_tests();
    run_gpu_tests();
    run_disk_tests();

    int rtc1 = rtc0 >= 0 ? rtc_edge(&rtc_t1) : -1;
    double drift = 0, span = 0;
    if (rtc0 >= 0 && rtc1 >= 0) {
        span = (double)((rtc1 - rtc0 + 86400) % 86400);
        drift = ((double)(rtc_t1 - rtc_t0) / tsc_hz - span) * 1000;
    }

    b_env("where", "vm-or-metal");
    b_env("boot", "%s", bi.type == 2 ? "uefi" : "bios");
    b_env("cpus", "%d", nrun);
    b_env("cpus_found", "%d", ncpu_found);
    b_env("cpu", "%s", cpu);
    uint32_t lb, le;
    b_cpuid_max(&lb, &le);
    b_env("cpuid_max", "%x %x", lb, le);
    b_env("hv_bit", "%d", b_hv_bit());
    b_env("hv_vendor", "%s", hv);
    b_env("tsc_mhz", "%.3f", tsc_hz / 1e6);
    b_env("tsc_ref", "%s", tsc_ref);
    b_env("apic", "%s", apic_x2 ? "x2apic" : "xapic");
    b_env("apic_timer_mhz", "%.3f", apic_hz / 1e6);
    b_env("tsc_deadline", "%d", tsc_deadline);
    b_env("hpet", "%d", hpet ? 1 : 0);
    b_env("mem_mb", "%llu", (unsigned long long)((arena_hi - arena_lo + P4K_BYTES) >> 20));
    b_env("pages", "2m");
    b_env("seconds", "%.2f", b_seconds);
    if (rtc0 >= 0 && rtc1 >= 0) b_env("clock_check", "tsc-vs-cmos %.1f ms over %.0f s", drift, span);
    else b_env("clock_check", "n/a");

    out_mask = OUT_SERIAL;
    bp_out("\n");
    b_block();
    out_mask = OUT_SCREEN | OUT_SERIAL;
    summary();
    if (rtc0 >= 0 && rtc1 >= 0)
        kprintf("Clocks: TSC vs CMOS %.1f ms apart over %.0f s%s\n", drift, span,
                drift > 50 || drift < -50 ? " - timekeeping drifted under load" : "");
#ifdef B64_POWEROFF
    acpi_off();
#endif
    wait_keys();
}
