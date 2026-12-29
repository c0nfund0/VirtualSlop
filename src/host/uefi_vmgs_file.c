/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * uefi_vmgs_file.c - core/uefi_vars.h's operations on a .vmgs by its path,
 * through the host contract (core/base.h): opened with host_open(), which
 * keeps other programs from writing it while vslop has it and fails while
 * one has it (Hyper-V's VM worker with the VM running), so MokList is
 * never written under a running VM. The backup is written by
 * host_save_file(); the guest state itself in place (disk/vmgs.h says why).
 */
#include "core/uefi_vars.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/base.h"

static int uf_rd(void *ctx, uint64_t off, void *buf, uint32_t n) { return host_pread(*(HostFile *)ctx, off, buf, n); }
static int uf_wr(void *ctx, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(*(HostFile *)ctx, off, buf, n); }
static int uf_flush(void *ctx) { return host_flush(*(HostFile *)ctx); }

static int uf_open(HostFile *f, const char *path, int rw, VmgsIo *io, char *err, size_t errn)
{
    int ro = 0;
    if (!host_open(f, path, rw, &ro)) {
        snprintf(err, errn, "cannot open the guest state %s%s", path,
                 ro == HOST_OPEN_BUSY ? ": the VM is running (shut it down first)" : "");
        return 0;
    }
    if (rw && ro) {
        host_close(*f);
        snprintf(err, errn, "cannot open the guest state %s for writing (a read-only file or drive)", path);
        return 0;
    }
    memset(io, 0, sizeof *io);
    io->ctx = f;
    io->rd = uf_rd;
    io->size = host_size(*f);
    if (rw) { io->wr = uf_wr; io->flush = uf_flush; }
    return 1;
}

int uefi_vmgs_file_encrypted(const char *path, char *err, size_t errn)
{
    HostFile f;
    VmgsIo io;
    if (!uf_open(&f, path, 0, &io, err, errn)) return -1;
    int r = vmgs_encrypted(&io, err, errn);
    host_close(f);
    return r;
}

/* path.before-mok, once: the whole file as it is now */
static int uf_backup(const char *path, const VmgsIo *io, char *err, size_t errn)
{
    char bak[1200];
    int k = snprintf(bak, sizeof bak, "%s.before-mok", path);
    if (k < 0 || (size_t)k >= sizeof bak) { snprintf(err, errn, "the guest state's path is too long"); return 0; }
    if (host_path_exists(bak)) return 1;
    if (io->size > VMGS_FILE_MAX) { snprintf(err, errn, "the guest state is too large to copy"); return 0; }
    uint8_t *p = malloc(io->size ? (size_t)io->size : 1);
    if (!p) { snprintf(err, errn, "out of memory for the guest state's backup"); return 0; }
    int ok = 1;
    for (uint64_t at = 0; ok && at < io->size; at += 1u << 20) {
        uint64_t n = io->size - at < (1u << 20) ? io->size - at : (1u << 20);
        ok = io->rd(io->ctx, at, p + at, (uint32_t)n);
    }
    ok = ok && host_save_file(bak, p, (size_t)io->size);
    free(p);
    if (!ok) snprintf(err, errn, "cannot write the backup %s", bak);
    return ok;
}

int uefi_vmgs_mok_file(const char *path, const uint8_t *der, size_t n, char *err, size_t errn)
{
    HostFile f;
    VmgsIo io;
    UefiVars uv;
    int changed = 0;
    if (!uf_open(&f, path, 1, &io, err, errn)) return 0;
    if (!uefi_vars_open_vmgs(&uv, &io, err, errn)) { host_close(f); return 0; }
    int r = uefi_mok_add(&uv, der, n, err, errn);
    if (r == 1 && (!uf_backup(path, &io, err, errn) || !uefi_vars_commit(&uv, &changed, err, errn))) r = 0;
    uefi_vars_close(&uv);
    host_close(f);
    return r;
}
