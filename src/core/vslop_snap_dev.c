/* SPDX-License-Identifier: GPL-2.0-or-later */
/* vslop_snap_dev.c - see vslop_snap_dev.h. */
#include "core/vslop_snap_dev.h"
#include "bios/bios_video.h"
#include "bios/bios_mouse.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "dev/dev_ata.h"
#include "dev/dev_ahci.h"
#include "dev/dev_pm.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_tpm.h"
#include "dev/dev_fwcfg.h"
#include "dev/dev_vga.h"
#include "dev/dev_display.h"
#include "dev/dev_e1000e.h"
#include "net/net_user.h"
#include "dev/dev_xhci.h"
#include "dev/dev_virtiofs.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_net.h"
#include "dev/dev_virtio_serial.h"
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio_blk.h"
#include "ctl/agent.h"
#include "dev/dev_fw.h"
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
int snap_load_bios(SnapRd *r, int apply)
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

/* ------------------------------------------------------ save-time check */
int snap_dev_check(void)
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
    const char *why;
    if (g_vser && agent_busy(&why)) return snap_fail("%s; pause again when it has finished", why);
    if (vblk_busy(&why)) return snap_fail("%s; pause again in a moment", why);
    return 1;
}

void snap_dev_save_all(SnapBuf *b)
{
    snap_save_ioapic(b); snap_save_pm(b); snap_save_fwcfg(b); snap_save_bios(b); snap_save_vga(b);
    snap_save_disks(b); snap_save_ata(b); snap_save_ahci(b); snap_save_xhci(b); snap_save_e1k(b);
    snap_save_vgpu(b); snap_save_vfs(b); snap_save_tpm(b); snap_save_fwvars(b); snap_save_vser(b); snap_save_vin(b);
    snap_save_vblk(b);
    snap_save_pci(b);
}
/* After every section applied: what depends on several of them. */
void snap_dev_finish(void)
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
