/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * gpu.c - run_gpu_tests(): what a guest waits for when it talks to the
 * virtio GPU (1AF4:1050, OASIS virtio 1.2 section 5.7), the cost behind a
 * desktop that feels sluggish. Written from the specification; only the
 * control queue, polled, one request at a time, no interrupts.
 *
 *   gpu_cmd_rt        GET_DISPLAY_INFO: notify to answer (the device path)
 *   gpu_fence_rt      the same, fenced (a fence answered when done)
 *   gpu3d_submit_post an empty SUBMIT_3D: how long the notify itself keeps
 *                     the CPU from the guest (with the host GPU's work
 *                     waited for there, a whole render; queued, one exit)
 *   gpu3d_submit_rt   an empty SUBMIT_3D, fenced: to the fence's answer
 * The 3D ones need the VIRGL feature (vslop: -gpu3d on); otherwise n/a.
 *
 * The device's display stays as the firmware left it: no scanout is set,
 * so the screen remains the VGA framebuffer this program prints to. The
 * device's answers are trusted no more than needed: a used id is checked,
 * lengths are bounded by the buffer.
 */
#include "kernel.h"
#include "bench64.h"

void *kalloc_keep(uint64_t bytes);
void delay_us(uint64_t us);

static uint32_t pci_rd(int b, int d, int f, int off)
{
    outl(0xCF8, 0x80000000u | (uint32_t)b << 16 | (uint32_t)d << 11 | (uint32_t)f << 8 | (uint32_t)(off & 0xFC));
    return inl(0xCFC);
}
static int gb, gd, gf;
static uint32_t cfg(int off) { return pci_rd(gb, gd, gf, off); }

static uint8_t seen[32];
static int scan(int bus, int depth)
{
    if (depth > 8 || (seen[bus >> 3] >> (bus & 7)) & 1) return 0;
    seen[bus >> 3] |= (uint8_t)(1 << (bus & 7));
    for (int d = 0; d < 32; d++)
        for (int f = 0; f < 8; f++) {
            uint32_t id = pci_rd(bus, d, f, 0);
            if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) { if (!f) break; continue; }
            uint8_t ht = (uint8_t)(pci_rd(bus, d, f, 0x0C) >> 16);
            if (id == 0x10501AF4u && (ht & 0x7F) == 0) { gb = bus; gd = d; gf = f; return 1; }
            if ((ht & 0x7F) == 1) {
                int sec = (int)((pci_rd(bus, d, f, 0x18) >> 8) & 0xFF);
                if (sec > bus && scan(sec, depth + 1)) return 1;
            }
            if (!f && !(ht & 0x80)) break;
        }
    return 0;
}

static uint64_t bar(int i)
{
    if (i < 0 || i > 5) return 0;
    uint32_t lo = cfg(0x10 + 4 * i);
    if (lo & 1) return 0;                                   /* an I/O BAR: not for these */
    uint64_t a = lo & ~0xFu;
    if (((lo >> 1) & 3) == 2 && i < 5) a |= (uint64_t)cfg(0x14 + 4 * i) << 32;
    return a;
}

static volatile uint8_t *com, *ntf;
static uint32_t ntf_mult;
static uint64_t ntf_len;
static uint8_t c8(int o) { return com[o]; }
static uint16_t c16(int o) { return *(volatile uint16_t *)(com + o); }
static uint32_t c32(int o) { return *(volatile uint32_t *)(com + o); }
static void w8(int o, uint8_t v) { com[o] = v; }
static void w16(int o, uint16_t v) { *(volatile uint16_t *)(com + o) = v; }
static void w32(int o, uint32_t v) { *(volatile uint32_t *)(com + o) = v; }
static void w64(int o, uint64_t v) { w32(o, (uint32_t)v); w32(o + 4, (uint32_t)(v >> 32)); }

static int caps(void)
{
    com = ntf = 0;
    if (!(cfg(0x04) & (1u << 20))) return -1;
    int p = (int)(cfg(0x34) & 0xFC);
    for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
        uint32_t h = cfg(p);
        if ((h & 0xFF) == 0x09 && ((h >> 16) & 0xFF) >= 16) {
            int type = (int)((h >> 24) & 0xFF);
            uint32_t off = cfg(p + 8), len = cfg(p + 12);
            uint64_t b = bar((int)(cfg(p + 4) & 0xFF));
            if (b && len && len <= (1u << 24)) {
                if (type == 1 && len >= 0x38 && !com) com = mmio_map(b + off, len);
                if (type == 2 && ((h >> 16) & 0xFF) >= 20 && !ntf) {
                    ntf = mmio_map(b + off, len); ntf_mult = cfg(p + 16); ntf_len = len;
                }
            }
        }
        p = (int)((h >> 8) & 0xFC);
    }
    return com && ntf ? 0 : -1;
}

/* the control queue: two descriptors (request, answer), legacy layout */
struct vdesc { uint64_t addr; uint32_t len; uint16_t flags, next; };
#define QN 16
static volatile struct vdesc *desc;
static volatile uint16_t *avail, *used, *qnotify;
static uint16_t avail_idx, last_used;
static uint8_t *req, *rsp;
#define REQ_MAX 256
#define RSP_MAX 1024

static int up, has3d;
static char why_not[64];

static int setup(void)
{
    if (!scan(0, 0)) { b_snprintf(why_not, sizeof why_not, "no virtio GPU"); return -1; }
    uint32_t cmd = cfg(0x04) & 0xFFFF;
    outl(0xCF8, 0x80000000u | (uint32_t)gb << 16 | (uint32_t)gd << 11 | (uint32_t)gf << 8 | 0x04);
    outl(0xCFC, cmd | 0x6);                                 /* memory space, bus master */
    if (caps()) { b_snprintf(why_not, sizeof why_not, "virtio GPU: no modern interface"); return -1; }
    w8(0x14, 0);
    for (int i = 0; i < 100 && c8(0x14); i++) delay_us(1000);
    w8(0x14, 1); w8(0x14, 3);                               /* ACKNOWLEDGE, DRIVER */
    w32(0x00, 1);
    uint32_t hi = c32(0x04);
    w32(0x00, 0);
    uint32_t lo = c32(0x04);
    if (!(hi & 1)) { b_snprintf(why_not, sizeof why_not, "virtio GPU: no VERSION_1"); return -1; }
    has3d = (int)(lo & 1);                                  /* VIRTIO_GPU_F_VIRGL */
    w32(0x08, 0); w32(0x0C, lo & 1);
    w32(0x08, 1); w32(0x0C, 1);
    w8(0x14, 3 | 8);
    if (!(c8(0x14) & 8)) { b_snprintf(why_not, sizeof why_not, "virtio GPU: features refused"); return -1; }
    w16(0x16, 0);
    uint16_t max = c16(0x18);
    if (max < QN) { b_snprintf(why_not, sizeof why_not, "virtio GPU: queue too small"); return -1; }
    uint8_t *r = kalloc_keep(8192 + REQ_MAX + RSP_MAX);
    if (!r) { b_snprintf(why_not, sizeof why_not, "out of memory"); return -1; }
    desc = (volatile struct vdesc *)r;
    avail = (volatile uint16_t *)(r + 16 * QN);
    used = (volatile uint16_t *)(r + 4096);
    req = r + 8192;
    rsp = req + REQ_MAX;
    avail[0] = 1;                                           /* no interrupts: polled */
    w16(0x18, QN);
    w16(0x1A, 0xFFFF);
    w64(0x20, (uint64_t)(uintptr_t)desc);
    w64(0x28, (uint64_t)(uintptr_t)avail);
    w64(0x30, (uint64_t)(uintptr_t)used);
    uint64_t at = (uint64_t)c16(0x1E) * ntf_mult;
    if (at + 2 > ntf_len) { b_snprintf(why_not, sizeof why_not, "virtio GPU: bad notify offset"); return -1; }
    qnotify = (volatile uint16_t *)(ntf + at);
    w16(0x1C, 1);
    w8(0x14, 0x0F);                                         /* DRIVER_OK */
    return 0;
}

/* Hand the request (len bytes in req) over; with timed, the ticks the
 * notify took. */
static uint64_t post(uint32_t len, int timed)
{
    desc[0].addr = (uint64_t)(uintptr_t)req; desc[0].len = len; desc[0].flags = 1; desc[0].next = 1;
    desc[1].addr = (uint64_t)(uintptr_t)rsp; desc[1].len = RSP_MAX; desc[1].flags = 2; desc[1].next = 0;
    avail[2 + avail_idx % QN] = 0;
    __asm__ volatile("" ::: "memory");
    avail[1] = ++avail_idx;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t t0 = timed ? rdtsc() : 0;
    *qnotify = 0;
    return timed ? rdtsc() - t0 : 0;
}
/* the answer's type; 0 = none within a second (or a bad id) */
static uint32_t answer(void)
{
    uint64_t lim = rdtsc() + (uint64_t)tsc_hz;
    while (used[1] == last_used) { if (rdtsc() > lim) return 0; cpu_relax(); }
    __asm__ volatile("" ::: "memory");
    /* used ring element: id, len (8 bytes) after the 4-byte header */
    volatile uint32_t *e = (volatile uint32_t *)((volatile uint8_t *)used + 4 + 8u * (last_used % QN));
    uint32_t id = e[0], len = e[1];
    last_used++;
    if (id != 0 || len < 24 || len > RSP_MAX) return 0;
    return *(volatile uint32_t *)rsp;
}

static void hdr(uint32_t type, int fence, uint32_t ctx)
{
    kmemset(req, 0, REQ_MAX);
    *(uint32_t *)req = type;
    if (fence) { *(uint32_t *)(req + 4) = 1; *(uint64_t *)(req + 8) = avail_idx + 1u; }
    *(uint32_t *)(req + 16) = ctx;
}
#define CMD_DISPLAY_INFO 0x0100u
#define CMD_CTX_CREATE   0x0200u
#define CMD_SUBMIT_3D    0x0207u
#define OK_NODATA        0x1100u
#define OK_DISPLAY_INFO  0x1101u
#define CTX 7u

static int failed;                                          /* a wrong answer: the rest n/a */
static uint64_t f_info(void *c, uint64_t n)
{
    int fence = (int)(uintptr_t)c;
    for (uint64_t i = 0; i < n && !failed; i++) {
        hdr(CMD_DISPLAY_INFO, fence, 0);
        post(24, 0);
        if (answer() != OK_DISPLAY_INFO) failed = 1;
    }
    return 0;
}
static uint64_t f_submit(void *c, uint64_t n)
{
    (void)c;
    for (uint64_t i = 0; i < n && !failed; i++) {
        hdr(CMD_SUBMIT_3D, 1, CTX);                         /* size 0: an empty stream */
        post(32, 0);
        if (answer() != OK_NODATA) failed = 1;
    }
    return 0;
}

static double per_op(b_fn f, void *c)
{
    double r = b_rate(f, c, b_seconds);
    return r > 0 && !failed ? 1e9 / r : B_NAV;
}
static double na(const char *why)
{
    int i = 0;
    for (; i < (int)sizeof b_note - 1 && why[i]; i++) b_note[i] = why[i];
    b_note[i] = 0;
    return B_NAV;
}
static int ready(void) { return up > 0 && !failed; }
static const char *reason(void) { return failed ? "the GPU answered wrongly" : why_not; }

static double t_cmd(const btest *t) { (void)t; return ready() ? per_op(f_info, 0) : na(reason()); }
static double t_fence(const btest *t) { (void)t; return ready() ? per_op(f_info, (void *)1) : na(reason()); }
static int ctx_made;
static int ctx3d(void)
{
    if (ctx_made) return ctx_made > 0;
    hdr(CMD_CTX_CREATE, 0, CTX);
    *(uint32_t *)(req + 24) = 5;
    memcpy(req + 32, "bench", 5);
    post(96, 0);
    ctx_made = answer() == OK_NODATA ? 1 : -1;
    return ctx_made > 0;
}
static double t_post(const btest *t)
{
    (void)t;
    if (!ready()) return na(reason());
    if (!has3d) return na("no 3D (vslop: -gpu3d on)");
    if (!ctx3d()) return na("3D context refused");
    uint64_t ticks = 0, n = 0, end = rdtsc() + (uint64_t)(tsc_hz * b_seconds);
    while (rdtsc() < end && !failed) {
        hdr(CMD_SUBMIT_3D, 0, CTX);
        ticks += post(32, 1);
        if (answer() != OK_NODATA) failed = 1;
        n++;
        /* untimed: a fenced command answers once the stream has run, so the
         * next submit finds the renderer idle (else this measures how fast
         * the renderer works through a full queue, not the notify) */
        hdr(CMD_DISPLAY_INFO, 1, 0);
        post(24, 0);
        if (answer() != OK_DISPLAY_INFO) failed = 1;
    }
    return n && !failed ? (double)ticks / (double)n * 1e9 / tsc_hz : na(reason());
}
static double t_submit(const btest *t)
{
    (void)t;
    if (!ready()) return na(reason());
    if (!has3d) return na("no 3D (vslop: -gpu3d on)");
    if (!ctx3d()) return na("3D context refused");
    return per_op(f_submit, 0);
}

void run_gpu_tests(void)
{
    up = setup() == 0 ? 1 : -1;
    static const btest list[] = {
        { "gpu_cmd_rt",        "ns", t_cmd, 0, 0 },
        { "gpu_fence_rt",      "ns", t_fence, 0, 0 },
        { "gpu3d_submit_post", "ns", t_post, 0, 0 },
        { "gpu3d_submit_rt",   "ns", t_submit, 0, 0 },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_run(&list[i]);
    if (up > 0) w8(0x14, 0);                                /* reset: the device as the firmware left it */
}
