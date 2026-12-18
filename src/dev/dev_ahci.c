/* SPDX-License-Identifier: GPL-2.0-or-later */
/* dev_ahci.c - see dev_ahci.h. */
#include "dev/dev_ahci.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "disk/disk_guard.h"

#define AHCI_MAXXFER (64u << 20)

/* PxCMD */
#define PCMD_ST    0x00000001u
#define PCMD_SUD   0x00000002u
#define PCMD_POD   0x00000004u
#define PCMD_CLO   0x00000008u
#define PCMD_FRE   0x00000010u
#define PCMD_FR    0x00004000u
#define PCMD_CR    0x00008000u
#define PCMD_RW    (PCMD_ST | PCMD_FRE | 0x07000000u)   /* + ATAPI, DLAE, ALPE */
/* PxIS */
#define PIS_DHRS   0x00000001u
#define PIS_PSS    0x00000002u
#define PIS_SDBS   0x00000008u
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

static uint8_t *ahci_buffer(uint64_t n)
{
    if (n > ahci.bufsz) {
        free(ahci.buf);
        ahci.buf = malloc((size_t)n);
        ahci.bufsz = ahci.buf ? (size_t)n : 0;
    }
    return ahci.buf;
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

/* ---------------------------------------------------------------- PRDT
 * Each entry: data base address (64-bit), and in dword 3 the byte count
 * minus one (bits 21:0) and an interrupt-on-completion flag (ignored). */
static uint64_t ahci_prdt_size(const uint8_t *t, int n)
{
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += (rd32_p(t + 0x80 + 16 * i + 12) & 0x3FFFFF) + 1;
    return s;
}
/* Copy `n` bytes between buf and the guest's buffers; bytes moved, or -1 if
 * a buffer is not in RAM. */
static int64_t ahci_prdt_copy(const uint8_t *t, int prdtl, uint8_t *buf, uint64_t n, int to_guest)
{
    uint64_t done = 0;
    for (int i = 0; i < prdtl && done < n; i++) {
        const uint8_t *e = t + 0x80 + 16 * i;
        uint64_t a = (rd32_p(e) & ~1u) | (uint64_t)rd32_p(e + 4) << 32;
        uint64_t k = (rd32_p(e + 12) & 0x3FFFFF) + 1;
        if (k > n - done) k = n - done;
        uint8_t *g = gpa_ptr(a, k);
        if (!g) return -1;
        if (to_guest) memcpy(g, buf + done, (size_t)k); else memcpy(buf + done, g, (size_t)k);
        done += k;
    }
    return (int64_t)done;
}
/* Sectors [lba, lba+cnt) of dk to (wr = 0) or from the guest's buffers.
 * Bytes moved, or -1. Reads go straight into guest memory when every buffer
 * holds whole sectors. */
int64_t ahci_disk_xfer(const uint8_t *t, int prdtl, Disk *dk, uint64_t lba, uint32_t cnt, int wr)
{
    uint64_t n = (uint64_t)cnt * dk->ssz;
    if (n > AHCI_MAXXFER || ahci_prdt_size(t, prdtl) < n) return -1;
    if (!wr) {
        int direct = 1;
        uint64_t s = 0;
        for (int i = 0; i < prdtl && s < n && direct; i++) {
            const uint8_t *e = t + 0x80 + 16 * i;
            uint64_t a = (rd32_p(e) & ~1u) | (uint64_t)rd32_p(e + 4) << 32, k = (rd32_p(e + 12) & 0x3FFFFF) + 1;
            if (k > n - s) k = n - s;
            if (k % dk->ssz || !gpa_ptr(a, k)) direct = 0;
            s += k;
        }
        if (direct) {
            /* Bounded by prdtl and re-checked entry by entry on its own, not
             * by the pass above: the table may have changed in between if a
             * caller passes guest memory rather than ahci_exec()'s copy
             * (SECURITY.md SEC-005). */
            uint64_t done = 0;
            for (int i = 0; i < prdtl && done < n; i++) {
                const uint8_t *e = t + 0x80 + 16 * i;
                uint64_t a = (rd32_p(e) & ~1u) | (uint64_t)rd32_p(e + 4) << 32, k = (rd32_p(e + 12) & 0x3FFFFF) + 1;
                if (k > n - done) k = n - done;
                uint8_t *g = gpa_ptr(a, k);
                if (!g || k % dk->ssz) return -1;
                if (!disk_rw(dk, lba + done / dk->ssz, (uint32_t)(k / dk->ssz), g, 0)) return -1;
                done += k;
            }
            return done == n ? (int64_t)n : -1;
        }
    }
    uint8_t *b = ahci_buffer(n);
    if (!b) return -1;
    if (wr) {
        int64_t m = ahci_prdt_copy(t, prdtl, b, n, 0);
        if (m != (int64_t)n) return -1;
        int r = disk_write_hold(dk, lba, cnt, b);
        return r == DISK_HOLD ? AHCI_XFER_HELD : r ? m : -1;
    }
    if (!disk_rw(dk, lba, cnt, b, 0)) return -1;
    return ahci_prdt_copy(t, prdtl, b, n, 1);
}
/* The data of an ATAPI command (dev_ata.h left it as DMA_PKT_IN). As much
 * as the guest's buffers hold. */
static int64_t ahci_atapi_xfer(AtaChan *c, const uint8_t *t, int prdtl)
{
    uint64_t total = c->pk_total - c->pk_pos, room = ahci_prdt_size(t, prdtl);
    if (total > room) total = room;
    if (!total) return 0;
    if (total > AHCI_MAXXFER) return -1;
    Disk *dk = c->d[0].disk;
    if (!c->pk_disk) return ahci_prdt_copy(t, prdtl, c->pk_data + c->pk_pos, total, 1);
    uint64_t off = c->pk_lba * 2048 + c->pk_pos, s0 = off / 2048, s1 = (off + total + 2047) / 2048;
    uint8_t *b = ahci_buffer((s1 - s0) * 2048);
    if (!b || !disk_rw(dk, s0, (uint32_t)(s1 - s0), b, 0)) return -1;
    return ahci_prdt_copy(t, prdtl, b + off % 2048, total, 1);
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
    AtaDev *d = &p->ch.d[0];
    int wr = fis[2] == 0x61;
    uint32_t tag = fis[12] >> 3, cnt = fis[3] | (uint32_t)fis[11] << 8;
    uint64_t lba = fis[4] | (uint32_t)fis[5] << 8 | (uint32_t)fis[6] << 16 | (uint64_t)fis[8] << 24 |
                   (uint64_t)fis[9] << 32 | (uint64_t)fis[10] << 40;
    if (!cnt) cnt = 65536;
    p->ci &= ~(1u << slot);                   /* the command FIS was taken */
    int64_t m = -1;
    if (lba + cnt <= d->disk->nsec && !(wr && d->disk->ro)) m = ahci_disk_xfer(t, prdtl, d->disk, lba, cnt, wr);
    if (m == AHCI_XFER_HELD) { p->ci |= 1u << slot; return 2; }   /* run again by ahci_retry() */
    if (m < 0) {
        if (ahci_dbg()) fprintf(stderr, "ahci: port %d NCQ %s lba %llX count %u FAILED (prdtl %d)\n", (int)(p - ahci.p),
                                wr ? "write" : "read", (unsigned long long)lba, (unsigned)cnt, prdtl);
        d->status = ATA_IDLE | ATA_ERR; d->err = (wr && d->disk->ro) ? 0x04 : 0x10;
        ahci_d2h(p);
        p->is |= PIS_TFES;
        return 0;
    }
    uint32_t bc = (uint32_t)m;
    memcpy(hdr + 4, &bc, 4);
    if (ahci_dbg()) fprintf(stderr, "ahci: port %d NCQ %s tag %u lba %llX count %u -> %u bytes\n", (int)(p - ahci.p),
                            wr ? "write" : "read", (unsigned)tag, (unsigned long long)lba, (unsigned)cnt, (unsigned)bc);
    d->status = ATA_IDLE; d->err = 0;
    ahci_sdb(p, 1u << tag);
    return 1;
}

/* Run command slot `slot`. 0: it failed, and the port stops (PxIS.TFES);
 * 2: a write is held (disk_guard.h), the slot stays in PxCI. */
static int ahci_exec(AhciPort *p, int slot)
{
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
     * At most 128 + 16 * 65535 bytes; the device lock serialises users. */
    static uint8_t tcopy[0x80 + 16u * 65536];
    memcpy(tcopy, tg, tlen);
    const uint8_t *t = tcopy;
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
    ata_command(c, cmd);
    if (c->xfer == X_PACKET) {                /* PACKET: the command is in the table */
        memcpy(c->buf, t + 0x40, 12);
        c->xfer = X_NONE;
        c->pk_dma = 1;                        /* the data, if any, comes back as DMA_PKT_IN */
        atapi_packet(c);
    }
    int64_t m = 0;
    int pio = 0, to_host = 1;
    if (c->dma == DMA_PKT_IN) {
        m = ahci_atapi_xfer(c, t, prdtl);
        c->dma = DMA_NONE;
        pio = !(d->feat & 1);
        if (m < 0) atapi_error(c, 3, 0x11, 0);
        else { d->nsect = 0x03; ata_done(c, 0); }
    } else if (c->dma == DMA_READ || c->dma == DMA_WRITE || (c->rw && (c->xfer == X_IN || c->xfer == X_OUT))) {
        int wr = c->dma == DMA_WRITE || c->xfer == X_OUT;
        pio = c->dma == DMA_NONE; to_host = !wr;
        c->dma = DMA_NONE;
        m = ahci_disk_xfer(t, prdtl, d->disk, c->lba, c->left, wr);
        if (m == AHCI_XFER_HELD) { c->xfer = X_NONE; return 2; }
        if (m < 0) ata_abort(c, 0x10); else ata_done(c, 0);
    } else if (c->dma == DMA_TRIM) {          /* DATA SET MANAGEMENT: the range list from the guest */
        uint64_t n = (uint64_t)c->left * 512;
        uint8_t *b = ahci_buffer(n);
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
    if (m > 0) { uint32_t bc = (uint32_t)m; memcpy(h + 4, &bc, 4); }
    if (pio && m > 0) ahci_pio_setup(p, (uint32_t)m, to_host);
    ahci_d2h(p);
    if (d->status & ATA_ERR) { p->is |= PIS_TFES; return 0; }
    p->ci &= ~(1u << slot);
    return 1;
}

static void ahci_run(AhciPort *p)
{
    if (!(p->cmd & PCMD_ST) || p->halted || p->held || !ahci.pci || !(ahci.pci->cfg[0x04] & 4)) return;
    for (int slot = 0; slot < 32 && p->ci; slot++) {
        if (!(p->ci & (1u << slot))) continue;
        p->cmd = (p->cmd & ~0x1F00u) | (uint32_t)slot << 8;   /* CCS */
        int r = ahci_exec(p, slot);
        if (r == 2) { p->held = 1; break; }
        if (!r) { p->halted = 1; break; }
    }
    ahci_update_irq();
}

/* ------------------------------------------------------------ registers */
static void ahci_port_reset(AhciPort *p)
{
    p->is = p->ie = p->serr = p->sact = p->ci = p->sctl = 0;
    p->cmd = PCMD_SUD | PCMD_POD;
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
            if (v & 1) { ahci_hba_reset(); return; }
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
    case 0x10: p->is &= ~v; ahci_update_irq(); return;
    case 0x14: MERGE(p->ie); p->ie &= 0xFDC000FFu; ahci_update_irq(); return;
    case 0x18: {
        uint32_t old = p->cmd, n = old;
        MERGE(n);
        p->cmd = (n & PCMD_RW) | PCMD_SUD | PCMD_POD | (old & 0x1F00u);
        if (n & PCMD_CLO) p->tfd &= ~(uint32_t)(ATA_BSY | ATA_DRQ);
        if (p->cmd & PCMD_ST) p->cmd |= PCMD_CR;
        else { p->ci = p->sact = 0; p->halted = 0; p->held = 0; p->cmd &= ~0x1F00u; }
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
        if ((p->sctl & 0xF) == 1) { p->ssts = 0; p->tfd = 0x80; }          /* COMRESET */
        else if ((old & 0xF) == 1) {                                         /* ... done: link up */
            ahci_signature(p);
            p->init_d2h = 0;
            if ((p->cmd & PCMD_FRE) && p->ch.d[0].disk) { p->init_d2h = 1; ahci_d2h(p); ahci_update_irq(); }
        }
        return; }
    case 0x30: p->serr &= ~v; return;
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
    if (cd.present && ahci_has_disks()) { ahci.p[1].ch.d[0].disk = &cd; ahci.p[1].ch.d[0].atapi = 1; }
    if (tools_cd.present && ahci_has_disks()) { ahci.p[2].ch.d[0].disk = &tools_cd; ahci.p[2].ch.d[0].atapi = 1; }   /* -guest-tools */
    for (int i = 0; i < AHCI_PORTS; i++) ahci.p[i].ch.d[0].mult = 16;
    ahci_hba_reset();
    bus_move_mmio(ahci.mmio, 1, 0);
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
    if (!ahci_has_disks() && hd_bus() != HD_BUS_AHCI) return;   /* -hd-bus ahci puts only -hda here */
    disk_hold_register(ahci_retry);
    ahci.mmio = bus_add_mmio(1, 0, ahci_rd, ahci_wr, NULL);
    pci_add_device(ahci_pci_add);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ---------------------------------------------------------------- AHCI */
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
    if (ok && apply) { ahci.ghc = ghc; memcpy(ahci.p, p, AHCI_PORTS * sizeof *p); }
    free(p);
    return ok;
}
