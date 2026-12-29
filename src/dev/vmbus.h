/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmbus.h - a VMBus host: Hyper-V's paravirtual device bus, as phase 1 of
 * GPU-PV uses it (docs/GPUP_PLAN.md). Off unless a device adds a channel
 * (dev_gpupv.c, VSLOP_DEBUG=gpup) and the platform installs the two calls
 * that reach the guest's SynIC (VmbusOps; WHP only so far).
 *
 * Implemented: the channel-management protocol on SynIC messages (version
 * negotiation for protocols 3.0-5.3, offers, GPADLs over header and body
 * messages, open, close, GPADL teardown, modify, unload), the guest's
 * HvPostMessage and HvSignalEvent hypercalls, and each channel's two ring
 * buffers (packets in and out, the interrupt mask, the pending send size),
 * with a work budget per signal continued from the poll.
 *
 * Not implemented: the interrupt page and monitor pages (protocols before
 * 3.0, monitored notification), sub-channels, rescinding offers, Hyper-V
 * sockets (TL connect), transfer page sets, a queue for packets that do
 * not fit in a full host -> guest ring (vmbus_send() refuses them), and
 * snapshots (refused while the bus is on).
 *
 * Every message, GPADL, ring index and packet comes from the guest and is
 * checked before use; guest memory only through core/guest_mem.h. All
 * state is under the device lock: the hypercalls, the poll and the reset
 * all hold it. Layouts and numbers are Linux's include/linux/hyperv.h and
 * drivers/hv (facts only; the code is vslop's own).
 */
#ifndef VSLOP_DEV_VMBUS_H
#define VSLOP_DEV_VMBUS_H
#include "core/base.h"

/* Hypervisor status codes the hypercalls return (TLFS). */
#define HVS_SUCCESS              0
#define HVS_INVALID_CODE         2
#define HVS_INVALID_INPUT        3
#define HVS_INVALID_ALIGNMENT    4
#define HVS_INVALID_PARAMETER    5
#define HVS_ACCESS_DENIED        6
#define HVS_INVALID_CONNECTION  18
#define HVS_INSUFFICIENT_BUFFERS 19
#define HVCALL_POST_MESSAGE   0x005Cu
#define HVCALL_SIGNAL_EVENT   0x005Du

#define VMB_SINT          2u       /* the SINT VMBus uses before the guest names one */
#define VMB_MSG_SIZE      256u     /* a SynIC message: 16-byte header + 240 */
#define VMB_PAYLOAD_MAX   240u
#define VMB_MAX_CHANNELS  4
#define VMB_PKT_MAX       (128u * 1024 + 4096)   /* largest packet, descriptor included */

/* VMBus packet types (vmpacket_descriptor.type) */
#define VMB_PKT_INBAND    6u
#define VMB_PKT_COMP      11u
#define VMB_PKT_FLAG_COMPLETION 1u   /* the sender wants a VMB_PKT_COMP back */

/* How the bus reaches the guest. post: a 256-byte SynIC message to a
 * CPU's SINT; 0 posted, 1 the slot is busy (try again later), -1 refused.
 * signal: set an event flag in a CPU's SIEFP page for a SINT and raise
 * it; 0 done, -1 refused. Called with the device lock held. */
typedef struct {
    int (*post)(uint32_t vp, uint32_t sint, const uint8_t msg[VMB_MSG_SIZE]);
    int (*signal)(uint32_t vp, uint32_t sint, uint32_t flag);
    /* Optional (NULL: the guest's HvSignalEvent arrives as a hypercall, or
     * the poll finds the data): watch a channel's connection id for the
     * guest's signals (on 1) or stop (on 0), 1 = watching; then fired(),
     * from the poll, says whether a signal came since the last call. */
    int (*watch)(uint32_t conn, int on);
    int (*fired)(uint32_t conn);
} VmbusOps;

/* One received packet: a copy, valid only during the callback. */
typedef struct {
    uint16_t type, flags;
    uint64_t trans_id;
    const uint8_t *data;   /* the payload: from the descriptor's data offset */
    uint32_t len;          /* its length, padding included */
} VmbusPkt;

typedef struct VmbusChan VmbusChan;
typedef struct {
    const char *name;            /* for the log */
    uint8_t type_guid[16];       /* the device class (in the wire's byte order) */
    uint8_t inst_guid[16];       /* this device */
    uint16_t mmio_mb;            /* MMIO space the guest should set aside (offer's mmio_megabytes) */
    uint16_t chn_flags;          /* the offer's channel flags (1: enumerate as a device interface) */
    void (*opened)(VmbusChan *ch, void *ctx);
    void (*packet)(VmbusChan *ch, void *ctx, const VmbusPkt *pkt);
    void (*closed)(VmbusChan *ch, void *ctx);
    /* Optional: at the poll's look (every 10 ms) while open; now = host_ns() */
    void (*tick)(VmbusChan *ch, void *ctx, uint64_t now);
    void *ctx;
} VmbusDev;

/* Devices: a channel offered to the guest (at start-up, before the first
 * reset). NULL when VMB_MAX_CHANNELS are taken. */
VmbusChan *vmbus_add(const VmbusDev *d);
/* A packet to the guest on an open channel: 0 sent, -1 not open, broken or
 * the ring is full (nothing written). len at most VMB_PKT_MAX - 16. */
int vmbus_send(VmbusChan *ch, uint16_t type, uint16_t flags, uint64_t trans_id, const void *data, uint32_t len);
uint32_t vmbus_relid(const VmbusChan *ch);
/* Hot unplug and plug (gpup replug): withdraw the offer (1: a rescind sent,
 * 0: nothing was offered); released once the guest answered
 * RELID_RELEASED (or nothing was offered); offer it again (1: sent). */
int vmbus_rescind(VmbusChan *ch);
int vmbus_released(const VmbusChan *ch);
int vmbus_offer_again(VmbusChan *ch);   /* also un-hides it */
/* Not offered at REQUESTOFFERS until vmbus_offer_again(); sticky: hidden
 * again whenever the bus resets (a guest reboot) */
void vmbus_hide(VmbusChan *ch, int sticky);
int vmbus_hidden(const VmbusChan *ch);
void vmbus_set_flags(VmbusChan *ch, uint16_t flags);
/* Called at the start of every vmbus_poll() (under the device lock). */
void vmbus_set_poll_hook(void (*fn)(uint64_t now));
/* A channel's instance GUID changed before the guest asks for the offers
 * (the platform's host adapter becomes known after vmbus_add()). */
void vmbus_set_instance(VmbusChan *ch, const uint8_t inst[16]);
/* Signal the guest for the channel now if its interrupts are on (after a
 * packet it did not ask for): 1 = signalled. */
int vmbus_kick(VmbusChan *ch);
/* One log line: the channel's ring indices as the guest's ring headers hold
 * them (and vslop's own), after a device's reason (numbers only). */
void vmbus_log_rings(const VmbusChan *ch, const char *why);

/* The platform: does any device want the bus (decided at start-up)? Then,
 * at each partition set-up, the delivery calls, or NULL (bus off). */
int vmbus_wanted(void);
void vmbus_set_ops(const VmbusOps *ops);
int vmbus_on(void);
/* The window the ACPI tables give the bus for its devices' MMIO (the
 * channels' mmio_mb together and 64 MB more, in whole GB): above RAM and
 * 256 GB. 0 when off. */
int vmbus_mmio_window(uint64_t *base, uint64_t *size);

/* The guest's hypercalls (device lock held): the HV status for RAX.
 * vmbus_hc_post_message: the input structure at a guest-physical address;
 * vmbus_post_message: the same structure already copied (a fast call's
 * registers), n bytes of it. vmbus_hc_signal_event: the fast input
 * (connection id, flag number << 32). */
uint16_t vmbus_hc_post_message(uint32_t vp, uint64_t gpa);
uint16_t vmbus_post_message(uint32_t vp, const uint8_t *in, uint32_t n);
uint16_t vmbus_hc_signal_event(uint32_t vp, uint64_t input);

/* machine_devs[]: reset (connection, GPADLs and channels gone) and poll
 * (queued messages, packets over the last signal's budget). The platform
 * also calls the poll from a host thread every 10 ms (device lock held), so
 * it runs while every guest CPU stays in the guest. */
void vmbus_reset(void);
void vmbus_poll(void);

/* Tests and the fuzz target: the bus forgotten entirely (channels too). */
void vmbus_forget(void);
/* Tests: the channel with this relid, or NULL. */
VmbusChan *vmbus_chan(uint32_t relid);
/* Tests: packets found by the poll's look at an open ring, not by a signal. */
unsigned vmbus_polled_finds(void);
/* Tests: the lines logged about messages not yet delivered. */
unsigned vmbus_retry_lines(void);
/* Tests: vslop's private index of a channel's ring (0 = incoming, read
 * index; 1 = outgoing, write index); -1 when not open. */
int64_t vmbus_ring_index(const VmbusChan *ch, int out);

#endif /* VSLOP_DEV_VMBUS_H */
