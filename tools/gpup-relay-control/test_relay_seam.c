/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_relay_seam.c - the relay seam (relay_seam.c) on Linux with a fake
 * host: each D3DKMT call goes through dev_gpupv.c (unchanged) to the fake
 * GpupHost, and the answer comes back as the caller's own handles and
 * pointers. Run by tests/test_gpup_relay.sh.
 */
#include "relay_seam.h"
#include <stdio.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the fake host */
static uint8_t fence_page[4096] __attribute__((aligned(4096)));
static uint8_t mfence_page[4096] __attribute__((aligned(4096)));
static uint8_t lockbuf[8192] __attribute__((aligned(4096)));
static unsigned n_dev, n_dev_gone, n_ctx, n_alloc, n_alloc_gone, n_unlock, n_submit, wait_done;
static uint32_t sub_ctx, sub_priv_len, sub_status;
static uint64_t sub_hash;
static uint64_t fnv(const uint8_t *p, uint32_t n) { uint64_t h = 1469598103934665603ull; while (n--) { h ^= *p++; h *= 1099511628211ull; } return h; }

static int32_t f_qai(uint32_t type, void *data, uint32_t size)
{
    if (type == 15 && size == 4) { uint32_t v = 0x31B; memcpy(data, &v, 4); return 0; }
    if (type == 25) { uint32_t node; memcpy(&node, data, 4); return node < 2 ? 0 : (int32_t)0xC000000Du; }   /* NODEMETADATA: 2 nodes */
    return (int32_t)0xC00000BBu;
}
static int32_t f_dev(uint32_t flags, uint32_t *h) { (void)flags; *h = 0x1000 + n_dev++; return 0; }
static void f_dev_gone(uint32_t h) { (void)h; n_dev_gone++; }
static int32_t f_ctx(uint32_t dev, uint32_t node, uint32_t aff, uint32_t flags, uint32_t hint, uint8_t *priv, uint32_t len, uint32_t *h)
{
    (void)dev; (void)node; (void)aff; (void)flags; (void)hint;
    if (len) priv[0] ^= 0xFF;   /* the driver writes its answer */
    *h = 0x2000 + n_ctx++;
    return 0;
}
static void f_ctx_gone(uint32_t h) { (void)h; }
static int32_t f_pq(uint32_t dev, int32_t prio, uint32_t *pq, uint32_t *sync, uint64_t *va)
{
    (void)dev; (void)prio;
    *pq = 0x3000; *sync = 0x3800; *va = (uint64_t)(uintptr_t)(fence_page + 8);
    return 0;
}
static void f_pq_gone(uint32_t pq) { (void)pq; }
static int32_t f_sync(uint32_t dev, uint32_t type, uint32_t flags, uint64_t init, uint32_t aff, uint32_t *h, uint64_t *cva, uint64_t *gva)
{
    static uint32_t next = 0x6000;
    (void)dev; (void)flags; (void)init; (void)aff;
    *h = next++;
    if (type == 5) { *cva = (uint64_t)(uintptr_t)(mfence_page + 16); *gva = 0xABC000; }
    return 0;
}
static void f_sync_gone(uint32_t h) { (void)h; }
static int32_t f_alloc(GpupAlloc *a)
{
    if (a->flags & 1u) a->resource_out = 0x5000;
    for (uint32_t i = 0; i < a->count; i++) {
        a->alloc[i].handle = 0x4000 + n_alloc++;
        if (a->alloc[i].priv_len) ((uint8_t *)a->alloc[i].priv)[0] = 0xA5;   /* the driver's answer, into the relay's copy */
    }
    return 0;
}
static void f_alloc_gone(uint32_t d, uint32_t r, const uint32_t *l, uint32_t c) { (void)d; (void)r; (void)l; n_alloc_gone += c ? c : 1; }
static uint64_t f_alloc_size(uint32_t d, uint32_t a) { (void)d; (void)a; return 0x10000; }
static int32_t f_lock(uint32_t d, uint32_t a, uint32_t f, uint64_t *va, uint64_t *size)
{
    (void)d; (void)a; (void)f;
    *va = (uint64_t)(uintptr_t)lockbuf; *size = sizeof lockbuf;
    return 0;
}
static void f_unlock(uint32_t d, uint32_t a) { (void)d; (void)a; n_unlock++; }
static int32_t f_map(GpupMapVa *m) { m->va = 0x100000 + m->offset * 4096; m->fence = 7; return 0; }
static int32_t f_reserve(uint64_t b, uint64_t mn, uint64_t mx, uint64_t s, uint32_t t, uint64_t dp, uint64_t *va, uint64_t *fence)
{
    (void)b; (void)mn; (void)mx; (void)s; (void)t; (void)dp;
    *va = 0x900000; *fence = 0;
    return 0;
}
static void f_free(uint64_t b, uint64_t s) { (void)b; (void)s; }
static int32_t f_res(uint32_t pq, const uint32_t *l, uint32_t c, uint32_t f, uint64_t *fence, uint64_t *trim)
{
    (void)pq; (void)l; (void)c; (void)f;
    *fence = 9; *trim = 0;
    return 0x103;   /* STATUS_PENDING: the paging fence to wait for */
}
static int32_t f_evict(uint32_t d, const uint32_t *l, uint32_t c, uint32_t f, uint64_t *trim) { (void)d; (void)l; (void)c; (void)f; *trim = 0; return 0; }
static int32_t f_wait(uint32_t d, const uint32_t *o, const uint64_t *v, uint32_t c, uint32_t f, uint64_t *t) { (void)d; (void)o; (void)v; (void)c; (void)f; *t = 77; return 0; }
static int f_wait_poll(uint64_t t) { (void)t; return (int)wait_done; }
static void f_wait_end(uint64_t t) { (void)t; }
static int32_t f_sigcpu(uint32_t d, const uint32_t *o, uint32_t c, uint64_t v, uint32_t f) { (void)d; (void)o; (void)c; (void)v; (void)f; return 0; }
static int32_t f_submit(const GpupSubmit *s)
{
    n_submit++;
    sub_ctx = s->ctx[0]; sub_priv_len = s->priv_len; sub_hash = fnv(s->priv, s->priv_len);
    return (int32_t)sub_status;
}
static uint32_t esc_at52;
static int32_t f_esc(uint32_t d, uint32_t c, uint32_t f, uint8_t *data, uint32_t len)
{
    (void)d; (void)c; (void)f;
    if (len == 60) { memcpy(&esc_at52, data + 52, 4); return 0; }
    if (len) data[0] = 0x5A;
    return 0;
}

static void quiet(const char *l) { (void)l; }

int main(void)
{
    GpupHost h;
    memset(&h, 0, sizeof h);
    h.valid = 1; h.luid_lo = 0x1234; h.luid_hi = 0; h.vgpu_luid = 0x99;
    h.qai = f_qai; h.device_create = f_dev; h.device_destroy = f_dev_gone; h.context_create = f_ctx; h.context_destroy = f_ctx_gone;
    h.pq_create = f_pq; h.pq_destroy = f_pq_gone; h.sync_create = f_sync; h.sync_destroy = f_sync_gone;
    h.alloc_create = f_alloc; h.alloc_destroy = f_alloc_gone; h.alloc_size = f_alloc_size; h.lock2 = f_lock; h.unlock2 = f_unlock;
    h.map_va = f_map; h.reserve_va = f_reserve; h.free_va = f_free; h.make_resident = f_res; h.evict = f_evict;
    h.wait_start = f_wait; h.wait_poll = f_wait_poll; h.wait_end = f_wait_end; h.signal_cpu = f_sigcpu; h.submit = f_submit; h.escape = f_esc;
    h.host_pid = 4242;   /* what gpup_kmt_host gives: this process's id */
    rs_set_log(quiet);
    char err[200] = "";
    CHECK(rs_init(&h, err, sizeof err) == 0, "rs_init: %s", err);
    const char *why;

    /* adapter: a forwarded query, one the vGPU channel does not answer */
    uint32_t at = 0;
    RkQai q = { 0, 15, (uint64_t)(uintptr_t)&at, 4, 0 };
    CHECK(rk_qai(&q, &why) == 0 && at == 0x31B, "QAI 15 through the relay: 0x%X (%s)", (unsigned)at, why);
    CHECK(gpupv_qai_known(15) && !gpupv_qai_known(9999), "gpupv_qai_known: the relay's table");

    /* device, context */
    RkCreateDevice cd;
    memset(&cd, 0, sizeof cd);
    CHECK(rk_create_device(&cd, &why) == 0 && cd.hDevice == 0x1000, "CREATEDEVICE: the host device 0x%X (%s)", (unsigned)cd.hDevice, why);
    CHECK(rs_map_get(0x1000, GPV_GO_DEVICE) != 0, "the device in the map");
    uint8_t cpriv[16] = { 0x11, 0x22 };
    RkCreateCtx cc = { cd.hDevice, 0, 1, 0, (uint64_t)(uintptr_t)cpriv, sizeof cpriv, 0, 0, 0 };
    CHECK(rk_create_context(&cc, &why) == 0 && cc.hContext == 0x2000, "CREATECONTEXTVIRTUAL: 0x%X (%s)", (unsigned)cc.hContext, why);
    CHECK(cpriv[0] == (0x11 ^ 0xFF) && cpriv[1] == 0x22, "the driver's answer back in the caller's private data");
    RkCreateCtx bad = cc;
    bad.hDevice = 0x7777;
    CHECK(rk_create_context(&bad, &why) == (int32_t)0xC0000008u, "a device not made through the relay: STATUS_INVALID_HANDLE");
    uint8_t esc[12] = { 1, 2, 3 };
    RkEscape e = { 0, cd.hDevice, 0, 0, (uint64_t)(uintptr_t)esc, sizeof esc, 0 };
    CHECK(rk_escape(&e, &why) == 0 && esc[0] == 0x5A, "ESCAPE: the driver's bytes back (%s)", why);
    /* NVIDIA's 0x01000090 shape (test72): ESCPID's rewrite must not fire in a host process */
    uint32_t nv[15];
    memset(nv, 0, sizeof nv);
    nv[0] = 0x4E564441u; nv[4] = 0x01000090u; nv[12] = 2; nv[13] = 976;
    RkEscape en = { 0, cd.hDevice, 0, 0, (uint64_t)(uintptr_t)nv, 60, 0 };
    CHECK(rk_escape(&en, &why) == 0 && esc_at52 == 976 && nv[13] == 976, "ESCAPE 0x01000090: +52 reaches the host unchanged (%u; %s)", (unsigned)esc_at52, why);

    /* allocations, residency */
    RkCreatePq pq;
    memset(&pq, 0, sizeof pq);
    pq.hDevice = cd.hDevice;
    CHECK(rk_create_pq(&pq, &why) == 0 && pq.hPq == 0x3000 && pq.hSync == 0x3800 && pq.fence_cpu == (uint64_t)(uintptr_t)(fence_page + 8),
          "CREATEPAGINGQUEUE: the host's queue, sync object and fence address (%s)", why);
    uint8_t ap0[8] = { 1 }, ap1[4] = { 2 };
    RkAllocInfo2 ai[2];
    memset(ai, 0, sizeof ai);
    ai[0].priv = (uint64_t)(uintptr_t)ap0; ai[0].priv_len = sizeof ap0;
    ai[1].priv = (uint64_t)(uintptr_t)ap1; ai[1].priv_len = sizeof ap1;
    RkCreateAlloc ca;
    memset(&ca, 0, sizeof ca);
    ca.hDevice = cd.hDevice; ca.count = 2; ca.info = (uint64_t)(uintptr_t)ai; ca.flags = 1;
    CHECK(rk_create_alloc(&ca, &why) == 0 && ai[0].hAllocation == 0x4000 && ai[1].hAllocation == 0x4001 && ca.hResource == 0x5000,
          "CREATEALLOCATION: the host's handles 0x%X 0x%X, resource 0x%X (%s)", (unsigned)ai[0].hAllocation, (unsigned)ai[1].hAllocation,
          (unsigned)ca.hResource, why);
    CHECK(ap0[0] == 0xA5 && ap1[0] == 0xA5, "the allocations' driver data back as the driver left it");
    RkAllocInfo2 sm;
    memset(&sm, 0, sizeof sm);
    sm.sysmem = 0x10000;
    RkCreateAlloc cs = ca;
    cs.count = 1; cs.info = (uint64_t)(uintptr_t)&sm; cs.flags = 0; cs.hResource = 0;
    CHECK(rk_create_alloc(&cs, &why) == (int32_t)0xC00000BBu && strstr(why, "COVERAGE"), "existing system memory: a coverage refusal (%s)", why);
    uint8_t ap2[6] = { 3 };
    RkAllocInfo1 a1;
    memset(&a1, 0, sizeof a1);
    a1.priv = (uint64_t)(uintptr_t)ap2; a1.priv_len = sizeof ap2;
    RkCreateAlloc c1;
    memset(&c1, 0, sizeof c1);
    c1.hDevice = cd.hDevice; c1.count = 1; c1.info = (uint64_t)(uintptr_t)&a1;
    CHECK(rk_create_alloc_v1(&c1, &why) == 0 && a1.hAllocation && rs_map_get(a1.hAllocation, GPV_GO_ALLOCATION) && ap2[0] == 0xA5,
          "CREATEALLOCATION v1 as v2: handle 0x%X, the driver data back (%s)", (unsigned)a1.hAllocation, why);
    RkMapVa mv;
    memset(&mv, 0, sizeof mv);
    mv.pq = pq.hPq; mv.alloc = ai[0].hAllocation; mv.size = 16; mv.offset = 2;
    CHECK(rk_map_va(&mv, &why) == 0 && mv.va == 0x102000 && mv.fence == 7, "MAPGPUVIRTUALADDRESS: VA 0x%llX (%s)", (unsigned long long)mv.va, why);
    uint32_t list[2] = { ai[0].hAllocation, ai[1].hAllocation };
    RkMakeResident mr;
    memset(&mr, 0, sizeof mr);
    mr.pq = pq.hPq; mr.count = 2; mr.list = (uint64_t)(uintptr_t)list;
    CHECK(rk_make_resident(&mr, &why) == 0x103 && mr.fence == 9, "MAKERESIDENT: STATUS_PENDING and the paging fence through (%s)", why);
    RkLock2 lk = { cd.hDevice, ai[0].hAllocation, 0, 0, 0 };
    CHECK(rk_lock2(&lk, &why) == 0 && lk.data == (uint64_t)(uintptr_t)lockbuf, "LOCK2: the host's own CPU address back (%s)", why);
    RkUnlock2 ul = { cd.hDevice, ai[0].hAllocation };
    CHECK(rk_unlock2(&ul, &why) == 0 && n_unlock >= 1, "UNLOCK2 (%s)", why);

    /* sync objects */
    RkCreateSync2 ms;
    memset(&ms, 0, sizeof ms);
    ms.hDevice = cd.hDevice; ms.type = 5; ms.u[3] = 1;
    CHECK(rk_create_sync(&ms, &why) == 0 && ms.u[1] == (uint64_t)(uintptr_t)(mfence_page + 16) && ms.u[2] == 0xABC000 && ms.hSync >= 0x6000,
          "CREATESYNCOBJECT monitored fence: CPU and GPU addresses (%s)", why);
    CHECK(rs_map_subtype(ms.hSync) == 5, "its type kept");
    RkCreateSync1 s1;
    memset(&s1, 0, sizeof s1);
    s1.hDevice = cd.hDevice; s1.type = 1; s1.u[0] = 1;   /* a mutex, initially owned */
    CHECK(rk_create_sync_v1(&s1, &why) == 0 && s1.hSync && rs_map_subtype(s1.hSync) == 1, "CREATESYNCHRONIZATIONOBJECT v1 as v2: 0x%X (%s)",
          (unsigned)s1.hSync, why);
    uint64_t val = 3;
    RkWaitCpu wc = { cd.hDevice, 1, (uint64_t)(uintptr_t)&ms.hSync, (uint64_t)(uintptr_t)&val, 0, 0, 0 };
    uint64_t tok = 0;
    CHECK(rk_wait_cpu(&wc, &tok, &why) == 0 && tok, "WAITFORSYNCOBJECTFROMCPU started (%s)", why);
    rs_poll();
    CHECK(!rs_event_take(tok), "not signalled before the host's wait is over");
    wait_done = 1;
    rs_poll();
    CHECK(rs_event_take(tok), "SIGNALGUESTEVENT after the host's wait");

    /* submissions, the fuse */
    uint8_t spriv[64];
    for (unsigned i = 0; i < sizeof spriv; i++) spriv[i] = (uint8_t)(i * 7);
    RkSubmit sb;
    memset(&sb, 0, sizeof sb);
    sb.cmdbuf = 0x102000; sb.length = 0x100; sb.nctx = 1; sb.ctx[0] = cc.hContext; sb.priv = (uint64_t)(uintptr_t)spriv; sb.priv_len = sizeof spriv;
    CHECK(rk_submit(&sb, &why) == 0 && sub_ctx == 0x2000 && sub_priv_len == sizeof spriv && sub_hash == fnv(spriv, sizeof spriv),
          "SUBMITCOMMAND: the host context and the private data unchanged (%s)", why);
    sub_status = 0xC01E0001u;
    CHECK(rk_submit(&sb, &why) == (int32_t)0xC01E0001u && rk_fuse_blown(), "a 0xC01Exxxx answer blows the fuse");
    unsigned before = n_submit;
    CHECK(rk_submit(&sb, &why) == (int32_t)0xC00002B6u && n_submit == before, "after the fuse: not forwarded");

    /* teardown */
    unsigned live = rs_map_count();
    CHECK(rk_destroy_device(cd.hDevice, &why) == 0 && n_dev_gone == 1, "DESTROYDEVICE (%s)", why);
    CHECK(rs_map_count() < live && !rs_map_get(cc.hContext, GPV_GO_CONTEXT) && !rs_map_get(ai[0].hAllocation, GPV_GO_ALLOCATION),
          "the device's objects left the map with it (%u -> %u)", live, rs_map_count());
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
