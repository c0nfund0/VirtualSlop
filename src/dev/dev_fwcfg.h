/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_fwcfg.h - firmware configuration device ("fw_cfg", as on QEMU).
 *
 * Included by vslop_core.h. How a QEMU-style UEFI firmware (OVMF) asks the
 * machine about itself: the number of CPUs, the memory map, and the ACPI
 * and SMBIOS tables, which vslop builds (dev_acpi.h, dev_smbios.h) and the
 * firmware installs for the operating system. Present only when booting
 * such a firmware (-bios).
 *
 * Ports: 510h selector (16-bit write), 511h data (byte reads, the selected
 * item from the current offset), 514h/518h DMA address (big-endian halves;
 * writing the low half starts the transfer). A DMA request in guest memory is
 * { be32 control, be32 length, be64 address }; control bits: 1 error, 2 read,
 * 4 skip, 8 select (item in the upper 16 bits), 10h write. vslop clears the
 * control word when done. Item 19h is the directory of named files:
 * be32 count, then per file { be32 size, be16 item, be16 0, char name[56] }.
 */
#ifndef VSLOP_DEV_DEV_FWCFG_H
#define VSLOP_DEV_DEV_FWCFG_H
#include "core/base.h"
#include "core/snap_fmt.h"

extern uint16_t fw_sel;
extern uint32_t fw_off;
void fwcfg_add(uint16_t key, const char *name, const void *data, uint32_t size);
void fwcfg_reset(void);
void fwcfg_register(void);
void snap_save_fwcfg(SnapBuf *out);
int snap_load_fwcfg(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_FWCFG_H */
