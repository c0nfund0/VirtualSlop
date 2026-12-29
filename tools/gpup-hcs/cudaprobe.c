/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * cudaprobe - real GPU work from a Linux guest through GPU-PV, with no
 * driver of our own: it loads the host's NVIDIA CUDA library for WSL
 * (libcuda.so.1 from C:\Windows\System32\lxss\lib, which uses /dev/dxg)
 * and asks the GPU to fill 1 MB with a pattern, then reads it back.
 * cuMemsetD32 is a command buffer the GPU runs, so a correct read-back
 * means submissions from this VM's processes are accepted by the host:
 * the test77 question, asked of Hyper-V's own GPU-P host side.
 *
 * Runs in the initramfs of tools/gpup-hcs/make_initramfs.sh (glibc,
 * LD_LIBRARY_PATH=/usr/lib/wsl/lib). Only the public CUDA driver API
 * (cuda.h names and signatures) is used, through dlopen, so building it
 * needs no CUDA toolkit:
 *     gcc -O2 -Wall -o build/cudaprobe tools/gpup-hcs/cudaprobe.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef unsigned long long CUdeviceptr;

static void *lib;
static CUresult (*p_cuGetErrorName)(CUresult, const char **);

static void *sym(const char *name)
{
    void *p = dlsym(lib, name);
    if (!p) {
        printf("cudaprobe: %s missing in libcuda.so.1\n", name);
        exit(2);
    }
    return p;
}

static int check(const char *what, CUresult r)
{
    const char *n = "?";
    if (p_cuGetErrorName)
        p_cuGetErrorName(r, &n);
    printf("cudaprobe: %-22s %d %s\n", what, r, r ? n : "ok");
    fflush(stdout);
    return r == 0;
}

/* hcs-6: cuInit died with SIGSEGV and printed nothing. Say where (the
 * module and offset of the faulting instruction) and leave. Diagnostic
 * only: not async-signal-safe, the process is going away anyway. */
static void on_fault(int sig, siginfo_t *si, void *uc_)
{
    ucontext_t *uc = uc_;
    void *ip = (void *)uc->uc_mcontext.gregs[REG_RIP];
    Dl_info di = {0};
    dladdr(ip, &di);
    printf("cudaprobe: signal %d (%s) at address %p, code %d, ip %p = %s+0x%lx (%s+0x%lx)\n",
           sig, strsignal(sig), si->si_addr, si->si_code, ip,
           di.dli_fname ? di.dli_fname : "?",
           (unsigned long)((char *)ip - (char *)di.dli_fbase),
           di.dli_sname ? di.dli_sname : "?",
           di.dli_saddr ? (unsigned long)((char *)ip - (char *)di.dli_saddr) : 0ul);
    void **fp = (void **)uc->uc_mcontext.gregs[REG_RBP];
    for (int i = 0; i < 8 && fp && ((uintptr_t)fp & 7) == 0; i++) {
        void *ra = fp[1];
        Dl_info d2 = {0};
        if (!ra || !dladdr(ra, &d2))
            break;
        printf("cudaprobe:   frame %d: %s+0x%lx\n", i, d2.dli_fname ? d2.dli_fname : "?",
               (unsigned long)((char *)ra - (char *)d2.dli_fbase));
        void **next = fp[0];
        if (next <= fp)
            break;
        fp = next;
    }
    _exit(128 + sig);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(void)
{
    const size_t words = 1u << 18; /* 1 MB */
    const unsigned pattern = 0x76736c70u;
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa = {0};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    lib = dlopen("libcuda.so.1", RTLD_NOW);
    if (!lib) {
        printf("cudaprobe: dlopen libcuda.so.1: %s\n", dlerror());
        return 1;
    }
    p_cuGetErrorName = (CUresult (*)(CUresult, const char **))sym("cuGetErrorName");
    CUresult (*cuInit)(unsigned) = sym("cuInit");
    CUresult (*cuDriverGetVersion)(int *) = sym("cuDriverGetVersion");
    CUresult (*cuDeviceGetCount)(int *) = sym("cuDeviceGetCount");
    CUresult (*cuDeviceGet)(CUdevice *, int) = sym("cuDeviceGet");
    CUresult (*cuDeviceGetName)(char *, int, CUdevice) = sym("cuDeviceGetName");
    CUresult (*cuDeviceTotalMem)(size_t *, CUdevice) = sym("cuDeviceTotalMem_v2");
    CUresult (*cuCtxCreate)(CUcontext *, unsigned, CUdevice) = sym("cuCtxCreate_v2");
    CUresult (*cuCtxSynchronize)(void) = sym("cuCtxSynchronize");
    CUresult (*cuCtxDestroy)(CUcontext) = sym("cuCtxDestroy_v2");
    CUresult (*cuMemAlloc)(CUdeviceptr *, size_t) = sym("cuMemAlloc_v2");
    CUresult (*cuMemFree)(CUdeviceptr) = sym("cuMemFree_v2");
    CUresult (*cuMemsetD32)(CUdeviceptr, unsigned, size_t) = sym("cuMemsetD32_v2");
    CUresult (*cuMemcpyDtoH)(void *, CUdeviceptr, size_t) = sym("cuMemcpyDtoH_v2");

    int ver = 0, n = 0;
    CUdevice dev;
    CUcontext ctx;
    CUdeviceptr p;
    char name[128] = "";
    size_t mem = 0;
    printf("cudaprobe: libcuda.so.1 loaded, calling cuInit\n");
    if (!check("cuInit", cuInit(0)))
        return 1;
    cuDriverGetVersion(&ver);
    printf("cudaprobe: driver API version %d\n", ver);
    if (!check("cuDeviceGetCount", cuDeviceGetCount(&n)) || n < 1)
        return 1;
    if (!check("cuDeviceGet", cuDeviceGet(&dev, 0)))
        return 1;
    cuDeviceGetName(name, sizeof name - 1, dev);
    cuDeviceTotalMem(&mem, dev);
    printf("cudaprobe: device 0 of %d: %s, %zu MB\n", n, name, mem >> 20);
    if (!check("cuCtxCreate", cuCtxCreate(&ctx, 0, dev)))
        return 1;
    if (!check("cuMemAlloc", cuMemAlloc(&p, words * 4)))
        return 1;
    if (!check("cuMemsetD32", cuMemsetD32(p, pattern, words)))
        return 1;
    if (!check("cuCtxSynchronize", cuCtxSynchronize()))
        return 1;
    unsigned *buf = malloc(words * 4);
    if (!buf || !check("cuMemcpyDtoH", cuMemcpyDtoH(buf, p, words * 4)))
        return 1;
    size_t bad = 0;
    for (size_t i = 0; i < words; i++)
        bad += buf[i] != pattern;
    printf("cudaprobe: read back %zu words, %zu wrong: %s\n", words, bad,
           bad ? "FAILED" : "GPU WORK OK");
    double t0 = now();
    int i;
    for (i = 0; i < 1000; i++)
        if (cuMemsetD32(p, pattern + (unsigned)i, words))
            break;
    check("cuCtxSynchronize", cuCtxSynchronize());
    printf("cudaprobe: %d submissions in %.3f s\n", i, now() - t0);
    cuMemFree(p);
    cuCtxDestroy(ctx);
    return bad ? 1 : 0;
}
