/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_snap_dev.h - snapshot sections for the device modules after
 * Stage 2 (Stage V, third increment, 2026-12-18): I/O APIC, PCI
 * configuration space, power management, fw_cfg, the built-in BIOS's own
 * video/mouse state, VGA (registers and framebuffer), disk identities,
 * IDE, AHCI, xHCI with the USB tablet and keyboard, e1000e, virtio-gpu,
 * virtio-fs and the TPM. Included by vslop_snap.h.
 *
 * Every loader takes `apply`: 0 parses and checks only (snap_apply()'s
 * first pass, so a bad or mismatched file is refused before anything in
 * the running machine changes), 1 also writes the state. A loader that
 * refuses says why in snap_err.
 *
 * What is refused rather than saved (snap_dev_check(), at save time):
 *  - a disk command in flight (IDE PIO/DMA transfer, AHCI commands issued):
 *    they finish within microseconds, so pausing again a moment later works;
 *  - a virtio-fs share whose guest driver is active: its FUSE session holds
 *    host file handles that cannot be written to a file;
 *  - a virtio-net card with its driver started (-net user,model=virtio):
 *    not saved yet.
 * What is saved but cannot come back (the guest sees a short outage):
 *  - the NAT's open connections (-net user): dropped on load, with a note;
 *  - disk contents: not in the snapshot (docs/ROADMAP.md Stage V "Disks").
 *    The snapshot records each disk's size and refuses a different one; a
 *    disk written after the snapshot is NOT rolled back - load a snapshot
 *    only onto disks that have not been written since, or onto none.
 */

static char snap_err[256];
static int snap_fail(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(snap_err, sizeof snap_err, fmt, a);
    va_end(a);
    return 0;
}

#define SNAP_T_IOA  SNAP_TAG4('I', 'O', 'A', '0')
#define SNAP_T_PCI  SNAP_TAG4('P', 'C', 'I', '0')
#define SNAP_T_PM   SNAP_TAG4('P', 'M', '_', '0')
#define SNAP_T_FWC  SNAP_TAG4('F', 'W', 'C', '0')
#define SNAP_T_BIOS SNAP_TAG4('B', 'I', 'O', '0')
#define SNAP_T_VGA  SNAP_TAG4('V', 'G', 'A', '0')
#define SNAP_T_DISK SNAP_TAG4('D', 'S', 'K', '0')
#define SNAP_T_ATA  SNAP_TAG4('A', 'T', 'A', '0')
#define SNAP_T_AHCI SNAP_TAG4('A', 'H', 'C', '0')
#define SNAP_T_XHCI SNAP_TAG4('X', 'H', 'C', '0')
#define SNAP_T_E1K  SNAP_TAG4('E', '1', 'K', '0')
#define SNAP_T_VGPU SNAP_TAG4('V', 'G', 'P', '0')
#define SNAP_T_VFS  SNAP_TAG4('V', 'F', 'S', '0')
#define SNAP_T_TPM  SNAP_TAG4('T', 'P', 'M', '0')
#define SNAP_T_FWV  SNAP_TAG4('F', 'W', 'V', '0')

static void snap_pbytes(SnapBuf *b, const void *p, uint32_t n) { snap_pu32(b, n); snap_put(b, p, n); }
/* Exactly n bytes, length-prefixed (a fixed-size array). */
static int snap_gfixed(SnapRd *r, void *d, uint32_t n)
{
    uint32_t got;
    if (!snap_gu32(r, &got) || got != n) return 0;
    return snap_get(r, d, n);
}

/* ------------------------------------------------------------- I/O APIC */
static void snap_save_ioapic(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, ioa.id); snap_pu8(&b, ioa.sel);
    snap_pu32(&b, IOAPIC_PINS);
    for (int i = 0; i < IOAPIC_PINS; i++) snap_pu64(&b, ioa.redir[i]);
    snap_pu32(&b, ioa.level);
    snap_section(out, SNAP_T_IOA, &b);
}
static int snap_load_ioapic(SnapRd *r, int apply)
{
    uint8_t id, sel; uint32_t n, level; uint64_t re[IOAPIC_PINS];
    if (!snap_gu8(r, &id) || !snap_gu8(r, &sel) || !snap_gu32(r, &n) || n != IOAPIC_PINS) return 0;
    for (int i = 0; i < IOAPIC_PINS; i++) if (!snap_gu64(r, &re[i])) return 0;
    if (!snap_gu32(r, &level)) return 0;
    if (!apply) return 1;
    ioa.id = id; ioa.sel = sel; memcpy(ioa.redir, re, sizeof re); ioa.level = level;
    return 1;
}

/* ---------------------------------------------------- PCI configuration
 * The functions themselves are made by pci_reset() from the command line,
 * so a snapshot only fits a machine with the same functions in the same
 * places: checked by position, slot and vendor/device ID. Applied after
 * every device's own state (snap_apply()'s last step), each function's
 * cfg_written hook then moves its BARs and re-evaluates its interrupt. */
static void snap_save_pci(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu32(&b, pci_addr);
    snap_pu32(&b, (uint32_t)pci_nfns);
    for (int i = 0; i < pci_nfns; i++) {
        const PciFn *f = &pci_fns[i];
        snap_pu8(&b, f->dev); snap_pu8(&b, f->fn);
        snap_put(&b, f->cfg, 256);
        snap_pu8(&b, f->irq_level);
    }
    snap_section(out, SNAP_T_PCI, &b);
}
static uint8_t (*snap_pci_cfg)[256];   /* staged by the parse, written by snap_pci_finish() */
static uint8_t snap_pci_irq[32];
static uint32_t snap_pci_addr;
static int snap_load_pci(SnapRd *r, int apply)
{
    uint32_t addr, n;
    if (!snap_gu32(r, &addr) || !snap_gu32(r, &n)) return 0;
    if (n != (uint32_t)pci_nfns || n > 32) return snap_fail("the snapshot's PCI devices differ from this machine's (%u functions, here %d)", n, pci_nfns);
    static uint8_t cfg[32][256];
    uint8_t irq[32];
    for (uint32_t i = 0; i < n; i++) {
        uint8_t dev, fn;
        if (!snap_gu8(r, &dev) || !snap_gu8(r, &fn) || !snap_get(r, cfg[i], 256) || !snap_gu8(r, &irq[i])) return 0;
        const PciFn *f = &pci_fns[i];
        if (dev != f->dev || fn != f->fn || memcmp(cfg[i], f->cfg, 4))
            return snap_fail("the snapshot's PCI device at %02x.%x (%02x%02x:%02x%02x) is not this machine's (%02x.%x) - "
                             "start vslop with the same options as when it was saved", dev, fn,
                             cfg[i][1], cfg[i][0], cfg[i][3], cfg[i][2], f->dev, f->fn);
    }
    if (!apply) return 1;
    snap_pci_cfg = cfg;
    memcpy(snap_pci_irq, irq, sizeof irq);
    snap_pci_addr = addr;
    return 1;
}
/* Last: configuration space in, then each function's hook. */
static void snap_pci_finish(void)
{
    if (!snap_pci_cfg) return;
    pci_addr = snap_pci_addr;
    for (int i = 0; i < pci_nfns; i++) {
        /* what the guest could have written (wmask) and the status register
         * come from the file; read-only bytes stay this machine's own */
        PciFn *f = &pci_fns[i];
        for (int k = 0; k < 256; k++)
            f->cfg[k] = (k == 6 || k == 7) ? snap_pci_cfg[i][k]
                      : (uint8_t)((f->cfg[k] & ~f->wmask[k]) | (snap_pci_cfg[i][k] & f->wmask[k]));
        f->irq_level = snap_pci_irq[i];
    }
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].cfg_written) pci_fns[i].cfg_written(&pci_fns[i]);
    snap_pci_cfg = NULL;
}

/* ------------------------------------------------- power management, fw_cfg */
static void snap_save_pm(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu16(&b, pm1_sts); snap_pu16(&b, pm1_en); snap_pu16(&b, pm1_cnt);
    snap_pu16(&b, gpe_sts); snap_pu16(&b, gpe_en);
    snap_pu64(&b, pm_vns());
    snap_section(out, SNAP_T_PM, &b);
}
static int snap_load_pm(SnapRd *r, int apply)
{
    uint16_t a, b2, c, d, e; uint64_t vns;
    if (!snap_gu16(r, &a) || !snap_gu16(r, &b2) || !snap_gu16(r, &c) || !snap_gu16(r, &d) || !snap_gu16(r, &e) ||
        !snap_gu64(r, &vns)) return 0;
    if (!apply) return 1;
    pm1_sts = a; pm1_en = b2; pm1_cnt = c; gpe_sts = d; gpe_en = e;
    pm_set_vns(vns);
    return 1;
}
static void snap_save_fwcfg(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu16(&b, fw_sel); snap_pu32(&b, fw_off); snap_pu32(&b, fw_dma_hi);
    snap_section(out, SNAP_T_FWC, &b);
}
static int snap_load_fwcfg(SnapRd *r, int apply)
{
    uint16_t sel; uint32_t off, hi;
    if (!snap_gu16(r, &sel) || !snap_gu32(r, &off) || !snap_gu32(r, &hi)) return 0;
    if (!apply) return 1;
    fw_sel = sel; fw_off = off; fw_dma_hi = hi;
    return 1;
}

/* ------------------------------------------ the built-in BIOS's own state
 * Text-mode CRTC, the video mode and DAC INT 10h set, the INT 33h mouse
 * handler and the CD boot (El Torito) emulation - what a DOS guest leans
 * on. The mouse packets waiting are dropped (host input, not guest state). */
static void snap_save_bios(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu32(&b, (uint32_t)vga_mode);
    snap_pbytes(&b, dac, sizeof dac);
    snap_pu8(&b, blink_on);
    snap_pu8(&b, crtc_idx); snap_pbytes(&b, crtc, sizeof crtc);
    snap_pu8(&b, (uint8_t)crtc_cursor_set); snap_pu8(&b, (uint8_t)crtc_shape_set);
    snap_pu8(&b, (uint8_t)m_en); snap_pu16(&b, mh_seg); snap_pu16(&b, mh_off); snap_pu32(&b, (uint32_t)m_last_btn);
    snap_pu32(&b, (uint32_t)et_valid); snap_pu32(&b, (uint32_t)et_media); snap_pu32(&b, (uint32_t)et_seg);
    snap_pu32(&b, (uint32_t)et_cnt); snap_pu32(&b, et_rba);
    snap_pu32(&b, (uint32_t)last13);
    snap_section(out, SNAP_T_BIOS, &b);
}
static int snap_load_bios(SnapRd *r, int apply)
{
    uint32_t mode, mlb, ev, em, es, ec, er, l13;
    uint8_t d[256][3], blink, ci, cr[sizeof crtc], cs, sh, men;
    uint16_t seg, off;
    if (!snap_gu32(r, &mode) || !snap_gfixed(r, d, sizeof d) || !snap_gu8(r, &blink) ||
        !snap_gu8(r, &ci) || !snap_gfixed(r, cr, sizeof cr) || !snap_gu8(r, &cs) || !snap_gu8(r, &sh) ||
        !snap_gu8(r, &men) || !snap_gu16(r, &seg) || !snap_gu16(r, &off) || !snap_gu32(r, &mlb) ||
        !snap_gu32(r, &ev) || !snap_gu32(r, &em) || !snap_gu32(r, &es) || !snap_gu32(r, &ec) || !snap_gu32(r, &er) ||
        !snap_gu32(r, &l13)) return 0;
    if (!apply) return 1;
    vga_mode = (int)mode; memcpy(dac, d, sizeof dac); blink_on = blink;
    crtc_idx = ci; memcpy(crtc, cr, sizeof crtc); crtc_cursor_set = cs; crtc_shape_set = sh;
    LOCK();
    ATOM_XCHG(&m_en, (atom_t)men); mh_seg = seg; mh_off = off; m_last_btn = (atom_t)mlb;
    mq_n = 0; ATOM_XCHG(&acc_dx, 0); ATOM_XCHG(&acc_dy, 0);
    UNLOCK();
    et_valid = (int)ev; et_media = (int)em; et_seg = (int)es; et_cnt = (int)ec; et_rba = er;
    last13 = (int)l13;
    return 1;
}

/* ----------------------------------------------------------------- VGA
 * Registers, and the framebuffer up to its last non-zero 4 KB page (the
 * rest is zero: most of the 16 MB is unused at any one mode). */
static void snap_save_vga(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu16(&b, vga.idx);
    snap_pu32(&b, DISPI_NREGS);
    for (int i = 0; i < DISPI_NREGS; i++) snap_pu16(&b, vga.reg[i]);
    snap_pu8(&b, vga.seq_idx); snap_pbytes(&b, vga.seq, sizeof vga.seq);
    snap_pu8(&b, vga.gr_idx); snap_pbytes(&b, vga.gr, sizeof vga.gr);
    snap_pu8(&b, vga.ar_idx); snap_pu8(&b, vga.ar_data); snap_pbytes(&b, vga.ar, sizeof vga.ar);
    snap_pu8(&b, vga.misc); snap_pu8(&b, vga.ar_set);
    snap_pu8(&b, vga.dac_w); snap_pu8(&b, vga.dac_r); snap_pu8(&b, vga.dac_c); snap_pu8(&b, vga.pel_mask);
    uint32_t n = 0;
    if (vga.fb) {
        uint32_t end = VGA_FB_SIZE;
        while (end > 0) {
            const uint8_t *pg = vga.fb + end - 4096;
            int z = 1;
            for (int i = 0; i < 4096 && z; i += 8) { uint64_t q; memcpy(&q, pg + i, 8); z = q == 0; }
            if (!z) break;
            end -= 4096;
        }
        n = end;
    }
    snap_pbytes(&b, vga.fb, n);
    snap_section(out, SNAP_T_VGA, &b);
}
static int snap_load_vga(SnapRd *r, int apply)
{
    uint16_t idx, reg[DISPI_NREGS]; uint32_t nr, n;
    uint8_t si, seq[8], gi, gr[16], ai, ad, ar[32], misc, as, dw, dr, dc, pm;
    if (!snap_gu16(r, &idx) || !snap_gu32(r, &nr) || nr != DISPI_NREGS) return 0;
    for (int i = 0; i < DISPI_NREGS; i++) if (!snap_gu16(r, &reg[i])) return 0;
    if (!snap_gu8(r, &si) || !snap_gfixed(r, seq, sizeof seq) || !snap_gu8(r, &gi) || !snap_gfixed(r, gr, sizeof gr) ||
        !snap_gu8(r, &ai) || !snap_gu8(r, &ad) || !snap_gfixed(r, ar, sizeof ar) || !snap_gu8(r, &misc) || !snap_gu8(r, &as) ||
        !snap_gu8(r, &dw) || !snap_gu8(r, &dr) || !snap_gu8(r, &dc) || !snap_gu8(r, &pm) || !snap_gu32(r, &n)) return 0;
    if (n > VGA_FB_SIZE || (n && !vga.fb) || n > r->n - r->i) return 0;
    const uint8_t *fb = r->p + r->i;
    r->i += n;
    if (!apply) return 1;
    vga.idx = idx; memcpy(vga.reg, reg, sizeof reg);
    vga.seq_idx = si; memcpy(vga.seq, seq, sizeof seq); vga.gr_idx = gi; memcpy(vga.gr, gr, sizeof gr);
    vga.ar_idx = ai; vga.ar_data = ad; memcpy(vga.ar, ar, sizeof ar); vga.misc = misc; vga.ar_set = as;
    vga.dac_w = dw; vga.dac_r = dr; vga.dac_c = dc; vga.pel_mask = pm;
    if (vga.fb) { memcpy(vga.fb, fb, n); memset(vga.fb + n, 0, VGA_FB_SIZE - n); }
    return 1;
}

/* ------------------------------------------------------------ disks
 * Which disks are attached and their sizes; refused if this machine's
 * differ. Contents are not saved (file comment). */
static Disk *const snap_disks[] = { &hd, &fd, &cd, &tools_cd };
#define SNAP_NDISKS ((int)(sizeof snap_disks / sizeof snap_disks[0]))
static void snap_save_disks(SnapBuf *out)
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
static int snap_load_disks(SnapRd *r, int apply)
{
    static const char *const nm[] = { "-hda", "-fda", "-cdrom", "-guest-tools" };
    uint32_t n;
    (void)apply;
    if (!snap_gu32(r, &n) || n != (uint32_t)SNAP_NDISKS) return 0;
    for (int i = 0; i < SNAP_NDISKS; i++) {
        uint8_t p; uint64_t ns; uint32_t ssz;
        if (!snap_gu8(r, &p) || !snap_gu64(r, &ns) || !snap_gu32(r, &ssz)) return 0;
        const Disk *d = snap_disks[i];
        if (p != (d->present != 0))
            return snap_fail("the snapshot was taken %s %s; this machine has %s", p ? "with" : "without", nm[i], d->present ? "one" : "none");
        if (p && (ns != d->nsec || ssz != d->ssz))
            return snap_fail("%s is not the disk the snapshot was taken with (%llu sectors of %u bytes, here %llu of %u)", nm[i],
                             (unsigned long long)ns, ssz, (unsigned long long)d->nsec, d->ssz);
    }
    return 1;
}

/* ---------------------------------------------------------- IDE / ATA
 * Between commands only (snap_dev_check()): the task file, the selected
 * device, the bus-master registers; no transfer state. */
static void snap_put_atachan(SnapBuf *b, const AtaChan *c)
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
static int snap_get_atachan(SnapRd *r, AtaChan *c, const AtaChan *cur)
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
        if (has != (d->disk != NULL) || (has && atapi != (uint8_t)d->atapi))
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
static int snap_ata_idle(const AtaChan *c) { return c->xfer == X_NONE && !c->dma; }
static void snap_save_ata(SnapBuf *out)
{
    SnapBuf b = { 0 };
    for (int i = 0; i < 2; i++) snap_put_atachan(&b, &ata_ch[i]);
    snap_section(out, SNAP_T_ATA, &b);
}
static int snap_load_ata(SnapRd *r, int apply)
{
    AtaChan *c = (AtaChan *)malloc(2 * sizeof *c);
    if (!c) return snap_fail("out of memory");
    int ok = snap_get_atachan(r, &c[0], &ata_ch[0]) && snap_get_atachan(r, &c[1], &ata_ch[1]);
    if (ok && apply) { ata_ch[0] = c[0]; ata_ch[1] = c[1]; }
    free(c);
    return ok;
}

/* ---------------------------------------------------------------- AHCI */
static void snap_save_ahci(SnapBuf *out)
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
static int snap_load_ahci(SnapRd *r, int apply)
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

/* ------------------------------------------------- xHCI and the USB HID */
static int snap_usb_port_of(const UsbDev *d)
{
    for (int p = 0; p < XHCI_PORTS; p++) if (d && xhci.port_dev[p] == d) return p;
    return 0xFF;
}
static void snap_put_hid(SnapBuf *b, const UsbHid *h)
{
    snap_pu8(b, h->u.config); snap_pu8(b, h->protocol); snap_pu8(b, h->idle); snap_pu8(b, h->leds);
    snap_pbytes(b, h->rep, sizeof h->rep);
    snap_pu32(b, (uint32_t)h->rn);
    snap_pbytes(b, h->cur, sizeof h->cur);
}
static int snap_get_hid(SnapRd *r, UsbHid *h)
{
    uint32_t rn;
    if (!snap_gu8(r, &h->u.config) || !snap_gu8(r, &h->protocol) || !snap_gu8(r, &h->idle) || !snap_gu8(r, &h->leds) ||
        !snap_gfixed(r, h->rep, sizeof h->rep) || !snap_gu32(r, &rn) || rn > USB_REPQ || !snap_gfixed(r, h->cur, sizeof h->cur)) return 0;
    h->rn = (int)rn;
    return 1;
}
static void snap_save_xhci(SnapBuf *out)
{
    SnapBuf b = { 0 };
    const Xhci *x = &xhci;
    snap_pu8(&b, (uint8_t)(g_usb != 0));
    snap_pu32(&b, x->usbcmd); snap_pu32(&b, x->usbsts); snap_pu32(&b, x->dnctrl); snap_pu32(&b, x->config);
    snap_pu64(&b, x->dcbaap);
    snap_pu64(&b, x->cr.deq); snap_pu8(&b, (uint8_t)x->cr.ccs); snap_pu8(&b, (uint8_t)x->crr);
    snap_pu32(&b, XHCI_PORTS);
    for (int p = 0; p < XHCI_PORTS; p++) snap_pu32(&b, x->portsc[p]);
    snap_pu32(&b, x->iman); snap_pu32(&b, x->imod); snap_pu32(&b, x->erstsz);
    snap_pu64(&b, x->erstba); snap_pu64(&b, x->erdp); snap_pu64(&b, x->er_seg_base); snap_pu64(&b, x->er_enq);
    snap_pu32(&b, x->er_seg_size); snap_pu32(&b, x->er_seg); snap_pu32(&b, x->er_idx);
    snap_pu8(&b, (uint8_t)x->er_pcs); snap_pu8(&b, (uint8_t)x->er_full_warned);
    snap_pu32(&b, XHCI_SLOTS);
    for (int s = 0; s <= XHCI_SLOTS; s++) {
        snap_pu8(&b, x->slot_on[s]);
        snap_pu8(&b, (uint8_t)snap_usb_port_of(x->slot_dev[s]));
        for (int e = 0; e < 32; e++) { snap_pu64(&b, x->ep[s][e].deq); snap_pu8(&b, (uint8_t)x->ep[s][e].ccs); }
    }
    snap_put_hid(&b, &usb_tablet);
    snap_put_hid(&b, &usb_kbd);
    snap_section(out, SNAP_T_XHCI, &b);
}
static int snap_load_xhci(SnapRd *r, int apply)
{
    uint8_t present, ccs, crr, pcs, warned; uint32_t np, ns;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_usb != 0)) return snap_fail("the snapshot was taken %s -usb; this machine is the other way", present ? "with" : "without");
    Xhci *x = (Xhci *)malloc(sizeof *x);
    UsbHid *h = (UsbHid *)malloc(2 * sizeof *h);
    int ok = x && h;
    if (!ok) { free(x); free(h); return snap_fail("out of memory"); }
    *x = xhci; h[0] = usb_tablet; h[1] = usb_kbd;
    ok = snap_gu32(r, &x->usbcmd) && snap_gu32(r, &x->usbsts) && snap_gu32(r, &x->dnctrl) && snap_gu32(r, &x->config) &&
         snap_gu64(r, &x->dcbaap) && snap_gu64(r, &x->cr.deq) && snap_gu8(r, &ccs) && snap_gu8(r, &crr) &&
         snap_gu32(r, &np) && np == XHCI_PORTS;
    for (int p = 0; ok && p < XHCI_PORTS; p++) ok = snap_gu32(r, &x->portsc[p]);
    ok = ok && snap_gu32(r, &x->iman) && snap_gu32(r, &x->imod) && snap_gu32(r, &x->erstsz) &&
         snap_gu64(r, &x->erstba) && snap_gu64(r, &x->erdp) && snap_gu64(r, &x->er_seg_base) && snap_gu64(r, &x->er_enq) &&
         snap_gu32(r, &x->er_seg_size) && snap_gu32(r, &x->er_seg) && snap_gu32(r, &x->er_idx) &&
         snap_gu8(r, &pcs) && snap_gu8(r, &warned) && snap_gu32(r, &ns) && ns == XHCI_SLOTS;
    for (int s = 0; ok && s <= XHCI_SLOTS; s++) {
        uint8_t port;
        ok = snap_gu8(r, &x->slot_on[s]) && snap_gu8(r, &port) && (port == 0xFF || port < XHCI_PORTS);
        if (ok) x->slot_dev[s] = port == 0xFF ? NULL : xhci.port_dev[port];
        for (int e = 0; ok && e < 32; e++) {
            uint8_t c;
            ok = snap_gu64(r, &x->ep[s][e].deq) && snap_gu8(r, &c);
            x->ep[s][e].ccs = c;
        }
    }
    ok = ok && snap_get_hid(r, &h[0]) && snap_get_hid(r, &h[1]);
    /* the ranges the controller's own register writes and ring walk keep */
    ok = ok && x->erstsz <= 16 && x->er_seg_size <= 0xFFFF && x->er_seg < (x->erstsz ? x->erstsz : 1) &&
         (x->er_idx < x->er_seg_size || !x->er_seg_size);
    if (ok && apply) {
        x->cr.ccs = ccs; x->crr = crr; x->er_pcs = pcs; x->er_full_warned = warned;
        memset(x->t_listen, 0, sizeof x->t_listen);
        LOCK();
        xhci = *x; usb_tablet = h[0]; usb_kbd = h[1];
        UNLOCK();
    }
    free(x); free(h);
    return ok;
}

/* -------------------------------------------------------------- e1000e
 * The register file, EEPROM, PHY and each transmit queue's gathering
 * state (with the part of a packet already gathered); the NAT's
 * connections are dropped on load (snap_dev_finish()). */
static void snap_put_txq(SnapBuf *b, const struct E1kTxq *q)
{
    uint32_t n = q->txp_n > sizeof q->txp ? 0 : q->txp_n;
    snap_pbytes(b, q->txp, n);
    snap_pu8(b, (uint8_t)q->txp_over); snap_pu8(b, q->tx_popts);
    snap_pu8(b, (uint8_t)q->tx_tse); snap_pu8(b, (uint8_t)q->tx_vle); snap_pu8(b, (uint8_t)q->tx_legacy_ic);
    snap_pu8(b, q->tx_cso); snap_pu8(b, q->tx_css); snap_pu16(b, q->tx_vlan);
    snap_pu8(b, q->ctx.ipcss); snap_pu8(b, q->ctx.ipcso); snap_pu8(b, q->ctx.tucss); snap_pu8(b, q->ctx.tucso);
    snap_pu16(b, q->ctx.ipcse); snap_pu16(b, q->ctx.tucse); snap_pu32(b, q->ctx.paylen);
    snap_pu8(b, q->ctx.tucmd); snap_pu8(b, q->ctx.hdrlen); snap_pu16(b, q->ctx.mss);
}
static int snap_get_txq(SnapRd *r, struct E1kTxq *q)
{
    uint32_t n;
    uint8_t over, tse, vle, lic;
    if (!snap_gu32(r, &n) || n > sizeof q->txp || !snap_get(r, q->txp, n)) return 0;
    q->txp_n = n;
    if (!snap_gu8(r, &over) || !snap_gu8(r, &q->tx_popts) || !snap_gu8(r, &tse) || !snap_gu8(r, &vle) || !snap_gu8(r, &lic) ||
        !snap_gu8(r, &q->tx_cso) || !snap_gu8(r, &q->tx_css) || !snap_gu16(r, &q->tx_vlan) ||
        !snap_gu8(r, &q->ctx.ipcss) || !snap_gu8(r, &q->ctx.ipcso) || !snap_gu8(r, &q->ctx.tucss) || !snap_gu8(r, &q->ctx.tucso) ||
        !snap_gu16(r, &q->ctx.ipcse) || !snap_gu16(r, &q->ctx.tucse) || !snap_gu32(r, &q->ctx.paylen) ||
        !snap_gu8(r, &q->ctx.tucmd) || !snap_gu8(r, &q->ctx.hdrlen) || !snap_gu16(r, &q->ctx.mss)) return 0;
    q->txp_over = over; q->tx_tse = tse; q->tx_vle = vle; q->tx_legacy_ic = lic;
    return 1;
}
static void snap_save_e1k(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_net != 0));
    if (g_net) {
        snap_pu32(&b, E1K_MMIO_SIZE / 4);
        for (uint32_t i = 0; i < E1K_MMIO_SIZE / 4; i++) snap_pu32(&b, e1k.r[i]);
        for (int i = 0; i < 64; i++) snap_pu16(&b, e1k.eeprom[i]);
        for (int p = 0; p < 64; p++) for (int i = 0; i < 32; i++) snap_pu16(&b, e1k.phy[p][i]);
        snap_pu16(&b, e1k.phy_page); snap_pu32(&b, e1k.ioaddr);
        snap_put_txq(&b, &e1k.txq[0]); snap_put_txq(&b, &e1k.txq[1]);
        snap_pu8(&b, (uint8_t)(e1k.tq == &e1k.txq[1]));
        snap_pu64(&b, e1k.rx_frames); snap_pu64(&b, e1k.tx_frames);
    }
    snap_section(out, SNAP_T_E1K, &b);
}
static int snap_e1k_dropped;   /* the load dropped NAT connections: say so */
static int snap_load_e1k(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_net != 0)) return snap_fail("the snapshot was taken %s -net; this machine is the other way", present ? "with" : "without");
    if (!present) return 1;
    /* parsed into heap copies first: e1k's own buffers are large */
    uint32_t *rr = (uint32_t *)malloc(E1K_MMIO_SIZE);
    uint16_t *phy = (uint16_t *)malloc(64 * 32 * sizeof *phy);
    struct E1kTxq *tq = (struct E1kTxq *)malloc(2 * sizeof *tq);
    int ok = rr && phy && tq;
    if (!ok) { free(rr); free(phy); free(tq); return snap_fail("out of memory"); }
    uint16_t ee[64], page = 0; uint32_t nr, ioaddr = 0; uint8_t q1 = 0; uint64_t rxf = 0, txf = 0;
    tq[0] = e1k.txq[0]; tq[1] = e1k.txq[1];
    ok = snap_gu32(r, &nr) && nr == E1K_MMIO_SIZE / 4;
    for (uint32_t i = 0; ok && i < nr; i++) ok = snap_gu32(r, &rr[i]);
    for (int i = 0; ok && i < 64; i++) ok = snap_gu16(r, &ee[i]);
    for (int i = 0; ok && i < 64 * 32; i++) ok = snap_gu16(r, &phy[i]);
    ok = ok && snap_gu16(r, &page) && snap_gu32(r, &ioaddr) &&
         snap_get_txq(r, &tq[0]) && snap_get_txq(r, &tq[1]) && snap_gu8(r, &q1) &&
         snap_gu64(r, &rxf) && snap_gu64(r, &txf);
    if (ok && apply) {
        LOCK();
        memcpy(e1k.r, rr, sizeof e1k.r);
        memcpy(e1k.eeprom, ee, sizeof e1k.eeprom);
        for (int p = 0; p < 64; p++) for (int i = 0; i < 32; i++) e1k.phy[p][i] = phy[p * 32 + i];
        e1k.phy_page = page; e1k.ioaddr = ioaddr;
        e1k.txq[0] = tq[0]; e1k.txq[1] = tq[1];
        e1k.tq = &e1k.txq[q1 ? 1 : 0];
        e1k.rx_frames = rxf; e1k.tx_frames = txf;
        UNLOCK();
        snap_e1k_dropped = 1;
    }
    free(rr); free(phy); free(tq);
    return ok;
}

/* ------------------------------------------------------- virtio transport */
static void snap_put_vio(SnapBuf *b, const VirtioDev *v)
{
    snap_pu64(b, v->drv_features); snap_pu32(b, v->dfsel); snap_pu32(b, v->gfsel);
    snap_pu8(b, v->status); snap_pu8(b, v->isr); snap_pu8(b, v->cfg_gen);
    snap_pu16(b, v->msix_config); snap_pu16(b, v->qsel);
    snap_pu32(b, (uint32_t)v->nq);
    for (int i = 0; i < v->nq && i < VIRTIO_MAX_QUEUES; i++) {
        const VirtQ *q = &v->q[i];
        snap_pu16(b, q->size); snap_pu16(b, q->msix); snap_pu8(b, q->enabled);
        snap_pu64(b, q->desc); snap_pu64(b, q->avail); snap_pu64(b, q->used);
        snap_pu16(b, q->last_avail); snap_pu16(b, q->used_idx);
    }
    snap_pu32(b, (uint32_t)v->msix.nvec);
    snap_pbytes(b, v->msix.tab, sizeof v->msix.tab);
    snap_pbytes(b, v->msix.pending, sizeof v->msix.pending);
    uint32_t dl = v->devcfg_len > VIRTIO_DEVCFG_MAX ? VIRTIO_DEVCFG_MAX : v->devcfg_len;
    snap_pbytes(b, v->devcfg, dl);
}
/* Into *t, a copy of *v: the caller applies it with snap_vio_apply(). */
static int snap_get_vio(SnapRd *r, VirtioDev *t, const VirtioDev *v)
{
    *t = *v;
    uint32_t nq, nvec, dl;
    if (!snap_gu64(r, &t->drv_features) || !snap_gu32(r, &t->dfsel) || !snap_gu32(r, &t->gfsel) ||
        !snap_gu8(r, &t->status) || !snap_gu8(r, &t->isr) || !snap_gu8(r, &t->cfg_gen) ||
        !snap_gu16(r, &t->msix_config) || !snap_gu16(r, &t->qsel) || !snap_gu32(r, &nq) || nq != (uint32_t)v->nq) return 0;
    for (uint32_t i = 0; i < nq && i < VIRTIO_MAX_QUEUES; i++) {
        VirtQ *q = &t->q[i];
        if (!snap_gu16(r, &q->size) || !snap_gu16(r, &q->msix) || !snap_gu8(r, &q->enabled) ||
            !snap_gu64(r, &q->desc) || !snap_gu64(r, &q->avail) || !snap_gu64(r, &q->used) ||
            !snap_gu16(r, &q->last_avail) || !snap_gu16(r, &q->used_idx)) return 0;
        if (q->size > q->max_size) return 0;
    }
    if (!snap_gu32(r, &nvec) || nvec != (uint32_t)v->msix.nvec ||
        !snap_gfixed(r, t->msix.tab, sizeof t->msix.tab) || !snap_gfixed(r, t->msix.pending, sizeof t->msix.pending)) return 0;
    if (!snap_gu32(r, &dl) || dl != (v->devcfg_len > VIRTIO_DEVCFG_MAX ? VIRTIO_DEVCFG_MAX : v->devcfg_len) ||
        !snap_get(r, t->devcfg, dl)) return 0;
    return 1;
}
static void snap_vio_apply(VirtioDev *v, const VirtioDev *t)
{
    v->drv_features = t->drv_features; v->dfsel = t->dfsel; v->gfsel = t->gfsel;
    v->status = t->status; v->isr = t->isr; v->cfg_gen = t->cfg_gen;
    v->msix_config = t->msix_config; v->qsel = t->qsel;
    memcpy(v->q, t->q, sizeof v->q);
    memcpy(v->msix.tab, t->msix.tab, sizeof v->msix.tab);
    memcpy(v->msix.pending, t->msix.pending, sizeof v->msix.pending);
    memcpy(v->devcfg, t->devcfg, sizeof v->devcfg);
}

/* ---------------------------------------------------------- virtio-gpu
 * The transport, scanout, cursor and every resource with its pixels and
 * backing list (guest addresses, re-checked against guest RAM on load). */
static void snap_save_vgpu(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_vga_virtio != 0));
    if (g_vga_virtio) {
        LOCK();
        snap_put_vio(&b, &vgpu.v);
        snap_pu32(&b, vgpu.disp_w); snap_pu32(&b, vgpu.disp_h);
        snap_pu32(&b, vgpu.so_res); snap_pu32(&b, vgpu.so_x); snap_pu32(&b, vgpu.so_y); snap_pu32(&b, vgpu.so_w); snap_pu32(&b, vgpu.so_h);
        snap_pu8(&b, (uint8_t)vgpu.cur_on);
        snap_pu32(&b, VGPU_CURSOR * VGPU_CURSOR);
        for (int i = 0; i < VGPU_CURSOR * VGPU_CURSOR; i++) snap_pu32(&b, vgpu.cur_px[i]);
        snap_pu32(&b, (uint32_t)vgpu.cur_x); snap_pu32(&b, (uint32_t)vgpu.cur_y);
        snap_pu32(&b, (uint32_t)vgpu.cur_hx); snap_pu32(&b, (uint32_t)vgpu.cur_hy);
        uint32_t nres = 0;
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) nres += vgpu.res[i].id != 0;
        snap_pu32(&b, nres);
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) {
            const VgpuRes *rs = &vgpu.res[i];
            if (!rs->id) continue;
            snap_pu32(&b, i); snap_pu32(&b, rs->id); snap_pu32(&b, rs->fmt); snap_pu32(&b, rs->w); snap_pu32(&b, rs->h);
            snap_put(&b, rs->px, (size_t)rs->w * rs->h * 4);
            snap_pu32(&b, rs->nback);
            for (uint32_t k = 0; k < rs->nback; k++) { snap_pu64(&b, rs->back[k].addr); snap_pu64(&b, rs->back[k].start); snap_pu32(&b, rs->back[k].len); }
        }
        UNLOCK();
    }
    snap_section(out, SNAP_T_VGPU, &b);
}
static int snap_load_vgpu(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_vga_virtio != 0)) return snap_fail("the snapshot was taken with -vga %s; this machine has the other", present ? "virtio" : "std");
    if (!present) return 1;
    VirtioDev *t = (VirtioDev *)malloc(sizeof *t);
    uint32_t *cur = (uint32_t *)malloc(VGPU_CURSOR * VGPU_CURSOR * 4);
    VgpuRes *res = (VgpuRes *)calloc(VGPU_MAX_RES, sizeof *res);
    int ok = t && cur && res;
    uint32_t dw = 0, dh = 0, so[5] = { 0 }, ncur = 0, cx = 0, cy = 0, hx = 0, hy = 0, nres = 0;
    uint8_t con = 0;
    uint64_t mem = 0;
    if (!ok) { snap_fail("out of memory"); goto out; }
    ok = snap_get_vio(r, t, &vgpu.v) && snap_gu32(r, &dw) && snap_gu32(r, &dh) &&
         snap_gu32(r, &so[0]) && snap_gu32(r, &so[1]) && snap_gu32(r, &so[2]) && snap_gu32(r, &so[3]) && snap_gu32(r, &so[4]) &&
         snap_gu8(r, &con) && snap_gu32(r, &ncur) && ncur == VGPU_CURSOR * VGPU_CURSOR;
    for (uint32_t i = 0; ok && i < ncur; i++) ok = snap_gu32(r, &cur[i]);
    ok = ok && snap_gu32(r, &cx) && snap_gu32(r, &cy) && snap_gu32(r, &hx) && snap_gu32(r, &hy) &&
         snap_gu32(r, &nres) && nres <= VGPU_MAX_RES && dw && dw <= VGPU_MAX_DIM && dh && dh <= VGPU_MAX_DIM;
    for (uint32_t k = 0; ok && k < nres; k++) {
        uint32_t slot, id, fmt, w, h, nb;
        ok = snap_gu32(r, &slot) && slot < VGPU_MAX_RES && !res[slot].id && snap_gu32(r, &id) && id &&
             snap_gu32(r, &fmt) && snap_gu32(r, &w) && snap_gu32(r, &h) && w && h && w <= VGPU_MAX_DIM && h <= VGPU_MAX_DIM;
        if (!ok) break;
        for (uint32_t j = 0; j < VGPU_MAX_RES && ok; j++) ok = res[j].id != id;   /* ids unique */
        VgpuRes *rs = &res[slot];
        uint64_t bytes = (uint64_t)w * h * 4;
        ok = ok && vgpu_format(fmt, rs) && bytes <= VGPU_MEM_BUDGET - mem && bytes <= r->n - r->i;
        if (!ok) break;
        rs->id = id; rs->fmt = fmt; rs->w = w; rs->h = h;
        if (apply) {
            rs->px = (uint8_t *)malloc((size_t)bytes);
            if (!rs->px) { ok = snap_fail("out of memory"); break; }
            memcpy(rs->px, r->p + r->i, (size_t)bytes);
        }
        r->i += (size_t)bytes;
        mem += bytes;
        ok = snap_gu32(r, &nb) && nb <= VGPU_MAX_ENTRIES && (uint64_t)nb * sizeof(VgpuSeg) <= VGPU_MEM_BUDGET - mem;
        if (!ok) break;
        if (nb && apply) {
            rs->back = (VgpuSeg *)malloc(nb * sizeof(VgpuSeg));
            if (!rs->back) { ok = snap_fail("out of memory"); break; }
        }
        uint64_t total = 0;
        for (uint32_t s = 0; ok && s < nb; s++) {
            VgpuSeg sg;
            ok = snap_gu64(r, &sg.addr) && snap_gu64(r, &sg.start) && snap_gu32(r, &sg.len) &&
                 sg.start == total && gpa_ptr(sg.addr, sg.len) != NULL;
            total += sg.len;
            if (ok && rs->back) rs->back[s] = sg;
        }
        if (!ok) break;
        rs->nback = nb; rs->back_len = total;
        mem += (uint64_t)nb * sizeof(VgpuSeg);
    }
    if (ok && so[0]) {   /* the scanout lies inside its resource, as vgpu_cmd_scanout() requires */
        const VgpuRes *sr = NULL;
        for (uint32_t j = 0; j < VGPU_MAX_RES; j++) if (res[j].id == so[0]) sr = &res[j];
        ok = sr && so[3] && so[4] && (uint64_t)so[1] + so[3] <= sr->w && (uint64_t)so[2] + so[4] <= sr->h;
    }
    /* the cursor within what vgpu_cursor_cmd() allows */
    ok = ok && (int32_t)cx >= -VGPU_CURSOR && (int32_t)cx <= (int32_t)VGPU_MAX_DIM &&
         (int32_t)cy >= -VGPU_CURSOR && (int32_t)cy <= (int32_t)VGPU_MAX_DIM && hx < VGPU_CURSOR && hy < VGPU_CURSOR;
    if (ok && apply) {
        LOCK();
        for (uint32_t i = 0; i < VGPU_MAX_RES; i++) if (vgpu.res[i].id) vgpu_free(&vgpu.res[i]);
        snap_vio_apply(&vgpu.v, t);
        memcpy(vgpu.res, res, VGPU_MAX_RES * sizeof *res);
        memset(res, 0, VGPU_MAX_RES * sizeof *res);   /* now vgpu's */
        vgpu.mem_used = mem;
        vgpu.disp_w = dw; vgpu.disp_h = dh;
        vgpu.so_res = so[0]; vgpu.so_x = so[1]; vgpu.so_y = so[2]; vgpu.so_w = so[3]; vgpu.so_h = so[4];
        vgpu.cur_on = con; memcpy(vgpu.cur_px, cur, sizeof vgpu.cur_px);
        vgpu.cur_x = (int32_t)cx; vgpu.cur_y = (int32_t)cy; vgpu.cur_hx = (int32_t)hx; vgpu.cur_hy = (int32_t)hy;
        display_mark_dirty(0, 0, (int)vgpu.disp_w, (int)vgpu.disp_h);
        UNLOCK();
    }
out:
    if (res) for (uint32_t i = 0; i < VGPU_MAX_RES; i++) { free(res[i].px); free(res[i].back); }
    free(res); free(cur); free(t);
    return ok;
}

/* ----------------------------------------------------------- virtio-fs
 * Only while no guest driver uses the share (snap_dev_check()): then the
 * transport is all there is. Loading resets each share's device, so a
 * driver that was active in this run starts over the way it would after a
 * device reset (the restored guest never had it active). */
static void snap_save_vfs(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu32(&b, (uint32_t)vfs_nshares);
    snap_section(out, SNAP_T_VFS, &b);
}
static int snap_load_vfs(SnapRd *r, int apply)
{
    uint32_t n;
    if (!snap_gu32(r, &n)) return 0;
    if (n != (uint32_t)vfs_nshares) return snap_fail("the snapshot was taken with %u shared folder%s (-share), this machine has %d",
                                                     n, n == 1 ? "" : "s", vfs_nshares);
    if (!apply) return 1;
    LOCK();
    for (int i = 0; i < vfs_nshares; i++) if (vfs_shares[i] && vfs_shares[i]->v.status) vio_reset(&vfs_shares[i]->v);
    UNLOCK();
    return 1;
}

/* ----------------------------------------------------------------- TPM
 * The interface page, the PPI area, libtpms' volatile state (PCRs,
 * sessions, loaded objects), and a hash of the permanent state: libtpms
 * keeps that in the -tpm FILE (docs/ROADMAP.md Stage V "TPM"), so a
 * snapshot only fits while the file still holds what it held then. */
MAYBE_UNUSED static uint64_t snap_fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}
static void snap_save_tpm(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_tpm != 0));
#ifdef VSLOP_TPM
    if (g_tpm) {
        snap_pu64(&b, snap_fnv(tpm_perm, tpm_perm_n)); snap_pu32(&b, tpm_perm_n);
        snap_pbytes(&b, crb, sizeof crb);
        snap_pbytes(&b, tpm_ppi, sizeof tpm_ppi);
        unsigned char *vol = NULL; uint32_t vn = 0;
        if (tpm_running && TPMLIB_GetState(TPMLIB_STATE_VOLATILE, &vol, &vn) == TPM_SUCCESS) snap_pbytes(&b, vol, vn);
        else snap_pu32(&b, 0);
        free(vol);
    }
#endif
    snap_section(out, SNAP_T_TPM, &b);
}
static int snap_load_tpm(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_tpm != 0)) return snap_fail("the snapshot was taken %s -tpm; this machine is the other way", present ? "with" : "without");
    if (!present) return 1;
#ifdef VSLOP_TPM
    uint64_t h; uint32_t pn, vn;
    uint8_t c[sizeof crb], ppi[sizeof tpm_ppi];
    if (!snap_gu64(r, &h) || !snap_gu32(r, &pn) || !snap_gfixed(r, c, sizeof c) || !snap_gfixed(r, ppi, sizeof ppi) ||
        !snap_gu32(r, &vn) || vn > r->n - r->i) return 0;
    const uint8_t *vol = r->p + r->i;
    r->i += vn;
    if (h != snap_fnv(tpm_perm, tpm_perm_n) || pn != tpm_perm_n)
        return snap_fail("the TPM's state file (%s) has changed since the snapshot was taken: the snapshot's keys and "
                         "counters would not match it", g_tpm_path);
    if (!apply) return 1;
    memcpy(crb, c, sizeof crb);
    memcpy(tpm_ppi, ppi, sizeof tpm_ppi);
    if (tpm_running) TPMLIB_Terminate();
    if (vn && TPMLIB_SetState(TPMLIB_STATE_VOLATILE, vol, vn) != TPM_SUCCESS)
        fprintf(stderr, "vslop: snapshot: libtpms refused the TPM's volatile state; the TPM starts as after a reset\n");
    tpm_running = TPMLIB_MainInit() == TPM_SUCCESS;
    if (!tpm_running) fprintf(stderr, "vslop: snapshot: the TPM did not start again\n");
    return 1;
#else
    (void)apply;
    return 0;
#endif
}

/* ------------------------------------------- UEFI variable store (-bios-vars)
 * The flash chip's bytes and its command state. A load rolls the store
 * back with the rest of the machine and marks it unsaved, so -bios-vars
 * FILE follows a second later (the variables the snapshot's guest saw,
 * not newer ones it never knew). Without -bios-vars: just "absent". */
/* In dev_fw.h (included after this file; the flash state is its own). */
static void snap_save_fwvars(SnapBuf *out);
static int snap_load_fwvars(SnapRd *r, int apply);

/* ------------------------------------------------------ save-time check */
static int snap_dev_check(void)
{
    for (int i = 0; i < 2; i++)
        if (!snap_ata_idle(&ata_ch[i])) return snap_fail("an IDE command is in progress; pause again in a moment");
    if (ahci.pci)
        for (int i = 0; i < AHCI_PORTS; i++)
            if (ahci.p[i].ci || ahci.p[i].sact || !snap_ata_idle(&ahci.p[i].ch))
                return snap_fail("a SATA command is in progress; pause again in a moment");
    for (int i = 0; i < vfs_nshares; i++)
        if (vfs_shares[i] && vfs_shares[i]->v.status)
            return snap_fail("shared folder %s is in use by the guest (virtio-fs keeps open host files, which a snapshot "
                             "cannot hold): unmount it in the guest and unload its driver, or start without -share",
                             vfs_shares[i]->tag);
    /* virtio-net (2026-12-18) came after the snapshot sections: its queues
     * would come back as this machine's, not the snapshot's */
    if (vn.v.pci && vn.v.status)
        return snap_fail("the virtio-net card is in use and snapshots do not save it yet: start with -net user (e1000e) "
                         "to take snapshots");
    return 1;
}

static void snap_dev_save_all(SnapBuf *b)
{
    snap_save_ioapic(b); snap_save_pm(b); snap_save_fwcfg(b); snap_save_bios(b); snap_save_vga(b);
    snap_save_disks(b); snap_save_ata(b); snap_save_ahci(b); snap_save_xhci(b); snap_save_e1k(b);
    snap_save_vgpu(b); snap_save_vfs(b); snap_save_tpm(b); snap_save_fwvars(b);
    snap_save_pci(b);
}
/* After every section applied: what depends on several of them. */
static void snap_dev_finish(void)
{
    snap_pci_finish();
    if (snap_e1k_dropped) {
        LOCK();
        net_backend_reset();
        UNLOCK();
        fprintf(stderr, "vslop: snapshot loaded: the guest's network connections were closed (they cannot be saved)\n");
        snap_e1k_dropped = 0;
    }
    int w = 0, h = 0;
    display_size(&w, &h);
    LOCK();
    display_mark_dirty(0, 0, w > 0 ? w : 4096, h > 0 ? h : 4096);
    UNLOCK();
}
