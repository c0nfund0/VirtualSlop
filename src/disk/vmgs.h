/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmgs.h - a Hyper-V VM's guest state file (.vmgs): its UEFI variables
 * read and written in place, so vslop can put a module signing key into
 * shim's MokList before an "-engine hcs" VM boots (docs/HCS_ENGINE.md
 * "Guest state and the module signing key"). core/uefi_vars.h is the
 * interface the engine uses; this is its .vmgs backend.
 *
 * Two versions, both inside a fixed VHD (data from offset 0, the 512-byte
 * "conectix" footer at the end):
 *  - version 1, what Hyper-V's own VM worker writes (vmwp, Windows 11):
 *    a GPT with one partition, type 700f0c12-1515-4e4d-8d32-53f685bf44af;
 *    its sectors 0 and 1 hold two 0x60-byte "GUESTRTS" 1.0 headers (CRC32,
 *    sequence, active slot, two slot entries); the active slot holds the
 *    VM's runtime state as UTF-16LE JSON, the UEFI variables under
 *    Devices/ac6b8dc1-.../States/Nvram/Vendors/<guid>/Variables/<name>
 *    {"Attributes":N,"Data":[bytes]}. Learned from two real files
 *    (docs/GPUP_PLAN.md 6.9);
 *  - version 3 (OpenHCL, openvmm): two 168-byte "GUESTRTS" 3.0 headers at
 *    0 and 512, a file table of 64 entries in 4096-byte blocks, the UEFI
 *    variables as file 1 (BIOS_NVRAM): packed 48-byte headers, UTF-16
 *    name, data. Facts from reading microsoft/openvmm (MIT): vm/vmgs.
 *
 * Not here: encrypted guest states (a VM with a vTPM: Hyper-V encrypts the
 * file with a key protector) are refused with what to do (vmgs_encrypted()
 * asks first); the other files of a v3 state (the vTPM's, the boot
 * attestation's) and the rest of a v1 JSON are kept as they are, never
 * read; no file is created (HCS makes an empty state with
 * HcsCreateEmptyGuestStateFile and fills it at the first boot).
 *
 * Attacker: the file (a file the user opens; a guest that ran on it wrote
 * its variables). Every offset, size, count and CRC is checked before use;
 * the JSON is parsed strictly with depth and length limits; UTF-16 must be
 * well-formed. Nothing from the file reaches a terminal here: names are
 * handed out as bytes and the caller filters them.
 *
 * Writing is in place, not through host_save_file(): the file is fixed
 * size (Hyper-V opens it as a VHD) and the format's own two headers are
 * its atomicity - new data goes to space no valid header names (v1: the
 * inactive slot; v3: free blocks), is flushed, then the inactive header
 * slot gets sequence + 1 and is flushed. A crash before the header write
 * leaves the old state current; the header write is one sector. This is
 * how Hyper-V's worker and openvmm write it. The VM must be off (the
 * caller opens the file exclusively).
 */
#ifndef VSLOP_DISK_VMGS_H
#define VSLOP_DISK_VMGS_H
#include <stddef.h>
#include <stdint.h>

#define VMGS_FILE_MAX     (64ull << 30)  /* larger is not a guest state file */
#define VMGS_VARS_MAX     2048u          /* variables in one state */
#define VMGS_NAME_MAX     1024u          /* a name, bytes of UTF-16 with its NUL */
#define VMGS_DATA_MAX     65535u         /* a variable's data, bytes (v3's u16 field) */
#define VMGS_NVRAM_MAX    (1u << 20)     /* v3: the variables file, bytes */
#define VMGS_V1_SLOT_MAX  (16u << 20)    /* v1: a slot's JSON, bytes of UTF-16 */
#define VMGS_JSON_DEPTH   64

/* The file, through the caller (who opened it: exclusively to write).
 * 1 = n bytes at off read / written / flushed to stable storage. */
typedef struct {
    void *ctx;
    int (*rd)(void *ctx, uint64_t off, void *buf, uint32_t n);
    int (*wr)(void *ctx, uint64_t off, const void *buf, uint32_t n);   /* NULL: read only */
    int (*flush)(void *ctx);                                          /* NULL with wr NULL */
    uint64_t size;                                                    /* the file's size, bytes */
} VmgsIo;

/* One variable as held in memory. name: UTF-16LE with its NUL. */
typedef struct {
    uint8_t vendor[16];             /* EFI_GUID's bytes (Data1..3 little-endian) */
    uint8_t *name;
    uint16_t name_bytes;
    uint32_t attr;
    uint8_t ts[16];                 /* v3's EFI_TIME (kept; zero for new ones) */
    uint8_t *data;
    uint32_t len;
    /* v1: the member's text in the JSON, kept byte for byte while unchanged */
    size_t src_start, src_end;
    int changed;
} VmgsVar;

typedef struct Vmgs Vmgs;

/* Is the state encrypted (a vTPM's key protector)? 1 yes, 0 no, -1 not a
 * guest state file or unreadable (err says why). Reads the headers only,
 * so the engine can ask before it plans the MokList step. */
int vmgs_encrypted(const VmgsIo *io, char *err, size_t errn);

/* Opens and checks the state and reads its UEFI variables. 1 = *out;
 * 0 = err says why (not a guest state, damaged, encrypted, empty). io is
 * copied; the caller keeps its ctx open until vmgs_close(). */
int vmgs_open(Vmgs **out, const VmgsIo *io, char *err, size_t errn);
int vmgs_version(const Vmgs *v);                 /* 1 or 3 */
size_t vmgs_count(const Vmgs *v);
const VmgsVar *vmgs_at(const Vmgs *v, size_t i); /* NULL past the end */
/* the index of a variable, or -1 */
long vmgs_find(const Vmgs *v, const uint8_t vendor[16], const uint8_t *name, size_t name_bytes);
/* Sets (data != NULL) or deletes (data == NULL) a variable in memory.
 * name: UTF-16LE with its NUL, 4..VMGS_NAME_MAX bytes; len up to
 * VMGS_DATA_MAX. 1 = done (deleting an absent one is done); 0 = err. */
int vmgs_set(Vmgs *v, const uint8_t vendor[16], const uint8_t *name, size_t name_bytes,
             uint32_t attr, const uint8_t *data, uint32_t len, char *err, size_t errn);
/* Writes what changed, crash-safe as above, and reads the file again.
 * *changed: 1 when something was written, 0 when nothing had changed.
 * 1 = done; 0 = err (the file's current state is the old one). */
int vmgs_commit(Vmgs *v, int *changed, char *err, size_t errn);
void vmgs_close(Vmgs *v);

#endif /* VSLOP_DISK_VMGS_H */
