/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * uefi_vars.h - a VM's UEFI variable store, whichever engine keeps it, and
 * what vslop writes into it from the host: shim's MokList (a module
 * signing key the guest's DKMS signs with, trusted under Secure Boot
 * without a MokManager round; docs/HCS_ENGINE.md "Guest state and the
 * module signing key").
 *
 * Backends:
 *  - "vmgs": a Hyper-V guest state file (-engine hcs; disk/vmgs.h), v1
 *    (Hyper-V's own worker) and v3 (OpenHCL);
 *  - "ovmf": vslop's own engine keeps the variables in OVMF's flash store
 *    (-bios-vars; dev/dev_fw.c + dev/dev_pflash.c). Not yet: dev_fw.c
 *    maps that file as flash for the guest and does not parse its
 *    contents; writing MokList there needs a reader/writer for EDK2's
 *    variable store (the firmware volume header, VARIABLE_STORE_HEADER,
 *    authenticated variable headers, the FTW working block), which is its
 *    own module. Until then the native engine's guests enroll their key
 *    with MokManager (mokutil --import) as before. A backend fills a
 *    UefiVarsOps; the users below need no change.
 *
 * Names are UTF-8 at this interface (every UEFI variable vslop writes is
 * ASCII); the backends store UTF-16. Data and names handed out come from
 * a file (an attacker, docs/CODING.md 2): callers filter them before any
 * terminal (term_filter()).
 */
#ifndef VSLOP_CORE_UEFI_VARS_H
#define VSLOP_CORE_UEFI_VARS_H
#include <stddef.h>
#include <stdint.h>
#include "disk/vmgs.h"

typedef struct { uint8_t b[16]; } UefiGuid;     /* EFI_GUID's bytes */
extern const UefiGuid UEFI_GUID_SHIM_LOCK;      /* 605dab50-e046-4300-abb6-3dd810dd8b23: MokList, MokNew, MokAuth */
extern const UefiGuid UEFI_GUID_GLOBAL;         /* 8be4df61-93ca-11d2-aa0d-00e098032b8c: PK, KEK, Boot#### */
extern const UefiGuid UEFI_GUID_IMAGE_SECURITY; /* d719b2cb-3d3a-4596-a3bc-dad00e67656f: db, dbx */
extern const UefiGuid UEFI_GUID_CERT_X509;      /* a5c059a1-94e4-4aa7-87b5-ab155c2bf072: a signature list's type */

#define UEFI_VAR_NV  1u
#define UEFI_VAR_BS  2u
#define UEFI_VAR_RT  4u
#define UEFI_NAME_MAX 256u      /* a name, bytes of UTF-8 */
#define UEFI_CERT_MAX 16384u    /* a certificate vslop puts into MokList, bytes of DER */

typedef struct {
    const char *kind;           /* "vmgs", later "ovmf" */
    /* 1 = found (*data valid until the next set/commit/close), 0 = absent */
    int (*get)(void *impl, const UefiGuid *g, const char *name, uint32_t *attr, const uint8_t **data, uint32_t *len);
    /* data NULL: delete. 1 = done; 0 = err */
    int (*set)(void *impl, const UefiGuid *g, const char *name, uint32_t attr, const uint8_t *data, uint32_t len,
               char *err, size_t errn);
    /* the i-th variable (0..): 1 = filled (name as UTF-8, '?' for what is
     * not), 0 = past the end */
    int (*at)(void *impl, size_t i, UefiGuid *g, char *name, size_t namen, uint32_t *attr, uint32_t *len);
    /* writes what changed; *changed 1 when something was written */
    int (*commit)(void *impl, int *changed, char *err, size_t errn);
    void (*close)(void *impl);
} UefiVarsOps;

typedef struct {
    const UefiVarsOps *ops;
    void *impl;
} UefiVars;

/* The .vmgs backend on an open file (io: disk/vmgs.h; with io->wr NULL
 * read only). 1 = *uv ready; 0 = err (encrypted, damaged, empty). */
int uefi_vars_open_vmgs(UefiVars *uv, const VmgsIo *io, char *err, size_t errn);

static inline int uefi_vars_get(UefiVars *uv, const UefiGuid *g, const char *name, uint32_t *attr,
                                const uint8_t **data, uint32_t *len)
{ return uv->ops->get(uv->impl, g, name, attr, data, len); }
static inline int uefi_vars_set(UefiVars *uv, const UefiGuid *g, const char *name, uint32_t attr,
                                const uint8_t *data, uint32_t len, char *err, size_t errn)
{ return uv->ops->set(uv->impl, g, name, attr, data, len, err, errn); }
static inline int uefi_vars_at(UefiVars *uv, size_t i, UefiGuid *g, char *name, size_t namen, uint32_t *attr, uint32_t *len)
{ return uv->ops->at(uv->impl, i, g, name, namen, attr, len); }
static inline int uefi_vars_commit(UefiVars *uv, int *changed, char *err, size_t errn)
{ return uv->ops->commit(uv->impl, changed, err, errn); }
static inline void uefi_vars_close(UefiVars *uv)
{ if (uv->ops) uv->ops->close(uv->impl); uv->ops = NULL; uv->impl = NULL; }

/* Is der (n bytes) one DER X.509 certificate's encoding: a SEQUENCE whose
 * definite length covers exactly n bytes, n <= UEFI_CERT_MAX? (A shape
 * check, not a parse: the certificate is vslop's own, from the key
 * provider.) */
int uefi_der_cert_ok(const uint8_t *der, size_t n);
/* Does the EFI_SIGNATURE_LIST sequence d (n bytes) hold this X.509
 * certificate? -1 when d is not a well-formed list sequence. */
int uefi_siglist_has_x509(const uint8_t *d, size_t n, const uint8_t *der, size_t dern);

/* Puts the certificate into shim's MokList (vendor SHIM_LOCK, attributes
 * NV|BS; a MokList with other attributes is refused): appends one
 * EFI_SIGNATURE_LIST of type X.509 with one entry (owner: shim's GUID, as
 * mokutil does) unless the certificate is there already, and removes a
 * pending MokManager request (MokNew, MokAuth) so shim does not stop at
 * the next boot. In memory: the caller commits. 1 = changed, 2 = nothing
 * to do (there, no request pending), 0 = refused (err). */
int uefi_mok_add(UefiVars *uv, const uint8_t *der, size_t n, char *err, size_t errn);

/* ---- on a .vmgs file by its path (src/host/uefi_vmgs_file.c: the host
 * contract's host_open/host_pread/host_pwrite/host_flush; linked by
 * vslop.exe and the tests). The VM must be off: the file is opened for
 * writing, which fails while Hyper-V's worker has it open. */
/* 1 encrypted (a vTPM), 0 not, -1 cannot tell (err) */
int uefi_vmgs_file_encrypted(const char *path, char *err, size_t errn);
/* uefi_mok_add() and the commit on the file at path. Before the first
 * change the file is copied to path.before-mok (kept if it exists: the
 * original from before vslop ever wrote it). 1 = written, 2 = nothing to
 * do, 0 = refused or failed (err; the file's state is the old one). */
int uefi_vmgs_mok_file(const char *path, const uint8_t *der, size_t n, char *err, size_t errn);

#endif /* VSLOP_CORE_UEFI_VARS_H */
