// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * fuzz_vdi.c - libFuzzer harness for the VirtualBox disk image parser
 * (src/disk_vdi.h): an untrusted .vdi file given to -hda.
 *
 * Input: u16 image length L, L bytes of image (a memory file that writes may
 * grow up to 4 MB), then operations { u8 kind (bit 0: write), u32 offset,
 * u16 length } that go through vdi_rw() the way disk_rw() calls it, with the
 * same bounds check disk_rw() applies first (lba + count <= nsec).
 * vdi_open() rejecting the image (die()) is the expected outcome for most
 * inputs and is not a finding; anything ASan/UBSan reports is.
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int HostFile;
static jmp_buf fz_jmp;
static void die(const char *fmt, ...) { (void)fmt; longjmp(fz_jmp, 1); }

#define FZ_CAP (4u << 20)
static uint8_t *fz_p;
static uint64_t fz_n;
static uint64_t host_size(HostFile f) { (void)f; return fz_n; }
static int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    (void)f;
    if (off > fz_n || n > fz_n - off) return 0;
    memcpy(buf, fz_p + off, n);
    return 1;
}
static int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    (void)f;
    if (off > FZ_CAP || n > FZ_CAP - off) return 0;
    memcpy(fz_p + off, buf, n);
    if (off + n > fz_n) fz_n = off + n;
    return 1;
}

/* the part of vslop_core.h's Disk that disk_vdi.h uses */
typedef struct { HostFile h; uint64_t off, nsec; uint32_t ssz; struct Vdi *vdi; } Disk;
#include "../../src/disk_vdi.h"

static uint8_t fz_buf[1 << 20];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!fz_p) fz_p = malloc(FZ_CAP);
    if (size < 2) return 0;
    uint32_t L = (uint32_t)(data[0] | data[1] << 8);
    data += 2; size -= 2;
    if (L > size) L = (uint32_t)size;
    memset(fz_p, 0, FZ_CAP);
    memcpy(fz_p, data, L);
    fz_n = L;
    data += L; size -= L;
    static Disk d;
    memset(&d, 0, sizeof d);
    d.ssz = 512;
    if (setjmp(fz_jmp)) {   /* rejected: free what vdi_open() allocated */
        if (d.vdi) { free(d.vdi->map); free(d.vdi); }
        return 0;
    }
    if (!vdi_open(&d, "fuzz.vdi")) return 0;
    while (size >= 7) {
        int wr = data[0] & 1;
        uint32_t off = (uint32_t)(data[1] | data[2] << 8 | data[3] << 16 | (uint32_t)data[4] << 24);
        uint32_t n = (uint32_t)(data[5] | data[6] << 8);
        data += 7; size -= 7;
        uint64_t lba = off / 512, cnt = (n + 511) / 512;
        if (!cnt || lba + cnt > d.nsec) continue;   /* disk_rw()'s check */
        if (wr) for (uint32_t i = 0; i < cnt * 512; i++) fz_buf[i] = (uint8_t)(i + off);
        vdi_rw(&d, lba * 512, fz_buf, (uint32_t)cnt * 512, wr);
    }
    free(d.vdi->map); free(d.vdi);
    return 0;
}
