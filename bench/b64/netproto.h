/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * netproto.h - the UDP protocol between vslbench64's network tests (the
 * benchmark OS, net.c, or vslbench-host's loopback baseline) and
 * `vslbench-host -net-server` (hostnet.c). Default port 5201.
 *
 * Every message starts with this header; fields big-endian:
 *    0  magic "VB64"
 *    4  op (NP_*)
 *    5  version (1)
 *    6  reserved
 *    8  session   chosen by the client per test; the server keeps counters per session
 *   12  seq       ECHO: matched by the client; BLAST: a repeat of the same seq is ignored
 *   16  cookie    from HELLO_OK; every request but HELLO must carry it
 *   24  a, 28 b   (32-bit) BLAST: payload bytes, milliseconds
 *   32  c, 40 d   (64-bit) SINK_REPORT / BLAST_END: packets, payload bytes
 * Control messages are NP_MIN bytes; data messages (SINK, BLAST_DATA)
 * NP_MIN to NP_MAX.
 *
 * Exchanges (client -> server -> client):
 *   HELLO -> HELLO_OK (with the cookie for this address and port)
 *   ECHO -> ECHO_R (the same bytes, op changed)
 *   SINK... (counted, no answer), then SINK_END -> SINK_REPORT
 *   BLAST(a bytes, b ms) -> BLAST_DATA... for b ms, then BLAST_END x3
 * No answer is ever larger than its request except BLAST, which needs the
 * cookie: the cookie only reaches the address that asked for it, so a
 * forged source address cannot aim a blast at someone else.
 */
#ifndef VSLBENCH64_NETPROTO_H
#define VSLBENCH64_NETPROTO_H
#include <stdint.h>

#define NP_PORT       5201
#define NP_CLIENT_PORT 40164       /* the benchmark OS's source port */
#define NP_HDR        48
#define NP_MIN        64
#define NP_MAX        1472         /* one Ethernet frame of UDP payload */
#define NP_BLAST_MS_MAX 5000

enum { NP_HELLO = 1, NP_HELLO_OK, NP_ECHO, NP_ECHO_R, NP_SINK, NP_SINK_END, NP_SINK_REPORT,
       NP_BLAST, NP_BLAST_DATA, NP_BLAST_END };

static inline void np_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static inline uint32_t np_get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void np_put64(uint8_t *p, uint64_t v) { np_put32(p, (uint32_t)(v >> 32)); np_put32(p + 4, (uint32_t)v); }
static inline uint64_t np_get64(const uint8_t *p) { return (uint64_t)np_get32(p) << 32 | np_get32(p + 4); }

/* a header for op into p (NP_MIN bytes zeroed first by the caller) */
static inline void np_hdr(uint8_t *p, int op, uint32_t session, uint32_t seq, uint64_t cookie)
{
    p[0] = 'V'; p[1] = 'B'; p[2] = '6'; p[3] = '4';
    p[4] = (uint8_t)op; p[5] = 1; p[6] = p[7] = 0;
    np_put32(p + 8, session); np_put32(p + 12, seq); np_put64(p + 16, cookie);
}
/* the op of a valid message of len bytes, else 0 */
static inline int np_op(const uint8_t *p, uint32_t len)
{
    if (len < NP_MIN || len > NP_MAX || p[0] != 'V' || p[1] != 'B' || p[2] != '6' || p[3] != '4' || p[5] != 1) return 0;
    return p[4] >= NP_HELLO && p[4] <= NP_BLAST_END ? p[4] : 0;
}

#endif /* VSLBENCH64_NETPROTO_H */
