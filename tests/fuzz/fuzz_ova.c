// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_ova.c - libFuzzer harness for an OVA appliance's package
 * (src/disk/ova.c: the tar index, the .mf manifest, the descriptor found
 * in it; then src/disk/ovf.c): `vslop import` and vslop-manager's Import >
 * Appliance open a file the user chose whose contents are untrusted.
 *
 * Input: u8 mode, then the bytes. Mode bit 0 clear: a manifest
 * (ova_mf_parse()); set: an .ova (ova_read() on an in-memory file, the
 * platform below). Besides ASan/UBSan: no read past the file; a manifest
 * accepted holds only plain names and known digests; an appliance accepted
 * names only plain files, within ovf.h's bounds. Nothing is written: the
 * write side of the platform aborts.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
/* -Isrc; linked with src/disk/ova.c src/disk/ovf.c src/disk/xml_lite.c
 * src/disk/img_read.c src/disk/inflate.c src/disk/disk_snap.c
 * src/core/vslop_config.c src/core/log.c (tests/fuzz/build.sh's OVA_SRCS) */
#include "disk/ova.h"
#include "disk/disk_copy.h"
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "core/base.h"

#define FZ_PATH "/fz/a.ova"
static const uint8_t *fz_p;
static size_t fz_n;

/* the platform: one read-only file */
void die(const char *fmt, ...) { (void)fmt; abort(); }
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    if (rw || strcmp(path, FZ_PATH)) return 0;
    *f = (HostFile)1;
    return 1;
}
void host_close(HostFile f) { (void)f; }
uint64_t host_size(HostFile f) { (void)f; return fz_n; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    (void)f;
    if (off > fz_n || n > fz_n - off) abort();   /* ova.c bounds every read by the file's size */
    memcpy(buf, fz_p + off, n);
    return 1;
}
int host_file_id(HostFile f, uint64_t id[2]) { (void)f; (void)id; return 0; }
int host_path_exists(const char *path) { return !strcmp(path, FZ_PATH); }
int host_io_error(void) { return HOST_IO_OTHER; }
uint64_t host_free_space(const char *path, char *vol, size_t voln) { (void)path; if (voln) vol[0] = 0; return UINT64_MAX; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; abort(); }
int host_flush(HostFile f) { (void)f; abort(); }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{ (void)path; (void)v; (void)nv; (void)cb; (void)ctx; abort(); }
/* the import's write side (ova_import(), not called) */
void dcopy_progress(DcProg *pg, uint64_t n) { (void)pg; (void)n; }
int dcopy_write_image(DcRead rd, void *ctx, uint64_t size, const char *dst, DcProg *pg, char *err, size_t errn)
{ (void)rd; (void)ctx; (void)size; (void)dst; (void)pg; (void)err; (void)errn; abort(); }
int dcopy_rm_tmp(const char *tmp) { (void)tmp; abort(); }
int vdi_uuid_new(uint8_t u[16]) { (void)u; abort(); }
int vdi_create_dynamic(const char *path, uint64_t size, const uint8_t uuid[16], char *err, size_t errn)
{ (void)path; (void)size; (void)uuid; (void)err; (void)errn; abort(); }

static OvfVm vm;
static OvaDigest dig[OVA_ENTRIES];

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (!n) return 0;
    char err[600], info[OVA_INFO];
    fz_p = d + 1;
    fz_n = n - 1;
    if (!(d[0] & 1)) {
        int nd = -1;
        if (!ova_mf_parse((const char *)fz_p, fz_n, dig, OVA_ENTRIES, &nd, err, sizeof err)) { if (!err[0]) abort(); return 0; }
        if (nd < 0 || nd > OVA_ENTRIES) abort();
        for (int i = 0; i < nd; i++) if (!ovf_plain_name(dig[i].name) || dig[i].alg < OVA_SHA1 || dig[i].alg > OVA_SHA512) abort();
        return 0;
    }
    uint8_t hash[32];
    if (!ova_read(FZ_PATH, &vm, hash, info, sizeof info, err, sizeof err)) { if (!err[0]) abort(); return 0; }
    if (!memchr(info, 0, sizeof info) || vm.ndisk < 0 || vm.ndisk > OVF_DISKS) abort();
    for (int i = 0; i < vm.ndisk; i++) if (vm.disk[i].href[0] && !ovf_plain_name(vm.disk[i].href)) abort();
    return 0;
}
