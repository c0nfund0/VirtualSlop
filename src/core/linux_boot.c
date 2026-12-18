/* SPDX-License-Identifier: GPL-2.0-or-later */
/* linux_boot.c - see linux_boot.h. */
#include "core/linux_boot.h"
#include "core/guest_mem.h"
#include "dev/pic_pit.h"
#include "core/kbd_layout.h"
#include "bios/regs.h"
#include "bios/bios_video.h"
#include "bios/bios_mouse.h"
#include "dev/dev_pci.h"
#include "dev/dev_ata.h"
#include "dev/dev_pm.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_tpm.h"
#include "dev/dev_acpi.h"
#include "dev/dev_smbios.h"
#include "dev/dev_fwcfg.h"
#include "bios/bios_boot.h"
#include "dev/dev_fw.h"
#include "core/machine.h"
/* ------------------------------------------------- direct Linux boot
 * `-kernel bzImage [-initrd file] [-append "..."]`: start a Linux kernel
 * the way a boot loader would, with no BIOS involved at all (Linux "32-bit
 * boot protocol", Documentation/arch/x86/boot.rst). The kernel is entered in
 * protected mode, finds its memory map and command line in a "zero page" we
 * fill in, and from then on uses only real hardware interfaces: PIC, PIT,
 * CMOS clock, serial port. Nothing here emulates a display or a disk; the
 * console is COM1 and the root filesystem is the initrd. */
#define LX_GDT   0x8000u
#define LX_ZP    0x10000u    /* boot_params, the "zero page" */
#define LX_CMD   0x20000u    /* command line */
#define LX_LOAD  0x100000u   /* protected-mode kernel image */
static uint8_t *lx_kernel, *lx_initrd;
static uint32_t lx_kernel_n, lx_initrd_n;
static const char *lx_cmdline = "console=ttyS0";

static uint8_t *file_load(const char *path, uint32_t *n)
{
    HostFile f;
    int ro;
    if (!host_open(&f, path, 0, &ro)) die("cannot open %s", path);
    uint64_t sz = host_size(f);
    if (!sz || sz > 0x7FFFFFFFu) die("%s: empty or too large", path);
    uint8_t *p = malloc((size_t)sz);
    if (!p || !host_pread(f, 0, p, (uint32_t)sz)) die("cannot read %s", path);
    *n = (uint32_t)sz;
    return p;   /* the file stays open; it is loaded once per run */
}
/* Call before guest RAM is allocated. ram_given: the user chose -m. */
void linux_setup(const char *kernel, const char *initrd, const char *append, int ram_given)
{
    lx_kernel = file_load(kernel, &lx_kernel_n);
    if (lx_kernel_n < 0x1000 || memcmp(lx_kernel + 0x202, "HdrS", 4) || rd16_p(lx_kernel + 0x206) < 0x020A ||
        !(lx_kernel[0x211] & 1))
        die("%s is not a Linux bzImage this loader can start (needs boot protocol 2.10 or later)", kernel);
    if (initrd) lx_initrd = file_load(initrd, &lx_initrd_n);
    if (append) lx_cmdline = append;
    (void)ram_given;     /* the default (512 MB) suits Linux too */
}
/* With a UEFI firmware (-bios), -kernel/-initrd/-append go to it through
 * fw_cfg, as QEMU does: the firmware starts the kernel as a UEFI program.
 * The bzImage is split into its real-mode setup part and the rest. */
static void fwcfg_kernel(void)
{
    if (!lx_kernel) return;
    uint32_t setup = ((lx_kernel[0x1F1] ? lx_kernel[0x1F1] : 4u) + 1) * 512;
    if (setup >= lx_kernel_n) die("kernel image is truncated");
    uint32_t ksz = lx_kernel_n - setup, isz = lx_initrd_n, csz = (uint32_t)strlen(lx_cmdline) + 1;
    fwcfg_add(0x17, NULL, &setup, 4);                       /* setup size, data */
    fwcfg_add(0x18, NULL, lx_kernel, setup);
    fwcfg_add(0x08, NULL, &ksz, 4);                         /* kernel size, data */
    fwcfg_add(0x11, NULL, lx_kernel + setup, ksz);
    fwcfg_add(0x0B, NULL, &isz, 4);                         /* initrd size, data */
    if (lx_initrd) fwcfg_add(0x12, NULL, lx_initrd, isz);
    fwcfg_add(0x14, NULL, &csz, 4);                         /* command line size, text */
    fwcfg_add(0x15, NULL, lx_cmdline, csz);
}

static void linux_boot(void)
{
    const uint8_t *k = lx_kernel;
    uint32_t pm_off = ((k[0x1F1] ? k[0x1F1] : 4u) + 1) * 512;
    if (pm_off >= lx_kernel_n) die("kernel image is truncated");
    uint32_t pm_n = lx_kernel_n - pm_off;
    /* The kernel unpacks itself into init_size bytes at its preferred
     * address (or where it was loaded, if that is higher). */
    uint64_t pref = rd32_p(k + 0x258) | ((uint64_t)rd32_p(k + 0x25C) << 32);
    uint64_t need = (pref > LX_LOAD ? pref : LX_LOAD) + rd32_p(k + 0x260);
    if (need < (uint64_t)LX_LOAD + pm_n) need = (uint64_t)LX_LOAD + pm_n;
    uint64_t top = ram_size, rd_max = (uint64_t)rd32_p(k + 0x22C) + 1;
    if (top > rd_max) top = rd_max;
    uint64_t rd_at = lx_initrd ? (top - lx_initrd_n) & ~0xFFFULL : top;
    if (need > ram_size || rd_at < need || rd_at > top)
        die("this kernel%s needs more than %u MB of guest RAM (-m)", lx_initrd ? " and initrd" : "", ram_size >> 20);

    memcpy(gpa_fixed(LX_LOAD, pm_n), k + pm_off, pm_n);
    if (lx_initrd) memcpy(gpa_fixed(rd_at, lx_initrd_n), lx_initrd, lx_initrd_n);

    /* zero page: the kernel's own setup header, plus what a loader fills in */
    uint32_t hdr_end = 0x202u + k[0x201];
    if (hdr_end > 0x290) hdr_end = 0x290;
    memcpy(gpa_fixed(LX_ZP + 0x1F1, hdr_end - 0x1F1), k + 0x1F1, hdr_end - 0x1F1);
    wr8(LX_ZP + 0x210, 0xFF);                 /* type_of_loader: not a registered one */
    wr16(LX_ZP + 0x1FA, 0xFFFF);              /* vid_mode: leave the display alone */
    wr32(LX_ZP + 0x228, LX_CMD);
    uint32_t cmd_max = rd32_p(k + 0x238);
    if (strlen(lx_cmdline) > cmd_max || strlen(lx_cmdline) >= 0x10000) die("kernel command line is too long");
    memcpy(gpa_fixed(LX_CMD, strlen(lx_cmdline) + 1), lx_cmdline, strlen(lx_cmdline) + 1);
    if (lx_initrd) { wr32(LX_ZP + 0x218, (uint32_t)rd_at); wr32(LX_ZP + 0x21C, lx_initrd_n); }
    /* memory map (E820 format), same shape the BIOS reports */
    static const struct { uint32_t a, n, type; } fixed[3] =
        { { 0, 0x9FC00, 1 }, { 0x9FC00, 0x400, 2 }, { 0xE0000, 0x20000, 2 } };   /* E0000h: ACPI tables */
    uint32_t e = LX_ZP + 0x2D0;
    for (int i = 0; i < 4; i++, e += 20) {
        uint32_t a = i < 3 ? fixed[i].a : 0x100000, n = i < 3 ? fixed[i].n : ram_size - 0x100000;
        wr32(e, a); wr32(e + 4, 0); wr32(e + 8, n); wr32(e + 12, 0); wr32(e + 16, i < 3 ? fixed[i].type : 1);
    }
    if (ram_high) {   /* the part above 4 GB */
        wr32(e, 0); wr32(e + 4, 1); wr32(e + 8, (uint32_t)ram_high); wr32(e + 12, (uint32_t)(ram_high >> 32)); wr32(e + 16, 1);
    }
    wr8(LX_ZP + 0x1E8, ram_high ? 5 : 4);

    static const uint8_t gdt[32] = { 0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,
        0xFF,0xFF,0,0,0,0x9B,0xCF,0,      /* 10h: 4 GB code */
        0xFF,0xFF,0,0,0,0x93,0xCF,0 };    /* 18h: 4 GB data */
    memcpy(gpa_fixed(LX_GDT, sizeof gdt), gdt, sizeof gdt);

    /* There is no display in this mode; say so for anyone looking at one. */
    static const char note[] = "Linux direct boot: the console is on the serial port (this program's terminal).";
    for (int i = 0; i < 2000; i++) wr16(0xB8000 + (uint32_t)i * 2, 0x0720);
    for (int i = 0; note[i]; i++) wr8(0xB8000 + (uint32_t)i * 2, (uint8_t)note[i]);

    cpu_enter_pm32(LX_LOAD, LX_ZP, LX_GDT, sizeof gdt - 1);
}

void machine_reset(void)
{
    LOCK();
    vm_destroy();
    gpa_clear_all();
    mq_n = 0; mh_seg = mh_off = 0; m_en = 0;
    /* devices back to power-on state */
    pic_reset(&pic_m); pic_reset(&pic_s);
    pit_irq_at = 0;
    i8042_reset();
    pci_reset();
    ata_reset();
    crtc_reset();
    ioapic_reset();
    tpm_reset();          /* a TPM power cycle */
    vm_create();          /* the platform sets g_apic here */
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
