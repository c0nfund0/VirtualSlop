/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_nvme.c - see dev_nvme.h. */
#include "dev/dev_nvme.h"
#include "core/bus.h"
#include "core/guest_mem.h"
#include "disk/disk_guard.h"
#include "core/boot_trace.h"
#include "core/doorbell.h"     /* doorbell_spin_ns(): how long the worker looks before it sleeps */

struct nvme_state nv;
static PLAT_TLS int nv_on_worker;   /* this thread is the controller's worker (nv_worker()) */

/* registers */
#define R_CAP    0x00u
#define R_VS     0x08u
#define R_INTMS  0x0Cu
#define R_INTMC  0x10u
#define R_CC     0x14u
#define R_CSTS   0x1Cu
#define R_AQA    0x24u
#define R_ASQ    0x28u
#define R_ACQ    0x30u
#define R_DB     0x1000u
#define R_MSIX_TAB 0x2000u
#define R_MSIX_PBA 0x3000u
#define CC_EN    1u
#define CSTS_RDY 1u
#define CSTS_CFS 2u
#define CSTS_SHST_BUSY (1u << 2)
#define CSTS_SHST_DONE (2u << 2)
#define CSTS_SHST_MASK (3u << 2)
#define NVME_VS  0x00010400u                  /* 1.4 */
#define AEN_NS_ATTR 0x100u                     /* OAES and feature 0Bh, bit 8: Namespace Attribute Notices */
#define LOG_CHANGED_NS 0x04u                   /* log page: Changed Namespace List */
#define PAGE     4096u

/* statuses: (status code type << 8) | status code; DNR is added on errors */
#define ST_OK            0x000
#define ST_BAD_OPC       0x001
#define ST_BAD_FIELD     0x002
#define ST_XFER_ERR      0x004
#define ST_INTERNAL      0x006
#define ST_BAD_NS        0x00B
#define ST_SEQ_ERR       0x00C
#define ST_PRP_OFFSET    0x013
#define ST_NS_WP         0x020
#define ST_LBA_RANGE     0x080
#define ST_CQ_INVALID    0x100
#define ST_QID_INVALID   0x101
#define ST_QSIZE_INVALID 0x102
#define ST_AER_LIMIT     0x105
#define ST_IV_INVALID    0x108
#define ST_LOG_INVALID   0x109
#define ST_QDEL_INVALID  0x10C
#define ST_NOT_SAVEABLE  0x10D
#define ST_WRITE_FAULT   0x280
#define ST_READ_ERR      0x281
#define ST_HELD          (-1)                   /* the command is held (disk_guard.h) */
#define ST_NO_CQE        (-2)                   /* no completion now (an Asynchronous Event Request) */
#define ST_GONE          (-3)                   /* the controller was reset (or the queue deleted) while the
                                                 * worker had let go of the lock: no completion */

#define NVME_SEG_MAX (NVME_XFER_MAX / PAGE + 1)
typedef struct { uint64_t a, n; } NvSeg;

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void pu16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void pu32(uint8_t *p, uint32_t v) { pu16(p, v); pu16(p + 2, v >> 16); }
static void pu64(uint8_t *p, uint64_t v) { pu32(p, (uint32_t)v); pu32(p + 4, (uint32_t)(v >> 32)); }
static void pstr(uint8_t *p, size_t n, const char *s)   /* ASCII, space padded */
{
    size_t l = strlen(s);
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(i < l ? s[i] : ' ');
}

static int nv_ready(void) { return nv.pci && nv.disk && (nv.csts & (CSTS_RDY | CSTS_CFS)) == CSTS_RDY; }
static int nv_dma_ok(void) { return nv.pci && (nv.pci->cfg[0x04] & 4); }
static uint32_t cc_iosqes(void) { return nv.cc >> 16 & 15; }
static uint32_t cc_iocqes(void) { return nv.cc >> 20 & 15; }

/* The guest broke the controller's rules in a way no status can carry (a
 * queue it set up cannot be read): Controller Fatal Status, nothing more
 * runs until it resets the controller. */
static void nv_fatal(const char *why)
{
    if (!(nv.csts & CSTS_CFS)) log_limit(4, LOG_WARN, "nvme: %s; controller fatal status until the guest resets it", why);
    nv.csts |= CSTS_CFS;
}

/* ---------------------------------------------------------- interrupts */
static void nv_intx_update(void)
{
    if (!nv.pci) return;
    int level = 0;
    if (!pci_msix_on(nv.pci) && !(nv.intms & 1))
        for (int i = 0; i < NVME_NQ; i++) {
            const NvmeCq *c = &nv.cq[i];
            if (c->on && c->ien && c->head != c->tail) level = 1;
        }
    pci_irq(nv.pci, level);
}
/* After a batch: one MSI-X message per completion queue that got entries. */
static void nv_irqs(void)
{
    int msix = nv.pci && pci_msix_on(nv.pci);
    for (int i = 0; i < NVME_NQ; i++) {
        NvmeCq *c = &nv.cq[i];
        if (!c->irq_due) continue;
        c->irq_due = 0;
        if (msix && c->on && c->ien) pci_msix_send(&nv.msix, c->iv);
    }
    nv_intx_update();
}

/* ---------------------------------------------------------- queues */
static int cq_full(const NvmeCq *c) { return (c->tail + 1) % c->size == c->head; }

/* Is [base, base + n * esz) page-aligned guest RAM? */
static int nv_ring_ok(uint64_t base, uint32_t n, uint32_t esz)
{
    return base && !(base & (PAGE - 1)) && gpa_snap_ok(base, (uint64_t)n * esz);   /* a snapshot's rings too */
}

/* The completion of command `cmd` taken from SQ sqid: status st, DW0 dw0.
 * The entry's last dword, with the phase bit, is written last. */
static void nv_post(uint16_t sqid, const uint8_t *cmd, int st, uint32_t dw0)
{
    const NvmeSq *s = &nv.sq[sqid];
    NvmeCq *c = &nv.cq[s->cqid];
    if (!c->on) return;
    uint8_t *e = gpa_ptr(c->base + (uint64_t)c->tail * 16, 16);
    if (!e) { nv_fatal("a completion queue is not in RAM"); return; }
    uint32_t sf = (uint32_t)st & 0x7FFu;
    if (sf) sf |= 0x4000u;                    /* Do Not Retry: nothing here gets better by retrying */
    uint8_t w[12];
    pu32(w, dw0); pu32(w + 4, 0); pu32(w + 8, s->head | (uint32_t)sqid << 16);
    memcpy(e, w, 12);
    gm_fence();
    gm_st32(e + 12, le16(cmd + 2) | (uint32_t)c->phase << 16 | sf << 17);
    if (++c->tail == c->size) { c->tail = 0; c->phase ^= 1; }
    c->irq_due = 1;
}

/* ---------------------------------------------------------- data */
/* The guest pages of a transfer of len bytes (PRP1, PRP2), merged where
 * contiguous, into seg[] (*n of them). A status. */
static int nv_prp(uint64_t prp1, uint64_t prp2, uint64_t len, NvSeg *seg, int *n)
{
    *n = 0;
    if (!len) return ST_OK;
    if (len > NVME_XFER_MAX) return ST_BAD_FIELD;
    if (prp1 & 3) return ST_PRP_OFFSET;
    uint64_t first = PAGE - (prp1 & (PAGE - 1));
    if (first > len) first = len;
    seg[0].a = prp1; seg[0].n = first; *n = 1;
    uint64_t rem = len - first;
    if (!rem) return ST_OK;
#define SEG_ADD(addr, cnt) do { NvSeg *l_ = &seg[*n - 1]; \
        if (l_->n <= UINT64_MAX - l_->a && l_->a + l_->n == (addr)) l_->n += (cnt); \
        else { if (*n >= (int)NVME_SEG_MAX) return ST_BAD_FIELD; seg[*n].a = (addr); seg[*n].n = (cnt); (*n)++; } } while (0)
    if (rem <= PAGE) {
        if (prp2 & (PAGE - 1)) return ST_PRP_OFFSET;
        SEG_ADD(prp2, rem);
        return ST_OK;
    }
    uint64_t list = prp2;
    if (list & 7) return ST_PRP_OFFSET;
    for (int pages = 0; rem; pages++) {
        if (pages >= NVME_PRP_PAGES) return ST_BAD_FIELD;
        uint8_t ent[PAGE];
        uint32_t room = (uint32_t)((PAGE - (list & (PAGE - 1))) / 8);
        uint64_t need = (rem + PAGE - 1) / PAGE;
        uint32_t take = need <= room ? (uint32_t)need : room - 1, nread = need <= room ? take : room;
        if (!gpa_read(list, ent, (uint64_t)nread * 8)) return ST_XFER_ERR;   /* the list copied once */
        for (uint32_t i = 0; i < take; i++) {
            uint64_t e = le64(ent + 8 * i), k = rem < PAGE ? rem : PAGE;
            if (e & (PAGE - 1)) return ST_PRP_OFFSET;
            SEG_ADD(e, k);
            rem -= k;
        }
        if (rem) {
            list = le64(ent + 8 * (room - 1));
            if (list & (PAGE - 1)) return ST_PRP_OFFSET;   /* a chained list starts a page */
        }
    }
#undef SEG_ADD
    return ST_OK;
}

static uint8_t *nv_bounce(void)
{
    if (!nv.bounce) nv.bounce = (uint8_t *)malloc(NVME_XFER_MAX);
    return nv.bounce;
}

/* Small controller-to-guest or guest-to-controller transfers (Identify,
 * logs, range lists): exactly len bytes between buf and the PRPs. */
static int nv_xfer(const uint8_t *cmd, void *buf, uint64_t len, int to_guest)
{
    NvSeg seg[3];   /* len <= PAGE: at most two pages, PRP2 never a list */
    int n, st;
    if (len > PAGE) return ST_BAD_FIELD;
    st = nv_prp(le64(cmd + 24), le64(cmd + 32), len, seg, &n);   /* len <= PAGE: PRP2 is a page, never a list */
    if (st) return st;
    uint8_t *b = (uint8_t *)buf;
    for (int i = 0; i < n; i++) {
        if (to_guest ? !gpa_write(seg[i].a, b, seg[i].n) : !gpa_read(seg[i].a, b, seg[i].n)) return ST_XFER_ERR;
        b += seg[i].n;
    }
    return ST_OK;
}

/* The worker lets go of the device lock for a command's host I/O
 * (docs/DISK_LOCKING.md), as virtio-blk's vblk_io_out(): lock held, *g
 * the controller's generation; 1 = let go (only disk_io_*() calls on the
 * image and guest memory resolved before, nv_gen_moved() between them,
 * then nv_io_back()), 0 = not on the worker: under the lock as before.
 * dma: guest memory is used, so a reset waits for it (nv.dma); it does not
 * wait for a flush, which may take the host a second. */
static int nv_io_out(int *g, int dma)
{
    *g = ATOM_LOAD(&nv.gen);
    if (!nv_on_worker) return 0;
    nv.wk_unlocked++;
    ATOM_XCHG(&nv.dma, dma);
    disk_io_out(nv.disk);
    return 1;
}
static void nv_io_back(void)
{
    ATOM_XCHG(&nv.dma, 0);
    disk_io_back(nv.disk);
}
/* The ranges of nv_io()'s seg[] a transfer without the lock uses: memory
 * that can be given back (guest_mem.h) stays while host pointers into it
 * are out. Unpinned under the lock once the transfer is over (nv.dma 0), by
 * the worker or by the reset that waited for it, whichever is first. */
static const NvSeg *nv_pinned;
static void nv_pin(const NvSeg *seg, int n)
{
    for (int i = 0; i < n; i++) gpa_pin(seg[i].a, seg[i].n, 1);
    nv_pinned = seg; nv.npin = n;
}
static void nv_unpin(void)
{
    for (int i = 0; i < nv.npin; i++) gpa_pin(nv_pinned[i].a, nv_pinned[i].n, -1);
    nv.npin = 0;
}
static int nv_gen_moved(int g) { return ATOM_LOAD(&nv.gen) != g; }
/* disk_io_done()'s answer as a status */
static int nv_done_st(int r, int fail) { return r == DISK_HOLD ? ST_HELD : r ? ST_OK : fail; }

static int nv_flush(Disk *d)
{
    if (nv_on_worker) nv_irqs();   /* the commands answered before it do not wait for it */
    int g, un = nv_io_out(&g, 0), err;
    int ok = disk_io_flush(d, &err);
    if (un) nv_io_back();
    if (un && nv_gen_moved(g)) {
        if (!ok) log_once(LOG_WARN, "nvme: the image could not be flushed; the guest dropped the command");
        return ST_GONE;
    }
    return nv_done_st(disk_io_done(d, DIO_FLUSH, 0, ok, err), ST_WRITE_FAULT);
}

static void nv_wake(void)
{
    if (!ATOM_XCHG(&nv.wk_kick, 1)) host_event_set(nv.wk_evt);
}
/* CC.SHN: the data to stable storage, then CSTS.SHST says done (lock held).
 * On the worker with the lock let go; a reset or a new enable meanwhile
 * clears nv.shn, another notification sets it to 1 again. */
static void nv_shutdown(void)
{
    while (nv.shn == 1) {
        nv.shn = 2;
        int g, un = nv_io_out(&g, 0), err;
        int ok = disk_io_flush(nv.disk, &err);
        if (un) nv_io_back();
        if (nv.shn != 2) continue;
        nv.shn = 0;
        if (!ok) log_once(LOG_WARN, "nvme: the image could not be flushed at the guest's shutdown");
        nv.csts = (nv.csts & ~CSTS_SHST_MASK) | CSTS_SHST_DONE;
    }
}

/* Read or write bytes at block lba through seg[] (nv_io()'s). */
static int nv_rw(Disk *d, int wr, uint64_t lba, const NvSeg *seg, int n, uint64_t bytes)
{
    int direct = 1;
    for (int i = 0; i < n; i++) if (seg[i].n % 512) direct = 0;
    if (direct) {   /* whole sectors in every range: straight between the image and guest memory */
        static uint8_t *rp[NVME_SEG_MAX];   /* the ranges as host pointers, resolved under the lock */
        for (int i = 0; i < n; i++) if (!(rp[i] = gpa_ptr(seg[i].a, seg[i].n))) return ST_XFER_ERR;
        if (!disk_io_may(d, wr, bytes)) return ST_HELD;   /* the machine is held, or below -disk-reserve */
        if (nv_on_worker) nv_pin(seg, n);
        int g, un = nv_io_out(&g, 1), ok = 1, err = HOST_IO_OK;
        for (int i = 0; i < n && ok; i++) {
            if (un && nv_gen_moved(g)) break;
            uint32_t cnt = (uint32_t)(seg[i].n / 512);
            ok = disk_io_rw(d, lba, cnt, rp[i], wr, &err);
            lba += cnt;
        }
        if (un) { nv_io_back(); nv_unpin(); }
        if (un && nv_gen_moved(g)) return ST_GONE;
        return nv_done_st(disk_io_done(d, wr ? DIO_WRITE : DIO_READ, ok ? bytes : 0, ok, err), wr ? ST_WRITE_FAULT : ST_READ_ERR);
    }
    uint8_t *b = nv_bounce();
    if (!b) return ST_INTERNAL;
    nv.bounced++;
    uint64_t o = 0;
    if (wr) {
        for (int i = 0; i < n; o += seg[i].n, i++) if (!gpa_read(seg[i].a, b + o, seg[i].n)) return ST_XFER_ERR;
        int r = disk_write_hold(d, lba, (uint32_t)(bytes / 512), b);
        if (r == DISK_HOLD) return ST_HELD;
        return r ? ST_OK : ST_WRITE_FAULT;
    }
    int r = disk_read_hold(d, lba, (uint32_t)(bytes / 512), b);
    if (r == DISK_HOLD) return ST_HELD;
    if (!r) return ST_READ_ERR;
    for (int i = 0; i < n; o += seg[i].n, i++) if (!gpa_write(seg[i].a, b + o, seg[i].n)) return ST_XFER_ERR;
    return ST_OK;
}

/* Zeros in blocks [lba, lba + cnt): punched out of a raw image when the
 * guest allows deallocating (holes read as zeros), else written. */
static int nv_zero(Disk *d, uint64_t lba, uint64_t cnt, int deac)
{
    uint8_t *b = nv_bounce();
    if (!b) return ST_INTERNAL;
    memset(b, 0, NVME_XFER_MAX);
    if (!disk_io_may(d, 1, cnt * 512)) return ST_HELD;
    int g, un = nv_io_out(&g, 0), err;
    int ok = disk_io_zero(d, lba, cnt, deac, b, NVME_XFER_MAX, &err);
    if (un) nv_io_back();
    if (un && nv_gen_moved(g)) return ST_GONE;
    return nv_done_st(disk_io_done(d, DIO_WRITE, ok ? cnt * 512 : 0, ok, err), ST_WRITE_FAULT);
}

/* Dataset Management: up to 256 ranges {attributes, blocks, LBA}, all
 * checked before any is applied; only deallocate does anything. */
static int nv_dsm(Disk *d, const uint8_t *cmd)
{
    uint8_t r[256 * 16];
    uint32_t nr = (le32(cmd + 40) & 0xFF) + 1, attr = le32(cmd + 44);
    if (d->ro) return ST_NS_WP;
    int st = nv_xfer(cmd, r, (uint64_t)nr * 16, 0);
    if (st) return st;
    if (!(attr & 4)) return ST_OK;            /* hints only (integral read/write) */
    for (uint32_t i = 0; i < nr; i++) {
        uint64_t lba = le64(r + 16 * i + 8), cnt = le32(r + 16 * i + 4);
        if (lba > d->nsec || cnt > d->nsec - lba) return ST_LBA_RANGE;
    }
    int g, un = nv_io_out(&g, 0), ok = 1;
    for (uint32_t i = 0; i < nr && ok; i++) {
        uint64_t lba = le64(r + 16 * i + 8), cnt = le32(r + 16 * i + 4);
        if (un && nv_gen_moved(g)) break;
        if (cnt) ok = disk_io_discard(d, lba, cnt);
    }
    if (un) nv_io_back();
    if (un && nv_gen_moved(g)) return ST_GONE;
    return ok ? ST_OK : ST_INTERNAL;
}

/* An NVM command. *cost: data bytes, for the budget. */
static int nv_io(const uint8_t *cmd, uint64_t *cost)
{
    Disk *d = nv.disk;
    uint8_t opc = cmd[0];
    uint32_t nsid = le32(cmd + 4), cdw12 = le32(cmd + 48);
    uint64_t slba = le64(cmd + 40), nlb = (uint64_t)(cdw12 & 0xFFFF) + 1;
    if (cmd[1] & 0xC3) return ST_BAD_FIELD;   /* fused, or SGLs */
    if (nsid != 1 && !(opc == 0x00 && nsid == 0xFFFFFFFFu)) return ST_BAD_NS;
    switch (opc) {
    case 0x00:   /* Flush */
        *cost += 65536;
        return nv_flush(d);
    case 0x01:   /* Write */
    case 0x02: { /* Read */
        int wr = opc == 0x01, n, st;
        uint64_t bytes = nlb * 512;
        static NvSeg seg[NVME_SEG_MAX];
        if (bytes > NVME_XFER_MAX) return ST_BAD_FIELD;
        if (slba > d->nsec || nlb > d->nsec - slba) return ST_LBA_RANGE;
        if (wr && d->ro) return ST_NS_WP;
        if ((st = nv_prp(le64(cmd + 24), le64(cmd + 32), bytes, seg, &n))) return st;
        *cost += bytes;
        st = nv_rw(d, wr, slba, seg, n, bytes);
        if (st) return st;   /* (ST_GONE, ST_HELD too) */
        if (wr) { nv.wr_bytes += bytes; nv.wr_cmds++; } else { nv.rd_bytes += bytes; nv.rd_cmds++; }
        if (wr && ((cdw12 & (1u << 30)) || !(nv.f_vwc & 1))) return nv_flush(d);   /* FUA, or no write cache */
        return ST_OK; }
    case 0x08:   /* Write Zeroes */
        if (d->ro) return ST_NS_WP;
        if (slba > d->nsec || nlb > d->nsec - slba) return ST_LBA_RANGE;
        *cost += nlb * 512;
        return nv_zero(d, slba, nlb, (cdw12 >> 25) & 1);
    case 0x09:   /* Dataset Management */
        *cost += 65536;
        return nv_dsm(d, cmd);
    default:
        return ST_BAD_OPC;
    }
}

/* ---------------------------------------------------------- admin */
static void nv_ngid(uint8_t *g)   /* the namespace's NGUID: fixed per disk serial */
{
    static const uint8_t base[12] = { 'V', 'S', 'L', 'O', 'P', '-', 'N', 'V', 'M', 'E', 0, 1 };
    memcpy(g, base, 12);
    pu32(g + 12, nv.disk->serial ? (uint32_t)nv.disk->serial : 1u);
}
static int nv_serial(void) { return nv.disk->serial ? nv.disk->serial % 10000 : 1; }

static void nv_id_ctrl(uint8_t *b)
{
    char sn[24];
    snprintf(sn, sizeof sn, "VSLOP-NV-%04d", nv_serial());
    pu16(b + 0, 0x1B36); pu16(b + 2, 0x1AF4);             /* VID, SSVID */
    pstr(b + 4, 20, sn);
    pstr(b + 24, 40, "VirtualSlop NVMe Disk");
    pstr(b + 64, 8, "1.0");
    b[72] = 6;                                            /* RAB */
    b[77] = NVME_MDTS;
    pu32(b + 80, NVME_VS);
    pu32(b + 92, AEN_NS_ATTR);                            /* OAES: the namespace's size may change (nvme_disk_grown()) */
    b[111] = 1;                                           /* CNTRLTYPE: I/O controller */
    b[258] = 3;                                           /* ACL: 4 Aborts */
    b[259] = NVME_AER_MAX - 1;                            /* AERL */
    b[260] = 0x03;                                        /* FRMW: one slot, read-only */
    b[262] = 0;                                           /* ELPE: one error log entry */
    pu16(b + 266, 0x157); pu16(b + 268, 0x175);           /* WCTEMP 70 C, CCTEMP 100 C */
    b[512] = 0x66; b[513] = 0x44;                         /* SQES, CQES: 64 and 16 bytes */
    pu32(b + 516, 1);                                     /* NN */
    pu16(b + 520, nv.disk->ro ? 0 : 0x0C);                /* ONCS: Dataset Management, Write Zeroes */
    b[525] = 1;                                           /* VWC: a volatile write cache */
    char nqn[64];
    snprintf(nqn, sizeof nqn, "nqn.2026-12.io.github.virtualslop:nvme:%s", sn);
    memcpy(b + 768, nqn, strlen(nqn));                    /* SUBNQN */
    pu16(b + 2048, 2500);                                 /* PSD0: 25 W max */
}
static void nv_id_ns(uint8_t *b)
{
    uint64_t n = nv.disk->nsec;
    pu64(b + 0, n); pu64(b + 8, n); pu64(b + 16, n);      /* NSZE, NCAP, NUSE */
    b[24] = 0x10;                                         /* NSFEAT: OPTPERF (NPWG...) */
    b[25] = 0; b[26] = 0;                                 /* NLBAF, FLBAS: one format */
    pu16(b + 64, 7); pu16(b + 66, 7); pu16(b + 68, 7); pu16(b + 70, 7); pu16(b + 72, 7);   /* NPWG..NOWS: 4 KB */
    nv_ngid(b + 104);
    b[130] = 9;                                           /* LBAF0: 512-byte blocks */
}

static int nv_identify(const uint8_t *cmd)
{
    uint8_t b[PAGE];
    uint32_t nsid = le32(cmd + 4), cns = le32(cmd + 40) & 0xFF;
    memset(b, 0, sizeof b);
    switch (cns) {
    case 0x00:
        if (nsid == 1) nv_id_ns(b);
        else if (nsid != 0xFFFFFFFFu) return ST_BAD_NS;
        else { b[130] = 9; b[24] = 0x10; }               /* the capabilities every namespace shares */
        break;
    case 0x01: nv_id_ctrl(b); break;
    case 0x02:
        if (nsid >= 0xFFFFFFFEu) return ST_BAD_NS;
        if (nsid < 1) pu32(b, 1);
        break;
    case 0x03:
        if (nsid != 1) return ST_BAD_NS;
        b[0] = 2; b[1] = 16;                              /* NIDT NGUID, NIDL 16 */
        nv_ngid(b + 4);
        break;
    default: return ST_BAD_FIELD;
    }
    return nv_xfer(cmd, b, PAGE, 1);
}

/* The Namespace Attribute Changed event (a notice, 02h/00h, about the
 * Changed Namespace List): completes one outstanding Asynchronous Event
 * Request when the guest enabled the notice. Sent once per read of that
 * log, as the specification masks an event type until its log is read;
 * what cannot be sent yet (no request outstanding, the notice not
 * enabled, the queue full) stays due and is looked at after every batch. */
static void nv_events(void)
{
    if (!nv.ns_changed || nv.ns_sent || !nv.naer || !(nv.f_aec & AEN_NS_ATTR)) return;
    if (!nv_ready() || !nv_dma_ok() || nv.held || !nv.cq[0].on || cq_full(&nv.cq[0])) return;
    uint8_t cmd[4] = { 0x0C, 0, 0, 0 };
    pu16(cmd + 2, nv.aer_cid[0]);
    nv.naer--;
    memmove(nv.aer_cid, nv.aer_cid + 1, nv.naer * sizeof nv.aer_cid[0]);
    nv.ns_sent = 1;
    nv_post(0, cmd, ST_OK, 0x02u | 0x00u << 8 | LOG_CHANGED_NS << 16);
}

int nvme_disk_grown(void)
{
    if (!nv_ready()) return 0;                /* the driver reads the size when it starts the controller */
    nv.ns_changed = 1;
    nv_events();
    nv_irqs();
    return (nv.f_aec & AEN_NS_ATTR) != 0;
}

static int nv_get_log(const uint8_t *cmd)
{
    uint8_t b[PAGE];
    uint32_t c10 = le32(cmd + 40), lid = c10 & 0xFF;
    uint64_t len = ((uint64_t)(c10 >> 16 | (le32(cmd + 44) & 0xFFFF) << 16) + 1) * 4;
    uint64_t off = le64(cmd + 48), size;
    memset(b, 0, sizeof b);
    switch (lid) {
    case 0x01: size = 64; break;                          /* error information: no errors */
    case 0x02: {                                          /* SMART / health */
        size = 512;
        pu16(b + 1, 0x0137);                              /* composite temperature: 38 C */
        b[3] = 100; b[4] = 10;                            /* available spare, threshold */
        pu64(b + 32, nv.rd_bytes / 512000);               /* data units (1000 blocks) read, written */
        pu64(b + 48, nv.wr_bytes / 512000);
        pu64(b + 64, nv.rd_cmds); pu64(b + 80, nv.wr_cmds);
        break; }
    case 0x03:                                            /* firmware slots */
        size = 512;
        b[0] = 1;
        pstr(b + 8, 8, "1.0");
        break;
    case LOG_CHANGED_NS:                                  /* up to 1024 namespace IDs, then zeros */
        size = PAGE;
        if (nv.ns_changed) pu32(b, 1);
        break;
    default: return ST_LOG_INVALID;
    }
    if (len > PAGE || (off & 3) || off >= size) return ST_BAD_FIELD;
    memmove(b, b + off, (size_t)(size - off));
    memset(b + (size - off), 0, (size_t)(PAGE - (size - off)));
    int st = nv_xfer(cmd, b, len, 1);
    if (!st && lid == LOG_CHANGED_NS && !(c10 >> 15 & 1)) nv.ns_changed = nv.ns_sent = 0;   /* read (Retain Asynchronous Event off) */
    return st;
}

static int nv_features(const uint8_t *cmd, int set, uint32_t *dw0)
{
    uint32_t c10 = le32(cmd + 40), c11 = le32(cmd + 44), fid = c10 & 0xFF, sel = (c10 >> 8) & 7;
    if (set && (c10 >> 31)) return ST_NOT_SAVEABLE;
    if (!set && sel == 3) {   /* supported capabilities: changeable, not saveable, not per namespace */
        if (fid < 1 || fid > 0x0B || fid == 3) return ST_BAD_FIELD;
        *dw0 = 2;
        return ST_OK;
    }
    uint32_t *f;
    switch (fid) {
    case 0x01: f = &nv.f_arb; break;
    case 0x02: if (set && (c11 & 0x1F)) return ST_BAD_FIELD; f = &nv.f_pm; break;   /* power state 0 only */
    case 0x04: {
        uint32_t tsel = (c11 >> 16) & 15, thsel = (c11 >> 20) & 3;
        if (tsel != 0 || thsel > 1) return ST_BAD_FIELD;
        f = thsel ? &nv.f_tmp_under : &nv.f_tmp_over;
        if (set) *f = c11 & 0xFFFF;
        *dw0 = *f;
        return ST_OK; }
    case 0x05: if (set && (c11 >> 16 & 1)) return ST_BAD_FIELD; f = &nv.f_err; break;
    case 0x06: f = &nv.f_vwc; c11 &= 1; break;
    case 0x07:
        if (set) {
            uint32_t ns = (c11 & 0xFFFF) + 1, nc = (c11 >> 16) + 1;
            if ((c11 & 0xFFFF) == 0xFFFF || c11 >> 16 == 0xFFFF) return ST_BAD_FIELD;
            for (int i = 1; i < NVME_NQ; i++) if (nv.sq[i].on || nv.cq[i].on) return ST_SEQ_ERR;
            nv.nsq = (uint16_t)(ns < NVME_IOQ_MAX ? ns : NVME_IOQ_MAX);
            nv.ncq = (uint16_t)(nc < NVME_IOQ_MAX ? nc : NVME_IOQ_MAX);
            nv.nq_set = 1;
        }
        *dw0 = (uint32_t)(nv.nsq - 1) | (uint32_t)(nv.ncq - 1) << 16;
        return ST_OK;
    case 0x08: f = &nv.f_coal; c11 &= 0xFFFF; break;
    case 0x09: {
        uint32_t iv = c11 & 0xFFFF;
        if (iv >= NVME_NVEC) return ST_BAD_FIELD;
        if (set) nv.f_ivc[iv] = c11 & 0x1FFFF;
        *dw0 = nv.f_ivc[iv] | iv;
        return ST_OK; }
    case 0x0A: f = &nv.f_wa; c11 &= 1; break;
    case 0x0B: f = &nv.f_aec; break;
    default: return ST_BAD_FIELD;
    }
    if (set) *f = c11;
    *dw0 = *f;
    return ST_OK;
}

static int nv_create_cq(const uint8_t *cmd)
{
    uint32_t c10 = le32(cmd + 40), c11 = le32(cmd + 44), qid = c10 & 0xFFFF, n = (c10 >> 16) + 1, iv = c11 >> 16;
    uint64_t base = le64(cmd + 24);
    if (qid < 1 || qid > nv.ncq || nv.cq[qid].on) return ST_QID_INVALID;
    if (n < 2 || n > NVME_QSIZE_MAX) return ST_QSIZE_INVALID;
    if (!(c11 & 1) || cc_iocqes() != 4) return ST_BAD_FIELD;          /* contiguous only; 16-byte entries */
    if (iv >= NVME_NVEC) return ST_IV_INVALID;
    if (base & (PAGE - 1)) return ST_PRP_OFFSET;
    if (!nv_ring_ok(base, n, 16)) return ST_BAD_FIELD;
    NvmeCq *c = &nv.cq[qid];
    memset(c, 0, sizeof *c);
    c->base = base; c->size = n; c->iv = (uint16_t)iv; c->ien = (uint8_t)(c11 >> 1 & 1); c->phase = 1; c->on = 1;
    return ST_OK;
}
static int nv_create_sq(const uint8_t *cmd)
{
    uint32_t c10 = le32(cmd + 40), c11 = le32(cmd + 44), qid = c10 & 0xFFFF, n = (c10 >> 16) + 1, cqid = c11 >> 16;
    uint64_t base = le64(cmd + 24);
    if (cqid < 1 || cqid >= NVME_NQ || !nv.cq[cqid].on) return ST_CQ_INVALID;
    if (qid < 1 || qid > nv.nsq || nv.sq[qid].on) return ST_QID_INVALID;
    if (n < 2 || n > NVME_QSIZE_MAX) return ST_QSIZE_INVALID;
    if (!(c11 & 1) || cc_iosqes() != 6) return ST_BAD_FIELD;
    if (base & (PAGE - 1)) return ST_PRP_OFFSET;
    if (!nv_ring_ok(base, n, 64)) return ST_BAD_FIELD;
    NvmeSq *s = &nv.sq[qid];
    memset(s, 0, sizeof *s);
    s->base = base; s->size = n; s->cqid = (uint16_t)cqid; s->on = 1;
    return ST_OK;
}
static int nv_delete(const uint8_t *cmd, int cq)
{
    uint32_t qid = le32(cmd + 40) & 0xFFFF;
    if (qid < 1 || qid >= NVME_NQ || !(cq ? nv.cq[qid].on : nv.sq[qid].on)) return ST_QID_INVALID;
    if (cq) {
        for (int i = 1; i < NVME_NQ; i++) if (nv.sq[i].on && nv.sq[i].cqid == qid) return ST_QDEL_INVALID;
        memset(&nv.cq[qid], 0, sizeof nv.cq[qid]);
        nv_intx_update();
    } else {
        if (nv.wk_run && nv.wk_sq == qid) ATOM_ADD(&nv.gen, 1);   /* the worker's command of it: dropped, no completion */
        memset(&nv.sq[qid], 0, sizeof nv.sq[qid]);   /* no command of it is held: nothing runs while one is */
    }
    return ST_OK;
}

static int nv_admin(const uint8_t *cmd, uint32_t *dw0)
{
    if (cmd[1] & 0xC3) return ST_BAD_FIELD;   /* fused, or SGLs */
    switch (cmd[0]) {
    case 0x00: return nv_delete(cmd, 0);
    case 0x01: return nv_create_sq(cmd);
    case 0x02: return nv_get_log(cmd);
    case 0x04: return nv_delete(cmd, 1);
    case 0x05: return nv_create_cq(cmd);
    case 0x06: return nv_identify(cmd);
    case 0x08: *dw0 = 1; return ST_OK;        /* Abort: "not aborted" (every command is finished or held) */
    case 0x09: return nv_features(cmd, 1, dw0);
    case 0x0A: return nv_features(cmd, 0, dw0);
    case 0x0C:                                 /* Asynchronous Event Request: kept for nv_events() */
        if (nv.naer >= NVME_AER_MAX) return ST_AER_LIMIT;
        nv.aer_cid[nv.naer++] = le16(cmd + 2);
        return ST_NO_CQE;
    default: return ST_BAD_OPC;
    }
}

/* ---------------------------------------------------------- the engine */
/* Every submission queue in turn, admin first, until empty, its
 * completion queue full or the budget used up (the rest from the poll). */
static void nv_run(void)
{
    uint64_t bytes = 0;
    uint32_t cmds = 0, since = 0;
    nv.more = 0;
    if (!nv_ready() || !nv_dma_ok() || nv.held) goto out;
    for (uint16_t q = 0; q < NVME_NQ; q++) {
        NvmeSq *s = &nv.sq[q];
        while (s->on && s->head != s->tail && nv_ready()) {
            NvmeCq *c = &nv.cq[s->cqid];
            uint8_t cmd[64];
            uint32_t dw0 = 0;
            if (!c->on || cq_full(c)) break;   /* a CQ head doorbell runs it again */
            if (bytes >= NVME_KICK_BYTES || cmds >= NVME_KICK_CMDS) { nv.more = 1; goto out; }
            if (nv_on_worker && disk_hold) { nv.more = 1; goto out; }   /* the machine is pausing: nvme_poll() once it runs */
            if (!gpa_read(s->base + (uint64_t)s->head * 64, cmd, 64)) { nv_fatal("a submission queue is not in RAM"); goto out; }
            s->head = (s->head + 1) % s->size;
            cmds++;
            nv.wk_sq = q;
            int st = q ? nv_io(cmd, &bytes) : nv_admin(cmd, &dw0);
            if (st == ST_GONE) goto out;   /* reset or queue deleted meanwhile: nothing of the command is left */
            if (st == ST_HELD) { nv.held = 1; nv.held_sq = q; memcpy(nv.held_cmd, cmd, 64); goto out; }
            if (st == ST_NO_CQE) continue;
            if (st && q) log_debug("nvme", "nvme: I/O command %02X on queue %u -> status %03X", cmd[0], q, (unsigned)st);
            if (st && !q) log_debug("nvme", "nvme: admin command %02X -> status %03X", cmd[0], (unsigned)st);
            nv_post(q, cmd, st, dw0);
            if (nv_on_worker && ++since >= NVME_WK_IRQ_EVERY) { nv_irqs(); since = 0; }   /* keep the guest fed */
        }
    }
out:
    if (nv.shn && nv_on_worker && !nv.more && !nv.held) {
        if (disk_hold) nv.more = 1;
        else nv_shutdown();
    }
    nv_events();
    nv_irqs();
    if (nv.more && nv_on_worker && !disk_hold) { nv.more = 0; ATOM_XCHG(&nv.wk_kick, 1); }   /* another pass, the lock let go first */
    else if (nv.more) kick();   /* CPU 0 to machine_poll() soon */
}

/* The controller's worker thread (dev_nvme.h): runs the queues when woken,
 * the lock held except during each I/O command's host I/O; looks for news
 * for doorbell_spin_ns() between passes before it sleeps. */
static void nv_worker(void *arg)
{
    (void)arg;
    nv_on_worker = 1;
    for (;;) {
        uint64_t t0 = host_ns(), spin = doorbell_spin_ns();
        while (!ATOM_LOAD(&nv.wk_kick))
            if (host_ns() - t0 >= spin) host_event_wait(nv.wk_evt, 1000);
        LOCK();
        if (ATOM_XCHG(&nv.wk_kick, 0)) {
            nv.wk_run = 1;
            nv.wk_passes++;
            nv_run();
            nv.wk_run = 0;
        }
        UNLOCK();
    }
}

/* The machine resumes after a held command (disk_guard.h). */
static void nv_retry(void)
{
    if (!nv.held) return;
    nv.held = 0;
    if (!nv_ready() || !nv.sq[nv.held_sq].on) return;
    uint64_t bytes = 0;
    uint32_t dw0 = 0;
    int st = nv.held_sq ? nv_io(nv.held_cmd, &bytes) : nv_admin(nv.held_cmd, &dw0);
    if (st == ST_HELD) { nv.held = 1; return; }
    nv_post(nv.held_sq, nv.held_cmd, st, dw0);
    if (nv.wk_evt) { nv_irqs(); nv_wake(); } else nv_run();
}

void nvme_poll(void)
{
    if (nv.more && !nv.held && !disk_hold) {
        if (nv.wk_evt) { nv.more = 0; nv_wake(); } else nv_run();
    }
}

void nvme_exit_wait(void) { if (nv.disk) disk_io_finish(nv.disk); }

int nvme_busy(const char **why)
{
    if (nv.held) { *why = "an NVMe command is held (the host drive is full or gone)"; return 1; }
    if (nv.more || nv.shn || nv.wk_run || ATOM_LOAD(&nv.wk_kick)) { *why = "NVMe commands are in progress"; return 1; }
    return 0;
}

#ifndef NVME_QUIESCE_WAIT_MS
#define NVME_QUIESCE_WAIT_MS 5000   /* bounded: a command the disk cannot finish refuses the snapshot, not hangs it */
#endif
int nvme_quiesce(void)
{
    for (int t = 0; ; t += 10) {
        LOCK();
        int busy = nv.wk_evt && (nv.wk_run || ATOM_LOAD(&nv.wk_kick));
        UNLOCK();
        if (!busy) return 1;
        if (t >= NVME_QUIESCE_WAIT_MS) return 0;
        host_sleep_ms(10);
    }
}

/* ---------------------------------------------------------- registers */
static void nv_feat_defaults(void)
{
    nv.nsq = nv.ncq = NVME_IOQ_MAX;
    nv.nq_set = 0;
    nv.f_arb = nv.f_pm = nv.f_tmp_under = nv.f_err = nv.f_coal = nv.f_wa = nv.f_aec = 0;
    nv.f_tmp_over = 0x157;
    nv.f_vwc = 1;
    memset(nv.f_ivc, 0, sizeof nv.f_ivc);
}
/* Controller reset (CC.EN 1 -> 0, or the machine's): queues, held work,
 * outstanding events and features gone; AQA, ASQ and ACQ stay. */
static void nv_ctrl_reset(void)
{
    /* a command the worker runs without the lock is dropped when it takes
     * the lock back, and its transfer into guest memory is waited for (at
     * most one range's host call): nothing writes the guest's RAM after it */
    ATOM_ADD(&nv.gen, 1);
    for (int i = 0; ATOM_LOAD(&nv.dma); i++) host_sleep_ms(i < 200 ? 0 : 1);
    nv_unpin();
    memset(nv.sq, 0, sizeof nv.sq);
    memset(nv.cq, 0, sizeof nv.cq);
    nv.naer = 0;
    nv.ns_changed = nv.ns_sent = 0;           /* the guest identifies the namespace again */
    nv.held = 0;
    nv.more = 0;
    nv.shn = 0;
    nv.intms = 0;
    nv_feat_defaults();
    nv.csts = 0;   /* not ready, no fatal status, shutdown state normal */
    nv_intx_update();
}
static void nv_enable(void)
{
    uint32_t asqs = (nv.aqa & 0xFFF) + 1, acqs = (nv.aqa >> 16 & 0xFFF) + 1;
    nv.csts &= ~CSTS_SHST_MASK;               /* SHST: normal again */
    nv.shn = 0;
    if ((nv.cc >> 4 & 7) || (nv.cc >> 7 & 15) || (nv.cc >> 11 & 7) || asqs < 2 || acqs < 2 ||
        !nv_ring_ok(nv.asq, asqs, 64) || !nv_ring_ok(nv.acq, acqs, 16)) {
        nv_fatal("the guest enabled the controller with an unusable set-up (CC, AQA, ASQ or ACQ)");
        return;
    }
    nv.sq[0] = (NvmeSq){ .base = nv.asq, .size = asqs, .cqid = 0, .on = 1 };
    nv.cq[0] = (NvmeCq){ .base = nv.acq, .size = acqs, .iv = 0, .ien = 1, .phase = 1, .on = 1 };
    nv.csts |= CSTS_RDY;
}
static void nv_cc_write(uint32_t v)
{
    uint32_t old = nv.cc;
    nv.cc = v & 0x00FFFFF1u;
    if ((old & CC_EN) && !(v & CC_EN)) {
        nv_ctrl_reset();
        if (BT_ON()) bt_ctrl_reset(BT_CTRL_NVME);   /* VSLOP_DEBUG=boot: the OS's driver takes over */
    }
    else if (!(old & CC_EN) && (v & CC_EN)) nv_enable();
    if ((v >> 14 & 3) && !(old >> 14 & 3)) {   /* shutdown: the data to stable storage, then done */
        nv.csts = (nv.csts & ~CSTS_SHST_MASK) | CSTS_SHST_BUSY;
        nv.shn = 1;
        if (nv.wk_evt) nv_wake(); else nv_shutdown();   /* the worker: after the commands it has (nv_run()) */
    }
}

static void nv_doorbell(uint32_t idx, uint32_t v)
{
    uint32_t qid = idx / 2;
    if (qid >= NVME_NQ || !nv_ready()) return;
    if (idx & 1) {
        NvmeCq *c = &nv.cq[qid];
        if (!c->on || v >= c->size) { log_limit(4, LOG_WARN, "nvme: completion queue %u head doorbell %u ignored", qid, v); return; }
        c->head = v;
        nv_intx_update();
    } else {
        NvmeSq *s = &nv.sq[qid];
        if (!s->on || v >= s->size) { log_limit(4, LOG_WARN, "nvme: submission queue %u tail doorbell %u ignored", qid, v); return; }
        s->tail = v;
    }
    if (disk_hold) { nv.more = 1; return; }   /* the machine is pausing: nvme_poll() once it runs again */
    if (nv.held) return;
    if (nv.wk_evt) nv_wake(); else nv_run();
}

static uint32_t nv_reg_rd(uint32_t off)
{
    const uint64_t cap = (NVME_QSIZE_MAX - 1) | 1ull << 16 /* CQR */ | 20ull << 24 /* TO: 10 s */ | 1ull << 37 /* CSS NVM */;
    switch (off) {
    case R_CAP: return (uint32_t)cap;
    case R_CAP + 4: return (uint32_t)(cap >> 32);
    case R_VS: return NVME_VS;
    case R_INTMS: case R_INTMC: return nv.intms;
    case R_CC: return nv.cc;
    case R_CSTS: return nv.csts;
    case R_AQA: return nv.aqa;
    case R_ASQ: return (uint32_t)nv.asq;
    case R_ASQ + 4: return (uint32_t)(nv.asq >> 32);
    case R_ACQ: return (uint32_t)nv.acq;
    case R_ACQ + 4: return (uint32_t)(nv.acq >> 32);
    default: return 0;
    }
}
static void nv_reg_wr(uint32_t off, uint32_t v)
{
    int en = (nv.cc & CC_EN) != 0;   /* the admin queue's set-up is fixed while enabled */
    if (off >= R_DB) { nv_doorbell((off - R_DB) / 4, v); return; }
    switch (off) {
    case R_INTMS: nv.intms |= v & 1; nv_intx_update(); break;    /* one vector without MSI-X */
    case R_INTMC: nv.intms &= ~(v & 1); nv_intx_update(); break;
    case R_CC: nv_cc_write(v); break;
    case R_AQA: if (!en) nv.aqa = v & 0x0FFF0FFFu; break;
    case R_ASQ: if (!en) nv.asq = (nv.asq & ~0xFFFFFFFFull) | (v & ~0xFFFu); break;
    case R_ASQ + 4: if (!en) nv.asq = (nv.asq & 0xFFFFFFFFull) | (uint64_t)v << 32; break;
    case R_ACQ: if (!en) nv.acq = (nv.acq & ~0xFFFFFFFFull) | (v & ~0xFFFu); break;
    case R_ACQ + 4: if (!en) nv.acq = (nv.acq & 0xFFFFFFFFull) | (uint64_t)v << 32; break;
    default: break;   /* read-only, reserved, NSSR (not supported) */
    }
}

static uint64_t nv_mmio_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    uint64_t base = nv.pci ? pci_bar_addr(nv.pci, 0) : 0, off = a - base, r = 0;
    if (!base || a < base || off >= NVME_BAR_SIZE) return ~0ull;
    if (pci_msix_mmio(&nv.msix, off, sz, &r, 0)) return r;
    if (off >= R_DB) return 0;
    for (int i = 0; i < sz; i++) {   /* any size: assembled from the 32-bit registers */
        uint32_t o = (uint32_t)off + (uint32_t)i;
        r |= (uint64_t)((nv_reg_rd(o & ~3u) >> (8 * (o & 3))) & 0xFF) << (8 * i);
    }
    return r;
}
static void nv_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    uint64_t base = nv.pci ? pci_bar_addr(nv.pci, 0) : 0, off = a - base;
    if (!base || a < base || off >= NVME_BAR_SIZE) return;
    if (pci_msix_mmio(&nv.msix, off, sz, &v, 1)) return;
    if (off & 3) return;                       /* registers and doorbells are dwords */
    if (sz == 8) { nv_reg_wr((uint32_t)off, (uint32_t)v); nv_reg_wr((uint32_t)off + 4, (uint32_t)(v >> 32)); return; }
    if (sz == 4) { nv_reg_wr((uint32_t)off, (uint32_t)v); return; }
    if (off >= R_DB) return;                   /* a doorbell takes a whole dword */
    uint32_t m = (1u << (8 * sz)) - 1;         /* a byte or word write: merged into the register */
    nv_reg_wr((uint32_t)off, (nv_reg_rd((uint32_t)off) & ~m) | ((uint32_t)v & m));
}

/* ---------------------------------------------------------- PCI */
static void nv_cfg_written(PciFn *f)
{
    uint64_t m = pci_bar_addr(f, 0);
    if (m) bus_move_mmio(nv.mmio, m, m + NVME_BAR_SIZE - 1); else bus_move_mmio(nv.mmio, 1, 0);
    pci_msix_poll(&nv.msix);
    nv_intx_update();
    if (nv_dma_ok() && !nv.held) nv.more = 1;   /* bus mastering may just have come on: the poll looks */
}
/* Called from pci_reset(): a fresh controller. */
static void nv_pci_add(void)
{
    PciFn *f = pci_fn_new(NVME_SLOT, 0, 0x1B36, 0x0010, 0x01080200u, 0x00);   /* NVM Express, revision 0 */
    pci_put16(f, 0x2C, 0x1AF4); pci_put16(f, 0x2E, 0x1100);                    /* subsystem */
    pci_bar_mem(f, 0, NVME_BAR_SIZE, 1, 0);
    f->cfg[0x3D] = 1;                                                           /* interrupt pin A */
    for (int i = 0x40; i < 0x100; i++) f->wmask[i] = 0;
    /* PCI Express capability (version 2, endpoint, x1 at 2.5 GT/s): what
     * the OS finds on an NVMe drive; nothing in it is writable */
    f->cfg[0x60] = 0x10; f->cfg[0x61] = f->cfg[0x34]; f->cfg[0x34] = 0x60;
    pci_put16(f, 0x62, 0x0002);
    f->cfg[0x60 + 0x0C] = 0x11;               /* link capabilities: 2.5 GT/s, x1 */
    pci_put16(f, 0x60 + 0x12, 0x0011);        /* link status */
    f->cfg[0x06] |= 0x10;
    pci_add_msix(f, &nv.msix, 0x40, NVME_NVEC, 0, R_MSIX_TAB, R_MSIX_PBA);
    f->cfg_written = nv_cfg_written;
    nv.pci = f;
    nv.cc = nv.csts = nv.aqa = 0;
    nv.asq = nv.acq = 0;
    nv_ctrl_reset();
    bus_move_mmio(nv.mmio, 1, 0);
}

int nvme_present(void) { return hd.present && hd_bus() == HD_BUS_NVME; }

void nvme_register(void)
{
    if (!nvme_present()) return;
    nv.disk = &hd;
    nv.mmio = bus_add_mmio(1, 0, nv_mmio_rd, nv_mmio_wr, NULL);
    disk_hold_register(nv_retry);
    pci_add_device(nv_pci_add);
    /* the worker (VSLOP_DEBUG=diskinline: none, every command in the doorbell write under the lock, as before 0.7) */
    static int seen, inl;
    if (!debug_on("diskinline", &seen, &inl) && (nv.wk_evt = host_event_new()) && !host_thread(nv_worker, NULL))
        nv.wk_evt = NULL;   /* no thread: inline */
}

/* ---------------------------------------------------------- snapshot
 * Section NVM0: u8 layout version, u8 present; when present: u64 blocks,
 * the registers, the features, every queue, the outstanding event
 * requests' command ids and the MSI-X table. Layout 2 adds u8: bit 0 the
 * Changed Namespace List names the namespace, bit 1 its event was sent.
 * It is written only while bit 0 is set (the disk grew and the guest has
 * not read the list yet), so other snapshots load in older vslops. Between
 * commands only (nvme_busy()). Everything is checked before any of it is
 * used: a damaged or hostile file is refused, never half applied. */
void snap_save_nvme(SnapBuf *out)
{
    SnapBuf b = { 0 };
    int present = nv.pci != NULL && nv.disk != NULL;
    int ev = present && nv.ns_changed;
    snap_pu8(&b, ev ? NVME_SNAP_VERSION : 1);
    snap_pu8(&b, (uint8_t)present);
    if (present) {
        snap_pu64(&b, nv.disk->nsec);
        snap_pu32(&b, nv.cc); snap_pu32(&b, nv.csts); snap_pu32(&b, nv.aqa); snap_pu32(&b, nv.intms);
        snap_pu64(&b, nv.asq); snap_pu64(&b, nv.acq);
        snap_pu16(&b, nv.nsq); snap_pu16(&b, nv.ncq); snap_pu8(&b, nv.nq_set);
        const uint32_t fv[9] = { nv.f_arb, nv.f_pm, nv.f_tmp_over, nv.f_tmp_under, nv.f_err, nv.f_vwc, nv.f_coal, nv.f_wa, nv.f_aec };
        for (int i = 0; i < 9; i++) snap_pu32(&b, fv[i]);
        snap_pu8(&b, NVME_NVEC);
        for (int i = 0; i < NVME_NVEC; i++) snap_pu32(&b, nv.f_ivc[i]);
        snap_pu8(&b, NVME_NQ);
        for (int i = 0; i < NVME_NQ; i++) {
            const NvmeSq *s = &nv.sq[i];
            const NvmeCq *c = &nv.cq[i];
            snap_pu8(&b, s->on); snap_pu64(&b, s->base); snap_pu32(&b, s->size); snap_pu32(&b, s->head);
            snap_pu32(&b, s->tail); snap_pu16(&b, s->cqid);
            snap_pu8(&b, c->on); snap_pu64(&b, c->base); snap_pu32(&b, c->size); snap_pu32(&b, c->head);
            snap_pu32(&b, c->tail); snap_pu16(&b, c->iv); snap_pu8(&b, c->ien); snap_pu8(&b, c->phase);
        }
        snap_pu8(&b, nv.naer);
        for (int i = 0; i < nv.naer; i++) snap_pu16(&b, nv.aer_cid[i]);
        snap_pu32(&b, (uint32_t)nv.msix.nvec);
        snap_pbytes(&b, nv.msix.tab, sizeof nv.msix.tab);
        snap_pbytes(&b, nv.msix.pending, sizeof nv.msix.pending);
        if (ev) snap_pu8(&b, (uint8_t)(1 | (nv.ns_sent ? 2 : 0)));
    }
    snap_section(out, SNAP_T_NVME, &b);
}

/* A queue from the file: off, or a ring of 2..max entries in RAM. */
static int nv_snap_q(uint8_t on, uint64_t base, uint32_t size, uint32_t head, uint32_t tail, uint32_t max, uint32_t esz)
{
    if (on > 1) return 0;
    if (!on) return !base && !size && !head && !tail;
    return size >= 2 && size <= max && head < size && tail < size && nv_ring_ok(base, size, esz);
}

int snap_load_nvme(SnapRd *r, int apply)
{
    uint8_t ver, present;
    int here = nv.pci != NULL && nv.disk != NULL;
    if (!snap_gu8(r, &ver) || !snap_gu8(r, &present)) return 0;
    if (ver < 1 || ver > NVME_SNAP_VERSION) return snap_fail("the snapshot's NVMe state has layout %u; this vslop reads up to %u", ver, NVME_SNAP_VERSION);
    if (present > 1) return snap_fail("the snapshot's NVMe state is damaged");
    if (present != here) return snap_fail("the snapshot was taken %s -hd-bus nvme; this machine is %s it",
                                          present ? "with" : "without", here ? "with" : "without");
    if (!present) return 1;
    struct nvme_state *t = (struct nvme_state *)malloc(sizeof *t);
    if (!t) return snap_fail("out of memory");
    *t = nv;
    uint64_t nsec;
    uint32_t fv[9], nvec;
    uint8_t nvc, nq, ev = 0;
    int ok = snap_gu64(r, &nsec) && snap_gu32(r, &t->cc) && snap_gu32(r, &t->csts) && snap_gu32(r, &t->aqa) &&
             snap_gu32(r, &t->intms) && snap_gu64(r, &t->asq) && snap_gu64(r, &t->acq) && snap_gu16(r, &t->nsq) &&
             snap_gu16(r, &t->ncq) && snap_gu8(r, &t->nq_set);
    for (int i = 0; ok && i < 9; i++) ok = snap_gu32(r, &fv[i]);
    ok = ok && snap_gu8(r, &nvc) && nvc == NVME_NVEC;
    for (int i = 0; ok && i < NVME_NVEC; i++) ok = snap_gu32(r, &t->f_ivc[i]);
    ok = ok && snap_gu8(r, &nq) && nq == NVME_NQ;
    for (int i = 0; ok && i < NVME_NQ; i++) {
        NvmeSq *s = &t->sq[i];
        NvmeCq *c = &t->cq[i];
        ok = snap_gu8(r, &s->on) && snap_gu64(r, &s->base) && snap_gu32(r, &s->size) && snap_gu32(r, &s->head) &&
             snap_gu32(r, &s->tail) && snap_gu16(r, &s->cqid) &&
             snap_gu8(r, &c->on) && snap_gu64(r, &c->base) && snap_gu32(r, &c->size) && snap_gu32(r, &c->head) &&
             snap_gu32(r, &c->tail) && snap_gu16(r, &c->iv) && snap_gu8(r, &c->ien) && snap_gu8(r, &c->phase);
        c->irq_due = 0;
    }
    ok = ok && snap_gu8(r, &t->naer) && t->naer <= NVME_AER_MAX;
    for (int i = 0; ok && i < t->naer; i++) ok = snap_gu16(r, &t->aer_cid[i]);
    ok = ok && snap_gu32(r, &nvec) && nvec == (uint32_t)nv.msix.nvec &&
         snap_gfixed(r, t->msix.tab, sizeof t->msix.tab) && snap_gfixed(r, t->msix.pending, sizeof t->msix.pending);
    if (ok && ver >= 2) ok = snap_gu8(r, &ev) && (ev == 1 || ev == 3);
    if (!ok) { free(t); return snap_fail("the snapshot's NVMe state is damaged"); }
    t->f_arb = fv[0]; t->f_pm = fv[1]; t->f_tmp_over = fv[2]; t->f_tmp_under = fv[3]; t->f_err = fv[4];
    t->f_vwc = fv[5]; t->f_coal = fv[6]; t->f_wa = fv[7]; t->f_aec = fv[8];
    if (nsec != nv.disk->nsec) { free(t); return snap_fail("the snapshot's NVMe disk has another size"); }
    /* consistency: what a running controller could have reached, nothing else */
    int rdy = (t->csts & (CSTS_RDY | CSTS_CFS)) == CSTS_RDY;
    if (ok && ((t->cc & ~0x00FFFFF1u) || (t->csts & ~0xFu) || (t->aqa & ~0x0FFF0FFFu) || (t->asq & 0xFFF) || (t->acq & 0xFFF) ||
               t->intms > 1 || t->nsq < 1 || t->nsq > NVME_IOQ_MAX || t->ncq < 1 || t->ncq > NVME_IOQ_MAX || t->nq_set > 1 ||
               (rdy && !(t->cc & CC_EN))))
        ok = 0;
    for (int i = 0; ok && i < NVME_NVEC; i++) if (t->f_ivc[i] & ~0x1FFFFu) ok = 0;
    for (int i = 0; ok && i < NVME_NQ; i++) {
        const NvmeSq *s = &t->sq[i];
        const NvmeCq *c = &t->cq[i];
        uint32_t max = i ? NVME_QSIZE_MAX : NVME_AQSIZE_MAX;
        if (!nv_snap_q(s->on, s->base, s->size, s->head, s->tail, max, 64) ||
            !nv_snap_q(c->on, c->base, c->size, c->head, c->tail, max, 16) || c->ien > 1 || c->phase > 1 ||
            c->iv >= NVME_NVEC)
            ok = 0;
        else if ((s->on || c->on) && !rdy) ok = 0;                                    /* queues only on a ready controller */
        else if (!i && rdy && (!s->on || !c->on || s->cqid || s->base != t->asq || c->base != t->acq ||
                               s->size != (t->aqa & 0xFFF) + 1 || c->size != (t->aqa >> 16 & 0xFFF) + 1))
            ok = 0;
        else if (i && ((s->on && (i > t->nsq || !s->cqid || s->cqid >= NVME_NQ || !t->cq[s->cqid].on)) ||
                       (c->on && i > t->ncq) || (!s->on && s->cqid)))
            ok = 0;
    }
    if (!ok) { free(t); return snap_fail("the snapshot's NVMe state is damaged"); }
    if (apply) {
        LOCK();
        nv.cc = t->cc; nv.csts = t->csts; nv.aqa = t->aqa; nv.intms = t->intms; nv.asq = t->asq; nv.acq = t->acq;
        nv.nsq = t->nsq; nv.ncq = t->ncq; nv.nq_set = t->nq_set;
        nv.f_arb = t->f_arb; nv.f_pm = t->f_pm; nv.f_tmp_over = t->f_tmp_over; nv.f_tmp_under = t->f_tmp_under;
        nv.f_err = t->f_err; nv.f_vwc = t->f_vwc; nv.f_coal = t->f_coal; nv.f_wa = t->f_wa; nv.f_aec = t->f_aec;
        memcpy(nv.f_ivc, t->f_ivc, sizeof nv.f_ivc);
        memcpy(nv.sq, t->sq, sizeof nv.sq);
        memcpy(nv.cq, t->cq, sizeof nv.cq);
        nv.naer = t->naer;
        memcpy(nv.aer_cid, t->aer_cid, sizeof nv.aer_cid);
        memcpy(nv.msix.tab, t->msix.tab, sizeof nv.msix.tab);
        memcpy(nv.msix.pending, t->msix.pending, sizeof nv.msix.pending);
        nv.ns_changed = ev & 1; nv.ns_sent = ev >> 1 & 1;
        nv.held = 0;
        nv.shn = 0;
        ATOM_ADD(&nv.gen, 1);   /* (quiesced first: snap_dev_quiesce()) */
        nv.more = 1;   /* commands the guest posted behind a full completion queue: the poll looks */
        UNLOCK();
    }
    free(t);
    return 1;
}

const char *snap_nvme_needed(void)
{
    return nv.pci && nv.disk ? "the snapshot was taken without -hd-bus nvme; this machine has it" : NULL;
}
