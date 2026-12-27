/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_boot_trace.c - VSLOP_DEBUG=boot (src/core/boot_trace.c) on the stub
 * platform: the console line assembler on escape sequences, controls,
 * long and hostile lines; the milestone order of a UEFI boot (OVMF's
 * console lines, the virtio reset at ExitBootServices, the OS's drivers),
 * the summary and the trace's end; the caps (console lines a trace, traces
 * a run, the deadline); nothing printed with the trace off or after its
 * end. stderr goes to a file, read back. Built with -DSTUB_REAL_TIME (the
 * TSan build) it also races CPU threads' exits and disk reads against
 * milestones; the deadline part needs the stub's fake clock and runs only
 * without it.
 */
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include "control_stub.h"
#include "core/boot_trace.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int count(const char *text, const char *what)
{
    int n = 0;
    for (const char *s = text; (s = strstr(s, what)); s++) n++;
    return n;
}

/* Feed a string; the finished lines, joined by '|', into got. */
static void feed(BtLine *l, const char *s, size_t n, char *got, size_t gn)
{
    char out[BT_LINE_MAX + 1];
    for (size_t i = 0; i < n; i++)
        if (bt_line_feed(l, (uint8_t)s[i], out, sizeof out)) {
            size_t k = strlen(got);
            snprintf(got + k, gn - k, "%s|", out);
        }
}
#define FEED(l, lit, got) feed(l, lit, sizeof lit - 1, got, sizeof got)

static void test_lines(void)
{
    BtLine l;
    char got[2048];
    memset(&l, 0, sizeof l); got[0] = 0;
    FEED(&l, "\x1b[2J\x1b[01;01H\x1b[=3h\x1b[2J\x1b[01;01HBdsDxe: loading Boot0001 \"x\"\r\n\r\n", got);
    CHECK(!strcmp(got, "BdsDxe: loading Boot0001 \"x\"|"));
    memset(&l, 0, sizeof l); got[0] = 0;   /* colours dropped, a cursor move ends a line, tabs are spaces */
    FEED(&l, "\x1b[0m\x1b[37;40m  Grub\tmenu  \x1b[5;1Hsecond\n", got);
    CHECK(!strcmp(got, "Grub menu|second|"));
    memset(&l, 0, sizeof l); got[0] = 0;   /* an OSC string (title) and controls never show; UTF-8 left out */
    FEED(&l, "a\x1b]0;evil title\x07" "b\x01\x7f\xe2\x94\x80" "c\x1b(Bd\n", got);
    CHECK(!strcmp(got, "abcd|"));
    memset(&l, 0, sizeof l); got[0] = 0;   /* an endless OSC string ends after its budget */
    {
        static char big[600];
        big[0] = 0x1b; big[1] = ']';
        memset(big + 2, 'x', sizeof big - 2);
        feed(&l, big, sizeof big, got, sizeof got);
        FEED(&l, "\nok\n", got);
        CHECK(strstr(got, "ok|") != NULL && strlen(got) < 400);
    }
    memset(&l, 0, sizeof l); got[0] = 0;   /* a long line in parts of BT_LINE_MAX, nothing lost */
    {
        static char longl[BT_LINE_MAX * 2 + 20];
        for (size_t i = 0; i < sizeof longl - 1; i++) longl[i] = (char)('a' + i % 26);
        longl[sizeof longl - 1] = '\n';
        feed(&l, longl, sizeof longl, got, sizeof got);
        CHECK(count(got, "|") == 3 && strlen(got) == sizeof longl - 1 + 3);
    }
    memset(&l, 0, sizeof l); got[0] = 0;
    FEED(&l, "   \r\n\r\n\x1b[1;1H\x1b[K\n", got);   /* blank lines are not lines */
    CHECK(got[0] == 0);
    char out[4];
    memset(&l, 0, sizeof l);   /* a small output buffer: cut, still terminated */
    int r = 0;
    for (const char *s = "abcdef\n"; *s; s++) r |= bt_line_feed(&l, (uint8_t)*s, out, sizeof out);
    CHECK(r && !strcmp(out, "abc"));

    CHECK(bt_line_milestone("BdsDxe: loading Boot0005 \"ubuntu\" from HD(1,GPT,...)") == BT_M_LOADING);
    CHECK(bt_line_milestone("BdsDxe: starting Boot0005 \"ubuntu\"") == BT_M_STARTING);
    CHECK(bt_line_milestone("EFI stub: Loaded initrd from LINUX_EFI_INITRD_MEDIA_GUID device path") == BT_M_STUB);
    CHECK(bt_line_milestone("Booting `Ubuntu'") == -1);

    char ph[200];
    bt_fmt_phase(ph, sizeof ph, 2540000000ull, 120, 3250585, 2, 45000000, 52000);
    CHECK(!strcmp(ph, "+2540.0 ms: 120 disk reads, 3.1 MB in 45.0 ms, 2 writes; 52000 exits"));
    CHECK(bt_fmt_phase(ph, 10, 1, 1, 1, 1, 1, 1) == 9 && strlen(ph) == 9);
}

static void console(const char *s) { for (; *s; s++) bt_console((uint8_t)*s); }

/* An NVMe boot through OVMF, shim and GRUB, as the owner's Ubuntu. */
static void boot_nvme(void)
{
    bt_reset(2);
    CHECK(BT_ON());
    bt_exit();
    bt_ctrl_reset(BT_CTRL_AHCI);               /* the firmware's HBA reset: a note, no milestone */
    bt_virtio_status(4, 0, 1);                 /* the firmware sets virtio-rng up */
    bt_virtio_status(4, 1, 0x0F);
    bt_disk(0, 512 * 2048, 1000000);
    console("\x1b[2J\x1b[01;01HBdsDxe: loading Boot0005 \"ubuntu\" from HD(1,GPT)\r\n");
    console("BdsDxe: starting Boot0005 \"ubuntu\" from HD(1,GPT)\r\n");
    bt_disk(0, 98u << 20, 50000000);
    bt_disk(1, 4096, 1000);
    bt_virtio_status(4, 0x0F, 0);              /* ExitBootServices */
    bt_virtio_status(1, 0x0F, 0);              /* a second device: a note */
    bt_virtio_status(16, 0, 1);                /* Linux's virtio-gpu driver */
    bt_ctrl_reset(BT_CTRL_NVME);               /* Linux's NVMe driver: the end */
    CHECK(!BT_ON());
    bt_exit(); bt_disk(0, 512, 1); console("after the end\n"); bt_ctrl_reset(BT_CTRL_NVME);
}

/* virtio-blk: its own reset at ExitBootServices, then the OS's set-up. */
static void boot_vblk(void)
{
    bt_reset(1);
    bt_virtio_status(2, 0, 1);                 /* the firmware's set-up: not the OS */
    bt_virtio_status(2, 1, 0x0F);
    CHECK(BT_ON());
    bt_virtio_status(2, 0x0F, 0);              /* ExitBootServices (no console at all) */
    CHECK(BT_ON());
    bt_virtio_status(2, 0, 0);                 /* the OS's reset */
    bt_virtio_status(2, 0, 1);                 /* and its set-up: the end */
    CHECK(!BT_ON());
}

static int race_stop;
static void *racer(void *p)
{
    (void)p;
    while (!__atomic_load_n(&race_stop, __ATOMIC_RELAXED)) { if (BT_ON()) { bt_exit(); bt_disk(0, 4096, 10); } }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: test_boot_trace SCRATCHFILE\n"); return 2; }
    test_lines();

    fflush(stderr);
    int saved = dup(2);
    if (!freopen(argv[1], "w", stderr)) { printf("cannot open %s\n", argv[1]); return 2; }
    setvbuf(stderr, NULL, _IONBF, 0);

    bt_reset(1);                               /* off: nothing */
    int off_on = BT_ON();
    bt_exit(); console("BdsDxe: loading off\n"); bt_ctrl_reset(BT_CTRL_NVME);
    setenv("VSLOP_DEBUG", "stat,boot", 1);
    debug_load();
    boot_nvme();
    boot_vblk();

    bt_reset(1);                               /* a flood of console lines: capped */
    for (int i = 0; i < 5000; i++) console("BdsDxe: loading flood\r\n");
    bt_reset(1);                               /* the guest resets: the old trace says so */
    bt_stop("test stop");
    int ok_stop = !BT_ON();
#ifndef STUB_REAL_TIME
    bt_reset(1);                               /* no OS driver ever: the deadline ends it */
    bt_exit();
    stub_now += (uint64_t)(BT_DEADLINE_S + 1) * 1000000000ull;
    bt_exit();
    int ok_deadline = !BT_ON();
#else
    int ok_deadline = 1;
    bt_reset(4);                               /* CPU threads race the milestones */
    pthread_t t[3];
    for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, racer, NULL);
    for (int i = 0; i < 200; i++) console("BdsDxe: starting race\n");
    bt_virtio_status(4, 0x0F, 0);
    bt_ctrl_reset(BT_CTRL_NVME);
    __atomic_store_n(&race_stop, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
#endif
    for (int i = 0; i < 40; i++) bt_reset(1);  /* at most BT_TRACES_MAX a run */
    int ok_traces = 1;

    fflush(stderr);
    dup2(saved, 2);
    FILE *f = fopen(argv[1], "r");
    static char text[1 << 20];
    size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;

    CHECK(!off_on && !strstr(text, "loading off"));
    /* the NVMe boot, in order */
    const char *want[] = {
        "boot:      0.0 ms  start: 2 CPUs made (trace 1 of at most 16)",
        "first exit: the CPU runs the firmware",
        "AHCI controller reset (GHC.HR) by the firmware",
        "console: BdsDxe: loading Boot0005 \"ubuntu\" from HD(1,GPT)\n",
        "console: the first line of console text",
        "boot option: the firmware loads it (BdsDxe: loading)",
        "loader starts: the boot option's image runs (BdsDxe: starting)",
        "ExitBootServices: the firmware resets virtio-rng  (+",
        "virtio-net reset from a running state",
        "OS virtio driver: virtio-gpu is set up again",
        "OS disk driver: the NVMe controller is disabled (CC.EN 1 -> 0)",
        "boot: summary: 0 ms start, ",
        " ms first exit, ", " ms console, ", " ms boot option, ", " ms loader starts, ", " ms ExitBootServices, ",
        " ms OS virtio driver, ", " ms OS disk driver; in all 99.0 MB read in 2 disk reads taking 51 ms, 0.0 MB written, 1 exits\n",
        "boot:      0.0 ms  start: 1 CPU made (trace 2",
    };
    const char *at = text;
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        const char *p = strstr(at, want[i]);
        CHECK(p != NULL);
        if (!p) printf("  missing after offset %ld: %s\n", (long)(at - text), want[i]);
        else at = p;
    }
    CHECK(strstr(text, " ms: 1 disk reads, 98.0 MB in 50.0 ms, 1 writes; 0 exits)") != NULL);   /* loader starts -> EBS */
    CHECK(!strstr(text, "after the end"));
#ifndef STUB_REAL_TIME
    CHECK(count(text, "OS disk driver: the NVMe") == 1);
#else
    CHECK(count(text, "OS disk driver: the NVMe") == 2);   /* the race's trace ends so too */
#endif
    /* the virtio-blk boot */
    CHECK(strstr(text, "ExitBootServices: the firmware resets virtio-blk") != NULL);
    CHECK(strstr(text, "OS disk driver: the virtio-blk device is set up again") != NULL);
    /* the flood: BT_LINES_MAX lines, one note, then the reset's end */
    CHECK(count(text, "console: BdsDxe: loading flood") == BT_LINES_MAX);
#ifndef STUB_REAL_TIME
    CHECK(count(text, "(no more console or controller lines in this trace)") == 1);
#else
    CHECK(count(text, "(no more console or controller lines in this trace)") == 2);   /* the race's trace too */
    CHECK(strstr(text, "loader starts: the boot option's image runs") != NULL);
#endif
    CHECK(strstr(text, "trace ends: the guest reset before the OS took over") != NULL);
    CHECK(strstr(text, "boot: summary (the guest reset before the OS took over):") != NULL);
    CHECK(ok_stop && strstr(text, "trace ends: test stop") != NULL);
    CHECK(ok_deadline);
#ifndef STUB_REAL_TIME
    CHECK(strstr(text, "trace ends: no OS driver seen in 120 s") != NULL);
#endif
    CHECK(ok_traces && count(text, " CPU made (trace ") + count(text, " CPUs made (trace ") == BT_TRACES_MAX);
    CHECK(strstr(text, "(trace 16 of at most 16)") && !strstr(text, "(trace 17"));
    for (const char *p = text; *p; p++)        /* only text and newlines reached the terminal */
        if ((*p < 0x20 && *p != '\n') || *p == 0x7f) { CHECK(!"a control byte in the output"); break; }
    if (fails) printf("---- stderr ----\n%.*s\n", (int)(n < 6000 ? n : 6000), text);
    printf("%s: %d checks\n", fails ? "FAIL" : "boot trace OK", checks);
    return fails ? 1 : 0;
}
