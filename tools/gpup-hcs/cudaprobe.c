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
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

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
