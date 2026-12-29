// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_vmbus.c - the VMBus host (src/dev/vmbus.c) and the GPU-PV logging
 * device (src/dev/dev_gpupv.c) driven by a fake guest on the stub
 * platform, no hypervisor: the guest's hypercalls are called directly,
 * the host's SynIC messages and event flags land in fake VmbusOps.
 * Covers version negotiation, offers, GPADLs in one message and over
 * bodies, open, ring traffic both ways (non-contiguous pages, wraparound,
 * the interrupt mask, the pending send size, the per-signal budget
 * continued from the poll), the device's completions, a busy SynIC slot,
 * close, teardown, modify, unload, reset, the ACPI device and the
 * snapshot refusal - and hostile input at every step: bad hypercall
 * inputs, short messages, unknown relids, GPADL ids reused or 0, too many
 * pages (the totals reserved across interleaved GPADLs), page numbers out
 * of range or outside RAM, rings that do not fit, ring indexes and
 * packet lengths that lie, a full host -> guest ring.
 * tests/test_vmbus.sh runs it under ASan and UBSan.
 */
#include <stdint.h>
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void p16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void p64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------ the fake SynIC (VmbusOps) */
typedef struct { uint32_t vp, sint; uint8_t m[VMB_MSG_SIZE]; } InMsg;
static InMsg inbox[512];
static int n_in, pos_in, busy;
static unsigned sig_n[8], sig_total;
static uint32_t sig_vp;
static int fake_post(uint32_t vp, uint32_t sint, const uint8_t msg[VMB_MSG_SIZE])
{
    if (busy) return 1;
    if (n_in < 512) { inbox[n_in].vp = vp; inbox[n_in].sint = sint; memcpy(inbox[n_in].m, msg, VMB_MSG_SIZE); n_in++; }
    return 0;
}
static int fake_signal(uint32_t vp, uint32_t sint, uint32_t flag)
{
    (void)sint;
    sig_total++;
    sig_vp = vp;
    if (flag < 8) sig_n[flag]++;
    return 0;
}
static const VmbusOps fake_ops = { fake_post, fake_signal, NULL, NULL };
/* A platform that watches connection ids (WHP's notification ports): the fake guest "signals" by setting a flag. */
static uint32_t w_conn, w_on_calls, w_off_calls;
static int w_flag;
static int fake_watch(uint32_t conn, int on) { if (on) { w_on_calls++; w_conn = conn; } else w_off_calls++; return 1; }
static int fake_fired(uint32_t conn) { int f = w_flag && conn == w_conn; if (f) w_flag = 0; return f; }
static const VmbusOps watch_ops = { fake_post, fake_signal, fake_watch, fake_fired };

/* The next message from the host: its channel message type (or -1), the payload in *pl. */
static int next_msg(const uint8_t **pl)
{
    if (pos_in >= n_in) return -1;
    InMsg *m = &inbox[pos_in++];
    if (pl) *pl = m->m + 16;
    return (int)le32(m->m + 16);
}
static int pending(void) { return n_in - pos_in; }
static void drain_inbox(void) { pos_in = n_in; }

/* ------------------------------------------------ the guest's hypercalls */
#define IN_GPA 0x1000u
static uint16_t post_raw(uint64_t gpa, uint32_t conn, uint32_t type, uint32_t size, const uint8_t *payload, uint32_t plen)
{
    uint8_t in[VMB_MSG_SIZE];
    memset(in, 0, sizeof in);
    p32(in, conn); p32(in + 8, type); p32(in + 12, size);
    memcpy(in + 16, payload, plen > 240 ? 240 : plen);
    uint64_t room = 4096 - (gpa & 0xFFF);
    g_put(gpa, in, room < sizeof in ? room : sizeof in);
    return vmbus_hc_post_message(0, gpa);
}
static uint16_t msg(const uint8_t *payload, uint32_t len) { return post_raw(IN_GPA, 4, 1, len, payload, len); }
static uint16_t msg_type(uint32_t t)
{
    uint8_t m[8] = { 0 };
    p32(m, t);
    return msg(m, 8);
}

/* ------------------------------------------------ guest-side rings */
typedef struct { uint64_t pfn[64]; uint32_t npages; } TRing;   /* pfn[0]: the header page */
static uint32_t tr_size(const TRing *r) { return (r->npages - 1) * 4096; }
static uint32_t hdr(const TRing *r, uint32_t off) { uint32_t v; g_get((r->pfn[0] << 12) + off, &v, 4); return v; }
static void hdr_set(const TRing *r, uint32_t off, uint32_t v) { g_put((r->pfn[0] << 12) + off, &v, 4); }
static void tr_copy(const TRing *r, uint32_t off, uint8_t *dst, const uint8_t *src, uint32_t n)
{
    while (n) {
        uint32_t po = off % 4096, chunk = 4096 - po;
        if (chunk > n) chunk = n;
        uint64_t a = (r->pfn[1 + off / 4096] << 12) + po;
        if (dst) { g_get(a, dst, chunk); dst += chunk; } else { g_put(a, src, chunk); src += chunk; }
        n -= chunk; off = (off + chunk) % tr_size(r);
    }
}
/* The guest sends a packet on its outbound ring: 1 = written. */
static int g_send(const TRing *r, uint16_t type, uint16_t flags, uint64_t tid, const void *data, uint32_t len)
{
    uint32_t size = tr_size(r), w = hdr(r, 0), rd = hdr(r, 4);
    uint32_t space = rd > w ? rd - w : size - w + rd;
    uint32_t dlen = (len + 7) & ~7u, plen = 16 + dlen;
    if (plen + 8 >= space) return 0;
    uint8_t pkt[16 + 4096 + 8];
    memset(pkt, 0, sizeof pkt);
    p16(pkt, type); p16(pkt + 2, 2); p16(pkt + 4, (uint16_t)(plen / 8)); p16(pkt + 6, flags); p64(pkt + 8, tid);
    memcpy(pkt + 16, data, len);
    p64(pkt + plen, (uint64_t)w << 32);
    tr_copy(r, w, NULL, pkt, plen + 8);
    hdr_set(r, 0, (w + plen + 8) % size);
    return 1;
}
/* The guest takes a packet from its inbound ring: 1 = got one. */
static int g_recv(const TRing *r, uint16_t *type, uint64_t *tid, uint8_t *data, uint32_t max, uint32_t *dlen)
{
    uint32_t size = tr_size(r), w = hdr(r, 0), rd = hdr(r, 4);
    if (w == rd) return 0;
    uint8_t d[16];
    tr_copy(r, rd, d, NULL, 16);
    uint32_t len = (uint32_t)(d[4] | d[5] << 8) * 8, off = (uint32_t)(d[2] | d[3] << 8) * 8;
    *type = (uint16_t)(d[0] | d[1] << 8);
    *tid = le64(d + 8);
    *dlen = len - off;
    if (*dlen > max) *dlen = max;
    tr_copy(r, (rd + off) % size, data, NULL, *dlen);
    hdr_set(r, 4, (rd + len + 8) % size);
    return 1;
}

/* ------------------------------------------------ channel messages */
/* INITIATE_CONTACT: 40 bytes, or 56 with a client id (then the SINT and VTL fields count). */
static void initiate_ex(uint32_t ver, uint32_t vp, uint8_t sint, uint8_t vtl, uint32_t flags, uint32_t len)
{
    uint8_t m[56] = { 0 };
    p32(m, 14); p32(m + 8, ver); p32(m + 12, vp); m[16] = sint; m[17] = vtl; p32(m + 20, flags);
    msg(m, len);
}
static void initiate(uint32_t ver, uint32_t vp, uint8_t sint) { initiate_ex(ver, vp, sint, 0, 0, 40); }
/* GPADL_HEADER with one range over pfns[0..n) (as many as fit), then bodies. */
static void gpadl(uint32_t relid, uint32_t id, const uint64_t *pfns, uint32_t n, uint32_t byte_off, uint32_t byte_count)
{
    uint8_t m[240] = { 0 };
    p32(m, 8); p32(m + 8, relid); p32(m + 12, id); p16(m + 16, (uint16_t)(8 + 8 * n)); p16(m + 18, 1);
    p32(m + 20, byte_count); p32(m + 24, byte_off);
    uint32_t first = n < 26 ? n : 26, at = first;
    for (uint32_t i = 0; i < first; i++) p64(m + 28 + 8 * i, pfns[i]);
    msg(m, 28 + 8 * first);
    for (uint32_t k = 1; at < n; k++) {
        uint8_t b[240] = { 0 };
        uint32_t cnt = n - at < 28 ? n - at : 28;
        p32(b, 9); p32(b + 8, k); p32(b + 12, id);
        for (uint32_t i = 0; i < cnt; i++) p64(b + 16 + 8 * i, pfns[at + i]);
        msg(b, 16 + 8 * cnt);
        at += cnt;
    }
}
/* The next message should be GPADL_CREATED for id: its status, or -1. */
static int64_t created(uint32_t id)
{
    const uint8_t *p;
    int t = next_msg(&p);
    if (t != 10 || le32(p + 12) != id) return -1;
    return le32(p + 16);
}
static void open_ch(uint32_t relid, uint32_t openid, uint32_t gid, uint32_t vp, uint32_t off)
{
    uint8_t m[148] = { 0 };
    p32(m, 5); p32(m + 8, relid); p32(m + 12, openid); p32(m + 16, gid); p32(m + 20, vp); p32(m + 24, off);
    msg(m, sizeof m);
}
static int64_t open_result(uint32_t relid)
{
    const uint8_t *p;
    int t = next_msg(&p);
    if (t != 6 || le32(p + 8) != relid) return -1;
    return le32(p + 16);
}
static void relid_msg(uint32_t type, uint32_t relid, uint32_t extra, uint32_t len)
{
    uint8_t m[16] = { 0 };
    p32(m, type); p32(m + 8, relid); p32(m + 12, extra);
    msg(m, len);
}

/* A DXGK request on the global channel: ext header, a vm_to_host command header, args. */
static uint32_t dxg_global(uint8_t *b, uint32_t cmd, uint64_t a0, uint64_t a1)
{
    memset(b, 0, 64);
    p32(b, 16);                         /* command_offset */
    p64(b + 8, 0x0000000100000002ull);  /* vGPU LUID */
    p32(b + 16 + 12, 1);                /* channel type: VM to host */
    p32(b + 16 + 16, cmd);
    p64(b + 16 + 24, a0); p64(b + 16 + 32, a1);
    return 16 + 24 + 20;
}

static void setup_bus(void)
{
    vmbus_forget();
    gpupv_attach();
    vmbus_set_ops(&fake_ops);
    n_in = pos_in = busy = 0;
    memset(sig_n, 0, sizeof sig_n); sig_total = 0;
}

/* ================================================================ tests */
static void test_hypercalls(void)
{
    uint8_t m[8] = { 3, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(vmbus_hc_post_message(0, IN_GPA + 4) == HVS_INVALID_ALIGNMENT, "misaligned input refused");
    CHECK(post_raw(0x1FF8, 4, 1, 200, m, 8) == HVS_INVALID_ALIGNMENT, "input crossing a page refused");
    CHECK(vmbus_hc_post_message(0, 0x7FFFF000ull) == HVS_INVALID_PARAMETER, "input outside RAM refused");
    CHECK(vmbus_hc_post_message(0, ~0ull & ~7ull) == HVS_INVALID_PARAMETER, "input at the top of the address space refused");
    CHECK(post_raw(IN_GPA, 7, 1, 8, m, 8) == HVS_INVALID_CONNECTION, "unknown message connection refused");
    CHECK(post_raw(IN_GPA, 4, 2, 8, m, 8) == HVS_INVALID_PARAMETER, "message type other than VMBus refused");
    CHECK(post_raw(IN_GPA, 4, 1, 241, m, 8) == HVS_INVALID_PARAMETER, "payload over 240 bytes refused");
    CHECK(vmbus_post_message(0, m, 8) == HVS_INVALID_INPUT, "fast input shorter than a header refused");
    vmbus_hc_signal_event(0, 0x10001u);   /* before the channel is open: no crash, whatever the answer */
    CHECK(vmbus_hc_signal_event(0, 0x12345u) == HVS_INVALID_CONNECTION, "signal to an unknown connection refused");
    CHECK(vmbus_hc_signal_event(0, 0x01010001u) == HVS_INVALID_INPUT, "signal with reserved bits refused");
    CHECK(msg_type(3) == HVS_SUCCESS && pending() == 0, "REQUESTOFFERS before INITIATE_CONTACT: no answer");
    uint8_t s[16] = { 14, 0, 0, 0 };
    CHECK(msg(s, 4) == HVS_SUCCESS && pending() == 0, "a 4-byte message: dropped");
    CHECK(msg(s, 16) == HVS_SUCCESS && pending() == 0, "INITIATE_CONTACT too short: dropped");
    vmbus_set_ops(NULL);
    CHECK(msg_type(3) == HVS_INVALID_CONNECTION, "bus off: HvPostMessage gets invalid connection");
    vmbus_set_ops(&fake_ops);
}

static void test_versions(void)
{
    const uint8_t *p;
    InMsg *last;
    /* Windows 11's first INITIATE_CONTACT (owner's log, test30): 6.0, CPU 0, 40 bytes, SINT field 0 */
    initiate_ex(0x60000, 0, 0, 0, 0, 40);
    last = &inbox[pos_in];
    CHECK(next_msg(&p) == 15 && p[8] == 1 && p[9] == 0 && le32(p + 12) == 4 && le32(p + 16) == 0,
          "6.0 supported: message connection 4, no features granted");
    CHECK(last->m[4] == 20, "6.0's VERSION_RESPONSE is 20 bytes (with the feature word)");
    CHECK(last->sint == 2 && last->vp == 0, "40-byte INITIATE_CONTACT: answered on SINT 2 whatever its SINT field (%u)", last->sint);
    initiate_ex(0x60000, 1, 5, 0, 0x8, 56);
    last = &inbox[pos_in];
    CHECK(next_msg(&p) == 15 && p[8] == 1 && last->sint == 5 && last->vp == 1, "56-byte form: the SINT it names (%u)", last->sint);
    initiate_ex(0x50001, 0, 2, 1, 0, 56);
    CHECK(next_msg(&p) == 15 && p[8] == 0, "56-byte form asking VTL 1 refused");
    initiate_ex(0x60000, 0, 16, 0, 0, 56);
    last = &inbox[pos_in];
    CHECK(next_msg(&p) == 15 && p[8] == 0 && last->sint == 2, "56-byte form with SINT 16 refused, on SINT 2");
    initiate(0x50003, 0, 0);
    last = &inbox[pos_in];
    CHECK(next_msg(&p) == 15 && p[8] == 1 && last->m[4] == 16 && last->sint == 2, "5.3: 16-byte response on SINT 2");
    initiate(0x70000, 0, 2);
    CHECK(next_msg(&p) == 15 && p[8] == 0, "version 7.0 not supported");
    initiate(0x20004, 0, 2);
    CHECK(next_msg(&p) == 15 && p[8] == 0, "version 2.4 (Windows 8) not supported");
    initiate(0x30000, 0, 2);
    CHECK(next_msg(&p) == 15 && p[8] == 1 && le32(p + 12) == 0x30000, "3.0: the version where the connection id goes");
    initiate(0x50003, 5, 2);
    CHECK(next_msg(&p) == 15 && p[8] == 0, "a CPU past -smp refused");

    /* a SINT the guest has not enabled yet: retried, three lines and one on delivery, in order */
    unsigned l0 = vmbus_retry_lines();
    busy = 1;
    initiate(0x60000, 1, 0);
    for (int i = 0; i < 50; i++) vmbus_poll();
    CHECK(pending() == 0 && vmbus_retry_lines() - l0 == 3, "50 tries: three lines (%u)", vmbus_retry_lines() - l0);
    busy = 0;
    vmbus_poll();
    CHECK(vmbus_retry_lines() - l0 == 4, "then one when it gets through");
    last = &inbox[pos_in];
    CHECK(next_msg(&p) == 15 && p[8] == 1 && last->vp == 1 && last->sint == 2, "delivered once the SINT is ready");
    initiate(0x50003, 1, 2);
    CHECK(next_msg(&p) == 15 && p[8] == 1, "connected again at 5.3 for the tests that follow");
}

static uint8_t offered_vgpu_inst[16];   /* the vGPU offer's instance GUID, as sent */
static void test_offers(void)
{
    const uint8_t *p;
    static const uint8_t global_guid[16] = { 0xc0, 0xcb, 0xe9, 0xdd, 0x60, 0x50, 0x36, 0x44,
                                             0x94, 0x48, 0xea, 0x12, 0x54, 0xa5, 0xd1, 0x77 };
    msg_type(3);
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 1 && !memcmp(p + 8, global_guid, 16) &&
          (p[58] | p[59] << 8) == 8192 && le32(p + 192) == 0x10001 && (p[190] & 1), "offer of the global channel");
    {
        static const uint8_t global_inst[16] = { 0x3a, 0xad, 0x1d, 0x71, 0xce, 0x73, 0x8b, 0x46,
                                                 0x90, 0xa9, 0xed, 0xe6, 0x90, 0x68, 0x41, 0xb2 };
        CHECK(!memcmp(p + 24, global_inst, 16), "global channel instance {711DAD3A-73CE-468B-90A9-EDE6906841B2}, as a real host's");
    }
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 2 && p[8] == 0x18 && p[9] == 0x2d && le32(p + 192) == 0x10002,
          "offer of the vGPU channel");
    memcpy(offered_vgpu_inst, p + 24, 16);
    CHECK((p[56] | p[57] << 8) == 1, "channel flag 1 by default, a device interface (VSLOP_DEBUG=gpupdevnode: 0)");
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 3 && p[8] == 0x1d && p[9] == 0xf6 && p[15] == 0x44 &&
          (p[58] | p[59] << 8) == 0 && le32(p + 192) == 0x10003, "offer of the VMBus PCI bus {44c4f61d-...}");
    CHECK(next_msg(NULL) == 4, "ALLOFFERS_DELIVERED");
    busy = 1;
    msg_type(3);
    CHECK(pending() == 0, "busy slot: nothing delivered");
    busy = 0;
    vmbus_poll();
    CHECK(pending() == 4 && next_msg(NULL) == 1 && next_msg(NULL) == 1 && next_msg(NULL) == 1 && next_msg(NULL) == 4,
          "queued offers delivered in order once the slot frees");
}

static void test_gpadls(void)
{
    uint64_t pf[64];
    for (int i = 0; i < 60; i++) pf[i] = 0x200 + (uint64_t)i;
    gpadl(1, 0xB2, pf, 60, 0, 60 * 4096);
    CHECK(created(0xB2) == 0 && pending() == 0, "GPADL of 60 pages over a header and two bodies");
    gpadl(1, 0xB2, pf, 4, 0, 4 * 4096);
    CHECK(created(0xB2) > 0, "a GPADL id in use refused");
    gpadl(1, 0, pf, 4, 0, 4 * 4096);
    CHECK(created(0) > 0, "GPADL id 0 refused");
    gpadl(9, 0xC1, pf, 4, 0, 4 * 4096);
    CHECK(pending() == 0, "GPADL for an unknown relid dropped");
    gpadl(1, 0xC2, pf, 4, 4096, 4096);
    CHECK(created(0xC2) > 0, "range offset 4096 refused");
    gpadl(1, 0xC3, pf, 2, 0, 0);
    CHECK(created(0xC3) > 0, "range of 0 bytes refused");
    uint64_t far[2] = { 1ull << 40, 0x300 };
    gpadl(1, 0xC4, far, 2, 0, 8192);
    CHECK(created(0xC4) > 0, "page number at 2^40 refused");
    gpadl(1, 0xC5, pf, 3, 0, 8192);
    CHECK(created(0xC5) == 0, "a page number past what the range holds: padding, ignored");
    relid_msg(11, 1, 0xC5, 16); drain_inbox();
    {   /* range count 0 and 17 */
        uint8_t m[40] = { 0 };
        p32(m, 8); p32(m + 8, 1); p32(m + 12, 0xC6); p16(m + 18, 0);
        msg(m, 36);
        CHECK(created(0xC6) > 0, "range count 0 refused");
        p16(m + 18, 17);
        msg(m, 36);
        CHECK(created(0xC6) > 0, "range count 17 refused");
        p16(m + 18, 1);
        msg(m, 31);
        CHECK(created(0xC6) > 0, "a header whose ranges are not whole words refused");
    }
    {   /* 65537 pages in one GPADL; then the total over GPADLs still receiving */
        uint64_t one = 0x300;
        gpadl(1, 0xD0, &one, 1, 0, 65537u * 4096);
        CHECK(created(0xD0) > 0, "65537 pages refused");
        for (uint32_t k = 0; k < 3; k++) gpadl(1, 0xD1 + k, &one, 1, 0, 65536u * 4096);
        CHECK(pending() == 0, "three GPADLs of 65536 pages still receiving (with 0xB2's 60: 196668)");
        gpadl(1, 0xD5, &one, 1, 0, 65536u * 4096);
        CHECK(created(0xD5) > 0, "the 262144-page total reserved across GPADLs that are still receiving");
        for (uint32_t k = 0; k < 3; k++) {
            relid_msg(11, 1, 0xD1 + k, 16);
            const uint8_t *p;
            CHECK(next_msg(&p) == 12 && le32(p + 8) == 0xD1 + k, "teardown of a GPADL still receiving");
        }
        gpadl(1, 0xD5, &one, 1, 0, 4096);
        CHECK(created(0xD5) == 0, "room again after the teardowns");
        relid_msg(11, 1, 0xD5, 16); drain_inbox();
    }
    {   /* a body for a GPADL that is not receiving, and a torn body */
        uint8_t b[24] = { 0 };
        p32(b, 9); p32(b + 12, 0xB2); p64(b + 16, 0x300);
        msg(b, 24);
        CHECK(pending() == 0, "body for a created GPADL dropped");
        p32(b + 12, 0xEEEE);
        msg(b, 24);
        CHECK(pending() == 0, "body for an unknown GPADL dropped");
    }
    {   /* 128 at once, the 129th refused */
        uint64_t one = 0x300;
        int ok = 1;
        for (uint32_t k = 0; k < 127; k++) { gpadl(2, 0x1000 + k, &one, 1, 0, 4096); ok &= created(0x1000 + k) == 0; }
        CHECK(ok, "127 more GPADLs (128 with 0xB2)");
        gpadl(2, 0x2000, &one, 1, 0, 4096);
        CHECK(created(0x2000) > 0, "the 129th refused");
        for (uint32_t k = 0; k < 127; k++) relid_msg(11, 2, 0x1000 + k, 16);
        drain_inbox();
    }
    {   /* Windows 11's split (test32): 34 pages, 240-byte header with 26 page numbers and 4 bytes of
         * padding, then a 240-byte body with 8 page numbers and 20 words of padding (junk here) */
        uint8_t h[240], b[240];
        memset(h, 0xEE, sizeof h); memset(b, 0xEE, sizeof b);
        p32(h, 8); p32(h + 4, 0); p32(h + 8, 1); p32(h + 12, 0x1); p16(h + 16, 280); p16(h + 18, 1);
        p32(h + 20, 34 * 4096); p32(h + 24, 0);
        for (int i = 0; i < 26; i++) p64(h + 28 + 8 * i, 0x300 + (uint64_t)i);
        msg(h, 240);
        CHECK(pending() == 0, "Windows' GPADL header: waits for the rest");
        p32(b, 9); p32(b + 4, 0); p32(b + 8, 1); p32(b + 12, 0x1);
        for (int i = 0; i < 8; i++) p64(b + 16 + 8 * i, 0x300 + 26 + (uint64_t)i);
        msg(b, 240);
        CHECK(created(0x1) == 0, "Windows' split GPADL (26 + 8 page numbers, padded messages) created");
        msg(b, 240);
        CHECK(pending() == 0, "a body after it was created: dropped");
        relid_msg(11, 1, 0x1, 16);
        CHECK(next_msg(NULL) == 12, "its teardown");
        /* the same split, but the body's page numbers run out of range: still refused */
        msg(h, 240);
        p64(b + 16 + 8 * 3, 1ull << 40);
        msg(b, 240);
        CHECK(created(0x1) > 0, "a bad page number in the body refused");
    }
    relid_msg(11, 1, 0xB2, 16);
    CHECK(next_msg(NULL) == 12, "teardown of the 60-page GPADL");
    relid_msg(11, 1, 0xB2, 16);
    CHECK(pending() == 0, "teardown of an unknown GPADL dropped");
}

/* The ring GPADL: 8 pages, out of order; guest -> host ring pages 0-3, host -> guest 4-7. */
static TRing g2h, h2g;
static const uint64_t RING_PFN[8] = { 0x110, 0x113, 0x111, 0x112, 0x114, 0x117, 0x115, 0x116 };
static void ring_gpadl(uint32_t relid, uint32_t id)
{
    static uint8_t z[8 * 4096];
    for (int i = 0; i < 8; i++) g_put(RING_PFN[i] << 12, z, 4096);
    gpadl(relid, id, RING_PFN, 8, 0, 8 * 4096);
    g2h.npages = h2g.npages = 4;
    for (int i = 0; i < 4; i++) { g2h.pfn[i] = RING_PFN[i]; h2g.pfn[i] = RING_PFN[4 + i]; }
}

static void test_open(void)
{
    VmbusChan *c = vmbus_chan(1);
    ring_gpadl(1, 0xA1);
    CHECK(created(0xA1) == 0, "ring GPADL created");
    uint64_t one = 0x300;
    gpadl(2, 0xA2, &one, 1, 0, 4096);
    CHECK(created(0xA2) == 0, "a one-page GPADL of the vGPU channel");
    open_ch(9, 1, 0xA1, 0, 4);
    CHECK(pending() == 0, "open of an unknown relid dropped");
    open_ch(1, 1, 0x999, 0, 4);
    CHECK(open_result(1) > 0, "open with an unknown GPADL refused");
    open_ch(1, 1, 0xA1, 9, 4);
    CHECK(open_result(1) > 0, "open on a CPU past -smp refused");
    open_ch(1, 1, 0xA1, 0, 1);
    CHECK(open_result(1) > 0, "downstream offset 1 (no guest -> host data) refused");
    open_ch(1, 1, 0xA1, 0, 7);
    CHECK(open_result(1) > 0, "downstream offset 7 of 8 (no host -> guest data) refused");
    open_ch(1, 1, 0xA2, 0, 2);
    CHECK(open_result(1) > 0, "another channel's GPADL refused");
    open_ch(2, 1, 0xA2, 0, 2);
    CHECK(open_result(2) > 0, "a one-page GPADL refused");
    open_ch(1, 7, 0xA1, 1, 4);
    const uint8_t *p = inbox[pos_in].m + 16;
    CHECK(open_result(1) == 0 && le32(p + 12) == 7, "open of the global channel");
    CHECK(vmbus_ring_index(c, 0) == 0 && vmbus_ring_index(c, 1) == 0, "both indexes start at 0");
    open_ch(1, 8, 0xA1, 0, 4);
    CHECK(open_result(1) > 0, "a second open refused");
    open_ch(2, 1, 0xA1, 0, 4);
    CHECK(open_result(2) > 0, "a GPADL that holds open rings refused for another channel");
    relid_msg(11, 2, 0xA2, 16); drain_inbox();
}

static void test_traffic(void)
{
    VmbusChan *c = vmbus_chan(1);
    uint8_t b[64], r[128];
    uint16_t type; uint64_t tid; uint32_t dl;
    uint32_t n = dxg_global(b, 1010, 0x4000000000ull, 0x40000000ull);
    CHECK(g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x55, b, n), "guest sends SETIOSPACEREGION");
    CHECK(vmbus_hc_signal_event(0, 0x10001u) == HVS_SUCCESS, "HvSignalEvent on the channel");
    CHECK(gpupv_count(0) == 1 && gpupv_replies(0) == 1, "one packet seen, one completion");
    CHECK(hdr(&g2h, 4) == hdr(&g2h, 0), "the host's read index caught up with the guest's write index");
    CHECK(g_recv(&h2g, &type, &tid, r, sizeof r, &dl) && type == VMB_PKT_COMP && tid == 0x55 && dl == 8 && le32(r) == 0,
          "completion: STATUS_SUCCESS for SETIOSPACEREGION (8 bytes, as a real host)");
    CHECK(sig_n[1] == 1 && sig_vp == 1, "guest signalled once, on the CPU it opened the channel on");
    {   /* review finding 7: the IoSpace window must lie inside the VMBus MMIO window */
        static char gt[8192];
        uint64_t wb = 0, ws = 0;
        vmbus_mmio_window(&wb, &ws);
        CHECK(gpupv_ctl_get(gt, sizeof gt) && strstr(gt, "IoSpace window 0x4000000000+0x40000000: usable"), "IoSpace window inside the VMBus window: usable");
        const uint64_t bad[][2] = { { wb - 0x40000000ull, 0x40000000ull }, { wb + ws - 0x1000, 0x2000 }, { wb, ws + 0x1000 } };
        for (unsigned i = 0; i < 3; i++) {
            n = dxg_global(b, 1010, bad[i][0], bad[i][1]);
            g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x5A, b, n);
            vmbus_hc_signal_event(0, 0x10001u);
            while (g_recv(&h2g, &type, &tid, r, sizeof r, &dl)) {}
            gpupv_ctl_get(gt, sizeof gt);
            CHECK(strstr(gt, ": not usable") != NULL, i == 0 ? "IoSpace window below the VMBus window: not usable" :
                  i == 1 ? "IoSpace window running past its end: not usable" : "IoSpace window larger than the VMBus window: not usable");
        }
        n = dxg_global(b, 1010, 0x4000000000ull, 0x40000000ull);
        g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x5B, b, n);
        vmbus_hc_signal_event(0, 0x10001u);
        while (g_recv(&h2g, &type, &tid, r, sizeof r, &dl)) {}
        CHECK(gpupv_ctl_get(gt, sizeof gt) && strstr(gt, ": usable"), "the good window again");
    }
    n = dxg_global(b, 1000, 0, 0);
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x56, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(g_recv(&h2g, &type, &tid, r, sizeof r, &dl) && tid == 0x56 && le32(r) == 0x40000040u && dl == 8, "CREATEPROCESS: a host process handle after the adapter's");
    /* async messages (GIAI's flag, as a real host sets it): vGPU commands on the global channel */
    n = dxg_global(b, 14, 0x100000002Cull, 0);   /* OPENADAPTER: version 44, last compatible 16 */
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x57, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(g_recv(&h2g, &type, &tid, r, sizeof r, &dl) && tid == 0x57 && dl == 16 && le32(r) == 0x40000000u && le32(r + 4) == 0 &&
          le32(r + 8) == 44, "a vGPU command on the global channel: answered as one (OPENADAPTER, 16 bytes)");
    n = dxg_global(b, 1009, 0, 0);
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x57, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(g_recv(&h2g, &type, &tid, r, sizeof r, &dl) && tid == 0x57 && le32(r) == 0xC00000BBu, "others: STATUS_NOT_SUPPORTED");
    g_send(&g2h, VMB_PKT_INBAND, 0, 0x58, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(!g_recv(&h2g, &type, &tid, r, sizeof r, &dl), "no completion asked: none sent");
    g_send(&g2h, VMB_PKT_COMP, 0, 0x59, b, 8);
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x5A, b, 8);   /* shorter than a command header */
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(g_recv(&h2g, &type, &tid, r, sizeof r, &dl) && tid == 0x5A && le32(r) == 0xC00000BBu &&
          !g_recv(&h2g, &type, &tid, r, sizeof r, &dl), "a completion from the guest ignored, a short request refused");

    /* interrupt mask: masked, no signal; unmasked and read, a signal */
    unsigned s0 = sig_n[1];
    hdr_set(&h2g, 8, 1);
    n = dxg_global(b, 1001, 0, 0);
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x60, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(sig_n[1] == s0, "masked: no signal");
    hdr_set(&h2g, 8, 0);
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x61, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(sig_n[1] == s0, "unmasked but the guest had not read: no signal");
    while (g_recv(&h2g, &type, &tid, r, sizeof r, &dl)) {}
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x62, b, n);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(sig_n[1] == s0 + 1, "unmasked and read: a signal");
    while (g_recv(&h2g, &type, &tid, r, sizeof r, &dl)) {}

    /* wraparound both ways: 400 requests and answers through 12 KB rings */
    uint64_t before = gpupv_count(0);
    int ok = 1, got = 0;
    for (int i = 0; i < 400; i++) {
        n = dxg_global(b, 1002 + (uint32_t)(i % 5), (uint64_t)i, 0);
        ok &= g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0x1000u + (uint64_t)i, b, n);
        vmbus_hc_signal_event(0, 0x10001u);
        while (g_recv(&h2g, &type, &tid, r, sizeof r, &dl)) { ok &= tid == 0x1000u + (uint64_t)got; got++; }
    }
    int64_t ri = vmbus_ring_index(c, 0), wi = vmbus_ring_index(c, 1);
    CHECK(ok && got == 400 && gpupv_count(0) - before == 400, "400 packets through wrapping rings, answers in order (%d)", got);
    CHECK(ri >= 0 && ri < 12288 && !(ri & 7) && wi >= 0 && wi < 12288 && !(wi & 7), "indexes in the ring, 8-byte aligned");

    /* the per-signal budget: 100 packets, 64 at the signal, the rest from the poll */
    before = gpupv_count(0);
    for (int i = 0; i < 100; i++) g_send(&g2h, VMB_PKT_INBAND, 0, (uint64_t)i, b, 24);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) - before == 64, "64 packets at the signal (%llu)", (unsigned long long)(gpupv_count(0) - before));
    vmbus_poll();
    CHECK(gpupv_count(0) - before == 100, "the other 36 from the poll");

    /* pending send size: the guest waits for room; the host's read crosses it */
    s0 = sig_n[1];
    hdr_set(&g2h, 12, 12000);
    int k = 0;
    while (g_send(&g2h, VMB_PKT_INBAND, 0, 1, b, 48)) k++;
    vmbus_hc_signal_event(0, 0x10001u);
    vmbus_poll(); vmbus_poll();
    CHECK(sig_n[1] == s0 + 1, "signalled once when the free space passed the pending send size (%d packets)", k);
    hdr_set(&g2h, 12, 0);

    /* a full host -> guest ring: answers not sent, nothing breaks */
    uint64_t rep = gpupv_replies(0);
    n = dxg_global(b, 1009, 0, 0);   /* QUERYETWSESSION: the 8-byte refusal (a 32-byte packet) */
    for (int i = 0; i < 600; i++) {
        g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, (uint64_t)i, b, n);
        vmbus_hc_signal_event(0, 0x10001u);
    }
    CHECK(gpupv_replies(0) - rep < 600 && gpupv_replies(0) - rep > 100, "a full ring takes what fits (%llu)",
          (unsigned long long)(gpupv_replies(0) - rep));
    while (g_recv(&h2g, &type, &tid, r, sizeof r, &dl)) {}
    CHECK(vmbus_ring_index(c, 0) >= 0, "channel still open");
}

static void test_hostile_rings(void)
{
    VmbusChan *c = vmbus_chan(1);
    uint8_t b[64];
    uint64_t before = gpupv_count(0);
    hdr_set(&g2h, 0, hdr(&g2h, 0) + 4);   /* write index not 8-byte aligned */
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before && vmbus_ring_index(c, 0) >= 0, "unaligned write index: channel stopped, nothing read");
    g_send(&g2h, VMB_PKT_INBAND, 0, 1, b, 8);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before, "a stopped channel stays quiet");
    relid_msg(7, 1, 0, 12);
    CHECK(vmbus_ring_index(c, 0) == -1, "CLOSECHANNEL");
    ring_gpadl(1, 0xA1);   /* the same GPADL id: in use? torn down first */
    CHECK(created(0xA1) > 0, "the ring GPADL still exists (no reuse of its id)");
    open_ch(1, 9, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "reopened on the same GPADL");
    {   /* zero the rings (the guest's job before it reopens) */
        static uint8_t z[4096];
        for (int i = 0; i < 8; i++) g_put(RING_PFN[i] << 12, z, 4096);
    }
    /* a packet longer than what the guest wrote */
    uint8_t pkt[24] = { 0 };
    p16(pkt, 6); p16(pkt + 2, 2); p16(pkt + 4, 200);
    tr_copy(&g2h, 0, NULL, pkt, 24);
    hdr_set(&g2h, 0, 24);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before, "packet length past the write index: stopped");
    relid_msg(7, 1, 0, 12);
    open_ch(1, 10, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "reopened");
    hdr_set(&g2h, 0, 0); hdr_set(&g2h, 4, 0);
    p16(pkt + 2, 1); p16(pkt + 4, 2);   /* data offset 8: inside the descriptor */
    tr_copy(&g2h, 0, NULL, pkt, 24);
    hdr_set(&g2h, 0, 24);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before, "data offset inside the descriptor: stopped");
    relid_msg(7, 1, 0, 12);
    open_ch(1, 11, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "reopened");
    hdr_set(&g2h, 0, 0); hdr_set(&g2h, 4, 0);
    hdr_set(&g2h, 0, 0x7FFFFFF8u);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before, "write index past the ring: stopped");
    relid_msg(7, 1, 0, 12);
    open_ch(1, 12, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "reopened");
    hdr_set(&g2h, 0, 0); hdr_set(&g2h, 4, 0);
    hdr_set(&h2g, 4, 99999);   /* the guest's read index of the host's ring, past it */
    uint32_t n = dxg_global(b, 1001, 0, 0);
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 1, b, n);
    uint64_t rep = gpupv_replies(0);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before + 1 && gpupv_replies(0) == rep, "a read index past the ring: the answer refused");
    relid_msg(7, 1, 0, 12);
    hdr_set(&h2g, 4, 0);
    drain_inbox();

    /* ring pages outside RAM: the header inside, the data outside; then the header outside */
    uint64_t pf[8] = { 0x120, 0x7FFF0, 0x7FFF1, 0x7FFF2, 0x124, 0x125, 0x126, 0x127 };
    gpadl(1, 0xE1, pf, 8, 0, 8 * 4096);
    CHECK(created(0xE1) == 0, "a GPADL of pages outside RAM is only page numbers");
    open_ch(1, 13, 0xE1, 0, 4);
    CHECK(open_result(1) == 0, "open: the headers are RAM");
    TRing t = { { 0x120 }, 4 };
    hdr_set(&t, 0, 32);
    vmbus_hc_signal_event(0, 0x10001u);
    CHECK(gpupv_count(0) == before + 1, "data pages outside RAM: stopped, nothing read");
    relid_msg(7, 1, 0, 12);
    uint64_t pf2[8] = { 0x7FFF0, 0x121, 0x122, 0x123, 0x124, 0x125, 0x126, 0x127 };
    gpadl(1, 0xE2, pf2, 8, 0, 8 * 4096);
    CHECK(created(0xE2) == 0, "GPADL with its first page outside RAM");
    open_ch(1, 14, 0xE2, 0, 4);
    CHECK(open_result(1) > 0, "open refused: the ring header is not RAM");
    relid_msg(11, 1, 0xE1, 16); relid_msg(11, 1, 0xE2, 16);
    drain_inbox();
}

static void test_teardown_modify_unload(void)
{
    const uint8_t *p;
    open_ch(1, 20, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "open again");
    relid_msg(22, 1, 1, 16);
    CHECK(next_msg(&p) == 24 && le32(p + 8) == 1 && le32(p + 12) == 0, "MODIFYCHANNEL answered (5.3)");
    relid_msg(22, 1, 7, 16);
    CHECK(next_msg(&p) == 24 && le32(p + 12) != 0, "MODIFYCHANNEL to a CPU past -smp refused");
    relid_msg(11, 1, 0xA1, 16);
    CHECK(next_msg(&p) == 12 && le32(p + 8) == 0xA1 && vmbus_ring_index(vmbus_chan(1), 0) == -1,
          "teardown of the open ring's GPADL closes the channel first");
    ring_gpadl(1, 0xA1);
    CHECK(created(0xA1) == 0, "the id free again");
    open_ch(1, 21, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "open once more");
    msg_type(16);
    CHECK(next_msg(NULL) == 17 && vmbus_ring_index(vmbus_chan(1), 0) == -1, "UNLOAD: answered, channels closed");
    msg_type(3);
    CHECK(pending() == 0, "REQUESTOFFERS after UNLOAD: not connected");
    initiate(0x50000, 0, 2);
    CHECK(next_msg(&p) == 15 && p[8] == 1, "connected again at 5.0");
    relid_msg(22, 1, 0, 16);
    CHECK(pending() == 0, "MODIFYCHANNEL before 5.3: no answer");
    msg_type(3); drain_inbox();
    ring_gpadl(1, 0xA1);
    CHECK(created(0xA1) == 0, "GPADL after reconnecting (the old ones were freed)");
    open_ch(1, 22, 0xA1, 0, 4);
    CHECK(open_result(1) == 0, "open after reconnecting");
    vmbus_reset();
    CHECK(vmbus_ring_index(vmbus_chan(1), 0) == -1 && pending() == 0, "reset: channel closed, nothing sent");
    msg_type(3);
    CHECK(pending() == 0, "after reset: not connected");
}

static void test_acpi_snapshot(void)
{
    uint64_t base = 0, size = 0;
    CHECK(vmbus_mmio_window(&base, &size) && base == 256ull << 30 && size == 9ull << 30, "IoSpace window at 256 GB, 9 GB (8192 + 64 MB)");
    acpi_build();
    int vmbus = 0, mod = 0;
    for (uint32_t i = 0; i + 6 < acpi_next; i++) {
        if (!memcmp(acpi_buf + i, "VMBus", 6)) vmbus = 1;
        if (!memcmp(acpi_buf + i, "ACPI0004", 9)) mod = 1;
    }
    CHECK(vmbus && mod, "DSDT has the VMBus device in a module device");
    CHECK(!snap_dev_lasting() && strstr(snap_err, "GPU-PV"), "snapshot refused while the bus is on: %s", snap_err);
    vmbus_set_ops(NULL);
    acpi_build();
    vmbus = 0;
    for (uint32_t i = 0; i + 6 < acpi_next; i++) if (!memcmp(acpi_buf + i, "VMBus", 6)) vmbus = 1;
    CHECK(!vmbus && !vmbus_mmio_window(&base, &size), "bus off: no ACPI device, no window");
    CHECK(snap_dev_lasting(), "bus off: snapshots allowed");
    vmbus_set_ops(&fake_ops);
}

/* ------------------------------------------------ the VMBus PCI bus (dev_vpci.c) */
#define VP(k) (0x42490000u + (k))
static uint64_t vtid = 0x9000;
/* A vPCI message on relid 3 with a completion asked (or not); the completion's payload into r (status first). */
static int vp_call(const uint8_t *m, uint32_t n, int want, uint8_t *r, uint32_t rmax, uint32_t *rlen)
{
    uint16_t type; uint64_t tid; uint32_t dl = 0;
    uint64_t me = ++vtid;
    if (!g_send(&g2h, VMB_PKT_INBAND, want ? VMB_PKT_FLAG_COMPLETION : 0, me, m, n)) return -2;
    vmbus_hc_signal_event(0, 0x10003u);
    int got = -1;
    uint8_t tmp[256];
    while (g_recv(&h2g, &type, &tid, tmp, sizeof tmp, &dl)) {
        if (type == VMB_PKT_COMP && tid == me) { got = 1; if (r) memcpy(r, tmp, dl < rmax ? dl : rmax); if (rlen) *rlen = dl; }
        else if (type == VMB_PKT_INBAND && r && got < 0) { got = 2; memcpy(r, tmp, dl < rmax ? dl : rmax); if (rlen) *rlen = dl; }
    }
    return got;
}
static uint32_t vp_status(uint32_t t, uint32_t a, uint32_t b, uint32_t n)
{
    uint8_t m[16] = { 0 }, r[64] = { 0 };
    p32(m, t); p32(m + 4, a); p32(m + 8, b);
    return vp_call(m, n, 1, r, sizeof r, NULL) == 1 ? le32(r) : 0xDEADu;
}
static uint64_t cfg_r(uint64_t win, uint32_t off, int sz) { return mmio_read(win + 0x1000 + off, sz); }

static void test_vpci(void)
{
    uint8_t m[240], r[240];
    uint32_t rl = 0;
    initiate(0x60000, 0, 0);
    msg_type(3);
    drain_inbox();
    ring_gpadl(3, 0xF1);
    CHECK(created(0xF1) == 0, "vPCI ring GPADL");
    open_ch(3, 3, 0xF1, 0, 4);
    CHECK(open_result(3) == 0, "vPCI channel open");

    CHECK(vp_status(VP(0x07), 0, 0, 16) == 0xC000000Du, "D0 entry before the protocol version: refused");
    CHECK(vp_status(VP(0x13), 0x10006, 0, 8) == 0xC0000059u, "protocol 1.6 (Windows 11's first): revision mismatch");
    {
        uint8_t vm[8], vr[16]; uint32_t vl = 0;
        p32(vm, VP(0x13)); p32(vm + 4, 0x10005);
        CHECK(vp_call(vm, 8, 1, vr, sizeof vr, &vl) == 1 && vl == 8 && le32(vr) == 0 && le32(vr + 4) == 0x10003,
              "protocol 1.5 accepted; the reply's version word 1.3, as OpenVMM");
    }
    CHECK(vp_status(VP(0x13), 0x20000, 0, 8) == 0xC0000059u, "protocol 2.0: revision mismatch");
    CHECK(vp_status(VP(0x13), 0x10004, 0, 8) == 0, "protocol 1.4 accepted");

    /* the bus relations: no completion asked; BUS_RELATIONS2 with one function */
    memset(m, 0, sizeof m); p32(m, VP(0x01));
    int got = vp_call(m, 4, 0, r, sizeof r, &rl);
    CHECK(got == 2 && le32(r) == VP(0x19) && le32(r + 4) == 1 && rl >= 36 && (r[8] | r[9] << 8) == 0x1414 &&
          (r[10] | r[11] << 8) == 0x008E && r[15] == 0x03 && le32(r + 20) == 0, "BUS_RELATIONS2: 1414:008E, display, slot 0");

    /* D0 entry: the configuration window inside the VMBus window, page aligned, room for 8 KB */
    uint64_t wb = 0, ws = 0;
    vmbus_mmio_window(&wb, &ws);
    memset(m, 0, sizeof m); p32(m, VP(0x07));
    p64(m + 8, wb + 0x1001); CHECK(vp_call(m, 16, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "unaligned window refused");
    p64(m + 8, wb - 0x1000); CHECK(vp_call(m, 16, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "window below the VMBus window refused");
    p64(m + 8, wb + ws - 0x1000); CHECK(vp_call(m, 16, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "window running past its end refused");
    p64(m + 8, ~0ull & ~0xFFFull); CHECK(vp_call(m, 16, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "window at 2^64 - 4 KB refused");
    CHECK(vp_call(m, 12, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du && vpci_window() == 0, "short D0 entry refused");
    uint64_t win = wb + ws - 0x2000;
    {   /* D0 entry as Windows does it: the completion, then the host's unsolicited BUS_RELATIONS2 */
        uint16_t type; uint64_t tid; uint32_t dl;
        uint8_t q[64];
        p64(m + 8, win);
        g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 0xD0, m, 16);
        vmbus_hc_signal_event(0, 0x10003u);
        CHECK(g_recv(&h2g, &type, &tid, q, sizeof q, &dl) && type == VMB_PKT_INBAND && tid == 0 && dl >= 36 && le32(q) == VP(0x19) &&
              le32(q + 4) == 1 && (q[8] | q[9] << 8) == 0x1414 && (q[10] | q[11] << 8) == 0x008E && q[12] == 0 &&
              q[13] == 0 && q[14] == 0x02 && q[15] == 0x03 && le32(q + 16) == 0 && le32(q + 20) == 0 &&
              le32(q + 24) == 0x5d5b0a1cu && le32(q + 28) == 0 && le32(q + 32) == 0,
              "D0 entry: BUS_RELATIONS2 first, unsolicited (protocol 1.5): one function, its 28-byte description");
        CHECK(g_recv(&h2g, &type, &tid, q, sizeof q, &dl) && type == VMB_PKT_COMP && tid == 0xD0 && le32(q) == 0 && vpci_window() == win,
              "then the completion: window at the top, status 0 with the transaction id");
        CHECK(g_recv(&h2g, &type, &tid, q, sizeof q, &dl) && type == VMB_PKT_INBAND && le32(q) == VP(0x19) && le32(q + 24) == 0x5d5b0a1cu,
              "and the relations once more after the completion");
        CHECK(!g_recv(&h2g, &type, &tid, q, sizeof q, &dl), "nothing more");
        for (int i = 0; i < 30000; i++) vmbus_poll();   /* the poll's "has read everything" line */
    }

    /* configuration space through the window, as Linux's dxgkrnl reads it */
    mmio_write(win, 4, 0);
    CHECK(cfg_r(win, 0, 4) == 0x008E1414u && cfg_r(win, 0x0A, 2) == 0x0302 && cfg_r(win, 0x2C, 4) == 0, "ids, class 0x030200, subsystem 0 (as a real host)");
    CHECK(cfg_r(win, 0x10, 4) == 0 && cfg_r(win, 0x3D, 1) == 0, "no BARs, no INTx pin");
    /* test37: Windows reads Status (2 bytes at 6) first */
    CHECK(cfg_r(win, 6, 2) == 0x0010 && cfg_r(win, 4, 4) == 0x00100000u && cfg_r(win, 7, 1) == 0x00,
          "Status 0x0010 (capability list), as a word and inside the dword");
    {   /* the capability chain: walk it as a PCI bus driver does */
        uint32_t at = (uint32_t)cfg_r(win, 0x34, 1), ids[8], n = 0;
        while (at && n < 8) { ids[n++] = (uint32_t)cfg_r(win, at, 1); CHECK(at >= 0x40 && at < 0xC0 && !(at & 3), "capability at 0x%X", at); at = (uint32_t)cfg_r(win, at + 1, 1); }
        CHECK(n == 3 && ids[0] == 0x01 && ids[1] == 0x10 && ids[2] == 0x05, "chain: power management, PCI Express, MSI (%u)", n);
        CHECK(cfg_r(win, 0x52, 2) == 0x0002 && cfg_r(win, 0x92, 2) == 0x0080, "PCI Express v2 endpoint; MSI 64-bit, one vector");
        mmio_write(win + 0x1000 + 0x92, 2, 0xFFFF);
        mmio_write(win + 0x1000 + 0x94, 4, 0xFEE01003u);
        mmio_write(win + 0x1000 + 0x9C, 2, 0x4141);
        CHECK(cfg_r(win, 0x92, 2) == 0x00F1 && cfg_r(win, 0x94, 4) == 0xFEE01000u && cfg_r(win, 0x9C, 2) == 0x4141 &&
              cfg_r(win, 0x90, 2) == 0x0005, "MSI: enable and multiple-message enable writable, address aligned, data; header read-only");
        mmio_write(win + 0x1000 + 0x44, 1, 3);
        CHECK(cfg_r(win, 0x44, 2) == 0x000B, "PMCSR: D3hot written, no-soft-reset bit kept");
        mmio_write(win + 0x1000 + 0x44, 1, 0);
        mmio_write(win + 0x1000 + 0x06, 2, 0xFFFF);
        CHECK(cfg_r(win, 6, 2) == 0x0010, "Status read-only");
    }
    static const uint8_t vgpu_inst[16] = { 0x32, 0x70 };   /* the vGPU LUID 0:7032, the rest zero */
    uint8_t g[16];
    for (uint32_t i = 0; i < 16; i += 4) { uint32_t w = (uint32_t)cfg_r(win, 192 + i, 4); memcpy(g + i, &w, 4); }
    CHECK(!memcmp(g, vgpu_inst, 16), "offset 192: the vGPU channel's instance GUID");
    CHECK(!memcmp(g, offered_vgpu_inst, 16), "config 0xC0..0xCF: byte for byte the instance GUID the vGPU offer carried");
    CHECK(cfg_r(win, 0xD8, 4) == 0 && cfg_r(win, 0xDC, 4) == 1, "LUID high half 0 at 0xD8, host capabilities 1 at 0xDC");
    {   /* vrd's order (test38): MSI programmed and enabled, then the interface version written: one MSI */
        unsigned m0 = stub_msi_n;
        mmio_write(win + 0x1000 + 0x94, 4, 0xFEE00000u); mmio_write(win + 0x1000 + 0x98, 4, 0);
        mmio_write(win + 0x1000 + 0x9C, 2, 0x52); mmio_write(win + 0x1000 + 0x92, 2, 0x81);
        mmio_write(win + 0x1000 + 208, 4, 40);
        CHECK(stub_msi_n == m0 + 1 && stub_msi_addr == 0xFEE00000u && stub_msi_data == 0x52, "one MSI after the version write, MSI on");
        mmio_write(win + 0x1000 + 208, 4, 40);
        CHECK(stub_msi_n == m0 + 1, "only once per D0 entry");
        mmio_write(win + 0x1000 + 0x92, 2, 0x80);
    }
    mmio_write(win + 0x1000 + 212, 4, 1);   /* guest caps (wsl2) */
    CHECK(cfg_r(win, 208, 4) == 40, "offset 208: the guest's interface version written back");
    mmio_write(win + 0x1000 + 208, 4, 40);
    CHECK(cfg_r(win, 212, 4) == 0x7032 && cfg_r(win, 216, 4) == 0 && cfg_r(win, 220, 4) == 1, "LUID at 212 after the caps write, host caps 1");
    mmio_write(win + 0x1000, 4, 0x12345678);
    CHECK(cfg_r(win, 0, 4) == 0x008E1414u, "vendor/device read-only");
    mmio_write(win + 0x1000 + 4, 2, 0xFFFF);
    CHECK(cfg_r(win, 4, 2) == 0x0407 && cfg_r(win, 6, 2) == 0x0010, "command: I/O, memory, bus master, INTx disable; Status untouched");
    mmio_write(win + 0x1000 + 5, 1, 0);
    CHECK(cfg_r(win, 4, 4) == 0x00100007u, "a byte write at 5 merges into the dword");
    CHECK(cfg_r(win, 0xFFE, 4) == 0xFFFFFFFFu && cfg_r(win, 0x400, 4) == 0, "past the page: all ones; past 256: zeros");
    mmio_write(win, 4, 0x21);   /* device 1, function 1 */
    CHECK(cfg_r(win, 0, 4) == 0xFFFFFFFFu && mmio_read(win, 4) == 0x21, "another slot: all ones");
    mmio_write(win, 4, 0);
    CHECK(mmio_read(win + 1, 4) == 0, "the select page elsewhere reads 0");
    {   /* test39's hang: 2 s after the last config access with no message, the ring indices once */
        uint64_t t = host_ns();
        unsigned s0 = vpci_stall_lines(t);
        CHECK(vpci_stall_lines(t + 1000000000u) == s0, "quiet 1 s after a config access: nothing logged");
        CHECK(vpci_stall_lines(t + 2100000000u) == s0 + 1 && vpci_stall_lines(t + 5000000000u) == s0 + 1,
              "quiet 2 s: the ring indices logged once");
        (void)cfg_r(win, 0, 4);
        CHECK(vpci_stall_lines(host_ns() + 2100000000u) == s0 + 2, "another config access, quiet again: once more");
        CHECK(vp_status(VP(0x05), 0, 0, 8) == 0 && vpci_stall_lines(host_ns() + 9000000000u) == s0 + 2,
              "a message after the last config access: nothing logged");
    }

    CHECK(vp_status(VP(0x05), 0, 0, 8) == 0, "resource requirements, slot 0");
    {   /* GET_RESOURCES (QUERY_RESOURCE_RESOURCES), 32 bytes as Windows sends it */
        uint8_t q[32] = { 0 };
        p32(q, VP(0x06));
        CHECK(vp_call(q, 32, 1, r, sizeof r, &rl) == 1 && le32(r) == 0xC00000BBu && rl == 8,
              "current resources: refused (test39: Windows bug check 0x50 after the full answer)");
        p32(q + 4, 1);
        CHECK(vp_call(q, 32, 1, r, sizeof r, &rl) == 1 && le32(r) == 0xC00000BBu && rl == 8, "current resources, slot 1: refused");
    }
    CHECK(vp_status(VP(0x05), 1, 0, 8) == 0xC000000Eu, "resource requirements, slot 1: no such function");
    memset(m, 0, sizeof m); p32(m, VP(0x16)); p32(m + 128, 1);
    m[8] = 3; p64(m + 12, 0x12345000);   /* a memory resource: echoed */
    m[136] = 0x44; m[138] = 1; m[140] = 1; m[142] = 1;   /* MsiResource2: vector 0x44, 1 vector, 1 processor: CPU 1 */
    CHECK(vp_call(m, 136 + 72, 1, r, sizeof r, &rl) == 1 && le32(r) == 0 && rl == 136 + 72 && le32(r + 4) == 0 &&
          r[8] == 3 && le64(r + 12) == 0x12345000 && le32(r + 128) == 1 && (r[138] | r[139] << 8) == 1 &&
          le32(r + 140) == 0x44 && le64(r + 144) == (0xFEE00000ull | 1u << 12), "RESOURCES_ASSIGNED2: the reply echoes, MSI remapped");
    CHECK(vp_call(m, 136, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "an MSI count past the packet refused");
    p32(m + 128, 0);
    CHECK(vp_call(m, 136, 1, r, sizeof r, &rl) == 1 && le32(r) == 0 && rl == 136, "no MSI resources: 136-byte reply");
    p32(m, VP(0x1A)); p32(m + 128, 33);
    CHECK(vp_call(m, 136, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "33 MSI resources refused");
    CHECK(vp_status(VP(0x04), 0, 1, 16) == 0, "power state D1... taken");
    CHECK(vp_status(VP(0x04), 0, 99, 16) == 0xC000000Du, "power state 99 refused");

    /* interrupts */
    memset(m, 0, sizeof m); p32(m, VP(0x17)); m[8] = 0x41; m[9] = 0; m[10] = 1; m[14] = 1; m[16] = 1;
    CHECK(vp_call(m, 8 + 6 + 2 + 64, 1, r, sizeof r, &rl) == 1 && le32(r) == 0 && (r[10] | r[11] << 8) == 1 &&
          le32(r + 12) == 0x41 && le64(r + 16) == (0xFEE00000ull | 1u << 12), "CREATE_INTERRUPT_MESSAGE2: MSI to CPU 1");
    memset(m, 0, sizeof m); p32(m, VP(0x1B)); p32(m + 8, 0x52); m[14] = 2; m[16] = 1; m[18] = 0;
    CHECK(vp_call(m, 8 + 8 + 2 + 64, 1, r, sizeof r, NULL) == 1 && le32(r) == 0 && le32(r + 12) == 0x52 &&
          le64(r + 16) == 0xFEE00000ull, "CREATE_INTERRUPT_MESSAGE3 to CPU 0");
    p32(m + 8, 0x1234); CHECK(vp_call(m, 8 + 8 + 2 + 64, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "vector 0x1234 refused");
    p32(m + 8, 0x52); m[16] = 33; CHECK(vp_call(m, 8 + 8 + 2 + 64, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "33 processors refused");
    m[16] = 1; m[18] = 9; CHECK(vp_call(m, 8 + 8 + 2 + 64, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "a CPU past -smp refused");
    CHECK(vp_call(m, 12, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "a short CREATE_INTERRUPT_MESSAGE3 refused");
    memset(m, 0, sizeof m); p32(m, VP(0x14)); m[8] = 0x60; m[10] = 1; p64(m + 16, 0);
    CHECK(vp_call(m, 24, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC000000Du, "CREATE_INTERRUPT_MESSAGE with no CPU refused");
    p64(m + 16, 2);
    CHECK(vp_call(m, 24, 1, r, sizeof r, NULL) == 1 && le32(r) == 0 && le64(r + 16) == (0xFEE00000ull | 1u << 12), "... with CPU 1");
    memset(m, 0, sizeof m); p32(m, VP(0x15));
    CHECK(vp_call(m, 24, 0, NULL, 0, NULL) == -1, "DELETE_INTERRUPT_MESSAGE: no answer asked, none sent");

    /* hostile: unknown types, short packets, blocks */
    CHECK(vp_status(0x42490055u, 0, 0, 8) == 0xC00000BBu, "unknown vPCI message: not supported");
    CHECK(vp_status(0x12345678u, 0, 0, 8) == 0xC00000BBu, "not a vPCI message: not supported");
    CHECK(vp_status(VP(0x09), 0, 0, 16) == 0xC00000BBu, "READ_BLOCK: not supported");
    uint8_t two[2] = { 1, 2 };
    CHECK(vp_call(two, 2, 1, r, sizeof r, NULL) == 1 && le32(r) == 0xC00000BBu, "a 2-byte packet (padded to 8): not supported");
    uint64_t before = vpci_count();
    for (int i = 0; i < 300; i++) vp_status(VP(0x13), 0x10004, 0, 8);
    CHECK(vpci_count() - before == 300, "300 version queries through the rings");

    /* eject and its completion; D0 exit removes the window */
    vpci_eject();
    uint16_t type; uint64_t tid; uint32_t dl;
    CHECK(g_recv(&h2g, &type, &tid, r, sizeof r, &dl) && type == VMB_PKT_INBAND && le32(r) == VP(0x0B) && le32(r + 4) == 0, "EJECT slot 0 sent");
    memset(m, 0, sizeof m); p32(m, VP(0x0F));
    CHECK(vp_call(m, 8, 0, NULL, 0, NULL) == -1, "EJECTION_COMPLETE taken");
    CHECK(vp_status(VP(0x08), 0, 0, 8) == 0 && vpci_window() == 0 && mmio_read(win + 0x1000, 4) != 0x008E1414u, "D0 exit: window gone");
    p64(m + 8, win); p32(m, VP(0x07));
    CHECK(vp_call(m, 16, 1, r, sizeof r, NULL) == 1 && le32(r) == 0 && vpci_window() == win, "D0 entry again");
    relid_msg(7, 3, 0, 12);
    CHECK(vpci_window() == 0 && mmio_read(win + 0x1000, 4) != 0x008E1414u, "channel close: window gone");
    vmbus_reset();
    drain_inbox();
}

/* test33: the guest's HvSignalEvent never reached vslop. A watched
 * connection (notification port) and the poll's look at the ring. */
/* Phase 1c: the vGPU channel's adapter commands, as Windows' vrd sent them in test40. */
static uint32_t dxg_vgpu(uint8_t *b, uint32_t cmd, const void *args, uint32_t alen)
{
    memset(b, 0, 16 + 24 + alen);
    p32(b, 16);
    p64(b + 8, 0x4C6F6F735D5B0A1Cull);
    p64(b + 16, 1);                     /* command id */
    p32(b + 16 + 16, cmd);
    if (alen) memcpy(b + 16 + 24, args, alen);
    return 16 + 24 + alen;
}
static int vg_call(uint8_t *b, uint32_t n, uint64_t tid, uint8_t *r, uint32_t rmax, uint32_t *rl)
{
    uint16_t type; uint64_t t; uint32_t dl = 0;
    g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, tid, b, n);
    vmbus_hc_signal_event(0, 0x10002u);
    int got = 0;
    while (g_recv(&h2g, &type, &t, r, rmax, &dl)) if (type == VMB_PKT_COMP && t == tid) { got = 1; *rl = dl; }
    return got;
}
static uint32_t fq_type, fq_size, fq_in0, fq_pidx, fq_out;
static uint16_t fq_nameend;
static int32_t fake_qai(uint32_t type, void *data, uint32_t size)
{
    uint8_t *d = data;
    fq_type = type; fq_size = size; memcpy(&fq_in0, d, 4);
    if (size >= 552) { memcpy(&fq_pidx, d + 532, 4); memcpy(&fq_nameend, d + 526, 2); memcpy(&fq_out, d + 544, 4); }
    if (type == 25) {   /* NODEMETADATA: dxgkrnl takes exactly 78 bytes; 3 nodes here */
        if (size != 78 || (fq_in0 & 0xFFFFu) >= 3) return (int32_t)0xC000000Du;
        memset(d + 4, 0, 74); d[4] = fq_in0 ? 6 : 1; d[4 + 68] = 0xFF; d[4 + 73] = 1;
        return 0;
    }
    if (type == 34) {   /* QUERY_GPUMMU_CAPS: 12 bytes, 47 VA bits */
        if (size != 12) return (int32_t)0xC000000Du;
        memset(d + 4, 0, 8); d[4] = 3; d[8] = 47;
        return 0;
    }
    for (uint32_t i = 4; i < size; i++) d[i] = (uint8_t)(0xA0 + i);
    return 0;
}
static unsigned fs_live, fs_resets;
static uint32_t fs_flags;
static uint32_t fs_dev;
static unsigned fd_live;
static uint64_t fs_initial;
static uint32_t fs_aff;
static uint64_t fs_cva = 0x7000123u;
static int32_t fake_sync_create(uint32_t host_device, uint32_t type, uint32_t flags, uint64_t initial, uint32_t affinity,
                                uint32_t *host, uint64_t *cpu_va, uint64_t *gpu_va)
{
    if (type != 1 && type != 2 && type != 3 && type != 5) return (int32_t)0xC000000Du;
    fs_dev = host_device; fs_flags = flags; fs_initial = initial; fs_aff = affinity; fs_live++; *host = 0x777;
    *cpu_va = type == 5 ? fs_cva : 0; *gpu_va = type == 5 ? 0xABC000u : 0;
    return 0;
}
static uint32_t fe_dev, fe_ctx, fe_len, fe_pid;
static int32_t fake_escape(uint32_t device, uint32_t context, uint32_t flags, uint8_t *data, uint32_t len)
{
    (void)flags;
    fe_dev = device; fe_ctx = context; fe_len = len;
    if (len >= 56) memcpy(&fe_pid, data + 52, 4);
    if (len) data[0] ^= 0xFF;   /* the driver's answer */
    return 0;
}
static unsigned fv_live, fv_res;
static uint64_t fv_size;
static uint32_t fv_alloc, fm_count, fm_first;
static int32_t fake_map_va(GpupMapVa *m) { fv_alloc = m->alloc; fv_size = m->size; m->va = 0x100000000ull; m->fence = 7; fv_live++; return 0x103; }
static int32_t fake_reserve_va(uint64_t base, uint64_t min, uint64_t max, uint64_t size, uint32_t type, uint64_t dp, uint64_t *va, uint64_t *fence)
{
    (void)base; (void)min; (void)max; (void)type; (void)dp;
    *va = 0x200000000ull; *fence = 0; fv_res++; fv_live++; fv_size = size; return 0;
}
static void fake_free_va(uint64_t base, uint64_t size) { (void)base; (void)size; if (fv_live) fv_live--; }
static int32_t fake_make_resident(uint32_t pq, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *fence, uint64_t *trim)
{
    (void)pq; (void)flags; fm_count = count; fm_first = allocs[0]; *fence = 9; *trim = 0; return 0x103;
}
static int32_t fake_evict(uint32_t device, const uint32_t *allocs, uint32_t count, uint32_t flags, uint64_t *trim)
{
    (void)device; (void)flags; fm_count = count; fm_first = allocs[0]; *trim = 4096; return 0;
}
static unsigned fa_res, fa_allocs, fa_single;
static uint32_t fa_count, fa_rt, fa_rp, fa_p0, fa_flags, fa_lastres;
static int32_t fake_alloc_create(GpupAlloc *a)
{
    fa_count = a->count; fa_rt = a->runtime_len; fa_rp = a->priv_len; fa_flags = a->flags;
    fa_p0 = a->count && a->alloc[0].priv_len ? a->alloc[0].priv[0] : 0;
    if (a->flags & 1u) { a->resource_out = 0x5000; fa_res++; }
    for (uint32_t i = 0; i < a->count; i++) a->alloc[i].handle = 0x6000 + i;
    fa_allocs += a->count;
    return 0;
}
static void fake_alloc_destroy(uint32_t device, uint32_t resource, const uint32_t *allocs, uint32_t count)
{
    (void)device; (void)allocs;
    fa_lastres = resource;
    if (!count && resource == 0x5000 && fa_res) fa_res--;
    if (count) { fa_single += count; }
}
static unsigned fp_live, fi_live, fi_maps;
static uint64_t fi_gpa, fi_host;
static int fi_fail;
static int32_t fake_pq_create(uint32_t dev, int32_t priority, uint32_t *pq, uint32_t *sync, uint64_t *cpu_va)
{
    (void)dev; (void)priority;
    fp_live++; *pq = 0xAAA; *sync = 0xBBB; *cpu_va = 0x7000008u;
    return 0;
}
static void fake_pq_destroy(uint32_t pq) { if (pq == 0xAAA && fp_live) fp_live--; }
static int fake_iospace_map(uint64_t gpa, uint64_t host_va, uint32_t size)
{
    if (fi_fail || size != 4096 || (host_va & 0xFFF)) return -1;
    fi_live++; fi_maps++; fi_gpa = gpa; fi_host = host_va;
    return 0;
}
static void fake_iospace_unmap(uint64_t gpa, uint32_t size) { (void)gpa; (void)size; if (fi_live) fi_live--; }
/* read-write ranges (LOCK2), CPU waits and signals, locks, route B's copies */
static int fi_rwfail;
static unsigned fi_rwlive;
static uint64_t fi_rwgpa, fi_rwhost;
static uint32_t fi_rwsize;
static int fake_iospace_map_rw(uint64_t gpa, uint64_t host_va, uint32_t size)
{
    if (fi_rwfail) { fi_rwfail--; return -1; }
    fi_live++; fi_rwlive++; fi_rwgpa = gpa; fi_rwhost = host_va; fi_rwsize = size;
    return 0;
}
static unsigned fw_live, fw_done;
static uint32_t fw_dev, fw_obj, fw_count;
static uint64_t fw_val;
static int32_t fake_wait_start(uint32_t dev, const uint32_t *objs, const uint64_t *values, uint32_t count, uint32_t flags, uint64_t *token)
{
    (void)flags;
    fw_dev = dev; fw_obj = objs[0]; fw_val = values[0]; fw_count = count; fw_live++; *token = 0x1234;
    return 0;
}
static int fake_wait_poll(uint64_t token) { return token == 0x1234 && fw_done; }
static void fake_wait_end(uint64_t token) { if (token == 0x1234 && fw_live) fw_live--; }
static uint32_t fsg_obj;
static uint64_t fsg_val;
static int32_t fake_signal_cpu(uint32_t dev, const uint32_t *objs, uint32_t count, uint64_t value, uint32_t flags)
{
    (void)dev; (void)count; (void)flags;
    fsg_obj = objs[0]; fsg_val = value;
    return 0;
}
static uint8_t fl_mem[3 * 4096] __attribute__((aligned(4096)));
static unsigned fl_live, fl_unlocks;
static int32_t fake_lock2(uint32_t dev, uint32_t alloc, uint32_t flags, uint64_t *va, uint64_t *size)
{
    (void)dev; (void)flags;
    if (alloc != 0x6000) return (int32_t)0xC000000Du;
    fl_live++; *va = (uint64_t)(uintptr_t)fl_mem; *size = 8192;
    return 0;
}
static unsigned fsu_n;
static GpupSubmit fsu;
static int32_t fsu_ret;
static int32_t fake_submit(const GpupSubmit *su) { fsu = *su; fsu_n++; return fsu_ret; }
static uint32_t fcp_dev, fcp_len, fcp_n;
static int32_t fake_ctx_probe(uint32_t dev, uint32_t node, uint32_t flags, uint32_t hint, const uint8_t *priv, uint32_t priv_len, GpupCtxProbe *out)
{
    (void)node; (void)flags; (void)hint; (void)priv;
    fcp_dev = dev; fcp_len = priv_len; fcp_n++;
    memset(out, 0, sizeof *out);
    out->cmdbuf_size = 0x10000; out->alloc_list_size = 2048; out->patch_list_size = 4096; out->cmdbuf = 1;
    return 0;
}
static uint32_t fsgg_ctx, fsgg_obj, fsgg_n;
static uint64_t fsgg_val;
static int fsgg_mon;
static int32_t fake_signal_gpu(const uint32_t *ctx, uint32_t nctx, const uint32_t *objs, uint32_t nobj, uint32_t flags, uint64_t value,
                               const uint64_t *mvalues)
{
    (void)nctx; (void)nobj; (void)flags;
    fsgg_ctx = ctx[0]; fsgg_obj = objs[0]; fsgg_val = mvalues ? mvalues[0] : value; fsgg_mon = mvalues != NULL; fsgg_n++;
    return 0;
}
static uint32_t fwg_ctx, fwg_obj;
static uint64_t fwg_val;
static int32_t fake_wait_gpu(uint32_t ctx, const uint32_t *objs, uint32_t nobj, const uint64_t *values, int legacy)
{
    (void)nobj; (void)legacy;
    fwg_ctx = ctx; fwg_obj = objs[0]; fwg_val = values[0];
    return 0;
}
static uint64_t fake_alloc_size(uint32_t dev, uint32_t alloc) { (void)dev; return alloc ? 0x4000 : 0; }
static void fake_unlock2(uint32_t dev, uint32_t alloc) { (void)dev; (void)alloc; if (fl_live) fl_live--; fl_unlocks++; }
static uint8_t fb_mem[3 * 4096] __attribute__((aligned(4096)));
static unsigned fb_live;
static uint64_t fake_bounce_alloc(uint64_t size) { if (size > sizeof fb_mem || fb_live) return 0; fb_live++; memset(fb_mem, 0, sizeof fb_mem); return (uint64_t)(uintptr_t)fb_mem; }
static void fake_bounce_free(uint64_t va, uint64_t size) { (void)size; if (va == (uint64_t)(uintptr_t)fb_mem && fb_live) fb_live--; }
static void fake_sync_destroy(uint32_t host) { if (host == 0x777 && fs_live) fs_live--; }
static void fake_objects_reset(void) { fs_resets++; }
static uint32_t fd_flags;
static int32_t fake_device_create(uint32_t flags, uint32_t *host) { fd_flags = flags; fd_live++; *host = 0x888; return 0; }
static void fake_device_destroy(uint32_t host) { if (host == 0x888 && fd_live) fd_live--; }
static unsigned fc_live;
static uint32_t fc_dev, fc_node, fc_flags, fc_plen;
static int32_t fake_context_create(uint32_t dev, uint32_t node, uint32_t affinity, uint32_t flags, uint32_t hint,
                                   uint8_t *priv, uint32_t priv_len, uint32_t *host)
{
    (void)affinity; (void)hint;
    fc_dev = dev; fc_node = node; fc_flags = flags; fc_plen = priv_len;
    if (priv_len) priv[0] = 0xD7;   /* the driver's answer */
    fc_live++; *host = 0x999; return 0;
}
static void fake_context_destroy(uint32_t host) { if (host == 0x999 && fc_live) fc_live--; }
static uint32_t fst_type, fst_in;
static int32_t fake_stats(uint32_t type, const uint8_t in[8], uint8_t *result, uint32_t len)
{
    fst_type = type; memcpy(&fst_in, in, 4);
    memset(result, 0x5C, len);
    return 0;
}
/* gpup replug: the three offers rescinded, offered again once the guest
 * released them (with the values set over the control port). */
static void test_replug(void)
{
    const uint8_t *p;
    char m[256];
    static char lb[65536];
    initiate(0x60000, 0, 0);
    msg_type(3);
    drain_inbox();
    ring_gpadl(2, 0xE9);
    CHECK(created(0xE9) == 0, "replug: vGPU ring GPADL");
    open_ch(2, 2, 0xE9, 0, 4);
    CHECK(open_result(2) == 0, "replug: vGPU channel open");
    CHECK(gpupv_ctl_set("GLOBAL_FLAGS", "0", m, sizeof m), "gpup set GLOBAL_FLAGS 0");
    CHECK(gpupv_ctl_replug(m, sizeof m), "gpup replug starts");
    CHECK(!gpupv_ctl_replug(m, sizeof m), "a second replug while one runs: refused");
    CHECK(next_msg(&p) == 2 && le32(p + 8) == 3 && next_msg(&p) == 2 && le32(p + 8) == 2 && next_msg(&p) == 2 && le32(p + 8) == 1,
          "RESCIND_CHANNELOFFER for the vPCI bus, the vGPU and the global channel");
    vmbus_poll();
    CHECK(pending() == 0, "nothing offered before the guest released them");
    relid_msg(7, 2, 0, 12);   /* CLOSECHANNEL of the open vGPU channel */
    relid_msg(13, 3, 0, 12);
    relid_msg(13, 2, 0, 12);
    vmbus_poll();
    CHECK(pending() == 0, "two of three released: still waiting");
    relid_msg(13, 1, 0, 12);
    relid_msg(13, 1, 0, 12);   /* again: ignored */
    vmbus_poll();
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 1 && (p[56] | p[57] << 8) == 0, "the global channel offered again, flags 0 as set");
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 2 && (p[56] | p[57] << 8) == 1, "the vGPU channel offered again");
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 3, "the vPCI bus offered again");
    CHECK(pending() == 0, "nothing more");
    ring_gpadl(2, 0xEA);
    CHECK(created(0xEA) == 0, "replug: a new vGPU ring GPADL");
    open_ch(2, 3, 0xEA, 0, 4);
    CHECK(open_result(2) == 0, "replug: the vGPU channel opens again");
    size_t k = log_ring_get(512, lb, sizeof lb);
    CHECK(k > 0 && strstr(lb, "RESCIND_CHANNELOFFER relid 3") && strstr(lb, "replug: offered again (global 1, vgpu 1, vpci 1)"),
          "gpup log holds the replug's lines");
    CHECK(log_ring_get(1, lb, sizeof lb) > 0 && strchr(lb, '\n') == lb + strlen(lb) - 1, "gpup log 1: one line");
    {   /* more lines asked than fit: the newest kept */
        char last[1100], small[600];
        log_ring_get(1, last, sizeof last);
        size_t ks = log_ring_get(512, small, sizeof small);
        CHECK(ks > 0 && ks < sizeof small && strstr(small, last) && small[ks - 1] == '\n', "gpup log 512 into a small buffer: the newest line in it");
        size_t kb = log_ring_get(512, lb, sizeof lb);
        CHECK(kb > 0 && kb >= strlen(last) && !strcmp(lb + kb - strlen(last), last), "gpup log 512: ends with the newest line");
    }
    CHECK(gpupv_ctl_get(lb, sizeof lb) > 0 && strstr(lb, "VSLOP_GPUP_GLOBAL_FLAGS=0"), "gpup get lists what was set");
    gpupv_ctl_set("GLOBAL_FLAGS", "", m, sizeof m);
    relid_msg(7, 2, 0, 12);
}

/* VSLOP_GPUP_DELAY_OFFER=replug: no GPU-PV offers until gpup replug,
 * and none again after the guest reconnects (a reboot) */
static void test_delay_offer(void)
{
    const uint8_t *p;
    char m[256];
    setenv("VSLOP_GPUP_DELAY_OFFER", "replug", 1);
    setup_bus();
    initiate(0x60000, 0, 0);
    drain_inbox();
    msg_type(3);
    CHECK(next_msg(NULL) == 4 && pending() == 0, "DELAY_OFFER=replug: REQUESTOFFERS answered with ALLOFFERS_DELIVERED alone");
    vmbus_poll();
    CHECK(pending() == 0, "nothing offered by the poll");
    CHECK(gpupv_ctl_replug(m, sizeof m), "gpup replug");
    vmbus_poll();
    CHECK(next_msg(&p) == 1 && le32(p + 184) == 1 && next_msg(&p) == 1 && le32(p + 184) == 2 && next_msg(&p) == 1 && le32(p + 184) == 3,
          "gpup replug offers global, vGPU, vPCI");
    initiate(0x60000, 0, 0);
    drain_inbox();
    msg_type(3);
    CHECK(next_msg(NULL) == 4 && pending() == 0, "after the guest reconnects: hidden again");
    unsetenv("VSLOP_GPUP_DELAY_OFFER");
    setup_bus();
}

/* route B (dev_gpupv_present.c): vslop's buffers and existing-heap allocations */
static unsigned fb_live, fstd_n;
static uint64_t fstd_size;
static void *fake_buf_alloc(uint64_t size) { void *p = aligned_alloc(4096, (size_t)size); if (p) { memset(p, 0, (size_t)size); fb_live++; } return p; }
static void fake_buf_free(void *mem, uint64_t size) { (void)size; if (mem) { free(mem); fb_live--; } }
static int32_t fake_alloc_std(uint32_t dev, void *mem, uint64_t size, uint32_t *alloc)
{
    if (dev != 0x888 || !mem || ((uintptr_t)mem & 0xFFF)) return (int32_t)0xC000000Du;
    fstd_n++; fstd_size = size; *alloc = 0x7000 + fstd_n;
    return 0;
}
static void test_present(uint8_t *b, uint8_t *r, uint32_t dv)
{
    uint32_t n, rl;
    char m[256];
    uint8_t q[40];
    /* 39: CDD's standard allocation driver data, vslop's own (CDD=on here) */
    memset(q, 0, sizeof q);
    p32(q, 1); p32(q + 16, 1024); p32(q + 20, 768); p32(q + 24, 21); p32(q + 36, 0);
    n = dxg_vgpu(b, 39, q, 40);
    CHECK(vg_call(b, n, 0x300, r, 2048, &rl) && rl == 40 && le32(r) == 0 && le32(r + 4) == 32 && le32(r + 8) == 0 && le32(r + 12) == 1024,
          "DDIGETSTANDARDALLOCATIONDRIVERDATA sizes 0: our sizes (32, 0), the primary's data back (40 bytes)");
    p32(q + 4, 32);
    n = dxg_vgpu(b, 39, q, 40);
    uint8_t desc[32];
    CHECK(vg_call(b, n, 0x301, r, 2048, &rl) && rl == 72 && le32(r) == 0 && le32(r + 4) == 32 && !memcmp(r + 36, "VSLPSTD1", 8) &&
          le32(r + 36 + 8) == 1 && le32(r + 36 + 24) == 4096, "39 with a 32-byte buffer: vslop's driver data, pitch 4096 (72 bytes)");
    memcpy(desc, r + 36, 32);
    p32(q + 4, 16);
    n = dxg_vgpu(b, 39, q, 40);
    CHECK(vg_call(b, n, 0x302, r, 2048, &rl) && rl == 8 && le32(r) == 0xC000000Du, "39 with a 16-byte buffer: refused (short: the guest fails it)");
    p32(q + 4, 0); p32(q + 16, 20000);
    n = dxg_vgpu(b, 39, q, 40);
    CHECK(vg_call(b, n, 0x303, r, 2048, &rl) && rl == 8 && le32(r) == 0xC000000Du, "39 20000 pixels wide: refused");
    memset(q, 0, sizeof q);
    p32(q, 3); p32(q + 16, 256); p32(q + 20, 8);
    n = dxg_vgpu(b, 39, q, 40);
    CHECK(vg_call(b, n, 0x304, r, 2048, &rl) && rl == 40 && le32(r) == 0 && le32(r + 20) == 1024, "39 staging 256x8: pitch 1024 in its data");
    p32(q + 4, 32);
    n = dxg_vgpu(b, 39, q, 40);
    vg_call(b, n, 0x305, r, 2048, &rl);
    uint8_t sdesc[32];
    memcpy(sdesc, r + 36, 32);
    gpupv_ctl_set("CDD", "", m, sizeof m);
    n = dxg_vgpu(b, 39, q, 40);
    CHECK(vg_call(b, n, 0x306, r, 2048, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "39 without CDD=on: refused");
    gpupv_ctl_set("CDD", "on", m, sizeof m);
    /* CREATEALLOCATION with that driver data: the primary, vslop's buffer behind an existing-heap allocation */
    uint8_t ca[52 + 32];
    memset(ca, 0, sizeof ca);
    p32(ca, dv); p32(ca + 16, 1); p32(ca + 20, 0x1); p32(ca + 44, 32); memcpy(ca + 52, desc, 32);
    unsigned fb0 = fb_live, fs0 = fstd_n;
    n = dxg_vgpu(b, 4, ca, sizeof ca);
    CHECK(vg_call(b, n, 0x310, r, 2048, &rl) && rl == 120 && le32(r + 4) != 0 && le32(r + 16) != 0 && le32(r + 20) == 32 && le32(r + 32) == 3145728 &&
          le32(r + 48) == 1024 && le32(r + 52) == 768 && le32(r + 56) == 21 && !memcmp(r + 88, "VSLPSTD1", 8) && fb_live == fb0 + 1 &&
          fstd_n == fs0 + 1 && fstd_size == 3145728, "CREATEALLOCATION of the shared primary: an emulated resource, 3 MB host buffer, size and description back");
    uint32_t pres = le32(r + 4), prim = le32(r + 16);
    uint64_t psz = 0;
    uint8_t *pbuf = gpupv_sysmem_host(prim, &psz);
    CHECK(pbuf && psz == 3145728 && gpupv_sysmem_is(prim), "the primary's host buffer");
    p32(ca + 52 + 24, 4000);
    n = dxg_vgpu(b, 4, ca, sizeof ca);
    CHECK(vg_call(b, n, 0x311, r, 2048, &rl) && rl == 8 && le32(r) == 0xC000000Du && fb_live == fb0 + 1, "driver data with another pitch: refused");
    /* the staging surface with the guest's pages */
    memcpy(ca + 52, sdesc, 32); p32(ca + 20, 0x20);
    n = dxg_vgpu(b, 4, ca, sizeof ca);
    CHECK(vg_call(b, n, 0x312, r, 2048, &rl) && rl == 120 && le32(r + 4) == 0 && le32(r + 32) == 8192, "the staging surface, existing system memory: 8192 bytes");
    uint32_t stg = le32(r + 16);
    uint8_t pat[8192];
    for (unsigned i = 0; i < sizeof pat; i++) pat[i] = (uint8_t)(i * 7 + 1);
    g_put(0x1F0000, pat, sizeof pat);
    uint8_t sp[16 + 24];
    memset(sp, 0, sizeof sp);
    p32(sp, dv); p32(sp + 4, stg); p32(sp + 8, 3); p32(sp + 16, 0x1F0); p32(sp + 24, 0x1F1); p32(sp + 32, 0x1F2);
    n = dxg_vgpu(b, 66, sp, sizeof sp);
    CHECK(vg_call(b, n, 0x313, r, 2048, &rl) && le32(r) == 0xC000000Du, "SETEXISTINGSYSMEMPAGES of 3 pages into 2: refused");
    p32(sp + 8, 2); p32(sp + 24, 0x300);
    n = dxg_vgpu(b, 66, sp, 32);
    CHECK(vg_call(b, n, 0x314, r, 2048, &rl) && le32(r) == 0xC000000Du, "a page outside guest RAM: refused");
    p32(sp + 24, 0x1F1); p32(sp + 4, prim);
    n = dxg_vgpu(b, 66, sp, 32);
    CHECK(vg_call(b, n, 0x315, r, 2048, &rl) && le32(r) == 0xC000000Du, "pages for an allocation without existing system memory: refused");
    p32(sp + 4, stg); p32(sp + 8, 1);
    n = dxg_vgpu(b, 66, sp, 24);
    uint8_t *sbuf = gpupv_sysmem_host(stg, NULL);
    CHECK(vg_call(b, n, 0x316, r, 2048, &rl) && le32(r) == 0 && sbuf && sbuf[0] == 0, "one page named: nothing copied yet");
    p32(sp + 12, 1); p32(sp + 16, 0x1F1);
    n = dxg_vgpu(b, 66, sp, 24);
    CHECK(vg_call(b, n, 0x317, r, 2048, &rl) && le32(r) == 0 && !memcmp(sbuf, pat, sizeof pat), "the second page: the guest's bytes in the host buffer");
    /* BLT from the primary to the staging surface: a CPU copy, then the guest's pages */
    for (unsigned i = 0; i < 64; i++) pbuf[4096 + i] = (uint8_t)(0xC0 + i);
    uint8_t bl[56];
    memset(bl, 0, sizeof bl);
    p32(bl + 8, prim); p32(bl + 12, stg);
    p32(bl + 16, 0); p32(bl + 20, 1); p32(bl + 24, 16); p32(bl + 28, 2);
    p32(bl + 32, 0); p32(bl + 36, 0); p32(bl + 40, 16); p32(bl + 44, 1);
    n = dxg_vgpu(b, 38, bl, sizeof bl);
    uint8_t gp[64];
    CHECK(vg_call(b, n, 0x318, r, 2048, &rl) && le32(r) == 0 && (g_get(0x1F0000, gp, 64), gp[0] == 0xC0 && gp[63] == 0xFF),
          "BLT primary row 1 -> staging row 0: in the guest's page");
    p32(bl + 44, 2);
    n = dxg_vgpu(b, 38, bl, sizeof bl);
    CHECK(vg_call(b, n, 0x319, r, 2048, &rl) && le32(r) == 0xC00000BBu, "BLT with a stretch: not supported");
    p32(bl + 44, 1); p32(bl + 40, 300);
    n = dxg_vgpu(b, 38, bl, sizeof bl);
    CHECK(vg_call(b, n, 0x31A, r, 2048, &rl) && le32(r) == 0xC00000BBu, "BLT past the staging surface: not supported");
    /* CDDSYNCGPUACCESS: host-newer bytes to the guest */
    gpupv_sysmem_mark(stg, GPVP_HOST_NEWER);
    sbuf[100] = 0x5A;
    uint8_t cs[8] = { 0 };
    p32(cs, stg); cs[4] = 1;
    n = dxg_vgpu(b, 47, cs, 8);
    uint8_t one;
    CHECK(vg_call(b, n, 0x320, r, 2048, &rl) && rl == 8 && le32(r) == 0 && (g_get(0x1F0000 + 100, &one, 1), one == 0x5A), "CDDSYNCGPUACCESS: the host's bytes in the guest's page");
    g_put(0x1F0000 + 200, "\x77", 1);
    gpupv_sysmem_before_gpu(dv);
    CHECK(sbuf[200] == 0x77, "before GPU work: the guest's write (access 1: guest newer) in the host buffer");
    p32(cs, 0x40400FC0u);
    n = dxg_vgpu(b, 47, cs, 8);
    CHECK(vg_call(b, n, 0x321, r, 2048, &rl) && le32(r) == 0xC000000Du, "CDDSYNCGPUACCESS of an allocation not ours: refused");
    n = dxg_vgpu(b, 37, NULL, 0);
    CHECK(vg_call(b, n, 0x322, r, 2048, &rl) && le32(r) == 0, "FLUSHHEAPTRANSITIONS: success");
    gpupv_ctl_set("FLUSHHEAP", "off", m, sizeof m);
    n = dxg_vgpu(b, 37, NULL, 0);
    CHECK(vg_call(b, n, 0x323, r, 2048, &rl) && le32(r) == 0xC00000BBu, "FLUSHHEAP=off: refused");
    gpupv_ctl_set("FLUSHHEAP", "", m, sizeof m);
    /* an existing heap as a standard allocation (D3DKMT_CREATESTANDARDALLOCATION in the resource's data) */
    uint8_t eh[52 + 24];
    memset(eh, 0, sizeof eh);
    p32(eh, dv); p32(eh + 12, 24); p32(eh + 16, 1); p32(eh + 20, 0x10020); p32(eh + 52, 1); p32(eh + 60, 8192);
    n = dxg_vgpu(b, 4, eh, sizeof eh);
    CHECK(vg_call(b, n, 0x324, r, 2048, &rl) && rl == 88 && le32(r + 32) == 8192 && fstd_size == 8192, "existing heap 8192 bytes: taken, its size back");
    p32(eh + 60, 8193);
    n = dxg_vgpu(b, 4, eh, sizeof eh);
    CHECK(vg_call(b, n, 0x325, r, 2048, &rl) && rl == 8 && le32(r) == 0xC000000Du, "existing heap of an unaligned size: refused");
    p32(eh + 60, 0x40000000u);
    n = dxg_vgpu(b, 4, eh, sizeof eh);
    CHECK(vg_call(b, n, 0x326, r, 2048, &rl) && rl == 8 && le32(r) == 0xC000000Du, "existing heap of 1 GB: refused");
    /* OPENRESOURCE: a share made here, new handles for the same host objects */
    uint8_t sh[52];
    memset(sh, 0, sizeof sh);
    p32(sh, dv); p32(sh + 16, 1); p32(sh + 20, 0x3);
    n = dxg_vgpu(b, 4, sh, sizeof sh);
    CHECK(vg_call(b, n, 0x330, r, 2048, &rl) && rl == 88 && le32(r + 8) == le32(r + 4) + 2, "CREATEALLOCATION create_shared: the global share back");
    uint32_t sres = le32(r + 4), gsh = le32(r + 8);
    uint8_t orq[20];
    memset(orq, 0, sizeof orq);
    p32(orq, dv); p32(orq + 8, gsh); p32(orq + 12, 1);
    n = dxg_vgpu(b, 32, orq, 20);
    CHECK(vg_call(b, n, 0x331, r, 2048, &rl) && rl == 16 && le32(r + 4) == 0 && le32(r) != 0 && le32(r + 8) != 0, "OPENRESOURCE: a resource and its allocation");
    uint32_t oal = le32(r + 8);
    p32(orq + 12, 2);
    n = dxg_vgpu(b, 32, orq, 20);
    CHECK(vg_call(b, n, 0x332, r, 2048, &rl) && rl == 8 && le32(r + 4) == 0xC000000Du, "OPENRESOURCE with the wrong count: refused");
    p32(orq + 12, 1); orq[4] = 1;
    n = dxg_vgpu(b, 32, orq, 20);
    CHECK(vg_call(b, n, 0x333, r, 2048, &rl) && le32(r + 4) == 0xC000000Du, "OPENRESOURCE of an NT handle: refused");
    orq[4] = 0; p32(orq + 8, pres + 2);
    n = dxg_vgpu(b, 32, orq, 20);
    CHECK(vg_call(b, n, 0x334, r, 2048, &rl) && le32(r + 4) == 0xC000000Du, "OPENRESOURCE of a resource not shared: refused");
    p32(cs, oal); cs[4] = 0;
    n = dxg_vgpu(b, 47, cs, 8);
    CHECK(vg_call(b, n, 0x335, r, 2048, &rl) && le32(r) == 0, "the opened allocation is ours");
    unsigned fr0 = fa_res;
    uint8_t da[16];
    memset(da, 0, sizeof da);
    p32(da, dv); p32(da + 4, sres);
    n = dxg_vgpu(b, 5, da, 16);
    CHECK(vg_call(b, n, 0x336, r, 2048, &rl) && le32(r) == 0 && fa_res == fr0 - 1, "the owner's resource destroyed: the host's once");
    n = dxg_vgpu(b, 47, cs, 8);
    CHECK(vg_call(b, n, 0x337, r, 2048, &rl) && le32(r) == 0xC000000Du, "the opened handles died with it");
    /* the primary's resource destroyed: its allocation and buffer go (after the host allocation) */
    unsigned fbl = fb_live;
    p32(da + 4, pres);
    n = dxg_vgpu(b, 5, da, 16);
    CHECK(vg_call(b, n, 0x338, r, 2048, &rl) && le32(r) == 0 && fb_live == fbl - 1 && !gpupv_sysmem_is(prim), "the emulated resource destroyed: the primary and its buffer");
}
static void test_vgpu(void)
{
    static uint8_t b[2048], r[2048];
    uint32_t rl = 0;
    initiate(0x60000, 0, 0);
    msg_type(3);
    drain_inbox();
    ring_gpadl(2, 0xE1);
    CHECK(created(0xE1) == 0, "vGPU ring GPADL");
    open_ch(2, 2, 0xE1, 0, 4);
    CHECK(open_result(2) == 0, "vGPU channel open");
    uint8_t oa[16] = { 0 };
    p32(oa, 0x2C); p32(oa + 4, 16); p64(oa + 8, 0x0000000100000002ull);
    uint32_t n = dxg_vgpu(b, 14, oa, 16);
    CHECK(n == 56 && vg_call(b, n, 0x71, r, sizeof r, &rl) && rl == 16 && le32(r) == 0x40000000u && le32(r + 4) == 0 &&
          le32(r + 8) == 44 && le32(r + 12) == 16, "OPENADAPTER (56 bytes, version 44): host handle, success, version 44, 16");
    {   /* gpup set ANSWER_14: OPENADAPTER's status chosen over the control port */
        char m[256];
        CHECK(gpupv_ctl_set("ANSWER_14", "C0000001", m, sizeof m) && strstr(m, "VSLOP_GPUP_ANSWER_14=C0000001"), "gpup set ANSWER_14");
        CHECK(vg_call(b, n, 0x75, r, sizeof r, &rl) && rl == 16 && le32(r) == 0x40000000u && le32(r + 4) == 0xC0000001u,
              "OPENADAPTER answered with the status set over the control port");
        CHECK(gpupv_ctl_set("VSLOP_GPUP_ANSWER_14", "", m, sizeof m), "gpup set KEY with no value removes it");
        CHECK(vg_call(b, n, 0x76, r, sizeof r, &rl) && le32(r + 4) == 0, "OPENADAPTER succeeds again");
        CHECK(!gpupv_ctl_set("PATH", "x", m, sizeof m) && !gpupv_ctl_set("ANSWER_", "1", m, sizeof m) &&
              !gpupv_ctl_set("ANSWER_1x", "1", m, sizeof m) && !gpupv_ctl_set("NAME", "a\tb", m, sizeof m),
              "gpup set refuses unknown keys and control characters");
    }
    n = dxg_vgpu(b, 36, NULL, 0);
    CHECK(vg_call(b, n, 0x72, r, sizeof r, &rl) && rl == 712 && le32(r) == 0 && le32(r + 16) == 0x5D5B0A1Cu && le32(r + 20) == 0x4C6F6F73u &&
          r[24] == 'v' && le32(r + 704) == 0x7032u && le32(r + 708) == 0,
          "GETINTERNALADAPTERINFO: 712 bytes; host adapter LUID = the instance GUID's start, vGPU LUID = config 0xD4's");
    {   /* phase 2: from the host adapter (a fake source here) */
        GpupHost h;
        memset(&h, 0, sizeof h);
        h.valid = 1; h.luid_lo = 0x1234; h.luid_hi = 0x0; h.device_types = 0x1; h.copy_mode = 2; h.ddi_version = 3100; h.flags = 0x40;
        static const char nm[] = "Fake GPU 9000";
        for (int i = 0; nm[i]; i++) h.desc[i] = (uint16_t)nm[i];
        h.desc[13] = 0x00E9;   /* a non-ASCII character goes through as UTF-16 */
        h.inst[0] = 'P'; h.inst[1] = 'C'; h.inst[2] = 'I';
        for (int i = 3; i < 260; i++) h.inst[i] = 'x';   /* unterminated: cut at 259 */
        h.vgpu_luid = 0x0000000700000099ull; h.if_version = 44; h.host_caps = 1; h.giai_pad = 88;
        gpupv_set_host(&h);
        CHECK(vpci_cfg64(192) == 0x0000000700000099ull && vpci_cfg64(200) == 0 && vpci_cfg64(212) == 0x0000000700000099ull && (uint32_t)vpci_cfg64(208) == 44 &&
              (uint32_t)vpci_cfg64(220) == 1, "config: instance GUID = the vGPU LUID, then zeros; vGPU LUID, version 44, host caps");
        n = dxg_vgpu(b, 36, NULL, 0);
        CHECK(vg_call(b, n, 0x7A, r, sizeof r, &rl) && rl == 800 && le32(r) == 1 && le32(r + 4) == 2 && le32(r + 8) == 3100 &&
              le32(r + 12) == 0x40 && le32(r + 16) == 0x1234 && le32(r + 20) == 0 && r[24] == 'F' && r[25] == 0 &&
              r[24 + 26] == 0xE9 && r[24 + 27] == 0 && r[184] == 'P' && r[184 + 2 * 258] == 'x' && r[184 + 2 * 259] == 0 &&
              le32(r + 704) == 0x99u && le32(r + 708) == 7 && r[799] == 0,
              "GETINTERNALADAPTERINFO from the host adapter: types, copy mode, DDI version, flags, LUID, UTF-16 strings, vGPU LUID, 88 zero bytes");
        gpupv_set_host(NULL);
    }
    uint8_t qa[8] = { 0 };
    p32(qa, 1); p32(qa + 4, 100);
    n = dxg_vgpu(b, 2, qa, 8);
    CHECK(vg_call(b, n, 0x73, r, sizeof r, &rl) && rl == 104 && le32(r) == 0xC00000BBu, "QUERYADAPTERINFO: not supported, status and 100 bytes");
    p32(qa + 4, 0xFFFFFFFFu);
    n = dxg_vgpu(b, 2, qa, 8);
    CHECK(vg_call(b, n, 0x74, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "QUERYADAPTERINFO asking 4 GB: the short refusal (8 bytes)");
    p32(qa + 4, 0);
    n = dxg_vgpu(b, 2, qa, 8);
    CHECK(vg_call(b, n, 0x75, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "QUERYADAPTERINFO for 0 bytes: the status alone");
    {   /* the types a real host answers (dev_gpupv.c QAI_OK) */
        uint8_t q[8 + 524];
        memset(q, 0, sizeof q);
        p32(q, 30); p32(q + 4, 4); p32(q + 8, 0xA2);
        n = dxg_vgpu(b, 2, q, 12);
        CHECK(vg_call(b, n, 0x77, r, sizeof r, &rl) && rl == 8 && le32(r) == 0 && le32(r + 4) == 1, "QAI PHYSICALADAPTERCOUNT (30): success, 1");
        p32(q, 30); p32(q + 4, 8);
        n = dxg_vgpu(b, 2, q, 16);
        CHECK(vg_call(b, n, 0x78, r, sizeof r, &rl) && rl == 16 && le32(r) == 0xC00000BBu, "QAI 30 with 8 bytes (not its size): refused (12 bytes, padded to 16)");
        p32(q, 1); p32(q + 4, 524); p32(q + 8, 0);
        n = dxg_vgpu(b, 2, q, 8 + 524);
        CHECK(vg_call(b, n, 0x79, r, sizeof r, &rl) && rl == 528 && le32(r) == 0xC000000Du && le32(r + 4) == 0,
              "QAI UMDRIVERNAME version 0: STATUS_INVALID_PARAMETER, the input echoed (as a real host)");
        p32(q, 31); p32(q + 4, 28); p32(q + 8, 5);
        n = dxg_vgpu(b, 2, q, 8 + 28);
        CHECK(vg_call(b, n, 0x7B, r, sizeof r, &rl) && rl == 32 && le32(r) == 0xC00000BBu, "QAI forwarded type without a host D3DKMT: not supported");
        GpupHost h;
        memset(&h, 0, sizeof h);
        h.valid = 1; h.qai = fake_qai; h.kmt_type = 0x31B;
        h.sync_create = fake_sync_create; h.sync_destroy = fake_sync_destroy; h.objects_reset = fake_objects_reset;
        h.device_create = fake_device_create; h.device_destroy = fake_device_destroy; h.stats = fake_stats;
        h.context_create = fake_context_create; h.context_destroy = fake_context_destroy;
        h.escape = fake_escape; h.map_va = fake_map_va; h.reserve_va = fake_reserve_va; h.free_va = fake_free_va;
        h.make_resident = fake_make_resident; h.evict = fake_evict; h.alloc_create = fake_alloc_create; h.alloc_destroy = fake_alloc_destroy;
        h.pq_create = fake_pq_create; h.pq_destroy = fake_pq_destroy; h.iospace_map = fake_iospace_map; h.iospace_unmap = fake_iospace_unmap;
        h.buf_alloc = fake_buf_alloc; h.buf_free = fake_buf_free; h.alloc_std = fake_alloc_std;
        h.iospace_map_rw = fake_iospace_map_rw; h.wait_start = fake_wait_start; h.wait_poll = fake_wait_poll; h.wait_end = fake_wait_end;
        h.host_pid = 0x1234; h.alloc_size = fake_alloc_size;
        h.submit = fake_submit; h.signal_gpu = fake_signal_gpu; h.wait_gpu = fake_wait_gpu; h.ctx_probe = fake_ctx_probe;
        h.signal_cpu = fake_signal_cpu; h.lock2 = fake_lock2; h.unlock2 = fake_unlock2; h.bounce_alloc = fake_bounce_alloc; h.bounce_free = fake_bounce_free;
        gpupv_set_host(&h);
        n = dxg_vgpu(b, 2, q, 8 + 28);
        CHECK(vg_call(b, n, 0x7C, r, sizeof r, &rl) && rl == 32 && le32(r) == 0 && fq_type == 31 && fq_size == 28 && fq_in0 == 0 &&
              r[4 + 4] == 0xA4 && r[4 + 27] == 0xA0 + 27,
              "QAI PHYSICALADAPTERDEVICEIDS: the host's D3DKMT, the guest's physical adapter index 5 made 0, the answer as long as asked");
        char qm[256];
        CHECK(gpupv_ctl_set("QAIPATCH_0", "31:4:DEADBEEF", qm, sizeof qm) && strstr(qm, "applied at once"), "gpup set QAIPATCH_0 (test only)");
        n = dxg_vgpu(b, 2, q, 8 + 28);
        CHECK(vg_call(b, n, 0x7C, r, sizeof r, &rl) && rl == 32 && le32(r) == 0 && r[4 + 4] == 0xDE && r[4 + 7] == 0xEF && r[4 + 8] == 0xA8,
              "QAIPATCH_0 31:4:DEADBEEF: the host's answer with 4 bytes written at +4");
        gpupv_ctl_set("QAIPATCH_0", "", qm, sizeof qm);
        p32(q, 1); p32(q + 4, 524); p32(q + 8, 3); memset(q + 12, 0x41, 64);
        n = dxg_vgpu(b, 2, q, 8 + 524);
        CHECK(vg_call(b, n, 0x7D, r, sizeof r, &rl) && rl == 528 && le32(r) == 0 && fq_type == 1 && fq_in0 == 3,
              "QAI UMDRIVERNAME version 3 (D3D12): the host's");
        p32(q, 1); p32(q + 4, 524); p32(q + 8, 2);
        fq_type = 0;
        n = dxg_vgpu(b, 2, q, 8 + 524);
        CHECK(vg_call(b, n, 0x5D, r, sizeof r, &rl) && rl == 528 && le32(r) == 0 && fq_type == 1 && fq_in0 == 2,
              "QAI UMDRIVERNAME version 2 (D3D11): the host's (a Windows guest's D3D11 needs it)");
        char um[160];
        gpupv_ctl_set("UMDNAMES", "off", um, sizeof um);
        fq_type = 0;
        n = dxg_vgpu(b, 2, q, 8 + 524);
        CHECK(vg_call(b, n, 0x5E, r, sizeof r, &rl) && rl == 528 && le32(r) == 0xC000000Du && fq_type == 0, "UMDNAMES=off: version 2 refused, the host not asked");
        gpupv_ctl_set("UMDNAMES", "", um, sizeof um);
        p32(q + 8, 4);
        n = dxg_vgpu(b, 2, q, 8 + 524);
        CHECK(vg_call(b, n, 0x5F, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fq_type == 0, "QAI UMDRIVERNAME version 4: refused");
        p32(q, 48); p32(q + 4, 552);
        n = dxg_vgpu(b, 2, q, 8 + 552 > sizeof q ? 8 + 524 : 8 + 552);
        CHECK(vg_call(b, n, 0x7E, r, sizeof r, &rl) && rl == 560 && le32(r) == 0xC00000BBu, "QAI QUERYREGISTRY without all its bytes: refused");
        {   /* QUERYREGISTRY with room for the value (test52: 1072 bytes, DRIVERIMAGEPATH) */
            static uint8_t qr[8 + 1072];
            memset(qr, 0x41, sizeof qr);   /* a name with no end, outputs filled by the guest */
            p32(qr, 48); p32(qr + 4, 1072); p32(qr + 8, 3); p32(qr + 8 + 532, 7);
            n = dxg_vgpu(b, 2, qr, sizeof qr);
            CHECK(vg_call(b, n, 0x6A, r, sizeof r, &rl) && rl == 1080 && le32(r) == 0 && fq_type == 48 && fq_size == 1072 && fq_in0 == 3 &&
                  fq_pidx == 0 && fq_nameend == 0 && fq_out == 0 && r[4 + 1071] == (uint8_t)(0xA0 + 1071),
                  "QUERYREGISTRY 1072 bytes (1076, padded to 1080): the host's D3DKMT; physical adapter 0, the name ended, the outputs cleared");
            p32(qr + 8, 9);
            fq_type = 0;
            n = dxg_vgpu(b, 2, qr, sizeof qr);
            CHECK(vg_call(b, n, 0x6B, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fq_type == 0, "QUERYREGISTRY query type 9: refused, the host not asked");
            gpupv_set_host(NULL);
            p32(qr + 8, 2);
            n = dxg_vgpu(b, 2, qr, sizeof qr);
            CHECK(vg_call(b, n, 0x6C, r, sizeof r, &rl) && le32(r) == 0xC0000034u, "QUERYREGISTRY without a host D3DKMT: not found");
            gpupv_set_host(&h);
        }
        {   /* DDIQUERYADAPTERINFO (3) as test54's guest sent it: type, 0, output size, 0, that many zeros */
            static uint8_t dq[16 + 592];
            char m[256];
            memset(dq, 0, sizeof dq);
            p32(dq, 1); p32(dq + 8, 592);
            n = dxg_vgpu(b, 3, dq, sizeof dq);
            CHECK(vg_call(b, n, 0x60, r, sizeof r, &rl) && rl == 592 && le32(r) == 0xFFFFFFFFu && le32(r + 4) == 0xFFFFu &&
                  le32(r + 64) == 0x1D && le32(r + 68) == 0x460 && le32(r + 76) == 3 && le32(r + 92) == 100 &&
                  le32(r + 96) == 100 && r[102] == 1 && r[160] == 0 && le32(r + 336) == 0x3000 && r[591] == 0,
                  "DDIQUERYADAPTERINFO type 1: the output alone, 592 bytes (as the guest's sender takes it); DXGK_DRIVERCAPS built");
            CHECK(gpupv_ctl_set("DDIQAI_1", "1", m, sizeof m) && vg_call(b, n, 0x5F, r, sizeof r, &rl) && rl == 592 && le32(r) == 0 && le32(r + 68) == 0,
                  "DDIQAI_1=1: zeros");
            gpupv_ctl_set("DDIQAI_1", "", m, sizeof m);
            CHECK(gpupv_ctl_set("DDIQAI_STATUS", "1", m, sizeof m) && vg_call(b, n, 0x5E, r, sizeof r, &rl) && rl == 592 &&
                  le32(r) == 0 && le32(r + 4) == 0xFFFFFFFFu && le32(r + 4 + 64) == 0x1D, "DDIQAI_STATUS=1: the status first");
            CHECK(gpupv_ctl_set("DDIQAI_LEN", "600", m, sizeof m) && vg_call(b, n, 0x5D, r, sizeof r, &rl) && rl == 600 && r[599] == 0,
                  "DDIQAI_LEN=600: that many bytes");
            CHECK(gpupv_ctl_set("REPLY_LEN_3", "16", m, sizeof m) && vg_call(b, n, 0x5C, r, sizeof r, &rl) && rl == 16,
                  "REPLY_LEN_3=16: the completion cut to 16 bytes");
            gpupv_ctl_set("DDIQAI_STATUS", "", m, sizeof m); gpupv_ctl_set("DDIQAI_LEN", "", m, sizeof m); gpupv_ctl_set("REPLY_LEN_3", "", m, sizeof m);
            CHECK(gpupv_ctl_set("DDIPATCH_0", "1:10:A1B2", m, sizeof m) && gpupv_ctl_set("DDIPATCH_1", "1:24A:FFFF", m, sizeof m) &&
                  gpupv_ctl_set("DDIPATCH_2", "2:0:11", m, sizeof m), "gpup set DDIPATCH_n");
            CHECK(vg_call(b, n, 0x61, r, sizeof r, &rl) && r[0x10] == 0xA1 && r[0x11] == 0xB2 && r[0x12] == 0 &&
                  r[0x24A] == 0xFF && r[0x24B] == 0xFF && rl == 592,
                  "DDIPATCH: the bytes at their offsets, the reply still 592 bytes");
            p32(dq, 2);
            n = dxg_vgpu(b, 3, dq, sizeof dq);
            CHECK(vg_call(b, n, 0x62, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "DDIQUERYADAPTERINFO type 2: refused by default (8 bytes: short, the guest fails it)");
            p32(dq, 0); p32(dq + 4, 4); dq[12] = 0x5A;   /* the input: its size at +4, its bytes at +12 */
            n = dxg_vgpu(b, 3, dq, sizeof dq);
            fq_type = 99;
            CHECK(vg_call(b, n, 0x63, r, sizeof r, &rl) && le32(r) == 0xC00000BBu && fq_type == 99, "type 0 (UMDRIVERPRIVATE): refused, the host not asked, by default");
            gpupv_ctl_set("DDIQAI_0", "2", m, sizeof m);
            CHECK(vg_call(b, n, 0x64, r, sizeof r, &rl) && rl == 592 && le32(r) == 0x5A && fq_type == 0 && fq_size == 592 && fq_in0 == 0x5A,
                  "DDIQAI_0=2: the guest's bytes to the host's UMDRIVERPRIVATE");
            p32(dq + 8, 593);
            n = dxg_vgpu(b, 3, dq, sizeof dq);
            CHECK(vg_call(b, n, 0x65, r, sizeof r, &rl) && le32(r) == 0xC00000BBu, "an output size past the packet: refused");
            for (int i = 0; i < 3; i++) { char k[16]; snprintf(k, sizeof k, "DDIPATCH_%d", i); gpupv_ctl_set(k, "", m, sizeof m); }
            gpupv_ctl_set("DDIQAI_0", "", m, sizeof m);
            /* the GPU MMU as the guest's dxgkrnl and dxgmms2 check it (47 VA bits from the host: a 8-bit root, 3 levels of 9) */
            memset(dq, 0, sizeof dq);
            p32(dq, 13); p32(dq + 4, 4); p32(dq + 8, 24);
            n = dxg_vgpu(b, 3, dq, 16 + 4 + 24);
            CHECK(vg_call(b, n, 0x66, r, sizeof r, &rl) && rl == 24 && le32(r) == 0 && le32(r + 4) == 0 && le32(r + 8) == 47 &&
                  le32(r + 16) == 4 && le32(r + 20) == 0, "DDIQUERYADAPTERINFO 13 GPUMMUCAPS: built, the host's 47 VA bits, 4 levels");
            CHECK(gpupv_ctl_set("DDIPATCH_3", "13:C:00100000", m, sizeof m) && vg_call(b, n, 0x67, r, sizeof r, &rl) && rl == 24 &&
                  le32(r + 12) == 0x1000 && le32(r + 8) == 47, "DDIPATCH on a built answer, a hex offset with a letter (13:C:...)");
            gpupv_ctl_set("DDIPATCH_3", "", m, sizeof m);
            p32(dq + 12, 1);
            n = dxg_vgpu(b, 3, dq, 16 + 4 + 24);
            CHECK(vg_call(b, n, 0x68, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "GPUMMUCAPS of physical adapter 1: refused");
            unsigned sum = 0, ok14 = 1;
            for (unsigned lv = 0; lv < 4; lv++) {
                p32(dq, 14); p32(dq + 4, 4); p32(dq + 8, 20); p32(dq + 12, lv);
                n = dxg_vgpu(b, 3, dq, 16 + 4 + 24);
                if (!vg_call(b, n, 0x70 + lv, r, sizeof r, &rl) || rl != 24 ||   /* 20, padded to 8 */
                    le32(r + 12) != 4096 || le32(r + 16) != 4096 || le32(r + 4) || le32(r + 8))
                    ok14 = 0;
                if (lv == 0 && le32(r) != 8) ok14 = 0;
                sum += le32(r);
            }
            CHECK(ok14 && sum == 47 - 12, "DDIQUERYADAPTERINFO 14: 4 levels, root 8 bits, the bits add up to VA - 12, 4 KB tables");
            p32(dq + 12, 4);
            n = dxg_vgpu(b, 3, dq, 16 + 4 + 24);
            CHECK(vg_call(b, n, 0x74, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "PAGETABLELEVELDESC level 4 of 4: refused");
            p32(dq, 15); p32(dq + 8, 32); p32(dq + 12, 0);
            n = dxg_vgpu(b, 3, dq, 16 + 4 + 32);
            CHECK(vg_call(b, n, 0x75, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "15 PHYSICALADAPTERCAPS: refused by default (the guest falls back to DRIVERCAPS)");
            CHECK(gpupv_ctl_set("DDIQAI_15", "4", m, sizeof m) && vg_call(b, n, 0x76, r, sizeof r, &rl) && rl == 32 && r[0] == 3 && r[1] == 0 &&
                  le32(r + 16) == 0, "DDIQAI_15=4: built, the host's 3 nodes");
            gpupv_ctl_set("DDIQAI_15", "", m, sizeof m);
            /* DDIGETNODEMETADATA (vGPU 44): 80 bytes, DXGK_NODEMETADATA then the status at +76 */
            uint8_t nq[4];
            p32(nq, 1);
            n = dxg_vgpu(b, 44, nq, 4);
            CHECK(vg_call(b, n, 0x77, r, sizeof r, &rl) && rl == 80 && le32(r) == 6 && le32(r + 68) == 0 && r[72] == 1 && r[73] == 0 &&
                  le32(r + 76) == 0, "DDIGETNODEMETADATA node 1: the host's copy engine, flags cleared, GpuMmu on, IoMmu off, status at +76");
            p32(nq, 3);
            n = dxg_vgpu(b, 44, nq, 4);
            CHECK(vg_call(b, n, 0x78, r, sizeof r, &rl) && rl == 80 && le32(r + 76) == 0xC000000Du, "DDIGETNODEMETADATA node 3 of 3: STATUS_INVALID_PARAMETER");
            p32(nq, 0x10000);
            n = dxg_vgpu(b, 44, nq, 4);
            CHECK(vg_call(b, n, 0x79, r, sizeof r, &rl) && rl == 80 && le32(r + 76) == 0xC000000Du, "DDIGETNODEMETADATA on physical adapter 1: refused");
            /* CREATESYNCOBJECT (vGPU 8) as test60's guest sent it: device 0, a shared fence, client hint 11 */
            uint8_t so[100];
            memset(so, 0, sizeof so);
            p32(so + 8, 3); p32(so + 12, 1); p32(so + 80, 0x40000102); p32(so + 96, 11);
            n = dxg_vgpu(b, 8, so, sizeof so);
            CHECK(vg_call(b, n, 0x80, r, sizeof r, &rl) && rl == 32 && le32(r) == 0x40400000u && le32(r + 4) == 0x40400002u &&
                  le32(r + 8) == 0 && le32(r + 16) == 0 && fs_live == 1 && fs_flags == 0,
                  "CREATESYNCOBJECT shared fence: our handle and global handle (32 bytes), a host fence behind it, not shared on the host");
            CHECK(vg_call(b, n, 0x81, r, sizeof r, &rl) && rl == 32 && le32(r) == 0x40400040u && fs_live == 2, "a second: the next handle");
            p32(so + 8, 5);
            n = dxg_vgpu(b, 8, so, sizeof so);
            CHECK(vg_call(b, n, 0x82, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "a monitored fence without a device: refused (8 bytes, the guest fails it)");
            p32(so + 8, 3); p32(so + 12, 0x100);
            n = dxg_vgpu(b, 8, so, sizeof so);
            CHECK(vg_call(b, n, 0x83, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "flags past bit 7: refused");
            p32(so + 12, 1); p32(so, 0x1234);
            n = dxg_vgpu(b, 8, so, sizeof so);
            CHECK(vg_call(b, n, 0x84, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "on a device that is not ours: refused");
            p32(so, 0);
            n = dxg_vgpu(b, 8, so, 60);
            CHECK(vg_call(b, n, 0x85, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "a short request: refused");
            /* OPENSYNCOBJECT (global 1002): +0 device, +4 the global handle, +8 affinity, +12 flags (test75: 0x83) */
            uint8_t osy[16];
            memset(osy, 0, sizeof osy);
            p32(osy + 4, 0x40400002u); p32(osy + 12, 0x83);
            n = dxg_vgpu(b, 1002, osy, 16);
            CHECK(vg_call(b, n, 0xF0, r, sizeof r, &rl) && rl == 24 && le32(r) == 0x40400080u && le32(r + 4) == 0 && fs_live == 2,
                  "OPENSYNCOBJECT by the global handle: a new handle, success at +4, the host fence shared (none made)");
            p32(osy + 4, 0x40400000u);
            n = dxg_vgpu(b, 1002, osy, 16);
            CHECK(vg_call(b, n, 0xF2, r, sizeof r, &rl) && rl == 24 && le32(r) == 0 && le32(r + 4) == 0xC000000Du, "OPENSYNCOBJECT by a local handle: refused");
            p32(osy + 4, 0x40400082u);
            n = dxg_vgpu(b, 1002, osy, 16);
            CHECK(vg_call(b, n, 0xF3, r, sizeof r, &rl) && rl == 24 && le32(r) == 0 && le32(r + 4) == 0xC000000Du, "OPENSYNCOBJECT of an opened one: refused");
            p32(osy + 4, 0x40400002u); p32(osy + 12, 0x100);
            n = dxg_vgpu(b, 1002, osy, 16);
            CHECK(vg_call(b, n, 0xF4, r, sizeof r, &rl) && rl == 24 && le32(r + 4) == 0xC000000Du, "OPENSYNCOBJECT flags past bit 7: refused");
            n = dxg_vgpu(b, 1002, osy, 8);
            CHECK(vg_call(b, n, 0xF5, r, sizeof r, &rl) && rl == 24 && le32(r + 4) == 0xC000000Du, "OPENSYNCOBJECT short: refused");
            uint8_t ds[4];
            p32(ds, 0x40400080u);   /* the opened one: the host fence stays */
            n = dxg_vgpu(b, 1003, ds, 4);
            g_send(&g2h, VMB_PKT_INBAND, 0, 0xF6, b, n);
            vmbus_hc_signal_event(0, 0x10002u);
            CHECK(fs_live == 2, "DESTROYSYNCOBJECT of an opened one: the shared host fence not destroyed");
            p32(ds, 0x40400002u);   /* by the global handle, no completion asked */
            n = dxg_vgpu(b, 1003, ds, 4);
            g_send(&g2h, VMB_PKT_INBAND, 0, 0x86, b, n);
            vmbus_hc_signal_event(0, 0x10002u);
            CHECK(fs_live == 1, "DESTROYSYNCOBJECT (1003, async): the host fence destroyed");
            p32(ds, 0x40400041u);
            n = dxg_vgpu(b, 1003, ds, 4);
            g_send(&g2h, VMB_PKT_INBAND, 0, 0x87, b, n);
            vmbus_hc_signal_event(0, 0x10002u);
            CHECK(fs_live == 1, "DESTROYSYNCOBJECT of a handle that is not ours: ignored");
            n = dxg_vgpu(b, 1003, ds, 4);
            CHECK(vg_call(b, n, 0x8B, r, sizeof r, &rl) && rl == 8 && le32(r) == 0 && fs_live == 1, "DESTROYSYNCOBJECT with a completion asked (test71): an NTSTATUS");
            n = dxg_vgpu(b, 8, so, sizeof so);
            CHECK(vg_call(b, n, 0x88, r, sizeof r, &rl) && rl == 32 && le32(r) == 0x40400000u, "the freed slot used again");
            CHECK(gpupv_ctl_set("SYNC", "off", m, sizeof m) && vg_call(b, n, 0x89, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu,
                  "SYNC=off: refused");
            gpupv_ctl_set("SYNC", "", m, sizeof m);
            /* CREATEDEVICE backed by a host device; a fence on it goes on that device */
            uint8_t cd2[8] = { 0 };
            p32(cd2, 0xF);
            n = dxg_vgpu(b, 0, cd2, 8);
            CHECK(vg_call(b, n, 0x8B, r, sizeof r, &rl) && rl == 8 && le32(r) != 0 && fd_live == 1 && fd_flags == 7,
                  "CREATEDEVICE: a host device behind it, the GDI flag not passed to the host");
            uint32_t dv = le32(r);
            p32(so, dv); p32(so + 12, 0);
            n = dxg_vgpu(b, 8, so, sizeof so);
            CHECK(vg_call(b, n, 0x8C, r, sizeof r, &rl) && rl == 32 && fs_dev == 0x888, "a fence on it: made on its host device");
            p32(so, 0);
            /* CREATECONTEXTVIRTUAL (6): the command comes back, the context at +0 */
            uint8_t cx[32 + 8];
            memset(cx, 0, sizeof cx);
            p32(cx + 4, dv); p32(cx + 8, 1); p32(cx + 12, 1); p32(cx + 16, 0x4); p32(cx + 20, 2); p32(cx + 24, 8); cx[28] = 0x11;
            n = dxg_vgpu(b, 6, cx, 36);
            CHECK(vg_call(b, n, 0x95, r, sizeof r, &rl) && rl == 64 && le32(r + 16) == 6 && le32(r + 24) != 0 && le32(r + 28) == dv &&
                  r[24 + 28] == 0xD7 && fc_live == 1 && fc_dev == 0x888 && fc_node == 1 && fc_flags == 0 && fc_plen == 8,
                  "CREATECONTEXTVIRTUAL: a host context on the host device, no GPU-timeout flag, the driver's private data back");
            uint32_t ctx = le32(r + 24);
            p32(cx + 8, 7);
            n = dxg_vgpu(b, 6, cx, 36);
            CHECK(vg_call(b, n, 0x96, r, sizeof r, &rl) && rl == 64 && le32(r + 24) == 0 && fc_live == 1, "CREATECONTEXTVIRTUAL node 7 of 3: a null context");
            p32(cx + 8, 0); p32(cx + 24, 0x7FFFFFFFu);
            n = dxg_vgpu(b, 6, cx, 36);
            CHECK(vg_call(b, n, 0x97, r, sizeof r, &rl) && le32(r + 24) == 0 && fc_live == 1, "CREATECONTEXTVIRTUAL private data past the packet: a null context");
            uint8_t dc[4];
            p32(dc, ctx);
            n = dxg_vgpu(b, 7, dc, 4);
            CHECK(vg_call(b, n, 0x98, r, sizeof r, &rl) && le32(r) == 0 && fc_live == 0, "DESTROYCONTEXT: the host context goes");
            n = dxg_vgpu(b, 7, dc, 4);
            CHECK(vg_call(b, n, 0x99, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "DESTROYCONTEXT twice: refused");
            p32(cx + 24, 0);
            n = dxg_vgpu(b, 6, cx, 32);
            CHECK(vg_call(b, n, 0x9A, r, sizeof r, &rl) && le32(r + 24) != 0 && fc_live == 1, "another context, left for CLOSEADAPTER");
            uint32_t ctx2 = le32(r + 24);
            /* SETCONTEXTSCHEDULINGPRIORITY (33), test75's: +0 context, +4 priority 1, +8 in process */
            uint8_t sp[12];
            memset(sp, 0, sizeof sp);
            p32(sp, ctx2); p32(sp + 4, 1); sp[8] = 1;
            n = dxg_vgpu(b, 33, sp, 12);
            CHECK(vg_call(b, n, 0xF8, r, sizeof r, &rl) && le32(r) == 0, "SETCONTEXTSCHEDULINGPRIORITY on our context: success (not given to the host)");
            p32(sp, 0x1234);
            n = dxg_vgpu(b, 33, sp, 12);
            CHECK(vg_call(b, n, 0xF9, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "SETCONTEXTSCHEDULINGPRIORITY on a context not ours: refused");
            /* CREATEPAGINGQUEUE (9): a host queue, its fence page in the IoSpace window (test_traffic's: 0x4000000000) */
            char cm[256];
            uint8_t pq[32];
            memset(pq, 0, sizeof pq);
            p32(pq, dv);
            n = dxg_vgpu(b, 9, pq, 32);
            CHECK(vg_call(b, n, 0xA2, r, sizeof r, &rl) && rl == 24 && le32(r) != 0 && le32(r + 4) != 0 && le32(r + 8) == 0 && le32(r + 12) == 0x40 &&
                  le32(r + 16) == 8 && fp_live == 1 && fi_live == 1 && fi_gpa == 0x4000000000ull && fi_host == 0x7000000u,
                  "CREATEPAGINGQUEUE: queue, sync object, its fence page at the window's first slot, offset 8");
            uint32_t pqh = le32(r);
            /* a monitored fence: its page is the queue's (mapped once) */
            uint8_t mf[100];
            memset(mf, 0, sizeof mf);
            p32(mf, dv); p32(mf + 8, 5); p32(mf + 16, 9); p32(mf + 40, 1);
            n = dxg_vgpu(b, 8, mf, sizeof mf);
            CHECK(vg_call(b, n, 0xA3, r, sizeof r, &rl) && rl == 32 && le32(r) != 0 && le32(r + 8) == 0xABC000u && le32(r + 16) == 0 &&
                  le32(r + 20) == 0x40 && le32(r + 24) == 0x123 && fi_maps == 1 && fi_live == 1 && fs_initial == 9 && fs_aff == 1,
                  "CREATESYNCOBJECT monitored fence: the host's GPU VA, the same IoSpace page (mapped once), offset 0x123");
            uint8_t dpq[4];
            p32(dpq, pqh);
            n = dxg_vgpu(b, 10, dpq, 4);
            CHECK(vg_call(b, n, 0xA4, r, sizeof r, &rl) && le32(r) == 0 && fp_live == 0 && fi_live == 1, "DESTROYPAGINGQUEUE: the host queue goes, the page stays for the fence");
            p32(pq + 4, 5);
            n = dxg_vgpu(b, 9, pq, 32);
            CHECK(vg_call(b, n, 0xA5, r, sizeof r, &rl) && rl == 24 && le32(r + 4) == 0 && fp_live == 0, "CREATEPAGINGQUEUE priority 5: refused");
            {   /* test77: the guest destroys a device, then its paging queue (gone with the device) */
                n = dxg_vgpu(b, 0, cd2, 8);
                CHECK(vg_call(b, n, 0xFD, r, sizeof r, &rl) && rl == 8 && le32(r) != 0, "a second device with a host device");
                uint32_t dv3 = le32(r);
                uint8_t pq3[32];
                memset(pq3, 0, sizeof pq3);
                p32(pq3, dv3);
                n = dxg_vgpu(b, 9, pq3, 32);
                CHECK(vg_call(b, n, 0xFA, r, sizeof r, &rl) && rl == 24 && le32(r) != 0, "CREATEPAGINGQUEUE on it");
                uint32_t pq3h = le32(r);
                uint8_t dd3[4];
                p32(dd3, dv3);
                n = dxg_vgpu(b, 1, dd3, 4);
                CHECK(vg_call(b, n, 0xFE, r, sizeof r, &rl) && le32(r) == 0, "DESTROYDEVICE: its paging queue goes with it");
                p32(dd3, pq3h);
                n = dxg_vgpu(b, 10, dd3, 4);
                CHECK(vg_call(b, n, 0xFB, r, sizeof r, &rl) && le32(r) == 0, "DESTROYPAGINGQUEUE after its device (test77): success, it went with the device");
                CHECK(vg_call(b, n, 0xFC, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "DESTROYPAGINGQUEUE of it again: refused");
            }
            p32(pq + 4, 0);
            gpupv_ctl_set("IOSPACE", "off", cm, sizeof cm);
            n = dxg_vgpu(b, 9, pq, 32);
            CHECK(vg_call(b, n, 0xA6, r, sizeof r, &rl) && rl == 24 && le32(r + 4) == 0 && fp_live == 0 && fi_live == 1,
                  "IOSPACE=off: CREATEPAGINGQUEUE refused, the host queue undone");
            gpupv_ctl_set("IOSPACE", "", cm, sizeof cm);
            fi_fail = 1; fs_cva = 0x7100010u;
            n = dxg_vgpu(b, 8, mf, sizeof mf);
            unsigned fsl = fs_live;
            CHECK(vg_call(b, n, 0xA7, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000009Au && fs_live == fsl,
                  "a monitored fence whose page does not map: refused, the host fence undone");
            fi_fail = 0; fs_cva = 0x7000123u;
            /* CREATEALLOCATION (4): a resource with two allocations */
            {
                static uint8_t ca[40 + 24 + 4 + 4 + 12];
                memset(ca, 0, sizeof ca);
                p32(ca, dv); p32(ca + 8, 4); p32(ca + 12, 4); p32(ca + 16, 2); p32(ca + 20, 0x1);
                p32(ca + 40 + 4, 8); p32(ca + 52 + 4, 4);
                uint8_t *d = ca + 64;
                memset(d, 0xA1, 4); memset(d + 4, 0xB2, 4); memset(d + 8, 0xC3, 8); memset(d + 16, 0xD4, 4);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB0, r, sizeof r, &rl) && rl == 176 && le32(r) == 1 && le32(r + 4) != 0 && le32(r + 16) != 0 && le32(r + 20) == 8 &&
                      le32(r + 88) != 0 && le32(r + 92) == 4 && r[160] == 0xC3 && r[168] == 0xD4 && fa_count == 2 && fa_rt == 4 && fa_rp == 4 &&
                      fa_p0 == 0xC3 && fa_res == 1 && fa_allocs == 2,
                      "CREATEALLOCATION: a host resource and two allocations, our handles, the driver data back (176 bytes)");
                CHECK(le32(r + 16 + 16) == 0x4000 && le32(r + 16 + 20) == 0 && le32(r + 88 + 16) == 0x4000,
                      "CREATEALLOCATION: each allocation's size as the host's lock shows it (test73: the guest maps LOCK2 with it)");
                uint32_t rh = le32(r + 4), a0 = le32(r + 16);
                gpupv_ctl_set("ALLOCPRIVATE", "off", cm, sizeof cm);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB1, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu && fa_allocs == 2, "ALLOCPRIVATE=off: driver data refused");
                gpupv_ctl_set("ALLOCPRIVATE", "", cm, sizeof cm);
                p32(ca + 20, 0x21);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB2, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "existing system memory: refused");
                p32(ca + 20, 0x1); p32(ca + 40, 1);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB3, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "a primary allocation: refused");
                p32(ca + 40, 0); p32(ca + 16, 300);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB4, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "300 allocations: refused");
                p32(ca + 16, 2); p32(ca + 52 + 4, 4000);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB5, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "driver data past the packet: refused");
                uint8_t da[20];
                memset(da, 0, sizeof da);
                p32(da, dv); p32(da + 4, rh); p32(da + 8, 1); p32(da + 16, a0);
                n = dxg_vgpu(b, 5, da, 20);
                CHECK(vg_call(b, n, 0xB6, r, sizeof r, &rl) && le32(r) == 0 && fa_single == 1 && fa_lastres == 0x5000, "DESTROYALLOCATION: one, the host's with its resource");
                p32(da + 8, 0);
                n = dxg_vgpu(b, 5, da, 16);
                CHECK(vg_call(b, n, 0xB7, r, sizeof r, &rl) && le32(r) == 0 && fa_res == 0 && fa_single == 1, "DESTROYALLOCATION of the resource: it and its other allocation");
                p32(ca + 52 + 4, 4);
                n = dxg_vgpu(b, 4, ca, sizeof ca);
                CHECK(vg_call(b, n, 0xB8, r, sizeof r, &rl) && rl == 176 && fa_res == 1, "another, left for CLOSEADAPTER");
                uint32_t al = le32(r + 16);
                /* GPU VA and residency on a paging queue */
                uint8_t q2[32];
                memset(q2, 0, sizeof q2);
                p32(q2, dv);
                n = dxg_vgpu(b, 9, q2, 32);
                vg_call(b, n, 0xB9, r, sizeof r, &rl);
                uint32_t q2h = le32(r), q2s = le32(r + 4);
                uint8_t mv[112];
                memset(mv, 0, sizeof mv);
                p32(mv, q2h); p32(mv + 32, al); p32(mv + 48, 16); p32(mv + 56, 1); p32(mv + 104, dv);
                n = dxg_vgpu(b, 17, mv, sizeof mv);
                CHECK(vg_call(b, n, 0xBA, r, sizeof r, &rl) && rl == 24 && le32(r + 4) == 1 && le32(r + 8) == 7 && le32(r + 16) == 0x103 &&
                      fv_alloc == 0x6000 && fv_size == 16 && fv_live == 1,
                      "MAPGPUVIRTUALADDRESS: the host's address and paging fence, STATUS_PENDING passed on, the host allocation");
                p32(mv + 32, 0x40400FC0u);
                n = dxg_vgpu(b, 17, mv, sizeof mv);
                CHECK(vg_call(b, n, 0xBB, r, sizeof r, &rl) && rl == 24 && le32(r + 16) == 0xC000000Du && fv_live == 1, "MAPGPUVIRTUALADDRESS of an allocation not ours: refused");
                p32(mv + 32, al);
                uint8_t rv[56];
                memset(rv, 0, sizeof rv);
                p32(rv, 0x40000000u); p32(rv + 32, 0x10000);
                n = dxg_vgpu(b, 18, rv, sizeof rv);
                CHECK(vg_call(b, n, 0xBC, r, sizeof r, &rl) && rl == 16 && le32(r + 4) == 2 && fv_live == 2, "RESERVEGPUVIRTUALADDRESS: the host's range (16 bytes)");
                p32(rv + 32, 0x10001);
                n = dxg_vgpu(b, 18, rv, sizeof rv);
                CHECK(vg_call(b, n, 0xBD, r, sizeof r, &rl) && rl == 8, "RESERVEGPUVIRTUALADDRESS of an unaligned size: refused (8 bytes)");
                uint8_t fv[24];
                memset(fv, 0, sizeof fv);
                p32(fv, 0x40000000u); p32(fv + 12, 2); p32(fv + 16, 0x10000);
                n = dxg_vgpu(b, 16, fv, sizeof fv);
                CHECK(vg_call(b, n, 0xBE, r, sizeof r, &rl) && le32(r) == 0 && fv_live == 1, "FREEGPUVIRTUALADDRESS of the reserved range: freed");
                n = dxg_vgpu(b, 16, fv, sizeof fv);
                CHECK(vg_call(b, n, 0xBF, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fv_live == 1, "FREEGPUVIRTUALADDRESS again: not ours any more, refused");
                uint8_t mr[20];
                memset(mr, 0, sizeof mr);
                p32(mr, dv); p32(mr + 4, q2h); p32(mr + 12, 1); p32(mr + 16, al);
                n = dxg_vgpu(b, 11, mr, sizeof mr);
                CHECK(vg_call(b, n, 0xC6, r, sizeof r, &rl) && rl == 24 && le32(r) == 9 && le32(r + 16) == 0x103 && fm_count == 1 && fm_first == 0x6000,
                      "MAKERESIDENT: the host's paging fence, the host allocation");
                p32(mr, 0); p32(mr + 8, 1);
                n = dxg_vgpu(b, 11, mr, sizeof mr);
                CHECK(vg_call(b, n, 0xC9, r, sizeof r, &rl) && rl == 24 && le32(r + 16) == 0x103 && fm_count == 1,
                      "MAKERESIDENT with device 0 and a paging queue: the queue's device");
                p32(mr, 0x40400000u + (60u << 6));
                n = dxg_vgpu(b, 11, mr, sizeof mr);
                CHECK(vg_call(b, n, 0xCA, r, sizeof r, &rl) && rl == 24 && le32(r + 16) == 0xC000000Du, "MAKERESIDENT with another device than the queue's: refused");
                p32(mr, dv); p32(mr + 8, 0);
                p32(mr + 12, 2);
                n = dxg_vgpu(b, 11, mr, sizeof mr);
                CHECK(vg_call(b, n, 0xC7, r, sizeof r, &rl) && rl == 24 && le32(r + 16) == 0xC000000Du, "MAKERESIDENT of 2 with 1 in the packet: refused");
                uint8_t ev[16];
                memset(ev, 0, sizeof ev);
                p32(ev, dv); p32(ev + 8, 1); p32(ev + 12, al);
                n = dxg_vgpu(b, 12, ev, sizeof ev);
                CHECK(vg_call(b, n, 0xC8, r, sizeof r, &rl) && rl == 8 && le32(r) == 4096, "EVICT: the bytes to trim");
                p32(ev + 4, 3);
                n = dxg_vgpu(b, 12, ev, sizeof ev);
                CHECK(vg_call(b, n, 0xCB, r, sizeof r, &rl) && rl == 8 && le32(r) == 4096, "EVICT flags 3 (only if necessary, not written to): taken");
                p32(ev + 4, 4);
                n = dxg_vgpu(b, 12, ev, sizeof ev);
                CHECK(vg_call(b, n, 0xCC, r, sizeof r, &rl) && rl == 8 && le32(r) == 0, "EVICT flags 4: refused, still 8 bytes (0 to trim)");
                /* WAITFORSYNCOBJECTFROMCPU (22): an NTSTATUS now, SIGNALGUESTEVENT when the host's wait is over */
                uint8_t wq[48];
                memset(wq, 0, sizeof wq);
                p32(wq, dv); p32(wq + 4, 1); p32(wq + 16, 0xA8A77110u); p32(wq + 20, 0xFFFF9488u); wq[24] = 1; p32(wq + 32, q2s); p32(wq + 36, 7);
                n = dxg_vgpu(b, 22, wq, 44);
                CHECK(vg_call(b, n, 0xCD, r, sizeof r, &rl) && rl == 8 && le32(r) == 0 && fw_live == 1 && fw_obj == 0xBBB && fw_val == 7 && fw_dev == 0x888,
                      "WAITFORSYNCOBJECTFROMCPU on the paging queue's fence: a host wait, STATUS_SUCCESS");
                uint16_t wt; uint64_t wtid; uint8_t pk[64]; uint32_t pl = 0;
                vmbus_poll();
                CHECK(!g_recv(&h2g, &wt, &wtid, pk, sizeof pk, &pl), "the wait not over: no signal");
                fw_done = 1;
                vmbus_poll();
                CHECK(!g_recv(&h2g, &wt, &wtid, pk, sizeof pk, &pl) && fw_live == 0,
                      "the wait over: the host's wait ended; SIGNALGUESTEVENT goes on the global channel only (not open here), never the vGPU's");
                fw_done = 0;
                p32(wq + 16, 0); p32(wq + 20, 0);
                n = dxg_vgpu(b, 22, wq, 44);
                CHECK(vg_call(b, n, 0xCE, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fw_live == 0, "WAITFORSYNCOBJECTFROMCPU without an event: refused");
                p32(wq + 16, 0x1000u); p32(wq + 20, 0xFFFF0000u); p32(wq + 4, 2);
                n = dxg_vgpu(b, 22, wq, 44);
                CHECK(vg_call(b, n, 0xCF, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fw_live == 0, "WAITFORSYNCOBJECTFROMCPU of 2 with 1 in the packet: refused");
                p32(wq + 4, 1);
                n = dxg_vgpu(b, 22, wq, 44);
                CHECK(vg_call(b, n, 0xD0, r, sizeof r, &rl) && le32(r) == 0 && fw_live == 1, "another wait, left outstanding");
                /* SIGNALSYNCOBJECT from the CPU of a host object: the host's */
                uint8_t sg[40];
                memset(sg, 0, sizeof sg);
                p32(sg, 1); p32(sg + 16, 9); p32(sg + 24, dv); p32(sg + 32, q2s);
                n = dxg_vgpu(b, 26, sg, 36);
                CHECK(vg_call(b, n, 0xD1, r, sizeof r, &rl) && le32(r) == 0 && fsg_obj == 0xBBB && fsg_val == 9, "SIGNALSYNCOBJECT from the CPU of a host fence: the host's signal");
                /* LOCK2 (23) / UNLOCK2 (24) */
                uint8_t lk[40];
                memset(lk, 0, sizeof lk);
                p32(lk, dv); p32(lk + 4, al);
                memset(fl_mem, 0x5A, sizeof fl_mem);
                n = dxg_vgpu(b, 23, lk, 36);
                CHECK(vg_call(b, n, 0xD2, r, sizeof r, &rl) && rl == 16 && le32(r) == 0 && fl_live == 1 && fi_rwlive == 1 && fi_rwhost == (uint64_t)(uintptr_t)fl_mem &&
                      fi_rwsize == 8192 && (le32(r + 8) | (uint64_t)le32(r + 12) << 32) == fi_rwgpa && fi_rwgpa == 0x4000000000ull + 0x4000000ull,
                      "LOCK2: the host's pages mapped read-write in the IoSpace past the 64 MB of page slots, the address back (16 bytes)");
                uint64_t lg = fi_rwgpa;
                n = dxg_vgpu(b, 23, lk, 36);
                CHECK(vg_call(b, n, 0xD3, r, sizeof r, &rl) && le32(r) == 0 && fl_live == 1 && (le32(r + 8) | (uint64_t)le32(r + 12) << 32) == lg,
                      "LOCK2 again: the same address, no host call");
                uint8_t ul[12];
                memset(ul, 0, sizeof ul);
                p32(ul, dv); p32(ul + 4, al);
                n = dxg_vgpu(b, 24, ul, 12);
                CHECK(vg_call(b, n, 0xD4, r, sizeof r, &rl) && le32(r) == 0 && fl_live == 1, "UNLOCK2 once: still locked");
                unsigned rwl = fi_live;
                n = dxg_vgpu(b, 24, ul, 12);
                CHECK(vg_call(b, n, 0xD5, r, sizeof r, &rl) && le32(r) == 0 && fl_live == 0 && fi_live == rwl - 1, "UNLOCK2 again: unmapped, the host's unlock");
                n = dxg_vgpu(b, 24, ul, 12);
                CHECK(vg_call(b, n, 0xD6, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "UNLOCK2 of an allocation not locked: refused");
                fi_rwfail = 1;   /* route B: the partition cannot map the host's pages */
                n = dxg_vgpu(b, 23, lk, 36);
                CHECK(vg_call(b, n, 0xD7, r, sizeof r, &rl) && le32(r) == 0 && fl_live == 1 && fb_live == 1 && fi_rwhost == (uint64_t)(uintptr_t)fb_mem &&
                      fb_mem[0] == 0x5A && fb_mem[8191] == 0x5A && fi_rwgpa == lg, "LOCK2, route B: a copy of the host's bytes mapped (the freed range used again)");
                memset(fb_mem, 0x33, 8192);   /* the guest writes */
                n = dxg_vgpu(b, 24, ul, 12);
                CHECK(vg_call(b, n, 0xD8, r, sizeof r, &rl) && le32(r) == 0 && fl_live == 0 && fb_live == 0 && fl_mem[0] == 0x33 && fl_mem[8191] == 0x33 &&
                      fl_mem[8192] == 0x5A, "UNLOCK2, route B: the guest's bytes written back, the copy freed");
                gpupv_ctl_set("LOCK", "off", cm, sizeof cm);
                n = dxg_vgpu(b, 23, lk, 36);
                CHECK(vg_call(b, n, 0xD9, r, sizeof r, &rl) && le32(r) == 0xC00000BBu && fl_live == 0, "LOCK=off: refused");
                gpupv_ctl_set("LOCK", "", cm, sizeof cm);
                n = dxg_vgpu(b, 23, lk, 36);
                CHECK(vg_call(b, n, 0xDA, r, sizeof r, &rl) && le32(r) == 0 && fl_live == 1, "a lock left for CLOSEADAPTER");
                /* SUBMITCOMMAND (20): async, the host's D3DKMTSubmitCommand */
                static uint8_t su[384 + 4 + 16];
                memset(su, 0, sizeof su);
                p32(su, 0x0402E000u); p32(su + 8, 0x8000); p32(su + 24, 1); p32(su + 28, ctx2); p32(su + 296, 16); p32(su + 368, 1);
                p32(su + 384, al); memset(su + 388, 0xE5, 16);
                n = dxg_vgpu(b, 20, su, sizeof su);
                unsigned fsn = fsu_n;
                g_send(&g2h, VMB_PKT_INBAND, 0, 0xDD, b, n);
                vmbus_hc_signal_event(0, 0x10002u);
                CHECK(fsu_n == fsn + 1 && fsu.cmdbuf == 0x0402E000u && fsu.length == 0x8000 && fsu.nctx == 1 && fsu.ctx[0] == 0x999 && fsu.nhist == 1 &&
                      fsu.hist[0] == 0x6000 && fsu.priv_len == 16 && fsu.priv[0] == 0xE5 && fsu.priv[15] == 0xE5,
                      "SUBMITCOMMAND (async): the host's, context and history buffer translated, the private data");
                {   /* gpup ctxprobe: two legacy contexts (without, with the last context's private data), the submissions' sizes */
                    static char pm[2048];
                    unsigned cn = fcp_n;
                    CHECK(gpupv_ctl_ctxprobe(pm, sizeof pm) && fcp_n == cn + 1 && fcp_dev != 0 && strstr(pm, "with private data: none kept") && strstr(pm, "CommandBufferSize 65536") &&
                          strstr(pm, "AllocationListSize 2048 (no list)") && strstr(pm, " 16 bytes private/0x8000 command/0x00000000"),
                          "gpup ctxprobe: the host's legacy context sizes (the guest's context had no private data), the last submission's private data size");
                }
                p32(su + 28, 0x40400FC0u);
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xDE, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fsu_n == fsn + 1, "SUBMITCOMMAND on a context not ours: refused");
                p32(su + 28, ctx2); p32(su + 296, 5000);
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xDF, r, sizeof r, &rl) && le32(r) == 0xC000000Du && fsu_n == fsn + 1, "SUBMITCOMMAND private data past the packet: refused");
                p32(su + 296, 16);
                gpupv_ctl_set("SUBMIT", "off", cm, sizeof cm);
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE0, r, sizeof r, &rl) && le32(r) == 0xC00000BBu && fsu_n == fsn + 1, "SUBMIT=off: refused");
                gpupv_ctl_set("SUBMIT", "", cm, sizeof cm);
                /* SUBMITPRIV_MAX (test only): the private data cut; the device-removed fuse */
                CHECK(gpupv_ctl_set("SUBMITPRIV_MAX", "8", cm, sizeof cm) && strstr(cm, "applied at once"), "gpup set SUBMITPRIV_MAX 8");
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE1, r, sizeof r, &rl) && le32(r) == 0 && fsu_n == fsn + 2 && fsu.priv_len == 8 && fsu.priv[7] == 0xE5,
                      "SUBMITPRIV_MAX 8: 8 of the 16 bytes of private data to the host");
                gpupv_ctl_set("SUBMITPRIV_MAX", "zero", cm, sizeof cm);
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE1, r, sizeof r, &rl) && le32(r) == 0 && fsu_n == fsn + 3 && fsu.priv_len == 0 && fsu.length == 0x8000,
                      "SUBMITPRIV_MAX zero: no private data to the host");
                gpupv_ctl_set("SUBMITPRIV_MAX", "", cm, sizeof cm);
                gpupv_ctl_set("SUBMITLEN_ZERO", "on", cm, sizeof cm);
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE1, r, sizeof r, &rl) && le32(r) == 0 && fsu_n == fsn + 4 && fsu.length == 0 && fsu.priv_len == 16,
                      "SUBMITLEN_ZERO=on: command length 0 to the host (dxgkrnl's own checks only)");
                gpupv_ctl_set("SUBMITLEN_ZERO", "", cm, sizeof cm);
                gpupv_ctl_set("SUBMITPRIV_MAX", "8", cm, sizeof cm);
                fsn += 2;
                fsu_ret = (int32_t)0xC00002B6u;
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE2, r, sizeof r, &rl) && le32(r) == 0xC00002B6u && fsu_n == fsn + 3, "SUBMITPRIV_MAX: the host reports the device removed");
                fsu_ret = 0;
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE3, r, sizeof r, &rl) && le32(r) == 0xC00000BBu && fsu_n == fsn + 3, "SUBMITPRIV_MAX fuse: no more submissions to the host");
                gpupv_ctl_set("SUBMITPRIV_MAX", "", cm, sizeof cm);
                n = dxg_vgpu(b, 20, su, sizeof su);
                CHECK(vg_call(b, n, 0xE4, r, sizeof r, &rl) && le32(r) == 0 && fsu_n == fsn + 4 && fsu.priv_len == 16, "SUBMITPRIV_MAX removed: whole private data again");
                /* SIGNALSYNCOBJECT from the GPU (test74: 1 object, 1 context, the fence value at +16) */
                uint8_t sgg[48];
                memset(sgg, 0, sizeof sgg);
                p32(sgg, 1); p32(sgg + 8, 1); p32(sgg + 16, 11); p32(sgg + 32, q2s); p32(sgg + 36, ctx2);
                n = dxg_vgpu(b, 26, sgg, 40);
                CHECK(vg_call(b, n, 0xE1, r, sizeof r, &rl) && le32(r) == 0 && fsgg_ctx == 0x999 && fsgg_obj == 0xBBB && fsgg_val == 11 && !fsgg_mon,
                      "SIGNALSYNCOBJECT from the GPU: the host's on the host context, the fence value");
                p32(sgg + 40, 12);
                n = dxg_vgpu(b, 26, sgg, 48);
                CHECK(vg_call(b, n, 0xE2, r, sizeof r, &rl) && le32(r) == 0 && fsgg_val == 12 && fsgg_mon, "SIGNALSYNCOBJECT from the GPU with a monitored value");
                /* WAITFORSYNCOBJECTFROMGPU (25) */
                uint8_t wg[28];
                memset(wg, 0, sizeof wg);
                p32(wg, ctx2); p32(wg + 4, 1); p32(wg + 16, 13); p32(wg + 24, q2s);
                n = dxg_vgpu(b, 25, wg, 28);
                CHECK(vg_call(b, n, 0xE3, r, sizeof r, &rl) && le32(r) == 0 && fwg_ctx == 0x999 && fwg_obj == 0xBBB && fwg_val == 13,
                      "WAITFORSYNCOBJECTFROMGPU: the host's on the host context");
                p32(wg + 4, 2);
                n = dxg_vgpu(b, 25, wg, 28);
                CHECK(vg_call(b, n, 0xE4, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "WAITFORSYNCOBJECTFROMGPU of 2 with 1 in the packet: refused");
                uint8_t fdv[8];
                p32(fdv, dv); p32(fdv + 4, 4);
                n = dxg_vgpu(b, 42, fdv, 8);
                CHECK(vg_call(b, n, 0xE5, r, sizeof r, &rl) && le32(r) == 0, "FLUSHDEVICE: success (submitted at once)");
            }
            /* ESCAPE (13): off by default; on: the host's, the data back exactly */
            {
                uint8_t es[24 + 62];
                memset(es, 0, sizeof es);
                p32(es, 0x40000000u); p32(es + 4, dv); p32(es + 16, 62); memcpy(es + 24, "NVDA", 4); es[85] = 0x77;
                n = dxg_vgpu(b, 13, es, sizeof es);
                CHECK(vg_call(b, n, 0xC0, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "ESCAPE: refused while ESCAPE is off");
                gpupv_ctl_set("ESCAPE", "on", cm, sizeof cm);
                n = dxg_vgpu(b, 13, es, sizeof es);
                CHECK(vg_call(b, n, 0xC1, r, sizeof r, &rl) && rl == 64 && r[0] == ('N' ^ 0xFF) && r[61] == 0x77 && fe_dev == 0x888 && fe_ctx == 0 && fe_len == 62,
                      "ESCAPE=on: the host driver's answer, the data's size (62, padded to 64), the host device");
                p32(es + 8, 1);
                n = dxg_vgpu(b, 13, es, sizeof es);
                CHECK(vg_call(b, n, 0xC2, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "ESCAPE type 1 (VIDMM): refused");
                p32(es + 8, 0); p32(es + 20, 0x40400FC0u);
                n = dxg_vgpu(b, 13, es, sizeof es);
                CHECK(vg_call(b, n, 0xC3, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "ESCAPE with a context not ours: refused");
                p32(es + 20, 0); p32(es + 16, 5000);
                n = dxg_vgpu(b, 13, es, sizeof es);
                CHECK(vg_call(b, n, 0xC4, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "ESCAPE data past the packet: refused");
                {   /* NVIDIA's 0x01000090 (test72): the guest's process id swapped for vslop's, the guest's back */
                    uint8_t ep[24 + 60];
                    memset(ep, 0, sizeof ep);
                    p32(ep, 0x40000000u); p32(ep + 4, dv); p32(ep + 16, 60);
                    p32(ep + 24, 0x4E564441u); p32(ep + 24 + 16, 0x01000090u); p32(ep + 24 + 48, 2); p32(ep + 24 + 52, 0x91C);
                    n = dxg_vgpu(b, 13, ep, sizeof ep);
                    CHECK(vg_call(b, n, 0xDB, r, sizeof r, &rl) && rl == 64 && fe_pid == 0x1234 && le32(r + 52) == 0x91C,
                          "ESCAPE 0x01000090: vslop's process id to the host, the guest's back in the answer");
                    gpupv_ctl_set("ESCPID", "off", cm, sizeof cm);
                    n = dxg_vgpu(b, 13, ep, sizeof ep);
                    CHECK(vg_call(b, n, 0xDC, r, sizeof r, &rl) && rl == 64 && fe_pid == 0x91C, "ESCPID=off: as the guest sent it");
                    gpupv_ctl_set("ESCPID", "", cm, sizeof cm);
                    gpupv_ctl_set("ESCAPE", "", cm, sizeof cm);
                    CHECK(gpupv_ctl_set("ESCFAKE_0", "1000090:30:01000000", cm, sizeof cm), "gpup set ESCFAKE_0 (test only)");
                    fe_len = 0;
                    n = dxg_vgpu(b, 13, ep, sizeof ep);
                    CHECK(vg_call(b, n, 0xDC, r, sizeof r, &rl) && rl == 64 && le32(r) == 0x4E564441u && le32(r + 0x30) == 1 && le32(r + 52) == 0x91C && fe_len == 0,
                          "ESCFAKE_0: escape 0x01000090 answered by vslop (ESCAPE off), 1 written at +0x30, not sent to the host");
                    p32(ep + 24 + 16, 0x01000091u);
                    n = dxg_vgpu(b, 13, ep, sizeof ep);
                    CHECK(vg_call(b, n, 0xDC, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC00000BBu, "ESCFAKE_0: another code still refused (ESCAPE off)");
                    gpupv_ctl_set("ESCFAKE_0", "", cm, sizeof cm);
                    {   /* test81: exactly the owner's string and the guest's 60-byte escape, ESCAPE on: faked, not forwarded */
                        static const uint8_t t81[24] = { 0x41, 0x44, 0x56, 0x4E, 0x02, 0x00, 0x01, 0x00, 0x3C, 0x00, 0x00, 0x00, 0x2A, 0x2A, 0x56, 0x4E,
                                                         0x90, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00 };
                        uint8_t e81[24 + 60];
                        memset(e81, 0, sizeof e81);
                        p32(e81, 0x40000000u); p32(e81 + 4, dv); p32(e81 + 16, 60);
                        memcpy(e81 + 24, t81, sizeof t81); p32(e81 + 24 + 48, 2); p32(e81 + 24 + 52, 0x91C);
                        gpupv_ctl_set("ESCAPE", "on", cm, sizeof cm);
                        CHECK(gpupv_ctl_set("ESCFAKE_1", "1000090::", cm, sizeof cm) && strstr(cm, "applied at once"), "gpup set ESCFAKE_1 1000090::");
                        fe_len = 0;
                        n = dxg_vgpu(b, 13, e81, sizeof e81);
                        CHECK(vg_call(b, n, 0xDC, r, sizeof r, &rl) && rl == 64 && !memcmp(r, t81, sizeof t81) && le32(r + 52) == 0x91C && fe_len == 0,
                              "ESCFAKE_1 1000090:: (test81): the escape answered by vslop with the guest's bytes, not forwarded");
                        CHECK(gpupv_ctl_set("ESCFAKE_1", "1000090", cm, sizeof cm), "gpup set ESCFAKE_1 1000090");
                        n = dxg_vgpu(b, 13, e81, sizeof e81);
                        CHECK(vg_call(b, n, 0xDC, r, sizeof r, &rl) && rl == 64 && !memcmp(r, t81, sizeof t81) && fe_len == 0, "ESCFAKE_1 1000090 (no offset): faked too");
                        gpupv_ctl_set("ESCFAKE_1", "", cm, sizeof cm);
                        gpupv_ctl_set("ESCAPE", "", cm, sizeof cm);
                    }
                }
                gpupv_ctl_set("ESCAPE", "", cm, sizeof cm);
                uint8_t mx[100];
                memset(mx, 0, sizeof mx);
                p32(mx, dv); p32(mx + 8, 1); p32(mx + 16, 1);
                unsigned fsl2 = fs_live;
                n = dxg_vgpu(b, 8, mx, sizeof mx);
                CHECK(vg_call(b, n, 0xC5, r, sizeof r, &rl) && rl == 32 && le32(r) != 0 && fs_live == fsl2 + 1 && fs_initial == 1, "CREATESYNCOBJECT mutex: a host mutex");
            }
            /* CDD's devices: refused unless CDD=on */
            uint8_t cdv[8] = { 0, 0, 0, 0, 1, 0, 0, 0 };
            unsigned fdl = fd_live;
            n = dxg_vgpu(b, 0, cdv, 8);
            CHECK(vg_call(b, n, 0x9D, r, sizeof r, &rl) && rl == 8 && le32(r) == 0 && fd_live == fdl, "CREATEDEVICE for CDD: refused by default");
            gpupv_ctl_set("CDD", "on", cm, sizeof cm);
            n = dxg_vgpu(b, 0, cdv, 8);
            CHECK(vg_call(b, n, 0x9E, r, sizeof r, &rl) && rl == 8 && le32(r) != 0 && fd_live == fdl + 1, "CREATEDEVICE for CDD with CDD=on: taken");
            test_present(b, r, dv);   /* route B (dev_gpupv_present.c), CDD on */
            gpupv_ctl_set("CDD", "", cm, sizeof cm);
            /* QUERYADAPTERINFO 0 (UMDRIVERPRIVATE): off unless UMDPRIVATE=on */
            static uint8_t qu[8 + 600];
            memset(qu, 0, sizeof qu);
            p32(qu, 0); p32(qu + 4, 600); qu[8] = 0x42;
            fq_type = 99;
            n = dxg_vgpu(b, 2, qu, sizeof qu);
            CHECK(vg_call(b, n, 0xA0, r, sizeof r, &rl) && rl == 608 && le32(r) == 0xC00000BBu && fq_type == 99, "UMDRIVERPRIVATE: refused by default, the host not asked");
            gpupv_ctl_set("UMDPRIVATE", "on", cm, sizeof cm);
            n = dxg_vgpu(b, 2, qu, sizeof qu);
            CHECK(vg_call(b, n, 0xA1, r, sizeof r, &rl) && rl == 608 && fq_type == 0 && fq_size == 600 && (fq_in0 & 0xFF) == 0x42,
                  "UMDRIVERPRIVATE with UMDPRIVATE=on: the guest's bytes to the host, the size asked");
            gpupv_ctl_set("UMDPRIVATE", "", cm, sizeof cm);
            /* QUERYADAPTERINFO 25 (NODEMETADATA): the node, flags cleared */
            uint8_t qn[8 + 78];
            memset(qn, 0, sizeof qn);
            p32(qn, 25); p32(qn + 4, 78); p32(qn + 8, 1);
            n = dxg_vgpu(b, 2, qn, sizeof qn);
            CHECK(vg_call(b, n, 0x9B, r, sizeof r, &rl) && le32(r) == 0 && le32(r + 4) == 1 && r[8] == 6 && r[8 + 68] == 0 && r[8 + 72] == 1 && r[8 + 73] == 0,
                  "QUERYADAPTERINFO 25: the host's node 1 (copy), flags cleared, GpuMmu");
            p32(qn + 8, 9);
            n = dxg_vgpu(b, 2, qn, sizeof qn);
            CHECK(vg_call(b, n, 0x9C, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "QUERYADAPTERINFO 25 node 9: refused");
            /* QUERYADAPTERINFO 34 (QUERY_GPUMMU_CAPS, 12 bytes, test75): the host's, physical adapter 0 */
            uint8_t qmm[8 + 12];
            memset(qmm, 0, sizeof qmm);
            p32(qmm, 34); p32(qmm + 4, 12); p32(qmm + 8, 1);
            fq_type = 99;
            n = dxg_vgpu(b, 2, qmm, sizeof qmm);
            CHECK(vg_call(b, n, 0xF7, r, sizeof r, &rl) && le32(r) == 0 && fq_type == 34 && fq_in0 == 0 && r[8] == 3 && r[12] == 47,
                  "QUERYADAPTERINFO 34: the host's GPUMMU caps, physical adapter index 0");
            /* QUERYSTATISTICS (48): 808 bytes in, 784 out */
            static uint8_t qs[808];
            memset(qs, 0, sizeof qs);
            p32(qs, 11); p32(qs + 4, 0x58EC); p32(qs + 0x320, 3);
            n = dxg_vgpu(b, 48, qs, sizeof qs);
            CHECK(vg_call(b, n, 0x8D, r, sizeof r, &rl) && rl == 784 && le32(r) == 0 && r[8] == 0x5C && r[783] == 0x5C && fst_type == 11 && fst_in == 3,
                  "QUERYSTATISTICS ADAPTER2: the host's, 784 bytes (status, reserved, the result)");
            p32(qs, 13); fst_type = 99;
            n = dxg_vgpu(b, 48, qs, sizeof qs);
            CHECK(vg_call(b, n, 0x8E, r, sizeof r, &rl) && rl == 784 && le32(r) == 0 && r[8] == 0 && fst_type == 99,
                  "QUERYSTATISTICS per process: zeros, the host not asked");
            p32(qs, 77);
            n = dxg_vgpu(b, 48, qs, sizeof qs);
            CHECK(vg_call(b, n, 0x8F, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "QUERYSTATISTICS type 77: refused");
            n = dxg_vgpu(b, 48, qs, 400);
            CHECK(vg_call(b, n, 0x93, r, sizeof r, &rl) && rl == 8 && le32(r) == 0xC000000Du, "QUERYSTATISTICS short: refused");
            uint8_t fa[12];
            p32(fa, 0x40000000u); p32(fa + 4, 5); p32(fa + 8, 0xFFFFFFFFu);
            n = dxg_vgpu(b, 43, fa, 12);
            CHECK(vg_call(b, n, 0x94, r, sizeof r, &rl) && le32(r) == 0, "FLUSHADAPTER: success");
            unsigned rs = fs_resets;
            n = dxg_vgpu(b, 15, NULL, 0);
            CHECK(vg_call(b, n, 0x8A, r, sizeof r, &rl) && le32(r) == 0 && fs_live == 0 && fd_live == 0 && fc_live == 0 && fi_live == 0 && fp_live == 0 && fa_res == 0 && fv_live == 0 && fl_live == 0 && fw_live == 0 && fi_rwlive >= 1 && fs_resets == rs + 1,
                  "CLOSEADAPTER: every object dropped, the host device reset");
        }
        {   /* the driver store and registry commands: empty answers in the guest's layouts */
            uint8_t one[8] = { 1 };
            n = dxg_vgpu(b, 53, one, 8);
            CHECK(vg_call(b, n, 0x66, r, sizeof r, &rl) && rl == 584 && le32(r) == 0 && le32(r + 16) == 0x80000006u,
                  "GETDRIVERSTOREFILE: 584 bytes, STATUS_NO_MORE_FILES at +16");
            n = dxg_vgpu(b, 55, NULL, 0);
            CHECK(vg_call(b, n, 0x67, r, sizeof r, &rl) && rl == 1056 && le32(r) == 0x80000006u, "GETNEXTHARDLINK: 1056 bytes, STATUS_NO_MORE_FILES at +0");
            static uint8_t key[520];
            memset(key, 0, sizeof key); key[0] = 'C';
            n = dxg_vgpu(b, 63, key, sizeof key);
            CHECK(vg_call(b, n, 0x68, r, sizeof r, &rl) && rl == 8 && le32(r) == 0 && le32(r + 4) == 0,
                  "GETREGISTRYKEYS: count 0, STATUS_SUCCESS (never a status where the count goes)");
        }
        gpupv_set_host(NULL);
        uint8_t fe[4] = { 7, 0, 0, 0 };
        n = dxg_vgpu(b, 68, fe, 4);
        CHECK(vg_call(b, n, 0x7F, r, sizeof r, &rl) && rl == 16 && le32(r) == 0 && le32(r + 4) == 0 && le32(r + 8) == 0,
              "ISFEATUREENABLED: success, the feature not known or enabled (16 bytes)");
    }
    uint8_t le[32] = { 0 };
    p32(le + 4, 2); p32(le + 8, 0xC0000001u);
    n = dxg_vgpu(b, 65, le, 32);
    g_send(&g2h, VMB_PKT_INBAND, 0, 0x76, b, n);
    vmbus_hc_signal_event(0, 0x10002u);
    uint16_t type; uint64_t t; uint32_t dl;
    CHECK(!g_recv(&h2g, &type, &t, r, sizeof r, &dl), "LOGEVENT: logged, nothing sent");
    n = dxg_vgpu(b, 30, NULL, 0);
    CHECK(vg_call(b, n, 0x77, r, sizeof r, &rl) && rl == 8 && le32(r) == 0, "ADAPTERSTOP: success");
    uint8_t ca[8] = { 0 };
    p32(ca, 0x40000040u);
    n = dxg_vgpu(b, 15, ca, 8);
    CHECK(vg_call(b, n, 0x78, r, sizeof r, &rl) && rl == 8 && le32(r) == 0, "CLOSEADAPTER: success");
    uint8_t cd[16] = { 0 };
    n = dxg_vgpu(b, 0, cd, 16);
    CHECK(vg_call(b, n, 0x79, r, sizeof r, &rl) && rl == 8 && le32(r) >= 0x40400000u && (le32(r) & 0x3F) == 0, "CREATEDEVICE: our device handle (8 bytes)");
    uint32_t dev = le32(r);
    {   /* a fence on that device, signalled from the CPU, then the device destroyed with it */
        uint8_t so[100];
        memset(so, 0, sizeof so);
        p32(so, dev); p32(so + 8, 3);
        n = dxg_vgpu(b, 8, so, sizeof so);
        CHECK(vg_call(b, n, 0x7A, r, sizeof r, &rl) && rl == 32 && le32(r) != 0, "CREATESYNCOBJECT on our device");
        uint32_t fence = le32(r);
        uint8_t sg[40];
        memset(sg, 0, sizeof sg);
        p32(sg, 1); p64(sg + 16, 5); p32(sg + 24, dev); p32(sg + 32, fence);
        n = dxg_vgpu(b, 26, sg, 36);
        CHECK(vg_call(b, n, 0x7B, r, sizeof r, &rl) && le32(r) == 0, "SIGNALSYNCOBJECT from the CPU: success");
        p32(sg + 32, 0x40000000u);
        n = dxg_vgpu(b, 26, sg, 36);
        CHECK(vg_call(b, n, 0x7C, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "SIGNALSYNCOBJECT of a handle not ours: refused");
        p32(sg + 32, fence); p32(sg + 8, 1);
        n = dxg_vgpu(b, 26, sg, 40);
        CHECK(vg_call(b, n, 0x7D, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "SIGNALSYNCOBJECT from the GPU with a context not ours: refused");
        p32(sg, 33); p32(sg + 8, 0);
        n = dxg_vgpu(b, 26, sg, 40);
        CHECK(vg_call(b, n, 0x7E, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "SIGNALSYNCOBJECT of 33 objects: refused");
        uint8_t dd[4];
        p32(dd, dev);
        n = dxg_vgpu(b, 1, dd, 4);
        CHECK(vg_call(b, n, 0x7F, r, sizeof r, &rl) && le32(r) == 0, "DESTROYDEVICE: success");
        CHECK(vg_call(b, n, 0x90, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "DESTROYDEVICE again: not ours");
        p32(sg, 1);
        n = dxg_vgpu(b, 26, sg, 36);
        CHECK(vg_call(b, n, 0x91, r, sizeof r, &rl) && le32(r) == 0xC000000Du, "the device's fence went with it");
        p32(cd, 0x10);
        n = dxg_vgpu(b, 0, cd, 16);
        CHECK(vg_call(b, n, 0x92, r, sizeof r, &rl) && rl == 8 && le32(r) == 0, "CREATEDEVICE with unknown flags: a null handle");
    }
    relid_msg(7, 2, 0, 12);
    vmbus_reset();
    drain_inbox();
    {   /* the offer after the host adapter is known: its instance is the vGPU LUID, the rest zero */
        GpupHost h;
        memset(&h, 0, sizeof h);
        h.valid = 1; h.luid_lo = 0x13F1D; h.luid_hi = 0;
        gpupv_set_host(&h);
        initiate(0x60000, 0, 0);
        msg_type(3);
        const uint8_t *p;
        int ok = 0;
        while (pending()) if (next_msg(&p) == 1 && le32(p + 184) == 2) ok = le64(p + 24) == 0x7032ull && le64(p + 32) == 0;
        CHECK(ok, "vGPU offer: instance GUID = the vGPU LUID, then zeros");
        drain_inbox();
        vmbus_reset();
        gpupv_set_host(NULL);
    }
}

static void test_signal_paths(void)
{
    uint8_t b[64];
    vmbus_set_ops(&watch_ops);
    initiate(0x60000, 0, 0);
    msg_type(3);
    drain_inbox();
    ring_gpadl(1, 0xA7);
    CHECK(created(0xA7) == 0, "ring GPADL");
    open_ch(1, 1, 0xA7, 0, 4);
    CHECK(open_result(1) == 0 && w_on_calls == 1 && w_conn == 0x10001, "open: the platform watches connection 0x10001");
    uint64_t n0 = gpupv_count(0);
    unsigned p0 = vmbus_polled_finds();
    uint32_t n = dxg_global(b, 1001, 0, 0);
    g_send(&g2h, VMB_PKT_INBAND, 0, 1, b, n);
    w_flag = 1;
    vmbus_poll();
    CHECK(gpupv_count(0) == n0 + 1 && vmbus_polled_finds() == p0, "a signal through the port: read by the poll at once");
    g_send(&g2h, VMB_PKT_INBAND, 0, 2, b, n);   /* no signal at all */
    int polls = 0;
    while (gpupv_count(0) == n0 + 1 && polls < 100000) { vmbus_poll(); polls++; }
    CHECK(gpupv_count(0) == n0 + 2 && vmbus_polled_finds() == p0 + 1, "no signal: found by the 10 ms look (%d polls)", polls);
    for (int i = 0; i < 1000; i++) vmbus_poll();
    CHECK(gpupv_count(0) == n0 + 2, "an empty ring: nothing more read");
    {   /* host -> guest: two completions, the guest reads neither: the second was not signalled; the 10 ms look signals */
        uint16_t type; uint64_t tid; uint32_t dl; uint8_t q[128];
        while (g_recv(&h2g, &type, &tid, q, sizeof q, &dl)) { }
        g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 3, b, n);
        w_flag = 1; vmbus_poll();
        unsigned s0 = sig_n[1];
        g_send(&g2h, VMB_PKT_INBAND, VMB_PKT_FLAG_COMPLETION, 4, b, n);
        w_flag = 1; vmbus_poll();
        CHECK(sig_n[1] == s0, "the second completion: not signalled (the guest had not read the first)");
        for (int i = 0; i < 100000 && sig_n[1] == s0; i++) vmbus_poll();
        CHECK(sig_n[1] == s0 + 1, "left unread with interrupts on: signalled again by the poll");
        while (g_recv(&h2g, &type, &tid, q, sizeof q, &dl)) { }
        unsigned s1 = sig_n[1];
        for (int i = 0; i < 30000; i++) vmbus_poll();
        CHECK(sig_n[1] == s1, "read: no more signals");
    }
    relid_msg(7, 1, 0, 12);
    CHECK(w_off_calls == 1, "close: the watch stopped");
    vmbus_reset();
    drain_inbox();
    vmbus_set_ops(&fake_ops);
}

int main(void)
{
    stub_machine(0);
    g_ncpu = 2;
    setup_bus();
    test_hypercalls();
    test_versions();
    test_offers();
    test_gpadls();
    test_open();
    test_traffic();
    test_hostile_rings();
    test_teardown_modify_unload();
    test_acpi_snapshot();
    test_vpci();
    test_vgpu();
    test_replug();
    test_delay_offer();
    test_signal_paths();
    vmbus_forget();
    fprintf(stderr, "%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
