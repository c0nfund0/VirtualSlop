/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_smbios.h - SMBIOS (DMI) tables: what the machine is, for the OS.
 *
 * Included by vslop_core.h (before dev_fwcfg.h). Built at every reset from
 * the machine's configuration: RAM, CPU count, the -uuid option.
 *
 *   type 0    BIOS information - built-in BIOS only; a UEFI firmware (OVMF)
 *             adds its own when the tables have none
 *   type 1    system: manufacturer, product, serial, UUID (-uuid; all
 *             zeros = "not set", as on QEMU without -uuid)
 *   type 3    chassis
 *   type 4    one processor package with -smp cores, one thread each
 *             (the same topology as CPUID: cpu_topo.h)
 *   type 16   the physical memory array
 *   type 17   memory devices: one "DIMM" per 16 GB of RAM, as QEMU does;
 *             bigger DIMMs past 64 of them (1 TB), so the table stays small
 *   type 19   where RAM is: below 4 GB, and from 4 GB up
 *   type 32   boot status; type 127 the end
 *
 * Windows reads 16/17/19 for "installed memory" (its setup logged "Failed
 * to compute installed memory" without them) and type 1 for the machine's
 * identity.
 *
 * Handed over two ways:
 *  - UEFI firmware (-bios): fw_cfg files etc/smbios/smbios-tables (the
 *    structures) and etc/smbios/smbios-anchor (an SMBIOS 3.0 entry point,
 *    24 bytes, whose table size must equal the tables file's size; OVMF's
 *    SmbiosPlatformDxe checks that and installs the structures).
 *  - Built-in BIOS and Linux direct boot: the structures at SMB_TABLE and
 *    both a 3.0 ("_SM3_") and a 2.1 ("_SM_") entry point in the F segment,
 *    where an OS without UEFI searches (16-byte aligned, F0000h-FFFFFh).
 *
 * Not done: type 0's ROM details for -bios (OVMF's), processor ID/speeds
 * from the host CPU (the machine makes no CPUID calls; the ID is zero),
 * types 2 (baseboard), 11 (OEM strings) and 41 (onboard devices).
 *
 * The builder (smbios_build) uses only its arguments, so tests/test_smbios.c
 * drives it without the machine (SMBIOS_STANDALONE).
 */
#ifndef DEV_SMBIOS_H
#define DEV_SMBIOS_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t ram_low;        /* bytes of RAM from address 0 */
    uint64_t ram_high;       /* bytes of RAM from ram_high_base */
    uint64_t ram_high_base;
    int ncpu;
    uint8_t uuid[16];        /* in text order: 00112233-4455-6677-8899-aabbccddeeff */
    int bios_info;           /* add type 0 (the built-in BIOS) */
} SmbiosConfig;

#define SMB_DIMM_MAX (16ull << 30)    /* bytes per type 17 device ... */
#define SMB_DIMMS 64                  /* ... doubled until at most this many */
#define SMB_TABLE  0xF2000u           /* built-in BIOS: the structures ... */
#define SMB_TABLE_MAX 0x2000u         /* ... up to 8 KB (to F4000h) */
#define SMB_EP3    0xF1000u           /* entry points, 16-byte aligned */
#define SMB_EP21   0xF1020u

typedef struct {
    uint8_t *buf;
    uint32_t cap, len, start;         /* start: the open structure */
    uint16_t count, maxsize, handle;
    int overflow;
} SmbW;

static void smb_put(SmbW *w, const void *p, uint32_t n)
{
    if (w->overflow || n > w->cap - w->len) { w->overflow = 1; return; }
    memcpy(w->buf + w->len, p, n);
    w->len += n;
}
static void smb_u8(SmbW *w, uint8_t v) { smb_put(w, &v, 1); }
static void smb_u16(SmbW *w, uint16_t v) { uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; smb_put(w, b, 2); }
static void smb_u32(SmbW *w, uint32_t v) { smb_u16(w, (uint16_t)v); smb_u16(w, (uint16_t)(v >> 16)); }
static void smb_u64(SmbW *w, uint64_t v) { smb_u32(w, (uint32_t)v); smb_u32(w, (uint32_t)(v >> 32)); }

/* A structure: its formatted part (type, length, handle, then the fields the
 * caller writes), then its strings. Returns the handle. */
static uint16_t smb_begin(SmbW *w, uint8_t type, uint8_t len)
{
    w->start = w->len;
    smb_u8(w, type); smb_u8(w, len); smb_u16(w, w->handle);
    return w->handle++;
}
/* Strings 1..n (NULL or "" ends the list); a structure without strings ends
 * with two zero bytes. Checks the formatted length the caller declared. */
static void smb_end(SmbW *w, const char *const *s, int n)
{
    if (!w->overflow && w->len - w->start != w->buf[w->start + 1]) w->overflow = 2;   /* a builder bug */
    int any = 0;
    for (int i = 0; i < n; i++) {
        if (!s[i] || !s[i][0]) continue;
        smb_put(w, s[i], (uint32_t)strlen(s[i]) + 1);
        any = 1;
    }
    if (!any) smb_u8(w, 0);
    smb_u8(w, 0);
    if (w->overflow) return;
    w->count++;
    if (w->len - w->start > w->maxsize) w->maxsize = (uint16_t)(w->len - w->start);
}

static void smb_uuid_text(const uint8_t u[16], char out[37])
{
    static const char hx[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hx[u[i] >> 4]; out[o++] = hx[u[i] & 15];
    }
    out[o] = 0;
}

/* "00112233-4455-6677-8899-aabbccddeeff" (braces allowed) -> 16 bytes in
 * text order. 1 on success. */
static int smbios_uuid_parse(const char *s, uint8_t u[16])
{
    size_t n = strlen(s);
    if (n == 38 && s[0] == '{' && s[37] == '}') { s++; n = 36; }
    if (n != 36) return 0;
    int b = 0;
    for (int i = 0; i < 36; i++) {
        char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return 0; continue; }
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return 0;
        if (b & 1) u[b / 2] = (uint8_t)(u[b / 2] | v); else u[b / 2] = (uint8_t)(v << 4);
        b++;
    }
    return 1;
}

static void smb_type0(SmbW *w)
{
    smb_begin(w, 0, 0x18);
    smb_u8(w, 1); smb_u8(w, 2);                     /* vendor, version */
    smb_u16(w, 0xF000);                             /* starting segment */
    smb_u8(w, 3);                                   /* release date */
    smb_u8(w, 0);                                   /* ROM size: 64 KB */
    smb_u64(w, 1ull << 7 | 1ull << 15 | 1ull << 16 | 1ull << 19);   /* PCI, CD boot, selectable boot, EDD */
    smb_u8(w, 0x01);                                /* ACPI */
    smb_u8(w, 0x10);                                /* this is a virtual machine */
    smb_u8(w, 1); smb_u8(w, 0);                     /* BIOS release 1.0 */
    smb_u8(w, 0xFF); smb_u8(w, 0xFF);               /* no embedded controller */
    const char *s[] = { "VirtualSlop", "vslop built-in BIOS", "12/17/2026" };
    smb_end(w, s, 3);
}

static void smb_type1(SmbW *w, const uint8_t u[16], const char *serial)
{
    smb_begin(w, 1, 0x1B);
    smb_u8(w, 1); smb_u8(w, 2); smb_u8(w, 3); smb_u8(w, serial[0] ? 4 : 0);
    /* SMBIOS 2.6+: the first three fields little-endian, the rest as written */
    const uint8_t le[16] = { u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6],
                             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15] };
    smb_put(w, le, 16);
    smb_u8(w, 6);                                   /* woken by the power switch */
    smb_u8(w, 0); smb_u8(w, 5);                     /* SKU none, family */
    const char *s[] = { "VirtualSlop", "vslop PC", "1", serial, "Virtual Machine" };
    smb_end(w, s, 5);
}

static void smb_type3(SmbW *w)
{
    smb_begin(w, 3, 0x15);
    smb_u8(w, 1);                                   /* manufacturer */
    smb_u8(w, 0x01);                                /* type: other */
    smb_u8(w, 0); smb_u8(w, 0); smb_u8(w, 0);       /* version, serial, asset tag */
    smb_u8(w, 3); smb_u8(w, 3); smb_u8(w, 3);       /* boot-up, power supply, thermal: safe */
    smb_u8(w, 2);                                   /* security: unknown */
    smb_u32(w, 0);                                  /* OEM-defined */
    smb_u8(w, 0); smb_u8(w, 0);                     /* height, power cords */
    smb_u8(w, 0); smb_u8(w, 0);                     /* no contained elements */
    const char *s[] = { "VirtualSlop" };
    smb_end(w, s, 1);
}

static void smb_type4(SmbW *w, int ncpu)
{
    uint16_t n = (uint16_t)ncpu;
    uint8_t n8 = ncpu > 255 ? 0xFF : (uint8_t)ncpu;
    smb_begin(w, 4, 0x30);
    smb_u8(w, 1);                                   /* socket designation */
    smb_u8(w, 3);                                   /* central processor */
    smb_u8(w, 0x01);                                /* family: other */
    smb_u8(w, 2);                                   /* manufacturer */
    smb_u64(w, 0);                                  /* processor ID: not known here */
    smb_u8(w, 3);                                   /* version */
    smb_u8(w, 0);                                   /* voltage: unknown */
    smb_u16(w, 0);                                  /* external clock: unknown */
    smb_u16(w, 2000); smb_u16(w, 2000);             /* max and current speed, MHz (nominal) */
    smb_u8(w, 0x41);                                /* populated, enabled */
    smb_u8(w, 0x01);                                /* upgrade: other */
    smb_u16(w, 0xFFFF); smb_u16(w, 0xFFFF); smb_u16(w, 0xFFFF);   /* no cache structures */
    smb_u8(w, 0); smb_u8(w, 0); smb_u8(w, 0);       /* serial, asset tag, part number */
    smb_u8(w, n8); smb_u8(w, n8); smb_u8(w, n8);    /* cores, enabled, threads */
    smb_u16(w, (uint16_t)(1u << 2 | (ncpu > 1 ? 1u << 3 : 0)));   /* 64-bit; multi-core */
    smb_u16(w, 0x01);                               /* family 2 */
    smb_u16(w, n); smb_u16(w, n); smb_u16(w, n);    /* core/enabled/thread counts 2 */
    const char *s[] = { "CPU 0", "VirtualSlop", "vslop virtual CPU" };
    smb_end(w, s, 3);
}

static uint16_t smb_type16(SmbW *w, uint64_t total, uint16_t ndev)
{
    uint64_t kb = total >> 10;
    uint16_t h = smb_begin(w, 16, 0x17);
    smb_u8(w, 0x03);                                /* location: system board */
    smb_u8(w, 0x03);                                /* use: system memory */
    smb_u8(w, 0x03);                                /* error correction: none */
    smb_u32(w, kb < 0x80000000u ? (uint32_t)kb : 0x80000000u);   /* max capacity, KB */
    smb_u16(w, 0xFFFE);                             /* no error information */
    smb_u16(w, ndev);
    smb_u64(w, kb < 0x80000000u ? 0 : total);       /* extended max capacity, bytes */
    smb_end(w, NULL, 0);
    return h;
}

static void smb_type17(SmbW *w, uint16_t array, uint64_t bytes, int i)
{
    uint64_t mb = bytes >> 20;
    char loc[16];
    snprintf(loc, sizeof loc, "DIMM %d", i);
    smb_begin(w, 17, 0x28);
    smb_u16(w, array);
    smb_u16(w, 0xFFFE);                             /* no error information */
    smb_u16(w, 64); smb_u16(w, 64);                 /* total and data width */
    smb_u16(w, mb < 0x7FFF ? (uint16_t)mb : 0x7FFF);   /* size, MB; 7FFFh: see extended */
    smb_u8(w, 0x09);                                /* form factor: DIMM */
    smb_u8(w, 0);                                   /* not in a set */
    smb_u8(w, 1); smb_u8(w, 0);                     /* device locator; no bank locator */
    smb_u8(w, 0x07);                                /* type: RAM */
    smb_u16(w, 0x0002);                             /* detail: other */
    smb_u16(w, 0);                                  /* speed: unknown */
    smb_u8(w, 2); smb_u8(w, 0); smb_u8(w, 0); smb_u8(w, 0);   /* manufacturer; serial, asset, part */
    smb_u8(w, 0);                                   /* attributes: rank unknown */
    smb_u32(w, mb < 0x7FFF ? 0 : (uint32_t)mb);     /* extended size, MB */
    smb_u16(w, 0);                                  /* configured speed */
    smb_u16(w, 0); smb_u16(w, 0); smb_u16(w, 0);    /* voltages: unknown */
    const char *s[] = { loc, "VirtualSlop" };
    smb_end(w, s, 2);
}

/* A RAM range [start, start + bytes) in type 19's KB fields, with the
 * 64-bit extended fields once the range reaches 4 TB. */
static void smb_type19(SmbW *w, uint16_t array, uint64_t start, uint64_t bytes, uint8_t width)
{
    uint64_t end = start + bytes - 1;
    int ext = (end >> 10) >= 0xFFFFFFFFull;
    smb_begin(w, 19, 0x1F);
    smb_u32(w, ext ? 0xFFFFFFFFu : (uint32_t)(start >> 10));
    smb_u32(w, ext ? 0xFFFFFFFFu : (uint32_t)(end >> 10));
    smb_u16(w, array);
    smb_u8(w, width);                               /* devices that form a row */
    smb_u64(w, ext ? start : 0);
    smb_u64(w, ext ? end : 0);
    smb_end(w, NULL, 0);
}

/* Build the structures into buf (cap bytes). Returns the length, or 0 if
 * they do not fit; *count and *maxsize for the 2.1 entry point. */
static uint32_t smbios_build(const SmbiosConfig *c, uint8_t *buf, uint32_t cap, uint16_t *count, uint16_t *maxsize)
{
    SmbW w = { buf, cap, 0, 0, 0, 0, 0, 0 };
    char serial[48] = "";
    static const uint8_t zero[16];
    if (memcmp(c->uuid, zero, 16)) {                /* a serial number from the UUID, as VMs often do */
        char t[37];
        smb_uuid_text(c->uuid, t);
        snprintf(serial, sizeof serial, "VSLOP-%.8s%.4s", t, t + 9);
    }
    uint64_t total = c->ram_low + c->ram_high;
    uint64_t dimm = SMB_DIMM_MAX;
    while (total / dimm >= SMB_DIMMS) dimm *= 2;
    uint16_t ndev = (uint16_t)((total + dimm - 1) / dimm);
    if (!ndev) ndev = 1;

    if (c->bios_info) smb_type0(&w);
    smb_type1(&w, c->uuid, serial);
    smb_type3(&w);
    smb_type4(&w, c->ncpu < 1 ? 1 : c->ncpu);
    uint16_t arr = smb_type16(&w, total, ndev);
    uint64_t left = total;
    for (int i = 0; i < ndev; i++) {
        uint64_t sz = left < dimm ? left : dimm;
        smb_type17(&w, arr, sz, i);
        left -= sz;
    }
    uint8_t width = ndev > 255 ? 255 : (uint8_t)ndev;
    if (c->ram_low) smb_type19(&w, arr, 0, c->ram_low, width);
    if (c->ram_high) smb_type19(&w, arr, c->ram_high_base, c->ram_high, width);
    smb_begin(&w, 32, 0x0B);
    smb_u32(&w, 0); smb_u16(&w, 0);                 /* reserved */
    smb_u8(&w, 0);                                  /* no errors at boot */
    smb_end(&w, NULL, 0);
    smb_begin(&w, 127, 4);
    smb_end(&w, NULL, 0);
    if (w.overflow) return 0;
    *count = w.count;
    *maxsize = w.maxsize;
    return w.len;
}

static uint8_t smb_sum(const uint8_t *p, uint32_t n)
{
    uint8_t s = 0;
    while (n--) s = (uint8_t)(s + *p++);
    return s;
}

/* SMBIOS 3.0 entry point (24 bytes) for tables of len bytes at addr. */
static void smbios_ep3(uint8_t e[24], uint32_t len, uint64_t addr)
{
    memset(e, 0, 24);
    memcpy(e, "_SM3_", 5);
    e[6] = 24; e[7] = 3; e[8] = 0; e[9] = 0;        /* length, version 3.0, docrev */
    e[10] = 1;                                      /* entry point revision: 3.0 */
    memcpy(e + 12, &len, 4);                        /* table maximum size */
    memcpy(e + 16, &addr, 8);
    e[5] = (uint8_t)-smb_sum(e, 24);
}

/* SMBIOS 2.1 entry point (31 bytes, "_SM_" + "_DMI_"), version 2.8. */
static void smbios_ep21(uint8_t e[31], uint32_t len, uint32_t addr, uint16_t count, uint16_t maxsize)
{
    memset(e, 0, 31);
    memcpy(e, "_SM_", 4);
    e[5] = 31; e[6] = 2; e[7] = 8;
    memcpy(e + 8, &maxsize, 2);
    memcpy(e + 16, "_DMI_", 5);
    uint16_t l16 = (uint16_t)len;
    memcpy(e + 22, &l16, 2);
    memcpy(e + 24, &addr, 4);
    memcpy(e + 28, &count, 2);
    e[30] = 0x28;                                   /* BCD 2.8 */
    e[21] = (uint8_t)-smb_sum(e + 16, 15);          /* intermediate checksum */
    e[4] = (uint8_t)-smb_sum(e, 31);
}

#ifndef SMBIOS_STANDALONE
/* The machine's side: its configuration in, fw_cfg files or guest memory out. */
static uint8_t g_uuid[16];                          /* -uuid; zeros: not set */

static uint32_t smbios_machine(uint8_t *buf, uint32_t cap, int bios_info, uint16_t *count, uint16_t *maxsize)
{
    SmbiosConfig c;
    memset(&c, 0, sizeof c);
    c.ram_low = ram_size; c.ram_high = ram_high; c.ram_high_base = RAM_HIGH_BASE;
    c.ncpu = g_ncpu; c.bios_info = bios_info;
    memcpy(c.uuid, g_uuid, 16);
    uint32_t n = smbios_build(&c, buf, cap, count, maxsize);
    if (!n) die("SMBIOS tables do not fit");        /* configuration only; never guest input */
    return n;
}

/* For a UEFI firmware (dev_fwcfg.h). */
static void smbios_fwcfg_files(void (*add)(const char *, const void *, uint32_t))
{
    static uint8_t t[16384];
    uint16_t count, maxsize;
    uint32_t n = smbios_machine(t, sizeof t, 0, &count, &maxsize);
    uint8_t ep[24];
    smbios_ep3(ep, n, 0);                           /* the firmware places the tables */
    add("etc/smbios/smbios-tables", t, n);
    add("etc/smbios/smbios-anchor", ep, sizeof ep);
}

/* Built-in BIOS and Linux direct boot: in the reserved F segment. */
static void smbios_tables_write(void)
{
    uint16_t count, maxsize;
    uint8_t *t = gpa_fixed(SMB_TABLE, SMB_TABLE_MAX);
    uint32_t n = smbios_machine(t, SMB_TABLE_MAX, 1, &count, &maxsize);
    smbios_ep3(gpa_fixed(SMB_EP3, 24), n, SMB_TABLE);
    smbios_ep21(gpa_fixed(SMB_EP21, 31), n, SMB_TABLE, count, maxsize);
}
#endif
#endif
