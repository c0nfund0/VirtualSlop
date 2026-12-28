// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vmbus.c - libFuzzer harness for the VMBus host (src/dev/vmbus.c)
 * and the GPU-PV logging device (src/dev/dev_gpupv.c, VSLOP_DEBUG=gpup),
 * on the machine model with no hypervisor (tests/control_stub.h, 2 MB of
 * RAM, two CPUs). The host's SynIC messages and event signals go to fake
 * VmbusOps, which can report the message slot busy.
 *
 * Each input starts from a fresh bus (vmbus_forget, the two channels), the
 * guest connected at 5.3 when the first byte's low bit is set, then runs
 * operations:
 *
 *   0  HvPostMessage, slow: u16 page offset (8-byte aligned or not), u8
 *      length n, n bytes written at that guest address, then the call
 *   1  HvPostMessage, fast: u8 length n (to 112), n bytes
 *   2  a channel message, well framed: u8 length n (to 240), n bytes
 *   3  HvSignalEvent: u32 input (the channel connection ids are likeliest)
 *   4  guest memory write: u16 page (of 512), u16 offset, u8 n, n bytes -
 *      ring headers, ring data, GPADL page contents
 *   5  a packet on a channel's guest -> host ring, framed by the harness:
 *      u8 relid, u16 type, u16 flags, u8 n, n bytes (then a signal)
 *   6  the poll;  7  the message slot busy or free (u8 bit 0), the
 *      watched connections signalled at every poll or not (bit 1)
 *   8  reset;  9  the bus off and on again (ops NULL, then the fake)
 *  11  the vPCI configuration window: u16 offset (of 8 KB), u8 size, u8
 *      write, u32 value - an MMIO read or write wherever the guest put it
 *  12  canned vPCI start: QUERY_PROTOCOL_VERSION 1.4, then BUS_D0ENTRY with
 *      the window at u16 * 4 KB into the VMBus MMIO window, QUERY_BUS_RELATIONS
 *
 * Channels: relid 1 global, 2 vGPU (dev_gpupv.c), 3 the VMBus PCI bus
 * (dev_vpci.c).
 * A canned sequence (op 10: u8 relid, u8 page) creates a GPADL of 8 pages
 * at that page and opens the channel on it, so the fuzzer reaches the
 * rings without having to discover the whole message protocol first.
 *
 * Beyond the sanitizers it checks that both ring indexes of every open
 * channel stay inside the ring and 8-byte aligned.
 */
#include "../control_stub.h"

static int slot_busy;
static int f_post(uint32_t vp, uint32_t sint, const uint8_t msg[VMB_MSG_SIZE]) { (void)vp; (void)sint; (void)msg; return slot_busy; }
static int f_signal(uint32_t vp, uint32_t sint, uint32_t flag) { (void)vp; (void)sint; (void)flag; return 0; }
static int f_fire;
static int f_watch(uint32_t conn, int on) { (void)conn; return on & 1; }
static int f_fired(uint32_t conn) { (void)conn; return f_fire; }
static const VmbusOps f_ops = { f_post, f_signal, f_watch, f_fired };

static const uint8_t *in; static size_t left;
static int take(void *p, size_t n) { if (left < n) return 0; memcpy(p, in, n); in += n; left -= n; return 1; }
static uint8_t u8(void) { uint8_t v = 0; take(&v, 1); return v; }
static uint16_t u16(void) { uint16_t v = 0; take(&v, 2); return v; }
static uint32_t u32(void) { uint32_t v = 0; take(&v, 4); return v; }

#define MSG_GPA 0x1000u
static void post(const uint8_t *payload, uint32_t n)
{
    uint8_t m[VMB_MSG_SIZE];
    memset(m, 0, sizeof m);
    if (n > VMB_PAYLOAD_MAX) n = VMB_PAYLOAD_MAX;
    uint32_t conn = 4, type = 1;
    memcpy(m, &conn, 4); memcpy(m + 8, &type, 4); memcpy(m + 12, &n, 4);
    memcpy(m + 16, payload, n);
    gpa_write(MSG_GPA, m, sizeof m);
    vmbus_hc_post_message(0, MSG_GPA);
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

/* GPADL of 8 consecutive pages at pg, then OPENCHANNEL with the downstream ring at page 4. */
static void canned_open(uint32_t relid, uint32_t pg)
{
    uint8_t m[240];
    memset(m, 0, sizeof m);
    uint32_t id = 0x100 + relid;
    put32(m, 8); put32(m + 8, relid); put32(m + 12, id);
    m[16] = 8 + 8 * 8; m[18] = 1;
    put32(m + 20, 8 * 4096); put32(m + 24, 0);
    for (uint32_t i = 0; i < 8; i++) { uint64_t pfn = pg + i; memcpy(m + 28 + 8 * i, &pfn, 8); }
    post(m, 28 + 64);
    memset(m, 0, sizeof m);
    put32(m, 5); put32(m + 8, relid); put32(m + 12, relid); put32(m + 16, id); put32(m + 20, 0); put32(m + 24, 4);
    post(m, 148);
}

/* A packet on the guest -> host ring of an open channel opened by canned_open at page pg. */
static void guest_packet(uint32_t pg, uint16_t type, uint16_t flags, const uint8_t *d, uint32_t n)
{
    uint64_t h = (uint64_t)pg << 12;
    uint32_t w = 0, size = 3 * 4096;
    gpa_read(h, &w, 4);
    if (w >= size || (w & 7)) return;
    uint32_t dl = (n + 7) & ~7u, len = 16 + dl;
    uint8_t pkt[16 + 256 + 8];
    memset(pkt, 0, sizeof pkt);
    uint16_t off8 = 2, len8 = (uint16_t)(len / 8);
    memcpy(pkt, &type, 2); memcpy(pkt + 2, &off8, 2); memcpy(pkt + 4, &len8, 2); memcpy(pkt + 6, &flags, 2);
    memcpy(pkt + 16, d, n);
    uint64_t tr = (uint64_t)w << 32;
    memcpy(pkt + len, &tr, 8);
    for (uint32_t i = 0; i < len + 8; i++) {
        uint32_t o = (w + i) % size;
        gpa_write(h + 4096 + (uint64_t)o, pkt + i, 1);   /* consecutive pages: data follows the header page */
    }
    uint32_t nw = (w + len + 8) % size;
    gpa_write(h, &nw, 4);
}

static void check_rings(void)
{
    for (uint32_t r = 1; r <= 3; r++) {
        VmbusChan *c = vmbus_chan(r);
        for (int dir = 0; dir < 2; dir++) {
            int64_t v = vmbus_ring_index(c, dir);
            if (v < -1 || (v >= 0 && (v & 7)) || v >= (int64_t)2048 * 4096) {
                fprintf(stderr, "fuzz_vmbus: relid %u ring %d index %lld\n", (unsigned)r, dir, (long long)v);
                abort();
            }
        }
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) {
        stub_machine(0);
        g_ncpu = 2;
        inited = 1;
    }
    in = data; left = size;
    slot_busy = 0;
    f_fire = 0;
    vmbus_forget();
    gpupv_attach();
    vmbus_set_ops(&f_ops);
    static uint8_t zero[512 * 4096];
    gpa_write(0, zero, sizeof zero);   /* the first 2 MB: every page the inputs reach */
    uint32_t ring_pg[4] = { 0, 0x40, 0x60, 0x80 };
    if (u8() & 1) {
        uint8_t m[40];
        memset(m, 0, sizeof m);
        put32(m, 14); put32(m + 8, 0x50003); m[16] = 2;
        post(m, sizeof m);
        put32(m, 3);
        post(m, 8);
    }
    for (int ops = 0; left && ops < 256; ops++) {
        uint8_t buf[256];
        uint8_t op = u8();
        switch (op % 13) {
        case 0: {
            uint16_t off = u16() & 0xFFF;
            uint8_t n = u8();
            take(buf, n);
            gpa_write(0x3000u + off, buf, n);
            vmbus_hc_post_message(op >> 4, 0x3000u + off);
            break;
        }
        case 1: {
            uint8_t n = u8() % 113;
            memset(buf, 0, sizeof buf);
            take(buf, n);
            vmbus_post_message(0, buf, n);
            break;
        }
        case 2: { uint8_t n = u8(); if (n > 240) n = 240; memset(buf, 0, sizeof buf); take(buf, n); post(buf, n); break; }
        case 3: vmbus_hc_signal_event(op >> 4, u32()); break;
        case 4: {
            uint16_t pg = u16() % 512, off = u16() & 0xFFF;
            uint8_t n = u8();
            take(buf, n);
            if (off + n > 4096) n = (uint8_t)(4096 - off);
            gpa_write((uint64_t)pg * 4096 + off, buf, n);
            break;
        }
        case 5: {
            uint8_t relid = (uint8_t)(1 + u8() % 3);
            uint16_t type = u16(), flags = u16();
            uint8_t n = u8();
            memset(buf, 0, sizeof buf);
            take(buf, n);
            guest_packet(ring_pg[relid], type, flags, buf, n);
            vmbus_hc_signal_event(0, 0x10000u + relid);
            break;
        }
        case 6: vmbus_poll(); break;
        case 7: { uint8_t v = u8(); slot_busy = v & 1; f_fire = (v >> 1) & 1; break; }   /* also: the port fires on every poll */
        case 8: vmbus_reset(); break;
        case 9: vmbus_set_ops(NULL); vmbus_set_ops(&f_ops); break;
        case 10: {
            uint8_t relid = (uint8_t)(1 + u8() % 3);
            uint8_t pg = u8();
            ring_pg[relid] = (uint32_t)(pg % 0x1F0) + 0x10;
            canned_open(relid, ring_pg[relid]);
            break;
        }
        case 11: {
            uint16_t off = u16() & 0x1FFF;
            uint8_t sz = (uint8_t)(1u << (u8() % 4)), wr = u8() & 1;
            uint32_t v = u32();
            uint64_t w = vpci_window();
            if (!w) { uint64_t wb = 0, ws = 0; if (vmbus_mmio_window(&wb, &ws)) w = wb; }   /* also unclaimed space */
            if (wr) mmio_write(w + off, sz, v); else (void)mmio_read(w + off, sz);
            break;
        }
        case 12: {
            uint8_t m[16];
            uint64_t wb = 0, ws = 0;
            uint16_t pg = u16();
            memset(m, 0, sizeof m);
            put32(m, 0x42490013u); put32(m + 4, 0x10004u);
            guest_packet(ring_pg[3], 6, 1, m, 8);
            vmbus_hc_signal_event(0, 0x10003u);
            if (vmbus_mmio_window(&wb, &ws)) {
                memset(m, 0, sizeof m);
                put32(m, 0x42490007u);
                uint64_t base = wb + (uint64_t)pg * 4096;
                memcpy(m + 8, &base, 8);
                guest_packet(ring_pg[3], 6, 1, m, 16);
            }
            memset(m, 0, sizeof m);
            put32(m, 0x42490001u);
            guest_packet(ring_pg[3], 6, 0, m, 4);
            vmbus_hc_signal_event(0, 0x10003u);
            break;
        }
        }
        check_rings();
    }
    vmbus_forget();
    return 0;
}
