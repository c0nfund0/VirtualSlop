/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_fwcfg.h - firmware configuration device ("fw_cfg", as on QEMU).
 *
 * Included by vslop_core.h. How a QEMU-style UEFI firmware (OVMF) asks the
 * machine about itself: the number of CPUs, the memory map, and the ACPI
 * tables, which vslop builds (dev_acpi.h) and the firmware installs for the
 * operating system. Present only when booting such a firmware (-bios).
 *
 * Ports: 510h selector (16-bit write), 511h data (byte reads, the selected
 * item from the current offset), 514h/518h DMA address (big-endian halves;
 * writing the low half starts the transfer). A DMA request in guest memory is
 * { be32 control, be32 length, be64 address }; control bits: 1 error, 2 read,
 * 4 skip, 8 select (item in the upper 16 bits), 10h write. vslop clears the
 * control word when done. Item 19h is the directory of named files:
 * be32 count, then per file { be32 size, be16 item, be16 0, char name[56] }.
 */

#define FWCFG_MAX_ITEMS 24

typedef struct {
    uint16_t key;
    char name[56];            /* "" for the fixed items */
    uint8_t *data;
    uint32_t size;
} FwItem;

static FwItem fw_items[FWCFG_MAX_ITEMS];
static int fw_nitems;
static uint16_t fw_sel;
static uint32_t fw_off;
static uint32_t fw_dma_hi;
static uint8_t fw_dir[4 + FWCFG_MAX_ITEMS * 64];

static void be32put(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint32_t fw_bswap32(uint32_t v) { return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24); }
static uint32_t be32get(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

/* Add an item; the data is copied (freed at the next fwcfg_reset). */
static void fwcfg_add(uint16_t key, const char *name, const void *data, uint32_t size)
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

/* Host pointer to guest-physical [a, a+n) in RAM, or NULL. */
static uint8_t *fwcfg_gpa(uint64_t a, uint32_t n)
{
    /* no a + n: it wraps for addresses near 2^64 (SECURITY.md SEC-002) */
    if (a <= ram_size && n <= ram_size - a) return ram + a;
    if (a >= RAM_HIGH_BASE && a - RAM_HIGH_BASE <= ram_high && n <= ram_high - (a - RAM_HIGH_BASE))
        return ram + ram_size + (a - RAM_HIGH_BASE);
    return NULL;
}

static void fwcfg_dma(uint64_t a)
{
    uint8_t *d = fwcfg_gpa(a, 16);
    if (!d) return;
    uint32_t ctl = be32get(d), len = be32get(d + 4);
    uint64_t addr = ((uint64_t)be32get(d + 8) << 32) | be32get(d + 12);
    uint32_t err = 0;
    if (ctl & 8) { fw_sel = (uint16_t)(ctl >> 16); fw_off = 0; }
    FwItem *it = fwcfg_find(fw_sel);
    if (ctl & 2) {                       /* read: past the end reads as zeros */
        uint8_t *dst = fwcfg_gpa(addr, len);
        if (!dst) err = 1;
        else for (uint32_t i = 0; i < len; i++) dst[i] = it && fw_off + i < it->size ? it->data[fw_off + i] : 0;
        fw_off += len;
    } else if (ctl & 4) {
        fw_off += len;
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
            fw_off++;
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

static void fwcfg_reset(void)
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
    uint16_t ncpu = (uint16_t)g_ncpu;
    fwcfg_add(0x05, NULL, &ncpu, 2);                      /* CPUs at boot */
    fwcfg_add(0x0F, NULL, &ncpu, 2);                      /* most CPUs ever */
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
    acpi_fwcfg_files(fwcfg_file);
}

static void fwcfg_register(void)
{
    if (!fw_size) return;
    bus_add_port(0x510, 0x51B, fwcfg_in, fwcfg_out, NULL);
}
