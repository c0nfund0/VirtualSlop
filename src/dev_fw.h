/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_fw.h - external firmware (-bios) loading and its persistent variable
 * store (-bios-vars), for Secure Boot (docs/ROADMAP.md Stage 4b item 7).
 *
 * Included by vslop_core.h, right after guest_mem.h (fw_init() calls
 * gpa_fixed()) and cmos_mem_sizes() are available; fw_img/fw_mem/fw_size
 * themselves are declared earlier, next to ram_size/ram_high, since the
 * platform layers need fw_size to size their RAM allocation before this
 * file's functions ever run.
 *
 * A PC firmware image such as OVMF (UEFI) instead of the built-in BIOS. It
 * sits just below 4 GB, where the CPU's first instruction (FFFFFFF0h) is,
 * and its last 128 KB also appear at E0000h-FFFFFh, as on a PC. The guest
 * sees writable memory there (no flash emulation): OVMF detects that and
 * keeps its UEFI variables in memory, so they last until vslop exits -
 * unless -bios-vars FILE is given (below), in which case they last across
 * runs instead, which Secure Boot's enrolled keys need to be any use at all.
 * The platform allocates fw_mem right after RAM and maps it.
 *
 * -bios-vars FILE: FILE is -bios's image, after whatever OVMF has written
 * into its own variable store since; persists across runs the way a real
 * PC's NVRAM does. NULL (the default): every run starts fresh from -bios's
 * own image, as before this option existed - some existing tests pass a
 * shared, read-only /usr/share/ovmf/OVMF.fd and must not have it mutated
 * under them, which is exactly what leaving this unset avoids.
 *
 * Deliberately simple for a first version: one flat file, the same size as
 * -bios's image, saved whole on a clean exit only (fw_vars_save(), one call
 * site per platform after each place the main loop can end) - not on every
 * UEFI variable write (OVMF's writes aren't trapped; they land in plain
 * mapped memory, no callback exists to hook the way libtpms's NV-write
 * callback lets -tpm FILE save incrementally), so a hard kill loses
 * whatever changed since the last clean exit. This mirrors QEMU's older
 * single-file (non-split) -pflash convention rather than its newer split
 * OVMF_CODE.fd + OVMF_VARS.fd one: vslop does not parse the image's
 * internal layout at all, so it cannot tell a CODE region from a VARS
 * region within it - it persists the whole image as one opaque blob, which
 * is correct either way since whatever OVMF actually modifies is captured
 * regardless of where within the image that is.
 *
 * Still needed before Secure Boot actually works end to end, and not
 * attempted here: an OVMF build with SECURE_BOOT_ENABLE=TRUE and its
 * default Microsoft-signed KEK/db varstore template (a packaging/fetch
 * concern - the system `ovmf` package most tests use is not built that
 * way) - without that, there is no Secure Boot state for this file's
 * persistence to be useful for yet, enrolled keys or otherwise.
 */
#define FW_BASE (0x100000000ULL - fw_size)

static const char *g_bios_vars;
static void fw_load(const char *path)
{
    HostFile f;
    int ro;
    if (!host_open(&f, path, 0, &ro)) die("cannot open %s", path);
    uint64_t n = host_size(f);
    if (n < (128u << 10) || n > (16u << 20) || (n & 0xFFF))
        die("%s: a firmware image must be 128 KB to 16 MB, in whole 4 KB pages", path);
    fw_size = (uint32_t)n;
    fw_img = (uint8_t *)malloc(fw_size);
    if (!fw_img || !host_pread(f, 0, fw_img, fw_size)) die("cannot read %s", path);
    if (g_bios_vars) {
        HostFile vf;
        int vro;
        if (host_open(&vf, g_bios_vars, 0, &vro)) {
            if (host_size(vf) != fw_size)
                die("%s: not the same size as %s (%u bytes) - from a different -bios image?",
                    g_bios_vars, path, fw_size);
            if (!host_pread(vf, 0, fw_img, fw_size)) die("cannot read %s", g_bios_vars);
            host_close(vf);
        }   /* else: no persisted vars yet - fw_img keeps -bios's own fresh image, as always */
    }
}
static void fw_init(void)
{
    memcpy(fw_mem, fw_img, fw_size);
    memcpy(gpa_fixed(0xE0000, 0x20000), fw_img + fw_size - 0x20000, 0x20000);
    cmos_mem_sizes();
}
/* Called once, at every point a platform's main loop can end (a clean exit
 * only - see the option's comment above). No-op without -bios-vars. */
static void fw_vars_save(void)
{
    if (!g_bios_vars || !fw_size) return;
    if (!host_save_file(g_bios_vars, fw_mem, fw_size))
        fprintf(stderr, "vslop: cannot write the firmware's variable state to %s\n", g_bios_vars);
}
