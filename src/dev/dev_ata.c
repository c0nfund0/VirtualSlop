/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_ata.c - see dev_ata.h. */
#include "dev/dev_ata.h"
#include "disk/drives.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "dev/pic_pit.h"
#include "dev/dev_pci.h"
#include "disk/disk_guard.h"

AtaChan ata_ch[2];
static int bm_handle;                          /* bus_move_port() handle of the bus-master ports */
static void bm_run(AtaChan *c);

static AtaDev *ata_cur(AtaChan *c) { return &c->d[c->sel]; }
/* Select device `sel` and drop whatever command was under way: a command
 * belongs to the device that took it, so it cannot finish on another (maybe
 * empty) position (SEC-003), nor run when a reset or a new command has
 * replaced it (review D16: SRST, EXECUTE DEVICE DIAGNOSTIC). Every change
 * of `sel` goes through here. */
static void ata_select(AtaChan *c, int sel)
{
    c->sel = sel & 1;
    c->xfer = X_NONE; c->dma = DMA_NONE;
}

static void ata_irq(AtaChan *c)
{
    if (c->ctl & 0x02) return;   /* nIEN: interrupts off */
    pic_set_irq(c->irq, 0);
    pic_set_irq(c->irq, 1);
}

void ata_signature(AtaDev *d)
{
    d->nsect = 1; d->lbal = 1; d->err = 1;   /* "diagnostics passed" */
    d->lbam = d->atapi ? 0x14 : 0;
    d->lbah = d->atapi ? 0xEB : 0;
    d->dev = 0;
    d->status = !d->disk ? 0 : d->atapi ? 0 : ATA_IDLE;
}

void ata_done(AtaChan *c, int irq)
{
    AtaDev *d = ata_cur(c);
    c->xfer = X_NONE;
    d->status = ATA_IDLE;
    d->err = 0;
    if (irq) ata_irq(c);
}
void ata_abort(AtaChan *c, uint8_t err)
{
    AtaDev *d = ata_cur(c);
    c->xfer = X_NONE;
    d->status = ATA_IDLE | ATA_ERR;
    d->err = err;
    ata_irq(c);
}

/* -------------------------------------------------------- IDENTIFY data */
static void id_str(uint16_t *w, int first, int nwords, const char *s)
{
    size_t n = strlen(s);
    for (int i = 0; i < nwords; i++) {
        char a = (size_t)(2 * i) < n ? s[2 * i] : ' ', b = (size_t)(2 * i + 1) < n ? s[2 * i + 1] : ' ';
        w[first + i] = (uint16_t)(((uint8_t)a << 8) | (uint8_t)b);
    }
}
static void ata_identify(AtaChan *c, AtaDev *d)
{
    uint16_t w[256];
    memset(w, 0, sizeof w);
    if (d->atapi) {
        w[0] = 0x85C0;      /* ATAPI, CD-ROM, removable, DRQ within 50 us, 12-byte packets */
        id_str(w, 10, 10, d->disk == &tools_cd ? "VSLOP-CD-0002" : "VSLOP-CD-0001");   /* distinct serials for two drives */
        id_str(w, 23, 4, "1.0");
        id_str(w, 27, 20, "vslop CD-ROM");
        w[49] = 0x0300;     /* LBA, DMA */
        w[53] = 0x0006;
        w[63] = 0x0407;     /* multiword DMA 0-2, mode 2 selected */
        w[64] = 0x0003;     /* PIO modes 3 and 4 */
        w[65] = w[66] = w[67] = w[68] = 120;
        w[80] = 0x0070;
        w[88] = 0x003F;     /* Ultra DMA 0-5 (the PIIX3 itself has none) */
    } else {
        uint64_t n = d->disk->nsec;
        uint32_t cyl = (uint32_t)(n / (16 * 63));
        if (cyl > 16383) cyl = 16383;
        if (!cyl) cyl = 1;
        uint32_t chs = cyl * 16 * 63, l28 = n > 0x0FFFFFFF ? 0x0FFFFFFF : (uint32_t)n;
        w[0] = 0x0040;      /* fixed disk */
        w[1] = (uint16_t)cyl; w[3] = 16; w[6] = 63;
        char sn[24];
        snprintf(sn, sizeof sn, "VSLOP-HD-%04d", d->disk->serial ? d->disk->serial % 10000 : 1);   /* distinct per -drive */
        id_str(w, 10, 10, sn);
        id_str(w, 23, 4, "1.0");
        id_str(w, 27, 20, "vslop hard disk");
        w[47] = 0x8010;     /* READ/WRITE MULTIPLE: up to 16 sectors */
        w[49] = 0x0300;     /* LBA, DMA */
        w[50] = 0x4000;
        w[53] = 0x0007;
        w[63] = 0x0407;     /* multiword DMA 0-2, mode 2 selected */
        w[88] = 0x003F;
        w[54] = (uint16_t)cyl; w[55] = 16; w[56] = 63;
        w[57] = (uint16_t)chs; w[58] = (uint16_t)(chs >> 16);
        w[59] = (uint16_t)(0x0100 | d->mult);
        w[60] = (uint16_t)l28; w[61] = (uint16_t)(l28 >> 16);
        w[64] = 0x0003;
        w[65] = w[66] = w[67] = w[68] = 120;
        w[80] = 0x00F0;     /* ATA-4 to ATA-7 */
        w[82] = 0x0020;     /* a write cache: guests send FLUSH CACHE (EXT) */
        w[83] = 0x7400;     /* LBA48, FLUSH CACHE (EXT) */
        w[84] = 0x4000;
        w[85] = d->disk->wt ? 0 : 0x0020;   /* ... on, unless SET FEATURES 82h turned it off */
        w[86] = 0x3400;
        w[87] = 0x4000;
        for (int i = 0; i < 4; i++) w[100 + i] = (uint16_t)(n >> (16 * i));
        if (!d->disk->ro) {   /* TRIM (DATA SET MANAGEMENT) */
            w[69] = 0x4000;     /* deterministic read after TRIM */
            w[105] = ATA_DSM_MAX;
            w[169] = 0x0001;
        }
    }
    for (int i = 0; i < 256; i++) { c->buf[2 * i] = L8(w[i]); c->buf[2 * i + 1] = H8(w[i]); }
    c->len = 512; c->pos = 0; c->rw = 0;
    c->xfer = X_IN;
    d->status = ATA_IDLE | ATA_DRQ;
    ata_irq(c);
}

/* ------------------------------------------------------ ATA read / write */
static void ata_in_block(AtaChan *c)
{
    AtaDev *d = ata_cur(c);
    uint32_t n = c->left < c->block ? c->left : c->block;
    int r = disk_read_hold(d->disk, c->lba, n, c->buf);
    if (r == DISK_HOLD) { c->held = 1; c->held_in = 1; d->status = ATA_BSY; return; }   /* its drive went away: ata_retry() */
    if (!r) { ata_abort(c, 0x10); return; }  /* IDNF */
    c->len = n * 512; c->pos = 0;
    c->xfer = X_IN;
    d->status = ATA_IDLE | ATA_DRQ;
    ata_irq(c);
}
static void ata_out_block(AtaChan *c, int irq)
{
    AtaDev *d = ata_cur(c);
    uint32_t n = c->left < c->block ? c->left : c->block;
    c->len = n * 512; c->pos = 0;
    c->xfer = X_OUT;
    d->status = ATA_IDLE | ATA_DRQ;
    if (irq) ata_irq(c);
}
/* The sectors a READ/WRITE command names; 0 (and the command aborted) if invalid. */
static int ata_range(AtaChan *c, AtaDev *d, int ext, int write, uint64_t *plba, uint32_t *pcnt)
{
    uint64_t lba;
    uint32_t cnt;
    if (ext) {
        lba = (uint64_t)d->hlbah << 40 | (uint64_t)d->hlbam << 32 | (uint64_t)d->hlbal << 24 |
              (uint32_t)d->lbah << 16 | (uint32_t)d->lbam << 8 | d->lbal;
        cnt = ((uint32_t)d->hnsect << 8) | d->nsect;
        if (!cnt) cnt = 65536;
    } else {
        if (d->dev & 0x40) lba = ((uint32_t)(d->dev & 0x0F) << 24) | ((uint32_t)d->lbah << 16) | ((uint32_t)d->lbam << 8) | d->lbal;
        else {   /* CHS, with the geometry IDENTIFY reports */
            uint32_t cyl = ((uint32_t)d->lbah << 8) | d->lbam, head = d->dev & 0x0F, sec = d->lbal;
            if (!sec || sec > 63) { ata_abort(c, 0x10); return 0; }
            lba = ((uint64_t)cyl * 16 + head) * 63 + sec - 1;
        }
        cnt = d->nsect ? d->nsect : 256;
    }
    if (lba + cnt > d->disk->nsec || (write && d->disk->ro)) { ata_abort(c, write && d->disk->ro ? 0x04 : 0x10); return 0; }
    *plba = lba; *pcnt = cnt;
    return 1;
}
static void ata_rw_start(AtaChan *c, AtaDev *d, int ext, int multi, int write)
{
    uint64_t lba;
    uint32_t cnt;
    if (multi && !d->mult) { ata_abort(c, 0x04); return; }
    if (!ata_range(c, d, ext, write, &lba, &cnt)) return;
    c->lba = lba; c->left = cnt; c->block = multi ? (uint32_t)d->mult : 1; c->rw = 1;
    if (write) ata_out_block(c, 0);   /* the first block is asked for without an interrupt */
    else ata_in_block(c);
}
/* READ/WRITE DMA: the device is ready; data moves when the guest starts the
 * bus master (it may already have). */
static void ata_dma_start(AtaChan *c, AtaDev *d, int ext, int write)
{
    if (!ata_range(c, d, ext, write, &c->lba, &c->left)) return;
    c->dma = write ? DMA_WRITE : DMA_READ;
    d->status = ATA_IDLE | ATA_DRQ;
    bm_run(c);
}

/* -------------------------------------------------------------- ATAPI */
void atapi_error(AtaChan *c, uint8_t key, uint8_t asc, uint8_t ascq)
{
    AtaDev *d = ata_cur(c);
    d->sense = key; d->asc = asc; d->ascq = ascq;
    d->nsect = 0x03;                      /* I/O + C/D: status phase */
    ata_abort(c, (uint8_t)(key << 4 | 0x04));
}
void atapi_attach(AtaDev *d, Disk *k)
{
    d->disk = k; d->atapi = 1;
    d->media_seen = d->ev_seen = k->media_gen;
}
/* Next piece of an ATAPI data-in transfer, or the status phase at the end. */
static void atapi_chunk(AtaChan *c)
{
    AtaDev *d = ata_cur(c);
    uint64_t rest = c->pk_total - c->pk_pos;
    if (!rest) { d->nsect = 0x03; ata_done(c, 1); return; }
    if (c->pk_dma) {                      /* all of it, by DMA */
        c->dma = DMA_PKT_IN;
        d->nsect = 0x02;
        d->status = ATA_IDLE | ATA_DRQ;
        bm_run(c);
        return;
    }
    uint32_t n = c->pk_limit;
    if (c->pk_disk && n >= 2048) n -= n % 2048;   /* whole sectors where the limit allows */
    if (n > ATA_BUFSZ) n = ATA_BUFSZ;
    if (n > rest) n = (uint32_t)rest;
    if (c->pk_disk && c->pk_gen != d->disk->media_gen) { atapi_error(c, 6, 0x28, 0); return; }   /* the disc changed under it */
    if (c->pk_disk) {
        uint8_t sec[2048];
        for (uint32_t done = 0; done < n;) {
            uint64_t p = c->pk_pos + done, s = c->pk_lba + p / 2048;
            uint32_t o = (uint32_t)(p % 2048), k = n - done;
            if (!o && k >= 2048) {
                k -= k % 2048;
                if (!disk_rw(d->disk, s, k / 2048, c->buf + done, 0)) { atapi_error(c, 3, 0x11, 0); return; }
            } else {
                if (k > 2048 - o) k = 2048 - o;
                if (!disk_rw(d->disk, s, 1, sec, 0)) { atapi_error(c, 3, 0x11, 0); return; }
                memcpy(c->buf + done, sec + o, k);
            }
            done += k;
        }
    } else {
        memcpy(c->buf, c->pk_data + c->pk_pos, n);
    }
    c->len = n; c->pos = 0;
    d->lbam = L8(n); d->lbah = H8(n);
    d->nsect = 0x02;                      /* I/O: data to the host */
    c->xfer = X_PKT_IN;
    d->status = ATA_IDLE | ATA_DRQ;
    ata_irq(c);
}
static void atapi_reply(AtaChan *c, const uint8_t *data, uint32_t n, uint32_t alloc)
{
    if (n > alloc) n = alloc;
    if (n > sizeof c->pk_data) n = sizeof c->pk_data;
    memcpy(c->pk_data, data, n);
    c->pk_disk = 0; c->pk_pos = 0; c->pk_total = n;
    atapi_chunk(c);
}
static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t get_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void cd_addr(uint8_t *p, uint32_t lba, int msf)
{
    if (!msf) { put_be32(p, lba); return; }
    lba += 150;
    p[0] = 0; p[1] = (uint8_t)(lba / 75 / 60); p[2] = (uint8_t)(lba / 75 % 60); p[3] = (uint8_t)(lba % 75);
}
void atapi_packet(AtaChan *c)
{
    AtaDev *d = ata_cur(c);
    uint8_t p[12], r[64];
    memcpy(p, c->buf, 12);
    c->pk_limit = ((uint32_t)d->lbah << 8 | d->lbam) & ~1u;
    if (!c->pk_limit) c->pk_limit = 0xFFFE;
    uint32_t nsec = (uint32_t)d->disk->nsec, alloc10 = (uint32_t)p[7] << 8 | p[8];
    int disc = d->disk->present;
    memset(r, 0, sizeof r);
    if (d->media_seen != d->disk->media_gen && p[0] != 0x12 && p[0] != 0x03 && p[0] != 0x46 && p[0] != 0x4A) {
        d->media_seen = d->disk->media_gen;
        atapi_error(c, 6, 0x28, 0); return;                   /* UNIT ATTENTION: medium may have changed */
    }
    if (!disc && (p[0] == 0x00 || p[0] == 0x25 || p[0] == 0x28 || p[0] == 0xA8 || p[0] == 0x43 || p[0] == 0x2B)) {
        atapi_error(c, 2, 0x3A, 0); return;                   /* NOT READY: medium not present */
    }
    switch (p[0]) {
    case 0x00: case 0x1B: case 0x1E: case 0x2B: case 0x35: case 0xBB:  /* ready? start/stop, lock, seek, sync, speed */
        d->nsect = 0x03; ata_done(c, 1); return;
    case 0x03: {                                              /* REQUEST SENSE */
        r[0] = 0x70; r[2] = d->sense; r[7] = 10; r[12] = d->asc; r[13] = d->ascq;
        d->sense = d->asc = d->ascq = 0;
        atapi_reply(c, r, 18, p[4]); return; }
    case 0x12: {                                              /* INQUIRY */
        r[0] = 0x05; r[1] = 0x80; r[3] = 0x21; r[4] = 31;
        memcpy(r + 8, "VSLOP   vslop CD-ROM    1.0 ", 28);
        atapi_reply(c, r, 36, p[4]); return; }
    case 0x1A: case 0x5A: {                                   /* MODE SENSE (6) / (10) */
        int page = p[2] & 0x3F, ten = p[0] == 0x5A, h = ten ? 8 : 4;
        if (page != 0x2A && page != 0x3F) { atapi_error(c, 5, 0x24, 0); return; }
        static const uint8_t cap[22] = { 0x2A, 0x14, 0, 0, 0x71, 0, 0x29, 0, 0x02, 0xC2, 0, 2, 0, 0x80, 0x02, 0xC2 };
        memcpy(r + h, cap, sizeof cap);
        uint32_t n = h + (uint32_t)sizeof cap;
        if (ten) { r[0] = H8(n - 2); r[1] = L8(n - 2); } else r[0] = (uint8_t)(n - 1);
        atapi_reply(c, r, n, ten ? alloc10 : p[4]); return; }
    case 0x25:                                                /* READ CAPACITY */
        put_be32(r, nsec ? nsec - 1 : 0); put_be32(r + 4, 2048);
        atapi_reply(c, r, 8, 8); return;
    case 0x28: case 0xA8: {                                   /* READ (10) / (12) */
        uint32_t lba = get_be32(p + 2), cnt = p[0] == 0x28 ? alloc10 : get_be32(p + 6);
        if ((uint64_t)lba + cnt > nsec) { atapi_error(c, 5, 0x21, 0); return; }
        c->pk_disk = 1; c->pk_gen = d->disk->media_gen; c->pk_lba = lba; c->pk_pos = 0; c->pk_total = (uint64_t)cnt * 2048;
        atapi_chunk(c); return; }
    case 0x43: {                                              /* READ TOC */
        int msf = p[1] & 2, fmt = p[2] & 0x0F;
        if (!fmt && (p[9] >> 6)) fmt = p[9] >> 6;
        uint32_t n;
        if (fmt == 0) {
            uint8_t *q = r + 4;
            if (p[6] > 1 && p[6] != 0xAA) { atapi_error(c, 5, 0x24, 0); return; }
            if (p[6] <= 1) { q[1] = 0x14; q[2] = 1; cd_addr(q + 4, 0, msf); q += 8; }
            q[1] = 0x14; q[2] = 0xAA; cd_addr(q + 4, nsec, msf); q += 8;
            n = (uint32_t)(q - r);
            r[2] = 1; r[3] = 1;
        } else if (fmt == 1) {                                /* session information */
            r[2] = 1; r[3] = 1; r[5] = 0x14; r[6] = 1; cd_addr(r + 8, 0, msf);
            n = 12;
        } else { atapi_error(c, 5, 0x24, 0); return; }
        r[0] = H8(n - 2); r[1] = L8(n - 2);
        atapi_reply(c, r, n, alloc10); return; }
    case 0x46:                                                /* GET CONFIGURATION: profile CD-ROM */
        r[3] = 4; r[7] = disc ? 0x08 : 0;                     /* current profile: none without a disc */
        atapi_reply(c, r, 8, alloc10); return;
    case 0x4A:                                                /* GET EVENT STATUS NOTIFICATION */
        if (!(p[1] & 1)) { atapi_error(c, 5, 0x24, 0); return; }   /* only polled mode exists */
        r[1] = 6; r[2] = 0x04; r[3] = 0x10; r[5] = disc ? 0x02 : 0;   /* media class; medium present? */
        if (d->ev_seen != d->disk->media_gen) {               /* once per change: NewMedia / MediaRemoval */
            d->ev_seen = d->disk->media_gen;
            r[4] = disc ? 2 : 3;
        }
        atapi_reply(c, r, 8, alloc10); return;
    case 0xBD:                                                /* MECHANISM STATUS */
        r[5] = 0; atapi_reply(c, r, 8, (uint32_t)p[8] << 8 | p[9]); return;
    default:
        atapi_error(c, 5, 0x20, 0); return;                   /* invalid command operation code */
    }
}

/* ------------------------------------------------------------- commands */
void ata_command(AtaChan *c, uint8_t cmd)
{
    AtaDev *d = ata_cur(c);
    if (!d->disk) return;
    d->err = 0;
    c->xfer = X_NONE;
    if (d->atapi) {
        switch (cmd) {
        case 0xA1: ata_identify(c, d); return;                /* IDENTIFY PACKET DEVICE */
        case 0xA0:                                            /* PACKET */
            c->len = 12; c->pos = 0; c->xfer = X_PACKET;
            c->pk_dma = d->feat & 1;                          /* features bit 0: data by DMA */
            d->nsect = 0x01;                                  /* C/D: send the command packet */
            d->status = ATA_IDLE | ATA_DRQ;
            return;
        case 0x08: ata_signature(d); return;                  /* DEVICE RESET */
        case 0xEF: case 0xE0: case 0xE1: case 0xE3: case 0xE7: ata_done(c, 1); return;
        default:
            ata_abort(c, 0x04);
            if (cmd == 0xEC) { d->lbam = 0x14; d->lbah = 0xEB; }  /* "I am ATAPI" */
            return;
        }
    }
    switch (cmd) {
    case 0xEC: ata_identify(c, d); return;
    case 0x20: case 0x21: ata_rw_start(c, d, 0, 0, 0); return;
    case 0x24: ata_rw_start(c, d, 1, 0, 0); return;
    case 0xC4: ata_rw_start(c, d, 0, 1, 0); return;
    case 0x29: ata_rw_start(c, d, 1, 1, 0); return;
    case 0x30: case 0x31: ata_rw_start(c, d, 0, 0, 1); return;
    case 0x34: ata_rw_start(c, d, 1, 0, 1); return;
    case 0xC5: ata_rw_start(c, d, 0, 1, 1); return;
    case 0x39: ata_rw_start(c, d, 1, 1, 1); return;
    case 0xC8: case 0xC9: ata_dma_start(c, d, 0, 0); return;  /* READ DMA */
    case 0x25: ata_dma_start(c, d, 1, 0); return;
    case 0xCA: case 0xCB: ata_dma_start(c, d, 0, 1); return;  /* WRITE DMA */
    case 0x35: ata_dma_start(c, d, 1, 1); return;
    case 0x06: {                                              /* DATA SET MANAGEMENT (48-bit, DMA) */
        uint32_t n = ((uint32_t)d->hnsect << 8) | d->nsect;
        if (!(d->feat & 1) || !n || n > ATA_DSM_MAX || d->disk->ro) { ata_abort(c, 0x04); return; }
        c->lba = 0; c->left = n;
        c->dma = DMA_TRIM;
        d->status = ATA_IDLE | ATA_DRQ;
        bm_run(c);
        return; }
    case 0xC6:                                                /* SET MULTIPLE MODE */
        if (d->nsect && d->nsect <= 16 && !(d->nsect & (d->nsect - 1))) { d->mult = d->nsect; ata_done(c, 1); }
        else ata_abort(c, 0x04);
        return;
    case 0x90:                                                /* EXECUTE DEVICE DIAGNOSTIC */
        ata_signature(&c->d[0]); ata_signature(&c->d[1]);
        ata_select(c, 0);
        ata_irq(c);
        return;
    case 0xE5: d->nsect = 0xFF; ata_done(c, 1); return;       /* CHECK POWER MODE: active */
    case 0xE7: case 0xEA:                                     /* FLUSH CACHE (EXT): to the host's disk */
        if (ata_flush(d->disk)) ata_done(c, 1); else ata_abort(c, 0x04);
        return;
    case 0xEF:                                                /* SET FEATURES */
        if (d->feat == 0x02) d->disk->wt = 0;                 /* write cache on */
        else if (d->feat == 0x82) {                           /* off: what it holds goes to the disk first */
            if (!ata_flush(d->disk)) { ata_abort(c, 0x04); return; }
            d->disk->wt = 1;
        }
        ata_done(c, 1); return;
    case 0x40: case 0x41: case 0x42: case 0x70: case 0x91:
    case 0xE0: case 0xE1: case 0xE2: case 0xE3:
        ata_done(c, 1); return;                               /* verify, seek, geometry, features, power */
    default:
        if ((cmd & 0xF0) == 0x10) { ata_done(c, 1); return; }  /* RECALIBRATE */
        ata_abort(c, 0x04);
        return;
    }
}

/* the data port's buffer is used up: what comes next */
static void ata_buffer_done(AtaChan *c)
{
    AtaDev *d = ata_cur(c);
    if (!d->disk) { c->xfer = X_NONE; return; }
    switch (c->xfer) {
    case X_IN:
        if (!c->rw) { ata_done(c, 0); return; }
        c->lba += c->len / 512; c->left -= c->len / 512;
        if (c->left) ata_in_block(c); else ata_done(c, 0);
        return;
    case X_OUT: {
        uint32_t n = c->len / 512;
        int r = disk_write_hold(d->disk, c->lba, n, c->buf);
        if (r == DISK_HOLD) { c->held = 1; d->status = ATA_BSY; return; }   /* buffer kept; ata_retry() */
        if (!r) { ata_abort(c, 0x10); return; }
        c->lba += n; c->left -= n;
        if (c->left) ata_out_block(c, 1); else ata_done(c, 1);
        return; }
    case X_PACKET: atapi_packet(c); return;
    case X_PKT_IN: c->pk_pos += c->len; atapi_chunk(c); return;
    default: return;
    }
}

/* ------------------------------------------------------- bus-master DMA
 * Registers per channel (primary at BAR4+0, secondary at +8): command at +0,
 * status at +2, PRD table address at +4. A PRD entry is 8 bytes: buffer
 * address, byte count (0 = 64 KB), and bit 15 of the last word marks the end.
 * The whole transfer goes through one host buffer, so scattered guest
 * buffers and sectors split across them need no special care. */
#define DMA_MAX (64u << 20)

static void bm_run(AtaChan *c)
{
    AtaDev *d = ata_cur(c);
    if (!c->dma || c->held || !(c->bm_cmd & 1) || !pci_ide || !(pci_ide->cfg[0x04] & 4)) return;
    Disk *dk = d->disk;
    if (!dk) { c->dma = DMA_NONE; return; }
    uint64_t off, total;
    if (c->dma == DMA_PKT_IN) { off = c->pk_lba * 2048 + c->pk_pos; total = c->pk_total - c->pk_pos; }
    else { off = c->lba * dk->ssz; total = (uint64_t)c->left * dk->ssz; }
    int ok = total <= DMA_MAX;
    uint8_t *buf = ok ? malloc((size_t)total + 2048) : NULL;
    if (!buf) ok = 0;

    /* data from the device first: read the whole range (held, as a write
     * is, when the drive holding the image went away) */
    int rd = 1;
    if (ok && c->dma == DMA_READ) ok = rd = disk_read_hold(dk, c->lba, c->left, buf);
    if (ok && c->dma == DMA_PKT_IN) {
        if (c->pk_disk) {
            uint64_t s0 = off / 2048, s1 = (off + total + 2047) / 2048;
            uint8_t *tmp = malloc((size_t)(s1 - s0) * 2048);
            ok = rd = tmp ? disk_read_hold(dk, s0, (uint32_t)(s1 - s0), tmp) : 0;
            if (ok == 1) memcpy(buf, tmp + off % 2048, (size_t)total);
            free(tmp);
        } else memcpy(buf, c->pk_data + c->pk_pos, (size_t)total);
    }
    if (rd == DISK_HOLD) {   /* the transfer stays active and busy; ata_retry() runs it again */
        free(buf);
        c->held = 1;
        d->status = ATA_BSY;
        return;
    }
    /* walk the PRD table */
    uint64_t done = 0;
    uint32_t prd = c->bm_prd;
    for (int n = 0; ok && done < total && n < 65536; n++, prd += 8) {
        uint8_t e[8];                    /* the entry, read once */
        if (!gpa_read(prd, e, 8)) { ok = 0; break; }
        uint32_t a = rd32_p(e), cnt = rd16_p(e + 4), eot = rd16_p(e + 6) & 0x8000;
        if (!cnt) cnt = 65536;
        if (cnt > total - done) cnt = (uint32_t)(total - done);
        uint8_t *g = gpa_low(a, cnt);
        if (!g) { ok = 0; break; }
        if (c->dma == DMA_WRITE || c->dma == DMA_TRIM) memcpy(buf + done, g, cnt);
        else memcpy(g, buf + done, cnt);
        done += cnt;
        if (eot) break;
    }
    if (ok && done < total) ok = 0;                 /* the guest's buffers were too small */
    if (ok && c->dma == DMA_WRITE) {
        int r = disk_write_hold(dk, c->lba, c->left, buf);
        if (r == DISK_HOLD) {   /* the transfer stays active and busy; ata_retry() runs it again */
            free(buf);
            c->held = 1;
            d->status = ATA_BSY;
            return;
        }
        ok = r;
    }
    if (ok && c->dma == DMA_TRIM) ok = ata_trim(dk, buf, (uint32_t)total);
    free(buf);

    int kind = c->dma;
    c->dma = DMA_NONE;
    c->bm_status &= (uint8_t)~1;                    /* no longer active */
    c->bm_status |= ok ? 4 : 6;                     /* interrupt (+ error) */
    if (!ok) {
        if (kind == DMA_PKT_IN) atapi_error(c, 3, 0x11, 0);
        else ata_abort(c, 0x10);
        return;
    }
    if (kind == DMA_PKT_IN) d->nsect = 0x03;
    ata_done(c, 1);
}

static uint32_t bm_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx;
    uint16_t base = pci_ide ? pci_io_bar(pci_ide, 0x20) : 0;
    int off = port - base;
    AtaChan *c = &ata_ch[off >= 8];
    off &= 7;
    uint32_t v = 0;
    /* SECURITY.md SEC-007: off can reach 8+ for a 2/4-byte access starting at
     * offset 6 or 7, making 8*(off-4) a shift of 32 or more - undefined
     * behaviour on a 32-bit value. Stop at the 8-byte block boundary instead. */
    for (int i = 0; i < sz && off < 8; i++, off++) {
        uint8_t b = off == 0 ? c->bm_cmd : off == 2 ? c->bm_status
                  : off >= 4 ? (uint8_t)(c->bm_prd >> (8 * (off - 4))) : 0;
        v |= (uint32_t)b << (8 * i);
    }
    return v;
}
static void bm_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    uint16_t base = pci_ide ? pci_io_bar(pci_ide, 0x20) : 0;
    int off = port - base;
    AtaChan *c = &ata_ch[off >= 8];
    off &= 7;
    /* SECURITY.md SEC-007: same out-of-range shift as bm_in() above. */
    for (int i = 0; i < sz && off < 8; i++, off++) {
        uint8_t b = (uint8_t)(v >> (8 * i));
        if (off == 0) {
            uint8_t was = c->bm_cmd;
            c->bm_cmd = b & 0x09;
            if ((b & 1) && !(was & 1)) { c->bm_status |= 1; bm_run(c); }
            if (!(b & 1)) c->bm_status &= (uint8_t)~1;
        } else if (off == 2) {
            c->bm_status = (uint8_t)((c->bm_status & 0x01) | (c->bm_status & 0x06 & ~b) | (b & 0x60));
        } else if (off >= 4) {
            int sh = 8 * (off - 4);
            c->bm_prd = (c->bm_prd & ~(0xFFu << sh)) | ((uint32_t)b << sh);
            c->bm_prd &= ~3u;
        }
    }
}
/* the guest moved BAR4 or switched I/O decoding */
static void bm_cfg_written(PciFn *f)
{
    uint16_t base = pci_io_bar(f, 0x20);
    if (base) bus_move_port(bm_handle, base, (uint16_t)(base + 15));
    else bus_move_port(bm_handle, 1, 0);
}

/* ---------------------------------------------------------------- ports */
static uint32_t ata_in(void *ctx, uint16_t port, int sz)
{
    AtaChan *c = (AtaChan *)ctx;
    AtaDev *d = ata_cur(c);
    int reg = port & 7, hob = c->ctl & 0x80;
    if (port == 0x3F6 || port == 0x376) return d->disk ? d->status : 0;   /* alternate status */
    if (!d->disk) return 0;
    switch (reg) {
    case 0: {
        if (c->xfer != X_IN && c->xfer != X_PKT_IN) return sz == 2 ? 0xFFFF : 0xFFFFFFFFu;
        uint32_t v = 0;
        for (int i = 0; i < sz && c->pos < c->len; i++) v |= (uint32_t)c->buf[c->pos++] << (8 * i);
        if (c->pos >= c->len) ata_buffer_done(c);
        return v; }
    case 1: return d->err;
    case 2: return hob ? d->hnsect : d->nsect;
    case 3: return hob ? d->hlbal : d->lbal;
    case 4: return hob ? d->hlbam : d->lbam;
    case 5: return hob ? d->hlbah : d->lbah;
    case 6: return d->dev | 0xA0;
    default:
        pic_set_irq(c->irq, 0);          /* reading status acknowledges the interrupt */
        return d->status;
    }
}
static void ata_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    AtaChan *c = (AtaChan *)ctx;
    uint8_t b = (uint8_t)v;
    if (port == 0x3F6 || port == 0x376) {                    /* device control */
        uint8_t old = c->ctl;
        c->ctl = b;
        if ((b & 0x04) && !(old & 0x04)) {                   /* SRST on: busy */
            for (int i = 0; i < 2; i++) if (c->d[i].disk) c->d[i].status = ATA_BSY;
            ata_select(c, c->sel);                           /* any command, PIO or DMA, is dropped */
            c->held = 0;                                     /* a held write too: the guest gave up on it */
        } else if (!(b & 0x04) && (old & 0x04)) {            /* SRST off: reset done */
            ata_signature(&c->d[0]); ata_signature(&c->d[1]);
            ata_select(c, 0);
        }
        return;
    }
    int reg = port & 7;
    if (c->held) return;                 /* busy with a held write: the task file is not taken */
    if (reg == 0) {
        if (c->xfer != X_OUT && c->xfer != X_PACKET) return;
        for (int i = 0; i < sz && c->pos < c->len; i++) c->buf[c->pos++] = (uint8_t)(v >> (8 * i));
        if (c->pos >= c->len) ata_buffer_done(c);
        return;
    }
    if (reg == 7) { ata_command(c, b); return; }
    for (int i = 0; i < 2; i++) {        /* both devices latch the task file */
        AtaDev *d = &c->d[i];
        switch (reg) {
        case 1: d->hfeat = d->feat; d->feat = b; break;
        case 2: d->hnsect = d->nsect; d->nsect = b; break;
        case 3: d->hlbal = d->lbal; d->lbal = b; break;
        case 4: d->hlbam = d->lbam; d->lbam = b; break;
        case 5: d->hlbah = d->lbah; d->lbah = b; break;
        case 6: d->dev = b; break;
        }
    }
    if (reg == 6 && c->sel != ((b >> 4) & 1)) ata_select(c, (b >> 4) & 1);   /* switching devices drops the command */
    c->ctl &= 0x7F;                      /* a task file write clears HOB */
}

void ata_reset(void)
{
    for (int i = 0; i < 2; i++) {
        AtaChan *c = &ata_ch[i];
        memset(c->d, 0, sizeof c->d);
        ata_select(c, 0); c->ctl = 0; c->held = 0;
        c->irq = i ? 15 : 14;
    }
    if (hd.present && hd_bus() == HD_BUS_IDE) { ata_ch[0].d[0].disk = &hd; hd.wt = 0; }   /* else on AHCI or virtio (-hd-bus) */
    if (cd.drive && !ahci_has_disks()) atapi_attach(&ata_ch[cd_unit(0) >> 1].d[cd_unit(0) & 1], &cd);   /* the secondary master, or -cd-drive's place */
    if (tools_cd.drive && !ahci_has_disks()) atapi_attach(&ata_ch[1].d[1], &tools_cd);   /* -guest-tools: secondary slave */
    for (int u = 0; u < 4; u++) {   /* -drive's extras on IDE (disk/drives.h) */
        int atapi = 0;
        Disk *x = drive_at(HD_BUS_IDE, u, &atapi);
        if (x && atapi) atapi_attach(&ata_ch[u >> 1].d[u & 1], x);
        else if (x) { ata_ch[u >> 1].d[u & 1].disk = x; ata_ch[u >> 1].d[u & 1].atapi = 0; x->wt = 0; }
    }
    for (int i = 0; i < 2; i++) {
        AtaChan *c = &ata_ch[i];
        for (int k = 0; k < 2; k++) { c->d[k].mult = 16; ata_signature(&c->d[k]); }
        c->bm_cmd = 0; c->bm_prd = 0; c->dma = DMA_NONE; c->pk_dma = 0;
        c->bm_status = (uint8_t)((c->d[0].disk ? 0x20 : 0) | (c->d[1].disk ? 0x40 : 0));  /* drives DMA-capable */
    }
    if (pci_ide) { pci_ide->cfg_written = bm_cfg_written; if (bm_handle) bm_cfg_written(pci_ide); }
}

/* FLUSH CACHE (dev_ata.h). A failure is reported, not held: the command
 * that asked has no retry path, so the guest gets the error. */
int ata_flush(Disk *k)
{
    host_io_error();
    if (disk_flush(k)) return 1;
    int e = host_io_error();
    if (e != HOST_IO_OK) disk_guard_failed(k, e, 0);
    return 0;
}

/* The machine resumes after a held write (disk_guard.h): run it again. */
static void ata_retry(void)
{
    for (int i = 0; i < 2; i++) {
        AtaChan *c = &ata_ch[i];
        if (!c->held) continue;
        c->held = 0;
        if (c->dma) bm_run(c);
        else if (c->held_in) { c->held_in = 0; ata_in_block(c); }   /* a held PIO read */
        else if (c->xfer == X_OUT) ata_buffer_done(c);
    }
}

/* DATA SET MANAGEMENT, TRIM (dev_ata.h). Every range is checked before any
 * is applied; neighbours are merged so a long list costs few host calls. */
int ata_trim(Disk *d, const uint8_t *list, uint32_t n)
{
    for (uint32_t i = 0; i + 8 <= n; i += 8) {
        uint64_t e = rd32_p(list + i) | (uint64_t)rd32_p(list + i + 4) << 32, lba = e & 0xFFFFFFFFFFFFull, cnt = e >> 48;
        if (cnt && (lba > d->nsec || cnt > d->nsec - lba)) return 0;
    }
    uint64_t s0 = 0, s1 = 0;   /* the range being gathered: [s0, s1) */
    for (uint32_t i = 0; i + 8 <= n; i += 8) {
        uint64_t e = rd32_p(list + i) | (uint64_t)rd32_p(list + i + 4) << 32, lba = e & 0xFFFFFFFFFFFFull, cnt = e >> 48;
        if (!cnt) continue;
        if (s1 > s0 && lba == s1) { s1 += cnt; continue; }
        if (s1 > s0 && !disk_discard(d, s0, s1 - s0)) return 0;
        s0 = lba; s1 = lba + cnt;
    }
    return s1 > s0 ? disk_discard(d, s0, s1 - s0) : 1;
}

void ata_register(void)
{
    ata_reset();
    if (!g_ide) return;   /* -profile secure: no IDE ports either (AHCI uses the command code only) */
    disk_hold_register(ata_retry);
    bus_add_port(0x1F0, 0x1F7, ata_in, ata_out, &ata_ch[0]);
    bus_add_port(0x3F6, 0x3F6, ata_in, ata_out, &ata_ch[0]);
    bus_add_port(0x170, 0x177, ata_in, ata_out, &ata_ch[1]);
    bus_add_port(0x376, 0x376, ata_in, ata_out, &ata_ch[1]);
    bm_handle = bus_add_port(1, 0, bm_in, bm_out, NULL);   /* placed by bm_cfg_written() */
    bm_cfg_written(pci_ide);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ---------------------------------------------------------- IDE / ATA
 * Between commands only (snap_dev_check()): the task file, the selected
 * device, the bus-master registers; no transfer state. */
void snap_put_atachan(SnapBuf *b, const AtaChan *c)
{
    for (int k = 0; k < 2; k++) {
        const AtaDev *d = &c->d[k];
        snap_pu8(b, (uint8_t)(d->disk != NULL)); snap_pu8(b, (uint8_t)d->atapi);
        snap_pu8(b, d->feat); snap_pu8(b, d->nsect); snap_pu8(b, d->lbal); snap_pu8(b, d->lbam); snap_pu8(b, d->lbah);
        snap_pu8(b, d->hfeat); snap_pu8(b, d->hnsect); snap_pu8(b, d->hlbal); snap_pu8(b, d->hlbam); snap_pu8(b, d->hlbah);
        snap_pu8(b, d->dev); snap_pu8(b, d->status); snap_pu8(b, d->err);
        snap_pu32(b, (uint32_t)d->mult);
        snap_pu8(b, d->sense); snap_pu8(b, d->asc); snap_pu8(b, d->ascq);
    }
    snap_pu32(b, (uint32_t)c->sel); snap_pu32(b, (uint32_t)c->irq); snap_pu8(b, c->ctl);
    snap_pu8(b, c->bm_cmd); snap_pu8(b, c->bm_status); snap_pu32(b, c->bm_prd);
}
int snap_get_atachan(SnapRd *r, AtaChan *c, const AtaChan *cur)
{
    *c = *cur;   /* keeps the disk pointers and the idle transfer state */
    for (int k = 0; k < 2; k++) {
        AtaDev *d = &c->d[k];
        uint8_t has, atapi; uint32_t mult;
        if (!snap_gu8(r, &has) || !snap_gu8(r, &atapi) ||
            !snap_gu8(r, &d->feat) || !snap_gu8(r, &d->nsect) || !snap_gu8(r, &d->lbal) || !snap_gu8(r, &d->lbam) || !snap_gu8(r, &d->lbah) ||
            !snap_gu8(r, &d->hfeat) || !snap_gu8(r, &d->hnsect) || !snap_gu8(r, &d->hlbal) || !snap_gu8(r, &d->hlbam) || !snap_gu8(r, &d->hlbah) ||
            !snap_gu8(r, &d->dev) || !snap_gu8(r, &d->status) || !snap_gu8(r, &d->err) || !snap_gu32(r, &mult) ||
            !snap_gu8(r, &d->sense) || !snap_gu8(r, &d->asc) || !snap_gu8(r, &d->ascq)) return 0;
        if (!has && d->disk == &cd && cd_auto_unit >= 0) {
            /* the empty drive -cd-drive adds, which the snapshot's machine did not have (taken without it,
             * or by a vslop before 0.7): the machine takes the snapshot's shape (cd_auto_remove() once it
             * is loaded) */
            d->disk = NULL; d->atapi = 0;
        } else if (has != (d->disk != NULL) || (has && atapi != (uint8_t)d->atapi))
            return snap_fail("the snapshot's IDE/SATA drives differ from this machine's");
        if (mult > 16 || (mult & (mult - 1))) return 0;   /* what SET MULTIPLE accepts */
        d->mult = (int)mult;
    }
    uint32_t sel, irq;
    if (!snap_gu32(r, &sel) || !snap_gu32(r, &irq) || !snap_gu8(r, &c->ctl) ||
        !snap_gu8(r, &c->bm_cmd) || !snap_gu8(r, &c->bm_status) || !snap_gu32(r, &c->bm_prd) || sel > 1) return 0;
    c->sel = (int)sel; c->irq = (int)irq;
    c->xfer = X_NONE; c->dma = 0; c->len = c->pos = 0; c->left = 0;
    return 1;
}
int snap_ata_idle(const AtaChan *c) { return c->xfer == X_NONE && !c->dma && !c->held; }
void snap_save_ata(SnapBuf *out)
{
    SnapBuf b = { 0 };
    for (int i = 0; i < 2; i++) snap_put_atachan(&b, &ata_ch[i]);
    snap_section(out, SNAP_T_ATA, &b);
}
int snap_load_ata(SnapRd *r, int apply)
{
    AtaChan *c = (AtaChan *)malloc(2 * sizeof *c);
    if (!c) return snap_fail("out of memory");
    int ok = snap_get_atachan(r, &c[0], &ata_ch[0]) && snap_get_atachan(r, &c[1], &ata_ch[1]);
    if (ok && apply) {
        ata_ch[0] = c[0]; ata_ch[1] = c[1];
        if (cd_auto_unit >= 0 && !ahci_has_disks() && ata_ch[cd_auto_unit >> 1].d[cd_auto_unit & 1].disk != &cd)
            cd_auto_remove();   /* the snapshot had no CD drive there */
    }
    free(c);
    return ok;
}
