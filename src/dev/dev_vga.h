/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_vga.h - framebuffer display: the bochs/QEMU "standard VGA".
 *
 * Included by vslop_core.h. PCI function 00:02.0, 1234:1111, class 0300
 * (VGA-compatible display), revision 2, as QEMU's "-vga std" presents it, so
 * stock drivers bind: OVMF's QemuVideoDxe (a UEFI GOP, which Windows' Basic
 * Display Adapter and Linux's efifb/simpledrm then use) and Linux's
 * bochs-drm.
 *
 *   BAR0  16 MB linear framebuffer, prefetchable. Host memory mapped into the
 *         guest as RAM (hv_map_ram()), so drawing costs no exits; it moves
 *         when the guest moves the BAR.
 *   BAR2  4 KB of registers:
 *           000h-3FFh  EDID (none: reads 0, drivers fall back to their modes)
 *           400h-41Fh  the VGA ports 3C0h-3DFh
 *           500h-515h  the bochs VBE "DISPI" registers, 16 bits each
 *           600h-607h  QEMU extension: its size (8), framebuffer byte order
 *
 * The DISPI registers are also at ports 1CEh (index) and 1CFh (data). With
 * DISPI enabled the display shows the framebuffer (vga_fb_render()); without
 * it, the text screen at B8000h or mode 13h at A0000h as before (those are
 * ordinary guest RAM, unchanged by this module). Not implemented: the banked
 * window at A0000h (BANK is stored but A0000h stays RAM; the linear
 * framebuffer is what drivers use), 4 bpp planar modes, and the VGA's own
 * registers beyond storing them (the DAC palette at 3C8h/3C9h is real: 8 bpp
 * modes use it).
 *
 * With -vga virtio, dev_virtio_gpu.h turns this same function into QEMU's
 * "virtio-vga" (1AF4:1050, class 0300) through vga_pci_hook/vga_cfg_hook:
 * everything above stays (firmware and text mode use it), and the virtio
 * GPU's registers are added in BAR4.
 */
#ifndef VSLOP_DEV_DEV_VGA_H
#define VSLOP_DEV_DEV_VGA_H
#include "core/base.h"
#include "dev/dev_pci.h"
#include "core/snap_fmt.h"
#define VGA_FB_SIZE   (16u << 20)
#define VGA_MMIO_SIZE 0x1000u
#define VGA_MAP_ID    0            /* hv_map_ram() mapping number */

enum { DISPI_ID, DISPI_XRES, DISPI_YRES, DISPI_BPP, DISPI_ENABLE, DISPI_BANK, DISPI_VIRT_WIDTH,
       DISPI_VIRT_HEIGHT, DISPI_X_OFFSET, DISPI_Y_OFFSET, DISPI_VIDEO_MEMORY_64K, DISPI_NREGS };
#define DISPI_ENABLED    0x01
#define DISPI_LFB        0x40
struct vga_state {
    PciFn *pci;
    uint8_t *fb;                
    uint64_t fb_at;             
    int mmio;                   
    uint16_t idx, reg[DISPI_NREGS];
    uint8_t seq_idx, seq[8], gr_idx, gr[16], ar_idx, ar_data, ar[32], misc;
    uint8_t ar_set;             
    uint8_t dac_w, dac_r, dac_c, pel_mask;
};
extern struct vga_state vga;
extern void (*vga_pci_hook)(PciFn *f);
extern void (*vga_cfg_hook)(PciFn *f);
void vga_register(void);
int vga_fb_mode(int *w, int *h);
int vga_fb_span(uint64_t *gpa, uint64_t *off, uint32_t *line, int *h, uint32_t *sig);
void vga_fb_render(uint32_t *out, int w, int h);
uint8_t *img_encode(const uint32_t *px, int w, int h, int ppm, size_t *n);
void snap_save_vga(SnapBuf *out);
int snap_load_vga(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_VGA_H */
