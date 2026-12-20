/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_rng.h - virtio-rng (entropy device; `-rng`, on by default):
 * random bytes for the guest's kernel from the host's CSPRNG, so a fresh
 * guest's crypto (SSH host keys, TLS) never starts from a weak pool.
 * Linux's virtio_rng (hw_random: /dev/hwrng, fed into the kernel's pool),
 * Windows' viorng from virtio-win. Written from the OASIS virtio 1.2
 * specification, section 5.4 (entropy device); no code from other
 * emulators.
 *
 * What the guest sees: one PCI function on dev_virtio.h's modern
 * transport (BAR0, MSI-X) at 00:18.0, 1AF4:1044, class FF0000h (other),
 * no device features, no configuration bytes, one queue (requestq, at
 * most VRNG_QSIZE entries): the driver posts device-writable buffers and
 * the device fills each with random bytes and hands it back with the
 * count written.
 *
 * Where the bytes come from: host_random() only (BCryptGenRandom on
 * Windows, getrandom() on Linux): the same source as every other secret
 * vslop makes. If it fails, no bytes are given: the request waits and is
 * tried again from the poll (fail closed; never other bytes).
 *
 * How much (the guest decides how often it asks; CODING.md 2.4, 2.5):
 *   - per doorbell or poll: at most VRNG_KICK_BYTES, and at most
 *     VRNG_QSIZE buffers; at most VRNG_REQ_MAX bytes into one buffer
 *     (a larger buffer gets that much: the driver asks again);
 *   - in all: a token bucket of VRNG_RATE bytes a second, VRNG_BURST
 *     deep (full at reset, so a booting guest gets its first bytes at
 *     once). Requests beyond it wait in the ring and are served from
 *     vrng_poll() as the bucket refills. No allocation, no host thread.
 *
 * Security (the guest writes the queue and the buffers): dev_virtio.h's
 * checks on queues and chains apply; nothing is read from the guest's
 * buffers; a read-only or empty buffer is handed back with 0 bytes.
 * Snapshots: section RNG0 (snap_save_vrng()): the transport. The bucket is
 * host time: full again after a load. A snapshot without the device (vslop
 * 0.3 or older, or -rng off) loads with it: its PCI function is
 * snap_optional and the device starts as at power-on (snap_vrng_absent()).
 *
 * Not implemented: nothing the specification asks of the device is left
 * out (it has no features or configuration).
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_RNG_H
#define VSLOP_DEV_DEV_VIRTIO_RNG_H
#include "core/base.h"
#include "core/snap_fmt.h"

#define VRNG_SLOT        0x18           /* PCI device number */
#define VRNG_QSIZE       64u
#define VRNG_REQ_MAX     4096u          /* bytes into one buffer */
#define VRNG_KICK_BYTES  (64u << 10)    /* per doorbell or poll */
#define VRNG_RATE        (1u << 20)     /* bytes a second, on average */
#define VRNG_BURST       (64u << 10)    /* the bucket's depth */

extern int g_rng;                       /* -rng [on|off]: the device exists (on by default) */
/* -rng, -rng on, -rng off: 1 = taken (options.c's table) */
int rng_option(int argc, char **argv, int *i);
#define RNG_USAGE \
    "  -rng [on|off]  virtio-rng: random bytes for the guest's kernel from the host\n" \
    "            (on by default; PCI 00:18.0). -rng off: no device\n"
void virtio_rng_register(void);
void vrng_poll(void);                   /* from machine_poll(), under LOCK() */
void vrng_stat(char *out, size_t n);    /* bytes given, requests waiting */

void snap_save_vrng(SnapBuf *out);
int snap_load_vrng(SnapRd *r, int apply);
const char *snap_vrng_needed(void);     /* a snapshot without RNG0: NULL, it loads (an older vslop's) */
void snap_vrng_absent(void);
int snap_vrng_had_state(void);          /* the last RNG0 section held the device (it was on when saved) */            /* after loading such a snapshot: the device as at power-on */

#endif /* VSLOP_DEV_DEV_VIRTIO_RNG_H */
