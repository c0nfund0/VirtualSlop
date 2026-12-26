/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * nic.h - the benchmark OS's network card drivers (nic.c), used by the
 * network tests (net.c). Polling only: the card's interrupts stay off and
 * the drivers look at their rings in memory, so receiving costs no VM exit;
 * sending costs one doorbell write per frame (TDT / the virtio notify),
 * as a driver without batching does.
 *
 *   Intel e1000 family, legacy descriptors: 82540EM (8086:100E, VirtualBox,
 *     QEMU, VMware "e1000"), 82545EM (100F), 82543GC (1004), 82574L
 *     (10D3, vslop, VMware "e1000e", QEMU "e1000e")
 *   virtio-net: modern (1AF4:1041, or 1000 with the virtio 1 capabilities)
 *     and legacy (1AF4:1000 with only the I/O BAR, e.g. VirtualBox)
 */
#ifndef VSLBENCH64_NIC_H
#define VSLBENCH64_NIC_H
#include <stdint.h>

#define NIC_FRAME_MAX 1514          /* without the CRC */

struct nic_info {
    char model[40];                 /* "e1000e 82574L", "virtio-net modern", ... */
    char driver[24];                /* "e1000-legacy", "virtio-modern", "virtio-legacy" */
    uint16_t ven, dev;
    uint8_t bus, slot, fn;
    uint8_t mac[6];
};

/* find and start the first supported card: 0, or -1 with the reason */
int nic_init(struct nic_info *ni, char *why, unsigned whyn);
/* queue one frame (14..NIC_FRAME_MAX bytes) and ring the doorbell: 0, or
 * -1 while the transmit ring is full (nic_poll() frees it) */
int nic_send(const void *frame, uint32_t len);
/* hand every received frame to fn (at most `max`), recycle the buffers and
 * reclaim sent ones; the number handed on */
int nic_poll(void (*fn)(const uint8_t *frame, uint32_t len), int max);
/* n doorbell writes on the idle transmit ring (no frame queued): the cost
 * of one exit to the card's emulation */
void nic_doorbell(uint64_t n);

#endif /* VSLBENCH64_NIC_H */
