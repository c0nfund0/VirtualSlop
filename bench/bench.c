/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslbench - a bootable benchmark for comparing virtual machine programs.
 *
 * Boots from a 1.44 MB floppy image in real mode and uses only what any PC
 * BIOS provides, so the same image runs under vslop, VirtualBox, QEMU or on
 * real hardware. Each test repeats a fixed unit of work for about two seconds
 * and reports units per second.
 *
 * The whole set runs twice: first with the machine exactly as the BIOS handed
 * it over, then after enabling address line 20 (A20). Version 1 showed why
 * that matters: with the Windows hypervisor active, VirtualBox ran the "as
 * booted" code about 200 times slower than vslop while answering "VM exits"
 * faster than any hypervisor can, i.e. it was not using the hypervisor for
 * this code at all but interpreting it instruction by instruction. The
 * suspected trigger is A20 being off, which is how a PC starts and how plain
 * DOS runs; the second pass tests that.
 *
 * Time comes from the CPU's timestamp counter, calibrated once against the
 * BIOS 18.2 Hz tick. The report gives the largest disagreement between the
 * two over any test ("clocks agree within"): if that is more than a few tens
 * of milliseconds, the virtual machine's timekeeping drifted under load and
 * the results should be read with that in mind.
 *
 * Built by the top-level Makefile with gcc -m16 (32-bit code that runs in real mode); the
 * workloads themselves are hand-written in boot.S so the compiler cannot
 * change what is being measured.
 */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

u64  rdtsc64(void);
u32  muldiv(u32 a, u32 b, u32 c);
u32  div64(u32 lo, u32 hi, u32 d);
void bios_putc(int ch);
void bios_mode3(void);
u32  a20_on(void);
void a20_bios(void);
void w_cpu(u32 n);
void w_mem(u32 n);
void w_cpuid(u32 n);
void w_port(u32 n);
void w_kbd(u32 n);
void w_tty(u32 n);
void w_vram(u32 n);
u32  w_disk(u32 n);

#define TICKS (*(volatile u32 *)0x46C)   /* BIOS tick counter, 18.2065 Hz */
#define RUN_TICKS 36                     /* about two seconds per test */

static inline void outb(u16 port, u8 v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
static inline u8 inb(u16 port) { u8 v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }

/* ------------------------------------------------------------------ output
 * Everything goes to the screen and, if a COM1 exists, to it as well, so the
 * results can be captured as text (VirtualBox: enable serial port 1 to a
 * file; vslop prints COM1 on stderr). */
static int have_serial;

static void serial_init(void)
{
    outb(0x3FF, 0x5A);
    if (inb(0x3FF) != 0x5A) return;
    outb(0x3FF, 0xA5);
    if (inb(0x3FF) != 0xA5) return;
    outb(0x3F9, 0x00);                         /* no interrupts */
    outb(0x3FB, 0x80); outb(0x3F8, 1); outb(0x3F9, 0);   /* 115200 baud */
    outb(0x3FB, 0x03);                         /* 8N1 */
    have_serial = 1;
}
static void putc(int c)
{
    bios_putc(c);
    if (!have_serial) return;
    for (int i = 0; i < 100000 && !(inb(0x3FD) & 0x20); i++) { }
    outb(0x3F8, (u8)c);
}
static void puts(const char *s) { while (*s) { if (*s == '\n') putc('\r'); putc(*s++); } }
static void pad(const char *s, int width)
{
    int n = 0;
    while (s[n]) n++;
    puts(s);
    for (; n < width; n++) putc(' ');
}
static void num(u32 v, int width)
{
    char b[12];
    int n = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = n; i < width; i++) putc(' ');
    while (n) putc(b[--n]);
}

/* ------------------------------------------------------------------- tests */
static u32 disk_failed;
static void t_disk(u32 n) { if (w_disk(n)) disk_failed = 1; }

static const struct test {
    const char *name;
    void (*fn)(u32);
    u32 chunk;        /* repeats per call; small enough to take well under a tick */
    u32 units;        /* what one call is worth, in `unit` */
    const char *unit;
    const char *what;
} tests[] = {
    { "cpu",    w_cpu,   100000, 100, "k-iter/s", "integer loop, no VM exits" },
    { "memory", w_mem,   32,     1,   "MB/s",     "32 KB block copies" },
    { "cpuid",  w_cpuid, 100,    100, "calls/s",  "exit handled by the hypervisor" },
    { "port",   w_port,  100,    100, "calls/s",  "exit handled by the VM program" },
    { "bios",   w_kbd,   20,     20,  "calls/s",  "INT 16h key poll" },
    { "text",   w_tty,   80,     80,  "chars/s",  "INT 10h teletype, scrolling" },
    { "video",  w_vram,  10,     10,  "fills/s",  "direct writes to B800:0" },
    { "disk",   t_disk,  1,      9,   "KB/s",     "INT 13h floppy track reads" },
};
#define NTESTS (sizeof tests / sizeof tests[0])

static struct { u32 rate, failed; } res[2][NTESTS];
static u32 tsc_per_ms, worst_drift;

static u32 wait_tick(void)
{
    u32 t = TICKS;
    while (TICKS == t) { }
    return TICKS;
}

static void calibrate(void)
{
    u32 t0 = wait_tick();
    u64 a = rdtsc64();
    while (TICKS - t0 < 18) { }
    u64 d = rdtsc64() - a;
    tsc_per_ms = div64((u32)d, (u32)(d >> 32), 989);   /* 18 ticks = 988.7 ms */
    if (!tsc_per_ms) tsc_per_ms = 1;
}

static void run(unsigned pass, unsigned i)
{
    const struct test *t = &tests[i];
    u32 calls = 0;
    disk_failed = 0;
    u32 t0 = wait_tick();
    u64 a = rdtsc64();
    do { t->fn(t->chunk); calls++; } while (TICKS - t0 < RUN_TICKS && !disk_failed);
    u64 d = rdtsc64() - a;
    u32 ticks = TICKS - t0;
    u32 ms_tsc = div64((u32)d, (u32)(d >> 32), tsc_per_ms);
    u32 ms_tick = muldiv(ticks, 54925, 1000);
    u32 drift = ms_tsc > ms_tick ? ms_tsc - ms_tick : ms_tick - ms_tsc;
    if (drift > worst_drift) worst_drift = drift;
    res[pass][i].failed = disk_failed;
    res[pass][i].rate = muldiv(calls * t->units, 1000, ms_tsc ? ms_tsc : 1);
}

static u32 a20_boot, a20_now;

static void enable_a20(void)
{
    if (a20_on()) return;
    a20_bios();
    if (a20_on()) return;
    outb(0x92, (u8)((inb(0x92) | 2) & ~1));   /* "fast A20" in system control port A */
}

static void result(unsigned pass, unsigned i)
{
    if (res[pass][i].failed) pad("    FAILED", 10); else num(res[pass][i].rate, 10);
    puts("  ");
}

static void report(void)
{
    puts("vslbench 2   TSC ");
    num(tsc_per_ms / 1000, 0);
    puts(" MHz   A20 at boot: ");
    puts(a20_boot ? "on" : "off");
    puts(", for 2nd pass: ");
    puts(a20_now ? "on" : "STILL OFF");
    puts("\n\n");
    pad("test", 8); pad(" as booted", 12); pad("    A20 on", 12); pad("unit", 10); puts("what\n");
    for (unsigned i = 0; i < NTESTS; i++) {
        pad(tests[i].name, 8);
        result(0, i);
        result(1, i);
        pad(tests[i].unit, 10);
        puts(tests[i].what);
        puts("\n");
    }
    puts("\nHigher is better. Clocks agree within ");
    num(worst_drift, 0);
    puts(" ms. DONE\n");
}

void main(void)
{
    serial_init();
    puts("vslbench 2: calibrating...\n");
    calibrate();
    a20_boot = a20_on();
    for (unsigned pass = 0; pass < 2; pass++) {
        if (pass) enable_a20();
        a20_now = a20_on();
        for (unsigned i = 0; i < NTESTS; i++) {
            puts(pass ? "A20 on: " : "as booted: ");
            puts(tests[i].name);
            puts("...\n");
            run(pass, i);
        }
    }
    bios_mode3();
    report();
}
