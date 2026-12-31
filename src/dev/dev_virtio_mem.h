/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_mem.h - virtio-mem (memory device; `-mem-max`, off by
 * default): memory added to and taken back from the running guest. Linux's
 * virtio_mem driver (in the kernel since 5.8), Windows' viomem from
 * virtio-win. Written from the OASIS virtio 1.2 specification, section
 * 5.15 (memory device); no code from other emulators. Why this and not
 * ACPI hot-add or a balloon: docs/LIVE_MEMORY.md.
 *
 * What the guest sees: one PCI function on dev_virtio.h's modern transport
 * at 00:1C.0, 1AF4:1058, class FF0000h (other), feature
 * VIRTIO_MEM_F_UNPLUGGED_INACCESSIBLE, one queue, 56 bytes of
 * configuration (block size, region, plugged and requested size). -m is
 * the memory the machine starts with and never goes below; the device
 * manages a region of guest addresses above it (the first 1 GB boundary
 * after the memory above 4 GB) of -mem-max minus -m, in at most
 * GPA_HOT_BLOCKS blocks of 2 MB or more. It is empty at power-on. vslop
 * says how much of it should be there (requested_size); the driver decides
 * which blocks and when, and asks for each to be plugged or unplugged.
 *
 * A block is memory of the host's only while it is plugged: one mapping in
 * the hypervisor each, made at PLUG and removed at UNPLUG, after which the
 * host gets the memory back (VmemPlat). An access of the guest to a block
 * that is not there goes to the bus, where nothing answers.
 *
 * Security (the guest writes the queue and every request; CODING.md 2):
 *  - dev_virtio.h's checks on queues and chains; the 24-byte request is
 *    copied once and only the copy used;
 *  - address and count are checked against the region in blocks before
 *    anything is done; PLUG wants every block absent and never goes above
 *    requested_size, so the guest cannot make the host use more than it
 *    was told to; UNPLUG and STATE only read or give back;
 *  - vslop's own accesses to guest memory (DMA) hold the device lock, as
 *    this device does, and go through gpa_ptr(), which knows the blocks:
 *    from the first step of an UNPLUG on they fail as for any address
 *    outside RAM. A block the 3D renderer holds pointers into is pinned
 *    (gpa_pin()): its UNPLUG is answered BUSY;
 *  - work is done in slices of about VMEM_SLICE_NS, the rest from the poll:
 *    one request at a time, answered when it is whole.
 * A driver reset stops the answer, not the work, and changes no block
 * (specification). A machine reset takes every block away with the VM
 * already destroyed; requested_size stays, so the guest gets the memory
 * again as it starts.
 *
 * When the host cannot give a block, the request is answered BUSY and the
 * requested size goes back to what it was before the last change.
 *
 * Snapshots: the section VMM0 (snap_save_vmem()): the transport, the
 * region, the requested size and which blocks are there; their contents
 * are HRM0, next to RAM0 (core/vslop_snap.c). A snapshot without them (an
 * older vslop's, or a VM without -mem-max) loads with the device as at
 * power-on; one with them needs the same -m and -mem-max.
 *
 * Not implemented: VIRTIO_MEM_F_ACPI_PXM (one memory node: nothing to say),
 * large host pages for this memory.
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_MEM_H
#define VSLOP_DEV_DEV_VIRTIO_MEM_H
#include "core/base.h"
#include "core/snap_fmt.h"

#define VMEM_SLOT       0x1C                    /* PCI device number */
#define VMEM_QSIZE      128u
#define VMEM_BLOCK_MIN  (2ull << 20)
#define VMEM_ALIGN      (128ull << 20)          /* the region's size: Linux adds memory in pieces of this */
#define VMEM_SLICE_NS   1000000ull              /* the lock is not held longer than about this for one step */
#define VMEM_PIECE      (4ull << 20)            /* given back to the host at once */
#define VMEM_HOST_KEEP  (256ull << 20)          /* of the host's free memory, left alone */

/* What the platform gives (vslop_kvm.c, vslop.c set vmem_plat at start).
 * Every call under the device lock. */
typedef struct {
    /* address space for `bytes`, 2 MB-aligned, no memory yet; NULL = no.
     * end: the guest address the region ends at; blocks: how many
     * mappings it will take. why: the reason of a no */
    uint8_t *(*reserve)(uint64_t bytes, uint64_t end, uint32_t blocks, char *why, size_t whyn);
    /* memory (zeroes) for a block, then its place in the guest. 0: the
     * host refused and nothing of it is left */
    int (*plug)(uint32_t idx, uint8_t *host, uint64_t gpa, uint64_t n);
    /* out of the guest: no CPU reaches it any more. 0 = it is still there.
     * With no VM (a machine reset): nothing to do, 1 */
    int (*unmap)(uint32_t idx, uint64_t gpa, uint64_t n);
    void (*release)(uint8_t *host, uint64_t n);   /* unmapped memory back to the host */
    uint64_t (*avail)(void);                    /* bytes of memory the host can give to programs now; 0 = cannot tell */
} VmemPlat;
extern const VmemPlat *vmem_plat;

extern uint64_t g_mem_max, g_mem_now;           /* -mem-max, -mem-now: bytes, 0 = not given */
/* After the options: checks them against -m, and clears g_mem_max when
 * there is nothing to add. die()s with a message on a maximum below -m. */
void vmem_options(void);
#define VMEM_USAGE \
    "  -mem-max MB  the most memory the VM can be given while it runs (needs a driver in\n" \
    "            the guest: virtio-mem). -m is what it starts with and never goes\n" \
    "            below. Default: none, the size is fixed\n" \
    "  -mem-now MB  with -mem-max: the size asked for from the start, between the two\n" \
    "            (\"memory set\" on the control port keeps it current in vm.cfg)\n"

void virtio_mem_register(void);
void vmem_poll(void);                           /* from machine_poll(), under LOCK() */

typedef struct {
    uint64_t start, now, asked, max;            /* the guest's memory in bytes: -m, there now, wanted, the most */
    uint64_t block;                             /* sizes change in steps of this */
    int driver;                                 /* a driver runs in the guest */
    int refused;                                /* the host could not give the last growth */
} VmemInfo;
/* Lock held. 0: no -mem-max (start = now = asked = max). */
int vmem_info(VmemInfo *out);
/* Ask for `bytes` of memory in all (lock held): 1 = asked for, rounded up
 * to a block; 0 = refused, nothing changed, why says it. */
int vmem_ask(uint64_t bytes, char *why, size_t whyn);
void vmem_stat(char *out, size_t n);

/* ---- snapshots (core/vslop_snap.c), every vCPU parked, lock held */
void vmem_settle(void);                         /* a request half done is finished: before a save */
int vmem_plugged(uint32_t *first, uint32_t *n); /* the next run of blocks that are there, from *first on; 0 = none */
/* HRM0's head: the region and the blocks. vmem_hram_head() puts it (its
 * length: vmem_hram_head_len()); vmem_hram_check() reads it from a file,
 * checks it against this machine and notes its blocks for gpa_snap_ok();
 * *bytes: the contents that follow. vmem_hram_plug(): those blocks there,
 * for the contents; 0 = the host has not enough memory (snap_err). */
void vmem_hram_head(SnapBuf *b);
uint32_t vmem_hram_head_len(void);
int vmem_hram_check(SnapRd *r, uint64_t *bytes);
int vmem_hram_plug(void);
void vmem_snap_begin(void);                     /* a pass over a snapshot starts: no blocks noted */
void vmem_snap_end(void);                       /* it is over, whatever became of it */
void snap_save_vmem(SnapBuf *out);
int snap_load_vmem(SnapRd *r, int apply);
const char *snap_vmem_needed(void);
void snap_vmem_absent(void);
int snap_vmem_had_state(void);

#endif /* VSLOP_DEV_DEV_VIRTIO_MEM_H */
