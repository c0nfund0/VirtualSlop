/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_rng.c - see dev_virtio_rng.h. */
#include "dev/dev_virtio_rng.h"
#include "dev/dev_virtio.h"
#include "dev/dev_pci.h"

int g_rng = 1;

/* Everything below is under LOCK() (the queue's doorbell, the poll, reset,
 * stat and snapshots all hold it). */
static struct {
    VirtioDev v;
    uint64_t tokens;               /* bytes the bucket allows now, <= VRNG_BURST */
    uint64_t at_ns;                /* host_ns() when tokens was last brought up to date */
    int waiting;                   /* requests were left in the ring: vrng_poll() goes on */
    uint64_t given, served, rng_failed;
} vrng;
static VioChain vrng_ch;
static uint8_t vrng_buf[VRNG_REQ_MAX];

int rng_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-rng")) return 0;
    const char *v = *i + 1 < argc ? argv[*i + 1] : "";
    if (!strcmp(v, "off")) { g_rng = 0; ++*i; }
    else { g_rng = 1; if (!strcmp(v, "on")) ++*i; }
    return 1;
}

static int vrng_running(void)
{
    const VirtioDev *v = &vrng.v;
    return g_rng && v->pci && (v->status & VIRTIO_S_DRIVER_OK) && !(v->status & VIRTIO_S_NEEDS_RST) &&
           vio_dma_ok(v) && v->q[0].enabled;
}

/* The bucket: VRNG_RATE bytes a second since at_ns, up to VRNG_BURST. A
 * clock that went back or a long pause only fills it. */
static void vrng_refill(void)
{
    uint64_t now = host_ns(), dt = now - vrng.at_ns;
    if (now < vrng.at_ns || dt >= 1000000000ull) { vrng.tokens = VRNG_BURST; vrng.at_ns = now; return; }
    uint64_t add = dt * VRNG_RATE / 1000000000ull;   /* dt < 1e9, VRNG_RATE < 2^21: no overflow */
    if (!add) return;                                  /* keep at_ns: the fraction is not lost */
    vrng.tokens = vrng.tokens + add > VRNG_BURST ? VRNG_BURST : vrng.tokens + add;
    vrng.at_ns = now;
}

/* Fill the driver's buffers: at most VRNG_KICK_BYTES and VRNG_QSIZE
 * buffers, within the bucket; what is left waits for vrng_poll(). */
static void vrng_run(void)
{
    VirtioDev *v = &vrng.v;
    vrng.waiting = 0;
    if (!vrng_running()) return;
    vrng_refill();
    uint64_t budget = vrng.tokens < VRNG_KICK_BYTES ? vrng.tokens : VRNG_KICK_BYTES;
    int any = 0;
    for (uint32_t k = 0; k < VRNG_QSIZE && budget; k++) {   /* an empty bucket: the rest later */
        uint16_t save = v->q[0].last_avail;
        int r = virtq_pop(v, 0, &vrng_ch);
        if (r <= 0) break;                                 /* nothing, or the driver broke the rules */
        uint32_t n = budget < VRNG_REQ_MAX ? (uint32_t)budget : VRNG_REQ_MAX;
        if (vrng_ch.wr_len < n) n = (uint32_t)vrng_ch.wr_len;
        if (n && !host_random(vrng_buf, n)) {              /* fail closed: the request goes back to wait */
            v->q[0].last_avail = save;
            vio_hist(v, 'R', 0, save, vrng_ch.head, 0);
            vrng.rng_failed++;
            log_limit(5, LOG_WARN, "virtio-rng: the host's random source failed; the guest's request waits");
            break;
        }
        uint64_t w = n ? vio_write(v, &vrng_ch, 0, vrng_buf, n) : 0;
        virtq_push_id(v, 0, vrng_ch.head, (uint32_t)w);
        budget -= w; vrng.tokens -= w;
        vrng.given += w; vrng.served++;
        any = 1;
    }
    memset(vrng_buf, 0, sizeof vrng_buf);                  /* no copy of given bytes stays behind */
    if (any) virtq_kick_guest(v, 0);
    vrng.waiting = virtq_avail_n(v, 0) != 0;
}

static void vrng_notify(VirtioDev *v, int q)
{
    (void)v;
    if (q == 0) vrng_run();
}

void vrng_poll(void)
{
    if (!g_rng || !vrng.waiting) return;
    vrng_run();
}

void vrng_stat(char *out, size_t n)
{
    LOCK();
    snprintf(out, n, "virtio-rng: %llu bytes in %llu requests%s%s",
             (unsigned long long)vrng.given, (unsigned long long)vrng.served,
             vrng.waiting ? ", requests waiting (rate limit)" : "",
             vrng.rng_failed ? ", the host's random source failed" : "");
    UNLOCK();
}

static void vrng_dev_reset(VirtioDev *v)
{
    (void)v;
    vrng.waiting = 0;
    vrng.tokens = VRNG_BURST;
    vrng.at_ns = host_ns();
}
/* snap_optional: a snapshot from vslop 0.3 or older has no virtio-rng */
static void vrng_pci_add(void) { virtio_pci_add(&vrng.v); if (vrng.v.pci) vrng.v.pci->snap_optional = 1; }

void virtio_rng_register(void)
{
    if (!g_rng) return;
    VirtioDev *v = &vrng.v;
    v->slot = VRNG_SLOT;
    v->virtio_id = 4;
    v->class_rev = 0xFF000001u;                        /* other */
    v->bar = 0;
    v->nq = 1;
    v->qmax[0] = VRNG_QSIZE;
    v->dev_features = 0;
    memset(v->devcfg, 0, sizeof v->devcfg);
    v->devcfg_len = 0;
    v->queue_notify = vrng_notify;
    v->devcfg_write = NULL;
    v->dev_reset = vrng_dev_reset;
    v->ctx = &vrng;
    vrng_dev_reset(v);
    virtio_register(v);
    pci_add_device(vrng_pci_add);
}

/* ---------------------------------------------------------- snapshot */
void snap_save_vrng(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_rng != 0));
    if (g_rng) {
        LOCK();
        snap_put_vio(&b, &vrng.v);
        UNLOCK();
    }
    snap_section(out, SNAP_T_VRNG, &b);
}
static int vrng_snap_state;   /* the last RNG0 section held the device's state */
int snap_vrng_had_state(void) { return vrng_snap_state; }
int snap_load_vrng(SnapRd *r, int apply)
{
    uint8_t present;
    vrng_snap_state = 0;
    if (!snap_gu8(r, &present) || present > 1) return 0;
    /* taken with the device, loaded without it: refused (the guest knew it).
     * Taken without it (-rng off), loaded with it: as an older vslop's
     * snapshot - the device as at power-on (snap_vrng_absent()) */
    if (present && !g_rng) return snap_fail("the snapshot was taken with virtio-rng; this machine is without it (-rng off): start with -rng on");
    if (!present) return 1;
    vrng_snap_state = 1;
    VirtioDev *t = (VirtioDev *)calloc(1, sizeof *t);
    if (!t) return snap_fail("out of memory");
    int ok = snap_get_vio(r, t, &vrng.v);
    if (ok && apply) {
        LOCK();
        snap_vio_apply(&vrng.v, t);
        vrng.tokens = VRNG_BURST;                      /* host time: a new bucket */
        vrng.at_ns = host_ns();
        vrng.waiting = 1;                              /* requests in the ring are served from the poll */
        UNLOCK();
        kick();
    }
    free(t);
    return ok;
}
/* A snapshot without RNG0 (vslop 0.3 or older; owner, 2026-12-20: what
 * 0.2/0.3 wrote keeps loading): that guest never saw the device, so it is
 * left as at power-on - reset, its PCI function's decoding off
 * (snap_pci_finish()) - and the load goes on. */
const char *snap_vrng_needed(void) { return NULL; }
void snap_vrng_absent(void)
{
    if (!g_rng) return;
    LOCK();
    vio_reset(&vrng.v);                                /* calls vrng_dev_reset() */
    UNLOCK();
    log_once(LOG_NOTE, "virtio-rng: the snapshot is from an older vslop (no virtio-rng): the device starts as at power-on");
}
