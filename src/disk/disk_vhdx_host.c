/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_vhdx_host.c - see disk_vhdx_host.h. */
#include "disk/disk_vhdx_host.h"
#include "disk/disk_vhdx.h"

struct VhdxDisk {
    Vhdx *v;
    HostFile h;   /* d->h, followed by vhdx_rebind() */
};

static int vh_pread(void *c, uint64_t off, void *buf, uint32_t n) { return host_pread(((struct VhdxDisk *)c)->h, off, buf, n); }
/* (host_io_error() is left to the caller: a full drive decides the hold) */
static int vh_pwrite(void *c, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(((struct VhdxDisk *)c)->h, off, buf, n); }
static int vh_flush(void *c) { return host_flush(((struct VhdxDisk *)c)->h); }
static int vh_resize(void *c, uint64_t size) { return host_truncate(((struct VhdxDisk *)c)->h, size); }
static int vh_random(void *p, size_t n) { return host_random(p, n); }

int vhdx_attach(Disk *d, char *err, size_t errn)
{
    uint8_t id[8];
    int is = host_size(d->h) >= 8 && host_pread(d->h, 0, id, sizeof id) && vhdx_probe(id, sizeof id);
    host_io_error();
    if (!is) return 0;
    if (d->ssz != 512) { snprintf(err, errn, "a VHDX image is a hard disk, not a CD image"); return -1; }
    struct VhdxDisk *x = (struct VhdxDisk *)calloc(1, sizeof *x);
    if (!x) { snprintf(err, errn, "out of memory"); return -1; }
    x->h = d->h;
    int wr = !d->ro;
    VhdxIo io = { vh_pread, wr ? vh_pwrite : NULL, wr ? vh_flush : NULL, wr ? vh_resize : NULL, vh_random, host_size(d->h), x };
    char why[200];
    if (!(x->v = vhdx_open(&io, wr, 0, why, sizeof why))) {
        snprintf(err, errn, "cannot use this VHDX: %s", why);
        free(x);
        return -1;
    }
    VhdxInfo in;
    vhdx_info(x->v, &in);
    if (in.lss != 512) {
        snprintf(err, errn, "this VHDX has 4096-byte logical sectors; vslop's disk controllers show 512-byte ones and "
                 "the guest would not find its partitions: run it with the HCS engine (engine = hcs)");
        vhdx_close(x->v);
        free(x);
        return -1;
    }
    if (in.replayed) fprintf(stderr, "vslop: the VHDX was not closed cleanly: its log was replayed\n");
    d->vhdx = x;
    d->nsec = in.size / 512;
    return 1;
}
int vhdx_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    Vhdx *v = d->vhdx->v;
    if (!wr) return vhdx_read(v, off, buf, n);
    int ok = vhdx_write(v, off, buf, n);
    d->fsize = vhdx_file_size(v);   /* disk_reopen() knows the file by its size */
    return ok;
}
void vhdx_rebind(Disk *d) { if (d->vhdx) d->vhdx->h = d->h; }
void vhdx_detach(Disk *d)
{
    if (!d->vhdx) return;
    if (!vhdx_close(d->vhdx->v)) fprintf(stderr, "vslop: a VHDX's log could not be emptied; its next open replays it\n");
    free(d->vhdx);
    d->vhdx = NULL;
}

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
