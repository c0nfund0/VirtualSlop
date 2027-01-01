/* SPDX-License-Identifier: GPL-3.0-or-later */
/* agent_stream.c - see agent_stream.h. */
#include "ctl/agent_stream.h"
#include "core/base.h"

/* Under the device lock. */
static struct {
    const AgentStream *cur;     /* the connection being served, NULL = none */
    int full;                   /* a write was cut short: wait until it can take more */
    int err;                    /* a write failed: the session ends */
} ags;

static uint32_t ags_write(const uint8_t *p, uint32_t n)
{
    if (!ags.cur || ags.err || !n) return 0;
    int k = ags.cur->send(ags.cur->ctx, p, n);
    if (k < 0 || (uint32_t)k > n) { ags.err = 1; return 0; }
    if ((uint32_t)k < n) ags.full = 1;
    return (uint32_t)k;
}
const AgentTransport agent_stream_transport = { "Hyper-V socket", ags_write };

int agent_stream_serve(const AgentStream *s, volatile atom_t *stop)
{
    uint8_t *buf = (uint8_t *)malloc(AGS_READ_MAX);
    if (!buf) return -1;
    LOCK();
    ags.cur = s; ags.full = 0; ags.err = 0;
    agent_tr_open(1);               /* a new session: our HELLO asks for the guest's */
    UNLOCK();
    uint64_t last_poll = host_ns();
    int why;
    for (;;) {
        if (ATOM_LOAD(stop)) { why = 1; break; }
        LOCK();
        int err = ags.err, full = ags.full;
        UNLOCK();
        if (err) { why = -1; break; }
        int r = s->wait(s->ctx, AGS_READ | (full ? AGS_WRITE : 0), AGS_POLL_MS);
        if (r < 0) { why = -1; break; }
        if (r & AGS_READ) {
            int k = s->recv(s->ctx, buf, AGS_READ_MAX);
            if (k == 0) { why = 0; break; }
            if (k < -1 || k > (int)AGS_READ_MAX) { why = -1; break; }
            if (k > 0) {
                LOCK();
                agent_tr_bytes(buf, (uint32_t)k);
                UNLOCK();
            }
        }
        if (r & AGS_WRITE) {
            LOCK();
            ags.full = 0;
            agent_tr_room();
            UNLOCK();
        }
        uint64_t now = host_ns();
        if (now - last_poll >= AGS_POLL_MS * 1000000ull) {
            last_poll = now;
            LOCK();
            agent_tr_poll();
            UNLOCK();
        }
    }
    LOCK();
    agent_tr_open(0);               /* half-received files deleted, waiting requests ended */
    ags.cur = NULL; ags.full = 0; ags.err = 0;
    UNLOCK();
    free(buf);
    return why;
}
