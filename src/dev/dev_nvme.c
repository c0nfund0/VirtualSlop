/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_nvme.c - see dev_nvme.h. */
#include "dev/dev_nvme.h"
#include "core/bus.h"
#include "core/guest_mem.h"
#include "disk/disk_guard.h"
#include "core/boot_trace.h"
#include "core/doorbell.h"

struct nvme_state nv;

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
#define CSTS_SHST_DONE (2u << 2)
#define NVME_VS  0x00010400u                  /* 1.4 */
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
        if (msix && c->on && c->ien) { pci_msix_send(&nv.msix, c->iv); nv.st.irqs++; }
    }
    nv_intx_update();
}

/* ---------------------------------------------------------- queues */
static int cq_full(const NvmeCq *c) { return (c->tail + 1) % c->size == c->head; }

/* ---------------------------------------------------------- shadow doorbells
 * dev_nvme.h "Shadow doorbells". A doorbell's index is 2 * qid for an SQ
 * tail and 2 * qid + 1 for a CQ head, as the registers are laid out
 * (stride 4); the two pages are laid out the same way. Every access goes
 * through gpa_ptr() at the time (the pages were RAM when they were given,
 * and RAM does not move without a reset, which turns them off). */
static int nv_shadow(uint32_t qid) { return nv.dbs && qid > 0 && qid < NVME_NQ; }
static uint8_t *nv_dbuf(uint64_t base, uint32_t idx) { return gpa_ptr(base + 4ull * idx, 4); }
/* Queue qid's SQ tail from its shadow doorbell; a value past the queue is
 * ignored, as the register's would be. */
static void nv_sq_sync(uint32_t qid)
{
    NvmeSq *s = &nv.sq[qid];
    uint8_t *p;
    if (!nv_shadow(qid) || !s->on || !(p = nv_dbuf(nv.dbs, 2 * qid))) return;
    uint32_t v = gm_ld32(p);
    if (v < s->size) s->tail = v;
    else log_limit(4, LOG_WARN, "nvme: submission queue %u shadow tail %u ignored", qid, v);
}
static void nv_cq_sync(uint32_t qid)
{
    NvmeCq *c = &nv.cq[qid];
    uint8_t *p;
    if (!nv_shadow(qid) || !c->on || !(p = nv_dbuf(nv.dbs, 2 * qid + 1))) return;
    uint32_t v = gm_ld32(p);
    if (v < c->size) c->head = v;
    else log_limit(4, LOG_WARN, "nvme: completion queue %u shadow head %u ignored", qid, v);
}
static void nv_ei_put(uint32_t idx, uint32_t v)
{
    uint8_t *p = nv_dbuf(nv.eis, idx);
    if (p) gm_st32(p, v);
}
/* ---------------------------------------------------------- doorbell events
 * dev_nvme.h "Doorbell events". Each I/O queue's two registers have a
 * slot (core/doorbell.h), placed only while shadow doorbells are on: a
 * write matched by the hypervisor carries no value, and the shadow page
 * has it. Slot + 1 per doorbell index (0: none); set at start-up, before
 * the doorbell thread starts. */
static int nv_db_slot[2 * NVME_NQ];
/* As dev_virtio.c's vio_doorbell_on(): on under KVM; under WHP only with
 * VSLOP_DEBUG=doorbells (the doorbell thread woke too slowly there,
 * 2026-12-27); never with VSLOP_DEBUG=dboff. */
static int nv_doorbells_wanted(void)
{
    static int seen, on, seen_no, no;
    if (debug_on("dboff", &seen_no, &no)) return 0;
    if (debug_on("doorbells", &seen, &on)) return 1;
#ifdef _WIN32
    return 0;
#else
    return 1;
#endif
}
/* Lock held: the slots where the registers are now (nowhere while
 * shadow doorbells are off or the BAR is not decoded). */
static void nv_db_place(void)
{
    uint64_t bar = nv.pci ? pci_bar_addr(nv.pci, 0) : 0;
    for (uint32_t i = 2; i < 2 * NVME_NQ; i++)
        if (nv_db_slot[i]) doorbell_move(nv_db_slot[i] - 1, nv.dbs && bar ? bar + R_DB + 4ull * i : 0);
}

/* Each I/O completion queue's EventIdx: its head while it is full (the
 * guest's next head rings) or the line follows the head (INTx), else its
 * tail (the guest's head never passes it: no ring). */
static void nv_cq_ei_all(void)
{
    int msix = nv.pci && pci_msix_on(nv.pci);
    for (uint32_t q = 1; q < NVME_NQ && nv.dbs; q++) {
        const NvmeCq *c = &nv.cq[q];
        if (c->on) nv_ei_put(2 * q + 1, !msix || cq_full(c) ? c->head : c->tail);
    }
}

/* Is [base, base + n * esz) page-aligned guest RAM? */
static int nv_ring_ok(uint64_t base, uint32_t n, uint32_t esz)
{
    return base && !(base & (PAGE - 1)) && gpa_ptr(base, (uint64_t)n * esz) != NULL;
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
    nv.st.cqes++;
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

/* A failed host write or flush: held (-werror stop) or the guest's error. */
static int nv_host_failed(Disk *d, int st)
{
    int k = host_io_error();
    return k != HOST_IO_OK && disk_guard_failed(d, k, 1) ? ST_HELD : st;
}

static int nv_flush(Disk *d)
{
    host_io_error();
    return disk_flush(d) ? ST_OK : nv_host_failed(d, ST_WRITE_FAULT);
}

/* Read or write bytes at block lba through seg[]. */
static int nv_rw(Disk *d, int wr, uint64_t lba, const NvSeg *seg, int n, uint64_t bytes)
{
    int direct = 1;
    for (int i = 0; i < n; i++) if (seg[i].n % 512) direct = 0;
    if (direct) {   /* whole sectors in every range: straight between the image and guest memory */
        for (int i = 0; i < n; i++) {
            uint8_t *g = gpa_ptr(seg[i].a, seg[i].n);
            uint32_t cnt = (uint32_t)(seg[i].n / 512);
            if (!g) return ST_XFER_ERR;
            int r = wr ? disk_write_hold(d, lba, cnt, g) : disk_read_hold(d, lba, cnt, g);
            if (r == DISK_HOLD) return ST_HELD;
            if (!r) return wr ? ST_WRITE_FAULT : ST_READ_ERR;
            lba += cnt;
        }
        return ST_OK;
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
    if (deac && !d->vdi) {
        if (host_punch(d->h, d->off + lba * 512, cnt * 512)) return ST_OK;
        host_io_error();   /* not supported here: write them */
    }
    uint8_t *b = nv_bounce();
    if (!b) return ST_INTERNAL;
    memset(b, 0, NVME_XFER_MAX);
    for (uint64_t s = 0; s < cnt; s += NVME_XFER_MAX / 512) {
        uint32_t k = cnt - s < NVME_XFER_MAX / 512 ? (uint32_t)(cnt - s) : NVME_XFER_MAX / 512;
        int r = disk_write_hold(d, lba + s, k, b);
        if (r == DISK_HOLD) return ST_HELD;
        if (!r) return ST_WRITE_FAULT;
    }
    return ST_OK;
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
    for (uint32_t i = 0; i < nr; i++) {
        uint64_t lba = le64(r + 16 * i + 8), cnt = le32(r + 16 * i + 4);
        if (cnt && !disk_discard(d, lba, cnt)) return ST_INTERNAL;
    }
    return ST_OK;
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
        if (st) return st;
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
    b[111] = 1;                                           /* CNTRLTYPE: I/O controller */
    pu16(b + 256, 1u << 8);                               /* OACS: Doorbell Buffer Config */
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
    default: return ST_LOG_INVALID;
    }
    if (len > PAGE || (off & 3) || off >= size) return ST_BAD_FIELD;
    memmove(b, b + off, (size_t)(size - off));
    memset(b + (size - off), 0, (size_t)(PAGE - (size - off)));
    return nv_xfer(cmd, b, len, 1);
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
    nv_cq_ei_all();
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
    if (nv_shadow(qid)) nv_ei_put(2 * qid, 0);   /* the first command rings */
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
        memset(&nv.sq[qid], 0, sizeof nv.sq[qid]);   /* no command of it is held: nothing runs while one is */
    }
    return ST_OK;
}

/* Doorbell Buffer Config: PRP1 the shadow doorbells, PRP2 the EventIdx
 * page, each one page of RAM. The shadows start at the queues' present
 * values; nothing else of the guest's pages is touched. */
static int nv_dbbuf_config(const uint8_t *cmd)
{
    uint64_t dbs = le64(cmd + 24), eis = le64(cmd + 32);
    if (!nv_ring_ok(dbs, 1, PAGE) || !nv_ring_ok(eis, 1, PAGE)) return ST_BAD_FIELD;
    nv.dbs = dbs; nv.eis = eis;
    for (uint32_t q = 1; q < NVME_NQ; q++) {
        uint8_t *p;
        if (nv.sq[q].on && (p = nv_dbuf(dbs, 2 * q))) gm_st32(p, nv.sq[q].tail);
        if (nv.cq[q].on && (p = nv_dbuf(dbs, 2 * q + 1))) gm_st32(p, nv.cq[q].head);
        if (nv.sq[q].on) nv_ei_put(2 * q, nv.sq[q].tail);
    }
    nv_cq_ei_all();
    nv_db_place();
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
    case 0x0C:                                 /* Asynchronous Event Request: kept, no events come */
        if (nv.naer >= NVME_AER_MAX) return ST_AER_LIMIT;
        nv.aer_cid[nv.naer++] = le16(cmd + 2);
        return ST_NO_CQE;
    case 0x7C: return nv_dbbuf_config(cmd);
    default: return ST_BAD_OPC;
    }
}

/* ---------------------------------------------------------- the engine */
/* Lock held: a pass's statistics (dev_nvme.h NvmeStat). */
static void nv_stat_pass(uint32_t cmds, uint64_t ns)
{
    if (!cmds) return;
    nv.st.cmds += cmds;
    nv.st.batches++;
    if (cmds > nv.st.batch_max) nv.st.batch_max = cmds;
    unsigned k = 0;
    for (uint64_t us = ns / 1000; us && k < 23; us >>= 1) k++;
    nv.st.lat_b[k]++;
    nv.st.lat_n++;
}

/* Every submission queue in turn, admin first, until empty, its
 * completion queue full or the budget used up (the rest from the poll).
 * With shadow doorbells the tails and heads come from the shadow page; a
 * queue found empty gets its EventIdx (the tail) and is looked at once
 * more, and a full completion queue gets its head as EventIdx and its
 * head read again, so a value the guest wrote meanwhile without ringing
 * is not missed. */
static void nv_run(void)
{
    uint64_t bytes = 0, t0 = host_ns();
    uint32_t cmds = 0;
    nv.more = 0;
    if (!nv_ready() || !nv_dma_ok() || nv.held) goto out;
    for (uint32_t q = 1; q < NVME_NQ && nv.dbs; q++) { nv_sq_sync(q); nv_cq_sync(q); }
    for (uint16_t q = 0; q < NVME_NQ; q++) {
        NvmeSq *s = &nv.sq[q];
        while (s->on && nv_ready()) {
            NvmeCq *c = &nv.cq[s->cqid];
            uint8_t cmd[64];
            uint32_t dw0 = 0;
            if (s->head == s->tail) {
                if (!nv_shadow(q)) break;
                nv_ei_put(2u * q, s->tail);
                gm_fence();
                nv_sq_sync(q);
                if (s->head == s->tail) break;
            }
            if (!c->on) break;
            if (cq_full(c)) {                  /* a CQ head doorbell runs it again */
                if (!nv_shadow(s->cqid)) break;
                nv_ei_put(2u * s->cqid + 1, c->head);
                gm_fence();
                nv_cq_sync(s->cqid);
                if (cq_full(c)) break;
            }
            if (bytes >= NVME_KICK_BYTES || cmds >= NVME_KICK_CMDS) { nv.more = 1; goto out; }
            if (!gpa_read(s->base + (uint64_t)s->head * 64, cmd, 64)) { nv_fatal("a submission queue is not in RAM"); goto out; }
            s->head = (s->head + 1) % s->size;
            cmds++;
            int st = q ? nv_io(cmd, &bytes) : nv_admin(cmd, &dw0);
            if (st == ST_HELD) { nv.held = 1; nv.held_sq = q; memcpy(nv.held_cmd, cmd, 64); goto out; }
            if (st == ST_NO_CQE) continue;
            if (st && q) log_debug("nvme", "nvme: I/O command %02X on queue %u -> status %03X", cmd[0], q, (unsigned)st);
            if (st && !q) log_debug("nvme", "nvme: admin command %02X -> status %03X", cmd[0], (unsigned)st);
            nv_post(q, cmd, st, dw0);
        }
    }
out:
    nv_cq_ei_all();
    nv_irqs();
    nv_stat_pass(cmds, host_ns() - t0);
    if (nv.more) kick();   /* CPU 0 to machine_poll() soon */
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
    nv_run();
}

void nvme_poll(void)
{
    if (nv.more && !nv.held && !disk_hold) nv_run();
}

int nvme_busy(const char **why)
{
    if (nv.held) { *why = "an NVMe command is held (the host drive is full or gone)"; return 1; }
    if (nv.more) { *why = "NVMe commands are in progress"; return 1; }
    return 0;
}

/* The upper bound of the bucket holding the pct'th percentile of the
 * pass times, as text ("<1 us", "<4 us", ...). */
static const char *nv_pct(char *b, size_t n, unsigned pct)
{
    uint64_t want = (nv.st.lat_n * pct + 99) / 100, sum = 0;
    unsigned k = 0;
    for (; k < 23; k++) if ((sum += nv.st.lat_b[k]) >= want) break;
    snprintf(b, n, "<%llu us", 1ull << k);
    return b;
}
void nvme_stat(char *b, size_t n)
{
    if (!n) return;
    b[0] = 0;
    if (!nv.pci || !nv.disk) return;
    const NvmeStat *t = &nv.st;
    char p50[24], p99[24];
    snprintf(b, n, "nvme: %llu commands in %llu passes (%.1f a pass, most %llu), %llu completions, %llu interrupts;"
             " doorbell writes that exited: I/O SQ tail %llu, I/O CQ head %llu, admin %llu; as doorbell events %llu;"
             " shadow doorbells %s;"
             " pass (doorbell to interrupt) p50 %s, p99 %s\n",
             (unsigned long long)t->cmds, (unsigned long long)t->batches,
             t->batches ? (double)t->cmds / (double)t->batches : 0.0, (unsigned long long)t->batch_max,
             (unsigned long long)t->cqes, (unsigned long long)t->irqs, (unsigned long long)t->ex_sq,
             (unsigned long long)t->ex_cq, (unsigned long long)t->ex_admin, (unsigned long long)t->db_ev, nv.dbs ? "on" : "off",
             t->lat_n ? nv_pct(p50, sizeof p50, 50) : "-", t->lat_n ? nv_pct(p99, sizeof p99, 99) : "-");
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
    memset(nv.sq, 0, sizeof nv.sq);
    memset(nv.cq, 0, sizeof nv.cq);
    nv.naer = 0;
    nv.held = 0;
    nv.more = 0;
    nv.intms = 0;
    nv.dbs = nv.eis = 0;   /* shadow doorbells off: the driver gives them again */
    nv_db_place();
    nv_feat_defaults();
    nv.csts = 0;   /* not ready, no fatal status, shutdown state normal */
    nv_intx_update();
}
static void nv_enable(void)
{
    uint32_t asqs = (nv.aqa & 0xFFF) + 1, acqs = (nv.aqa >> 16 & 0xFFF) + 1;
    nv.csts &= ~(uint32_t)(3u << 2);          /* SHST: normal again */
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
        host_io_error();
        if (!disk_flush(nv.disk)) { host_io_error(); log_once(LOG_WARN, "nvme: the image could not be flushed at the guest's shutdown"); }
        nv.csts = (nv.csts & ~(uint32_t)(3u << 2)) | CSTS_SHST_DONE;
    }
}

static void nv_doorbell(uint32_t idx, uint32_t v)
{
    uint32_t qid = idx / 2;
    if (qid >= NVME_NQ || !nv_ready()) return;
    if (!qid) nv.st.ex_admin++; else if (idx & 1) nv.st.ex_cq++; else nv.st.ex_sq++;
    if (nv.dbs && nv_db_slot[idx]) doorbell_trapped(nv_db_slot[idx] - 1);   /* placed, but exited (core/doorbell.h) */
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
    if (!nv.held) nv_run();
}
/* The doorbell thread, lock held: a write to doorbell idx came as an
 * event (no value: the shadow page has it); also after a snapshot load,
 * with nothing new. */
static void nv_db_event(void *ctx, int idx)
{
    (void)ctx;
    if (!nv_ready() || !nv.dbs || idx < 2 || idx >= 2 * NVME_NQ) return;
    nv.st.db_ev++;
    if (idx & 1) { nv_cq_sync((uint32_t)idx / 2); nv_intx_update(); }
    if (disk_hold) { nv.more = 1; return; }
    if (!nv.held) nv_run();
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
    nv_db_place();                              /* the BAR moved, or its decoding went on or off */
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
    for (uint32_t i = 2; i < 2 * NVME_NQ && nv_doorbells_wanted(); i++) {
        int sl = doorbell_add(nv_db_event, NULL, (int)i);
        nv_db_slot[i] = sl >= 0 ? sl + 1 : 0;
    }
    disk_hold_register(nv_retry);
    pci_add_device(nv_pci_add);
}

/* ---------------------------------------------------------- snapshot
 * Section NVM0: u8 layout version (NVME_SNAP_VERSION), u8 present; when
 * present: u64 blocks, the registers, the features, every queue, the
 * outstanding event requests' command ids and the MSI-X table. Between
 * commands only (nvme_busy()). Everything is checked before any of it is
 * used: a damaged or hostile file is refused, never half applied. */
void snap_save_nvme(SnapBuf *out)
{
    SnapBuf b = { 0 };
    int present = nv.pci != NULL && nv.disk != NULL;
    uint8_t ver = present && nv.dbs ? NVME_SNAP_VERSION : 1;   /* layout 1 without shadow doorbells: older vslops read it */
    snap_pu8(&b, ver);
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
        if (ver >= 2) { snap_pu64(&b, nv.dbs); snap_pu64(&b, nv.eis); }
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
    if (ver < 1 || ver > NVME_SNAP_VERSION) return snap_fail("the snapshot's NVMe state has layout %u; this vslop reads 1 to %u", ver, NVME_SNAP_VERSION);
    if (present > 1) return snap_fail("the snapshot's NVMe state is damaged");
    if (present != here) return snap_fail("the snapshot was taken %s -hd-bus nvme; this machine is %s it",
                                          present ? "with" : "without", here ? "with" : "without");
    if (!present) return 1;
    struct nvme_state *t = (struct nvme_state *)malloc(sizeof *t);
    if (!t) return snap_fail("out of memory");
    *t = nv;
    uint64_t nsec;
    uint32_t fv[9], nvec;
    uint8_t nvc, nq;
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
    t->dbs = t->eis = 0;
    if (ok && ver >= 2) ok = snap_gu64(r, &t->dbs) && snap_gu64(r, &t->eis);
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
    /* shadow doorbells: off, or two RAM pages on a ready controller (written by layout 2 only while on) */
    if (ok && (ver >= 2 ? !rdy || !nv_ring_ok(t->dbs, 1, PAGE) || !nv_ring_ok(t->eis, 1, PAGE) : (t->dbs || t->eis))) ok = 0;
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
        nv.dbs = t->dbs; nv.eis = t->eis;
        nv_db_place();
        memcpy(nv.msix.tab, t->msix.tab, sizeof nv.msix.tab);
        memcpy(nv.msix.pending, t->msix.pending, sizeof nv.msix.pending);
        nv.held = 0;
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
