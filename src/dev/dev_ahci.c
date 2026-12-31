/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_ahci.c - see dev_ahci.h. */
#include "dev/dev_ahci.h"
#include "disk/drives.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "disk/disk_guard.h"
#include "core/boot_trace.h"

#define AHCI_MAXXFER (64u << 20)

/* PxCMD */
#define PCMD_ST    0x00000001u
#define PCMD_SUD   0x00000002u
#define PCMD_POD   0x00000004u
#define PCMD_CLO   0x00000008u
#define PCMD_FRE   0x00000010u
#define PCMD_FR    0x00004000u
#define PCMD_CR    0x00008000u
#define PCMD_HPCP  0x00040000u   /* hot-plug capable port (0.6: disk attach/detach) */
#define PCMD_RW    (PCMD_ST | PCMD_FRE | 0x07000000u)   /* + ATAPI, DLAE, ALPE */
/* PxIS */
#define PIS_DHRS   0x00000001u
#define PIS_PSS    0x00000002u
#define PIS_SDBS   0x00000008u
#define PIS_PCS    0x00000040u   /* port connect change: PxSERR.DIAG.X, read-only here */
#define PIS_PRCS   0x00400000u   /* PhyRdy change: PxSERR.DIAG.N, read-only here */
/* PxSERR.DIAG */
#define SERR_N     0x00010000u   /* PhyRdy changed */
#define SERR_X     0x04000000u   /* device presence changed (exchanged) */
#define PIS_HBFS   0x20000000u
#define PIS_TFES   0x40000000u

struct ahci_state ahci;

/* VSLOP_DEBUG=ahci: one line per command (first 200000), for guests whose
 * driver disagrees with the device model */
static int ahci_dbg(void)
{
    static int seen, on, left = 200000;   /* enough for a whole Windows setup */
    return debug_on("ahci", &seen, &on) && left > 0 && left--;
}

/* Port pi's data buffer, at least n bytes (review D15: one per port, so the
 * worker's command and another port's inline one never share it). */
static uint8_t *ahci_buffer(int pi, uint64_t n)
{
    if (n > ahci.bufsz[pi]) {
        free(ahci.buf[pi]);
        ahci.buf[pi] = malloc((size_t)n);
        ahci.bufsz[pi] = ahci.buf[pi] ? (size_t)n : 0;
    }
    return ahci.buf[pi];
}

static void ahci_update_irq(void)
{
    if (!ahci.pci) return;
    int level = 0;
    for (int i = 0; i < AHCI_PORTS; i++)
        if (ahci.p[i].is & ahci.p[i].ie) level = 1;
    int on = level && (ahci.ghc & 2), was = ahci.pci->irq_level;
    pci_irq(ahci.pci, on);
    /* An MSI is a message, not a line: pci_irq() sends one only when the
     * level rises. With both ports busy that loses completions: port 1's
     * interrupt is still pending when port 0 finishes a command, so no new
     * message; the driver then clears port 1 and returns, and port 0's
     * completion waits forever (Windows setup stuck copying from DVD to
     * disk). So send again whenever something is still pending after a
     * change, as QEMU's ahci_check_irq() does; a spare message is harmless,
     * the driver finds nothing new and returns. */
    if (on && was && pci_msi_on(ahci.pci)) pci_msi_send(ahci.pci);
}
static uint32_t ahci_is(void)
{
    uint32_t is = 0;
    for (int i = 0; i < AHCI_PORTS; i++)
        if (ahci.p[i].is & ahci.p[i].ie) is |= 1u << i;
    return is;
}

/* ------------------------------------------------------ received FISes */
static uint8_t *ahci_rfis(AhciPort *p, uint32_t off, uint32_t n)
{
    if (!(p->cmd & PCMD_FRE)) return NULL;
    return gpa_ptr(((uint64_t)p->fbu << 32 | p->fb) + off, n);
}
/* Device-to-host register FIS: the task file after a command. */
static void ahci_d2h(AhciPort *p)
{
    AtaDev *d = &p->ch.d[0];
    uint8_t *f = ahci_rfis(p, 0x40, 20);
    p->tfd = d->status | (uint32_t)d->err << 8;
    if (f) {
        memset(f, 0, 20);
        f[0] = 0x34; f[1] = 0x40; f[2] = d->status; f[3] = d->err;
        f[4] = d->lbal; f[5] = d->lbam; f[6] = d->lbah; f[7] = d->dev;
        f[8] = d->hlbal; f[9] = d->hlbam; f[10] = d->hlbah;
        f[12] = d->nsect; f[13] = d->hnsect;
    }
    p->is |= PIS_DHRS;
}
/* PIO setup FIS: posted for PIO data commands, before the final D2H one. */
static void ahci_pio_setup(AhciPort *p, uint32_t n, int to_host)
{
    AtaDev *d = &p->ch.d[0];
    uint8_t *f = ahci_rfis(p, 0x20, 20);
    if (f) {
        memset(f, 0, 20);
        f[0] = 0x5F; f[1] = (uint8_t)(0x40 | (to_host ? 0x20 : 0));
        f[2] = ATA_IDLE | ATA_DRQ; f[3] = d->err;
        f[4] = d->lbal; f[5] = d->lbam; f[6] = d->lbah; f[7] = d->dev;
        f[8] = d->hlbal; f[9] = d->hlbam; f[10] = d->hlbah;
        f[12] = d->nsect; f[13] = d->hnsect;
        f[15] = d->status;                    /* E_Status: status at the end */
        f[16] = L8(n); f[17] = H8(n);
    }
    p->is |= PIS_PSS;
}
/* Set Device Bits FIS: NCQ commands `tags` are done. */
static void ahci_sdb(AhciPort *p, uint32_t tags)
{
    AtaDev *d = &p->ch.d[0];
    uint8_t *f = ahci_rfis(p, 0x58, 8);
    if (f) {
        f[0] = 0xA1; f[1] = 0x40; f[2] = d->status & 0x77; f[3] = d->err;
        f[4] = (uint8_t)tags; f[5] = (uint8_t)(tags >> 8); f[6] = (uint8_t)(tags >> 16); f[7] = (uint8_t)(tags >> 24);
    }
    p->sact &= ~tags;
    p->tfd = d->status | (uint32_t)d->err << 8;
    p->is |= PIS_SDBS;
}

/* ------------------------------------------------------ who runs a command
 * Review D14 (SEC-006 family). A PxCI write runs the port's commands itself
 * while they move at most AHCI_INLINE bytes together (what Windows and
 * Linux send: up to a few MB a command), so a small read finishes inside
 * the exit with no thread switch. The first command past that, and every
 * later one on that port, goes to the worker thread (ahci_worker()): it
 * takes the device lock, moves AHCI_CHUNK bytes, lets go (ahci_yield())
 * so other CPUs and the window can run, takes it again, and so on; it
 * also lets go between passes over the ports. Completion (FIS, PxCI,
 * interrupt) is as before, under the lock, from whichever thread ran it.
 *
 * While the worker has a port (wk_port), register writes on it only add
 * commands and wake it; nothing else runs that port's commands. A port
 * reset, ST off, COMRESET, HBA or machine reset or a snapshot load bumps
 * gen[port]: a command the worker had let go of the lock for is dropped
 * when it takes it back (AHCI_XFER_GONE), touching nothing - what a
 * controller reset does to a command in flight. Everything here is under
 * the device lock; the worker's own fields too.
 *
 * Without a thread (host_thread() failed, the tests' stub platforms) every
 * command runs inside the register write, as before. */
#define AHCI_INLINE (4u << 20)
#define AHCI_CHUNK  (4u << 20)

/* The worker between two chunks of port pi's command. 1 = the port was
 * reset meanwhile: drop the command. Inline (not the worker): never lets
 * go, 0. */
static int ahci_yield(int pi)
{
    if (!ahci.on_worker) return 0;
    unsigned g = ahci.gen[pi];
    ahci.on_worker = 0;
    ahci.wk_yields++;
    UNLOCK();
    LOCK();
    ahci.on_worker = 1;
    return ahci.gen[pi] != g;
}

/* The host flush of port pi's disk k, for FLUSH CACHE (EXT) and an NCQ
 * write with FUA. It takes milliseconds, hundreds of them on a busy host
 * drive (KVM, a Linux guest's fsyncs: 5.5 ms on average, 231 ms at most):
 * run inline it held the guest's CPU in its PxCI write that long - Linux's
 * blk_mq_requeue_work "hogged CPU for >10000us" - and under the device
 * lock every other CPU's device access waited too. So ahci_exec() hands
 * these commands to the worker, which flushes with the lock let go. While
 * it does, flushing[pi] is set and the command stays in PxCI with
 * wk_port[pi] set: disk detach (ahci_hotplug()), snapshot save
 * (snap_dev_check()) and load (ahci_quiesce()) refuse or wait, and
 * disk_reopen() leaves k alone (k->unlocked_io), so k and its handles stay
 * as they are; another CPU's I/O on other disks goes on meanwhile. A
 * host flush and a write on the same handle from two threads are safe on
 * both hosts (FlushFileBuffers, fdatasync). Inline (no worker thread) it
 * runs under the lock as before. 1 = done, 0 = failed (reported as
 * ata_flush() does), -1 = the port was reset meanwhile: drop the command. */
static int ahci_flush(int pi, Disk *k)
{
    if (!ahci.on_worker) return ata_flush(k);
    unsigned g = ahci.gen[pi];
    ahci.flushing[pi] = 1;
    k->unlocked_io++;
    ahci.on_worker = 0;
    ahci.wk_flushes++;
    UNLOCK();
    host_io_error();                          /* (per thread) */
    int ok = disk_flush(k);
    int e = ok ? HOST_IO_OK : host_io_error();
    LOCK();
    ahci.on_worker = 1;
    k->unlocked_io--;
    ahci.flushing[pi] = 0;
    if (ahci.gen[pi] != g) return -1;
    if (!ok && e != HOST_IO_OK) disk_guard_failed(k, e, 0);
    return ok;
}
/* A command whose answer waits for a host flush (ahci_flush()): FLUSH
 * CACHE (EXT), or an NCQ write with FUA (device bit 7). fis: the copy. */
static int ahci_is_flush(const AtaDev *d, const uint8_t *fis)
{
    if (fis[0] != 0x27 || !(fis[1] & 0x80) || !d->disk || d->atapi) return 0;
    return fis[2] == 0xE7 || fis[2] == 0xEA || (fis[2] == 0x61 && (fis[7] & 0x80));
}

/* ---------------------------------------------------------------- PRDT
 * Each entry: data base address (64-bit), and in dword 3 the byte count
 * minus one (bits 21:0) and an interrupt-on-completion flag (ignored). */
static uint64_t ahci_prdt_size(const uint8_t *t, int n)
{
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += (rd32_p(t + 0x80 + 16 * i + 12) & 0x3FFFFF) + 1;
    return s;
}
/* Copy `n` bytes between buf and the guest's buffers, starting `off` bytes
 * into what the PRDT describes; bytes moved, or -1 if a buffer is not in
 * RAM. Each entry is read once and bounded on its own (SEC-005). */
static int64_t ahci_prdt_copy_at(const uint8_t *t, int prdtl, uint64_t off, uint8_t *buf, uint64_t n, int to_guest)
{
    uint64_t pos = 0, done = 0;
    for (int i = 0; i < prdtl && done < n; i++) {
        const uint8_t *e = t + 0x80 + 16 * i;
        uint64_t a = (rd32_p(e) & ~1u) | (uint64_t)rd32_p(e + 4) << 32;
        uint64_t k = (rd32_p(e + 12) & 0x3FFFFF) + 1;
        if (pos + k <= off) { pos += k; continue; }
        uint64_t skip = off > pos ? off - pos : 0, m = k - skip;
        if (m > n - done) m = n - done;
        uint8_t *g = gpa_ptr(a + skip, m);
        if (!g) return -1;
        if (to_guest) memcpy(g, buf + done, (size_t)m); else memcpy(buf + done, g, (size_t)m);
        done += m;
        pos += k;
    }
    return (int64_t)done;
}
static int64_t ahci_prdt_copy(const uint8_t *t, int prdtl, uint8_t *buf, uint64_t n, int to_guest)
{
    return ahci_prdt_copy_at(t, prdtl, 0, buf, n, to_guest);
}
/* Bytes [off, off+n) of a read straight from the disk into guest memory,
 * when every PRD piece of that range holds whole sectors: 1 done, 0 not
 * possible (use the buffer), -1 error, -2 held (the drive went away). */
static int ahci_read_direct(const uint8_t *t, int prdtl, Disk *dk, uint64_t lba0, uint64_t off, uint64_t n)
{
    for (int pass = 0; pass < 2; pass++) {
        /* pass 0 only looks; pass 1 reads, checking each entry again on
         * its own (the table may be guest memory: race_ahci, SEC-005) */
        uint64_t pos = 0, done = 0;
        for (int i = 0; i < prdtl && done < n; i++) {
            const uint8_t *e = t + 0x80 + 16 * i;
            uint64_t a = (rd32_p(e) & ~1u) | (uint64_t)rd32_p(e + 4) << 32, k = (rd32_p(e + 12) & 0x3FFFFF) + 1;
            if (pos + k <= off) { pos += k; continue; }
            uint64_t skip = off > pos ? off - pos : 0, m = k - skip;
            if (m > n - done) m = n - done;
            uint8_t *g = gpa_ptr(a + skip, m);
            if (!g || m % dk->ssz || (off + done) % dk->ssz) {
                if (pass) return -1;
                return 0;
            }
            if (pass) {
                int r = disk_read_hold(dk, lba0 + (off + done) / dk->ssz, (uint32_t)(m / dk->ssz), g);
                if (r == DISK_HOLD) return -2;
                if (!r) return -1;
            }
            done += m;
            pos += k;
        }
        if (done != n) return pass ? -1 : 0;
    }
    return 1;
}
/* Sectors [lba, lba+cnt) of dk to (wr = 0) or from the guest's buffers,
 * through port pi. Bytes moved, -1, AHCI_XFER_HELD or AHCI_XFER_GONE. On
 * the worker, AHCI_CHUNK bytes per lock hold. A held write starts over
 * from its first chunk when retried (writing the same bytes again); so
 * does a read held because its drive went away (0.5). */
static int64_t ahci_xfer(int pi, const uint8_t *t, int prdtl, Disk *dk, uint64_t lba, uint32_t cnt, int wr)
{
    uint64_t n = (uint64_t)cnt * dk->ssz, chunk = AHCI_CHUNK / dk->ssz * dk->ssz;
    if (n > AHCI_MAXXFER || ahci_prdt_size(t, prdtl) < n || !chunk) return -1;
    for (uint64_t off = 0; off < n; off += chunk) {
        if (off && ahci_yield(pi)) return AHCI_XFER_GONE;
        uint64_t cs = n - off < chunk ? n - off : chunk, s0 = lba + off / dk->ssz;
        uint32_t sc = (uint32_t)(cs / dk->ssz);
        if (!wr) {
            int d = ahci_read_direct(t, prdtl, dk, lba, off, cs);
            if (d == -2) return AHCI_XFER_HELD;
            if (d < 0) return -1;
            if (d) continue;
        }
        uint8_t *b = ahci_buffer(pi, cs);
        if (!b) return -1;
        if (wr) {
            if (ahci_prdt_copy_at(t, prdtl, off, b, cs, 0) != (int64_t)cs) return -1;
            int r = disk_write_hold(dk, s0, sc, b);
            if (r == DISK_HOLD) return AHCI_XFER_HELD;
            if (!r) return -1;
        } else {
            int r = disk_read_hold(dk, s0, sc, b);
            if (r == DISK_HOLD) return AHCI_XFER_HELD;   /* a held read starts over too */
            if (!r) return -1;
            if (ahci_prdt_copy_at(t, prdtl, off, b, cs, 1) != (int64_t)cs) return -1;
        }
    }
    return (int64_t)n;
}
/* The same for a caller outside a port's command (tests/fuzz/race_ahci.c). */
int64_t ahci_disk_xfer(const uint8_t *t, int prdtl, Disk *dk, uint64_t lba, uint32_t cnt, int wr)
{
    return ahci_xfer(0, t, prdtl, dk, lba, cnt, wr);
}
/* The data of an ATAPI command (dev_ata.h left it as DMA_PKT_IN). As much
 * as the guest's buffers hold. */
static int64_t ahci_atapi_xfer(int pi, AtaChan *c, const uint8_t *t, int prdtl)
{
    uint64_t total = c->pk_total - c->pk_pos, room = ahci_prdt_size(t, prdtl);
    if (total > room) total = room;
    if (!total) return 0;
    if (total > AHCI_MAXXFER) return -1;
    Disk *dk = c->d[0].disk;
    if (!c->pk_disk) return ahci_prdt_copy(t, prdtl, c->pk_data + c->pk_pos, total, 1);
    uint64_t base = c->pk_lba * 2048 + c->pk_pos;
    for (uint64_t done = 0; done < total; ) {
        if (done && ahci_yield(pi)) return AHCI_XFER_GONE;
        if (c->pk_gen != dk->media_gen) return -1;   /* the disc changed while the lock was let go */
        uint64_t off = base + done, n = total - done;
        if (n > AHCI_CHUNK) n = AHCI_CHUNK;
        uint64_t s0 = off / 2048, s1 = (off + n + 2047) / 2048;
        uint8_t *b = ahci_buffer(pi, (s1 - s0) * 2048);
        if (!b || !disk_rw(dk, s0, (uint32_t)(s1 - s0), b, 0)) return -1;
        if (ahci_prdt_copy_at(t, prdtl, done, b + off % 2048, n, 1) != (int64_t)n) return -1;
        done += n;
    }
    return (int64_t)total;
}

/* ------------------------------------------------------------ commands */
static void ahci_signature(AhciPort *p)
{
    AtaChan *c = &p->ch;
    AtaDev *d = &c->d[0];
    c->sel = 0; c->ctl = 0x02; c->xfer = X_NONE; c->dma = DMA_NONE; c->bm_cmd = 0;
    d->hfeat = d->hnsect = d->hlbal = d->hlbam = d->hlbah = 0;
    if (!d->disk) { p->ssts = 0; p->sig = 0xFFFFFFFFu; p->tfd = 0x7F; return; }
    ata_signature(d);
    p->ssts = 0x133;                          /* device present, Gen 3 speed, active */
    p->sig = d->atapi ? 0xEB140101u : 0x00000101u;
    p->tfd = d->status | (uint32_t)d->err << 8;
}

/* READ/WRITE FPDMA QUEUED: count in the features registers, tag in count. */
static int ahci_ncq(AhciPort *p, int slot, const uint8_t *fis, const uint8_t *t, int prdtl, uint8_t *hdr)
{
    int pi = (int)(p - ahci.p);
    AtaDev *d = &p->ch.d[0];
    int wr = fis[2] == 0x61;
    uint32_t tag = fis[12] >> 3, cnt = fis[3] | (uint32_t)fis[11] << 8;
    uint64_t lba = fis[4] | (uint32_t)fis[5] << 8 | (uint32_t)fis[6] << 16 | (uint64_t)fis[8] << 24 |
                   (uint64_t)fis[9] << 32 | (uint64_t)fis[10] << 40;
    if (!cnt) cnt = 65536;
    p->ci &= ~(1u << slot);                   /* the command FIS was taken */
    int64_t m = -1;
    if (lba + cnt <= d->disk->nsec && !(wr && d->disk->ro)) m = ahci_xfer(pi, t, prdtl, d->disk, lba, cnt, wr);
    if (m == AHCI_XFER_GONE) return 3;                            /* the port was reset meanwhile */
    if (m == AHCI_XFER_HELD) { p->ci |= 1u << slot; return 2; }   /* run again by ahci_retry() */
    if (m >= 0 && wr && (fis[7] & 0x80)) {   /* FUA: on the disk before "done" */
        int f = ahci_flush(pi, d->disk);
        if (f < 0) return 3;
        if (!f) m = -1;
    }
    if (m < 0) {
        if (ahci_dbg()) fprintf(stderr, "ahci: port %d NCQ %s lba %llX count %u FAILED (prdtl %d)\n", (int)(p - ahci.p),
                                wr ? "write" : "read", (unsigned long long)lba, (unsigned)cnt, prdtl);
        d->status = ATA_IDLE | ATA_ERR; d->err = (wr && d->disk->ro) ? 0x04 : 0x10;
        ahci_d2h(p);
        p->is |= PIS_TFES;
        return 0;
    }
    uint32_t bc = (uint32_t)m;
    if ((hdr = gpa_ptr(((uint64_t)p->clbu << 32 | p->clb) + 32u * (uint32_t)slot, 32))) memcpy(hdr + 4, &bc, 4);
    if (ahci_dbg()) fprintf(stderr, "ahci: port %d NCQ %s tag %u lba %llX count %u -> %u bytes\n", (int)(p - ahci.p),
                            wr ? "write" : "read", (unsigned)tag, (unsigned long long)lba, (unsigned)cnt, (unsigned)bc);
    d->status = ATA_IDLE; d->err = 0;
    ahci_sdb(p, 1u << tag);
    return 1;
}

/* Run command slot `slot`. 0: it failed, and the port stops (PxIS.TFES);
 * 2: a write is held (disk_guard.h), the slot stays in PxCI; 3: dropped
 * (the port was reset while the worker let go of the lock); 4: too much
 * for this register write, left in PxCI for the worker (untouched). */
static int ahci_exec(AhciPort *p, int slot)
{
    int pi = (int)(p - ahci.p);
    AtaChan *c = &p->ch;
    AtaDev *d = &c->d[0];
    uint8_t *h = gpa_ptr(((uint64_t)p->clbu << 32 | p->clb) + 32u * (uint32_t)slot, 32);
    if (!h) { p->is |= PIS_HBFS; return 0; }
    uint32_t dw0 = rd32_p(h);
    int prdtl = (int)(dw0 >> 16);
    uint32_t tlen = 0x80 + 16u * (uint32_t)prdtl;
    const uint8_t *tg = gpa_ptr((rd32_p(h + 8) & ~0x7Fu) | (uint64_t)rd32_p(h + 12) << 32, tlen);
    if (!tg) { p->is |= PIS_HBFS; return 0; }
    /* Work on a copy of the command table (FIS, ATAPI packet, PRD entries),
     * taken once: another guest CPU can rewrite the original while this
     * command runs, and the transfer code reads the PRD entries more than
     * once (size check, then copy). Reading them twice from guest memory let
     * the second pass outrun the first one's bounds (SECURITY.md SEC-005).
     * At most 128 + 16 * 65535 bytes, in the port's own buffer (review D15:
     * the worker may be part way through another port's command). */
    if (tlen > ahci.tcopysz[pi]) {
        free(ahci.tcopy[pi]);
        ahci.tcopy[pi] = malloc(tlen);
        ahci.tcopysz[pi] = ahci.tcopy[pi] ? tlen : 0;
        if (!ahci.tcopy[pi]) { p->is |= PIS_HBFS; return 0; }
    }
    uint8_t *t = ahci.tcopy[pi];
    memcpy(t, tg, tlen);
    if (ahci.wk_evt && !ahci.on_worker) {     /* inline: within this write's share, else the worker's */
        uint64_t want = ahci_prdt_size(t, prdtl);
        if (want > AHCI_MAXXFER) want = AHCI_MAXXFER;
        if (want > ahci.inline_left || ahci_is_flush(d, t)) return 4;   /* a flush: never in the CPU's exit */
        ahci.inline_left -= want;
    }
    memset(h + 4, 0, 4);                      /* PRDBC: bytes transferred */
    const uint8_t *fis = t;
    if (fis[0] != 0x27 || !d->disk) { p->ci &= ~(1u << slot); return 1; }   /* not a host-to-device register FIS */
    if (!(fis[1] & 0x80)) {                   /* device control: software reset */
        if (!(fis[15] & 0x04)) { ahci_signature(p); ahci_d2h(p); }
        p->ci &= ~(1u << slot);
        return 1;
    }
    uint8_t cmd = fis[2];
    d->feat = fis[3]; d->hfeat = fis[11];
    d->lbal = fis[4]; d->lbam = fis[5]; d->lbah = fis[6]; d->dev = fis[7];
    d->hlbal = fis[8]; d->hlbam = fis[9]; d->hlbah = fis[10];
    d->nsect = fis[12]; d->hnsect = fis[13];
    if (!d->atapi && (cmd == 0x60 || cmd == 0x61)) return ahci_ncq(p, slot, fis, t, prdtl, h);

    c->sel = 0; c->ctl = 0x02; c->xfer = X_NONE; c->dma = DMA_NONE; c->bm_cmd = 0; c->rw = 0;
    if (!d->atapi && (cmd == 0xE7 || cmd == 0xEA)) {   /* FLUSH CACHE (EXT): ahci_flush(), not dev_ata.c's */
        int f = ahci_flush(pi, d->disk);
        if (f < 0) return 3;
        if (f) ata_done(c, 1); else ata_abort(c, 0x04);
    } else ata_command(c, cmd);
    if (c->xfer == X_PACKET) {                /* PACKET: the command is in the table */
        memcpy(c->buf, t + 0x40, 12);
        c->xfer = X_NONE;
        c->pk_dma = 1;                        /* the data, if any, comes back as DMA_PKT_IN */
        atapi_packet(c);
    }
    int64_t m = 0;
    int pio = 0, to_host = 1;
    if (c->dma == DMA_PKT_IN) {
        m = ahci_atapi_xfer(pi, c, t, prdtl);
        if (m == AHCI_XFER_GONE) return 3;
        c->dma = DMA_NONE;
        pio = !(d->feat & 1);
        if (m < 0) atapi_error(c, 3, 0x11, 0);
        else { d->nsect = 0x03; ata_done(c, 0); }
    } else if (c->dma == DMA_READ || c->dma == DMA_WRITE || (c->rw && (c->xfer == X_IN || c->xfer == X_OUT))) {
        int wr = c->dma == DMA_WRITE || c->xfer == X_OUT;
        pio = c->dma == DMA_NONE; to_host = !wr;
        c->dma = DMA_NONE;
        m = ahci_xfer(pi, t, prdtl, d->disk, c->lba, c->left, wr);
        if (m == AHCI_XFER_GONE) return 3;
        if (m == AHCI_XFER_HELD) { c->xfer = X_NONE; return 2; }
        if (m < 0) ata_abort(c, 0x10); else ata_done(c, 0);
    } else if (c->dma == DMA_TRIM) {          /* DATA SET MANAGEMENT: the range list from the guest */
        uint64_t n = (uint64_t)c->left * 512;
        uint8_t *b = ahci_buffer(pi, n);
        c->dma = DMA_NONE;
        m = b ? ahci_prdt_copy(t, prdtl, b, n, 0) : -1;
        if (m != (int64_t)n || !ata_trim(d->disk, b, (uint32_t)n)) { m = -1; ata_abort(c, 0x04); }
        else ata_done(c, 0);
    } else if (c->xfer == X_IN) {             /* IDENTIFY (PACKET) DEVICE */
        if (cmd == 0xEC) {                    /* SATA: NCQ, 32 deep; Gen 1-3 speeds */
            c->buf[150] = 31; c->buf[151] = 0;
            c->buf[152] = 0x0E; c->buf[153] = 0x01;
        }
        m = ahci_prdt_copy(t, prdtl, c->buf, c->len, 1);
        pio = 1;
        if (m < 0) ata_abort(c, 0x04); else ata_done(c, 0);
    }
    c->xfer = X_NONE;
    if (ahci_dbg()) {
        /* one write per line: PowerShell's 2> makes every write a line of its own */
        char pk[48] = "";
        if (d->atapi && cmd == 0xA0)
            snprintf(pk, sizeof pk, " packet %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X", t[0x40], t[0x41],
                     t[0x42], t[0x43], t[0x44], t[0x45], t[0x46], t[0x47], t[0x48], t[0x49]);
        fprintf(stderr, "ahci: port %d cmd %02X feat %02X lba %02X%02X%02X%02X%02X%02X count %02X%02X dev %02X prdtl %d"
                " -> %lld bytes, status %02X error %02X%s%s\n", (int)(p - ahci.p), cmd, fis[3], fis[10], fis[9], fis[8],
                fis[6], fis[5], fis[4], fis[13], fis[12], fis[7], prdtl, (long long)m, d->status, d->err,
                d->atapi ? " (ATAPI)" : "", pk);
    }
    if (m > 0 && (h = gpa_ptr(((uint64_t)p->clbu << 32 | p->clb) + 32u * (uint32_t)slot, 32))) {
        uint32_t bc = (uint32_t)m;                /* (the header again: the worker may have let go of the lock) */
        memcpy(h + 4, &bc, 4);
    }
    if (pio && m > 0) ahci_pio_setup(p, (uint32_t)m, to_host);
    ahci_d2h(p);
    if (d->status & ATA_ERR) { p->is |= PIS_TFES; return 0; }
    p->ci &= ~(1u << slot);
    return 1;
}

static int ahci_runnable(const AhciPort *p)
{
    return (p->cmd & PCMD_ST) && !p->halted && !p->held && ahci.pci && (ahci.pci->cfg[0x04] & 4);
}
static void ahci_wake(int pi)
{
    ahci.wk_port[pi] = 1;
    host_event_set(ahci.wk_evt);
}
static void ahci_run(AhciPort *p)
{
    int pi = (int)(p - ahci.p);
    if (!ahci_runnable(p)) return;
    if (!ahci.on_worker) {
        if (ahci.wk_port[pi]) { ahci_wake(pi); return; }   /* the worker has this port: it sees the new commands */
        ahci.inline_left = AHCI_INLINE;
    }
    for (int slot = 0; slot < 32 && p->ci; slot++) {
        if (!(p->ci & (1u << slot))) continue;
        p->cmd = (p->cmd & ~0x1F00u) | (uint32_t)slot << 8;   /* CCS */
        int r = ahci_exec(p, slot);
        if (r == 3) return;                       /* reset meanwhile: nothing of it is left */
        if (r == 4) {                             /* the rest on the worker */
            if (ahci_dbg()) fprintf(stderr, "ahci: port %d slot %d: to the worker\n", pi, slot);
            ahci_wake(pi);
            break;
        }
        if (r == 2) { p->held = 1; break; }
        if (!r) { p->halted = 1; break; }
        if (ahci.on_worker && p->ci) {           /* the worker: this one's interrupt now, let go between commands */
            ahci_update_irq();
            if (ahci_yield(pi)) return;
        }
    }
    ahci_update_irq();
}

/* The worker thread: the ports handed to it, until their commands are
 * done; lock held only while it works, let go between chunks, commands
 * and passes. */
static void ahci_worker(void *arg)
{
    (void)arg;
    for (;;) {
        host_event_wait(ahci.wk_evt, 1000);
        LOCK();
        ahci.on_worker = 1;
        for (int more = 1; more; ) {
            more = 0;
            for (int i = 0; i < AHCI_PORTS; i++) {
                if (!ahci.wk_port[i]) continue;
                AhciPort *p = &ahci.p[i];
                ahci_run(p);
                if (p->ci && ahci_runnable(p)) more = 1;
                else ahci.wk_port[i] = 0;        /* done (or stopped, halted, held): register writes run it again */
            }
            if (more) { ahci.on_worker = 0; UNLOCK(); LOCK(); ahci.on_worker = 1; }
        }
        ahci.on_worker = 0;
        UNLOCK();
    }
}

/* ------------------------------------------------------------ registers */
static void ahci_port_reset(AhciPort *p)
{
    ahci.gen[p - ahci.p]++;
    p->is = p->ie = p->serr = p->sact = p->ci = p->sctl = 0;
    p->cmd = PCMD_SUD | PCMD_POD | (ahci.hp[p - ahci.p] ? PCMD_HPCP : 0);
    p->halted = 0; p->held = 0; p->init_d2h = 0;
    ahci_signature(p);
}
static void ahci_hba_reset(void)
{
    ahci.ghc = 0x80000000u;                   /* AE: AHCI mode (the only one) */
    for (int i = 0; i < AHCI_PORTS; i++) ahci_port_reset(&ahci.p[i]);
    ahci_update_irq();
}

static uint32_t ahci_reg_rd(uint32_t off)
{
    if (off < 0x100) switch (off) {
        case 0x00: return (AHCI_PORTS - 1) | 31u << 8 | 3u << 20 | 1u << 18 | 1u << 24 | 1u << 30 | 1u << 31;
                   /* CAP: ports, 32 slots, Gen 3, AHCI only, CLO, NCQ, 64-bit */
        case 0x04: return ahci.ghc;
        case 0x08: return ahci_is();
        case 0x0C: return (1u << AHCI_PORTS) - 1;   /* PI */
        case 0x10: return 0x00010300;               /* VS: 1.3 */
        default:   return 0;                         /* CCC, EM, CAP2, BOHC: none */
    }
    uint32_t i = (off - 0x100) / 0x80;
    if (i >= AHCI_PORTS) return 0;
    AhciPort *p = &ahci.p[i];
    switch ((off - 0x100) % 0x80) {
    case 0x00: return p->clb;
    case 0x04: return p->clbu;
    case 0x08: return p->fb;
    case 0x0C: return p->fbu;
    case 0x10: return p->is;
    case 0x14: return p->ie;
    case 0x18: return p->cmd;
    case 0x20: return p->tfd;
    case 0x24: return p->sig;
    case 0x28: return p->ssts;
    case 0x2C: return p->sctl;
    case 0x30: return p->serr;
    case 0x34: return p->sact;
    case 0x38: return p->ci;
    default:   return 0;
    }
}
/* v: the bytes written, in place; m: which bytes */
static void ahci_reg_wr(uint32_t off, uint32_t v, uint32_t m)
{
    v &= m;
    if (off < 0x100) {
        if (off == 0x04) {
            if (v & 1) {
                ahci_hba_reset();
                if (BT_ON()) bt_ctrl_reset(BT_CTRL_AHCI);   /* VSLOP_DEBUG=boot */
                return;
            }
            if (m & 2) ahci.ghc = (ahci.ghc & ~2u) | (v & 2);
            ahci_update_irq();
        }
        return;                               /* IS follows the ports; the rest is read-only */
    }
    uint32_t i = (off - 0x100) / 0x80;
    if (i >= AHCI_PORTS) return;
    AhciPort *p = &ahci.p[i];
#define MERGE(r) ((r) = ((r) & ~m) | v)
    switch ((off - 0x100) % 0x80) {
    case 0x00: MERGE(p->clb); p->clb &= ~0x3FFu; return;
    case 0x04: MERGE(p->clbu); return;
    case 0x08: MERGE(p->fb); p->fb &= ~0xFFu; return;
    case 0x0C: MERGE(p->fbu); return;
    case 0x10: p->is &= ~(v & ~(PIS_PCS | PIS_PRCS)); ahci_update_irq(); return;   /* PCS, PRCS: cleared through PxSERR */
    case 0x14: MERGE(p->ie); p->ie &= 0xFDC000FFu; ahci_update_irq(); return;
    case 0x18: {
        uint32_t old = p->cmd, n = old;
        MERGE(n);
        p->cmd = (n & PCMD_RW) | PCMD_SUD | PCMD_POD | (old & (0x1F00u | PCMD_HPCP));
        if (n & PCMD_CLO) p->tfd &= ~(uint32_t)(ATA_BSY | ATA_DRQ);
        if (p->cmd & PCMD_ST) p->cmd |= PCMD_CR;
        else {
            if (p->ci || p->sact) ahci.gen[i]++;   /* commands dropped: one the worker holds too */
            p->ci = p->sact = 0; p->halted = 0; p->held = 0; p->cmd &= ~0x1F00u;
        }
        if (p->cmd & PCMD_FRE) {
            p->cmd |= PCMD_FR;
            if (!(old & PCMD_FRE) && !p->init_d2h && p->ch.d[0].disk) { p->init_d2h = 1; ahci_d2h(p); }
        }
        ahci_update_irq();
        ahci_run(p);
        return; }
    case 0x2C: {
        uint32_t old = p->sctl;
        MERGE(p->sctl);
        p->sctl &= 0xFFFu;
        if ((p->sctl & 0xF) == 1) { p->ssts = 0; p->tfd = 0x80; ahci.gen[i]++; }   /* COMRESET */
        else if ((old & 0xF) == 1) {                                         /* ... done: link up */
            ahci_signature(p);
            p->init_d2h = 0;
            if ((p->cmd & PCMD_FRE) && p->ch.d[0].disk) { p->init_d2h = 1; ahci_d2h(p); ahci_update_irq(); }
        }
        return; }
    case 0x30:
        p->serr &= ~v;
        if (!(p->serr & SERR_X)) p->is &= ~PIS_PCS;
        if (!(p->serr & SERR_N)) p->is &= ~PIS_PRCS;
        ahci_update_irq();
        return;
    case 0x34: if (p->cmd & PCMD_ST) p->sact |= v; return;
    case 0x38: if (p->cmd & PCMD_ST) { p->ci |= v; ahci_run(p); } return;
    default: return;
    }
#undef MERGE
}

static uint64_t ahci_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    uint32_t off = (uint32_t)(a - pci_bar_addr(ahci.pci, 5)), r = off & ~3u;
    uint64_t v = ahci_reg_rd(r) | (uint64_t)ahci_reg_rd(r + 4) << 32;
    v >>= 8 * (off & 3);
    return sz >= 8 ? v : v & ((1ull << (8 * sz)) - 1);
}
static void ahci_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    uint32_t off = (uint32_t)(a - pci_bar_addr(ahci.pci, 5));
    if (sz == 8) { ahci_reg_wr(off, (uint32_t)v, ~0u); ahci_reg_wr(off + 4, (uint32_t)(v >> 32), ~0u); return; }
    int sh = 8 * (int)(off & 3);
    uint32_t m = (sz >= 4 ? ~0u : (1u << (8 * sz)) - 1) << sh;
    ahci_reg_wr(off & ~3u, (uint32_t)(v << sh), m);
}

/* ------------------------------------------------------------------ PCI */
static void ahci_cfg_written(PciFn *f)
{
    uint64_t a = pci_bar_addr(f, 5);
    if (a) bus_move_mmio(ahci.mmio, a, a + AHCI_BAR - 1);
    else bus_move_mmio(ahci.mmio, 1, 0);
    for (int i = 0; i < AHCI_PORTS; i++) ahci_run(&ahci.p[i]);   /* bus mastering may just have come on */
}
/* Called from pci_reset(): a fresh controller, the disks attached. */
static void ahci_pci_add(void)
{
    PciFn *f = pci_fn_new(3, 0, 0x8086, 0x2922, 0x01060102u, 0x00);   /* SATA, AHCI 1.0 interface, rev 2 */
    pci_put16(f, 0x2C, 0x8086); pci_put16(f, 0x2E, 0x2922);           /* subsystem */
    pci_bar_mem(f, 5, AHCI_BAR, 0, 0);
    f->cfg[0x3D] = 1;                                                  /* interrupt pin A */
    pci_add_msi(f, 0x80);                                              /* its header read-only */
    f->cfg_written = ahci_cfg_written;
    ahci.pci = f;
    for (int i = 0; i < AHCI_PORTS; i++) {
        AhciPort *p = &ahci.p[i];
        p->clb = p->clbu = p->fb = p->fbu = 0;
        memset(p->ch.d, 0, sizeof p->ch.d);
        p->ch.irq = 0;
    }
    ahci.p[0].ch.d[0].disk = hd.present && hd_bus() == HD_BUS_AHCI ? &hd : NULL;
    if (ahci.p[0].ch.d[0].disk) hd.wt = 0;   /* the write cache on again */
    if (cd.drive && ahci_has_disks()) atapi_attach(&ahci.p[cd_unit(1)].ch.d[0], &cd);   /* port 1, or -cd-drive's port */
    if (tools_cd.drive && ahci_has_disks()) atapi_attach(&ahci.p[2].ch.d[0], &tools_cd);   /* -guest-tools */
    for (int i = 0; i < AHCI_PORTS; i++) {   /* -drive's extras (disk/drives.h) */
        int atapi = 0;
        Disk *x = drive_at(HD_BUS_AHCI, i, &atapi);
        if (x && atapi) atapi_attach(&ahci.p[i].ch.d[0], x);
        else if (x) { ahci.p[i].ch.d[0].disk = x; ahci.p[i].ch.d[0].atapi = 0; x->wt = 0; }
    }
    for (int i = 0; i < AHCI_PORTS; i++) {
        ahci.p[i].ch.d[0].mult = 16;
        /* hot-plug capable: every port but those of hd, cd and the tools CD */
        Disk *x = ahci.p[i].ch.d[0].disk;
        ahci.hp[i] = !x || (x != &hd && x != &cd && x != &tools_cd);
    }
    ahci_hba_reset();
    bus_move_mmio(ahci.mmio, 1, 0);
}

/* A disk attached to an empty port, or taken off one, while the machine
 * runs (0.6, dev_ahci.h). What a SATA hot-plug does on real hardware: the
 * link comes up (or goes down), PxSERR.DIAG.X and .N are set, and with them
 * PxIS.PCS and PxIS.PRCS; the guest's driver (Linux ahci, Windows
 * storahci) resets the link, reads the signature and IDENTIFY, or drops
 * the device. */
static void ahci_presence_changed(AhciPort *p)
{
    p->serr |= SERR_X | SERR_N;
    p->is |= PIS_PCS | PIS_PRCS;
    ahci_update_irq();
}
int ahci_hotplug(int port, Disk *d, char *why, size_t n)
{
    if (!ahci.pci) return snprintf(why, n, "this machine has no AHCI controller (start it with -ahci or -bios)"), 0;
    if (port < 0 || port >= AHCI_PORTS) return snprintf(why, n, "no AHCI port %d (0-%d)", port, AHCI_PORTS - 1), 0;
    AhciPort *p = &ahci.p[port];
    AtaDev *a = &p->ch.d[0];
    if (d) {
        if (a->disk) return snprintf(why, n, "AHCI port %d is in use", port), 0;
        memset(p->ch.d, 0, sizeof p->ch.d);
        a->disk = d; a->atapi = 0; a->mult = 16;
        ahci.hp[port] = 1;
        p->cmd |= PCMD_HPCP;
        if ((p->sctl & 0xF) != 1) {           /* not in a COMRESET: the link comes up now (else at its end) */
            ahci_signature(p);
            p->init_d2h = 0;
            if (p->cmd & PCMD_FRE) { p->init_d2h = 1; ahci_d2h(p); }
        }
        ahci_presence_changed(p);
        return 1;
    }
    if (!a->disk || a->atapi) return snprintf(why, n, "AHCI port %d has no disk", port), 0;
    if (p->ci || p->sact || ahci.wk_port[port] || p->held || ahci.flushing[port])
        return snprintf(why, n, "AHCI port %d has commands in flight; try again", port), 0;
    ahci.gen[port]++;
    memset(p->ch.d, 0, sizeof p->ch.d);
    a->mult = 16;
    p->halted = 0;
    ahci_signature(p);                        /* no device: SSTS 0, signature all ones */
    ahci_presence_changed(p);
    return 1;
}
Disk *ahci_port_disk(int port)
{
    if (!ahci.pci || port < 0 || port >= AHCI_PORTS) return NULL;
    return ahci.p[port].ch.d[0].disk;
}

/* The machine resumes after a held write (disk_guard.h): the ports run
 * their commands again from the held one. */
static void ahci_retry(void)
{
    for (int i = 0; i < AHCI_PORTS; i++) {
        AhciPort *p = &ahci.p[i];
        if (!p->held) continue;
        p->held = 0;
        ahci_run(p);
    }
}

void ahci_register(void)
{
    int extra = 0;
    for (int i = 0; i < AHCI_PORTS; i++) { int a; if (drive_at(HD_BUS_AHCI, i, &a)) extra = 1; }
    if (!ahci_has_disks() && hd_bus() != HD_BUS_AHCI && !extra) return;   /* -hd-bus ahci puts only -hda here */
    disk_hold_register(ahci_retry);
    if ((ahci.wk_evt = host_event_new()) && !host_thread(ahci_worker, NULL)) ahci.wk_evt = NULL;   /* else all inline */
    ahci.mmio = bus_add_mmio(1, 0, ahci_rd, ahci_wr, NULL);
    pci_add_device(ahci_pci_add);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ---------------------------------------------------------------- AHCI */
#ifndef AHCI_QUIESCE_WAIT_MS
#define AHCI_QUIESCE_WAIT_MS 5000   /* bounded: a command the disk cannot finish must refuse the load, not hang it */
#endif
int ahci_quiesce(void)
{
    if (!ahci.wk_evt) {   /* no worker thread: commands run inline in a vCPU, and the vCPUs are parked */
        LOCK();
        int busy = 0;
        for (int i = 0; i < AHCI_PORTS; i++) busy |= ahci.p[i].ci || ahci.p[i].sact;
        UNLOCK();
        return !busy;
    }
    for (int t = 0; t < AHCI_QUIESCE_WAIT_MS; t += 10) {
        LOCK();
        int busy = ahci.on_worker;
        for (int i = 0; i < AHCI_PORTS && !busy; i++)
            busy = ahci.wk_port[i] || ahci.p[i].ci || ahci.p[i].sact || ahci.flushing[i];
        UNLOCK();
        if (!busy) return 1;
        host_sleep_ms(10);
    }
    return 0;
}
void snap_save_ahci(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(ahci.pci != NULL));
    snap_pu32(&b, ahci.ghc);
    snap_pu32(&b, AHCI_PORTS);
    for (int i = 0; i < AHCI_PORTS; i++) {
        const AhciPort *p = &ahci.p[i];
        const uint32_t v[14] = { p->clb, p->clbu, p->fb, p->fbu, p->is, p->ie, p->cmd, p->tfd, p->sig, p->ssts,
                                 p->sctl, p->serr, p->sact, p->ci };
        for (int k = 0; k < 14; k++) snap_pu32(&b, v[k]);
        snap_pu8(&b, (uint8_t)p->init_d2h); snap_pu8(&b, (uint8_t)p->halted);
        snap_put_atachan(&b, &p->ch);
    }
    snap_section(out, SNAP_T_AHCI, &b);
}
int snap_load_ahci(SnapRd *r, int apply)
{
    uint8_t present; uint32_t ghc, np;
    if (!snap_gu8(r, &present) || !snap_gu32(r, &ghc) || !snap_gu32(r, &np) || np != AHCI_PORTS) return 0;
    if (present != (ahci.pci != NULL)) return snap_fail("the snapshot was taken %s AHCI (-ahci); this machine is the other way", present ? "with" : "without");
    AhciPort *p = (AhciPort *)malloc(AHCI_PORTS * sizeof *p);
    if (!p) return snap_fail("out of memory");
    memcpy(p, ahci.p, AHCI_PORTS * sizeof *p);   /* fields the format does not save (held, ...) keep their live values - not malloc garbage */
    int ok = 1;
    for (int i = 0; i < AHCI_PORTS && ok; i++) {
        uint32_t v[14]; uint8_t d2h, halted;
        for (int k = 0; k < 14 && ok; k++) ok = snap_gu32(r, &v[k]);
        ok = ok && snap_gu8(r, &d2h) && snap_gu8(r, &halted) && snap_get_atachan(r, &p[i].ch, &ahci.p[i].ch);
        if (!ok) break;
        p[i].clb = v[0]; p[i].clbu = v[1]; p[i].fb = v[2]; p[i].fbu = v[3]; p[i].is = v[4]; p[i].ie = v[5];
        p[i].cmd = v[6]; p[i].tfd = v[7]; p[i].sig = v[8]; p[i].ssts = v[9]; p[i].sctl = v[10]; p[i].serr = v[11];
        p[i].sact = v[12]; p[i].ci = v[13]; p[i].init_d2h = d2h; p[i].halted = halted;
        if (p[i].ci || p[i].sact) ok = snap_fail("the snapshot has AHCI commands in flight");
    }
    if (ok && apply) {
        ahci.ghc = ghc;
        memcpy(ahci.p, p, AHCI_PORTS * sizeof *p);
        for (int i = 0; i < AHCI_PORTS; i++) ahci.gen[i]++;   /* a command the worker held is gone */
        if (cd_auto_unit >= 0 && ahci_has_disks() && cd_auto_unit < AHCI_PORTS && ahci.p[cd_auto_unit].ch.d[0].disk != &cd)
            cd_auto_remove();   /* the snapshot had no CD drive there */
    }
    free(p);
    return ok;
}
