/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslop_snap_dev.c - see vslop_snap_dev.h. */
#include "disk/drives.h"
#include "core/vslop_snap_dev.h"
#include "core/vslop_snap.h"   /* DSN0: snap_save_link() */
#include "bios/bios_video.h"
#include "bios/bios_mouse.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "dev/dev_hda.h"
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
#include "net/net_link.h"
#include "dev/dev_xhci.h"
#include "dev/usb_pass.h"
#include "dev/dev_virtiofs.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_net.h"
#include "dev/dev_virtio_serial.h"
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio_blk.h"
#include "dev/dev_nvme.h"
#include "dev/dev_virtio_rng.h"
#include "dev/dev_virtio_mem.h"
#include "ctl/agent.h"
#include "dev/dev_fw.h"
#include "dev/dev_cpuhp.h"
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
    vmem_settle();                     /* a memory request half done: finished, answered in guest RAM */
    if (g_vga_virtio) vgpu_settle();   /* queued 3D work run, its fenced answers in guest RAM before it is saved */
    for (int i = 0; i < 2; i++)
        if (!snap_ata_idle(&ata_ch[i])) return snap_fail("an IDE command is in progress; pause again in a moment");
    if (ahci.pci)
        for (int i = 0; i < AHCI_PORTS; i++)
            if (ahci.p[i].ci || ahci.p[i].sact || ahci.flushing[i] || !snap_ata_idle(&ahci.p[i].ch))
                return snap_fail("a SATA command is in progress; pause again in a moment");
    {   /* shared folders in use are saved (0.4.3); an open file deleted on the host cannot be reopened */
        char why[300];
        if (!vfs_snap_ok(why, sizeof why)) return snap_fail("%s", why);
    }
    const char *why;
    if (g_vser && agent_busy(&why)) return snap_fail("%s; pause again when it has finished", why);
    if (vblk_busy(&why)) return snap_fail("%s; pause again in a moment", why);
    if (nvme_busy(&why)) return snap_fail("%s; pause again in a moment", why);
    return snap_dev_lasting();
}
/* The refusals that last while the guest runs on (snapshot check): not a
 * command in flight, but what the machine holds - host USB devices, the
 * guest's 3D state. 1 = none; else snap_err says what to do. */
int snap_dev_lasting(void)
{
    if (usb_pass_attached())
        return snap_fail("%d host USB device(s) attached (-usbdev): a real device's state cannot be saved; "
                         "detach them first (usb detach BUSID)", usb_pass_attached());
    char why[400];
    if (!vgpu_snap_ok(why, sizeof why)) return snap_fail("%s", why);
    return 1;
}

/* Load and save time, BEFORE the machine lock is taken for the apply pass
 * or the save: a device with a host thread (the AHCI, virtio-blk and NVMe
 * workers) must be idle (a save writes the RAM after letting go of the
 * lock: nothing may change it meanwhile), or applying the
 * snapshot would drop its in-flight command (gen++) and the guest's command
 * would never complete - it errors only after the SCSI timeout (seen in CI:
 * "I/O error ... cmd_age=30s" right after a snapshot load). The vCPUs are
 * parked, so once idle they stay idle until resume. Call WITHOUT the lock;
 * 1 = quiesced, else why says so. */
volatile int g_snap_quiesce_calls;   /* test hook: snap_dev_quiesce() ran */
int snap_dev_quiesce(char *why, size_t whyn)
{
    g_snap_quiesce_calls++;
    if (ahci.pci && !ahci_quiesce()) {
        snprintf(why, whyn, "a SATA command is still running on the AHCI worker thread; try again in a moment");
        return 0;
    }
    if (!vblk_quiesce()) {
        snprintf(why, whyn, "virtio-blk requests are still running on the disk's worker thread; try again in a moment");
        return 0;
    }
    if (!nvme_quiesce()) {
        snprintf(why, whyn, "NVMe commands are still running on the disk's worker thread; try again in a moment");
        return 0;
    }
    return 1;
}

/* The device sections, in the order a snapshot holds them (and a load
 * applies them: PCI last, after the devices whose BARs it maps). A device
 * whose section came after SNAP_VERSION 5's set is optional: `needed`
 * says, for a snapshot without it, why this machine cannot take that
 * snapshot (NULL: it can). */
static const char *need_vser(void) { return g_vser ? "the snapshot was taken without the agent's port; this machine has it (on by default since 2026-12-19: -agent off)" : NULL; }
static const char *need_vin(void) { return g_vinput ? "the snapshot was taken without -virtio-input; this machine has it" : NULL; }
static const char *need_vblk(void)
{
    return vb.v.pci && vb.disk ? "the snapshot was taken without -hd-bus virtio; this machine has it" : NULL;
}
static const char *need_nothing(void) { return NULL; }
static const char *need_hda(void) { return g_audio ? "the snapshot was taken without -audio; this machine has it" : NULL; }
const SnapSect snap_sects[] = {
    { SNAP_T_IOA,  snap_save_ioapic, snap_load_ioapic, NULL },
    { SNAP_T_PM,   snap_save_pm,     snap_load_pm,     NULL },
    { SNAP_T_FWC,  snap_save_fwcfg,  snap_load_fwcfg,  NULL },
    { SNAP_T_BIOS, snap_save_bios,   snap_load_bios,   NULL },
    { SNAP_T_VGA,  snap_save_vga,    snap_load_vga,    NULL },
    { SNAP_T_DISK, snap_save_disks,  snap_load_disks,  NULL },
    { SNAP_T_ATA,  snap_save_ata,    snap_load_ata,    NULL },
    { SNAP_T_AHCI, snap_save_ahci,   snap_load_ahci,   NULL },
    { SNAP_T_XHCI, snap_save_xhci,   snap_load_xhci,   NULL },
    { SNAP_T_E1K,  snap_save_e1k,    snap_load_e1k,    NULL },
    { SNAP_T_VGPU, snap_save_vgpu,   snap_load_vgpu,   NULL },
    { SNAP_T_VGP1, snap_save_none,   snap_load_vgpu1,  need_nothing },   /* since 0.6: VGP0 with 3D state, in its place */
    { SNAP_T_VFS,  snap_save_vfs,    snap_load_vfs,    NULL },
    { SNAP_T_TPM,  snap_save_tpm,    snap_load_tpm,    NULL },
    { SNAP_T_TPM1, snap_save_none,   snap_load_tpm1,   need_nothing },   /* since 2026-12-27: TPM0 with the permanent state, in its place */
    { SNAP_T_FWV,  snap_save_fwvars, snap_load_fwvars, NULL },
    { SNAP_T_VSER, snap_save_vser,   snap_load_vser,   need_vser },   /* since 2026-12-18 */
    { SNAP_T_VIN,  snap_save_vin,    snap_load_vin,    need_vin },    /* since 2026-12-19 */
    { SNAP_T_VBLK, snap_save_vblk,   snap_load_vblk,   need_vblk },   /* since 2026-12-19 */
    { SNAP_T_HDA,  snap_save_hda,    snap_load_hda,    need_hda },    /* since 2026-12-19 */
    { SNAP_T_VNET, snap_save_vnet,   snap_load_vnet,   snap_vnet_needed },   /* since 0.3 */
    { SNAP_T_DRV,  snap_save_drives, snap_load_drives, snap_drives_needed }, /* since 0.3 */
    { SNAP_T_VBX,  snap_save_vblkx,  snap_load_vblkx,  snap_vblkx_needed },  /* since 0.3 */
    { SNAP_T_DSN,  snap_save_link,   snap_load_link,   snap_link_needed },   /* since 0.3: live snapshots */
    { SNAP_T_VRNG, snap_save_vrng,   snap_load_vrng,   snap_vrng_needed },   /* since 0.4 */
    { SNAP_T_NVME, snap_save_nvme,   snap_load_nvme,   snap_nvme_needed },   /* since 0.6 */
    { SNAP_T_CPUHP, snap_save_cpuhp, snap_load_cpuhp,  snap_cpuhp_needed },  /* since 0.7: only with -max-cpus */
    { SNAP_T_VGPM, snap_save_vgpm,   snap_load_vgpm,   need_nothing },   /* since 0.7: -monitors 2-4; after VGP0/VGP1 */
    { SNAP_T_NLNK, snap_save_nlink,  snap_load_nlink,  need_nothing },       /* since 0.7: a cable out (after VNT0) */
    { SNAP_T_VMEM, snap_save_vmem,   snap_load_vmem,   snap_vmem_needed },   /* since 0.7: after VGPU, whose old pointers hold blocks */
    { SNAP_T_PCI,  snap_save_pci,    snap_load_pci,    NULL },
};
const int snap_nsects = (int)(sizeof snap_sects / sizeof snap_sects[0]);
typedef char snap_sects_fit_a_mask[sizeof snap_sects / sizeof snap_sects[0] <= 32 ? 1 : -1];

int snap_sect_find(uint32_t tag)
{
    for (int k = 0; k < snap_nsects; k++)
        if (snap_sects[k].tag == tag) return k;
    return -1;
}

void snap_dev_save_all(SnapBuf *b)
{
    for (int k = 0; k < snap_nsects; k++) snap_sects[k].save(b);
}

static uint32_t snap_dev_seen;   /* the last load's device sections (snap_dev_finish()) */
int snap_net_dropped;
int snap_dev_complete(uint32_t seen, int optional)
{
    static const struct { uint32_t newer, older; const char *what; } in_place[] = {   /* a newer section stands for an older one */
        { SNAP_T_VGP1, SNAP_T_VGPU, "the virtio GPU's" },
        { SNAP_T_TPM1, SNAP_T_TPM,  "the TPM's" },
    };
    for (size_t i = 0; i < sizeof in_place / sizeof in_place[0]; i++) {
        int k0 = snap_sect_find(in_place[i].older), k1 = snap_sect_find(in_place[i].newer);
        if (k0 < 0 || k1 < 0 || !(seen >> k1 & 1)) continue;
        if (seen >> k0 & 1) return snap_fail("the snapshot has %s state twice: it is damaged", in_place[i].what);
        seen |= 1u << k0;
    }
    snap_dev_seen = seen;
    int kr = snap_sect_find(SNAP_T_VRNG);   /* its section and its PCI function come together */
    if (optional && kr >= 0 && (seen >> kr & 1) && snap_vrng_had_state() && snap_pci_absent(VRNG_SLOT))
        return snap_fail("the snapshot has virtio-rng's state but not its PCI function: it is damaged");
    int km = snap_sect_find(SNAP_T_VMEM);
    if (optional && km >= 0 && (seen >> km & 1) && snap_vmem_had_state() && snap_pci_absent(VMEM_SLOT))
        return snap_fail("the snapshot has virtio-mem's state but not its PCI function: it is damaged");
    for (int k = 0; k < snap_nsects; k++) {
        if ((seen >> k & 1) || !snap_sects[k].needed != !optional) continue;   /* seen, or the other kind */
        if (!optional) return snap_fail_missing();
        const char *why = snap_sects[k].needed();
        if (why) return snap_fail("%s", why);
    }
    return 1;
}
/* After every section applied: what depends on several of them. */
void snap_dev_finish(void)
{
    snap_pci_finish();
    int kr = snap_sect_find(SNAP_T_VRNG);
    if (kr >= 0 && (!(snap_dev_seen >> kr & 1) || !snap_vrng_had_state())) snap_vrng_absent();   /* an older vslop's snapshot */
    int kl = snap_sect_find(SNAP_T_NLNK);
    if (kl >= 0 && !(snap_dev_seen >> kl & 1)) nlink_absent();   /* every cable in: an older vslop's, or none was out */
    int km = snap_sect_find(SNAP_T_VMEM);
    if (km >= 0 && !(snap_dev_seen >> km & 1)) snap_vmem_absent();   /* taken without -mem-max */
    if (snap_net_dropped) {   /* every card's NAT (-nic) */
        LOCK();
        for (int i = 0; i < net_ncards(); i++) { net_select(i); net_backend_reset(); }
        net_select(0);
        UNLOCK();
        fprintf(stderr, "vslop: snapshot loaded: the guest's network connections were closed (they cannot be saved)\n");
        snap_net_dropped = 0;
    }
    int w = 0, h = 0;
    display_size(&w, &h);
    LOCK();
    display_mark_dirty(0, 0, w > 0 ? w : 4096, h > 0 ? h : 4096);
    UNLOCK();
}
