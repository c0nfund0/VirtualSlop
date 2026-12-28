/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * host.c - vslbench-host: vslbench64's CPU, memory and multi-CPU tests as a
 * Linux or Windows program, with the same workloads (work.S) and the same
 * results block as the benchmark OS, so a host and its guests compare
 * directly (bench/compare64.py).
 *
 *   vslbench-host [-t SECONDS] [-quick] [-cpus N] [-nonet]
 *   vslbench-host -net-server [PORT] [-bind ADDR -allow NET/BITS]   (hostnet.c)
 *   vslbench-host -make-disk FILE SIZE                               (hostdisk.c)
 *   vslbench-host -disk-bench FILE [-cache none|host] [-t SECONDS]
 *
 * Of the virtualization mechanisms only what a user process can reach is
 * timed: CPUID (with the Windows hypervisor on, the host itself runs in a
 * partition and CPUID is intercepted), RDTSC, and a page fault taken by the
 * OS (first touch of a fresh page: the kernel's fault path and zeroing; no
 * equivalent in the guest set). The rest are printed as n/a.
 *
 * The network tests run over 127.0.0.1 against a server thread: the
 * baseline for the guests' numbers through their NAT.
 *
 * The disk tests (-disk FILE in a full run, or -disk-bench FILE alone) time
 * a raw test disk from -make-disk the way the benchmark OS times its disk.
 *
 * Builds: cc -O2 -pthread -o vslbench-host host.c hostnet.c hostdisk.c bench64.c work.S
 *         x86_64-w64-mingw32-gcc -O2 -static -o vslbench-host.exe host.c hostnet.c hostdisk.c bench64.c work.S -lws2_32
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bench64.h"

int net_server_main(int argc, char **argv);   /* hostnet.c */
void net_host_tests(void);
int disk_make_main(int argc, char **argv);    /* hostdisk.c */
int disk_host_tests(const char *path, const char *cache);   /* 0, or 1 when FILE was refused */


/* ------------------------------------------------------------ clock */

#ifdef _WIN32
static LARGE_INTEGER qpf;
uint64_t bp_ns(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)qpf.QuadPart);
}
#else
uint64_t bp_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
#endif

void bp_out(const char *s)
{
    fputs(s, stdout);
    fflush(stdout);
}

/* ------------------------------------------------------------ memory */

#define MAXBLK 64
static struct { void *p; size_t n; } blk[MAXBLK];
static int nblk;
static int bigpages;        /* Linux: transparent huge pages not "never" */

void *bp_mem(uint64_t bytes, int pages4k)
{
    if (nblk >= MAXBLK || bytes > (1ULL << 34)) return NULL;
    size_t n = (size_t)((bytes + 4095) & ~4095ULL);
    void *p;
#ifdef _WIN32
    (void)pages4k;
    p = VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return NULL;
#else
    /* 2 MB aligned so transparent huge pages can back it */
    size_t al = 2u << 20;
    uint8_t *q = mmap(NULL, n + al, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (q == MAP_FAILED) return NULL;
    uint8_t *a = (uint8_t *)(((uintptr_t)q + al - 1) & ~(uintptr_t)(al - 1));
    if (a > q) munmap(q, (size_t)(a - q));
    size_t tail = (size_t)((q + n + al) - (a + n));
    if (tail) munmap(a + n, tail);
    p = a;
#ifdef MADV_HUGEPAGE
    madvise(p, n, pages4k ? MADV_NOHUGEPAGE : MADV_HUGEPAGE);
#endif
#endif
    blk[nblk].p = p; blk[nblk].n = n; nblk++;
    return p;
}

void bp_mem_reset(void)
{
    for (int i = 0; i < nblk; i++) {
#ifdef _WIN32
        VirtualFree(blk[i].p, 0, MEM_RELEASE);
#else
        munmap(blk[i].p, blk[i].n);
#endif
    }
    nblk = 0;
}

int bp_mem_bigpages(void) { return bigpages > 0; }

/* ------------------------------------------------------------ CPUs */

static int ncpu = 1;
int bp_ncpu(void) { return ncpu; }

typedef struct { void (*fn)(int, void *); void *arg; int idx; volatile int *go; } Job;

static void pin(int idx)
{
#ifdef _WIN32
    if (idx < 64) SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << idx);
#else
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(idx, &s);
    sched_setaffinity(0, sizeof s, &s);
#endif
}

static void job_body(Job *j)
{
    pin(j->idx);
    __atomic_add_fetch(j->go, 1, __ATOMIC_SEQ_CST);     /* start together */
    while (__atomic_load_n(j->go, __ATOMIC_SEQ_CST) > 0) { __asm__ volatile("pause"); }
    j->fn(j->idx, j->arg);
}

#ifdef _WIN32
static DWORD WINAPI job_thread(LPVOID a) { job_body(a); return 0; }
#else
static void *job_thread(void *a) { job_body(a); return NULL; }
#endif

int bp_parallel(int n, void (*fn)(int, void *), void *arg)
{
    static Job jobs[B64_MAXCPU];
    volatile int go = 0;
    if (n < 1 || n > ncpu) return -1;
#ifdef _WIN32
    HANDLE th[B64_MAXCPU];
#else
    pthread_t th[B64_MAXCPU];
#endif
    for (int i = 0; i < n; i++) {
        jobs[i].fn = fn; jobs[i].arg = arg; jobs[i].idx = i; jobs[i].go = &go;
        if (i == 0) continue;
#ifdef _WIN32
        th[i] = CreateThread(NULL, 0, job_thread, &jobs[i], 0, NULL);
        if (!th[i]) return -1;
#else
        if (pthread_create(&th[i], NULL, job_thread, &jobs[i])) return -1;
#endif
    }
    pin(0);
    while (__atomic_load_n(&go, __ATOMIC_SEQ_CST) < n - 1) { __asm__ volatile("pause"); }
    __atomic_store_n(&go, -1, __ATOMIC_SEQ_CST);
    fn(0, arg);
    for (int i = 1; i < n; i++) {
#ifdef _WIN32
        WaitForSingleObject(th[i], INFINITE);
        CloseHandle(th[i]);
#else
        pthread_join(th[i], NULL);
#endif
    }
    return 0;
}

int bp_try(void (*t)(void *), void *arg, double max_s, char *why, size_t whyn)
{
    (void)max_s; (void)why; (void)whyn;
    t(arg);
    return 0;
}

/* ------------------------------------------------------------ host-only */

static double t_pf_os(const btest *t)
{
    (void)t;
    const uint64_t pages = 16384;                   /* 64 MB of fresh pages per batch */
    uint64_t done = 0, ns = 0;
    double want = b_seconds * 1e9;
    while (ns < want && done < (1ULL << 30)) {
        void *p;
#ifdef _WIN32
        p = VirtualAlloc(NULL, pages * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!p) break;
#else
        p = mmap(NULL, pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) break;
#ifdef MADV_NOHUGEPAGE
        madvise(p, pages * 4096, MADV_NOHUGEPAGE);
#endif
#endif
        uint64_t t0 = bp_ns();
        w_touch(p, pages);
        ns += bp_ns() - t0;
        done += pages;
#ifdef _WIN32
        VirtualFree(p, 0, MEM_RELEASE);
#else
        munmap(p, pages * 4096);
#endif
    }
    if (!done || !ns) { snprintf(b_note, sizeof b_note, "could not map memory"); return B_NAV; }
    return (double)ns / (double)done;
}

static double t_na(const btest *t)
{
    (void)t;
    snprintf(b_note, sizeof b_note, "guest only");
    return B_NAV;
}

/* the guest-only tests, listed so every column has the same rows */
static const char *const vm_only[][2] = {
    { "rdmsr_apicbase", "ns" }, { "pio_in", "ns" }, { "pio_out80", "ns" }, { "pmtimer_read", "ns" },
    { "mmio_ioapic", "ns" }, { "mmio_hole_rd", "ns" }, { "mmio_hole_wr", "ns" }, { "hpet_read", "ns" },
    { "hlt_wake", "ns" }, { "irq_timer", "ns" }, { "self_ipi", "ns" }, { "ipi_rt_spin", "ns" },
    { "ipi_rt_hlt", "ns" }, { "pf", "ns" }, { "int3", "ns" }, { "cr3_write", "ns" }, { "invlpg", "ns" },
};

/* ------------------------------------------------------------ main */

static double tsc_mhz(void)
{
    uint64_t c0, c1, t0 = bp_ns(), t1;
    c0 = __builtin_ia32_rdtsc();
    do t1 = bp_ns(); while (t1 - t0 < 200000000ULL);
    c1 = __builtin_ia32_rdtsc();
    return (double)(c1 - c0) * 1e3 / (double)(t1 - t0);
}

int main(int argc, char **argv)
{
    int want_cpus = 0, nonet = 0, disk_only = 0;
    const char *disk = NULL, *cache = NULL;
#ifdef _WIN32
    QueryPerformanceFrequency(&qpf);
#endif
    if (argc > 1 && !strcmp(argv[1], "-net-server")) return net_server_main(argc - 2, argv + 2);
    if (argc > 1 && !strcmp(argv[1], "-make-disk")) return disk_make_main(argc - 2, argv + 2);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) {
            double s = atof(argv[++i]);
            if (s < 0.05 || s > 60) { fprintf(stderr, "-t: 0.05 to 60 seconds\n"); return 2; }
            b_seconds = s;
        } else if (!strcmp(argv[i], "-quick")) {
            b_seconds = 0.2;
        } else if (!strcmp(argv[i], "-cpus") && i + 1 < argc) {
            want_cpus = atoi(argv[++i]);
            if (want_cpus < 1 || want_cpus > B64_MAXCPU) { fprintf(stderr, "-cpus: 1 to %d\n", B64_MAXCPU); return 2; }
        } else if (!strcmp(argv[i], "-nonet")) {
            nonet = 1;
        } else if ((!strcmp(argv[i], "-disk") || !strcmp(argv[i], "-disk-bench")) && i + 1 < argc) {
            disk_only = !strcmp(argv[i], "-disk-bench");
            disk = argv[++i];
        } else if (!strcmp(argv[i], "-cache") && i + 1 < argc) {
            cache = argv[++i];
            if (strcmp(cache, "none") && strcmp(cache, "host")) { fprintf(stderr, "-cache: none or host\n"); return 2; }
        } else {
            fprintf(stderr, "usage: vslbench-host [-t SECONDS] [-quick] [-cpus N] [-nonet] [-disk FILE [-cache none|host]]\n"
                            "       vslbench-host -net-server [PORT] [-bind ADDR -allow NET/BITS]\n"
                            "       vslbench-host -make-disk FILE SIZE\n"
                            "       vslbench-host -disk-bench FILE [-cache none|host] [-t SECONDS]\n"
                            "Runs vslbench64's CPU, memory and (over 127.0.0.1) network tests on\n"
                            "this machine and prints the results block (compare with compare64.py);\n"
                            "-net-server is the peer of the benchmark OS's network tests;\n"
                            "-make-disk makes a test disk (.img, .vdi or .vmdk) for its disk tests,\n"
                            "-disk-bench times such a disk (raw: .img or -flat.vmdk) on this machine.\n");
            return 2;
        }
    }
    if (cache && !disk) { fprintf(stderr, "-cache goes with -disk or -disk-bench\n"); return 2; }
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    ncpu = (int)si.dwNumberOfProcessors;
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    uint64_t mem_mb = ms.ullTotalPhys >> 20;
    const char *os = "windows";
#else
    long c = sysconf(_SC_NPROCESSORS_ONLN);
    ncpu = c > 0 ? (int)c : 1;
    uint64_t mem_mb = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE) >> 20;
    const char *os = "linux";
    FILE *thp = fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r");
    if (thp) {
        char l[128];
        bigpages = fgets(l, sizeof l, thp) && !strstr(l, "[never]");
        fclose(thp);
    }
#endif
    if (ncpu > B64_MAXCPU) ncpu = B64_MAXCPU;
    if (want_cpus && want_cpus < ncpu) ncpu = want_cpus;

    char cpu[64], hv[16];
    b_cpu_name(cpu, sizeof cpu);
    b_hv_vendor(hv, sizeof hv);
    b_printf("vslbench-host %s: %d CPUs, %s\n", B64_VERSION, ncpu, cpu);
    double mhz = tsc_mhz();

    if (disk_only) {
        int r = disk_host_tests(disk, cache);
        b_env("where", "host");
        b_env("boot", "%s", os);
        b_env("cpu", "%s", cpu);
        b_env("seconds", "%.2f", b_seconds);
        b_block();
        return r;
    }
    b_run_common();
    btest pf = { "pf_os", "ns", t_pf_os, 0, 0 };
    b_run(&pf);
    for (size_t i = 0; i < sizeof vm_only / sizeof vm_only[0]; i++) {
        btest t = { vm_only[i][0], vm_only[i][1], t_na, 0, 0 };
        b_run(&t);
    }
    b_run_smp();
    if (!nonet) net_host_tests();
    disk_host_tests(disk, cache);

    b_env("where", "host");
    b_env("boot", "%s", os);
    b_env("cpus", "%d", ncpu);
    b_env("cpu", "%s", cpu);
    uint32_t lb, le;
    b_cpuid_max(&lb, &le);
    b_env("cpuid_max", "%x %x", lb, le);
    b_env("hv_bit", "%d", b_hv_bit());
    b_env("hv_vendor", "%s", b_hv_bit() ? hv : "none");
    b_env("tsc_mhz", "%.1f", mhz);
    b_env("mem_mb", "%llu", (unsigned long long)mem_mb);
    b_env("pages", "%s", bp_mem_bigpages() ? "2m-thp" : "4k");
    b_env("seconds", "%.2f", b_seconds);
    b_block();
    return 0;
}
