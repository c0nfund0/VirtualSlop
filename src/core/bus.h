/* SPDX-License-Identifier: GPL-3.0-or-later */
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

/* Quick ports: a port a CPU thread may answer without the device lock
 * (machine_quick_io()), as long as the device that registered it is still
 * the one bus_in()/bus_out() would call there - or, with h = -1, no device
 * claims it. The answer stays valid across BAR moves: every
 * bus_add_port()/bus_move_port()/bus_quick_set() checks each slot again.
 *   bus_quick_add(h, write)  a slot for device h's reads (write 0) or
 *                            writes (1); -1 = no room. Lock held.
 *   bus_quick_set(slot, p)   the slot's port is now p (0: none). Lock held.
 *   bus_quick_port(slot)     any thread: the port, or 0 while another
 *                            device (or none, or a second one) has it */
int bus_quick_add(int h, int write);
void bus_quick_set(int slot, uint16_t port);
uint16_t bus_quick_port(int slot);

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
