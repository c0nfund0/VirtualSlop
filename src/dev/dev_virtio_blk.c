/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_blk.c - see dev_virtio_blk.h. */
#include "dev/dev_virtio_blk.h"
#include "dev/dev_pci.h"
#include "core/guest_mem.h"
#include "disk/disk_guard.h"
#include "disk/disk_vdi.h"
#include "disk/drives.h"
#include "core/doorbell.h"     /* doorbell_spin_ns(): how long the worker looks before it sleeps */

#define VBLK_HDR    16u
#define VBLK_HELD   (-1)        /* vblk_req(): the request is held (disk_guard.h) */
#define VBLK_GONE   (-2)        /* vblk_req(): the device was reset while the worker had let go of the lock */

struct vb_state vb;   /* -hda's device (00:07.0); the header's `vb` */
/* -drive's extra virtio-blk disks (disk/drives.h), each a device of its
 * own at DRIVE_VBLK_SLOT0 + k. The code below works on *vbc, the device
 * an entry point (notify, reset, poll, retry, a worker) was called for,
 * one per thread; all of it runs with the device lock held, except a
 * worker's host I/O (vblk_io_out()). */
static struct vb_state vbx[DRIVE_VIRTIO_MAX];
static struct vb_state *const vb_all[1 + DRIVE_VIRTIO_MAX] = { &vb, &vbx[0], &vbx[1], &vbx[2] };
static PLAT_TLS struct vb_state *vbc = &vb;
static PLAT_TLS int vb_on_worker;   /* this thread is a device's worker (vblk_worker()) */
#define vb (*vbc)
#define VB_EACH(p) for (int vb_i_ = 0; vb_i_ < 1 + DRIVE_VIRTIO_MAX; vb_i_++) \
                       for (struct vb_state *p = vb_all[vb_i_]; p; p = NULL)
static void vb_pick(VirtioDev *v) { vbc = (struct vb_state *)(void *)v; }   /* v is the struct's first member */

static void vb_p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void vb_p32(uint8_t *p, uint32_t v) { vb_p16(p, v); vb_p16(p + 2, v >> 16); }
static uint32_t vb_g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t vb_g64(const uint8_t *p) { return vb_g32(p) | (uint64_t)vb_g32(p + 4) << 32; }

/* VSLOP_DEBUG=vblk: requests that fail, and the first few of each kind */
static int vb_dbg(void)
{
    static int seen, on;
    return debug_on("vblk", &seen, &on);
}

#ifndef VBLK_EMPTY_DEFAULT
#define VBLK_EMPTY_DEFAULT 0   /* 1: a test build with -virtio-blk-empty on by default */
#endif
int g_vblk_empty = VBLK_EMPTY_DEFAULT;
/* -virtio-blk-empty's disk: no sectors, read-only, no file behind it */
static Disk vblk_empty_disk = { .present = 1, .ro = 1, .ssz = 512 };

int vblk_option(int argc, char **argv, int *i)
{
    if (!strcmp(argv[*i], "-virtio-blk-empty") || !strcmp(argv[*i], "--virtio-blk-empty")) { g_vblk_empty = 1; return 1; }
    if (strcmp(argv[*i], "-hd-bus") && strcmp(argv[*i], "--hd-bus")) return 0;
    if (*i + 1 >= argc) die("-hd-bus: ide, ahci, virtio or nvme");
    const char *b = argv[++*i];
    if (!strcmp(b, "ide")) g_hd_bus = HD_BUS_IDE;
    else if (!strcmp(b, "ahci") || !strcmp(b, "sata")) g_hd_bus = HD_BUS_AHCI;
    else if (!strcmp(b, "virtio")) g_hd_bus = HD_BUS_VIRTIO;
    else if (!strcmp(b, "nvme")) g_hd_bus = HD_BUS_NVME;
    else die("-hd-bus: ide, ahci, virtio or nvme, not %s", b);
    return 1;
}

static int vblk_running(void)
{
    return vb.v.pci && vb.disk && (vb.v.status & VIRTIO_S_DRIVER_OK) && !(vb.v.status & VIRTIO_S_NEEDS_RST) &&
           vio_dma_ok(&vb.v);
}
static int vblk_has(uint64_t f) { return (vb.v.drv_features & f) == f; }

/* The guest-memory ranges of bytes [off, off + n) of the chain's readable
 * (wr = 0) or writable part, into vb.rng. Their count, or -1 if the chain
 * is shorter (cannot happen: the caller sized n from it). */
static int vblk_ranges(const VioChain *c, int wr, uint64_t off, uint64_t n)
{
    uint32_t s0 = wr ? c->nrd : 0, s1 = wr ? c->nrd + c->nwr : c->nrd;
    int k = 0;
    for (uint32_t s = s0; s < s1 && n; s++) {
        uint64_t l = c->seg[s].len;
        if (off >= l) { off -= l; continue; }
        uint64_t take = l - off < n ? l - off : n;
        vb.rng[k].addr = c->seg[s].addr + off;   /* addr + len was checked at pop */
        vb.rng[k].len = (uint32_t)take;
        k++;
        n -= take; off = 0;
    }
    return n ? -1 : k;
}

static uint8_t *vblk_bounce(void)
{
    if (!vb.bounce) vb.bounce = (uint8_t *)malloc(VBLK_BOUNCE);
    return vb.bounce;
}

/* The worker lets go of the device lock for a request's host I/O
 * (docs/DISK_LOCKING.md). Lock held; *g gets the device's generation.
 * 1 = let go: the caller runs only disk_io_*() calls on the image and
 * guest memory it resolved before, checks vblk_gen_moved() between them,
 * and calls vblk_io_back(); 0 = not on the worker: all of it under the
 * lock as before. dma: guest memory is used, and vb.dma tells a reset
 * (vblk_dev_reset()) to wait for it; it does not wait for a flush, which
 * may take the host a second. disk_io_out() keeps disk_reopen() off the
 * image's handles meanwhile. */
static int vblk_io_out(int *g, int dma)
{
    *g = ATOM_LOAD(&vb.gen);
    if (!vb_on_worker) return 0;
    vb.wk_unlocked++;
    ATOM_XCHG(&vb.dma, dma);
    disk_io_out(vb.disk);
    return 1;
}
static void vblk_io_back(void)
{
    ATOM_XCHG(&vb.dma, 0);
    disk_io_back(vb.disk);
}
/* The ranges of a transfer without the lock: memory that can be given back
 * (guest_mem.h) stays while host pointers into it are out. Unpinned under
 * the lock once the transfer is over (vb.dma 0), by the worker or by the
 * reset that waited for it, whichever is first. */
static void vblk_pin(int n)
{
    for (int i = 0; i < n; i++) gpa_pin(vb.rng[i].addr, vb.rng[i].len, 1);
    vb.npin = n;
}
static void vblk_unpin(void)
{
    for (int i = 0; i < vb.npin; i++) gpa_pin(vb.rng[i].addr, vb.rng[i].len, -1);
    vb.npin = 0;
}
static int vblk_gen_moved(int g) { return ATOM_LOAD(&vb.gen) != g; }

/* IN or OUT of n bytes at sector lba; data at chain offset `doff` of the
 * writable (IN) or readable (OUT) part. A status, or VBLK_HELD. */
static int vblk_rw(Disk *d, int out, uint64_t lba, uint64_t doff, uint64_t n)
{
    VioChain *c = &vb.ch;
    if (n % 512 || n > VBLK_REQ_MAX || lba > d->nsec || n / 512 > d->nsec - lba) return VBLK_S_IOERR;
    if (out && d->ro) return VBLK_S_IOERR;
    if (!n) return VBLK_S_OK;
    int nr = vblk_ranges(c, out ? 0 : 1, doff, n), direct = nr > 0;
    for (int i = 0; i < nr && direct; i++) if (vb.rng[i].len % 512) direct = 0;
    if (direct) {   /* whole sectors in every buffer: straight between the image and guest memory */
        for (int i = 0; i < nr; i++)   /* every range resolved under the lock */
            if (!(vb.rp[i] = gpa_ptr(vb.rng[i].addr, vb.rng[i].len))) return VBLK_S_IOERR;
        if (!disk_io_may(d, out, n)) return VBLK_HELD;   /* the machine is held, or below -disk-reserve */
        if (vb_on_worker) vblk_pin(nr);
        int g, un = vblk_io_out(&g, 1), ok = 1, err = HOST_IO_OK;
        uint64_t s = lba;
        for (int i = 0; i < nr && ok; i++) {
            if (un && vblk_gen_moved(g)) break;
            uint32_t cnt = vb.rng[i].len / 512;
            ok = disk_io_rw(d, s, cnt, vb.rp[i], out, &err);   /* a read is held when the drive went away (0.5) */
            s += cnt;
        }
        if (un) { vblk_io_back(); vblk_unpin(); }
        if (un && vblk_gen_moved(g)) return VBLK_GONE;
        int r = disk_io_done(d, out ? DIO_WRITE : DIO_READ, ok ? n : 0, ok, err);
        return r == DISK_HOLD ? VBLK_HELD : r ? VBLK_S_OK : VBLK_S_IOERR;
    }
    uint8_t *b = vblk_bounce();
    if (!b) return VBLK_S_IOERR;
    vb.bounced++;
    for (uint64_t off = 0; off < n; off += VBLK_BOUNCE) {
        uint32_t k = n - off < VBLK_BOUNCE ? (uint32_t)(n - off) : VBLK_BOUNCE;
        if (out) {
            if (vio_read(&vb.v, c, doff + off, b, k) != k) return VBLK_S_IOERR;
            int r = disk_write_hold(d, lba + off / 512, k / 512, b);
            if (r == DISK_HOLD) return VBLK_HELD;
            if (!r) return VBLK_S_IOERR;
        } else {
            int r = disk_read_hold(d, lba + off / 512, k / 512, b);
            if (r == DISK_HOLD) return VBLK_HELD;
            if (!r) return VBLK_S_IOERR;
            if (vio_write(&vb.v, c, doff + off, b, k) != k) return VBLK_S_IOERR;
        }
    }
    return VBLK_S_OK;
}

/* DISCARD / WRITE_ZEROES: 16-byte ranges {sector, num_sectors, flags},
 * every one checked before any is applied. *cost: bytes for the budget. */
static int vblk_ranges_op(Disk *d, int wz, uint64_t n, uint64_t *cost)
{
    uint8_t r[VBLK_DISCARD_SEG * 16];
    if (!vblk_has(wz ? VBLK_F_WRITE_ZEROES : VBLK_F_DISCARD)) return VBLK_S_UNSUPP;
    if (!n || n % 16 || n > sizeof r || d->ro) return VBLK_S_IOERR;
    if (vio_read(&vb.v, &vb.ch, VBLK_HDR, r, n) != n) return VBLK_S_IOERR;
    for (uint64_t i = 0; i < n; i += 16) {
        uint64_t lba = vb_g64(r + i), cnt = vb_g32(r + i + 8);
        uint32_t fl = vb_g32(r + i + 12);
        if (fl & ~(wz ? 1u : 0u)) return VBLK_S_UNSUPP;           /* unmap: write-zeroes only */
        if (cnt > (wz ? VBLK_WZ_MAX : VBLK_DISCARD_MAX) || lba > d->nsec || cnt > d->nsec - lba) return VBLK_S_IOERR;
    }
    uint64_t zb = 0;
    for (uint64_t i = 0; i < n; i += 16) zb += (uint64_t)vb_g32(r + i + 8) * 512;
    uint8_t *z = NULL;
    if (wz) {   /* zeros in sectors: punched out of a raw image when the guest allows unmapping, else written */
        if (!(z = vblk_bounce())) return VBLK_S_IOERR;
        memset(z, 0, VBLK_BOUNCE);
        if (!disk_io_may(d, 1, zb)) return VBLK_HELD;
    }
    int g, un = vblk_io_out(&g, 0), ok = 1, err = HOST_IO_OK;
    for (uint64_t i = 0; i < n && ok; i += 16) {
        uint64_t lba = vb_g64(r + i), cnt = vb_g32(r + i + 8);
        if (!cnt) continue;
        if (un && vblk_gen_moved(g)) break;
        ok = wz ? disk_io_zero(d, lba, cnt, vb_g32(r + i + 12) & 1, z, VBLK_BOUNCE, &err) : disk_io_discard(d, lba, cnt);
    }
    if (un) vblk_io_back();
    if (un && vblk_gen_moved(g)) return VBLK_GONE;
    *cost += 65536 + (wz ? zb : 0);
    if (!wz) return ok ? VBLK_S_OK : VBLK_S_IOERR;
    int rr = disk_io_done(d, DIO_WRITE, ok ? zb : 0, ok, err);
    return rr == DISK_HOLD ? VBLK_HELD : rr ? VBLK_S_OK : VBLK_S_IOERR;
}

/* Run the request in vb.ch. The bytes written into its writable part
 * (status included), or VBLK_HELD. *cost: data bytes moved. */
static int64_t vblk_req(uint64_t *cost)
{
    VioChain *c = &vb.ch;
    Disk *d = vb.disk;
    uint8_t h[VBLK_HDR];
    if (c->rd_len < VBLK_HDR || !c->wr_len) { vio_bad(&vb.v, "virtio-blk request without a header or a status byte"); return 0; }
    if (vio_read(&vb.v, c, 0, h, VBLK_HDR) != VBLK_HDR) return 0;
    uint32_t type = vb_g32(h);
    uint64_t lba = vb_g64(h + 8), wlen = c->wr_len - 1, written = 1;
    int st;
    switch (type) {
    case VBLK_T_IN:
        st = vblk_rw(d, 0, lba, 0, wlen);
        if (st == VBLK_S_OK) { written += wlen; *cost += wlen; }
        break;
    case VBLK_T_OUT:
        st = vblk_rw(d, 1, lba, VBLK_HDR, c->rd_len - VBLK_HDR);
        *cost += c->rd_len - VBLK_HDR;
        break;
    case VBLK_T_FLUSH: {   /* the writes answered before it are in the image already: one at a time, in order */
        if (!vblk_has(VBLK_F_FLUSH)) { st = VBLK_S_UNSUPP; break; }
        if (vb_on_worker) virtq_kick_guest(&vb.v, 0);   /* the requests answered before it do not wait for it */
        int g, un = vblk_io_out(&g, 0), err;
        int ok = disk_io_flush(d, &err);
        if (un) vblk_io_back();
        if (un && vblk_gen_moved(g)) {
            if (!ok) log_once(LOG_WARN, "virtio-blk: the image could not be flushed; the guest dropped the request");
            return VBLK_GONE;
        }
        int r = disk_io_done(d, DIO_FLUSH, 0, ok, err);
        st = r == DISK_HOLD ? VBLK_HELD : r ? VBLK_S_OK : VBLK_S_IOERR;
        break; }
    case VBLK_T_GET_ID: {
        uint8_t id[20] = { 0 };
        snprintf((char *)id, sizeof id, "VSLOP-VD-%04d", d->serial ? d->serial % 10000 : 1);
        uint64_t k = wlen < 20 ? wlen : 20;
        vio_write(&vb.v, c, 0, id, k);
        written += k;
        st = VBLK_S_OK;
        break; }
    case VBLK_T_DISCARD:
    case VBLK_T_WRITE_ZEROES:
        st = vblk_ranges_op(d, type == VBLK_T_WRITE_ZEROES, c->rd_len - VBLK_HDR, cost);
        break;
    default:
        st = VBLK_S_UNSUPP;
        break;
    }
    if (st == VBLK_HELD || st == VBLK_GONE) return st;
    if (st != VBLK_S_OK && vb_dbg())
        fprintf(stderr, "vblk: request type %u sector %llu (%llu/%llu bytes) -> status %d\n", type,
                (unsigned long long)lba, (unsigned long long)c->rd_len, (unsigned long long)c->wr_len, st);
    uint8_t s = (uint8_t)st;
    vio_write(&vb.v, c, wlen, &s, 1);   /* the last writable byte */
    vb.reqs++;
    return (int64_t)written;
}

/* Wake the device's worker: the queue has news (lock held). */
static void vblk_wake(void)
{
    if (!ATOM_XCHG(&vb.wk_kick, 1)) host_event_set(vb.wk_evt);
}

/* The request queue: everything waiting, kicks off meanwhile, at most
 * VBLK_KICK_BYTES; the rest from vblk_poll() (inline), or from the
 * worker's next pass (it lets go of the lock in between). */
static void vblk_run(void)
{
    VirtioDev *v = &vb.v;
    uint64_t moved = 0;
    int any = 0, since = 0;
    vb.more = 0;
    if (!vblk_running() || vb.held) return;
    for (;;) {
        virtq_set_notify(v, 0, 0);
        for (;;) {
            if (moved >= VBLK_KICK_BYTES) { vb.more = 1; goto out; }
            if (vb_on_worker && disk_hold) { vb.more = 1; goto out; }   /* the machine is pausing: vblk_poll() once it runs */
            if (virtq_pop(v, 0, &vb.ch) <= 0) break;
            int64_t w = vblk_req(&moved);
            if (w == VBLK_GONE) goto out;                    /* reset meanwhile: nothing of the request is left */
            if (w == VBLK_HELD) { vb.held = 1; goto out; }   /* ch kept; vblk_retry() runs it again */
            if (!vblk_running()) goto out;
            virtq_push_id(v, 0, vb.ch.head, (uint32_t)w);
            any = 1;
            if (vb_on_worker && ++since >= VBLK_WK_IRQ_EVERY) { virtq_kick_guest(v, 0); since = 0; }   /* keep the guest fed */
        }
        if (!vblk_running() || !virtq_set_notify(v, 0, 1)) break;
    }
out:
    if (any && vblk_running()) virtq_kick_guest(v, 0);
    if (vb.more && vb_on_worker && !disk_hold) { vb.more = 0; ATOM_XCHG(&vb.wk_kick, 1); }   /* another pass, the lock let go first */
    else if (vb.more) kick();   /* CPU 0 to machine_poll() soon */
}

/* A device's worker thread (dev_virtio_blk.h): runs the queue when woken,
 * with the lock held except during each request's host I/O; between
 * passes it looks for news for doorbell_spin_ns() before it sleeps (a
 * guest waiting on one request sends the next within microseconds). */
static void vblk_worker(void *arg)
{
    vbc = (struct vb_state *)arg;
    vb_on_worker = 1;
    for (;;) {
        uint64_t t0 = host_ns(), spin = doorbell_spin_ns();
        while (!ATOM_LOAD(&vb.wk_kick))
            if (host_ns() - t0 >= spin) host_event_wait(vb.wk_evt, 1000);
        LOCK();
        if (ATOM_XCHG(&vb.wk_kick, 0)) {
            vb.wk_run = 1;
            vb.wk_passes++;
            vblk_run();
            vb.wk_run = 0;
        }
        UNLOCK();
    }
}

/* The machine resumes after a held write (disk_guard.h). */
static void vblk_retry_one(void)
{
    if (!vb.held) return;
    vb.held = 0;
    if (!vblk_running()) return;
    uint64_t moved = 0;
    int64_t w = vblk_req(&moved);
    if (w == VBLK_HELD) { vb.held = 1; return; }
    if (!vblk_running()) return;
    virtq_push_id(&vb.v, 0, vb.ch.head, (uint32_t)w);
    virtq_kick_guest(&vb.v, 0);
    if (vb.wk_evt) vblk_wake(); else vblk_run();
}

static void vblk_retry(void)
{
    VB_EACH(p) if (p->v.pci) { vbc = p; vblk_retry_one(); }
}

void vblk_poll(void)
{
    VB_EACH(p) if (p->more && !p->held && !disk_hold) {
        vbc = p;
        if (vb.wk_evt) { vb.more = 0; vblk_wake(); } else vblk_run();
    }
}

void vblk_exit_wait(void) { VB_EACH(p) if (p->disk) disk_io_finish(p->disk); }

int vblk_busy(const char **why)
{
    VB_EACH(p) {
        if (p->held) { *why = "a virtio-blk write is held (the host drive is full)"; return 1; }
        if (p->more || p->wk_run || ATOM_LOAD(&p->wk_kick)) { *why = "virtio-blk requests are in progress"; return 1; }
    }
    return 0;
}

#ifndef VBLK_QUIESCE_WAIT_MS
#define VBLK_QUIESCE_WAIT_MS 5000   /* bounded: a request the disk cannot finish refuses the snapshot, not hangs it */
#endif
int vblk_quiesce(void)
{
    for (int t = 0; ; t += 10) {
        int busy = 0;
        LOCK();
        VB_EACH(p) busy |= p->wk_evt && (p->wk_run || ATOM_LOAD(&p->wk_kick));
        UNLOCK();
        if (!busy) return 1;
        if (t >= VBLK_QUIESCE_WAIT_MS) return 0;
        host_sleep_ms(10);
    }
}

static void vblk_notify(VirtioDev *v, int q)
{
    vb_pick(v);
    vb.notifies++;
    if (q != 0) return;
    if (disk_hold) { vb.more = 1; return; }   /* the machine is pausing: vblk_poll() once it runs again */
    if (vb.wk_evt) vblk_wake(); else vblk_run();
}
/* The guest's reset, or the machine's (lock held): a request the worker
 * runs without the lock is dropped when it takes the lock back (gen), and
 * its transfer into guest memory is waited for (vb.dma: at most one
 * range's host call) - nothing writes the guest's RAM after the reset. */
static void vblk_dev_reset(VirtioDev *v)
{
    vb_pick(v);
    ATOM_ADD(&vb.gen, 1);
    for (int i = 0; ATOM_LOAD(&vb.dma); i++) host_sleep_ms(i < 200 ? 0 : 1);
    vblk_unpin();
    vb.held = 0;   /* the guest gave up on a held request */
    vb.more = 0;
}
static void vblk_pci_add0(void) { virtio_pci_add(&vb_all[0]->v); }
static void vblk_pci_add1(void) { virtio_pci_add(&vb_all[1]->v); }
static void vblk_pci_add2(void) { virtio_pci_add(&vb_all[2]->v); }
static void vblk_pci_add3(void) { virtio_pci_add(&vb_all[3]->v); }
static void (*const vblk_pci_adders[1 + DRIVE_VIRTIO_MAX])(void) = { vblk_pci_add0, vblk_pci_add1, vblk_pci_add2, vblk_pci_add3 };

/* capacity in the configuration space, 512-byte sectors */
static void vblk_capacity(VirtioDev *v, uint64_t nsec)
{
    vb_p32(v->devcfg + 0, (uint32_t)nsec); vb_p32(v->devcfg + 4, (uint32_t)(nsec >> 32));
}

int vblk_disk_grown(const Disk *d)
{
    VB_EACH(p) {
        if (p->disk != d || !p->v.pci) continue;
        vblk_capacity(&p->v, d->nsec);
        p->v.cfg_gen++;   /* a driver between the capacity's two halves reads them again */
        if (!(p->v.status & VIRTIO_S_DRIVER_OK) || (p->v.status & VIRTIO_S_NEEDS_RST)) return 0;
        vio_irq_config(&p->v);
        return 1;
    }
    return 0;
}

/* One device: k = 0 is -hda's (VBLK_SLOT), 1.. -drive's extras. */
static void vblk_register_one(int k, Disk *d)
{
    vbc = vb_all[k];
    vb.disk = d;
    VirtioDev *v = &vb.v;
    v->slot = k ? (uint8_t)(DRIVE_VBLK_SLOT0 + k - 1) : VBLK_SLOT;
    v->virtio_id = 2;
    v->class_rev = 0x01000001u;
    v->bar = 0;
    v->nq = 1;
    v->qmax[0] = VBLK_QSIZE;
    v->dev_features = VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_BLK_SIZE | VBLK_F_TOPOLOGY | VBLK_F_FLUSH |
                      VIRTIO_F_RING_EVENT_IDX;
    if (d->ro) v->dev_features |= VBLK_F_RO;
    else v->dev_features |= VBLK_F_DISCARD | VBLK_F_WRITE_ZEROES;
    uint8_t *cfg = v->devcfg;
    memset(cfg, 0, 60);
    vblk_capacity(v, d->nsec);
    vb_p32(cfg + 8, VBLK_SEG_SIZE);            /* size_max */
    vb_p32(cfg + 12, VBLK_SEG_MAX);            /* seg_max */
    vb_p32(cfg + 20, 512);                     /* blk_size */
    cfg[24] = 3;                               /* physical_block_exp: 4 KB physical blocks */
    vb_p16(cfg + 26, 8);                       /* min_io_size: 8 blocks */
    vb_p16(cfg + 34, 1);                       /* num_queues (read only with MQ) */
    vb_p32(cfg + 36, VBLK_DISCARD_MAX);        /* max_discard_sectors */
    vb_p32(cfg + 40, VBLK_DISCARD_SEG);        /* max_discard_seg */
    vb_p32(cfg + 44, 8);                       /* discard_sector_alignment: 4 KB */
    vb_p32(cfg + 48, VBLK_WZ_MAX);             /* max_write_zeroes_sectors */
    vb_p32(cfg + 52, VBLK_DISCARD_SEG);        /* max_write_zeroes_seg */
    cfg[56] = 1;                               /* write_zeroes_may_unmap */
    v->devcfg_len = 60;
    v->queue_notify = vblk_notify;
    v->doorbell = 1;               /* notifies without an exit (core/doorbell.h) */
    v->dev_reset = vblk_dev_reset;
    virtio_register(v);
    disk_hold_register(vblk_retry);
    pci_add_device(vblk_pci_adders[k]);
    /* the worker (VSLOP_DEBUG=diskinline: none, every request in the notify under the lock, as before 0.7) */
    static int seen, inl;
    if (!debug_on("diskinline", &seen, &inl) && (vb.wk_evt = host_event_new()) && !host_thread(vblk_worker, vbc))
        vb.wk_evt = NULL;   /* no thread: inline */
}

void virtio_blk_register(void)
{
    if (hd.present && hd_bus() == HD_BUS_VIRTIO) vblk_register_one(0, &hd);
    else if (g_vblk_empty) vblk_register_one(0, &vblk_empty_disk);   /* the hard disk stays on AHCI/IDE */
    for (int k = 0; k < DRIVE_VIRTIO_MAX; k++) {
        Disk *d = drive_virtio(k);
        if (d) vblk_register_one(1 + k, d);
    }
    vbc = vb_all[0];
}

/* ---------------------------------------------------------- snapshot
 * Between requests only (snap_dev_check() asks vblk_busy()): the
 * transport; the disk's contents are the image's. Optional section, like
 * VSR0: a machine without the device writes it with present = 0. */
void snap_save_vblk(SnapBuf *out)
{
    vbc = vb_all[0];   /* -hda's; -drive's extras are VBX0 (below) */
    SnapBuf b = { 0 };
    int present = vb.v.pci != NULL && vb.disk != NULL;
    snap_pu8(&b, (uint8_t)present);
    if (present) {
        snap_pu64(&b, vb.disk->nsec);
        snap_put_vio(&b, &vb.v);
    }
    snap_section(out, SNAP_T_VBLK, &b);
}
int snap_load_vblk(SnapRd *r, int apply)
{
    vbc = vb_all[0];
    uint8_t present;
    uint64_t nsec;
    int here = vb.v.pci != NULL && vb.disk != NULL;
    if (!snap_gu8(r, &present)) return 0;
    if (present != here) return snap_fail("the snapshot was taken %s -hd-bus virtio; this machine is %s it",
                                          present ? "with" : "without", here ? "with" : "without");
    if (!present) return 1;
    if (!snap_gu64(r, &nsec)) return 0;
    if (nsec != vb.disk->nsec) return snap_fail("the snapshot's virtio-blk disk has another size");
    VirtioDev *t = (VirtioDev *)malloc(sizeof *t);
    if (!t) return snap_fail("out of memory");
    int ok = snap_get_vio(r, t, &vb.v);
    if (ok && apply) {
        LOCK();
        snap_vio_apply(&vb.v, t);
        vb.held = vb.more = 0;
        ATOM_ADD(&vb.gen, 1);   /* (quiesced first: snap_dev_quiesce()) */
        UNLOCK();
    }
    free(t);
    return ok;
}

/* -drive's extra devices: u8 DRIVE_VIRTIO_MAX, then per device u8 present,
 * and when present u64 sectors and its transport. */
void snap_save_vblkx(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, DRIVE_VIRTIO_MAX);
    for (int k = 1; k <= DRIVE_VIRTIO_MAX; k++) {
        const struct vb_state *p = vb_all[k];
        int present = p->v.pci != NULL && p->disk != NULL;
        snap_pu8(&b, (uint8_t)present);
        if (!present) continue;
        snap_pu64(&b, p->disk->nsec);
        snap_put_vio(&b, &p->v);
    }
    snap_section(out, SNAP_T_VBX, &b);
}
int snap_load_vblkx(SnapRd *r, int apply)
{
    uint8_t n;
    if (!snap_gu8(r, &n) || n != DRIVE_VIRTIO_MAX) return 0;
    VirtioDev *t = (VirtioDev *)malloc(DRIVE_VIRTIO_MAX * sizeof *t);
    if (!t) return snap_fail("out of memory");
    int ok = 1, has[DRIVE_VIRTIO_MAX] = { 0 };
    for (int k = 1; ok && k <= DRIVE_VIRTIO_MAX; k++) {
        const struct vb_state *p = vb_all[k];
        uint8_t present; uint64_t nsec;
        int here = p->v.pci != NULL && p->disk != NULL;
        if (!snap_gu8(r, &present)) { ok = 0; break; }
        if (present != here) { ok = snap_fail("the snapshot's extra virtio-blk drives differ from this machine's (-drive)"); break; }
        if (!present) continue;
        if (!snap_gu64(r, &nsec)) { ok = 0; break; }
        if (nsec != p->disk->nsec) { ok = snap_fail("an extra virtio-blk disk has another size than in the snapshot"); break; }
        ok = snap_get_vio(r, &t[k - 1], &p->v);
        has[k - 1] = 1;
    }
    if (ok && apply) {
        LOCK();
        for (int k = 1; k <= DRIVE_VIRTIO_MAX; k++) {
            if (!has[k - 1]) continue;
            snap_vio_apply(&vb_all[k]->v, &t[k - 1]);
            vb_all[k]->held = vb_all[k]->more = 0;
            ATOM_ADD(&vb_all[k]->gen, 1);
        }
        UNLOCK();
    }
    free(t);
    return ok;
}
const char *snap_vblkx_needed(void)
{
    for (int k = 1; k <= DRIVE_VIRTIO_MAX; k++)
        if (vb_all[k]->v.pci && vb_all[k]->disk)
            return "the snapshot was made by vslop 0.2, which did not save -drive's extra virtio-blk drives; this machine "
                   "has them: take a new snapshot";
    return NULL;
}
