/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_serial.h - virtio-serial (virtio console with MULTIPORT), the
 * pipe to the guest agent (-agent; src/ctl/agent.c, docs/GUEST_AGENT.md).
 * Written from the OASIS virtio 1.2 specification, section 5.3 (console
 * device); no code from other emulators.
 *
 * What the guest sees: PCI 00:06.0, 1AF4:1043, class 0780h (communication,
 * other), dev_virtio.h's modern transport (BAR0, MSI-X).
 *   features: MULTIPORT only (no SIZE, no EMERG_WRITE).
 *   config: cols 0, rows 0, max_nr_ports 2, emerg_wr 0.
 *   queues: 0/1 port 0 receive/transmit (port 0 is never added: QEMU keeps
 *   it for a console, and the guest drivers expect named ports from 1), 2/3
 *   control receive/transmit, 4/5 port 1 receive/transmit.
 *   One port, id 1, named AGP_PORT_NAME ("org.virtualslop.agent.0"); the
 *   host side is always connected (PORT_OPEN 1 once the driver says the
 *   port is ready), so the guest's writes never wait for it.
 * Control messages handled from the driver: DEVICE_READY (then DEVICE_ADD
 * of port 1), PORT_READY (then PORT_NAME and PORT_OPEN), PORT_OPEN (the
 * guest program opened or closed the port). Others are ignored. No
 * console port, no resize, no hot-unplug.
 *
 * The bytes go to and from a backend (VserBackend: src/ctl/agent.c), which
 * this module does not know otherwise.
 *
 * Security (the guest writes the rings and every control message):
 *  - dev_virtio.h's checks on queues and chains apply;
 *  - a control message is read once into a local copy and only its id,
 *    event and value are used (8 bytes; anything longer is ignored);
 *  - a transmit chain longer than VSER_CHAIN_MAX is not read: the backend
 *    is told bytes were lost (its session ends); per kick at most one
 *    queue's worth of chains is taken, the rest at the next poll;
 *  - control messages to the driver wait in a queue of VSER_CQ entries
 *    while it has no buffers; the driver cannot make it grow.
 * Snapshots: the transport and the port state (snap_save_vser()).
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_SERIAL_H
#define VSLOP_DEV_DEV_VIRTIO_SERIAL_H
#include "core/base.h"
#include "dev/dev_virtio.h"
#include "core/snap_fmt.h"

#define VSER_CHAIN_MAX  ((1u << 20) + 4096u)

typedef struct {
    /* bytes the guest wrote to the port; p == NULL: bytes were lost */
    void (*from_guest)(const uint8_t *p, uint32_t n);
    void (*open)(int open);        /* the guest opened (1) or closed (0) the port; a reset closes it */
    void (*room)(void);            /* the guest added receive buffers */
    void (*poll)(void);            /* from machine_poll(), while the device exists */
    void (*restored)(void);        /* a snapshot was loaded (after open()); may be NULL */
} VserBackend;

extern int g_vser;                 /* -agent: the device exists */
void vser_set_backend(const VserBackend *be);
/* Into the guest's receive buffers: bytes taken (0 = no buffers now). */
uint32_t vser_to_guest(const uint8_t *p, uint32_t n);
int vser_guest_open(void);
void vser_poll(void);
void virtio_serial_register(void);
void snap_save_vser(SnapBuf *out);
int snap_load_vser(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_VIRTIO_SERIAL_H */
