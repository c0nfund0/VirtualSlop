/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bus.h - the device bus: I/O port and memory-mapped ranges.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_BUS_H
#define VSLOP_CORE_BUS_H
#include "core/base.h"

int bus_add_port(uint16_t lo, uint16_t hi, uint32_t (*in)(void *, uint16_t, int), void (*out)(void *, uint16_t, int, uint32_t), void *ctx);
void bus_move_port(int h, uint16_t lo, uint16_t hi);
extern int g_iotrace;
uint32_t bus_in(uint16_t p, int sz);
void bus_out(uint16_t p, int sz, uint32_t v);

/* Memory-mapped devices: any guest-physical range outside RAM. The platform
 * decodes the guest's instruction (KVM does it itself, Windows through the
 * WHP emulator) and calls mmio_read()/mmio_write() with the address and an
 * access size of 1, 2, 4 or 8 bytes. Unclaimed reads return all ones and
 * unclaimed writes are dropped, as on a PC; the first few are reported. */
typedef struct {
    uint64_t lo, hi;
    uint64_t (*rd)(void *ctx, uint64_t addr, int size);
    void (*wr)(void *ctx, uint64_t addr, int size, uint64_t val);
    void *ctx;
} MmioDev;
int bus_add_mmio(uint64_t lo, uint64_t hi, uint64_t (*rd)(void *, uint64_t, int), void (*wr)(void *, uint64_t, int, uint64_t), void *ctx);
void bus_move_mmio(int h, uint64_t lo, uint64_t hi);
MmioDev *mmio_find(uint64_t a);
uint64_t mmio_read(uint64_t a, int sz);
void mmio_write(uint64_t a, int sz, uint64_t v);
void debugcon_register(void);

#endif /* VSLOP_CORE_BUS_H */
