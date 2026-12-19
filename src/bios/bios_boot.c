/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bios_boot.c - see bios_boot.h. */
#include "bios/bios_boot.h"
#include "core/guest_mem.h"
#include "dev/cmos.h"
#include "bios/bios_video.h"
#include "bios/bios_disk.h"
/* ------------------------------------------------------------------ boot */
/* Equipment word (BDA 40:10, also what INT 11h returns) and the CMOS bytes
 * that describe the same hardware. Called again when El Torito floppy
 * emulation makes a floppy drive appear. */
/* Bit 2: a PS/2 pointing device (INT 15h/C2 below). DOS mouse drivers such
 * as CuteMouse check it before they try the BIOS interface: without it,
 * "device not found" (FreeDOS on WHP, 2026-12-17). Not a CMOS bit. */
uint16_t equip_word(void) { return (uint16_t)((fd.present ? 1 : 0) | 2 | 4 | 0x20); }
void equip_update(void)
{
    wr16(0x410, equip_word());
    cmos[0x10] = fd.present ? (uint8_t)(fd.type << 4) : 0;  /* drive A type, none for B */
    cmos[0x14] = (uint8_t)(equip_word() & ~4);
    uint16_t sum = 0;
    for (int i = 0x10; i <= 0x2D; i++) sum = (uint16_t)(sum + cmos[i]);
    cmos[0x2E] = H8(sum); cmos[0x2F] = L8(sum);
}

static void guest_start(Regs *r, uint16_t cs, uint16_t ip, uint8_t dl)
{
    r->rax = r->rbx = r->rcx = r->rbp = r->rsi = r->rdi = 0;
    r->rdx = dl; r->rsp = 0x7C00; r->rip = ip; r->rfl = 0x202;
    set_seg(&r->cs, cs); set_seg(&r->es, 0); set_seg(&r->ss, 0); set_seg(&r->ds, 0);
}
void guest_halt(Regs *r)
{
    set_seg(&r->cs, 0xF000); r->rip = 0x0A10; r->rfl = 0x2;  /* cli; hlt; jmp */
}
static int boot_sector(Disk *d, int drive, Regs *r, int check)
{
    uint8_t *b = gpa_fixed(0x7C00, 512);
    if (!disk_rw(d, 0, 1, b, 0)) return 0;
    if (check && (b[510] != 0x55 || b[511] != 0xAA)) return 0;
    guest_start(r, 0, 0x7C00, (uint8_t)drive);
    return 1;
}
static int boot_cd(Regs *r)
{
    static uint8_t s[2048];
    if (!cd.present || !disk_rw(&cd, 17, 1, s, 0)) return 0;
    if (s[0] != 0 || memcmp(s + 1, "CD001", 5) || memcmp(s + 7, "EL TORITO SPECIFICATION", 23)) return 0;
    uint32_t cat; memcpy(&cat, s + 0x47, 4);
    if (!disk_rw(&cd, cat, 1, s, 0)) return 0;
    if (s[0] != 1 || s[0x1E] != 0x55 || s[0x1F] != 0xAA || s[0x20] != 0x88) return 0;
    int media = s[0x21] & 0xF;
    uint16_t seg, cnt; uint32_t rba;
    memcpy(&seg, s + 0x22, 2); memcpy(&cnt, s + 0x26, 2); memcpy(&rba, s + 0x28, 4);
    if (!seg) seg = 0x7C0;
    et_valid = 1; et_media = media; et_seg = seg; et_cnt = cnt; et_rba = rba;
    if (media == 0) {
        if (!cnt) cnt = 1;
        uint32_t bytes = (uint32_t)cnt * 512, secs = (bytes + 2047) / 2048;
        uint8_t *tmp = (uint8_t *)malloc((size_t)secs * 2048);
        uint8_t *g = gpa_low((uint32_t)seg << 4, bytes);
        if (!tmp || !g || !disk_rw(&cd, rba, secs, tmp, 0)) { free(tmp); return 0; }
        memcpy(g, tmp, bytes);
        free(tmp);
        guest_start(r, seg, 0, 0xE0);
        return 1;
    }
    if (media >= 1 && media <= 3) {
        fd = cd; fd.off = cd.off + (uint64_t)rba * 2048; fd.ssz = 512;
        fd.nsec = media == 1 ? 2400 : media == 2 ? 2880 : 5760;
        fd_geom(&fd);
        equip_update();
        return boot_sector(&fd, 0, r, 0);
    }
    return 0;
}
void do_boot(Regs *r)
{
    for (const char *o = boot_order; *o; o++) {
        if (*o == 'c' && hd.present && boot_sector(&hd, 0x80, r, 1)) return;
        if (*o == 'a' && fd.present && boot_sector(&fd, 0x00, r, 1)) return;
        if (*o == 'd' && boot_cd(r)) return;
    }
    tty_str("No bootable device.\r\n");
    guest_halt(r);
}
