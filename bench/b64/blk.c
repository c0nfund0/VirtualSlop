/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * blk.c - see blk.h. Written from the specifications: Serial ATA AHCI 1.3.1
 * (port registers, command list, received FIS, PRDT), ATA/ATAPI-8 ACS
 * (IDENTIFY DEVICE, READ/WRITE DMA EXT, FLUSH CACHE EXT), NVM Express 1.4
 * (controller registers, admin and I/O queues, Identify, Read, Write,
 * Flush) and OASIS virtio 1.2 (4.1 PCI, 2.7 split virtqueues, 5.2 block
 * device; 4.1.5 for the legacy interface).
 *
 * The controller is a device of the machine, not a peer, but what it
 * reports is trusted no more than needed: sizes and counts are bounded,
 * a completion's id is checked, and every wait has a time limit (a
 * request that does not finish in REQ_S fails, and the controller is not
 * used again).
 *
 * Waiting costs no exit where the protocol allows: AHCI's received FIS
 * area, NVMe's completion queue and virtio's used ring are all in memory.
 * What a request does cost in register accesses is in regs_per_req.
 */
#include "kernel.h"
#include "blk.h"

#define REQ_S 10                    /* one request's time limit, seconds */
#define NCAND 32                    /* controllers looked at, at most */

enum { K_NONE, K_AHCI, K_NVME, K_VMODERN, K_VLEGACY };
static int kind;                    /* the controller blk_io() uses */
static uint8_t *buf;                /* BLK_BUF_BYTES of data */
static uint8_t *mem;                /* 64 KB for the controllers' structures */
static struct blk_info cur;

static uint64_t req_deadline(void) { return rdtsc() + (uint64_t)(tsc_hz * REQ_S); }
static void wmb(void) { __asm__ volatile("" ::: "memory"); }      /* x86: stores stay in order */
static void mb(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static uint64_t pa(const volatile void *p) { return (uint64_t)(uintptr_t)p; }   /* physical = virtual */

/* ------------------------------------------------------------ PCI */

static uint32_t pci_rd(int b, int d, int f, int off)
{
    outl(0xCF8, 0x80000000u | (uint32_t)b << 16 | (uint32_t)d << 11 | (uint32_t)f << 8 | (uint32_t)(off & 0xFC));
    return inl(0xCFC);
}
static void pci_wr(int b, int d, int f, int off, uint32_t v)
{
    outl(0xCF8, 0x80000000u | (uint32_t)b << 16 | (uint32_t)d << 11 | (uint32_t)f << 8 | (uint32_t)(off & 0xFC));
    outl(0xCFC, v);
}
static int pb, pd, pf;              /* the controller being set up */
static uint32_t cfg(int off) { return pci_rd(pb, pd, pf, off); }

/* blk_find()'s log: one "where: why; " per disk skipped, cut at its end */
static char *lg;
static unsigned lgn;
static void note(const char *where, const char *why)
{
    unsigned k = 0;
    while (k < lgn && lg[k]) k++;
    if (k + 1 < lgn) b_snprintf(lg + k, lgn - k, "%s: %s; ", where, why);
}

static struct cand { uint8_t b, d, f, k; } cands[NCAND];
static int ncand;
static uint8_t bus_seen[32];

static int classify(uint32_t id, uint32_t cls)
{
    uint16_t ven = (uint16_t)id, dev = (uint16_t)(id >> 16);
    if (ven == 0x1AF4 && (dev == 0x1042 || dev == 0x1001)) return K_VMODERN;   /* legacy decided later */
    if ((cls >> 8) == 0x010601) return K_AHCI;
    if ((cls >> 8) == 0x010802) return K_NVME;
    return K_NONE;
}
/* every storage controller, depth first through the bridges the firmware numbered */
static void scan(int bus, int depth)
{
    if (depth > 8 || (bus_seen[bus >> 3] >> (bus & 7)) & 1) return;
    bus_seen[bus >> 3] |= (uint8_t)(1 << (bus & 7));
    for (int d = 0; d < 32; d++)
        for (int f = 0; f < 8; f++) {
            uint32_t id = pci_rd(bus, d, f, 0);
            if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) { if (!f) break; continue; }
            uint8_t ht = (uint8_t)(pci_rd(bus, d, f, 0x0C) >> 16);
            int k = classify(id, pci_rd(bus, d, f, 0x08));
            if (k && (ht & 0x7F) == 0 && ncand < NCAND)
                cands[ncand++] = (struct cand){ (uint8_t)bus, (uint8_t)d, (uint8_t)f, (uint8_t)k };
            if ((ht & 0x7F) == 1) {
                int sec = (int)((pci_rd(bus, d, f, 0x18) >> 8) & 0xFF);
                if (sec > bus) scan(sec, depth + 1);
            }
            if (!f && !(ht & 0x80)) break;
        }
}

/* BAR i: its address (0: none), *io = 1 for an I/O BAR */
static uint64_t bar(int i, int *io)
{
    if (i < 0 || i > 5) return 0;
    uint32_t lo = cfg(0x10 + 4 * i);
    if (lo & 1) { *io = 1; return lo & 0xFFFCu; }
    *io = 0;
    uint64_t a = lo & ~0xFu;
    if (((lo >> 1) & 3) == 2 && i < 5) a |= (uint64_t)cfg(0x14 + 4 * i) << 32;
    return a;
}

/* printable ASCII of an IDENTIFY string (byte-swapped words when swap), trailing spaces cut */
static void id_str(char *o, unsigned on, const uint8_t *s, unsigned n, int swap)
{
    unsigned k = 0;
    for (unsigned i = 0; i < n && k + 1 < on; i++) {
        uint8_t c = s[swap ? i ^ 1 : i];
        o[k++] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    while (k && o[k - 1] == ' ') k--;
    o[k] = 0;
    unsigned lead = 0;
    while (o[lead] == ' ') lead++;
    if (lead) for (unsigned i = 0; i <= k - lead; i++) o[i] = o[i + lead];
}

/* ------------------------------------------------------------ AHCI */

static volatile uint32_t *abar;
static int a_port, a_fis_ok, a_bad;
#define AR(o) abar[(o) >> 2]
#define PR(p, o) abar[(0x100u + 0x80u * (unsigned)(p) + (o)) >> 2]
enum { P_CLB = 0x00, P_CLBU = 0x04, P_FB = 0x08, P_FBU = 0x0C, P_IS = 0x10, P_IE = 0x14, P_CMD = 0x18,
       P_TFD = 0x20, P_SIG = 0x24, P_SSTS = 0x28, P_SERR = 0x30, P_CI = 0x38 };
/* mem: command list at 0 (1 KB), received FIS at 1 KB (256 bytes), command table at 2 KB */
#define A_CL   (mem)
#define A_RFIS (mem + 1024)
#define A_CT   (mem + 2048)
/* PRDT entries of 64 KB: BLK_BUF_BYTES in 16, the table fits in 2 KB */

static int a_wait_clear(int p, uint32_t reg, uint32_t bits, uint32_t ms)
{
    for (uint32_t i = 0; i < ms; i++) {
        if (!(PR(p, reg) & bits)) return 0;
        delay_us(1000);
    }
    return -1;
}
static void a_stop(int p)
{
    PR(p, P_CMD) = PR(p, P_CMD) & ~1u;                           /* ST */
    a_wait_clear(p, P_CMD, 1u << 15, 500);                       /* CR */
    PR(p, P_CMD) = PR(p, P_CMD) & ~(1u << 4);                    /* FRE */
    a_wait_clear(p, P_CMD, 1u << 14, 500);                       /* FR */
}
static int a_start(int p, char *why, unsigned whyn)
{
    a_stop(p);
    if (PR(p, P_CMD) & ((1u << 15) | (1u << 14))) { b_snprintf(why, whyn, "port does not stop"); return -1; }
    kmemset(mem, 0, 4096);
    uint64_t cl = pa(A_CL), fb = pa(A_RFIS);
    PR(p, P_CLB) = (uint32_t)cl; PR(p, P_CLBU) = (uint32_t)(cl >> 32);
    PR(p, P_FB) = (uint32_t)fb; PR(p, P_FBU) = (uint32_t)(fb >> 32);
    PR(p, P_SERR) = 0xFFFFFFFFu;
    PR(p, P_IE) = 0;
    PR(p, P_IS) = 0xFFFFFFFFu;
    PR(p, P_CMD) = PR(p, P_CMD) | 6u | (1u << 4);                /* spin up, power on, FRE */
    if (a_wait_clear(p, P_TFD, 0x88, 1000)) { b_snprintf(why, whyn, "disk busy"); return -1; }
    PR(p, P_CMD) = PR(p, P_CMD) | 1u;                            /* ST */
    a_port = p;
    a_fis_ok = 0;
    return 0;
}

/* one command in slot 0, data at buf: 0, or -1 */
static int a_cmd(uint8_t cmd, uint64_t lba, uint32_t count, uint32_t bytes, int write)
{
    int p = a_port;
    volatile uint8_t *ct = A_CT, *rf = A_RFIS;
    volatile uint32_t *hdr = (volatile uint32_t *)A_CL;
    if (a_bad || bytes > BLK_BUF_BYTES) return -1;
    for (int i = 0; i < 0x80; i++) ct[i] = 0;
    ct[0] = 0x27; ct[1] = 0x80; ct[2] = cmd;                      /* H2D register FIS, command */
    if (cmd == 0x25 || cmd == 0x35) {
        ct[4] = (uint8_t)lba; ct[5] = (uint8_t)(lba >> 8); ct[6] = (uint8_t)(lba >> 16);
        ct[7] = 0x40;                                            /* LBA */
        ct[8] = (uint8_t)(lba >> 24); ct[9] = (uint8_t)(lba >> 32); ct[10] = (uint8_t)(lba >> 40);
        ct[12] = (uint8_t)count; ct[13] = (uint8_t)(count >> 8);
    }
    unsigned n = 0;
    for (uint32_t off = 0; off < bytes; off += 65536, n++) {
        volatile uint32_t *e = (volatile uint32_t *)(ct + 0x80 + 16 * n);
        uint32_t len = bytes - off < 65536 ? bytes - off : 65536;
        uint64_t a = pa(buf + off);
        e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32); e[2] = 0; e[3] = len - 1;
    }
    hdr[0] = 5u | (write ? 1u << 6 : 0) | (uint32_t)n << 16;      /* 5 dwords of FIS */
    hdr[1] = 0;
    hdr[2] = (uint32_t)pa(ct); hdr[3] = (uint32_t)(pa(ct) >> 32);
    rf[0x40] = 0;                                                /* the D2H register FIS lands here */
    mb();
    PR(p, P_CI) = 1;
    uint64_t lim = req_deadline();
    if (a_fis_ok) {                                              /* wait in memory, then one CI read */
        while (rf[0x40] != 0x34) { if (rdtsc() > lim) goto stuck; cpu_relax(); }
        __asm__ volatile("" ::: "memory");
        if (rf[0x42] & 0x21) { a_bad = 1; return -1; }           /* ERR, DF: the port has stopped */
        while (PR(p, P_CI) & 1) { if (rdtsc() > lim) goto stuck; cpu_relax(); }
        return 0;
    }
    while (PR(p, P_CI) & 1) {
        if (PR(p, P_IS) & (1u << 30)) return -1;                 /* task file error */
        if (rdtsc() > lim) goto stuck;
        cpu_relax();
    }
    if (PR(p, P_TFD) & 0x21) return -1;
    return 0;
stuck:
    a_bad = 1;
    return -1;
}

static int a_rw(int write, uint64_t lba, uint32_t count)
{
    if (!count || count > 65536) return -1;
    int r = a_cmd(write ? 0x35 : 0x25, lba, count, count * 512u, write);
    if (!r && !a_fis_ok && A_RFIS[0x40] == 0x34) a_fis_ok = 1;   /* this emulation writes the FIS: wait on it from now on */
    return r;
}

/* look at every port's disk; 0 when pick() took one (left running) */
static int a_probe(struct blk_info *bi, blk_pick_fn pick)
{
    int io;
    uint64_t b = bar(5, &io);
    if (!b || io) { note(bi->where, "no ABAR"); return -1; }
    abar = mmio_map(b, 0x1100);
    if (!abar) { note(bi->where, "cannot map ABAR"); return -1; }
    a_bad = 0;
    AR(0x04) = AR(0x04) | 0x80000000u;                           /* GHC.AE */
    AR(0x04) = AR(0x04) & ~2u;                                   /* interrupts off */
    uint32_t cap = AR(0x00), pi = AR(0x0C);
    if (!(cap & 0x80000000u) && (pa(buf) + BLK_BUF_BYTES > (1ULL << 32) || pa(mem) + 65536 > (1ULL << 32))) {
        note(bi->where, "needs memory below 4 GB");
        return -1;
    }
    char base[32];
    b_snprintf(base, sizeof base, "%s", bi->where);
    for (int p = 0; p < 32; p++) {
        if (!((pi >> p) & 1)) continue;
        uint32_t ssts = PR(p, P_SSTS), sig = PR(p, P_SIG);
        if ((ssts & 0xF) != 3) continue;                         /* no device */
        b_snprintf(bi->where, sizeof bi->where, "%s port %d", base, p);
        const char *skip = sig == 0xEB140101u ? "ATAPI (CD), not used" : sig != 0x00000101u ? "not an ATA disk" : 0;
        char why[64];
        if (skip) { note(bi->where, skip); continue; }
        if (a_start(p, why, sizeof why)) { note(bi->where, why); continue; }
        uint16_t *w = (uint16_t *)buf;
        if (a_cmd(0xEC, 0, 0, 512, 0)) { a_stop(p); note(bi->where, "IDENTIFY failed"); a_bad = 0; continue; }
        id_str(bi->model, sizeof bi->model, (const uint8_t *)(w + 27), 40, 1);
        uint64_t n48 = (uint64_t)w[100] | (uint64_t)w[101] << 16 | (uint64_t)w[102] << 32 | (uint64_t)w[103] << 48;
        int lba48 = (w[83] >> 10) & 1, bigsec = (w[106] & 0xC000) == 0x4000 && (w[106] >> 12) & 1;
        bi->flush = 1;
        bi->sector = 512;
        bi->sectors = n48;
        bi->max_xfer = BLK_BUF_BYTES;
        skip = !lba48 || !n48 ? "no 48-bit LBA" : bigsec ? "sectors other than 512 bytes" : 0;
        if (!skip && a_rw(0, 0, 1)) skip = "reading its first sector failed";
        bi->regs_per_req = a_fis_ok ? 2 : 0;                     /* the PxCI write and one read; 0: PxCI polled */
        if (!skip && pick(bi, buf, why, sizeof why)) return 0;
        note(bi->where, skip ? skip : why);
        a_stop(p);
        a_bad = 0;
    }
    return -1;
}

/* ------------------------------------------------------------ NVMe */

static volatile uint8_t *nv;
static uint32_t n_dstrd;
static int n_bad;
static uint32_t n_nsid;
#define NQ 16                       /* entries per queue */
/* mem: admin SQ at 0 (1 KB), admin CQ at 4 KB, I/O SQ at 8 KB, I/O CQ at 12 KB, PRP list at 16 KB, identify at 20 KB */
#define N_ASQ  (mem)
#define N_ACQ  (mem + 4096)
#define N_IOSQ (mem + 8192)
#define N_IOCQ (mem + 12288)
#define N_PRP  ((volatile uint64_t *)(mem + 16384))
#define N_ID   (mem + 20480)
static struct nq { volatile uint8_t *sq, *cq; uint16_t qid, tail, head, phase, cid; } n_adm, n_io;

static uint32_t nr32(uint32_t o) { return *(volatile uint32_t *)(nv + o); }
static void nw32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(nv + o) = v; }
static void nw64(uint32_t o, uint64_t v) { nw32(o, (uint32_t)v); nw32(o + 4, (uint32_t)(v >> 32)); }
static uint32_t n_db(int qid, int cq) { return 0x1000u + (uint32_t)(2 * qid + cq) * (4u << n_dstrd); }

static void nq_init(struct nq *q, volatile uint8_t *sq, volatile uint8_t *cq, uint16_t qid)
{
    q->sq = sq; q->cq = cq; q->qid = qid;
    q->tail = q->head = 0; q->phase = 1; q->cid = 0;
    for (int i = 0; i < NQ * 64; i++) sq[i] = 0;
    for (int i = 0; i < NQ * 16; i++) cq[i] = 0;
}

/* one command, cmd[0]'s command id filled in: 0, or -1 (a failed status or a timeout) */
static int n_cmd(struct nq *q, uint32_t cmd[16], uint32_t *dw0)
{
    if (n_bad) return -1;
    uint16_t cid = ++q->cid;
    cmd[0] = (cmd[0] & 0xFFFF) | (uint32_t)cid << 16;
    volatile uint32_t *s = (volatile uint32_t *)(q->sq + 64u * q->tail);
    for (int i = 0; i < 16; i++) s[i] = cmd[i];
    q->tail = (uint16_t)((q->tail + 1) % NQ);
    mb();
    nw32(n_db(q->qid, 0), q->tail);
    uint64_t lim = req_deadline();
    volatile uint32_t *c = (volatile uint32_t *)(q->cq + 16u * q->head);
    for (;;) {
        if (((c[3] >> 16) & 1) == q->phase) break;
        if (rdtsc() > lim) { n_bad = 1; return -1; }
        cpu_relax();
    }
    __asm__ volatile("" ::: "memory");
    uint32_t d3 = c[3], d0 = c[0];
    q->head = (uint16_t)(q->head + 1);
    if (q->head == NQ) { q->head = 0; q->phase ^= 1; }
    nw32(n_db(q->qid, 1), q->head);
    if (dw0) *dw0 = d0;
    if ((d3 & 0xFFFF) != cid) { n_bad = 1; return -1; }          /* not our command: give up on it */
    return (d3 >> 17) & 0x7FFF ? -1 : 0;
}

static void n_prp(uint32_t cmd[16], uint32_t bytes)
{
    uint64_t a = pa(buf);
    cmd[6] = (uint32_t)a; cmd[7] = (uint32_t)(a >> 32);
    uint64_t p2 = 0;
    if (bytes > 8192) {
        uint32_t pages = (bytes + 4095) / 4096;
        for (uint32_t i = 1; i < pages; i++) N_PRP[i - 1] = a + 4096ULL * i;
        p2 = pa(N_PRP);
    } else if (bytes > 4096) p2 = a + 4096;
    cmd[8] = (uint32_t)p2; cmd[9] = (uint32_t)(p2 >> 32);
}

static int n_rw(int write, uint64_t lba, uint32_t count)
{
    uint32_t bytes = count * cur.sector;
    if (!count || bytes > cur.max_xfer) return -1;
    uint32_t c[16] = { write ? 0x01u : 0x02u, n_nsid };
    n_prp(c, bytes);
    c[10] = (uint32_t)lba; c[11] = (uint32_t)(lba >> 32); c[12] = count - 1;
    return n_cmd(&n_io, c, 0);
}

static void n_off(void)
{
    nw32(0x14, nr32(0x14) & ~1u);
    for (int i = 0; i < 2000 && (nr32(0x1C) & 1); i++) delay_us(1000);
}

static int n_probe(struct blk_info *bi, blk_pick_fn pick)
{
    int io;
    char why[64];
    uint64_t b = bar(0, &io);
    const char *fail = 0;
    if (!b || io) fail = "no BAR0";
    else if (!(nv = mmio_map(b, 0x4000))) fail = "cannot map BAR0";
    if (fail) { note(bi->where, fail); return -1; }
    n_bad = 0;
    uint64_t cap = (uint64_t)nr32(0) | (uint64_t)nr32(4) << 32;
    uint32_t mqes = (uint32_t)(cap & 0xFFFF) + 1, to = (uint32_t)((cap >> 24) & 0xFF) * 500 + 500;
    n_dstrd = (uint32_t)((cap >> 32) & 0xF);
    if (to > 30000) to = 30000;
    if (mqes < 2 || !((cap >> 37) & 1) || ((cap >> 48) & 0xF)) fail = "unsupported (queue size, NVM command set or 4 KB pages)";
    if (!fail) {
        n_off();
        if (nr32(0x1C) & 1) fail = "does not stop";
    }
    uint16_t qn = mqes < NQ ? (uint16_t)mqes : NQ;
    if (!fail && qn < NQ) fail = "queues too small";
    if (!fail) {
        nq_init(&n_adm, N_ASQ, N_ACQ, 0);
        nw32(0x24, (uint32_t)(NQ - 1) << 16 | (NQ - 1));
        nw64(0x28, pa(N_ASQ));
        nw64(0x30, pa(N_ACQ));
        nw32(0x14, 1u | (6u << 16) | (4u << 20));               /* EN, 4 KB pages, 64/16-byte entries */
        uint32_t i;
        for (i = 0; i < to && !(nr32(0x1C) & 3); i++) delay_us(1000);
        if ((nr32(0x1C) & 3) != 1) fail = "does not start";
    }
    uint32_t nn = 0;
    if (!fail) {
        uint32_t c[16] = { 0x06, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };   /* Identify controller */
        uint64_t a = pa(N_ID);
        c[6] = (uint32_t)a; c[7] = (uint32_t)(a >> 32);
        if (n_cmd(&n_adm, c, 0)) fail = "Identify failed";
        else {
            id_str(bi->model, sizeof bi->model, N_ID + 24, 40, 0);
            uint8_t mdts = N_ID[77];
            nn = (uint32_t)N_ID[516] | (uint32_t)N_ID[517] << 8 | (uint32_t)N_ID[518] << 16 | (uint32_t)N_ID[519] << 24;
            bi->max_xfer = BLK_BUF_BYTES;
            if (mdts && mdts < 9) bi->max_xfer = 4096u << mdts;   /* 2^MDTS pages of 4 KB */
        }
    }
    if (!fail) {
        nq_init(&n_io, N_IOSQ, N_IOCQ, 1);
        uint32_t cq[16] = { 0x05 }, sq[16] = { 0x01 };
        cq[6] = (uint32_t)pa(N_IOCQ); cq[7] = (uint32_t)(pa(N_IOCQ) >> 32);
        cq[10] = (uint32_t)(NQ - 1) << 16 | 1; cq[11] = 1;       /* contiguous, interrupts off */
        sq[6] = (uint32_t)pa(N_IOSQ); sq[7] = (uint32_t)(pa(N_IOSQ) >> 32);
        sq[10] = (uint32_t)(NQ - 1) << 16 | 1; sq[11] = 1u << 16 | 1;
        if (n_cmd(&n_adm, cq, 0) || n_cmd(&n_adm, sq, 0)) fail = "I/O queue setup failed";
    }
    if (fail) { note(bi->where, fail); n_off(); return -1; }
    char base[32];
    b_snprintf(base, sizeof base, "%s", bi->where);
    if (nn > 4) nn = 4;
    for (uint32_t ns = 1; ns <= nn; ns++) {
        b_snprintf(bi->where, sizeof bi->where, "%s ns %u", base, ns);
        uint32_t c[16] = { 0x06, ns, 0, 0, 0, 0, 0, 0, 0, 0, 0 };  /* Identify namespace */
        c[6] = (uint32_t)pa(N_ID); c[7] = (uint32_t)(pa(N_ID) >> 32);
        const char *skip = 0;
        if (n_cmd(&n_adm, c, 0)) skip = "Identify namespace failed";
        uint64_t nsze = 0;
        uint32_t lbads = 0;
        if (!skip) {
            for (int i = 7; i >= 0; i--) nsze = nsze << 8 | N_ID[i];
            uint32_t f = N_ID[26] & 0xF;
            lbads = N_ID[128 + 4 * f + 2];
            if (!nsze) skip = "namespace not active";
            else if (lbads != 9 && lbads != 12) skip = "LBA size other than 512 or 4096 bytes";
        }
        if (!skip) {
            n_nsid = ns;
            bi->sector = 1u << lbads;
            bi->sectors = nsze;
            bi->flush = 1;
            bi->regs_per_req = 2;                                /* SQ tail and CQ head doorbells */
            cur = *bi;
            if (n_rw(0, 0, 1)) skip = "reading its first sector failed";
        }
        if (!skip && pick(bi, buf, why, sizeof why)) return 0;
        note(bi->where, skip ? skip : why);
        if (n_bad) break;
    }
    if (!nn) note(base, "no namespaces");
    n_off();
    return -1;
}

/* ------------------------------------------------------------ virtio-blk */

struct vdesc { uint64_t addr; uint32_t len; uint16_t flags, next; };
#define VQ_MAX 128
static volatile struct vdesc *vdesc;
static volatile uint16_t *vavail, *vused;
static uint16_t vq_n, v_avail_idx, v_last_used;
static volatile uint16_t *v_notify;
static volatile uint8_t *vcom, *vdev;
static uint16_t vio;
static uint32_t v_seg;              /* bytes per data descriptor at most */
static int v_bad;
/* mem: the ring at 0 (32 KB, legacy layout), the request header at 40 KB, the status byte at 40 KB + 64 */
#define V_HDR (mem + 40960)
#define V_ST  (mem + 40960 + 64)

static uint8_t c8(int o) { return vcom[o]; }
static uint16_t c16(int o) { return *(volatile uint16_t *)(vcom + o); }
static uint32_t c32(int o) { return *(volatile uint32_t *)(vcom + o); }
static void w8(int o, uint8_t v) { vcom[o] = v; }
static void w16(int o, uint16_t v) { *(volatile uint16_t *)(vcom + o) = v; }
static void w32(int o, uint32_t v) { *(volatile uint32_t *)(vcom + o) = v; }
static void w64(int o, uint64_t v) { w32(o, (uint32_t)v); w32(o + 4, (uint32_t)(v >> 32)); }

static int v_caps(uint32_t *mult, uint64_t *nlen)
{
    volatile uint8_t *notify = 0;
    vcom = vdev = 0;
    if (!(cfg(0x04) & (1u << 20))) return -1;
    int p = (int)(cfg(0x34) & 0xFC);
    for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
        uint32_t h = cfg(p);
        if ((h & 0xFF) == 0x09 && ((h >> 16) & 0xFF) >= 16) {
            int type = (int)((h >> 24) & 0xFF), bi = (int)(cfg(p + 4) & 0xFF), io;
            uint32_t off = cfg(p + 8), len = cfg(p + 12);
            uint64_t b = bar(bi, &io);
            if (b && !io && len && len <= (1u << 24) && (type == 1 || type == 2 || type == 4)) {
                volatile uint8_t *v = mmio_map(b + off, len);
                if (type == 1 && len >= 0x38 && !vcom) vcom = v;
                if (type == 4 && len >= 24 && !vdev) vdev = v;
                if (type == 2 && ((h >> 16) & 0xFF) >= 20 && !notify) { notify = v; *mult = cfg(p + 16); *nlen = len; }
            }
        }
        p = (int)((h >> 8) & 0xFC);
    }
    if (!vcom || !notify || !vdev) return -1;
    v_notify = (volatile uint16_t *)notify;
    return 0;
}

static void v_ring(uint16_t n)
{
    kmemset(mem, 0, 40960 + 128);
    vq_n = n;
    vdesc = (volatile struct vdesc *)mem;
    vavail = (volatile uint16_t *)(mem + 16u * n);
    vused = (volatile uint16_t *)(mem + ((16u * n + 6 + 2u * n + 4095) & ~4095u));
    vavail[0] = 1;                                               /* no interrupts: we poll */
    v_avail_idx = v_last_used = 0;
}

static void v_kick(void)
{
    if (kind == K_VLEGACY) outw((uint16_t)(vio + 0x10), 0);
    else *v_notify = 0;
}

/* one request: type 0 IN, 1 OUT, 4 FLUSH; 0, or -1 */
static int v_req(uint32_t type, uint64_t sector, uint32_t bytes)
{
    if (v_bad) return -1;
    volatile uint8_t *h = V_HDR;
    *(volatile uint32_t *)h = type; *(volatile uint32_t *)(h + 4) = 0; *(volatile uint64_t *)(h + 8) = sector;
    *V_ST = 0xFF;
    unsigned d = 0;
    vdesc[d] = (struct vdesc){ pa(h), 16, 1, 1 };
    d++;
    for (uint32_t off = 0; off < bytes; off += v_seg, d++) {
        uint32_t len = bytes - off < v_seg ? bytes - off : v_seg;
        vdesc[d] = (struct vdesc){ pa(buf + off), len, (uint16_t)(1 | (type == 0 ? 2 : 0)), (uint16_t)(d + 1) };
    }
    vdesc[d] = (struct vdesc){ pa(V_ST), 1, 2, 0 };
    vavail[2 + v_avail_idx % vq_n] = 0;
    wmb();
    vavail[1] = ++v_avail_idx;
    mb();
    v_kick();
    uint64_t lim = req_deadline();
    while (vused[1] == v_last_used) { if (rdtsc() > lim) { v_bad = 1; return -1; } cpu_relax(); }
    __asm__ volatile("" ::: "memory");
    volatile uint32_t *e = (volatile uint32_t *)((volatile uint8_t *)vused + 4 + 8u * (v_last_used % vq_n));
    uint32_t id = e[0];
    v_last_used++;
    if (id != 0 || vused[1] != v_last_used) { v_bad = 1; return -1; }
    return *V_ST == 0 ? 0 : -1;
}

static int v_probe(struct blk_info *bi, blk_pick_fn pick)
{
    uint32_t mult = 0, size_max = 0, seg_max = 0;
    uint64_t nlen = 0, cap = 0, feat = 0;
    const char *fail = 0;
    v_bad = 0;
    if (!v_caps(&mult, &nlen)) {
        kind = K_VMODERN;
        w8(0x14, 0);
        for (int i = 0; i < 100 && c8(0x14); i++) delay_us(1000);
        w8(0x14, 1); w8(0x14, 3);
        w32(0x00, 1); uint32_t hi = c32(0x04);
        w32(0x00, 0); uint32_t lo = c32(0x04);
        feat = (uint64_t)hi << 32 | lo;
        uint32_t want = lo & ((1u << 1) | (1u << 2) | (1u << 5) | (1u << 9));   /* SIZE_MAX SEG_MAX RO FLUSH */
        if (!(hi & 1)) fail = "no VERSION_1";
        else {
            w32(0x08, 0); w32(0x0C, want);
            w32(0x08, 1); w32(0x0C, 1);
            w8(0x14, 3 | 8);
            if (!(c8(0x14) & 8)) fail = "features refused";
        }
        if (!fail) {
            w16(0x16, 0);
            uint16_t max = c16(0x18), n = VQ_MAX;
            while (n > max) n >>= 1;
            if (n < 8) fail = "queue too small";
            else {
                v_ring(n);
                w16(0x18, n);
                w16(0x1A, 0xFFFF);
                w64(0x20, pa(vdesc)); w64(0x28, pa(vavail)); w64(0x30, pa(vused));
                uint64_t at = (uint64_t)c16(0x1E) * mult;
                if (at + 2 > nlen) fail = "notify area too small";
                else {
                    v_notify = (volatile uint16_t *)((volatile uint8_t *)v_notify + at);
                    w16(0x1C, 1);
                    w8(0x14, 0x0F);
                }
            }
        }
        if (!fail) {
            cap = (uint64_t)*(volatile uint32_t *)vdev | (uint64_t)*(volatile uint32_t *)(vdev + 4) << 32;
            size_max = *(volatile uint32_t *)(vdev + 8);
            seg_max = *(volatile uint32_t *)(vdev + 12);
        } else w8(0x14, 0x80);
        b_snprintf(bi->driver, sizeof bi->driver, "virtio-modern");
    } else {
        int io;
        uint64_t b = bar(0, &io);
        if (bi->dev != 0x1001 || !b || !io) fail = "no usable interface";
        else {
            kind = K_VLEGACY;
            vio = (uint16_t)b;
            outb((uint16_t)(vio + 0x12), 0);
            outb((uint16_t)(vio + 0x12), 1); outb((uint16_t)(vio + 0x12), 3);
            feat = inl(vio);
            outl((uint16_t)(vio + 0x04), (uint32_t)feat & ((1u << 1) | (1u << 2) | (1u << 5) | (1u << 9)));
            outw((uint16_t)(vio + 0x0E), 0);
            uint16_t n = inw((uint16_t)(vio + 0x0C));
            if (n < 8 || n > 1024 || (n & (n - 1))) fail = "queue size unusable";
            else {                                               /* legacy: the device's size; up to 1024 fits in 40 KB */
                v_ring(n);
                outl((uint16_t)(vio + 0x08), (uint32_t)(pa(vdesc) >> 12));
                outb((uint16_t)(vio + 0x12), 7);
                cap = (uint64_t)inl((uint16_t)(vio + 0x14)) | (uint64_t)inl((uint16_t)(vio + 0x18)) << 32;
                size_max = inl((uint16_t)(vio + 0x1C));
                seg_max = inl((uint16_t)(vio + 0x20));
            }
            if (fail) outb((uint16_t)(vio + 0x12), 0x80);
        }
        b_snprintf(bi->driver, sizeof bi->driver, "virtio-legacy");
    }
    if (!fail) {
        int has_size = (feat >> 1) & 1, has_seg = (feat >> 2) & 1;
        v_seg = has_size && size_max >= 4096 ? (size_max & ~4095u) : BLK_BUF_BYTES;
        if (v_seg > BLK_BUF_BYTES) v_seg = BLK_BUF_BYTES;
        uint32_t segs = vq_n - 2u;
        if (has_seg && seg_max && seg_max < segs) segs = seg_max;
        uint64_t mx = (uint64_t)v_seg * segs;
        bi->max_xfer = mx < BLK_BUF_BYTES ? (uint32_t)(mx & ~4095ULL) : BLK_BUF_BYTES;
        if (bi->max_xfer < 4096) fail = "segments too small";
        if (bi->max_xfer < BLK_BUF_BYTES && v_seg > bi->max_xfer) v_seg = bi->max_xfer;
    }
    char why[64];
    const char *skip = fail;
    if (!skip && ((feat >> 5) & 1)) skip = "read-only disk";
    if (!skip) {
        b_snprintf(bi->model, sizeof bi->model, "virtio-blk %04x:%04x", bi->ven, bi->dev);
        bi->sector = 512;
        bi->sectors = cap;
        bi->flush = (int)((feat >> 9) & 1);
        bi->regs_per_req = 1;                                    /* the notify */
        if (v_req(0, 0, 512)) skip = "reading its first sector failed";
    }
    if (!skip && pick(bi, buf, why, sizeof why)) return 0;
    note(bi->where, skip ? skip : why);
    if (kind == K_VLEGACY) outb((uint16_t)(vio + 0x12), 0);
    else if (vcom) w8(0x14, 0);
    return -1;
}

/* ------------------------------------------------------------ the interface */

int blk_find(struct blk_info *bi, blk_pick_fn pick, char *log, unsigned logn)
{
    lg = log; lgn = logn;
    log[0] = 0;
    kind = K_NONE;
    if (!buf) {
        uint8_t *m = kalloc_keep(BLK_BUF_BYTES + 65536);
        if (!m) { b_snprintf(log, logn, "no memory for the disk buffers"); return -1; }
        buf = m; mem = m + BLK_BUF_BYTES;
    }
    ncand = 0;
    kmemset(bus_seen, 0, sizeof bus_seen);
    scan(0, 0);
    for (int i = 0; i < ncand; i++) {
        pb = cands[i].b; pd = cands[i].d; pf = cands[i].f;
        uint32_t id = cfg(0);
        kmemset(bi, 0, sizeof *bi);
        bi->ven = (uint16_t)id; bi->dev = (uint16_t)(id >> 16);
        b_snprintf(bi->where, sizeof bi->where, "%02x:%02x.%x", pb, pd, pf);
        /* memory and I/O decode, bus master, INTx off */
        pci_wr(pb, pd, pf, 0x04, (cfg(0x04) & 0xFFFF) | 0x7 | (1u << 10));
        int k = cands[i].k, r = -1;
        if (k == K_AHCI) {
            kind = K_AHCI;
            b_snprintf(bi->ctrl, sizeof bi->ctrl, "ahci");
            b_snprintf(bi->driver, sizeof bi->driver, "ahci");
            r = a_probe(bi, pick);
        } else if (k == K_NVME) {
            kind = K_NVME;
            b_snprintf(bi->ctrl, sizeof bi->ctrl, "nvme");
            b_snprintf(bi->driver, sizeof bi->driver, "nvme");
            r = n_probe(bi, pick);
        } else {
            b_snprintf(bi->ctrl, sizeof bi->ctrl, "virtio-blk");
            r = v_probe(bi, pick);
        }
        if (!r) { cur = *bi; return 0; }
        kind = K_NONE;
    }
    if (!ncand) b_snprintf(log, logn, "no AHCI, NVMe or virtio-blk controller");
    return -1;
}

uint8_t *blk_buf(void) { return buf; }

int blk_io(int write, uint64_t lba, uint32_t count)
{
    if (!count || (uint64_t)count * cur.sector > cur.max_xfer || lba >= cur.sectors || count > cur.sectors - lba) return -1;
    if (kind == K_AHCI) return a_rw(write, lba, count);
    if (kind == K_NVME) return n_rw(write, lba, count);
    if (kind == K_VMODERN || kind == K_VLEGACY) return v_req(write ? 1 : 0, lba, count * 512u);
    return -1;
}

int blk_flush(void)
{
    if (!cur.flush) return 0;
    if (kind == K_AHCI) return a_cmd(0xEA, 0, 0, 0, 0);
    if (kind == K_NVME) { uint32_t c[16] = { 0x00, n_nsid }; return n_cmd(&n_io, c, 0); }
    if (kind == K_VMODERN || kind == K_VLEGACY) return v_req(4, 0, 0);
    return -1;
}

void blk_doorbell(uint64_t n)
{
    if (kind == K_AHCI) for (uint64_t i = 0; i < n; i++) PR(a_port, P_CI) = 0;   /* no slot set: nothing to run */
    else if (kind == K_NVME) { uint32_t o = n_db(1, 0); for (uint64_t i = 0; i < n; i++) nw32(o, n_io.tail); }
    else if (kind == K_VMODERN) for (uint64_t i = 0; i < n; i++) *v_notify = 0;
    else if (kind == K_VLEGACY) for (uint64_t i = 0; i < n; i++) outw((uint16_t)(vio + 0x10), 0);
}
