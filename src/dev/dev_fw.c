/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_fw.c - see dev_fw.h. */
#include "dev/dev_fw.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "dev/dev_virtio_net.h"
#include "core/machine.h"

const char *g_bios_vars;
const char *g_bios_vars_from;   /* -bios-vars-from: the store to start from while FILE does not exist */
uint8_t *fw_vars;          /* the flash's bytes, fw_flash_len of them (host_ram_alloc(): page-aligned) */
PFlash fw_flash;
int fw_flash_mapped;       /* fw_vars is mapped read-only over the flash (ROMD); device lock */
int fw_flash_romd_off;     /* the platform refused the mapping once: every access exits */
uint64_t fw_vars_first, fw_vars_last;   /* host_ns() of unsaved writes; 0 = saved */
int fw_vars_create;        /* FILE does not exist yet: write it at exit */
int fw_vars_failed;        /* a save failed: said so once */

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

/* ROMD (dev_fw.h): map fw_vars read-only over the flash (on) or take the
 * mapping away (off), unless it already is so. Device lock held. */
static void fw_flash_map(int on)
{
    if (fw_flash_romd_off || !fw_flash_len || on == fw_flash_mapped) return;
    if (hv_map_ram(FW_FLASH_MAP_ID | HV_MAP_READONLY, fw_vars, FW_BASE, on ? fw_flash_len : 0)) {
        fw_flash_mapped = on;
        return;
    }
    hv_map_ram(FW_FLASH_MAP_ID, NULL, 0, 0);
    fw_flash_mapped = 0;
    fw_flash_romd_off = 1;
    vlog(LOG_NOTE, "UEFI variable store: the hypervisor cannot map it read-only; every firmware read of it is an exit");
}
static uint64_t fw_flash_rd(void *c, uint64_t a, int sz)
{
    (void)c;
    uint64_t v = pflash_read(&fw_flash, (uint32_t)(a - FW_BASE), sz);
    if (pflash_array_mode(&fw_flash)) fw_flash_map(1);   /* back in array mode since a write: map again */
    return v;
}
static void fw_flash_wr(void *c, uint64_t a, int sz, uint64_t v)
{
    (void)c;
    pflash_write(&fw_flash, (uint32_t)(a - FW_BASE), sz, v);
    if (!pflash_array_mode(&fw_flash)) fw_flash_map(0);  /* reads must see status/CFI: exit again */
    if (pflash_take_dirty(&fw_flash) && g_bios_vars) {   /* without -bios-vars: kept in memory for this run */
        fw_vars_last = host_ns();
        if (!fw_vars_first) fw_vars_first = fw_vars_last;
    }
}

static void fw_vars_write(void);
void fw_load(const char *path)
{
    uint32_t n = 0;
    uint8_t *img = fw_read_file(path, 16u << 20, &n, 1);
    if (n < (128u << 10) || (n & 0xFFF))
        die("%s: a firmware image must be 128 KB to 16 MB, in whole 4 KB pages", path);
    uint32_t nv = fw_nv_len(img, n);
    if (!g_bios_vars && !(nv && nv < n)) {   /* no store of its own (or only one): all memory */
        fw_img = img; fw_size = n;
        return;
    }
    if (nv == n)
        die("%s is a variable store (OVMF_VARS), not firmware: give the code image to -bios "
            "and this file to -bios-vars", path);
    uint32_t vn = 0;
    uint8_t *vars = g_bios_vars ? fw_read_file(g_bios_vars, 16u << 20, &vn, 0) : NULL;
    int from_template = 0;
    if (!vars && g_bios_vars && g_bios_vars_from) {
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
        fw_vars = (uint8_t *)host_ram_alloc(nv);
        memcpy(fw_vars, vars ? vars : img, nv);
        fw_vars_create = g_bios_vars && !vars;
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
        fw_vars = (uint8_t *)host_ram_alloc(vn);
        memcpy(fw_vars, vars, vn);
        free(vars);
        free(img);
    }
    fw_flash_len = nv;
    fw_flash_mapped = fw_flash_romd_off = 0;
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
void snap_save_fwvars(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(fw_flash_len != 0));
    if (fw_flash_len) {
        snap_pu8(&b, fw_flash.cmd); snap_pu8(&b, fw_flash.wcycle); snap_pu8(&b, fw_flash.status);
        snap_pbytes(&b, fw_vars, fw_flash_len);
    }
    snap_section(out, SNAP_T_FWV, &b);
}
int snap_load_fwvars(SnapRd *r, int apply)
{
    uint8_t present, cmd, wc, st; uint32_t n;
    if (!snap_gu8(r, &present)) return 0;
    if (!present && fw_flash_len && !g_bios_vars)
        return 1;   /* taken by vslop 0.4.2 or older, which kept a one-file firmware all in memory: the store
                     * stays as the image has it (as such a run started), the rest of the machine loads */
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
    fw_flash_map(pflash_array_mode(&fw_flash));   /* the mapping follows the loaded mode */
    fw_vars_last = host_ns();
    if (!fw_vars_first) fw_vars_first = fw_vars_last;
    return 1;
}

#endif

void fw_init(void)
{
    memcpy(fw_mem, fw_img, fw_size);   /* the flash's part of fw_mem is not mapped (fw_vars is, read-only) */
    memcpy(gpa_fixed(0xE0000, 0x20000), fw_img + fw_size - 0x20000, 0x20000);
    cmos_mem_sizes();
    if (fw_flash_len) { pflash_reset(&fw_flash); fw_flash_map(1); }   /* after vm_create(): the result is known */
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
        int full = host_io_error() == HOST_IO_FULL;
        if (!fw_vars_failed++)
            fprintf(stderr, "vslop: cannot write the UEFI variables to %s%s; they are kept in memory and "
                    "tried again every 5 s and at exit\n", g_bios_vars, full ? ": host disk full, free space there" : "");
        /* again in 5 s (fw_vars_poll() waits while "last" is ahead) */
        fw_vars_first = fw_vars_last = host_ns() + 4000000000ull;
    }
}
/* From machine_poll(): save a second after the guest's last flash write,
 * or ten seconds after the first unsaved one if it keeps writing. */
void fw_vars_poll(void)
{
    if (!fw_vars_first) return;
    uint64_t now = host_ns();
    if (now < fw_vars_last) return;   /* a failed save waits before the next try */
    if (now - fw_vars_last >= 1000000000ull || now - fw_vars_first >= 10000000000ull) fw_vars_write();
}
/* Called once, at every point a platform's main loop can end. */
void fw_vars_save(void)
{
    if (fw_flash_len && (fw_vars_first || fw_vars_create)) {
        fw_vars_write();
        if (fw_vars_failed) fprintf(stderr, "vslop: the UEFI variables were NOT saved to %s; the guest's latest changes "
                                    "(boot entries, Secure Boot) are lost\n", g_bios_vars);
    }
}
