/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_pflash.c - see dev_pflash.h. */
#include "dev/dev_pflash.h"

void pflash_init(PFlash *f, uint8_t *mem, uint32_t len)
{
    f->mem = mem; f->len = len;
    f->cmd = 0xFF; f->wcycle = 0; f->status = 0x80; f->writes = 0;
}
/* A machine reset puts the chip back into read-array mode; the bytes stay. */
void pflash_reset(PFlash *f) { f->cmd = 0xFF; f->wcycle = 0; f->status = 0x80; }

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
uint64_t pflash_read(PFlash *f, uint32_t off, int size)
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
void pflash_write(PFlash *f, uint32_t off, int size, uint64_t val)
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
uint32_t pflash_take_dirty(PFlash *f) { uint32_t n = f->writes; f->writes = 0; return n; }
