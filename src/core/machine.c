/* SPDX-License-Identifier: GPL-3.0-or-later */
/* machine.c - see machine.h. */
#include "core/machine.h"
#include "core/vm_crash.h"
#include "core/options.h"
#include "core/profile.h"
#include "disk/disk_guard.h"
#include "disk/disk_vdi.h"
#include "disk/drives.h"
#include "core/guest_mem.h"
#include "core/doorbell.h"
#include "core/exit_stats.h"
#include "core/boot_trace.h"
#include "core/bus.h"
#include "dev/pic_pit.h"
#include "dev/cmos.h"
#include "dev/i8042.h"
#include "core/kbd_layout.h"
#include "dev/uart.h"
#include "bios/bios_video.h"
#include "bios/bios_kbd.h"
#include "bios/bios_mouse.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "dev/dev_hda.h"
#include "dev/dev_ata.h"
#include "dev/dev_ahci.h"
#include "dev/dev_pm.h"
#include "dev/dev_cpuhp.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_tpm.h"
#include "dev/dev_acpi.h"
#include "dev/dev_smbios.h"
#include "dev/dev_fwcfg.h"
#include "dev/dev_vga.h"
#include "dev/dev_e1000e.h"
#include "net/net_user.h"
#include "dev/dev_xhci.h"
#include "dev/dev_virtiofs.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_net.h"
#include "dev/dev_virtio_serial.h"
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio_rng.h"
#include "dev/dev_virtio_mem.h"
#include "dev/dev_virtio_blk.h"
#include "dev/dev_nvme.h"
#include "bios/bios_boot.h"
#include "dev/dev_fw.h"
#include "core/linux_boot.h"
#include "dev/fseg_layout.h"
void machine_open_disks(void)
{
    const VmOpts *o = &vm_opts;
    if (o->hda) { if (!disk_open(&hd, o->hda, 1, 512)) die("cannot open %s", o->hda); hd_geom(&hd); }
    if (o->fda) { if (!disk_open(&fd_user, o->fda, 1, 512)) die("cannot open %s", o->fda); fd_geom(&fd_user); }
    if (o->cdrom) { if (!disk_open(&cd, o->cdrom, 0, 2048)) die("cannot open %s", o->cdrom); }
    if (o->tools_iso && !disk_open(&tools_cd, o->tools_iso, 0, 2048))
        die("cannot open the guest tools disc %s (build it with tools/make_guest_tools.py, or give -guest-tools FILE)", o->tools_iso);
    drives_open();        /* -drive (disk/drives.h): after -hda and -cdrom, which it does not replace */
    cd.drive = cd.present; tools_cd.drive = tools_cd.present;   /* the CD drives; their discs may change (cd_media_swap()) */
    drives_cd_auto();     /* -cd-drive on: an empty one when there is none */
    disk_guard_start();   /* -disk-reserve: a note if a drive is already below it */
    if (vdi_snapshot && !vdi_snapshot_used) die("-vbox-snapshot needs the VM's .vbox file as the disk (-hda MyVM.vbox)");
    /* the default TPM: UEFI firmware and a hard disk, no -tpm (-profile
     * secure: only with -tpm, the TPM is an emulated device) */
    if (o->bios && o->hda && !g_profile_secure)
        tpm_default(o->hda, vdi_snapshot ? "-vbox-snapshot: the disk's writes stay in memory, so would the TPM's"
                            : hd.ro ? "the disk is opened read-only" : NULL);
}

/* ------------------------------------------------------- device table */
/* Every device of the machine, one row each: what registers it, what puts
 * it back to its power-on state, what it does on every pass of CPU 0's
 * loop (machine_poll()) and what it writes at exit (machine_save_state()).
 * Each column runs in the table's order, so the order matters: a device
 * registers after what it builds on (the VGA before PCI makes the
 * functions), resets in this order (before the platform's vm_create()),
 * and polls in this order. A row may fill only some columns (poll-only
 * rows sit where their poll must run). Options decide inside each
 * register function whether the device exists (-net, -tpm, -share...);
 * snapshots have their own table (snap_sects[], src/core/vslop_snap_dev.c). */
typedef struct MachDev {
    const char *name;
    void (*reg)(void);     /* legacy_devices_register() */
    void (*reset)(void);   /* machine_reset() */
    void (*poll)(void);    /* machine_poll(), under the device lock */
    void (*save)(void);    /* machine_save_state(): files beside the disk */
} MachDev;

static void pics_register(void) { pic_register(&pic_m, 0x20); pic_register(&pic_s, 0xA0); }
static void pics_reset(void) { pic_reset(&pic_m); pic_reset(&pic_s); }
static void pit_reset(void) { pit_irq_at = 0; }
static void rtc_poll_due(void) { if (rtc_irq_at && host_ns() >= rtc_irq_at) rtc_poll(); }
static void xhci_register_opt(void) { if (g_usb) xhci_register(); }   /* -usb: xHCI controller with a USB tablet and keyboard */

static const MachDev machine_devs[] = {
    /* name           register               reset          poll           save */
    { "pic",          pics_register,         pics_reset,    NULL,          NULL },
    { "pit",          pit_init,              pit_reset,     pit_poll,      NULL },
    { "pm",           NULL,                  NULL,          pm_poll,       NULL },   /* its ports appear when the guest (or firmware) sets PMBA */
    { "port61",       port61_init,           NULL,          NULL,          NULL },
    { "cmos",         cmos_register,         NULL,          rtc_poll_due,  NULL },
    { "i8042",        i8042_register,        i8042_reset,   NULL,          NULL },
    { "com1",         com1_register,         NULL,          com_irq,       NULL },
    { "i8042 queue",  NULL,                  NULL,          i8042_fill,    NULL },
    { "bios mouse",   NULL,                  NULL,          mouse_poll,    NULL },
    { "vga",          vga_register,          NULL,          NULL,          NULL },   /* PCI 00:02.0, before pci_register() creates the functions */
    { "virtio-gpu",   virtio_gpu_register,   NULL,          vgpu_poll,     NULL },   /* -vga virtio: the same function as virtio-vga */
    { "pci",          pci_register,          pci_reset,     NULL,          NULL },
    { "ata",          ata_register,          ata_reset,     NULL,          NULL },
    { "ahci",         ahci_register,         NULL,          NULL,          NULL },
    { "crtc",         crtc_register,         crtc_reset,    NULL,          NULL },
    { "ioapic",       ioapic_register,       ioapic_reset,  NULL,          NULL },
    { "fw_cfg",       fwcfg_register,        NULL,          NULL,          NULL },   /* only with -bios */
    { "e1000e",       e1k_register,          NULL,          NULL,          NULL },   /* only with -net user,model=e1000e */
    { "virtio-net",   virtio_net_register,   NULL,          NULL,          NULL },   /* -net user: in the e1000e's place */
    { "nat",          NULL,                  NULL,          net_poll,      NULL },   /* behind either card */
    { "xhci",         xhci_register_opt,     NULL,          xhci_poll,     NULL },
    { "tpm",          tpm_register,          tpm_reset,     NULL,          NULL },   /* only with -tpm; reset = a TPM power cycle */
    { "virtio-fs",    virtiofs_register,     NULL,          vfs_poll,      NULL },   /* one device per -share */
    { "virtio-serial",virtio_serial_register,NULL,          vser_poll,     NULL },   /* -agent: the guest agent's port */
    { "virtio-input", virtio_input_register, NULL,          vin_poll,      NULL },   /* -virtio-input: keyboard and tablet */
    { "virtio-blk",   virtio_blk_register,   NULL,          vblk_poll,     vblk_exit_wait },   /* -hd-bus virtio: -hda on virtio-blk */
    { "nvme",         nvme_register,         NULL,          nvme_poll,     nvme_exit_wait },   /* -hd-bus nvme: -hda on NVMe at 00:10.0 */
    { "virtio-rng",   virtio_rng_register,   NULL,          vrng_poll,     NULL },   /* -rng (on by default): entropy at 00:18.0 */
    { "virtio-mem",   virtio_mem_register,   NULL,          vmem_poll,     NULL },   /* -mem-max: memory added while running, at 00:1C.0 */
    { "hda",          hda_register,          NULL,          hda_poll,      NULL },   /* -audio: HD Audio at 00:1B.0 */
    { "uefi vars",    NULL,                  NULL,          fw_vars_poll,  fw_vars_save },   /* -bios-vars (dev_fw.h) */
    { "tpm state",    NULL,                  NULL,          tpm_state_poll, tpm_state_save }, /* -tpm's file */
    { "cpu hot-plug", cpuhp_register,       cpuhp_reset,   cpuhp_poll,    NULL },   /* -max-cpus */
    { "doorbells",    NULL,                  NULL,          doorbell_poll, NULL },   /* after a snapshot load (doorbell.h) */
};
#define FOR_DEVS(d) for (const MachDev *d = machine_devs; d < machine_devs + sizeof machine_devs / sizeof machine_devs[0]; d++)

static int mq_post = -1;   /* the bus's quick-port slot for port 80h (no device claims it) */
void legacy_devices_register(void)
{
    debug_load();
    FOR_DEVS(d) if (d->reg) d->reg();
    if (mq_post < 0) mq_post = bus_quick_add(-1, 1);
    bus_quick_set(mq_post, 0x80);
}

/* machine.h. Port 80h: POST codes and the old "I/O delay" write, which no
 * device here takes (bus_out() would drop it); the ACPI PM timer. */
static int mq_off(void)
{
    static int s1, o1, s2, o2;
    return debug_on("noquickio", &s1, &o1) || debug_on("nofast", &s2, &o2);
}
int machine_quick_io(uint16_t port, int sz, int write, uint32_t *val)
{
    if (g_iotrace || mq_off()) return 0;   /* -iotrace: every access through bus_in()/bus_out(), logged */
    if (write) return port == 0x80 && bus_quick_port(mq_post) == 0x80;
    return pm_timer_quick(port, sz, val);
}

/* -------------------------------------------------------------- system */
static void int15(Regs *r)
{
    uint8_t ah = H8(r->rax), al = L8(r->rax);
    switch (ah) {
    case 0x24:
        if (al == 3) { SETW(r->rbx, 3); SETH(r->rax, 0); CF_CLR(r); }
        else if (al <= 2) { SETH(r->rax, 0); if (al == 2) SETL(r->rax, 1); CF_CLR(r); }
        else { SETH(r->rax, 1); CF_SET(r); }
        return;
    case 0x86: {   /* wait CX:DX microseconds: up to 71 minutes */
        /* SEC-006: never with the device lock held (the other CPUs, the
         * window and the control port would wait too), and in 10 ms steps
         * so that a reset or quit ends it. The BIOS runs on CPU 0's thread,
         * which holds the lock exactly once while it handles an exit. */
        uint32_t left = (((uint32_t)W16(r->rcx) << 16) | W16(r->rdx)) / 1000;
        if (plat_lock_depth != 1) {   /* (review D26) letting go once would not free the lock: do not wait */
            log_once(LOG_WARN, "INT 15h AH=86h with the device lock held %d times: not waiting", plat_lock_depth);
            CF_CLR(r); return;
        }
        UNLOCK();
        while (left && !g_quit && !g_reset) {
            uint32_t k = left < 10 ? left : 10;
            host_sleep_ms(k);
            left -= k;
        }
        LOCK();
        CF_CLR(r); return; }
    case 0x87: {
        uint32_t g = ((uint32_t)r->es.Selector << 4) + W16(r->rsi);
        if (!chk(g, 0x20)) { SETH(r->rax, 2); CF_SET(r); return; }
        uint32_t src = rd16(g + 0x12) | ((uint32_t)rd8(g + 0x14) << 16) | ((uint32_t)rd8(g + 0x17) << 24);
        uint32_t dst = rd16(g + 0x1A) | ((uint32_t)rd8(g + 0x1C) << 16) | ((uint32_t)rd8(g + 0x1F) << 24);
        uint32_t n = (uint32_t)W16(r->rcx) * 2;
        uint8_t *gs = gpa_low(src, n), *gd = gpa_low(dst, n);
        if (!gs || !gd) { SETH(r->rax, 2); CF_SET(r); return; }
        memmove(gd, gs, n);
        SETH(r->rax, 0); CF_CLR(r); return; }
    case 0x88: { uint32_t kb = ram_size / 1024 - 1024; SETW(r->rax, kb > 0x3C00 ? 0x3C00 : kb);
        CF_CLR(r); return; }
    case 0xC2:
        switch (al) {
        case 0: m_en = (H8(r->rbx) == 1); okr(r); return;
        case 1: m_en = 0; SETH(r->rbx, 0); SETL(r->rbx, 0xAA); okr(r); return;
        case 2: case 3: case 5: okr(r); return;
        case 4: SETH(r->rbx, 0); okr(r); return;
        case 6: if (H8(r->rbx) == 0) { SETL(r->rbx, m_en ? 0x20 : 0); SETL(r->rcx, 2); SETL(r->rdx, 100); }
            okr(r); return;
        case 7: mh_seg = r->es.Selector; mh_off = W16(r->rbx); okr(r); return;
        default: fail(r, 1); return;
        }
    case 0xE8:
        if (W16(r->rax) == 0xE820) {
            if ((uint32_t)r->rdx != 0x534D4150 || W16(r->rcx) < 20) { SETH(r->rax, 0x86); CF_SET(r); return; }
            static const uint64_t tab[4][3] = {
                {0, 0x9FC00, 1}, {0x9FC00, 0x60400, 2}, {0x100000, 0, 1}, {RAM_HIGH_BASE, 0, 1} };
            uint32_t i = (uint32_t)r->rbx, last = ram_high ? 3 : 2;
            if (i > last) { SETH(r->rax, 0x86); CF_SET(r); return; }
            uint64_t e[3] = { tab[i][0], tab[i][1], tab[i][2] };
            if (i == 2) e[1] = ram_size - 0x100000;
            if (i == 3) e[1] = ram_high;
            uint32_t a = ((uint32_t)r->es.Selector << 4) + W16(r->rdi);
            uint8_t *g = gpa_low(a, 20);
            if (!g) { SETH(r->rax, 0x86); CF_SET(r); return; }
            memcpy(g, &e[0], 8); memcpy(g + 8, &e[1], 8);
            uint32_t ty = (uint32_t)e[2]; memcpy(g + 16, &ty, 4);
            r->rax = 0x534D4150; r->rcx = 20; r->rbx = (i == last) ? 0 : i + 1;
            CF_CLR(r);
            return;
        }
        if (W16(r->rax) == 0xE801) {
            uint32_t lo = ram_size > (16u << 20) ? 0x3C00 : (ram_size / 1024 - 1024);
            uint32_t hi = ram_size > (16u << 20) ? (ram_size - (16u << 20)) / 65536 : 0;
            SETW(r->rax, lo); SETW(r->rcx, lo); SETW(r->rbx, hi); SETW(r->rdx, hi);
            CF_CLR(r);
            return;
        }
        /* fallthrough */
    default: SETH(r->rax, 0x86); CF_SET(r); return;
    }
}

static void int1a(Regs *r)
{
    HostTime t;
    switch (H8(r->rax)) {
    case 0x00: { uint32_t k = rd32(0x46C);
        SETW(r->rcx, k >> 16); SETW(r->rdx, k); SETL(r->rax, rd8(0x470)); wr8(0x470, 0); break; }
    case 0x01: wr32(0x46C, ((uint32_t)W16(r->rcx) << 16) | W16(r->rdx)); SETH(r->rax, 0); break;
    case 0x02: host_time(&t);
        SETH(r->rcx, bcd(t.hour)); SETL(r->rcx, bcd(t.min));
        SETH(r->rdx, bcd(t.sec)); SETL(r->rdx, 0); CF_CLR(r); break;
    case 0x04: host_time(&t);
        SETH(r->rcx, bcd(t.year / 100)); SETL(r->rcx, bcd(t.year % 100));
        SETH(r->rdx, bcd(t.month)); SETL(r->rdx, bcd(t.day)); CF_CLR(r); break;
    default: break;
    }
}

static void int08(Regs *r)
{
    pic_eoi(0);
    uint32_t t = rd32(0x46C) + 1;
    if (t >= 0x1800B0) { t = 0; wr8(0x470, 1); }
    wr32(0x46C, t);
    if (rd32(0x1C * 4) != (((uint32_t)0xF000 << 16) | (0x100 + 0x1C * 8)))
        guest_int(r, 0x1C, 0x100 + 8 * 8 + 2);
}
void machine_poll(void)
{
    if (!xs_on()) { FOR_DEVS(d) if (d->poll) d->poll(); return; }
    FOR_DEVS(d) if (d->poll) {   /* VSLOP_DEBUG=exits: each device's poll timed */
        uint64_t t0 = host_ns();
        d->poll();
        xs_poll_add((int)(d - machine_devs), d->name, t0);
    }
}
/* At every point a platform's main loop can end: what the guest keeps in
 * files beside its disk (UEFI variables, TPM state), written if behind. */
void machine_save_state(void)
{
    FOR_DEVS(d) if (d->save) d->save();
}

static int bios_call(Regs *r, int vec)
{
    switch (vec) {
    case 0x08: int08(r); break;
    case 0x09: int09(); break;
    case 0x10: int10(r); break;
    case 0x11: SETW(r->rax, equip_word()); break;
    case 0x12: SETW(r->rax, 639); break;
    case 0x13: int13(r); break;
    case 0x15: int15(r); break;
    case 0x16: return int16(r);
    case 0x18: tty_str("No bootable device.\r\n"); guest_halt(r); break;
    case 0x19: ATOM_XCHG(&g_reset, 1); break;
    case 0x1A: int1a(r); break;
    case 0x74: int74(r); break;
    case 0x00: case 0x06: case 0x0D: {
        /* Nothing here raises these as IRQs, so the guest hit a CPU exception
         * (#DE, #UD, #GP) that it hasn't hooked. The stub's IRET returns to
         * the faulting instruction, so the guest would spin forever with no
         * sign of why - say so instead of failing silently. */
        static int warned[256];
        if (warned[vec]++ < 3) {
            uint32_t sp = ((uint32_t)r->ss.Selector << 4) + (uint16_t)r->rsp;
            fprintf(stderr, "vslop: guest took unhandled CPU exception %02Xh at %04X:%04X\n",
                    vec, rd16(sp + 2), rd16(sp));
        }
        break; }
    default: break;
    }
    return 0;
}

/* BIOS calls answered inside the guest with no VM exit: INT 16h AH=01h/11h
 * (key waiting?) and AH=02h (shift flags), INT 1Ah AH=00h (tick count). An
 * exit costs about 3 microseconds and DOS polls the keyboard constantly, so
 * these are worth a few bytes of real-mode code; every other function jumps
 * on to the vector's ordinary trap stub. Assembled from bios_fast.S, which
 * has the source and commentary; tests/test_bios_fast.sh checks that these
 * bytes match it and runs them under QEMU. Loaded at F000:0C00, with the
 * INT 16h entry at +00h and the INT 1Ah entry at +50h. */
static const uint8_t BIOS_FAST[] = {
    0x80,0xFC,0x01,0x74,0x0D,0x80,0xFC,0x11,0x74,0x08,0x80,0xFC,0x02,0x74,0x2D,0xE9,
    0x9E,0xF5,0x1E,0x53,0x31,0xDB,0x8E,0xDB,0x8B,0x1E,0x1A,0x04,0x3B,0x1E,0x1C,0x04,
    0x74,0x0F,0x8B,0x87,0x00,0x04,0x5B,0x1F,0x55,0x89,0xE5,0x80,0x66,0x06,0xBF,0x5D,
    0xCF,0x5B,0x1F,0x55,0x89,0xE5,0x80,0x4E,0x06,0x40,0x5D,0xCF,0x1E,0x53,0x31,0xDB,
    0x8E,0xDB,0xA0,0x17,0x04,0x5B,0x1F,0xCF,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x08,0xE4,0x74,0x03,0xE9,0x79,0xF5,0x1E,0x31,0xD2,0x8E,0xDA,0x8B,0x16,0x6C,0x04,
    0x8B,0x0E,0x6E,0x04,0xA0,0x70,0x04,0xC6,0x06,0x70,0x04,0x00,0x1F,0xCF
};
/* BIOS_FAST must fit its F-segment area (fseg_layout.h); a negative array
   size stops the build otherwise (MSVC's C mode here has no _Static_assert). */
typedef char bios_fast_fits_its_area[sizeof(BIOS_FAST) <= FSEG_BIOS_FAST_MAX ? 1 : -1];
int g_bios_fast = 1;  /* 0: every BIOS call traps, as before (for comparison and for -trace) */

/* CMOS memory-size bytes. They mirror the BDA/INT 15h-88h values rather
 * than being computed independently, so the two can't disagree. */
void cmos_mem_sizes(void)
{
    cmos[0x15] = L8(639); cmos[0x16] = H8(639);  /* base memory KB, matches 0x413 */
    { uint32_t ext_kb = ram_size / 1024 - 1024;
      if (ext_kb > 0x3C00) ext_kb = 0x3C00;       /* same cap as INT 15h/88h */
      cmos[0x17] = L8(ext_kb); cmos[0x18] = H8(ext_kb); }
    { /* RAM above 16 MB (below 4 GB) in 64 KB units, and above 4 GB in the
       * same units over three bytes - where SeaBIOS and OVMF look */
      uint32_t above16 = ram_size > (16u << 20) ? (ram_size - (16u << 20)) >> 16 : 0;
      if (above16 > 0xFFFF) above16 = 0xFFFF;
      cmos[0x34] = L8(above16); cmos[0x35] = H8(above16);
      uint64_t hi = ram_high >> 16;
      cmos[0x5B] = (uint8_t)hi; cmos[0x5C] = (uint8_t)(hi >> 8); cmos[0x5D] = (uint8_t)(hi >> 16); }
}

static void bios_init(void)
{
    /* The floppy the guest sees starts as the user's image; booting a CD in
     * floppy-emulation mode replaces it. Set before anything below reports
     * whether a floppy drive exists (this used to happen later, in do_boot(),
     * so the BDA equipment word always claimed "no floppy drive"). */
    fd = fd_user;
    et_valid = 0;
    static const uint8_t stub[8] = { 0xE6, 0xE0, 0xCF, 0xFB, 0xF4, 0xEB, 0xF9, 0x90 };
    for (int n = 0; n < 256; n++) {
        memcpy(gpa_fixed(0xF0000 + 0x100 + n * 8, 8), stub, 8);
        wr16((uint32_t)n * 4, (uint16_t)(0x100 + n * 8));
        wr16((uint32_t)n * 4 + 2, 0xF000);
    }
    static const uint8_t ms[] = { 0x83, 0xC4, 0x08, 0xCF };   /* add sp,8 ; iret */
    static const uint8_t hs[] = { 0xFA, 0xF4, 0xEB, 0xFD };   /* cli ; hlt ; jmp  */
    static const uint8_t fdt[] = { 0xDF, 0x02, 0x25, 0x02, 18, 0x1B, 0xFF, 0x54, 0xF6, 0x0F, 0x08 };
    memcpy(gpa_fixed(0xF0A00, sizeof ms), ms, sizeof ms);
    memcpy(gpa_fixed(0xF0A10, sizeof hs), hs, sizeof hs);
    memcpy(gpa_fixed(0xF0B00, sizeof fdt), fdt, sizeof fdt);
    wr16(0x1E * 4, 0x0B00); wr16(0x1E * 4 + 2, 0xF000);
    if (hd.present) {   /* fixed disk parameter table for the first hard disk, at INT 41h */
        uint32_t t = 0xF0B20;
        memset(gpa_fixed(t, 16), 0, 16);
        wr16(t, (uint16_t)hd.cyl); wr8(t + 2, (uint8_t)hd.heads);
        wr16(t + 5, 0xFFFF);                          /* no write precompensation */
        wr8(t + 8, hd.heads > 8 ? 0x08 : 0);
        wr16(t + 12, (uint16_t)hd.cyl); wr8(t + 14, (uint8_t)hd.spt);
        wr16(0x41 * 4, 0x0B20); wr16(0x41 * 4 + 2, 0xF000);
    }
    if (g_bios_fast) {
        memcpy(gpa_fixed(FSEG_BIOS_FAST, sizeof BIOS_FAST), BIOS_FAST, sizeof BIOS_FAST);
        wr16(0x16 * 4, 0x0C00);  /* segment stays F000, set by the loop above */
        wr16(0x1A * 4, 0x0C50);
    }
    wr16(0x413, 639);
    wr16(0x40E, 0x9FC0); wr8(0x9FC00, 1);  /* EBDA: segment in the BDA, size (KB) in its first byte */
    wr16(0x41A, 0x1E); wr16(0x41C, 0x1E);
    wr16(0x480, 0x1E); wr16(0x482, 0x3E);
    wr8(0x449, 3); wr16(0x44A, 80); wr16(0x44C, 0x1000);
    wr16(0x460, 0x0E0F); wr16(0x463, 0x3D4);
    wr8(0x475, hd.present ? 1 : 0);
    wr8(0x484, 24); wr16(0x485, 16);
    cmos_mem_sizes();
    equip_update();
    /* Interrupt hardware set up the way a PC BIOS leaves it: IRQ 0-7 at
     * vectors 08h-0Fh, 8-15 at 70h-77h, timer at 18.2 Hz, and only the
     * timer, keyboard, cascade and mouse lines unmasked. */
    static const uint8_t pic_init[2][4] = { { 0x11, 0x08, 0x04, 0x01 }, { 0x11, 0x70, 0x02, 0x01 } };
    for (int i = 0; i < 2; i++) {
        uint16_t base = i ? 0xA0 : 0x20;
        pic_out(i ? &pic_s : &pic_m, base, 1, pic_init[i][0]);
        for (int k = 1; k < 4; k++) pic_out(i ? &pic_s : &pic_m, (uint16_t)(base + 1), 1, pic_init[i][k]);
    }
    pic_out(&pic_m, 0x21, 1, 0xF8);
    pic_out(&pic_s, 0xA1, 1, 0xEF);
    pit_out(NULL, 0x43, 1, 0x36);   /* counter 0, LSB then MSB, mode 3 */
    pit_out(NULL, 0x40, 1, 0);
    pit_out(NULL, 0x40, 1, 0);      /* reload 0 = 65536: 18.2 Hz */
    dac_init();
    vga_mode = 3;
    uint16_t *v = vram();
    for (int i = 0; i < 2000; i++) v[i] = 0x0720;
}

/* Entry point for the platform's I/O-exit handler when the guest executes a
 * BIOS stub's `out 0E0h,al`. r->rip must already point just past that OUT
 * (at the stub's IRET); a handler that needs to block redirects it to the
 * stub's `sti ; hlt ; jmp retry` tail instead. */
int g_trace;  /* log every BIOS call to stderr (a debugging aid; the platform decides how to switch it on) */

int machine_bios_trap_ok(uint64_t cr0, uint64_t cs_base)
{
    return fw_size == 0 && !lx_kernel && !(cr0 & 1u) && cs_base == 0xF0000;
}

void bios_trap(Regs *r, int vec)
{
    Regs in = *r;
    int blocked = bios_call(r, vec);
    if (blocked) r->rip = 0x100 + (uint64_t)vec * 8 + 3;
    if (g_trace && vec != 0x08 && vec != 0x09 && !blocked) {
        uint32_t sp = ((uint32_t)in.ss.Selector << 4) + (uint16_t)in.rsp;
        fprintf(stderr, "int %02X ax=%04X bx=%04X cx=%04X dx=%04X es=%04X from %04X:%04X -> ax=%04X bx=%04X cx=%04X dx=%04X cf=%d\n",
                vec, W16(in.rax), W16(in.rbx), W16(in.rcx), W16(in.rdx), in.es.Selector,
                rd16(sp + 2), rd16(sp), W16(r->rax), W16(r->rbx), W16(r->rcx), W16(r->rdx), rd16(sp + 4) & 1);
    }
}

void machine_reset(void)
{
    LOCK();
    vm_destroy();
    vm_crash_clear();     /* a fresh machine: a crash (vm_crash.h) is over; one in what follows stays */
    gpa_clear_all();
    mq_n = 0; mh_seg = mh_off = 0; m_en = 0;
    FOR_DEVS(d) if (d->reset) d->reset();   /* devices back to power-on state */
    vm_create();          /* the platform sets g_apic here */
    bt_reset(g_ncpu);     /* VSLOP_DEBUG=boot: a new trace from here */
    if (!fw_size) { pm_enable_default(); pci_bios_place(); }   /* a firmware places these itself */
    if (fw_size) {
        fw_init();        /* the CPU starts at its reset vector, in the firmware */
        fwcfg_reset();    /* the firmware gets the ACPI tables from it */
        fwcfg_kernel();
    } else if (lx_kernel) {
        linux_boot();
        mp_table_write();
        acpi_tables_write();
        smbios_tables_write();
    } else {
        bios_init();
        mp_table_write();
        acpi_tables_write();
        smbios_tables_write();
        Regs r;
        regs_get(&r);
        do_boot(&r);
        regs_set(&r);
    }
    UNLOCK();
}
