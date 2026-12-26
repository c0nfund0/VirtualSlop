/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * efi.c - vslbench64's UEFI loader, BOOTX64.EFI: built with MinGW-w64 as a
 * PE32+ EFI application with kernel.bin inside it (efi_blob.S).
 *
 * Finds the GOP framebuffer and the ACPI root pointer, takes a page below
 * 1 MB for the application processors' trampoline and the kernel's range
 * at 2 MB, reads the memory map, leaves boot services, and enters the
 * kernel exactly as boot16.S does: 64-bit, interrupts off, %rdi = the boot
 * information (kernel.h). Secure Boot must be off (not signed).
 *
 * Only the few UEFI structures used are declared here, with the members
 * before the ones used kept as placeholders so the offsets match the
 * specification (UEFI 2.x, all x64 pointers 8 bytes).
 */
#include <stdint.h>
#include <stddef.h>

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;
typedef uint16_t CHAR16;
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } EFI_GUID;
typedef struct { uint64_t sig; uint32_t rev, size, crc, res; } HDR;

typedef struct OUT {
    void *reset;
    EFI_STATUS (*output)(struct OUT *, const CHAR16 *);
} OUT;

typedef struct {
    uint32_t type, pad;
    uint64_t phys, virt, pages, attr;
} MEMDESC;

typedef struct {
    HDR h;
    void *raise_tpl, *restore_tpl;
    EFI_STATUS (*alloc_pages)(int type, int memtype, UINTN pages, uint64_t *addr);
    EFI_STATUS (*free_pages)(uint64_t addr, UINTN pages);
    EFI_STATUS (*get_memory_map)(UINTN *size, MEMDESC *map, UINTN *key, UINTN *dsize, uint32_t *dver);
    EFI_STATUS (*alloc_pool)(int type, UINTN size, void **buf);
    void *free_pool;
    void *create_event, *set_timer, *wait_event, *signal_event, *close_event, *check_event;
    void *install_pi, *reinstall_pi, *uninstall_pi;
    EFI_STATUS (*handle_protocol)(EFI_HANDLE, const EFI_GUID *, void **);
    void *reserved, *register_notify, *locate_handle, *locate_dp, *install_ct;
    void *load_image, *start_image, *exit, *unload_image;
    EFI_STATUS (*exit_boot_services)(EFI_HANDLE, UINTN key);
    void *next_count, *stall;
    EFI_STATUS (*set_watchdog)(UINTN timeout, uint64_t code, UINTN size, const CHAR16 *data);
    void *connect, *disconnect, *open_protocol, *close_protocol, *open_info;
    void *protocols_per_handle, *locate_handle_buffer;
    EFI_STATUS (*locate_protocol)(const EFI_GUID *, void *reg, void **);
} BS;

typedef struct { EFI_GUID guid; void *table; } CFG;

typedef struct {
    HDR h;
    CHAR16 *vendor;
    uint32_t fw_rev;
    EFI_HANDLE con_in_h; void *con_in;
    EFI_HANDLE con_out_h; OUT *con_out;
    EFI_HANDLE std_err_h; void *std_err;
    void *rt;
    BS *bs;
    UINTN ncfg;
    CFG *cfg;
} SYSTAB;

typedef struct {
    uint32_t version, hres, vres, format;
    uint32_t mask[4];
    uint32_t pixels_per_line;
} GOPINFO;
typedef struct {
    uint32_t max_mode, mode;
    GOPINFO *info;
    UINTN info_size;
    uint64_t fb_base;
    UINTN fb_size;
} GOPMODE;
typedef struct { void *query, *set, *blt; GOPMODE *mode; } GOP;

typedef struct {
    uint32_t rev; EFI_HANDLE parent; SYSTAB *st; EFI_HANDLE dev; void *path, *res;
    uint32_t opt_size; void *opts;
    void *base; uint64_t size;
} LOADED_IMAGE;

static const EFI_GUID gop_guid = { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } };
static const EFI_GUID acpi20_guid = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } };
static const EFI_GUID acpi10_guid = { 0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } };
static const EFI_GUID li_guid = { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };

/* the kernel.h boot information, same layout */
struct bi_mem { uint64_t base, len; uint32_t type, attr; };
struct bootinfo {
    uint32_t magic, type;
    uint64_t rsdp, fb_base;
    uint32_t fb_w, fb_h, fb_pitch, fb_bpp, fb_fmt, tramp, nmem, pad;
    uint64_t res0;
    struct bi_mem mem[128];
};
_Static_assert(sizeof(struct bootinfo) == 64 + 24 * 128, "bootinfo layout");

extern const uint8_t kernel_blob[], kernel_blob_end[];

static SYSTAB *st;

void *memcpy(void *d, const void *s, size_t n);
void *memcpy(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; return d; }
void *memset(void *d, int c, size_t n);
void *memset(void *d, int c, size_t n) { uint8_t *a = d; while (n--) *a++ = (uint8_t)c; return d; }

static int guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (int i = 0; i < 16; i++) if (x[i] != y[i]) return 0;
    return 1;
}

static void say(const char *s)
{
    CHAR16 b[160];
    int k = 0;
    for (; *s && k < 157; s++) {
        if (*s == '\n') b[k++] = '\r';
        b[k++] = (CHAR16)(uint8_t)*s;
    }
    b[k] = 0;
    st->con_out->output(st->con_out, b);
}

static void say_hex(const char *pre, uint64_t v)
{
    char b[64];
    int k = 0;
    while (*pre && k < 40) b[k++] = *pre++;
    b[k++] = '0'; b[k++] = 'x';
    for (int i = 15; i >= 0; i--) b[k++] = "0123456789ABCDEF"[(v >> (4 * i)) & 15];
    b[k++] = '\n'; b[k] = 0;
    say(b);
}

static uint32_t efi_type(uint32_t t)
{
    switch (t) {
    case 1: case 2: case 3: case 4: case 7: return 1;   /* loader, boot services, free */
    case 9: return 3;                                     /* ACPI reclaim */
    case 10: return 4;                                    /* ACPI NVS */
    default: return 2;
    }
}

/* is [lo,hi) free once boot services are gone, and not this program? */
static int range_free(MEMDESC *map, UINTN size, UINTN dsize, uint64_t lo, uint64_t hi, uint64_t img_lo, uint64_t img_hi)
{
    if (lo < img_hi && img_lo < hi) return 0;
    uint64_t at = lo;
    for (int pass = 0; pass < 256 && at < hi; pass++) {
        int found = 0;
        for (UINTN o = 0; o + dsize <= size; o += dsize) {
            MEMDESC *d = (MEMDESC *)((uint8_t *)map + o);
            uint64_t e = d->phys + d->pages * 4096;
            if (d->phys <= at && at < e) {
                if (efi_type(d->type) != 1) return 0;
                at = e; found = 1;
                break;
            }
        }
        if (!found) return 0;
    }
    return at >= hi;
}

EFI_STATUS efi_main(EFI_HANDLE image, SYSTAB *systab);
EFI_STATUS efi_main(EFI_HANDLE image, SYSTAB *systab)
{
    st = systab;
    BS *bs = st->bs;
    say("vslbench64 UEFI loader\n");
    bs->set_watchdog(0, 0, 0, 0);

    const uint8_t *k = kernel_blob;
    uint64_t klen = (uint64_t)(kernel_blob_end - kernel_blob);
    uint64_t load, entry, img_end, kend;
    if (klen < 64 || k[0] != 'V' || k[1] != 'B' || k[7] != 'L') { say("bad kernel\n"); return 1; }
    memcpy(&load, k + 8, 8); memcpy(&entry, k + 16, 8); memcpy(&img_end, k + 24, 8); memcpy(&kend, k + 32, 8);
    if (img_end - load > klen || kend < img_end) { say("bad kernel header\n"); return 1; }

    struct bootinfo *bi;
    if (bs->alloc_pool(2, sizeof *bi, (void **)&bi)) { say("no memory\n"); return 1; }
    memset(bi, 0, sizeof *bi);
    bi->magic = 0x49424256u;
    bi->type = 2;

    GOP *gop = 0;
    if (!bs->locate_protocol(&gop_guid, 0, (void **)&gop) && gop && gop->mode && gop->mode->info) {
        GOPINFO *in = gop->mode->info;
        if (in->format == 0 || in->format == 1) {
            bi->fb_base = gop->mode->fb_base;
            bi->fb_w = in->hres; bi->fb_h = in->vres;
            bi->fb_pitch = in->pixels_per_line * 4; bi->fb_bpp = 32;
            bi->fb_fmt = in->format;
        }
    }
    for (UINTN i = 0; i < st->ncfg; i++)
        if (guid_eq(&st->cfg[i].guid, &acpi20_guid)) bi->rsdp = (uint64_t)(uintptr_t)st->cfg[i].table;
    if (!bi->rsdp)
        for (UINTN i = 0; i < st->ncfg; i++)
            if (guid_eq(&st->cfg[i].guid, &acpi10_guid)) bi->rsdp = (uint64_t)(uintptr_t)st->cfg[i].table;

    uint64_t tramp = 0x9FFFF;
    if (bs->alloc_pages(1, 2, 1, &tramp) == 0 && tramp < 0x100000) bi->tramp = (uint32_t)tramp;
    else say("no page below 1 MB: one CPU only\n");

    uint64_t kpages = (kend - load + 4095) / 4096, kaddr = load;
    int have_k = bs->alloc_pages(2, 2, kpages, &kaddr) == 0;

    uint64_t img_lo = 0, img_hi = 0;
    LOADED_IMAGE *li = 0;
    if (!bs->handle_protocol(image, &li_guid, (void **)&li) && li) {
        img_lo = (uint64_t)(uintptr_t)li->base;
        img_hi = img_lo + li->size;
    }

    UINTN msize = 0, key = 0, dsize = 0;
    uint32_t dver = 0;
    MEMDESC *map = 0;
    bs->get_memory_map(&msize, 0, &key, &dsize, &dver);
    msize += 16 * (dsize ? dsize : 48);
    if (bs->alloc_pool(2, msize, (void **)&map)) { say("no memory\n"); return 1; }
    UINTN cap = msize;
    if (bs->get_memory_map(&msize, map, &key, &dsize, &dver)) { say("GetMemoryMap failed\n"); return 1; }
    if (!have_k && !range_free(map, msize, dsize, load, load + kpages * 4096, img_lo, img_hi)) {
        say_hex("the kernel's range is in use at ", load);
        return 1;
    }
    say("starting the kernel\n");
    if (bs->exit_boot_services(image, key)) {
        msize = cap;                               /* the map changed: once more */
        if (bs->get_memory_map(&msize, map, &key, &dsize, &dver) || bs->exit_boot_services(image, key)) {
            say("ExitBootServices failed\n");
            return 1;
        }
    }
    /* no firmware calls from here on */
    __asm__ volatile("cli");
    uint32_t n = 0;
    for (UINTN o = 0; o + dsize <= msize; o += dsize) {
        MEMDESC *d = (MEMDESC *)((uint8_t *)map + o);
        uint32_t t = efi_type(d->type);
        uint64_t b = d->phys, l = d->pages * 4096;
        if (n && bi->mem[n - 1].type == t && bi->mem[n - 1].base + bi->mem[n - 1].len == b) { bi->mem[n - 1].len += l; continue; }
        if (n >= 128) {                            /* full: keep the larger usable ranges */
            if (t != 1) continue;
            uint32_t s = 0;
            for (uint32_t j = 1; j < n; j++) if (bi->mem[j].len < bi->mem[s].len) s = j;
            if (bi->mem[s].len >= l) continue;
            bi->mem[s].base = b; bi->mem[s].len = l; bi->mem[s].type = t;
            continue;
        }
        bi->mem[n].base = b; bi->mem[n].len = l; bi->mem[n].type = t; bi->mem[n].attr = 1;
        n++;
    }
    bi->nmem = n;
    memcpy((void *)(uintptr_t)load, k, img_end - load);
    __asm__ volatile("mov %0, %%rdi; jmp *%1" : : "r"((uint64_t)(uintptr_t)bi), "r"(entry) : "rdi", "memory");
    for (;;) __asm__ volatile("hlt");
}
