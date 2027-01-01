// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_agent.c - libFuzzer harness for the guest agent's host side: the
 * virtio-serial device (src/dev/dev_virtio_serial.c on src/dev/dev_virtio.c)
 * and the host agent behind it (src/ctl/agent.c, src/ctl/agent_proto.c),
 * on the machine model with no hypervisor (tests/control_stub.h). Files
 * from the guest really land in build/fuzz/agent-xfer (emptied after each
 * input).
 *
 * Each input starts from a device reset and set-up with MULTIPORT, then
 * runs operations:
 *   0  control message from the driver: u32 id, u16 event, u16 value, u8 length
 *   1  raw descriptor chain on a fuzzed queue: u8 queue, u8 count (1-4), 16 bytes each
 *   2  post buffers: u8 queue, u8 count, u16 size, u8 flags
 *   3  bytes to port 1: u16 length, raw
 *   4  an agent message to port 1: u8 type, then a template (hello, clipboard,
 *      file start with a fuzzed name and size, data, end, cancel, done; the
 *      interface list and the reply of protocol 2; protocol 3's DROP_BEGIN,
 *      which only the host may send; WIN_LIST, seamless mode's window list)
 *      with fuzzed fields,
 *      split over 1-3 writes
 *   5  BAR0 write: u16 offset, u8 size, u64 value;  6  BAR0 read
 *   7  the host's side: clipboard to the guest, a drop, a status, a busy
 *      check; protocol 2 requests, their results, agent ip, a time sync;
 *      a batch of dropped files (protocol 3) and its progress
 *   8  poll;  9  device reset and set-up again (u32 features)
 *   10 the guest's port: take what the host sent (used receive buffers)
 *   11 snapshot section saved and loaded back
 */
#include "../control_stub.h"
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#define XFER "build/fuzz/agent-xfer"
#define NQ 6
static uint64_t bar;
static uint16_t aidx[NQ], qsz[NQ] = { 128, 128, 32, 32, 128, 128 };
static uint64_t qbase(int q) { return 0x100000u + 0x10000u * (uint64_t)q; }

static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | 6u << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | 6u << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void setup(uint64_t feat)
{
    cfg_wr(4, 2, 7);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat); mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    for (int q = 0; q < NQ; q++) {
        mw(0x16, 2, (uint64_t)q); mw(0x18, 2, qsz[q]); mw(0x1A, 2, (uint64_t)q);
        mw(0x20, 8, qbase(q)); mw(0x28, 8, qbase(q) + 0x8000); mw(0x30, 8, qbase(q) + 0xC000);
        static uint8_t z[0x1000];
        gpa_write(qbase(q) + 0x8000, z, 4 + 2u * qsz[q] + 2); gpa_write(qbase(q) + 0xC000, z, 4 + 8u * qsz[q] + 2);
        mw(0x1C, 2, 1);
        aidx[q] = 0;
    }
    mw(0x14, 1, 0x0F);
}
static void post(int q, const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    uint16_t base = (uint16_t)((aidx[q] * 4u) % qsz[q]);
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)((base + i + 1) % qsz[q]);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(qbase(q) + 16u * ((base + (uint32_t)i) % qsz[q]), e, 16);
    }
    gpa_write(qbase(q) + 0x8000 + 4 + 2u * (aidx[q] % qsz[q]), &base, 2);
    aidx[q]++;
    gpa_write(qbase(q) + 0x8000 + 2, &aidx[q], 2);
    mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
}
static uint32_t txslot;
static void port_write(int q, const uint8_t *b, uint32_t n)
{
    uint64_t a = 0x800000u + (uint64_t)(txslot++ % 8) * 0x11000;
    if (n > 0x11000) n = 0x11000;
    gpa_write(a, b, n);
    uint16_t fl = 0;
    post(q, &a, &n, &fl, 1);
}

static const uint8_t *p, *end;
static int more(size_t n) { return (size_t)(end - p) >= n; }
static uint8_t g8(void) { return more(1) ? *p++ : 0; }
static uint16_t g16(void) { uint16_t v = 0; if (more(2)) { memcpy(&v, p, 2); p += 2; } return v; }
static uint32_t g32(void) { uint32_t v = 0; if (more(4)) { memcpy(&v, p, 4); p += 4; } return v; }
static uint64_t g64(void) { uint64_t v = 0; if (more(8)) { memcpy(&v, p, 8); p += 8; } return v; }

static void empty_dir(void)
{
    DIR *d = opendir(XFER);
    struct dirent *e;
    char path[512];
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, "seed.bin")) continue;
        snprintf(path, sizeof path, "%s/%s", XFER, e->d_name);
        unlink(path);
    }
    if (d) closedir(d);
}

static uint8_t msg[AGP_CHUNK + 300];
static void agent_msg(void)
{
    uint8_t type = (uint8_t)(g8() % 17);
    uint32_t n = 0;
    uint8_t *b = msg + 8;
    switch (type) {
    case AGP_HELLO: agp_p16(b, g16() % 3); agp_p16(b + 2, 0); agp_p32(b + 4, g32()); n = 8 + (g8() % 70); memset(b + 8, 'n', n - 8); break;
    case AGP_CLIP_TEXT: n = g16() % 600; for (uint32_t i = 0; i < n; i++) b[i] = more(1) ? g8() : 'a'; break;
    case AGP_FILE_START: {
        agp_p32(b, g8() % 4); agp_p32(b + 4, 0); agp_p64(b + 8, g8() & 1 ? g64() : g16());
        uint32_t nl = g8();
        for (uint32_t i = 0; i < nl; i++) b[16 + i] = more(1) ? g8() : 'f';
        n = 16 + nl;
        break; }
    case AGP_FILE_DATA: agp_p32(b, g8() % 4); n = 4 + g16() % 3000; memset(b + 4, 0x5A, n - 4); break;
    case AGP_FILE_END: case AGP_FILE_CANCEL: agp_p32(b, g8() % 4); n = 4; break;
    case AGP_FILE_DONE: agp_p32(b, g8() % 8); agp_p32(b + 4, g8() % 10); n = 8; break;
    case AGP_INFO: {   /* id (small: it may be the one asked), count, interfaces with fuzzed lengths */
        agp_p32(b, g8() % 8);
        uint32_t cnt = g8() % 20;
        b[4] = (uint8_t)cnt; n = 5;
        for (uint32_t k = 0; k < cnt && n + 300 < AGP_INFO_MAX + 64; k++) {
            uint32_t nl = g8() % 70; b[n++] = (uint8_t)nl;
            for (uint32_t j = 0; j < nl; j++) b[n++] = more(1) ? g8() : 'e';
            uint32_t ml = g8() % 8; b[n++] = (uint8_t)ml;
            for (uint32_t j = 0; j < ml; j++) b[n++] = g8();
            uint32_t na = g8() % 10; b[n++] = (uint8_t)na;
            for (uint32_t j = 0; j < na; j++) {
                uint8_t fam = g8() % 8; b[n++] = fam; b[n++] = g8();
                uint32_t al = fam == 6 ? 16 : 4;
                for (uint32_t x = 0; x < al; x++) b[n++] = g8();
            }
        }
        break; }
    case AGP_REPLY: agp_p32(b, g8() % 8); agp_p16(b + 4, (uint16_t)(g8() % 14)); agp_p16(b + 6, (uint16_t)(g8() % 6)); n = 8; break;
    case AGP_DROP_BEGIN: agp_p32(b, g8() % 4); agp_p32(b + 4, g16()); n = 8; break;   /* the host's message, from the guest */
    case AGP_WIN_LIST: {   /* seamless: screen, count and rectangles fuzzed, the length to match */
        uint32_t cnt = g8() % 70;
        agp_p32(b, g32()); agp_p16(b + 4, g16()); agp_p16(b + 6, g16()); agp_p16(b + 8, cnt); agp_p16(b + 10, g8() & 0x80 ? 1 : 0);
        for (uint32_t i = 0; i < cnt * 4; i++) agp_p32(b + 12 + 4 * i, g8() & 1 ? g32() : g16());
        n = 12 + 16 * cnt;
        break; }
    default: n = g8(); memset(b, 0, n); break;
    }
    if (g8() & 1) n = (uint32_t)(n + (g8() % 5)) - 2u;   /* lengths a little off */
    if (n > sizeof msg - 8) n = 0;
    agp_put_hdr(msg, type, n);
    uint32_t total = 8 + n, s1 = more(2) ? g16() % (total + 1) : total;
    port_write(5, msg, s1);
    if (s1 < total) port_write(5, msg + s1, total - s1);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        mkdir("build/fuzz", 0755);
        mkdir(XFER, 0755);
        FILE *f = fopen(XFER "/seed.bin", "wb");
        if (f) { for (int i = 0; i < 70000; i++) fputc(i & 0xFF, f); fclose(f); }
        g_vser = 1;
        AgentCfg c = { XFER, AGENT_BOTH, AGENT_BOTH };
        agent_init(&c);
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    p = data; end = data + size;
    setup(g8() & 1 ? 0x100000002ull : ((uint64_t)g32() | 1ull << 32));
    while (more(1)) {
        switch (g8() % 12) {
        case 0: {
            uint8_t m[8];
            agp_p32(m, g8() & 0x80 ? g32() : g8() & 3); agp_p16(m + 4, g16() % 9); agp_p16(m + 6, g16() & 1 ? 1 : g16());
            port_write(3, m, (uint32_t)(g8() % 9));
            break; }
        case 1: {
            int q = g8() % NQ, n = 1 + g8() % 4;
            uint64_t a[4]; uint32_t l[4]; uint16_t fl[4];
            for (int i = 0; i < n; i++) { a[i] = g64() % (40u << 20); l[i] = g32(); fl[i] = (uint16_t)(g8() & 6); }
            post(q, a, l, fl, n);
            break; }
        case 2: {
            int q = g8() % NQ, n = g8() % 40;
            uint32_t sz = g16();
            uint16_t fl = (uint16_t)(g8() & 2);
            for (int i = 0; i < n; i++) {
                uint64_t a = 0x400000u + (uint64_t)i * 0x10000u;
                uint32_t l = sz;
                post(q, &a, &l, &fl, 1);
            }
            break; }
        case 3: {
            uint32_t n = g16() % 4096;
            static uint8_t b[4096];
            for (uint32_t i = 0; i < n; i++) b[i] = g8();
            port_write(5, b, n);
            break; }
        case 4: agent_msg(); break;
        case 5: { uint16_t off = g16(); uint8_t sz = (uint8_t)(1u << (g8() % 4)); mw(off % 0x4000, sz, g64()); break; }
        case 6: { uint16_t off = g16(); (void)mr(off % 0x4000, (int)(1u << (g8() % 4))); break; }
        case 7: {
            char err[128];
            switch (g8() % 11) {
            case 0: { char t[64]; uint32_t n = g8() % 64; for (uint32_t i = 0; i < n; i++) t[i] = (char)(g8() | 0x20); agent_clip_to_guest(t, n); break; }
            case 1: agent_send_name("seed.bin", err, sizeof err); break;
            case 2: agent_send_path(XFER "/seed.bin", err, sizeof err); break;
            case 3: { char s[4096]; agent_status(s, sizeof s); break; }
            case 4: { uint32_t id; agent_request(g8() % AGENT_REQ_N, g8() % 3, &id); break; }
            case 5: agent_result(g8() % AGENT_REQ_N, g8() % 8); break;
            case 6: { char s[4096]; agent_ip(s, 1 + g16() % sizeof s, 0); break; }
            case 7: agent_time_sync_soon(); host_sleep_ms(g16()); break;
            case 9: {   /* seamless mode: watch on/off, the list taken */
                static AgpWinList wl;
                static uint32_t wg;
                if (g8() & 1) agent_win_watch(g8() & 1);
                agent_win_list(&wl, &wg);
                break; }
            case 8: {   /* a drop of several files (protocol 3 batches), some missing */
                const char *ps[3] = { XFER "/seed.bin", XFER "/missing", XFER "/seed.bin" };
                AgentDropState ds;
                agent_send_paths(ps, 1 + g8() % 3, err, sizeof err);
                agent_drop_state(&ds);
                break; }
            default: { const char *why; uint32_t gen = 0; size_t n; agent_busy(&why); free(agent_clip_from_guest(&gen, &n)); break; }
            }
            break; }
        case 8: vser_poll(); break;
        case 9: setup((uint64_t)g32() | 1ull << 32); break;
        case 10: {   /* the guest takes what was sent: give used buffers back as they were */
            uint16_t ui;
            gpa_read(qbase(4) + 0xC000 + 2, &ui, 2);
            break; }
        default: {
            SnapBuf b = { 0 };
            snap_save_vser(&b);
            if (b.n > 12) { SnapRd r = { b.p + 12, b.n - 12, 0, 0 }; if (snap_load_vser(&r, 0)) { r.i = 0; snap_load_vser(&r, 1); } }
            free(b.p);
            break; }
        }
    }
    mw(0x14, 1, 0);   /* reset: the session ends, partial files go */
    empty_dir();
    return 0;
}
