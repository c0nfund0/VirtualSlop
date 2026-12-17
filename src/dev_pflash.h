/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_pflash.h - the UEFI variable store as a CFI flash chip (-bios-vars).
 *
 * OVMF keeps its UEFI variables (boot entries, Secure Boot keys) in the
 * lowest part of its firmware image, the "varstore" firmware volume. On
 * QEMU that part is a flash chip (QEMU's pflash_cfi01, Intel command set),
 * and OVMF's QemuFlashFvbServicesRuntimeDxe only writes variables there if
 * the chip answers flash commands; on plain memory it keeps them in RAM
 * and they are gone at the next start. This file is that chip: a pure
 * state machine over a byte buffer, no host or hypervisor calls, so the
 * unit test and the fuzz target (tests/test_fw_vars.c,
 * tests/fuzz/fuzz_pflash.c) run it as it is. dev_fw.h puts it on the
 * memory bus and saves the buffer to the -bios-vars file.
 *
 * What OVMF does with it (OvmfPkg/QemuFlashFvbServicesRuntimeDxe/QemuFlash.c):
 *   detection: at a byte that is not 00h/50h/70h, write 50h (clear status)
 *     and read: flash returns the array byte again (RAM would return 50h);
 *     then write 70h (read status) and read: flash returns status 00h,
 *     then write FFh (read array).
 *   write:     per byte, 10h (program) then the byte; FFh at the end.
 *   erase:     20h then D0h at the block's start; status is read back.
 * Reads in array mode return the bytes; any write is a command. Only
 * what OVMF and a CFI query need is here, as QEMU's model does:
 *   00h/FFh/F0h read array, 10h/40h program, 20h/28h + D0h block erase,
 *   50h clear status, 60h + 01h/D0h/2Fh lock bits (accepted, no effect),
 *   70h read status, 90h read identifier, 98h CFI query.
 * Programming stores the value as QEMU does, not AND-ing it the way real
 * flash cells work: OVMF always writes old & new itself.
 *
 * Hostile guest: every access is clipped to the buffer (offsets come from
 * the bus range check, and again here), access sizes are 1..8, unknown
 * commands go back to array mode. Nothing returns host addresses.
 */
#ifndef DEV_PFLASH_H
#define DEV_PFLASH_H

#define PFLASH_BLOCK 4096u   /* OVMF's PcdOvmfFirmwareBlockSize; erase unit */

typedef struct {
    uint8_t *mem;        /* the varstore bytes, len of them */
    uint32_t len;        /* a multiple of PFLASH_BLOCK */
    uint8_t cmd;         /* last command: decides what reads return */
    uint8_t wcycle;      /* 1 = the command waits for its second write */
    uint8_t status;      /* status register: 80h ready, 10h/20h errors */
    uint32_t writes;     /* bytes programmed or erased since pflash_take_dirty() */
} PFlash;

static void pflash_init(PFlash *f, uint8_t *mem, uint32_t len)
{
    f->mem = mem; f->len = len;
    f->cmd = 0xFF; f->wcycle = 0; f->status = 0x80; f->writes = 0;
}
/* A machine reset puts the chip back into read-array mode; the bytes stay. */
static void pflash_reset(PFlash *f) { f->cmd = 0xFF; f->wcycle = 0; f->status = 0x80; }

/* The CFI query table (98h), byte-wide device: index = offset. */
static uint8_t pflash_cfi(const PFlash *f, uint32_t off)
{
    uint32_t blocks = f->len / PFLASH_BLOCK;
    unsigned sizebits = 0;
    while (sizebits < 31 && (1u << sizebits) < f->len) sizebits++;
    switch (off) {
    case 0x10: return 'Q';
    case 0x11: return 'R';
    case 0x12: return 'Y';
    case 0x13: return 0x01;   /* Intel/Sharp extended command set */
    case 0x15: return 0x31;   /* its extended table */
    case 0x1B: return 0x45;   /* Vcc min/max, Vpp none */
    case 0x1C: return 0x55;
    case 0x1F: return 0x07;   /* typical byte program 2^7 us */
    case 0x21: return 0x0A;   /* typical block erase 2^10 ms */
    case 0x23: return 0x04;   /* maximum timeouts, x2^n */
    case 0x25: return 0x04;
    case 0x27: return (uint8_t)sizebits;             /* device size 2^n bytes */
    case 0x2C: return 0x01;                      /* one erase block region */
    case 0x2D: return (uint8_t)((blocks - 1) & 0xFF);
    case 0x2E: return (uint8_t)((blocks - 1) >> 8);
    case 0x2F: return (uint8_t)((PFLASH_BLOCK >> 8) & 0xFF);
    case 0x30: return (uint8_t)(PFLASH_BLOCK >> 16);
    case 0x31: return 'P';
    case 0x32: return 'R';
    case 0x33: return 'I';
    case 0x34: return '1';
    case 0x35: return '0';
    default: return 0;
    }
}

/* Read size (1..8) bytes at off, little-endian. */
static uint64_t pflash_read(PFlash *f, uint32_t off, int size)
{
    if (size < 1 || size > 8) size = 1;
    uint64_t v = 0;
    switch (f->cmd) {
    case 0x00: case 0xFF:   /* array */
        for (int i = size - 1; i >= 0; i--) {
            uint64_t o = (uint64_t)off + (uint64_t)i;
            v = (v << 8) | (o < f->len ? f->mem[o] : 0xFF);
        }
        return v;
    case 0x90:              /* identifier: manufacturer, device */
        return (off & 0xFF) == 0 ? 0x89 : (off & 0xFF) == 1 ? 0x18 : 0;
    case 0x98:              /* CFI query */
        for (int i = size - 1; i >= 0; i--) v = (v << 8) | pflash_cfi(f, (off + (uint32_t)i) & 0xFF);
        return v;
    default:                /* program, erase, lock, status: the status register */
        return f->status;
    }
}

static void pflash_array(PFlash *f) { f->cmd = 0xFF; f->wcycle = 0; }

/* A write of size (1..8) bytes at off: a command, or a command's data. */
static void pflash_write(PFlash *f, uint32_t off, int size, uint64_t val)
{
    if (size < 1 || size > 8) size = 1;
    uint8_t c = (uint8_t)val;
    if (f->wcycle) {
        f->wcycle = 0;
        switch (f->cmd) {
        case 0x10: case 0x40:   /* program: this write is the data */
            for (int i = 0; i < size; i++) {
                uint64_t o = (uint64_t)off + (uint64_t)i;
                if (o < f->len) { f->mem[o] = (uint8_t)(val >> (8 * i)); f->writes++; }
                else f->status |= 0x10;   /* programming error */
            }
            f->status |= 0x80;
            return;             /* reads now return status, until FFh */
        case 0x20: case 0x28:   /* erase: needs the confirm */
            if (c == 0xD0 && off < f->len) {
                uint32_t b = off & ~(PFLASH_BLOCK - 1);
                memset(f->mem + b, 0xFF, PFLASH_BLOCK);   /* len is whole blocks */
                f->writes += PFLASH_BLOCK;
                f->status |= 0x80;
                return;
            }
            if (c != 0xFF) f->status |= 0x30;   /* command sequence error */
            pflash_array(f);
            return;
        case 0x60:              /* lock bits: accepted, nothing is locked */
            if (c == 0x01 || c == 0xD0 || c == 0x2F) { f->status |= 0x80; f->cmd = 0x70; return; }
            pflash_array(f);
            return;
        default:
            pflash_array(f);
            return;
        }
    }
    switch (c) {
    case 0x00: case 0xFF: case 0xF0:
        pflash_array(f);
        return;
    case 0x10: case 0x40: case 0x20: case 0x28: case 0x60:
        f->cmd = c; f->wcycle = 1;
        return;
    case 0x50:                  /* clear status, back to the array (QEMU does) */
        f->status = 0;
        pflash_array(f);
        return;
    case 0x70: case 0x90: case 0x98:
        f->cmd = c;
        return;
    default:                    /* E8h write-to-buffer and the rest: not here */
        pflash_array(f);
        return;
    }
}

/* Bytes changed since the last call; the caller saves when it is not 0. */
static uint32_t pflash_take_dirty(PFlash *f) { uint32_t n = f->writes; f->writes = 0; return n; }

#endif
