/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stub_host_disk.h - the disk-safety part of the platform contract
 * (src/core/base.h: host_io_error, host_free_space, host_punch,
 * host_alloc_size, host_truncate, host_flush, host_file_id) for the test and fuzz stub
 * platforms. On Linux the real calls on real file descriptors (the stubs
 * that open no files never reach them); elsewhere (MinGW builds run under
 * Wine) nothing.
 *
 * Fault injection (tests/test_disk_guard.c): stub_disk_full > 0 makes
 * host_free_space() report that many bytes; stub_ioerr is what
 * host_io_error() reports next (the test's host_pwrite() sets it);
 * stub_flush_fail makes host_flush() fail as on a full drive, and
 * stub_flushes counts its calls (tests/test_nvme.c). host_flush() may run
 * on a device thread without the device lock (the AHCI worker,
 * tests/test_ahci_worker.c): stub_flushes and stub_flush_fail are atomic
 * there, and stub_ioerr is per thread, as host_io_error() is. While
 * stub_flush_gate is set, host_flush() (POSIX) sets stub_flush_in and waits
 * for the gate to open, at most 3 s (a host flush that takes long).
 */
#ifndef VSLOP_TESTS_STUB_HOST_DISK_H
#define VSLOP_TESTS_STUB_HOST_DISK_H
#include "core/base.h"
#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <linux/falloc.h>
#endif

static __thread int stub_ioerr;   /* per thread, as the platforms' host_io_error() */
static uint64_t stub_free = UINT64_MAX;   /* what host_free_space() says */
static int stub_flush_fail;
static unsigned stub_flushes;
#ifndef _WIN32   /* the gate is POSIX's host_flush() only */
static int stub_flush_gate, stub_flush_in;   /* atomic */
#endif
int host_io_error(void) { int e = stub_ioerr; stub_ioerr = HOST_IO_OK; return e; }
/* which file: the inode on Linux (tests/test_disk_guard.c swaps files under a disk) */
int host_file_id(HostFile f, uint64_t id[2])
{
#ifndef _WIN32
    struct stat st;
    if (fstat(f, &st) != 0) return 0;
    id[0] = 0; id[1] = (uint64_t)st.st_ino;
    return 1;
#else
    (void)f; (void)id;
    return 0;
#endif
}
uint64_t host_free_space(const char *path, char *vol, size_t voln)
{
    if (vol && voln) snprintf(vol, voln, "(stub drive of %s)", path);
    return stub_free;
}
#ifndef _WIN32
int fallocate(int fd, int mode, off_t offset, off_t len);
int host_punch(HostFile f, uint64_t off, uint64_t n)
{
    if (!n) return 1;
    if (fallocate(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)n) == 0) return 1;
    stub_ioerr = HOST_IO_OTHER;
    return 0;
}
uint64_t host_alloc_size(HostFile f) { struct stat st; return fstat(f, &st) == 0 ? (uint64_t)st.st_blocks * 512u : 0; }
int host_truncate(HostFile f, uint64_t size) { return ftruncate(f, (off_t)size) == 0; }
int host_flush(HostFile f)
{
    (void)f;
    __atomic_add_fetch(&stub_flushes, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&stub_flush_gate, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&stub_flush_in, 1, __ATOMIC_SEQ_CST);
        for (int i = 0; i < 3000 && __atomic_load_n(&stub_flush_gate, __ATOMIC_SEQ_CST); i++) usleep(1000);
        __atomic_store_n(&stub_flush_in, 0, __ATOMIC_SEQ_CST);
    }
    if (__atomic_load_n(&stub_flush_fail, __ATOMIC_SEQ_CST)) { stub_ioerr = HOST_IO_FULL; return 0; }
    return 1;
}
#else
int host_punch(HostFile f, uint64_t off, uint64_t n) { (void)f; (void)off; (void)n; return 0; }
uint64_t host_alloc_size(HostFile f) { (void)f; return 0; }
int host_truncate(HostFile f, uint64_t size) { (void)f; (void)size; return 0; }
int host_flush(HostFile f)
{
    (void)f;
    __atomic_add_fetch(&stub_flushes, 1, __ATOMIC_SEQ_CST);
    return !__atomic_load_n(&stub_flush_fail, __ATOMIC_SEQ_CST);
}
#endif

#endif /* VSLOP_TESTS_STUB_HOST_DISK_H */
