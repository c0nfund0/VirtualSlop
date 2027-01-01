/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_vhdx_host.c - see disk_vhdx_host.h. */
#include "disk/disk_vhdx_host.h"
#include "disk/disk_vhdx.h"

static int vh_random(void *p, size_t n) { return host_random(p, n); }
/* vhdx_attach(), vhdx_rw(), vhdx_rebind(), vhdx_detach(): disk_chain.c (a VHDX may be the top of a chain) */

int vhdx_is_name(const char *name)
{
    size_t n = strlen(name);
    if (n < 6) return 0;
    const char *e = name + n - 5;
    return e[0] == '.' && (e[1] | 0x20) == 'v' && (e[2] | 0x20) == 'h' && (e[3] | 0x20) == 'd' && (e[4] | 0x20) == 'x';
}
int vhdx_create_file(const char *path, uint64_t size, char *err, size_t errn)
{
    if (host_path_exists(path)) { snprintf(err, errn, "%s exists already", path); return 0; }
    uint8_t *b;
    size_t n;
    if (!vhdx_build(size, 0, vh_random, &b, &n, err, errn)) return 0;
    int ok = host_save_file(path, b, n);
    free(b);
    if (!ok) snprintf(err, errn, "cannot write %s%s", path, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
    return ok;
}
