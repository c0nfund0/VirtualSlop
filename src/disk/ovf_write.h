/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ovf_write.h - an OVF 1.0 descriptor written from an OvfVm (disk/ovf.h),
 * for `vslop export` (disk/ova_export.h); disk/ovf.c reads the same
 * structure back (the tests round-trip it).
 *
 * What the descriptor holds, in the forms VirtualBox and VMware both read:
 * References and DiskSection (each hard disk a streamOptimized VMDK, its
 * capacity in bytes), a NetworkSection "NAT" when there are cards, one
 * VirtualSystem (ovf:id and Name the VM's name) with OperatingSystemSection
 * (the CIM OS type, VMware's vmw:osType, VirtualBox's vbox:OSType) and a
 * VirtualHardwareSection (System "vmx-14"; Items with their rasd elements
 * in the schema's alphabetical order): CPUs, memory ("byte * 2^20"), one
 * controller per kind used - IDE (PIIX4), SATA (vmware.sata.ahci; virtio-blk
 * disks go there too), NVMe (vmware.nvme.controller) -, the disks and empty
 * CD drives on them, NAT cards (E1000), USB, sound (ensoniq1371); UEFI and
 * Secure Boot as VMware's vmw:Config keys "firmware" and
 * "uefi.secureBoot.enabled".
 * Not written: a TPM, VirtualBox's vbox:Machine (a whole VirtualBox
 * configuration: VirtualBox then reads only that), floppies, serial ports.
 *
 * Every string from outside (the VM's name, OS text, file names) goes
 * through ovx_xml_text(): the descriptor stays well-formed whatever vm.cfg
 * holds (tests/test_ova_export.c, the fuzz target `deflate`).
 */
#ifndef VSLOP_DISK_OVF_WRITE_H
#define VSLOP_DISK_OVF_WRITE_H
#include <stddef.h>
#include "disk/ovf.h"

#define OVX_DESC_MAX  (64u << 10)   /* bytes of descriptor */
#define OVX_STEM      48            /* bytes of a package file name's stem */

/* the package's file names' stem from the output's path (its last part
 * without ".ova"): letters, digits, '-', '_', '.' kept, others '_', no
 * leading or trailing '.', at most OVX_STEM bytes; "vm" when nothing is left */
void ovx_stem(const char *out_path, char *stem, size_t n);
/* s as XML character data or an attribute value: & < > " ' as references,
 * control characters (C0, DEL, C1) and bytes that are not UTF-8 XML allows
 * as '?'. 1 = ok; 0 = out too small */
int ovx_xml_text(const char *s, char *out, size_t n);
/* vm (hrefs and capacities set; disk[i].href "" for a CD drive) as an OVF
 * 1.0 descriptor in out; its length, 0 = out too small */
size_t ovx_descriptor(const OvfVm *vm, char *out, size_t n);

#endif /* VSLOP_DISK_OVF_WRITE_H */
