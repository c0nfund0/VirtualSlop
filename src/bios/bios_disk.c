/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bios_disk.c - see bios_disk.h. */
#include "bios/bios_disk.h"
#include "core/guest_mem.h"
#include "disk/disk_vdi.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx_host.h"
#include "disk/disk_guard.h"
#include "core/term_filter.h"
#include "core/boot_trace.h"

Disk hd, fd_user, fd, cd;
/* -guest-tools: the guest tools disc (drivers, scripts; tools/make_guest_tools.py),
 * a second, read-only CD drive beside -cdrom: AHCI port 2, or the IDE
 * secondary channel's slave. Never booted from (INT 13h and El Torito use cd). */
Disk tools_cd;
/* Which controller -hda and -cdrom are on: -ahci (1), -ide (0), or by
 * default (-1) the AHCI one with a UEFI firmware (-bios), else IDE. */
int g_ahci = -1;
int ahci_has_disks(void) { return g_ahci > 0 || (g_ahci < 0 && fw_size); }
#ifndef HD_BUS_DEFAULT        /* a test build may change the default (-DHD_BUS_DEFAULT=2: virtio) */
#define HD_BUS_DEFAULT (-1)
#endif
int g_hd_bus = HD_BUS_DEFAULT;
int hd_bus(void) { return g_hd_bus >= 0 ? g_hd_bus : ahci_has_disks() ? HD_BUS_AHCI : HD_BUS_IDE; }
const char *boot_order = "cda";
int et_valid, et_media, et_seg, et_cnt;
uint32_t et_rba;

int (*disk_snap_owner)(const char *path, char *vm, size_t vmn);

/* A disk to be written that the host lets vslop only read. The base of
 * another VM's disk snapshots (made read-only by the snapshot) is refused:
 * the guest would see nothing but write errors, and the owner one fix. */
static void disk_ro_check(const char *path)
{
    char vm[256], shown[256];
    if (disk_snap_owner && disk_snap_owner(path, vm, sizeof vm)) {
        TermFilter tf;   /* vm.cfg's name: untrusted text (SEC-010) */
        memset(&tf, 0, sizeof tf);
        size_t k = 0;
        uint8_t ob[TF_SEQ_MAX + 2];
        for (const char *c = vm; *c; c++) {
            size_t m = term_filter(&tf, (uint8_t)*c, ob);
            if (k + m >= sizeof shown) break;
            memcpy(shown + k, ob, m);
            k += m;
        }
        shown[k] = 0;
        die("%s belongs to a snapshot of VM \"%s\": start that VM, or restore or delete its snapshot "
            "(vslop -snapshot VM list); or give the disk read-only (-drive FILE,ro)", path, shown);
    }
    fprintf(stderr, "\nvslop: WARNING: %s is READ-ONLY: vslop may not write to it\n"
            "vslop: (no write permission, or a read-only file or drive). Every write the guest\n"
            "vslop: makes to this disk will fail as a disk error. Fix the permission and restart\n"
            "vslop: unless that is what you want. (A disk snapshot makes the images it keeps\n"
            "vslop: read-only: then start the VM it belongs to instead.)\n\n", path);
}

int disk_open(Disk *d, const char *path, int rw, uint32_t ssz)
{
    memset(d, 0, sizeof *d);
    d->ssz = ssz;
    if (!vdi_open(d, path, rw)) {   /* a VirtualBox image or VM (disk_vdi.h), a VHD (disk_vhd.h), else a raw image */
        if (!host_open(&d->h, path, rw, &d->ro)) {
            if (d->ro == HOST_OPEN_BUSY) {
                size_t l = strlen(path);
                fprintf(stderr, "vslop: %s%s\n", path, host_open_why(d->ro));
                if (l > 4 && (!strcmp(path + l - 4, ".vhd") || !strcmp(path + l - 4, ".VHD")))   /* a hint only: the lock decided */
                    fprintf(stderr, "vslop: (a VM running on this VHD with the HCS engine, Hyper-V, holds it too: shut that VM down first)\n");
            }
            return 0;
        }
        char why[300];
        int ro = d->ro;
        if (!rw) d->ro = 1;   /* a handle that cannot write: a VHDX's log left by a crash is replayed in memory, not into the file */
        int k = vhdx_attach(d, path, why, sizeof why);
        if (!k) k = vhd_attach(d, path, why, sizeof why);
        if (k < 0) die("%s: %s", path, why);
        if (!k) d->ro = ro;
        if (!k) d->nsec = host_size(d->h) / ssz;
    }
    {   /* the file written: a VDI chain's top image */
        const char *p = d->vdi && !d->vdi->mem && d->vdi->path ? d->vdi->path : path;
        size_t n = strlen(p) + 1;
        if ((d->path = (char *)malloc(n))) memcpy(d->path, p, n);
    }
    if (!d->nsec) fprintf(stderr, "vslop: warning: %s is empty (smaller than one %u-byte sector); the guest sees a 0-byte disk\n", path, ssz);
    if (d->ro && rw) disk_ro_check(path);
    d->present = 1;
    disk_note_ids(d);
    return 1;
}
void disk_note_ids(Disk *d)
{
    if (!d->vdi) {
        d->fid_ok = host_file_id(d->h, d->fid);
        d->fsize = host_size(d->h);
        return;
    }
    vdi_note_ids(d->vdi);
}
/* Does f still answer? One byte from its start (a dead handle fails). */
static int disk_answers(HostFile f)
{
    uint8_t b;
    int ok = host_pread(f, 0, &b, 1);
    host_io_error();
    return ok;
}
int disk_reopen(Disk *d, char *why, size_t n)
{
    if (!d->present) return 1;
    if (d->unlocked_io) return 0;   /* its handles are in use without the lock: the next retry */
    if (d->vdi) {
        for (Vdi *v = d->vdi; v; v = v->parent) {
            if (!v->has_h || v->mem) continue;
            int r = vdi_reopen(v, why, n);
            if (r <= 0) return r;
        }
        return 1;
    }
    if (disk_answers(d->h)) return 1;   /* a passing failure: the same handle works again */
    HostFile h;
    int ro = 0;
    if (!d->path || !host_open(&h, d->path, !d->ro, &ro)) return 0;
    if (!disk_file_readable(h) || (ro && !d->ro)) {   /* back but not ready (disk_vdi.c) */
        host_close(h);
        snprintf(why, n, "%s is there again but %s yet (a locked drive? unlock it): waiting", d->path,
                 ro && !d->ro ? "opens only read-only" : "cannot be read");
        return 0;
    }
    uint64_t id[2];
    int same = host_size(h) == d->fsize &&
               (!d->fid_ok || (host_file_id(h, id) && id[0] == d->fid[0] && id[1] == d->fid[1]));
    if (!same) {
        host_close(h);
        snprintf(why, n, "%s is there again but is not the same file: not used (put the right one back)", d->path);
        return -1;
    }
    host_close(d->h);
    d->h = h;
    vhd_rebind(d);
    vhdx_rebind(d);
    fprintf(stderr, "vslop: %s opened again (its drive is back)\n", d->path);
    return 1;
}
/* ------------------------------------------------- CD disc changes */
int cd_media_open(Disk *nd, const char *path, char *err, size_t errn)
{
    memset(nd, 0, sizeof *nd);
    int ro = 0;
    if (!host_open(&nd->h, path, 0, &ro)) { snprintf(err, errn, "cannot open the disc image%s", host_open_why(ro)); return 0; }
    uint64_t n = host_size(nd->h) / 2048;
    /* READ CAPACITY gives the last sector in 32 bits; an empty file is no disc */
    if (!n || n > 0xFFFFFFFFull) {
        host_close(nd->h);
        snprintf(err, errn, "not a CD image: %s", n ? "larger than 8 TB" : "smaller than one 2048-byte sector");
        return 0;
    }
    size_t k = strlen(path) + 1;
    if (!(nd->path = (char *)malloc(k))) { host_close(nd->h); snprintf(err, errn, "out of memory"); return 0; }
    memcpy(nd->path, path, k);
    nd->nsec = n; nd->ssz = 2048; nd->ro = 1; nd->present = 1;
    return 1;
}
int cd_media_swap(Disk *d, const Disk *nd, Disk *old)
{
    memset(old, 0, sizeof *old);
    if ((d != &cd && d != &tools_cd) || !d->drive || d->vdi) return 0;
    int drive = d->drive, serial = d->serial;
    unsigned gen = d->media_gen + 1;
    *old = *d;
    if (nd) *d = *nd; else memset(d, 0, sizeof *d);
    d->drive = drive; d->serial = serial; d->media_gen = gen;
    return 1;
}
void cd_media_close(Disk *old)
{
    if (!old->present) return;
    host_close(old->h);
    free(old->path);
    memset(old, 0, sizeof *old);
}
int cd_auto_unit = -1;
void cd_auto_remove(void)
{
    if (cd_auto_unit < 0) return;
    Disk old;
    if (cd_media_swap(&cd, NULL, &old)) cd_media_close(&old);
    cd.drive = 0;
    cd_auto_unit = -1;
}
void hd_geom(Disk *d)
{
    d->heads = 16; d->spt = 63;
    uint64_t c = d->nsec / (16 * 63);
    d->cyl = (uint32_t)(c < 1 ? 1 : c > 1024 ? 1024 : c);
}
void fd_geom(Disk *d)
{
    static const struct { uint64_t sz; int c, h, s, t; } t[] = {
        {163840,40,1,8,1},{184320,40,1,9,1},{327680,40,2,8,1},{368640,40,2,9,1},
        {737280,80,2,9,3},{1228800,80,2,15,2},{1474560,80,2,18,4},{2949120,80,2,36,5} };
    uint64_t bytes = d->nsec * 512;
    int k = 6;
    for (int i = 0; i < 8; i++) if (t[i].sz == bytes) k = i;
    d->cyl = t[k].c; d->heads = t[k].h; d->spt = t[k].s; d->type = t[k].t;
}
/* Totals for VSLOP_DEBUG=stat: is the guest still using its disks? */
uint64_t disk_st_rd, disk_st_wr, disk_st_rd_b, disk_st_wr_b, disk_st_fail;
static int disk_rw_do(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr);
static int disk_rw_count(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr)
{
    disk_io_wait(d);   /* a device thread's unlocked request on the same image first (INT 13h on hd) */
    uint64_t t0 = BT_ON() ? host_ns() : 0;   /* VSLOP_DEBUG=boot */
    int ok = disk_rw_do(d, lba, cnt, buf, wr);
    if (t0) bt_disk(wr, ok ? (uint64_t)cnt * d->ssz : 0, host_ns() - t0);
    if (!ok) disk_st_fail++;
    else if (wr) { disk_st_wr++; disk_st_wr_b += (uint64_t)cnt * d->ssz; }
    else { disk_st_rd++; disk_st_rd_b += (uint64_t)cnt * d->ssz; }
    return ok;
}
/* Callers that cannot wait (INT 13h, reads): a refused host write is the
 * guest's error; with -werror stop the machine pauses all the same. */
int disk_rw(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr)
{
    if (!wr) return disk_rw_count(d, lba, cnt, buf, 0);
    host_io_error();   /* forget older failures */
    if (disk_rw_count(d, lba, cnt, buf, 1)) return 1;
    int k = host_io_error();
    if (k != HOST_IO_OK) disk_guard_failed(d, k, 0);
    return 0;
}
int disk_write_hold(Disk *d, uint64_t lba, uint32_t cnt, const uint8_t *buf)
{
    if (!d->present || d->ro) return 0;
    if (!g_werror_stop) return disk_rw(d, lba, cnt, (uint8_t *)buf, 1) && (!d->wt || disk_flush(d));
    if (!disk_guard_may_write(d, (uint64_t)cnt * d->ssz)) return DISK_HOLD;
    host_io_error();
    if (disk_rw_count(d, lba, cnt, (uint8_t *)buf, 1) && (!d->wt || disk_flush(d))) return 1;
    int k = host_io_error();
    if (k == HOST_IO_OK) return 0;    /* not the host's doing: a bad range, a full in-memory overlay */
    return disk_guard_failed(d, k, 1) ? DISK_HOLD : 0;
}
int disk_read_hold(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf)
{
    if (!g_werror_stop || !d->present) return disk_rw(d, lba, cnt, buf, 0);
    if (!disk_guard_may_read()) return DISK_HOLD;
    host_io_error();
    if (disk_rw_count(d, lba, cnt, buf, 0)) return 1;
    int k = host_io_error();
    return k == HOST_IO_GONE && disk_guard_failed(d, k, 1) ? DISK_HOLD : 0;
}

/* TRIM. Raw images: holes punched (zeros afterwards). VDI: vdi_discard().
 * Failures to free space are not errors: the guest only gave a hint. */
int disk_discard(Disk *d, uint64_t lba, uint64_t cnt)
{
    if (!d->present || d->ro || lba > d->nsec || cnt > d->nsec - lba) return 0;
    if (!cnt) return 1;
    uint64_t off = d->off + lba * d->ssz, n = cnt * d->ssz;
    if (d->vdi) return vdi_discard(d, off, n);
    if (!disk_flat(d)) return 1;   /* a dynamic VHD, a VHDX: blocks are not given back (disk_vhd.h, disk_vhdx.h) */
    host_punch(d->h, off, n);
    host_io_error();
    return 1;
}
int disk_flat(const Disk *d) { return !d->vdi && !d->vhdx && (!d->vhd || !d->vhd->dyn); }
int disk_flush(Disk *d)
{
    if (!d->present || d->ro) return 1;
    if (d->vdi) return d->vdi->mem || !d->vdi->has_h ? 1 : host_flush(d->vdi->h);
    return host_flush(d->h);
}
/* ------------------------------------------- device threads (bios_disk.h) */
void disk_io_wait(Disk *d)
{
    for (int i = 0; ATOM_LOAD(&d->io_busy); i++) host_sleep_ms(i < 200 ? 0 : 1);
}
int disk_io_may(Disk *d, int wr, uint64_t bytes)
{
    if (!g_werror_stop || !d->present) return 1;
    return wr ? !d->ro && disk_guard_may_write(d, bytes) : disk_guard_may_read();
}
void disk_io_out(Disk *d)
{
    d->unlocked_io++;
    ATOM_ADD(&d->io_busy, 1);
    UNLOCK();
}
void disk_io_back(Disk *d)
{
    ATOM_ADD(&d->io_busy, -1);   /* before the lock: a waiter in disk_io_wait() holds it */
    LOCK();
    d->unlocked_io--;
}
void disk_io_finish(Disk *d)
{
    for (int i = 0; i < 500 && ATOM_LOAD(&d->io_busy); i++) host_sleep_ms(10);
}
int disk_io_rw(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr, int *err)
{
    if (wr && (!d->present || d->ro)) { *err = HOST_IO_OK; return 0; }
    host_io_error();   /* (per thread) */
    uint64_t t0 = BT_ON() ? host_ns() : 0;   /* VSLOP_DEBUG=boot (bt_disk(): any thread) */
    int ok = disk_rw_do(d, lba, cnt, buf, wr);
    if (ok && wr && d->wt) ok = disk_flush(d);   /* ATA's write cache off; never set for these devices */
    if (t0) bt_disk(wr, ok ? (uint64_t)cnt * d->ssz : 0, host_ns() - t0);
    *err = ok ? HOST_IO_OK : host_io_error();
    return ok;
}
int disk_io_flush(Disk *d, int *err)
{
    host_io_error();
    int ok = disk_flush(d);
    *err = ok ? HOST_IO_OK : host_io_error();
    return ok;
}
int disk_io_discard(Disk *d, uint64_t lba, uint64_t cnt)
{
    int ok = disk_discard(d, lba, cnt);
    return ok;
}
int disk_io_zero(Disk *d, uint64_t lba, uint64_t cnt, int unmap, const uint8_t *zeros, uint32_t zn, int *err)
{
    *err = HOST_IO_OK;
    uint32_t per = d->ssz ? zn / d->ssz : 0;
    if (!d->present || d->ro || !per || lba > d->nsec || cnt > d->nsec - lba) return 0;
    host_io_error();
    int ok = 1, done = 0;
    if (unmap && disk_flat(d)) {   /* a raw image or a fixed VHD: holes read as zeros */
        done = host_punch(d->h, d->off + lba * d->ssz, cnt * d->ssz);
        host_io_error();      /* not supported here: write them */
    }
    for (uint64_t s = 0; !done && ok && s < cnt; s += per) {
        uint32_t k = cnt - s < per ? (uint32_t)(cnt - s) : per;
        ok = disk_rw_do(d, lba + s, k, (uint8_t *)(uintptr_t)zeros, 1);
    }
    if (!ok) *err = host_io_error();
    return ok;
}
int disk_io_done(Disk *d, int kind, uint64_t bytes, int ok, int err)
{
    if (kind != DIO_FLUSH) {
        if (!ok) disk_st_fail++;
        else if (kind == DIO_WRITE) { disk_st_wr++; disk_st_wr_b += bytes; }
        else { disk_st_rd++; disk_st_rd_b += bytes; }
    }
    if (ok) return 1;
    if (err == HOST_IO_OK) return 0;   /* not the host's doing: a bad range, a full in-memory overlay */
    if (kind == DIO_READ) return g_werror_stop && err == HOST_IO_GONE && disk_guard_failed(d, err, 1) ? DISK_HOLD : 0;
    if (kind == DIO_WRITE && !g_werror_stop) { disk_guard_failed(d, err, 0); return 0; }
    return disk_guard_failed(d, err, 1) ? DISK_HOLD : 0;   /* a write, or a flush (held with -werror report too, as before) */
}

static int disk_rw_do(Disk *d, uint64_t lba, uint32_t cnt, uint8_t *buf, int wr)
{
    /* SECURITY.md SEC-008: lba is guest-controlled (INT 13h AH=42h/43h's
     * packet carries a 64-bit LBA) and "lba + cnt" wraps for lba near 2^64,
     * same class of bug as SEC-001/SEC-002's address checks - no sum, so
     * nothing to wrap. */
    if (!d->present || lba > d->nsec || cnt > d->nsec - lba || (wr && d->ro)) return 0;
    /* review D17: the byte count must fit the 32 bits it is passed in,
     * whatever the caller checked (it wrapped: 2^23 + 1 sectors of 512 bytes
     * moved 512 bytes and reported success) */
    if ((uint64_t)cnt * d->ssz > UINT32_MAX) return 0;
    uint64_t off = d->off + lba * d->ssz;
    uint32_t n = (uint32_t)((uint64_t)cnt * d->ssz);
    if (d->vdi) return vdi_rw(d, off, buf, n, wr);
    if (d->vhdx) return vhdx_rw(d, off, buf, n, wr);
    if (!disk_flat(d)) return vhd_rw(d, off, buf, n, wr);
    return wr ? host_pwrite(d->h, off, buf, n) : host_pread(d->h, off, buf, n);
}

int last13;
void fail(Regs *r, int code) { SETH(r->rax, code); last13 = code; CF_SET(r); }
void okr(Regs *r) { SETH(r->rax, 0); last13 = 0; CF_CLR(r); }

void int13(Regs *r)
{
    uint8_t ah = H8(r->rax), dl = L8(r->rdx);
    Disk *d = NULL;
    if (dl == 0x80 && hd.present) d = &hd;
    else if (dl == 0x00 && fd.present) d = &fd;
    else if (dl == 0xE0 && cd.present) d = &cd;
    switch (ah) {
    case 0x00: if (!d) fail(r, 1); else okr(r); break;
    case 0x01: SETH(r->rax, last13); CF_CLR(r); break;
    case 0x02: case 0x03: case 0x04: {
        if (!d || d == &cd) { fail(r, 1); break; }
        uint32_t cnt = L8(r->rax), cyl = H8(r->rcx) | ((L8(r->rcx) & 0xC0u) << 2);
        uint32_t sec = L8(r->rcx) & 0x3F, head = H8(r->rdx);
        if (!cnt || !sec || sec > d->spt || head >= d->heads || cyl >= d->cyl) { fail(r, 4); break; }
        uint64_t lba = ((uint64_t)cyl * d->heads + head) * d->spt + sec - 1;
        if (ah == 4) { if (lba + cnt <= d->nsec) okr(r); else fail(r, 4); break; }
        uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rbx);
        uint8_t *g = gpa_low(a, (uint64_t)cnt * 512);
        if (!g) { fail(r, 9); break; }
        if (disk_rw(d, lba, cnt, g, ah == 3)) { okr(r); SETL(r->rax, cnt); }
        else fail(r, ah == 3 && d->ro ? 3 : 4);
        break; }
    case 0x08:
        if (!d || d == &cd) { fail(r, 1); break; }
        SETW(r->rax, 0);
        SETH(r->rcx, (d->cyl - 1) & 0xFF);
        SETL(r->rcx, d->spt | (((d->cyl - 1) >> 2) & 0xC0));
        SETH(r->rdx, d->heads - 1);
        SETL(r->rdx, 1);
        if (d == &fd) { SETL(r->rbx, fd.type); set_seg(&r->es, 0xF000); SETW(r->rdi, 0x0B00); }
        /* hard disk: ES:DI and BX are left alone, as real BIOSes do; DOS
         * programs keep variables in DI (FreeDOS FDISK fails otherwise) */
        CF_CLR(r);
        break;
    case 0x15:
        if (!d || d == &cd) { fail(r, 1); break; }
        if (d == &hd) { SETH(r->rax, 3); SETW(r->rcx, (uint32_t)d->nsec >> 16); SETW(r->rdx, (uint32_t)d->nsec); }
        else SETH(r->rax, 1);
        CF_CLR(r);
        break;
    case 0x16: SETH(r->rax, 0); CF_CLR(r); break;
    case 0x41:
        if (!d || dl < 0x80) { fail(r, 1); break; }
        SETW(r->rbx, 0xAA55); SETH(r->rax, 0x30); SETW(r->rcx, 5); CF_CLR(r);
        break;
    case 0x42: case 0x43: case 0x44: case 0x47: {
        if (!d || dl < 0x80) { fail(r, 1); break; }
        if (ah >= 0x44) { okr(r); break; }
        uint32_t pk = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
        if (!chk(pk, 16)) { fail(r, 1); break; }
        uint32_t cnt = rd16(pk + 2);
        uint64_t lba = rd32(pk + 8) | ((uint64_t)rd32(pk + 12) << 32);
        uint64_t a = (rd16(pk + 4) == 0xFFFF && rd16(pk + 6) == 0xFFFF && rd8(pk) >= 0x18)
                     ? (rd32(pk + 0x10) | ((uint64_t)rd32(pk + 0x14) << 32))
                     : (((uint32_t)rd16(pk + 6) << 4) + rd16(pk + 4));
        uint8_t *g = gpa_low(a, (uint64_t)cnt * d->ssz);
        if (!g) { fail(r, 9); break; }
        if (!cnt || disk_rw(d, lba, cnt, g, ah == 0x43)) okr(r); else fail(r, 4);
        break; }
    case 0x48: {
        if (!d || dl < 0x80) { fail(r, 1); break; }
        uint32_t b = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
        if (!chk(b, 0x1A) || rd16(b) < 0x1A) { fail(r, 1); break; }
        wr16(b, 0x1A);
        wr16(b + 2, d == &hd ? 2 : 0);
        wr32(b + 4, d == &hd ? d->cyl : 0xFFFFFFFFu);
        wr32(b + 8, d == &hd ? d->heads : 0xFFFFFFFFu);
        wr32(b + 12, d == &hd ? d->spt : 0xFFFFFFFFu);
        wr32(b + 16, (uint32_t)d->nsec); wr32(b + 20, (uint32_t)(d->nsec >> 32));
        wr16(b + 24, (uint16_t)d->ssz);
        okr(r);
        break; }
    case 0x4B:
        if (!et_valid || dl < 0x80) { fail(r, 1); break; }
        if (L8(r->rax) == 1) {
            uint32_t b = ((uint32_t)r->ds.Selector << 4) + W16(r->rsi);
            uint8_t *g = gpa_low(b, 0x13);
            if (g) {
                memset(g, 0, 0x13);
                wr8(b, 0x13); wr8(b + 1, (uint8_t)et_media); wr8(b + 2, 0xE0);
                wr32(b + 4, et_rba); wr16(b + 0xC, (uint16_t)et_seg); wr16(b + 0xE, (uint16_t)et_cnt);
            }
        }
        okr(r);
        break;
    default: fail(r, 1); break;
    }
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ------------------------------------------------------------ disks
 * Which disks are attached and their sizes; refused if this machine's
 * differ. Contents are not saved (file comment). */
static Disk *const snap_disks[] = { &hd, &fd, &cd, &tools_cd };
#define SNAP_NDISKS ((int)(sizeof snap_disks / sizeof snap_disks[0]))
void snap_save_disks(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu32(&b, (uint32_t)SNAP_NDISKS);
    for (int i = 0; i < SNAP_NDISKS; i++) {
        snap_pu8(&b, (uint8_t)(snap_disks[i]->present != 0));
        snap_pu64(&b, snap_disks[i]->present ? snap_disks[i]->nsec : 0);
        snap_pu32(&b, snap_disks[i]->present ? snap_disks[i]->ssz : 0);
    }
    snap_section(out, SNAP_T_DISK, &b);
}
int snap_load_disks(SnapRd *r, int apply)
{
    static const char *const nm[] = { "-hda", "-fda", "-cdrom", "-guest-tools" };
    uint32_t n;
    (void)apply;
    if (!snap_gu32(r, &n) || n != (uint32_t)SNAP_NDISKS) return 0;
    for (int i = 0; i < SNAP_NDISKS; i++) {
        uint8_t p; uint64_t ns; uint32_t ssz;
        if (!snap_gu8(r, &p) || !snap_gu64(r, &ns) || !snap_gu32(r, &ssz)) return 0;
        const Disk *d = snap_disks[i];
        if (d == &cd && cd_auto_unit >= 0) {
            /* the empty drive -cd-drive adds: its disc is not the machine's (none is named at start), so
             * one in it or not when the snapshot was taken changes nothing; with one either way the guest
             * is told the disc changed, and reads what is in the drive now */
            if (apply && (p || d->present)) cd.media_gen++;
            continue;
        }
        if (p != (d->present != 0))
            return snap_fail("the snapshot was taken %s %s; this machine has %s", p ? "with" : "without", nm[i], d->present ? "one" : "none");
        if (p && (ns != d->nsec || ssz != d->ssz))
            return snap_fail("%s is not the disk the snapshot was taken with (%llu sectors of %u bytes, here %llu of %u)", nm[i],
                             (unsigned long long)ns, ssz, (unsigned long long)d->nsec, d->ssz);
    }
    return 1;
}
