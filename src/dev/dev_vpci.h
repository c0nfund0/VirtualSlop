/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_vpci.h - a VMBus PCI bus (Hyper-V's "PCI pass-through" channel,
 * class {44c4f61d-4444-4400-9d52-802e27ede19f}) with one function on it:
 * the GPU-PV virtual render device, PCI 1414:008E (docs/GPUP_PLAN.md,
 * phase 1b). Windows' in-box vpci driver binds the channel and enumerates
 * the function; Linux's dxgkrnl binds 1414:008E and reads the vGPU
 * channel's instance GUID, the DXGK interface version and the vGPU LUID
 * from its configuration space (offsets 192, 208, 212).
 *
 * Implemented, every message logged (numbers only):
 *   QUERY_PROTOCOL_VERSION    1.1-1.5 accepted, others STATUS_REVISION_MISMATCH
 *   BUS_D0ENTRY / D0EXIT      the configuration window: two pages the guest
 *                             places in the VMBus MMIO window (slot select at
 *                             +0, the function's configuration space at +4 KB)
 *   QUERY_BUS_RELATIONS       answered with BUS_RELATIONS (BUS_RELATIONS2 from 1.3);
 *                             also sent unsolicited after each D0 entry
 *   QUERY_RESOURCE_REQUIREMENTS  no BARs
 *   RESOURCES_ASSIGNED(2/3), RESOURCES_RELEASED, POWER_STATE_CHANGE, RESET_DEVICE
 *   CREATE_INTERRUPT_MESSAGE(2/3)  an x86 MSI address/data for the vector
 *                             and first CPU asked (the function raises none yet)
 *   DELETE_INTERRUPT_MESSAGE, EJECTION_COMPLETE; READ/WRITE_BLOCK refused
 *   vpci_eject()              PCI_EJECT to the guest (hot removal; tests)
 *
 * Not implemented: BARs, interrupts actually raised, more than one
 * function, the configuration blocks, a real GPU behind it.
 */
#ifndef VSLOP_DEV_DEV_VPCI_H
#define VSLOP_DEV_DEV_VPCI_H
#include "core/base.h"
#include "dev/vmbus.h"

/* Adds the channel; vgpu_inst: the vGPU channel's instance GUID (wire
 * order), shown at configuration offset 192. */
void vpci_attach(const uint8_t vgpu_inst[16]);
void vpci_eject(void);
/* Tests: messages seen, completions sent; the configuration window's
 * base while the bus is in D0 (else 0). */
/* Tests: run the 2 s quiet check at time now; the lines it has logged. */
unsigned vpci_stall_lines(uint64_t now);
uint64_t vpci_count(void);
uint64_t vpci_replies(void);
uint64_t vpci_window(void);

#define VPCI_VENDOR   0x1414u
#define VPCI_DEVICE   0x008Eu
#define VPCI_DXGK_VERSION 44u   /* the interface version a real host offers (Linux dxgkrnl.h has 40) */
#define VPCI_VGPU_LUID    0x0000000000007032ull   /* the vGPU's LUID by default (made up) */
/* The DXGK fields once the host adapter is known (dev_gpupv.c): the vGPU
 * channel instance (its first 8 bytes the host adapter LUID, as Linux's
 * dxgkrnl reads them), the interface version, the vGPU LUID, host caps. */
VmbusChan *vpci_channel(void);   /* the bus's channel, NULL without one */
void vpci_set_dxgk(const uint8_t vgpu_inst[16], uint32_t version, uint64_t vgpu_luid, uint32_t host_caps);
/* Tests: 8 bytes of the function's configuration space. */
uint64_t vpci_cfg64(uint32_t off);

#endif /* VSLOP_DEV_DEV_VPCI_H */
