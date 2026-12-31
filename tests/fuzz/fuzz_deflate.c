// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_deflate.c - libFuzzer harness for the writers behind `vslop export`:
 * src/disk/deflate.c (each grain of a streamOptimized VMDK), src/disk/
 * vmdk_write.c and src/disk/ovf_write.c. Their input is the VM's own disk
 * and vm.cfg (the VM's name), so the check is that any input gives output
 * vslop's own readers (src/disk/inflate.c, img_read.c, ovf.c) take back:
 *   - the input compressed as one zlib stream within defl_bound() decodes
 *     to exactly the input;
 *   - the input as a disk (padded to sectors) written as a VMDK reads back
 *     the same through img_read();
 *   - the input (up to its first NUL, cut to fit) as the VM's name and OS
 *     text: ovx_xml_text() leaves no markup character or control in it,
 *     and the descriptor ovx_descriptor() writes parses (ovf_parse()) with
 *     its one disk and settings: no name can change the XML's structure.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "disk/deflate.h"     /* -Isrc; linked with src/disk/deflate.c, inflate.c, vmdk_write.c, */
#include "disk/inflate.h"     /* img_read.c, ovf_write.c, ovf.c, xml_lite.c, src/core/vslop_config.c */
#include "disk/vmdk_write.h"
#include "disk/img_read.h"
#include "disk/ovf.h"
#include "disk/ovf_write.h"

#define FZ_MAX (1u << 18)
static uint8_t z[defl_bound(FZ_MAX)], back[FZ_MAX + 1], disk[FZ_MAX + 512], grain[VMDK_GRAIN];
static char desc[OVX_DESC_MAX], esc[6 * 256 + 1];
static OvfVm vm, got;
static DeflWork *w;

typedef struct { uint8_t *p; size_t n, cap; } Buf;
static int buf_out(void *ctx, const void *p, size_t n)
{
    Buf *b = (Buf *)ctx;
    if (n > b->cap - b->n) return 0;
    memcpy(b->p + b->n, p, n);
    b->n += n;
    return 1;
}
static uint8_t vmdk[2 * FZ_MAX + (1u << 20)];
static int mem_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    Buf *b = (Buf *)ctx;
    if (off > b->n || n > b->n - off) return 0;
    memcpy(buf, b->p + off, n);
    return 1;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n > FZ_MAX) n = FZ_MAX;
    if (!w && !(w = defl_new())) abort();
    /* deflate */
    size_t zn = defl_zlib(w, d, n, z, sizeof z), bn = 0;
    char err[300];
    if (!zn || zn > defl_bound(n)) abort();
    if (!infl_mem(z, zn, INFL_ZLIB, back, sizeof back, &bn, err, sizeof err) || bn != n || (n && memcmp(back, d, n))) abort();
    /* the VMDK */
    uint64_t size = (n + 511) / 512 * 512;
    if (size) {
        memset(disk, 0, (size_t)size);
        memcpy(disk, d, n);
        Buf b = { vmdk, 0, sizeof vmdk };
        VmdkW *vw = vmdkw_open(size, "f.vmdk", n & 1, (uint32_t)n, buf_out, &b, err, sizeof err);
        if (!vw) abort();
        for (uint64_t off = 0; off < size; off += VMDK_GRAIN) {
            uint64_t k = size - off < VMDK_GRAIN ? size - off : VMDK_GRAIN;
            memset(grain, 0, sizeof grain);
            memcpy(grain, disk + off, (size_t)k);
            if (!vmdkw_grain(vw, grain, err, sizeof err)) abort();
        }
        if (!vmdkw_close(vw, err, sizeof err)) abort();
        ImgSrc s = { mem_pread, &b, b.n };
        Img *im = img_open(&s, 1ull << 30, 0, NULL, NULL, err, sizeof err);
        if (!im || img_size(im) != size || !img_read(im, 0, back, (uint32_t)size, err, sizeof err) || memcmp(back, disk, (size_t)size)) abort();
        img_close(im);
    }
    /* the name in the XML */
    memset(&vm, 0, sizeof vm);
    size_t l = strnlen((const char *)d, n);
    if (l > 120) l = 120;
    memcpy(vm.name, d, l);
    memcpy(vm.os_text, d, l < sizeof vm.os_text - 1 ? l : sizeof vm.os_text - 1);
    if (!ovx_xml_text(vm.name, esc, sizeof esc)) abort();
    for (const char *p = esc; *p; p++) if (*p == '<' || *p == '>' || *p == '"' || *p == '\'' || (unsigned char)*p < 0x20 || *p == 0x7F) abort();
    vm.cpus = 2;
    vm.ram_mb = 64;
    vm.nnic = 1;
    vm.ndisk = 2;
    snprintf(vm.disk[0].href, sizeof vm.disk[0].href, "f-disk1.vmdk");
    snprintf(vm.disk[0].bus, sizeof vm.disk[0].bus, "%s", n & 2 ? "ide" : "ahci");
    vm.disk[0].capacity = 1u << 20;
    vm.disk[1].cdrom = 1;
    snprintf(vm.disk[1].bus, sizeof vm.disk[1].bus, "ide");
    size_t dn = ovx_descriptor(&vm, desc, sizeof desc);
    if (!dn || !ovf_parse(desc, dn, &got, err, sizeof err)) abort();
    if (got.cpus != 2 || got.ram_mb != 64 || got.nnic != 1 || got.ndisk != 2 || got.disk[0].capacity != (1u << 20) || !got.disk[1].cdrom) abort();
    return 0;
}
