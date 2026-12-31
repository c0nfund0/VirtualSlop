/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_fwcfg.c - see dev_fwcfg.h. */
#include "dev/dev_fwcfg.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_tpm.h"
#include "dev/dev_acpi.h"
#include "dev/dev_smbios.h"
#include "dev/dev_cpuhp.h"
#define FWCFG_MAX_ITEMS 32

typedef struct {
    uint16_t key;
    char name[56];            /* "" for the fixed items */
    uint8_t *data;
    uint32_t size;
} FwItem;

static FwItem fw_items[FWCFG_MAX_ITEMS];
static int fw_nitems;
uint16_t fw_sel;
uint32_t fw_off;
static uint32_t fw_dma_hi;
static uint8_t fw_dir[4 + FWCFG_MAX_ITEMS * 64];

static void be32put(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t fw_bswap32(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); }
static uint32_t be32get(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

/* Add an item; the data is copied (freed at the next fwcfg_reset). */
void fwcfg_add(uint16_t key, const char *name, const void *data, uint32_t size)
{
    if (fw_nitems >= FWCFG_MAX_ITEMS) die("too many fw_cfg items");
    FwItem *it = &fw_items[fw_nitems++];
    memset(it, 0, sizeof *it);
    it->key = key;
    if (name) snprintf(it->name, sizeof it->name, "%s", name);
    it->data = (uint8_t *)malloc(size ? size : 1);
    if (!it->data) die("out of memory");
    memcpy(it->data, data, size);
    it->size = size;
}
static void fwcfg_file(const char *name, const void *data, uint32_t size)
{
    int nfiles = 0;
    for (int i = 0; i < fw_nitems; i++) if (fw_items[i].name[0]) nfiles++;
    fwcfg_add((uint16_t)(0x20 + nfiles), name, data, size);
}

static FwItem *fwcfg_find(uint16_t key)
{
    if (key == 0x19) {        /* the directory is built on demand */
        static FwItem dir;
        uint32_t n = 0;
        uint8_t *p = fw_dir + 4;
        for (int i = 0; i < fw_nitems; i++) {
            if (!fw_items[i].name[0]) continue;
            memset(p, 0, 64);
            be32put(p, fw_items[i].size);
            p[4] = (uint8_t)(fw_items[i].key >> 8); p[5] = (uint8_t)fw_items[i].key;
            memcpy(p + 8, fw_items[i].name, 56);
            p += 64; n++;
        }
        be32put(fw_dir, n);
        dir.key = 0x19; dir.data = fw_dir; dir.size = 4 + n * 64;
        return &dir;
    }
    for (int i = 0; i < fw_nitems; i++) if (fw_items[i].key == key) return &fw_items[i];
    return NULL;
}

/* The read position moves on, stopping at the end of what 32 bits hold
 * instead of wrapping to the item's start again (review D21). */
static uint32_t fw_skip(uint32_t off, uint32_t n) { return n > UINT32_MAX - off ? UINT32_MAX : off + n; }
static void fwcfg_dma(uint64_t a)
{
    uint8_t *d = gpa_ptr(a, 16);
    if (!d) return;
    uint32_t ctl = be32get(d), len = be32get(d + 4);
    uint64_t addr = ((uint64_t)be32get(d + 8) << 32) | be32get(d + 12);
    uint32_t err = 0;
    if (ctl & 8) { fw_sel = (uint16_t)(ctl >> 16); fw_off = 0; }
    FwItem *it = fwcfg_find(fw_sel);
    if (ctl & 2) {                       /* read: past the end reads as zeros */
        uint8_t *dst = gpa_ptr(addr, len);
        if (!dst) err = 1;
        else {   /* one copy and one fill, not a byte loop: len may be gigabytes (SEC-006) */
            uint32_t n = it && fw_off < it->size ? it->size - fw_off : 0;
            if (n > len) n = len;
            if (n) memcpy(dst, it->data + fw_off, n);
            memset(dst + n, 0, (size_t)(len - n));
        }
        fw_off = fw_skip(fw_off, len);
    } else if (ctl & 4) {
        fw_off = fw_skip(fw_off, len);
    } else if (ctl & 0x10) {             /* writes: nothing here is writable */
        err = 1;
    }
    be32put(d, err);
}

static uint32_t fwcfg_in(void *ctx, uint16_t port, int sz)
{
    (void)ctx;
    if (port == 0x511) {
        uint32_t v = 0;
        for (int i = 0; i < sz; i++) {
            FwItem *it = fwcfg_find(fw_sel);
            uint8_t b = it && fw_off < it->size ? it->data[fw_off] : 0;
            fw_off = fw_skip(fw_off, 1);
            v |= (uint32_t)b << (8 * i);
        }
        return v;
    }
    if (port >= 0x514) {             /* DMA address register reads as "QEMU CFG" */
        static const char sig[] = "QEMU CFG";
        uint32_t v = 0;
        for (int i = 0; i < sz && port - 0x514 + i < 8; i++)
            v |= (uint32_t)(uint8_t)sig[port - 0x514 + i] << (8 * i);
        return v;
    }
    return 0;
}
static void fwcfg_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx;
    if (port == 0x510 && sz >= 2) { fw_sel = (uint16_t)(v & 0x3FFF); fw_off = 0; return; }
    if (port == 0x514 && sz == 4) { fw_dma_hi = fw_bswap32(v); return; }
    if (port == 0x518 && sz == 4) fwcfg_dma(((uint64_t)fw_dma_hi << 32) | fw_bswap32(v));
}

void fwcfg_reset(void)
{
    for (int i = 0; i < fw_nitems; i++) free(fw_items[i].data);
    fw_nitems = 0;
    fw_sel = 0; fw_off = 0; fw_dma_hi = 0;
    if (!fw_size) return;
    fwcfg_add(0x00, NULL, "QEMU", 4);                     /* signature */
    uint32_t id = 3;                                      /* traditional interface + DMA */
    fwcfg_add(0x01, NULL, &id, 4);
    uint64_t ramsz = (uint64_t)ram_size + ram_high;
    fwcfg_add(0x03, NULL, &ramsz, 8);
    uint16_t ncpu = (uint16_t)cpu_on_count(), nmax = (uint16_t)g_ncpu;
    fwcfg_add(0x05, NULL, &ncpu, 2);                      /* CPUs at boot */
    fwcfg_add(0x0F, NULL, &nmax, 2);                      /* most CPUs ever */
    /* memory map: RAM only; the firmware reserves its own areas */
    uint8_t e820[2][20];
    int ne = 0;
    uint64_t v[3] = { 0, ram_size, 1 };
    memcpy(e820[ne], &v[0], 8); memcpy(e820[ne] + 8, &v[1], 8); memcpy(e820[ne] + 16, &v[2], 4); ne++;
    if (ram_high) {
        uint64_t h[3] = { RAM_HIGH_BASE, ram_high, 1 };
        memcpy(e820[ne], &h[0], 8); memcpy(e820[ne] + 8, &h[1], 8); memcpy(e820[ne] + 16, &h[2], 4); ne++;
    }
    fwcfg_file("etc/e820", e820, (uint32_t)(ne * 20));
    /* OVMF: no 64-bit PCI aperture. Otherwise it places 64-bit BARs above
     * RAM (at 32 GB), outside the only window the ACPI tables' _CRS
     * declares (32-bit, below 4 GB), and the guest has to move them
     * (Linux: "can't claim; no compatible bridge window"). vslop's BARs
     * total tens of MB; the 32-bit window holds them (docs/Q35_STUDY.md). */
    fwcfg_file("opt/ovmf/X-PciMmio64Mb", "0", 1);
    acpi_fwcfg_files(fwcfg_file);
    smbios_fwcfg_files(fwcfg_file);
    tpm_fwcfg_files(fwcfg_file);
}

void fwcfg_register(void)
{
    if (!fw_size) return;
    bus_add_port(0x510, 0x51B, fwcfg_in, fwcfg_out, NULL);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
void snap_save_fwcfg(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu16(&b, fw_sel); snap_pu32(&b, fw_off); snap_pu32(&b, fw_dma_hi);
    snap_section(out, SNAP_T_FWC, &b);
}
int snap_load_fwcfg(SnapRd *r, int apply)
{
    uint16_t sel; uint32_t off, hi;
    if (!snap_gu16(r, &sel) || !snap_gu32(r, &off) || !snap_gu32(r, &hi)) return 0;
    if (!apply) return 1;
    fw_sel = sel; fw_off = off; fw_dma_hi = hi;
    return 1;
}
