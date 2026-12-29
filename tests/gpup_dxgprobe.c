/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * gpup_dxgprobe.c - for tests/gpup_linux_bench.sh: runs in the bench's
 * Linux guest (static, no libc headers beyond the basics) and asks
 * dxgkrnl through /dev/dxg for its adapters (LX_DXENUMADAPTERS2) and, per
 * adapter, the adapter type (KMTQAITYPE_ADAPTERTYPE, forwarded to vslop as
 * a QUERYADAPTERINFO message). Prints one line each; layouts from Linux's
 * include/uapi/misc/d3dkmthk.h (facts only).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct adapterinfo { uint32_t handle, luid_lo, luid_hi, sources, move_regions; };
struct enum2 { uint32_t n, reserved; uint64_t adapters; };
struct qai { uint32_t adapter, type; uint64_t data; uint32_t size, pad; };
#define IOWR(nr, sz) ((3u << 30) | ((uint32_t)(sz) << 16) | (0x47u << 8) | (nr))

int main(void)
{
    int fd = open("/dev/dxg", O_RDWR);
    if (fd < 0) { printf("dxgprobe: /dev/dxg: %s\n", strerror(errno)); return 1; }
    struct adapterinfo a[16];
    memset(a, 0, sizeof a);
    struct enum2 e = { 16, 0, (uint64_t)(uintptr_t)a };
    if (ioctl(fd, IOWR(0x14, sizeof e), &e) < 0) { printf("dxgprobe: LX_DXENUMADAPTERS2: %s\n", strerror(errno)); return 1; }
    printf("dxgprobe: %u adapter(s)\n", e.n);
    for (uint32_t i = 0; i < e.n && i < 16; i++) {
        printf("dxgprobe: adapter %u: handle 0x%X, LUID %08X:%08X, sources %u\n", i, a[i].handle, a[i].luid_hi, a[i].luid_lo, a[i].sources);
        uint32_t t = 0;
        struct qai q = { a[i].handle, 15, (uint64_t)(uintptr_t)&t, 4, 0 };
        int r = ioctl(fd, IOWR(0x09, sizeof q), &q);
        printf("dxgprobe: adapter %u: ADAPTERTYPE %s 0x%X\n", i, r < 0 ? strerror(errno) : "ok", t);
        uint32_t h = a[i].handle;
        ioctl(fd, IOWR(0x15, 4), &h);
    }
    close(fd);
    return 0;
}
