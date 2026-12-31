/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ova_export.h - a VM written as an OVA appliance (`vslop export`,
 * docs/USAGE.md "Exporting an appliance"), the counterpart of disk/ova.h.
 * ctl/vmlib.c plans it (which disks, the settings as an OvfVm); this does
 * the file work through the platform's host_* calls:
 *   1. each disk opened as the VM sees it now (disk_copy.h dcopy_src_open():
 *      the current image of a snapshot chain; raw, VDI, .vbox, one-file
 *      VMDK), only for its size; refused when it is in use;
 *   2. the descriptor (OVF 1.0, disk/ovf_write.h): the VM's name, OS,
 *      CPUs, memory, firmware (VMware's vmw:Config keys), its disk
 *      controllers, disks, empty CD drives, NAT cards, USB and sound;
 *   3. a temporary file next to the output (".NAME.ova.part", made by
 *      host_save_file()), written front to back as a ustar archive in the
 *      order OVF asks: the descriptor, the manifest (its place kept, filled
 *      in last), each disk as a streamOptimized VMDK (disk/vmdk_write.h:
 *      64 KB grains, grains of zeros left out), the end of the archive;
 *   4. the manifest: a SHA256 line for the descriptor and each disk;
 *   5. flushed, then renamed to the output name. An output that exists is
 *      refused unless force (then removed just before the rename). On a
 *      failure the temporary file is removed: the output is whole or not
 *      there.
 *
 * Progress: "exporting FILE: 1.2 GB of 3.4 GB (35%)" lines on stdout, one
 * per per cent of the disks' bytes (the manager's bar reads them).
 *
 * Attackers: the disks' contents and their snapshots.cfg are files (read
 * by the same readers, with the same confinement, as at a VM start); the
 * VM's name and OS text come from vm.cfg and are written into the XML
 * escaped (ovx_xml_text()). File names in the package are made here, of
 * letters, digits, '-', '_' and '.'. The output path is the user's.
 */
#ifndef VSLOP_DISK_OVA_EXPORT_H
#define VSLOP_DISK_OVA_EXPORT_H
#include <stddef.h>
#include <stdint.h>
#include "disk/ovf.h"
#include "disk/ovf_write.h"


typedef struct {
    OvfVm vm;                      /* what the descriptor says: name, os_text (VirtualBox's OS type,
                                    * "Windows11_64"), os, cpus, ram_mb, efi, secure_boot, usb,
                                    * audio, NICs; disk[]: hard disks in order (the first boots), then
                                    * CD drives (always empty); bus and cdrom; href/capacity filled in */
    const char *src[OVF_DISKS];    /* hard disk i's file as vm.cfg names it (absolute); NULL for a CD drive */
    const char *src_dir;           /* the VM's folder (its snapshots.cfg) */
    const char *out;               /* the .ova to write */
    int force;                     /* replace out when it exists */
    int quiet;                     /* no progress lines */
    uint32_t cid_seed;             /* the VMDKs' content IDs (random) */
} OvaExport;

/* 1 = out is the appliance, whole; 0 = nothing was written there, err says why. */
int ova_export(OvaExport *x, char *err, size_t errn);

#endif /* VSLOP_DISK_OVA_EXPORT_H */
