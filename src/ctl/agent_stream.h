/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * agent_stream.h - the guest agent (ctl/agent.h) over a connected byte
 * stream instead of the virtio-serial port: with -engine hcs a Hyper-V
 * socket (src/host/agent_hvsock_win.c, docs/GUEST_AGENT.md "Transports");
 * in the tests a socket pair or a vsock connection. Portable: the
 * platform gives the stream's three calls, this file runs the session.
 *
 * One connection is served at a time, on the caller's thread, until the
 * guest closes it, an error, or *stop; the agent's session is the
 * connection's (agent_tr_open()). The guest is the attacker: everything it
 * sends goes through agent.c exactly as from the port (the decoder's
 * bounds, the parsers, the per-session limits); this file adds no limit of
 * its own that is higher and none that is lower. At most AGS_READ_MAX
 * bytes are read per wake and handed over under the device lock; writes
 * never wait (a guest that does not read fills agent.c's bounded queue,
 * and the host's requests then answer "busy").
 *
 * Threads: agent_stream_serve() on its own thread (one at a time); the
 * write function (agent_stream_transport) is called by agent.c with the
 * device lock held, from any thread, and sends on the connection being
 * served (none: nothing taken).
 */
#ifndef VSLOP_CTL_AGENT_STREAM_H
#define VSLOP_CTL_AGENT_STREAM_H
#include <stdint.h>
#include "plat.h"
#include "ctl/agent.h"

enum { AGS_READ = 1, AGS_WRITE = 2 };
typedef struct {
    void *ctx;
    /* > 0 bytes read (at most n), 0 = the other side closed, -1 = nothing now, -2 = error */
    int (*recv)(void *ctx, uint8_t *p, uint32_t n);
    /* bytes taken (at most n), 0 = none now, -1 = error; never waits */
    int (*send)(void *ctx, const uint8_t *p, uint32_t n);
    /* wait up to ms for what want asks (AGS_READ, AGS_WRITE): the bits that
     * are ready (a closed or failed connection reads as AGS_READ), 0 = none
     * in time, -1 = error */
    int (*wait)(void *ctx, int want, uint32_t ms);
} AgentStream;

#define AGS_POLL_MS   50u        /* agent_tr_poll() this often, and the longest wait */
#define AGS_READ_MAX  65536u     /* bytes read per wake */

/* The transport agent_init_on() / agent_setup_on() take for a stream. */
extern const AgentTransport agent_stream_transport;

/* Serve one connection (see above). 0 = the guest closed it, 1 = *stop,
 * -1 = an error on the stream (or no memory). */
int agent_stream_serve(const AgentStream *s, volatile atom_t *stop);

#endif /* VSLOP_CTL_AGENT_STREAM_H */
