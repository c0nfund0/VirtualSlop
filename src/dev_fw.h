/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_fw.h - external firmware (-bios) loading and its persistent variable
 * store (-bios-vars), for Secure Boot (docs/ROADMAP.md Stage 4b item 7).
 *
 * Included by vslop_core.h, right after guest_mem.h (fw_init() calls
 * gpa_fixed()) and cmos_mem_sizes() are available; fw_img/fw_mem/fw_size/
 * fw_flash_len themselves are declared earlier, next to ram_size/ram_high,
 * since the platform layers need them to size and map guest memory.
 *
 * A PC firmware image such as OVMF (UEFI) instead of the built-in BIOS. It
 * sits just below 4 GB, where the CPU's first instruction (FFFFFFF0h) is,
 * and its last 128 KB also appear at E0000h-FFFFFh, as on a PC.
 *
 * Without -bios-vars the whole image is writable memory, as it always was:
 * OVMF finds no flash and keeps its UEFI variables in RAM, so they last
 * until vslop exits. Every existing setup (the Windows 11 and Ubuntu test
 * guests, the tests that share a read-only system OVMF.fd) runs this way,
 * unchanged.
 *
 * -bios-vars FILE turns the image's variable store - its first firmware
 * volume, the one with EFI_SYSTEM_NV_DATA_FV_GUID - into a flash chip
 * (dev_pflash.h, the command set of QEMU's pflash_cfi01 that OVMF probes
 * for). The rest of the image stays memory. OVMF then writes its variables
 * through flash commands, and FILE holds the variable store and nothing
 * else - the same bytes as QEMU's OVMF_VARS.fd. Two ways to give it:
 *
 *   -bios OVMF.fd -bios-vars my.vars        one image with a variable store
 *       in it: the first run starts from the image's own store and creates
 *       my.vars; later runs use my.vars.
 *   -bios OVMF_CODE.fd -bios-vars my.vars   split images, as QEMU's
 *       -pflash pair: my.vars must exist; copy OVMF_VARS.fd (the one built
 *       with that CODE file) to it first. It goes right below the code.
 *   ... -bios-vars my.vars -bios-vars-from OVMF_VARS.ms.fd   either form:
 *       while my.vars does not exist, start from a copy of the template
 *       (read only; e.g. a store with Microsoft's Secure Boot keys) and
 *       create my.vars at once. Once my.vars exists the template is unused.
 *       For a VM manager that can only name files, not copy them.
 *
 * FILE is refused if it is not a variable store (no header, wrong GUID, or
 * a size other than the header says), or not the size of the image's own
 * store. Files from before this flash existed (the whole image, which OVMF
 * never wrote to) are refused too, with a note to delete them.
 *
 * Saving: the whole store is written to FILE (atomically, through
 * host_save_file()) a second after the guest stops writing, at the latest
 * ten seconds after its first unsaved write, and at exit. A hard kill loses
 * at most that. Snapshots carry the store (section FWV, snap_save_fwvars() below).
 */
#include "dev_pflash.h"

#define FW_BASE (0x100000000ULL - fw_size)

static const char *g_bios_vars;
static const char *g_bios_vars_from;   /* -bios-vars-from: the store to start from while FILE does not exist */
static uint8_t *fw_vars;          /* the flash's bytes, fw_flash_len of them */
static PFlash fw_flash;
static uint64_t fw_vars_first, fw_vars_last;   /* host_ns() of unsaved writes; 0 = saved */
static int fw_vars_create;        /* FILE does not exist yet: write it at exit */
static int fw_vars_failed;        /* a save failed: said so once */

/* The size of the variable store firmware volume at the start of p (n bytes
 * long), or 0 if p does not start with one. */
static uint32_t fw_nv_len(const uint8_t *p, uint64_t n)
{
    static const uint8_t nv_guid[16] = {   /* EFI_SYSTEM_NV_DATA_FV_GUID fff12b8d-7696-4c8b-a985-2747075b4f50 */
        0x8D, 0x2B, 0xF1, 0xFF, 0x96, 0x76, 0x8B, 0x4C, 0xA9, 0x85, 0x27, 0x47, 0x07, 0x5B, 0x4F, 0x50 };
    if (n < 64 || memcmp(p + 16, nv_guid, 16) || memcmp(p + 40, "_FVH", 4)) return 0;
    uint64_t len = 0;
    for (int i = 7; i >= 0; i--) len = (len << 8) | p[32 + i];
    if (len < PFLASH_BLOCK || len > n || len % PFLASH_BLOCK) return 0;
    return (uint32_t)len;
}

/* Read a whole file of at most max bytes; *n its size. NULL if it cannot. */
static uint8_t *fw_read_file(const char *path, uint32_t max, uint32_t *n, int must)
{
    HostFile f;
    int ro;
    if (!host_open(&f, path, 0, &ro)) {
        if (must) die("cannot open %s", path);
        return NULL;
    }
    uint64_t sz = host_size(f);
    if (sz == 0 || sz > max) die("%s: %llu bytes; at most %u expected", path, (unsigned long long)sz, max);
    uint8_t *p = (uint8_t *)malloc((size_t)sz);
    if (!p || !host_pread(f, 0, p, (uint32_t)sz)) die("cannot read %s", path);
    host_close(f);
    *n = (uint32_t)sz;
    return p;
}

static uint64_t fw_flash_rd(void *c, uint64_t a, int sz)
{ (void)c; return pflash_read(&fw_flash, (uint32_t)(a - FW_BASE), sz); }
static void fw_flash_wr(void *c, uint64_t a, int sz, uint64_t v)
{
    (void)c;
    pflash_write(&fw_flash, (uint32_t)(a - FW_BASE), sz, v);
    if (pflash_take_dirty(&fw_flash)) {
        fw_vars_last = host_ns();
        if (!fw_vars_first) fw_vars_first = fw_vars_last;
    }
}

static void fw_vars_write(void);
static void fw_load(const char *path)
{
    uint32_t n = 0;
    uint8_t *img = fw_read_file(path, 16u << 20, &n, 1);
    if (n < (128u << 10) || (n & 0xFFF))
        die("%s: a firmware image must be 128 KB to 16 MB, in whole 4 KB pages", path);
    uint32_t nv = fw_nv_len(img, n);
    if (!g_bios_vars) {   /* all memory, as before -bios-vars existed */
        fw_img = img; fw_size = n;
        return;
    }
    if (nv == n)
        die("%s is a variable store (OVMF_VARS), not firmware: give the code image to -bios "
            "and this file to -bios-vars", path);
    uint32_t vn = 0;
    uint8_t *vars = fw_read_file(g_bios_vars, 16u << 20, &vn, 0);
    int from_template = 0;
    if (!vars && g_bios_vars_from) {
        vars = fw_read_file(g_bios_vars_from, 16u << 20, &vn, 1);
        if (fw_nv_len(vars, vn) != vn)
            die("%s (-bios-vars-from) is not a UEFI variable store (OVMF_VARS)", g_bios_vars_from);
        from_template = 1;
    }
    if (vars) {
        uint32_t vnv = fw_nv_len(vars, vn);
        if (vn == n && vnv != vn)
            die("%s is a whole firmware image saved by an older vslop (OVMF never wrote to it): "
                "delete it, the next run starts it again from %s", g_bios_vars, path);
        if (vnv != vn)
            die("%s is not a UEFI variable store (no valid header, or not the size its header "
                "gives); refusing to use it", g_bios_vars);
        if (nv && vn != nv)
            die("%s holds a %u-byte variable store, %s has a %u-byte one: from a different firmware?",
                g_bios_vars, vn, path, nv);
    }
    if (nv) {   /* one image with the store in it */
        fw_img = img; fw_size = n;
        fw_vars = (uint8_t *)malloc(nv);
        if (!fw_vars) die("out of memory");
        memcpy(fw_vars, vars ? vars : img, nv);
        fw_vars_create = !vars;
        free(vars);
    } else {    /* code only: the store goes right below it, as QEMU's two pflash chips */
        if (!vars)
            die("%s has no UEFI variable store of its own and %s does not exist: copy the "
                "OVMF_VARS file that belongs with this firmware to %s first", path, g_bios_vars, g_bios_vars);
        if ((uint64_t)vn + n > (16u << 20)) die("%s and %s together are over 16 MB", path, g_bios_vars);
        nv = vn;
        fw_size = vn + n;
        fw_img = (uint8_t *)malloc(fw_size);
        if (!fw_img) die("out of memory");
        memcpy(fw_img, vars, vn);
        memcpy(fw_img + vn, img, n);
        fw_vars = vars;
        free(img);
    }
    fw_flash_len = nv;
    pflash_init(&fw_flash, fw_vars, nv);
    bus_add_mmio(FW_BASE, FW_BASE + nv - 1, fw_flash_rd, fw_flash_wr, NULL);
    if (from_template) {   /* the VM's own copy exists from now on */
        fw_vars_create = 1;
        fw_vars_write();
        if (fw_vars_failed) die("cannot create %s", g_bios_vars);
        fprintf(stderr, "vslop: UEFI variables: %s created from %s\n", g_bios_vars, g_bios_vars_from);
    }
}
#ifdef SNAP_T_FWV   /* in vslop: the snapshot section (vslop_snap_dev.h) */
static void snap_save_fwvars(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(fw_flash_len != 0));
    if (fw_flash_len) {
        snap_pu8(&b, fw_flash.cmd); snap_pu8(&b, fw_flash.wcycle); snap_pu8(&b, fw_flash.status);
        snap_pbytes(&b, fw_vars, fw_flash_len);
    }
    snap_section(out, SNAP_T_FWV, &b);
}
static int snap_load_fwvars(SnapRd *r, int apply)
{
    uint8_t present, cmd, wc, st; uint32_t n;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (fw_flash_len != 0))
        return snap_fail("the snapshot was taken %s -bios-vars; this machine is the other way", present ? "with" : "without");
    if (!present) return 1;
    if (!snap_gu8(r, &cmd) || !snap_gu8(r, &wc) || !snap_gu8(r, &st) || !snap_gu32(r, &n) || n > r->n - r->i) return 0;
    if (n != fw_flash_len)
        return snap_fail("the snapshot's UEFI variable store is %u bytes, this firmware's %u: another firmware?", n, fw_flash_len);
    if (!apply) { r->i += n; return 1; }
    memcpy(fw_vars, r->p + r->i, n);
    r->i += n;
    fw_flash.cmd = cmd; fw_flash.wcycle = wc ? 1 : 0; fw_flash.status = st;
    fw_vars_last = host_ns();
    if (!fw_vars_first) fw_vars_first = fw_vars_last;
    return 1;
}
#endif

static void fw_init(void)
{
    memcpy(fw_mem, fw_img, fw_size);   /* the flash's part of fw_mem is not mapped */
    memcpy(gpa_fixed(0xE0000, 0x20000), fw_img + fw_size - 0x20000, 0x20000);
    cmos_mem_sizes();
    if (fw_flash_len) pflash_reset(&fw_flash);
}
static void fw_vars_write(void)
{
    if (!g_bios_vars || !fw_vars) return;
    if (host_save_file(g_bios_vars, fw_vars, fw_flash_len)) {
        fw_vars_first = fw_vars_last = 0;
        fw_vars_create = 0;
        if (fw_vars_failed) fprintf(stderr, "vslop: UEFI variables saved to %s again\n", g_bios_vars);
        fw_vars_failed = 0;
    } else {
        if (!fw_vars_failed++)
            fprintf(stderr, "vslop: cannot write the UEFI variables to %s; trying again on the next change\n",
                    g_bios_vars);
        fw_vars_first = fw_vars_last = 0;   /* no retry loop: the next write marks it again */
    }
}
/* From machine_poll(): save a second after the guest's last flash write,
 * or ten seconds after the first unsaved one if it keeps writing. */
static void fw_vars_poll(void)
{
    if (!fw_vars_first) return;
    uint64_t now = host_ns();
    if (now - fw_vars_last >= 1000000000ull || now - fw_vars_first >= 10000000000ull) fw_vars_write();
}
/* Called once, at every point a platform's main loop can end. */
static void fw_vars_save(void)
{
    if (fw_flash_len && (fw_vars_first || fw_vars_create)) fw_vars_write();
}
