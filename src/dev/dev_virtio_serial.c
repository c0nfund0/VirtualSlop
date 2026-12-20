/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_serial.c - see dev_virtio_serial.h. */
#include "dev/dev_virtio_serial.h"
#include "dev/dev_pci.h"
#include "ctl/agent_proto.h"

#define VSER_SLOT       6
#define VSER_QSIZE      128
#define VSER_CQSIZE     32
#define VSER_CQ         8             /* control messages waiting for the driver's buffers */
#define VSER_PORT       1u
#define VSER_F_MULTIPORT (1ull << 1)
enum { VQ_RX0, VQ_TX0, VQ_CRX, VQ_CTX, VQ_RX1, VQ_TX1, VSER_NQ };
/* control events (virtio 1.2, 5.3.6.2) */
enum { VC_DEVICE_READY = 0, VC_DEVICE_ADD = 1, VC_DEVICE_REMOVE = 2, VC_PORT_READY = 3, VC_CONSOLE_PORT = 4,
       VC_RESIZE = 5, VC_PORT_OPEN = 6, VC_PORT_NAME = 7 };

int g_vser;

/* All of it under the device lock. */
static struct {
    VirtioDev v;
    VioChain ch;                       /* control queues */
    VioChain txc, rxc;                 /* port 1: the backend may send from inside a transmit */
    uint8_t buf[65536];
    int added;                         /* DEVICE_ADD of port 1 queued */
    int port_ready;                    /* the driver set the port up */
    int guest_open;                    /* a guest program has it open */
    int tx_more;                       /* transmit chains left for the next poll */
    struct { uint32_t id; uint16_t event, value; } cq[VSER_CQ];
    int cqn;
    const VserBackend *be;
    uint64_t to_guest, from_guest;
} vs;

void vser_set_backend(const VserBackend *be) { vs.be = be; }
int vser_guest_open(void) { return vs.guest_open; }

static int vser_running(void)
{
    return vs.v.pci && (vs.v.status & VIRTIO_S_DRIVER_OK) && !(vs.v.status & VIRTIO_S_NEEDS_RST) && vio_dma_ok(&vs.v) &&
           (vs.v.drv_features & VSER_F_MULTIPORT);
}

static void vser_set_open(int open)
{
    if (vs.guest_open == open) return;
    vs.guest_open = open;
    if (vs.be && vs.be->open) vs.be->open(open);
}

/* ---- control messages to the driver */
static void vser_ctl_flush(void)
{
    int sent = 0;
    while (vs.cqn && vser_running()) {
        int r = virtq_pop(&vs.v, VQ_CRX, &vs.ch);
        if (r <= 0) break;
        uint8_t m[8 + sizeof AGP_PORT_NAME];
        agp_p32(m, vs.cq[0].id); agp_p16(m + 4, vs.cq[0].event); agp_p16(m + 6, vs.cq[0].value);
        uint32_t n = 8;
        if (vs.cq[0].event == VC_PORT_NAME) { memcpy(m + 8, AGP_PORT_NAME, sizeof AGP_PORT_NAME - 1); n += (uint32_t)sizeof AGP_PORT_NAME - 1; }
        uint32_t w = n <= vs.ch.wr_len ? n : 0;   /* a buffer too small for the message: given back empty */
        if (w) vio_write(&vs.v, &vs.ch, 0, m, w);
        virtq_push_id(&vs.v, VQ_CRX, vs.ch.head, w);
        sent = 1;
        memmove(vs.cq, vs.cq + 1, (size_t)(vs.cqn - 1) * sizeof vs.cq[0]);
        vs.cqn--;
    }
    if (sent) virtq_kick_guest(&vs.v, VQ_CRX);
}
static void vser_ctl_send(uint32_t id, uint16_t event, uint16_t value)
{
    if (vs.cqn == VSER_CQ) return;   /* bounded: PORT_READY checks for room first */
    vs.cq[vs.cqn].id = id; vs.cq[vs.cqn].event = event; vs.cq[vs.cqn].value = value;
    vs.cqn++;
    vser_ctl_flush();
}

/* ---- control messages from the driver */
static void vser_ctl_msg(uint32_t id, uint16_t event, uint16_t value)
{
    switch (event) {
    case VC_DEVICE_READY:
        if (value == 1 && !vs.added) { vs.added = 1; vser_ctl_send(VSER_PORT, VC_DEVICE_ADD, 1); }
        break;
    case VC_PORT_READY:
        /* Answered every time, as QEMU does: Windows' vioserial sends
         * PORT_READY again from each D0Entry of the port (a device restart,
         * a power transition) after D0Exit cleared its HostConnected, and
         * refuses writes (STATUS_CANT_WAIT) until PORT_OPEN 1 comes again. */
        if (id != VSER_PORT || value != 1 || !vs.added) break;
        vs.port_ready = 1;
        if (vs.cqn > VSER_CQ - 2) break;   /* a driver posting no buffers: nothing more queued */
        vser_ctl_send(VSER_PORT, VC_PORT_NAME, 1);
        vser_ctl_send(VSER_PORT, VC_PORT_OPEN, 1);   /* the host end is always there */
        break;
    case VC_PORT_OPEN:
        if (id == VSER_PORT && vs.port_ready) vser_set_open(value != 0);
        break;
    default: break;   /* the others are the device's to send, or about consoles */
    }
}
static void vser_ctl_rx(void)
{
    for (int k = 0; k < VSER_CQSIZE; k++) {
        int r = virtq_pop(&vs.v, VQ_CTX, &vs.ch);
        if (r <= 0) break;
        uint8_t m[8];
        uint16_t head = vs.ch.head;
        int ok = vs.ch.rd_len >= 8 && vio_read(&vs.v, &vs.ch, 0, m, 8) == 8;
        virtq_push_id(&vs.v, VQ_CTX, head, 0);
        if (ok) vser_ctl_msg(agp_g32(m), agp_g16(m + 4), agp_g16(m + 6));
    }
    virtq_kick_guest(&vs.v, VQ_CTX);
}

/* ---- data */
/* What the guest wrote: port 1's to the backend, port 0's thrown away. */
static void vser_tx(int qi)
{
    int any = 0;
    vs.tx_more = 0;
    for (int k = 0;; k++) {
        if (k == VSER_QSIZE) { vs.tx_more = 1; break; }   /* vser_poll() comes back */
        int r = virtq_pop(&vs.v, qi, &vs.txc);
        if (r <= 0) break;
        uint16_t head = vs.txc.head;
        if (qi == VQ_TX1 && vs.be && vs.be->from_guest) {
            if (vs.txc.rd_len > VSER_CHAIN_MAX) vs.be->from_guest(NULL, 0);
            else
                for (uint64_t off = 0; off < vs.txc.rd_len;) {
                    uint64_t want = vs.txc.rd_len - off < sizeof vs.buf ? vs.txc.rd_len - off : sizeof vs.buf;
                    uint64_t got = vio_read(&vs.v, &vs.txc, off, vs.buf, want);
                    if (got != want) { vs.be->from_guest(NULL, 0); break; }
                    vs.from_guest += got;
                    vs.be->from_guest(vs.buf, (uint32_t)got);
                    off += got;
                }
        }
        virtq_push_id(&vs.v, qi, head, 0);
        any = 1;
    }
    if (any) virtq_kick_guest(&vs.v, qi);
}

uint32_t vser_to_guest(const uint8_t *p, uint32_t n)
{
    uint32_t done = 0;
    if (!vser_running() || !vs.port_ready) return 0;
    while (done < n) {
        int r = virtq_pop(&vs.v, VQ_RX1, &vs.rxc);
        if (r <= 0) break;
        uint32_t k = n - done;
        if (k > vs.rxc.wr_len) k = (uint32_t)vs.rxc.wr_len;
        if (k) vio_write(&vs.v, &vs.rxc, 0, p + done, k);
        virtq_push_id(&vs.v, VQ_RX1, vs.rxc.head, k);
        done += k;
    }
    vs.to_guest += done;
    if (done) virtq_kick_guest(&vs.v, VQ_RX1);
    return done;
}

static void vser_notify(VirtioDev *v, int q)
{
    (void)v;
    switch (q) {
    case VQ_CTX: vser_ctl_rx(); break;
    case VQ_CRX: vser_ctl_flush(); break;
    case VQ_TX0: case VQ_TX1: vser_tx(q); break;
    case VQ_RX1: if (vs.be && vs.be->room) vs.be->room(); break;
    default: break;
    }
}

void vser_poll(void)
{
    if (!g_vser || !vs.v.pci) return;
    if (vs.tx_more && vser_running()) vser_tx(VQ_TX1);
    if (vs.cqn && vser_running()) vser_ctl_flush();
    if (vs.be && vs.be->poll) vs.be->poll();
}

static void vser_dev_reset(VirtioDev *v)
{
    (void)v;
    vs.added = vs.port_ready = vs.tx_more = 0;
    vs.cqn = 0;
    vser_set_open(0);
}
static void vser_pci_add(void) { virtio_pci_add(&vs.v); }

void virtio_serial_register(void)
{
    if (!g_vser) return;
    VirtioDev *v = &vs.v;
    v->slot = VSER_SLOT;
    v->virtio_id = 3;
    v->class_rev = 0x07800001u;
    v->bar = 0;
    v->nq = VSER_NQ;
    for (int i = 0; i < VSER_NQ; i++) v->qmax[i] = (i == VQ_CRX || i == VQ_CTX) ? VSER_CQSIZE : VSER_QSIZE;
    v->dev_features = VSER_F_MULTIPORT;
    memset(v->devcfg, 0, 12);
    agp_p32(v->devcfg + 4, 2);         /* max_nr_ports: port 0 (unused) and port 1 */
    v->devcfg_len = 12;                /* cols, rows, max_nr_ports, emerg_wr */
    v->queue_notify = vser_notify;
    v->dev_reset = vser_dev_reset;
    virtio_register(v);
    pci_add_device(vser_pci_add);
}

/* ---------------------------------------------------------- snapshot
 * The transport and the port's state. src/core/vslop_snap_dev.c refuses a
 * save while the backend has a message half sent or received. */
void snap_save_vser(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_vser != 0));
    if (g_vser) {
        LOCK();
        snap_put_vio(&b, &vs.v);
        snap_pu8(&b, (uint8_t)vs.added); snap_pu8(&b, (uint8_t)vs.port_ready); snap_pu8(&b, (uint8_t)vs.guest_open);
        snap_pu8(&b, (uint8_t)vs.tx_more);
        snap_pu32(&b, (uint32_t)vs.cqn);
        for (int i = 0; i < vs.cqn; i++) { snap_pu32(&b, vs.cq[i].id); snap_pu16(&b, vs.cq[i].event); snap_pu16(&b, vs.cq[i].value); }
        UNLOCK();
    }
    snap_section(out, SNAP_T_VSER, &b);
}
int snap_load_vser(SnapRd *r, int apply)
{
    uint8_t present, added, ready, open, more;
    uint32_t cqn;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_vser != 0)) return snap_fail("the snapshot was taken %s -agent; this machine is %s it",
                                                    present ? "with" : "without", g_vser ? "with" : "without");
    if (!present) return 1;
    VirtioDev *t = (VirtioDev *)malloc(sizeof *t);
    if (!t) return snap_fail("out of memory");
    int ok = snap_get_vio(r, t, &vs.v) && snap_gu8(r, &added) && snap_gu8(r, &ready) && snap_gu8(r, &open) &&
             snap_gu8(r, &more) && snap_gu32(r, &cqn) && cqn <= VSER_CQ;
    struct { uint32_t id; uint16_t event, value; } cq[VSER_CQ];
    for (uint32_t i = 0; ok && i < cqn; i++) ok = snap_gu32(r, &cq[i].id) && snap_gu16(r, &cq[i].event) && snap_gu16(r, &cq[i].value);
    if (ok && apply) {
        LOCK();
        snap_vio_apply(&vs.v, t);
        vs.added = added != 0; vs.port_ready = ready != 0; vs.tx_more = more != 0;
        vs.cqn = (int)cqn;
        memcpy(vs.cq, cq, cqn * sizeof cq[0]);
        /* the backend's session starts again, as after the guest reopened the port */
        vser_set_open(0);
        vser_set_open(open != 0);
        if (vs.be && vs.be->restored) vs.be->restored();
        UNLOCK();
    }
    free(t);
    return ok;
}
