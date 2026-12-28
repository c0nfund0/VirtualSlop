/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ovf.h - an OVF descriptor (DMTF DSP0243 1.x and 2.0, the ".ovf" of an
 * OVA appliance) read into what vslop can make of it: disk/ova.h imports
 * it, ctl/vmlib.c ("vslop import") writes the VM's vm.cfg from it.
 *
 * Read: the first VirtualSystem's name and operating system (the CIM id,
 * VirtualBox's vbox:OSType, VMware's vmw:osType) as Windows / Linux /
 * other; CPUs; memory (with its AllocationUnits); firmware (VirtualBox's
 * vbox:Machine Firmware, VMware's vmw:Config firmware) and Secure Boot
 * (vmw:Config uefi.secureBoot.enabled); a TPM (vbox:Machine
 * TrustedPlatformModule, an Item named as a TPM); disk controllers (IDE,
 * SATA/AHCI, SCSI, NVMe, virtio) as vslop's buses; disks with their
 * files, formats and capacities; CD/DVD drives (with an image from the
 * package, or empty); network cards (count and model; all NAT); a USB
 * controller; a sound card. Everything else - and anything mapped
 * differently - is a sentence in notes, never an error.
 *
 * Untrusted input: the XML is read by disk/xml_lite.h (no DTD, no
 * entities, bounded); counts are capped (OVF_FILES, OVF_DISKS, OVF_ITEMS),
 * numbers bounded (CPUs 1..64, memory 4 MB..RAM_MB_MAX, a disk's capacity
 * at most OVF_CAP_MAX: larger is refused),
 * and a file name (ovf:href) must be a plain name in the package - no
 * folder, no "..", no URL - or the descriptor is refused. Names and other
 * text are kept as UTF-8 (control characters refused by the reader) and
 * must go through term_filter() before reaching a terminal.
 */
#ifndef VSLOP_DISK_OVF_H
#define VSLOP_DISK_OVF_H
#include <stddef.h>
#include <stdint.h>

#define OVF_MAX_FILE   (16u << 20)   /* bytes of descriptor */
#define OVF_FILES      32
#define OVF_DISKS      16            /* hard disks and CD drives */
#define OVF_ITEMS      256
#define OVF_NICS       4
#define OVF_HREF       256
#define OVF_NOTES      4096
#define OVF_CAP_MAX    (16ull << 40) /* a disk's capacity, bytes: vslop's largest VDI (VDI_MAX_BLOCKS) */
#define OVF_CPUS_MAX   64

enum { OVF_OS_OTHER, OVF_OS_WINDOWS, OVF_OS_LINUX };
/* ovf:format, as far as it names one (the image's own header decides) */
enum { OVF_FMT_NONE, OVF_FMT_VMDK, OVF_FMT_VHD, OVF_FMT_VDI, OVF_FMT_RAW, OVF_FMT_OTHER };

typedef struct {
    char href[OVF_HREF];   /* the file in the package; "" = a new, empty disk */
    uint64_t capacity;     /* bytes; 0 = the image's own size */
    int fmt;               /* OVF_FMT_* from ovf:format */
    int stream;            /* ovf:format says streamOptimized */
    int gzip;              /* the file is gzip-compressed (ovf:compression) */
    uint64_t chunk;        /* ovf:chunkSize: the file is in pieces href.000000000, ... ; 0 none */
    uint64_t file_size;    /* ovf:size; 0 not given */
    char bus[8];           /* ide, ahci, virtio, nvme */
    int cdrom;
} OvfDisk;

typedef struct {
    char name[128];        /* as the descriptor gives it (the caller makes a VM name of it) */
    char os_text[64];      /* "Ubuntu_64", "windows11_64Guest", ... */
    int os;                /* OVF_OS_* */
    int win11;             /* Windows 11 (or Server 2022+): needs UEFI and a TPM */
    int cpus;              /* 1..OVF_CPUS_MAX; 0 not given */
    uint64_t ram_mb;       /* 0 not given */
    int efi, secure_boot, tpm, usb, audio;
    int nnic;
    char nic_model[OVF_NICS][8];   /* virtio or e1000e */
    OvfDisk disk[OVF_DISKS];       /* the hard disks in their order (the first boots), then the CD drives */
    int ndisk;
    int nsystems;          /* VirtualSystems in the descriptor (the first is read) */
    char notes[OVF_NOTES]; /* what was not imported, or imported differently: sentences */
} OvfVm;

/* buf[0..n) into vm. 1 = ok (vm->notes may say what was left out); 0 =
 * not a descriptor vslop can import, err says why. */
int ovf_parse(const char *buf, size_t n, OvfVm *vm, char *err, size_t errn);
/* 1 = name is a plain file name in a package: not empty, at most
 * OVF_HREF - 1 bytes, no '/', '\\', ':' or control character, not "." or
 * "..". The tar reader and the manifest use the same rule. */
int ovf_plain_name(const char *name);
/* "byte * 2^20", "MegaBytes", "GB"...: the multiplier, 0 = not known */
uint64_t ovf_units(const char *s);

#endif /* VSLOP_DISK_OVF_H */
