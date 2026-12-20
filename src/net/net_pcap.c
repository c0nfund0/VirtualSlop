/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_pcap.c - see net_pcap.h. */
#include "net/net_pcap.h"
#include "net/net_user.h"
#include "core/capture.h"

int (*net_cap_create)(const char *path, int reuse, HostFile *f, uint64_t *epoch_us, char *err, size_t errn);

typedef struct {
    /* the options' file (start-up): owned by the options, never freed */
    const char *opt_path;
    uint32_t max_mb;
    /* the capture; all under the device lock (net_pcap.h) */
    int on;                          /* frames are queued */
    int busy;                        /* a writer thread exists: it closes the file and clears this */
    int stopping;                    /* the writer drains the queue, closes the file and ends */
    char path[1024];
    HostFile f;                      /* the writer's once started */
    uint8_t *q;                      /* the queue: qn bytes from qhead, NCAP_QUEUE in all */
    uint32_t qhead, qn;
    uint64_t wr_off;                 /* where the next piece goes in the file */
    uint64_t max, queued;            /* the file's cap; bytes queued so far (its size once written) */
    uint64_t frames, bytes, dropped, written;
    uint64_t t0_ns, t0_us;           /* host_ns() and the wall clock (us since 1970) at the start */
    void *ev;                        /* wakes the writer; made once, never freed */
    atom_t writing;                  /* the writer is in host_pwrite() now (read by the atexit drain) */
    int capped, failed;
} NetCap;
static NetCap ncap[NET_CARDS];

void ncap_set(int card, const char *path, uint32_t max_mb)
{
    if (card < 0 || card >= NET_CARDS) return;
    ncap[card].opt_path = path;
    ncap[card].max_mb = max_mb ? max_mb : NCAP_MB_DEFAULT;
}

static void ncap_put(NetCap *k, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ) {
        uint32_t at = (k->qhead + k->qn) % NCAP_QUEUE, m = NCAP_QUEUE - at < n - i ? NCAP_QUEUE - at : n - i;
        memcpy(k->q + at, p + i, m);
        k->qn += m; i += m;
    }
}
static void ncap_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* Lock held: the next piece of the queue into b, its file offset in *off. */
static uint32_t ncap_take(NetCap *k, uint8_t *b, uint64_t *off)
{
    uint32_t got = k->qn < NCAP_CHUNK ? k->qn : NCAP_CHUNK;
    if (got > NCAP_QUEUE - k->qhead) got = NCAP_QUEUE - k->qhead;
    if (!got) return 0;
    memcpy(b, k->q + k->qhead, got);
    k->qhead = (k->qhead + got) % NCAP_QUEUE;
    k->qn -= got;
    *off = k->wr_off;
    k->wr_off += got;
    return got;
}
static void ncap_failed(NetCap *k)   /* lock held */
{
    k->on = 0; k->stopping = 1; k->qn = 0;
    if (!k->failed++) vlog(LOG_WARN, "capture: writing %s failed; capture stopped", k->path);
}
static void ncap_writer(void *arg)
{
    NetCap *k = &ncap[(int)(intptr_t)arg];
    uint8_t *b = (uint8_t *)malloc(NCAP_CHUNK);
    for (;;) {
        uint64_t off = 0;
        uint32_t got = 0;
        int done = 0;
        LOCK();
        if (!b) ncap_failed(k);
        else got = ncap_take(k, b, &off);
        if (got) ATOM_XCHG(&k->writing, 1);
        else if (k->stopping) done = 1;
        UNLOCK();
        if (done) break;
        if (!got) { host_event_wait(k->ev, 200); continue; }
        int ok = host_pwrite(k->f, off, b, got);
        ATOM_XCHG(&k->writing, 0);
        LOCK();
        if (ok) k->written += got; else ncap_failed(k);
        UNLOCK();
    }
    free(b);
    host_close(k->f);
    LOCK();
    free(k->q); k->q = NULL; k->qn = 0; k->busy = 0;
    UNLOCK();
}

/* At exit: what is queued, written by this thread (the lock is recursive;
 * the writer cannot take another piece meanwhile). */
static void ncap_atexit(void)
{
    LOCK();
    static uint8_t b[NCAP_CHUNK];
    for (int c = 0; c < NET_CARDS; c++) {
        NetCap *k = &ncap[c];
        if (!k->busy || !k->q) continue;
        for (int i = 0; i < 100 && ATOM_LOAD(&k->writing); i++) host_sleep_ms(10);   /* its piece goes first */
        uint64_t off;
        uint32_t got;
        while (!k->failed && (got = ncap_take(k, b, &off)) != 0)
            if (host_pwrite(k->f, off, b, got)) k->written += got; else ncap_failed(k);
        k->on = 0;
    }
    UNLOCK();
}

/* A capture into path, from now on (the caller has checked the card). */
static int ncap_open(int card, const char *path, int reuse, char *msg, size_t n)
{
    NetCap *k = &ncap[card];
    if (!net_cap_create) { snprintf(msg, n, "capture: not in this build"); return 0; }
    LOCK();
    int busy = k->busy;
    UNLOCK();
    if (busy) { snprintf(msg, n, "capture: card %d is capturing, or still writing its last capture (capture stop first)", card); return 0; }
    if (!k->ev && !(k->ev = host_event_new())) { snprintf(msg, n, "capture: no event for the writer"); return 0; }
    uint8_t *q = (uint8_t *)malloc(NCAP_QUEUE);
    if (!q) { snprintf(msg, n, "capture: out of memory"); return 0; }
    HostFile f = 0;   /* (MSVC C4703: set by net_cap_create) */
    uint64_t epoch = 0;
    char err[400];
    if (!net_cap_create(path, reuse, &f, &epoch, err, sizeof err)) { free(q); snprintf(msg, n, "capture: %s", err); return 0; }
    LOCK();
    if (k->busy) {   /* another start won meanwhile */
        UNLOCK();
        free(q); host_close(f);
        snprintf(msg, n, "capture: card %d is capturing already", card);
        return 0;
    }
    snprintf(k->path, sizeof k->path, "%s", path);
    k->f = f; k->q = q; k->qhead = k->qn = 0; k->wr_off = 0;
    k->max = (uint64_t)(k->max_mb ? k->max_mb : NCAP_MB_DEFAULT) << 20;
    k->frames = k->bytes = k->dropped = k->written = 0;
    k->capped = k->failed = 0; k->stopping = 0;
    k->t0_ns = host_ns(); k->t0_us = epoch;
    uint8_t h[24];   /* pcap's file header: magic, 2.4, zone 0, accuracy 0, snap length, Ethernet */
    ncap_le32(h, 0xA1B2C3D4u); h[4] = 2; h[5] = 0; h[6] = 4; h[7] = 0;
    memset(h + 8, 0, 8); ncap_le32(h + 16, NCAP_SNAP); ncap_le32(h + 20, 1);
    ncap_put(k, h, sizeof h);
    k->queued = sizeof h;
    k->busy = k->on = 1;
    UNLOCK();
    if (!host_thread(ncap_writer, (void *)(intptr_t)card)) {
        LOCK();
        k->on = k->busy = 0; free(k->q); k->q = NULL;
        UNLOCK();
        host_close(f);
        snprintf(msg, n, "capture: no thread to write %s", path);
        return 0;
    }
    static int registered;
    if (!registered++) atexit(ncap_atexit);
    snprintf(msg, n, "capturing card %d's frames into %s (at most %u MB)", card, path, (unsigned)(k->max >> 20));
    return 1;
}

int net_cap_start(char *err, size_t errn)
{
    for (int c = 0; c < net_ncards() && c < NET_CARDS; c++) {
        if (!ncap[c].opt_path) continue;
        char msg[1400];
        if (!ncap_open(c, ncap[c].opt_path, 1, msg, sizeof msg)) { snprintf(err, errn, "%s", msg); return 0; }
        vlog(LOG_NOTE, "%s", msg);
    }
    return 1;
}

void ncap_frame(const uint8_t *f, uint32_t n)
{
    NetCap *k = &ncap[net_cur];
    if (!k->on) return;
    uint32_t keep = n < NCAP_SNAP ? n : NCAP_SNAP, rec = 16 + keep;
    if (k->queued + rec > k->max) {   /* the cap: the capture ends here */
        k->on = 0; k->stopping = 1; k->capped = 1;
        host_event_set(k->ev);
        vlog(LOG_NOTE, "capture: %s reached its %u MB (capture-max); capture stopped", k->path, (unsigned)(k->max >> 20));
        return;
    }
    if (NCAP_QUEUE - k->qn < rec) { k->dropped++; return; }   /* the writer is behind: dropped, counted */
    uint64_t us = k->t0_us + (host_ns() - k->t0_ns) / 1000u;
    uint8_t h[16];
    ncap_le32(h, (uint32_t)(us / 1000000u)); ncap_le32(h + 4, (uint32_t)(us % 1000000u));
    ncap_le32(h + 8, keep); ncap_le32(h + 12, n);
    int wake = k->qn == 0;
    ncap_put(k, h, 16);
    ncap_put(k, f, keep);
    k->queued += rec; k->frames++; k->bytes += n;
    if (wake) host_event_set(k->ev);
}

int ncap_start(int card, const char *name, char *msg, size_t n)
{
    if (card < 0) card = 0;
    if (card >= net_ncards()) { snprintf(msg, n, "capture: no network card %d", card); return 0; }
    char path[1024];
    if (*name) {
        if (!capture_path(name, path, sizeof path)) { snprintf(msg, n, "capture: NAME must be a bare file name (it goes into the capture folder)"); return 0; }
        if (host_path_exists(path)) { snprintf(msg, n, "capture: %s exists already", path); return 0; }
    } else {
        HostTime t;
        host_time(&t);
        if (!capture_new_path(&t, ".pcap", path, sizeof path)) { snprintf(msg, n, "capture: no free name in %s", capture_dir()); return 0; }
    }
    return ncap_open(card, path, 0, msg, n);
}

int ncap_stop(int card, char *msg, size_t n)
{
    if (card < 0) card = 0;
    if (card >= NET_CARDS) { snprintf(msg, n, "capture: no network card %d", card); return 0; }
    NetCap *k = &ncap[card];
    LOCK();
    int was = k->on;
    if (was) { k->on = 0; k->stopping = 1; }
    uint64_t fr = k->frames, dr = k->dropped;
    char path[sizeof k->path];
    memcpy(path, k->path, sizeof path);
    UNLOCK();
    if (!was) { snprintf(msg, n, "capture: card %d is not capturing", card); return 0; }
    host_event_set(k->ev);
    snprintf(msg, n, "capture of card %d stopped: %llu frames, %llu dropped; %s is finished once written", card,
             (unsigned long long)fr, (unsigned long long)dr, path);
    return 1;
}

void ncap_stat(char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    LOCK();
    for (int c = 0; c < NET_CARDS && o < n; c++) {
        const NetCap *k = &ncap[c];
        if (!k->path[0]) continue;
        int w = snprintf(out + o, n - o, "capture card %d: %s, %s: %llu frames (%.1f MB), %llu dropped, %.1f MB written\n", c,
                         k->on ? "on" : k->busy ? "finishing" : k->capped ? "stopped at capture-max" : k->failed ? "failed" : "off",
                         k->path, (unsigned long long)k->frames, (double)k->bytes / 1048576.0, (unsigned long long)k->dropped,
                         (double)k->written / 1048576.0);
        if (w < 0) break;
        o += (size_t)w;
    }
    UNLOCK();
}
