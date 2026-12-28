/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ova.h - an OVA/OVF appliance imported as a new VM folder (`vslop import`,
 * docs/USAGE.md "Importing an appliance"). ctl/vmlib.c plans the import
 * (the VM's name, its files' names, vm.cfg from the descriptor); this
 * reads the package and does the file work, through the platform's host_*
 * calls, as disk/disk_copy.h does for a clone:
 *   1. the package: an .ova is a tar (ustar, with pax and GNU long names)
 *      read in place; an .ovf names files beside it. The descriptor is the
 *      one .ovf in it; an .mf manifest and a .cert may be there;
 *   2. the manifest: when there is one, every file the import reads (the
 *      descriptor, each disk, each chunk) must be listed in it with a
 *      SHA-1, SHA-256 or SHA-512 digest that matches, else nothing is
 *      imported; without one the import says it could not check. A .cert's
 *      signature is not checked (said so);
 *   3. a temporary folder next to the new one (".NAME.import"); the space
 *      the disks' data needs (and DC_SPARE_BYTES) must be free;
 *   4. each disk converted into a new dynamic VDI (disk/img_read.h reads
 *      VMDK - streamOptimized too -, VHD, VDI and raw; a gzip-compressed
 *      file is unpacked into the temporary folder first, at most its
 *      declared capacity and a margin), an ISO copied as it is, a disk
 *      without a file made empty at its capacity;
 *   5. vm.cfg written last, the folder renamed to the new one. A failure
 *      anywhere removes the temporary folder: a whole new VM or none.
 *
 * Progress: "checking FILE: N%" while digests are computed, then
 * "copying FILE: N%" (disk_copy.h's lines, which the manager shows).
 *
 * Attackers: the package's contents (the user chose the file, not what is
 * in it). Refused: a tar member that is not a plain file (links,
 * devices, folders), a name with a folder part, ".." or an absolute path,
 * two members of one name, more than OVA_ENTRIES members, a descriptor or
 * manifest larger than its bound; ovf:href outside the package (ovf.h);
 * an image larger than the descriptor's capacity. Only files inside the
 * new VM's folder are written, each name a plain one from ctl/vmlib.c.
 */
#ifndef VSLOP_DISK_OVA_H
#define VSLOP_DISK_OVA_H
#include <stddef.h>
#include <stdint.h>
#include "disk/ovf.h"

#define OVA_ENTRIES  256
#define OVA_MF_MAX   (1u << 20)
#define OVA_INFO     1024

/* The package at path read: its descriptor parsed into vm, hash its
 * SHA-256 (ova_import() checks the package still has it), info what the
 * import could and could not check (sentences). 1 = ok, else err. */
int ova_read(const char *path, OvfVm *vm, uint8_t hash[32], char *info, size_t infon, char *err, size_t errn);

typedef struct {
    const char *path;              /* the .ova or .ovf */
    const uint8_t *hash;           /* ova_read()'s */
    const char *lib_dir;           /* the folder the new one goes into: made when missing; NULL none */
    const char *tmp_dir;           /* made, filled, renamed to dst_dir */
    const char *dst_dir;           /* must not exist */
    const char *out[OVF_DISKS];    /* vm->disk[i]'s file name in the new folder (plain); NULL: left out */
    const char *cfg;               /* the new vm.cfg */
    size_t ncfg;
    int quiet;                     /* no progress lines */
} OvaPlan;
/* 1 = the new folder is there, whole; 0 = nothing was made, err says why. */
int ova_import(const OvaPlan *p, char *err, size_t errn);

/* the manifest's text into names and digests (exposed for the tests and
 * the fuzz target): 1 = ok, *n entries; 0 = err */
typedef struct { char name[OVF_HREF]; int alg; uint8_t dig[64]; } OvaDigest;
enum { OVA_SHA1 = 1, OVA_SHA256, OVA_SHA512 };
int ova_mf_parse(const char *b, size_t n, OvaDigest *d, int max, int *nd, char *err, size_t errn);

#endif /* VSLOP_DISK_OVA_H */
