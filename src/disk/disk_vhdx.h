/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_vhdx.h - Hyper-V's VHDX disk images, read and written in place: the
 * format, with no host calls (the caller gives the file as a VhdxIo).
 * disk/disk_vhdx_host.h binds it to a host file for the native engine's
 * disks; the HCS engine opens the same file through Hyper-V itself.
 *
 * Format: Microsoft's "[MS-VHDX]: Virtual Hard Disk v2 (VHDX) File Format"
 * (version 1.0 of the format; little-endian; GUIDs as Windows stores them):
 *   0      file type identifier, "vhdxfile" + creator (64 KB)
 *   64 KB  header 1, 128 KB header 2 (4 KB each: "head", CRC-32C, sequence
 *          number, file/data write GUIDs, log GUID, log version 0, version
 *          1, log length and offset). The valid one with the higher
 *          sequence number is current.
 *   192 KB region table 1, 256 KB region table 2 ("regi", CRC-32C over
 *          64 KB): where the BAT and the metadata region are. Table 1 is
 *          used when its checksum holds, else table 2.
 *   the log (a circular buffer of entries of 4 KB sectors; header's LogGuid
 *          zero = empty), the metadata region (a table of items: file
 *          parameters - block size 1..256 MB, a power of two, has-parent -;
 *          virtual disk size; logical sector size 512 or 4096; physical
 *          sector size 512 or 4096; page 83 data; the parent locator), the
 *          BAT (u64 entries: state in bits 0-2, file offset in MB in bits
 *          20-63; one sector-bitmap entry after each chunk-ratio payload
 *          entries, chunk ratio = 2^23 * logical sector size / block size).
 *
 * Log replay (the spec's 2.3.3): on open, when the header names a log, the
 * whole log is read and checked before anything is written: the active
 * sequence is the one with the highest sequence number whose entries are
 * all valid (signature, length, log GUID, CRC-32C over the entry, every
 * descriptor's and data sector's sequence number) and run from the head's
 * tail to the head in consecutive sequence numbers. Its data and zero
 * descriptors are then written in order, flushed, the file extended to the
 * head's LastFileOffset, and the headers updated to an empty log. A file
 * with a log to replay opened read-only is refused, with a message.
 *
 * Writes: data into an allocated (fully present) block goes straight to the
 * file. A first write to a block: the file grows by one block (1 MB
 * aligned, new space reads as zeros), the data is written there and
 * flushed; then a log entry holding the BAT's 4 KB page with the new entry
 * is written and flushed; then the page is written in place and flushed;
 * then the entry, no longer needed, is overwritten with zeros and flushed.
 * A crash at any point leaves a file whose BAT points only at written data
 * (at worst an unused block at the end; or a log entry the next open
 * replays). The first write of a session also gives the file new file and
 * data write GUIDs and a log GUID (both headers, flushed). Between
 * allocations the log holds no valid entry, so a file vslop never closed
 * (the process ended) opens read-only in any reader; a clean close also
 * sets the log GUID back to zero.
 *
 * Implemented: dynamic and fixed VHDX, 512-byte and 4 KB logical sectors
 * (the caller decides whether its controller can show 4 KB ones), log
 * replay, writes, creating a new dynamic VHDX, and (VHDX_ALLOW_PARENT)
 * differencing VHDX: the parent locator parsed (bounded: VHDX_LOCATOR_MAX
 * bytes, VHDX_LOCATOR_KEYS pairs, VHDX_PATH_UNITS per path, every key at
 * most once), reads of what the child does not hold from the parent the
 * caller opened (disk_chain.h finds, confines and checks it), partly
 * present blocks through their sector bitmap. A write to a block the
 * child does not hold whole copies the rest of the block from the parent
 * first (data flushed before the BAT entry, as above): vslop's writes
 * leave only fully present blocks. A relink rewrites the locator and the
 * metadata table's entry for it in one log entry. Not here: TRIM (a
 * discard is a hint: ignored), shrinking or compacting the file.
 *
 * Growing the disk (vhdx_grow()): what the bigger disk needs is written
 * first where nothing refers to it - the BAT's new entries in the room
 * behind the old ones, or a whole bigger BAT in a new region at the end of
 * the file (the old region stays unused); a fixed disk's new blocks at the
 * end - and flushed. Then one log entry, flushed, holds every page that
 * makes it count: the disk size item and, with a new region, both region
 * tables. A stop at any point leaves the old disk, or a log whose replay
 * gives the whole new one.
 *
 * A log entry the host then refused to let vslop apply is taken back (the
 * pages as they were, the entry invalid) before anything else is written.
 *
 * Untrusted input (the file is one the user opens; AGENTS.md security
 * rule 1): every field is bounded - the log at most VHDX_LOG_MAX, the BAT
 * at most VHDX_BAT_MAX entries, the disk at most VHDX_SIZE_MAX, at most
 * VHDX_TABLE_ENTRIES region and metadata entries - and every offset is
 * checked against the file's size and against the other regions (a
 * payload block may not overlap the headers, the log, the BAT or the
 * metadata) before it is used. Replay writes nothing into the first 256 KB
 * of the file or into the log itself; zero descriptors are bounded in
 * total (VHDX_REPLAY_ZERO_MAX) and the search for the active sequence
 * tries at most VHDX_LOG_TRIES heads, so a hostile log costs bounded work.
 *
 * Threads: a Vhdx belongs to its disk; the caller serialises calls on it
 * (as it does for a VDI: the device lock, or the one AHCI worker).
 */
#ifndef VSLOP_DISK_DISK_VHDX_H
#define VSLOP_DISK_DISK_VHDX_H
#include <stddef.h>
#include <stdint.h>

#define VHDX_SIZE_MAX        (64ull << 40)   /* the format's limit for the virtual disk */
#define VHDX_FILE_MAX        (VHDX_SIZE_MAX + (1ull << 40))   /* the disk, the BAT, the log, slack */
#define VHDX_LOG_MAX         (32u << 20)     /* Hyper-V and qemu-img make 1 MB logs */
#define VHDX_BAT_MAX         (1u << 24)      /* entries: 128 MB of table, 512 TB in 32 MB blocks */
#define VHDX_TABLE_ENTRIES   2047u           /* region and metadata tables, the format's limit */
#define VHDX_LOG_TRIES       16              /* heads tried when the newest log entries are damaged */
#define VHDX_REPLAY_ZERO_MAX (4ull << 30)    /* bytes zero descriptors may write in one replay */
#define VHDX_BLOCK_DEFAULT   (32u << 20)     /* what Hyper-V gives a dynamic disk */
#define VHDX_MB              (1u << 20)
#define VHDX_DIFF_BLOCK      (2u << 20)      /* what Hyper-V gives a differencing disk, and vslop's */
#define VHDX_LOCATOR_MAX     (64u << 10)     /* a parent locator item's bytes */
#define VHDX_LOCATOR_KEYS    64              /* its key-value pairs */
#define VHDX_PATH_UNITS      1024            /* UTF-16 units of a locator path (UTF16_PATH_UNITS) */
#define VHDX_PATH_MAX        (3 * VHDX_PATH_UNITS + 1)   /* its UTF-8 bytes, with the NUL */

/* vhdx_open()'s flags */
#define VHDX_ALLOW_PARENT    1   /* a differencing VHDX is opened (reads need vhdx_set_parent()) */
#define VHDX_KEEP_DATA_GUID  2   /* writes keep the DataWriteGuid: a merge into a parent whose
                                  * child shadows every block written (its children stay valid) */

/* The file. pwrite, flush and resize may be NULL for a read-only open.
 * resize: the file becomes size bytes, new bytes reading as zeros. */
typedef struct {
    int (*pread)(void *ctx, uint64_t off, void *buf, uint32_t n);          /* 1 = all n read */
    int (*pwrite)(void *ctx, uint64_t off, const void *buf, uint32_t n);   /* 1 = all n written */
    int (*flush)(void *ctx);                                               /* 1 = on stable storage */
    int (*resize)(void *ctx, uint64_t size);                               /* 1 = ok */
    int (*random)(void *p, size_t n);                                      /* 1 = n random bytes (GUIDs) */
    uint64_t size;   /* the file's size when opened */
    void *ctx;
} VhdxIo;

typedef struct Vhdx Vhdx;

typedef struct {
    uint64_t size;          /* the virtual disk, bytes */
    uint32_t block;         /* payload block size, bytes */
    uint32_t lss, pss;      /* logical and physical sector sizes */
    int has_parent;         /* a differencing VHDX */
    int fixed;              /* every block is kept in the file */
    int replayed;           /* the open replayed a log */
    uint8_t page83[16];     /* the disk's SCSI page 83 identifier */
    uint8_t data_guid[16];  /* the header's DataWriteGuid: a child's parent_linkage */
    uint64_t blocks_present;
} VhdxInfo;

/* 1 = p (at least 8 bytes: the file's first) is a VHDX's file identifier. */
int vhdx_probe(const uint8_t *p, size_t n);

/* Open the file io describes; rw = writes will come (io->pwrite set). A
 * log is replayed: into the file (rw), or in memory over the file's bytes
 * (read-only: the file is not changed; a parent in a chain, a file another
 * program holds). A differencing VHDX is
 * refused unless flags has VHDX_ALLOW_PARENT. NULL = refused, err says why
 * (no file text in it). */
Vhdx *vhdx_open(const VhdxIo *io, int rw, unsigned flags, char *err, size_t errn);
void vhdx_info(const Vhdx *v, VhdxInfo *o);

/* A differencing VHDX's parent locator (untrusted text: the caller
 * confines the paths, disk_chain.h). linkage: the parent's DataWriteGuid
 * when this child was made (linkage2: a second one Hyper-V may accept).
 * Paths are UTF-8, NUL-free, without control characters, "" when absent;
 * as Windows writes them (backslashes). 1 = a differencing disk. */
typedef struct {
    uint8_t linkage[16], linkage2[16];
    int has_linkage2;
    char rel[VHDX_PATH_MAX], abs[VHDX_PATH_MAX];
} VhdxParent;
int vhdx_parent(const Vhdx *v, VhdxParent *p);
/* Where a differencing VHDX reads what it does not hold: n bytes at off of
 * the parent's disk (the same size). Until set, such reads fail. */
typedef int (*VhdxParentRead)(void *ctx, uint64_t off, void *buf, uint32_t n);
void vhdx_set_parent(Vhdx *v, VhdxParentRead rd, void *ctx);
/* The block holding off: 1 = this file decides its contents (data, or
 * zeros it records), 0 = it reads the parent's (or zeros without one).
 * *len: bytes from off to the block's end, inside the disk. */
int vhdx_extent(const Vhdx *v, uint64_t off, uint64_t *len);
/* Point a differencing VHDX at another parent: its locator rewritten
 * (linkage, rel, abs; "" leaves a path out), through the log in one entry,
 * in the room the old locator had. Its DataWriteGuid stays. 1 = done. */
int vhdx_relink(Vhdx *v, const uint8_t linkage[16], const char *rel, const char *abs);
/* [off, off + n) of the virtual disk; off and n need no alignment but must
 * lie inside the disk. 1 = done; 0 = refused or the file failed
 * (vhdx_error() says why). */
int vhdx_read(Vhdx *v, uint64_t off, void *buf, uint32_t n);
int vhdx_write(Vhdx *v, uint64_t off, const void *buf, uint32_t n);
/* The disk made size bytes large (whole sectors, not smaller; "Growing"
 * above). 1 = done and flushed (or that size already); 0 = refused or
 * failed (vhdx_error()), the disk as it was and v usable. A differencing
 * VHDX is refused; that nothing is built on this one is the caller's to
 * know (a child records this file's DataWriteGuid, which changes). */
int vhdx_grow(Vhdx *v, uint64_t size);
/* 1 = [off, off + n) is known to read as zeros without reading data. */
int vhdx_hole(const Vhdx *v, uint64_t off, uint64_t n);
int vhdx_flush(Vhdx *v);
const char *vhdx_error(const Vhdx *v);
/* the file's size as this open has made it (it grows by whole blocks) */
uint64_t vhdx_file_size(const Vhdx *v);
/* Close: after writes, the log emptied (headers updated, flushed). The io's
 * file stays the caller's. 1 = clean; 0 = the last header update failed
 * (the file is still consistent: the next open replays the log). */
int vhdx_close(Vhdx *v);

/* A new, empty dynamic VHDX for a disk of size bytes (a multiple of 512,
 * 1 MB .. VHDX_SIZE_MAX), block bytes per block (a power of two, 1 MB ..
 * 256 MB; 0 = VHDX_BLOCK_DEFAULT), 512-byte logical and 4 KB physical
 * sectors, as Hyper-V makes them. The whole file is built in memory (a few
 * MB: the headers, a 1 MB log, the metadata and the BAT) for the caller to
 * write at once: *out (free() it), *n bytes. random gives the GUIDs. */
int vhdx_build(uint64_t size, uint32_t block, int (*random)(void *p, size_t n), uint8_t **out, size_t *n,
               char *err, size_t errn);

/* The same as a differencing VHDX on a parent whose DataWriteGuid is
 * linkage, located by rel (relative to this file's folder) and abs (either
 * may be "", not both; UTF-8 paths of at most VHDX_PATH_UNITS units, as
 * Windows writes them), with page83 its identity (vslop's snapshot image
 * UUID). block 0 = VHDX_DIFF_BLOCK. Every block reads the parent's until
 * written. */
int vhdx_build_diff(uint64_t size, uint32_t block, const uint8_t linkage[16], const char *rel, const char *abs,
                    const uint8_t page83[16], int (*random)(void *p, size_t n), uint8_t **out, size_t *n,
                    char *err, size_t errn);

/* CRC-32C (Castagnoli), as the format uses it (exposed for the tests). */
uint32_t vhdx_crc32c(uint32_t crc, const void *p, size_t n);

#endif /* VSLOP_DISK_DISK_VHDX_H */
