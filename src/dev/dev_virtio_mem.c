/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_mem.c - see dev_virtio_mem.h. */
#include "dev/dev_virtio_mem.h"
#include "dev/dev_virtio.h"
#include "dev/dev_pci.h"
#include "core/guest_mem.h"

uint64_t g_mem_max, g_mem_now;
const VmemPlat *vmem_plat;

#define F_UNPLUGGED_INACCESSIBLE (1ull << 1)
enum { REQ_PLUG, REQ_UNPLUG, REQ_UNPLUG_ALL, REQ_STATE };
enum { RESP_ACK, RESP_NACK, RESP_BUSY, RESP_ERROR };
enum { STATE_PLUGGED, STATE_UNPLUGGED, STATE_MIXED };
#define REQ_LEN  24u
#define RESP_LEN 10u

/* Everything below is under LOCK(). */
static struct {
    VirtioDev v;
    uint64_t asked, before;        /* requested_size; what it was before the last change */
    uint32_t non;                  /* blocks plugged (GPA_HOT_ON or _LEAVING) */
    /* The request being worked on: blocks [at, end), one after the other.
     * Unplugging skips blocks that were not there (UNPLUG_ALL). */
    struct {
        int on, unplug, quiet;     /* quiet: no answer (the driver was reset) */
        uint32_t first, at, end;
        uint64_t rel;              /* unplugging: bytes of block `at` given back; 0: still in the guest */
    } op;
    int more;                      /* requests may be left in the ring */
    int waker;                     /* vmem_waker() runs */
    int refused;
    uint64_t grown, shrunk;        /* blocks, since the start */
    int snap_state;                /* the last VMM0 section held the device */
} vm;
static VioChain vm_ch;             /* the chain of vm.op, or of a request answered at once */

/* ------------------------------------------------------------ options */
#define MBU(x) ((unsigned long long)((x) >> 20))
void vmem_options(void)
{
    uint64_t start = gpa_total();
    if (!g_mem_max) {
        if (g_mem_now) vlog(LOG_WARN, "-mem-now needs -mem-max: the memory stays at -m's %llu MB", MBU(start));
        g_mem_now = 0;
        return;
    }
    if (g_mem_max < start) die("-mem-max %llu is below the memory the VM starts with (-m %llu)", MBU(g_mem_max), MBU(start));
    uint64_t room = g_mem_max - start, blk = VMEM_BLOCK_MIN;
    while (room / blk > GPA_HOT_BLOCKS) blk <<= 1;
    uint64_t step = blk > VMEM_ALIGN ? blk : VMEM_ALIGN;
    room -= room % step;
    if (!room) {
        if (g_mem_max > start) vlog(LOG_WARN, "-mem-max: less than %llu MB above -m: the memory stays at %llu MB", MBU(step), MBU(start));
        g_mem_max = g_mem_now = 0;
        return;
    }
    if (start + room != g_mem_max) vlog(LOG_NOTE, "-mem-max: %llu MB (in steps of %llu MB above -m)", MBU(start + room), MBU(step));
    g_mem_max = start + room;
    if (g_mem_now && (g_mem_now < start || g_mem_now > g_mem_max)) {
        uint64_t to = g_mem_now < start ? start : g_mem_max;
        vlog(LOG_WARN, "-mem-now %llu is not between -m and -mem-max: %llu MB", MBU(g_mem_now), MBU(to));
        g_mem_now = to;
    }
}

/* ------------------------------------------------------------- blocks */
static uint64_t blk(void) { return 1ull << gpa_hot.shift; }
static uint64_t blk_gpa(uint32_t i) { return gpa_hot.base + ((uint64_t)i << gpa_hot.shift); }
static uint8_t *blk_host(uint32_t i) { return gpa_hot.host + ((uint64_t)i << gpa_hot.shift); }
static uint64_t plugged(void) { return (uint64_t)vm.non << gpa_hot.shift; }

static void put64(uint8_t *p, uint64_t x) { memcpy(p, &x, 8); }
static void cfg_update(void)
{
    uint8_t *c = vm.v.devcfg;
    memset(c, 0, 56);
    put64(c, blk());                   /* block_size; node_id 0 */
    put64(c + 16, gpa_hot.base);       /* addr */
    put64(c + 24, gpa_hot.size);       /* region_size */
    put64(c + 32, gpa_hot.size);       /* usable_region_size */
    put64(c + 40, plugged());
    put64(c + 48, vm.asked);           /* requested_size */
    vm.v.cfg_gen++;                    /* a driver between two halves of a field reads them again */
}
static int driver_on(void) { return vm.v.pci && (vm.v.status & VIRTIO_S_DRIVER_OK) && !(vm.v.status & VIRTIO_S_NEEDS_RST); }
static void ask(uint64_t bytes)
{
    vm.asked = bytes;
    cfg_update();
    if (driver_on()) vio_irq_config(&vm.v);
}

static int blk_plug(uint32_t i)
{
    if (!vmem_plat->plug(i, blk_host(i), blk_gpa(i), blk())) return 0;
    gpa_hot.st[i] = GPA_HOT_ON;
    vm.non++; vm.grown++;
    return 1;
}
/* A step of taking block i away (GPA_HOT_LEAVING): out of the guest, then
 * VMEM_PIECE after VMEM_PIECE back to the host. 1 = done, 0 = more to do,
 * -1: the hypervisor kept the mapping (nothing changed). */
static int blk_unplug_step(uint32_t i, uint64_t *rel)
{
    if (!*rel && !vmem_plat->unmap(i, blk_gpa(i), blk())) return -1;
    uint64_t n = blk() - *rel < VMEM_PIECE ? blk() - *rel : VMEM_PIECE;
    vmem_plat->release(blk_host(i) + *rel, n);
    *rel += n;
    if (*rel < blk()) return 0;
    *rel = 0;
    gpa_hot.st[i] = GPA_HOT_OFF;
    vm.non--; vm.shrunk++;
    return 1;
}
/* All of block i at once (no guest runs). 0 = it stays. */
static int blk_drop(uint32_t i)
{
    uint64_t rel = 0;
    int r;
    if (gpa_hot.pin[i]) return 0;
    gpa_hot.st[i] = GPA_HOT_LEAVING;
    while (!(r = blk_unplug_step(i, &rel))) { }
    if (r < 0) gpa_hot.st[i] = GPA_HOT_ON;
    return r > 0;
}

/* The host has `bytes` to give, and VMEM_HOST_KEEP besides */
static int host_has(uint64_t bytes, char *why, size_t n)
{
    uint64_t a = vmem_plat->avail();
    if (a && a >= VMEM_HOST_KEEP && a - VMEM_HOST_KEEP >= bytes) return 1;
    if (!a) snprintf(why, n, "the host does not say how much memory it has free");
    else snprintf(why, n, "the host has %llu MB of memory free; %llu MB more for the guest need %llu MB", MBU(a), MBU(bytes), MBU(bytes + VMEM_HOST_KEEP));
    return 0;
}

/* ----------------------------------------------------------- requests */
static void answer(uint16_t type, uint16_t state)
{
    uint8_t b[RESP_LEN] = { 0 };
    if (!driver_on()) return;          /* it broke the rules meanwhile */
    memcpy(b, &type, 2);
    memcpy(b + 8, &state, 2);
    uint32_t w = (uint32_t)vio_write(&vm.v, &vm_ch, 0, b, sizeof b);
    virtq_push_id(&vm.v, 0, vm_ch.head, w);
}

/* The host refused a block: this growth is over. The driver is asked for
 * the size before it (or, that one no smaller, for what it has). */
static void growth_failed(const char *why)
{
    uint64_t to = vm.before < vm.asked ? vm.before : plugged();
    vlog(LOG_WARN, "virtio-mem: %s: the guest's memory goes back to %llu MB", why, MBU(gpa_total() + to));
    vm.refused = 1;
    vm.before = to;
    ask(to);
}

/* The host has less free than the driver was offered: the offer shrinks to
 * what fits, in whole VMEM_ALIGN (Linux adds no less). At the start
 * (-mem-now) the offer is made before anyone asked the host, and 2 GB of
 * 6 are better than none. 0 = nothing fits, or no more than before. */
static int growth_fits(void)
{
    uint64_t a = vmem_plat->avail(), had = vm.before < vm.asked ? vm.before : plugged();
    uint64_t to = plugged() + (a > VMEM_HOST_KEEP ? a - VMEM_HOST_KEEP : 0);
    to -= to % VMEM_ALIGN;
    if (to <= had || to <= plugged() || to >= vm.asked) return 0;
    vlog(LOG_WARN, "virtio-mem: the host has %llu MB of memory free: the guest gets %llu MB, not %llu MB", MBU(a),
         MBU(gpa_total() + to), MBU(gpa_total() + vm.asked));
    vm.refused = 1;
    ask(to);
    return 1;
}

/* One step of the running request; 1 = it is over (and answered). */
static int op_step(void)
{
    if (vm.op.at < vm.op.end && !vm.op.unplug) {
        if (blk_plug(vm.op.at)) { vm.op.at++; return 0; }
        /* what this request plugged goes again; then the answer is BUSY */
        for (uint32_t i = vm.op.first; i < vm.op.at; i++) (void)blk_drop(i);
        vm.op.on = 0;
        answer(RESP_BUSY, 0);
        growth_failed("the host has no memory for a block");
        return 1;
    }
    if (vm.op.at < vm.op.end) {
        uint32_t i = vm.op.at;
        if (gpa_hot.st[i] != GPA_HOT_LEAVING) { vm.op.at++; return 0; }
        int r = blk_unplug_step(i, &vm.op.rel);
        if (r > 0) vm.op.at++;
        if (r >= 0) return 0;
        for (; i < vm.op.end; i++) if (gpa_hot.st[i] == GPA_HOT_LEAVING) gpa_hot.st[i] = GPA_HOT_ON;
        vm.op.on = 0;
        vlog(LOG_WARN, "virtio-mem: the hypervisor did not take a block out of the guest; it stays");
        cfg_update();
        if (!vm.op.quiet) answer(RESP_ERROR, 0);
        return 1;
    }
    vm.op.on = 0;
    cfg_update();
    if (!vm.op.quiet) answer(RESP_ACK, 0);
    return 1;
}

static void op_start(int unplug, uint32_t first, uint32_t end)
{
    memset(&vm.op, 0, sizeof vm.op);
    vm.op.on = 1; vm.op.unplug = unplug;
    vm.op.first = vm.op.at = first; vm.op.end = end;
    if (unplug)   /* from here on no address in them is RAM for vslop */
        for (uint32_t i = first; i < end; i++) if (gpa_hot.st[i] == GPA_HOT_ON) gpa_hot.st[i] = GPA_HOT_LEAVING;
}

/* The request in vm_ch: answered at once, or vm.op started. 0 = the driver
 * broke the rules. */
static int request(void)
{
    uint8_t q[REQ_LEN];
    if (vm_ch.rd_len < REQ_LEN || vm_ch.wr_len < RESP_LEN) { vio_bad(&vm.v, "memory request too short"); return 0; }
    if (vio_read(&vm.v, &vm_ch, 0, q, sizeof q) != sizeof q) { vio_bad(&vm.v, "memory request outside RAM"); return 0; }
    uint16_t type, count;
    uint64_t addr;
    memcpy(&type, q, 2); memcpy(&addr, q + 8, 8); memcpy(&count, q + 16, 2);
    if (type == REQ_UNPLUG_ALL) {
        for (uint32_t i = 0; i < gpa_hot.nblk; i++) if (gpa_hot.pin[i]) { answer(RESP_BUSY, 0); return 1; }
        op_start(1, 0, gpa_hot.nblk);
        return 1;
    }
    if (type > REQ_STATE) { answer(RESP_ERROR, 0); return 1; }
    uint64_t o = addr - gpa_hot.base, first = o >> gpa_hot.shift;   /* wrapped below the base: refused as too far */
    if (addr < gpa_hot.base || (o & (blk() - 1)) || !count || first >= gpa_hot.nblk || count > gpa_hot.nblk - first) {
        answer(RESP_ERROR, 0);
        return 1;
    }
    uint32_t a = (uint32_t)first, end = a + count, on = 0, pins = 0;
    for (uint32_t i = a; i < end; i++) { on += gpa_hot.st[i] != GPA_HOT_OFF; pins += gpa_hot.pin[i] != 0; }
    if (type == REQ_STATE) answer(RESP_ACK, on == count ? STATE_PLUGGED : on ? STATE_MIXED : STATE_UNPLUGGED);
    else if (type == REQ_UNPLUG) {
        if (on != count) answer(RESP_ERROR, 0);
        else if (pins) answer(RESP_BUSY, 0);
        else op_start(1, a, end);
    } else if (on) answer(RESP_ERROR, 0);
    else if (((uint64_t)count << gpa_hot.shift) > vm.asked || plugged() > vm.asked - ((uint64_t)count << gpa_hot.shift)) answer(RESP_NACK, 0);
    else {
        char why[200];
        if (host_has(vm.asked - plugged(), why, sizeof why)) { op_start(0, a, end); return 1; }
        answer(RESP_BUSY, 0);   /* the driver looks at the new size and asks again */
        if (!growth_fits()) growth_failed(why);
    }
    return 1;
}

/* While a request is worked on: CPU 0's loop comes back for the next slice
 * within a millisecond or so, and the guest runs in between. */
static void vmem_waker(void *arg)
{
    (void)arg;
    for (;;) {
        host_sleep_ms(1);
        LOCK();
        int on = vm.waker = vm.more;
        UNLOCK();
        if (!on) return;
        kick();
    }
}

static void vmem_run(void)
{
    uint64_t t0 = host_ns();
    int any = 0, left = 0;
    for (uint32_t k = 0; k < VMEM_QSIZE; ) {
        if (vm.op.on) {
            if (host_ns() - t0 >= VMEM_SLICE_NS) { left = 1; break; }
            if (op_step()) { any = 1; k++; }
            continue;
        }
        if (!driver_on() || !vio_dma_ok(&vm.v)) break;
        if (host_ns() - t0 >= VMEM_SLICE_NS) { left = virtq_avail_n(&vm.v, 0) != 0; break; }
        if (virtq_pop(&vm.v, 0, &vm_ch) <= 0 || !request()) break;
        if (!vm.op.on) { any = 1; k++; }
    }
    if (any && driver_on()) virtq_kick_guest(&vm.v, 0);
    vm.more = left || vm.op.on || (driver_on() && virtq_avail_n(&vm.v, 0));
    if (vm.more && !vm.waker) {
        if (host_thread(vmem_waker, NULL)) vm.waker = 1;
        else kick();
    }
}
static void vmem_notify(VirtioDev *v, int q) { (void)v; if (!q) vmem_run(); }
void vmem_poll(void) { if (vm.more) vmem_run(); }

void vmem_settle(void)
{
    if (!gpa_hot.size || !vm.op.on) return;
    while (!op_step()) { }
    if (driver_on()) virtq_kick_guest(&vm.v, 0);
}
/* Finished without an answer: the ring it came from is gone, or about to be */
static void settle_quiet(void)
{
    if (!vm.op.on) return;
    if (!vm.op.unplug) { vm.op.on = 0; cfg_update(); return; }
    vm.op.quiet = 1;
    while (!op_step()) { }
}

/* The driver's reset (status 0) or the machine's: blocks stay (virtio 1.2
 * 5.15.5); a request goes on without its answer. */
static void vmem_dev_reset(VirtioDev *v)
{
    (void)v;
    if (vm.op.on && !vm.op.unplug) vm.op.on = 0;
    vm.op.quiet = 1;
    vm.more = vm.op.on;
    cfg_update();
}

/* ------------------------------------------------------------ control */
int vmem_info(VmemInfo *o)
{
    memset(o, 0, sizeof *o);
    o->start = o->now = o->asked = o->max = gpa_total();
    if (!gpa_hot.size) return 0;
    o->now += plugged();
    o->asked += vm.asked;
    o->max += gpa_hot.size;
    o->block = blk();
    o->driver = driver_on();
    o->refused = vm.refused;
    return 1;
}
int vmem_ask(uint64_t bytes, char *why, size_t whyn)
{
    uint64_t start = gpa_total();
    if (!gpa_hot.size) return snprintf(why, whyn, "the VM was started without a maximum (-mem-max; Settings, System)"), 0;
    if (bytes < start) return snprintf(why, whyn, "%llu MB is what the VM starts with (-m): less only at its next start", MBU(start)), 0;
    uint64_t want = bytes - start;
    if (want > gpa_hot.size) return snprintf(why, whyn, "the maximum is %llu MB (-mem-max)", MBU(start + gpa_hot.size)), 0;
    want = (want + blk() - 1) & ~(blk() - 1);   /* the size is whole blocks: still within it */
    if (want > plugged() && !host_has(want - plugged(), why, whyn)) return 0;
    vm.refused = 0;
    if (want == vm.asked) return 1;
    vm.before = vm.asked;
    ask(want);
    return 1;
}
void vmem_stat(char *out, size_t n)
{
    VmemInfo i;
    LOCK();
    if (vmem_info(&i))
        snprintf(out, n, "virtio-mem: %llu MB now, %llu MB asked for (%llu to %llu MB, blocks of %llu MB), %s%s", MBU(i.now), MBU(i.asked),
                 MBU(i.start), MBU(i.max), MBU(i.block), i.driver ? "driver running" : "no driver in the guest",
                 i.refused ? ", the host had too little memory for the last growth" : "");
    else snprintf(out, n, "virtio-mem: none");
    UNLOCK();
}

/* -------------------------------------------------------------- setup */
/* A machine reset (and the start): the VM is not there, so every block
 * goes; the renderer let go of its pointers when virtio-gpu was reset,
 * which registered before this device. */
static void vmem_pci_add(void)
{
    settle_quiet();
    for (uint32_t i = 0; i < gpa_hot.nblk; i++)
        if (gpa_hot.st[i] == GPA_HOT_ON && !blk_drop(i)) vlog(LOG_WARN, "virtio-mem: a block is still in use after a reset");
    vm.refused = 0;
    virtio_pci_add(&vm.v);
    if (vm.v.pci) vm.v.pci->snap_optional = 1;
}

void virtio_mem_register(void)
{
    if (!g_mem_max) return;
    char why[200] = "this build cannot";
    uint64_t room = g_mem_max - gpa_total(), bs = VMEM_BLOCK_MIN;
    while (room / bs > GPA_HOT_BLOCKS) bs <<= 1;
    memset(&gpa_hot, 0, sizeof gpa_hot);
    memset(&vm, 0, sizeof vm);
    while (1ull << gpa_hot.shift < bs) gpa_hot.shift++;
    gpa_hot.nblk = (uint32_t)(room / bs);
    /* always a gap after the memory above 4 GB: no buffer of the guest
     * then runs from one into the other */
    uint64_t to = bs > (1ull << 30) ? bs : 1ull << 30;
    gpa_hot.base = ((RAM_HIGH_BASE + ram_high) / to + 1) * to;
    gpa_hot.host = vmem_plat ? vmem_plat->reserve(room, gpa_hot.base + room, gpa_hot.nblk, why, sizeof why) : NULL;
    if (!gpa_hot.host) die("-mem-max %llu: %s", MBU(g_mem_max), why);
    gpa_hot.size = room;
    vm.asked = vm.before = g_mem_now > gpa_total() ? (g_mem_now - gpa_total() + bs - 1) & ~(bs - 1) : 0;
    VirtioDev *v = &vm.v;
    v->slot = VMEM_SLOT;
    v->virtio_id = 24;
    v->class_rev = 0xFF000001u;                        /* other */
    v->bar = 0;
    v->nq = 1;
    v->qmax[0] = VMEM_QSIZE;
    v->dev_features = F_UNPLUGGED_INACCESSIBLE;
    v->devcfg_len = 56;
    v->queue_notify = vmem_notify;
    v->devcfg_write = NULL;                            /* read-only */
    v->dev_reset = vmem_dev_reset;
    v->ctx = &vm;
    cfg_update();
    virtio_register(v);
    pci_add_device(vmem_pci_add);
}

/* ---------------------------------------------------------- snapshots */
int vmem_plugged(uint32_t *first, uint32_t *n)
{
    uint32_t i = *first;
    while (i < gpa_hot.nblk && gpa_hot.st[i] != GPA_HOT_ON) i++;
    *first = i;
    for (*n = 0; i < gpa_hot.nblk && gpa_hot.st[i] == GPA_HOT_ON; i++) ++*n;
    return *n != 0;
}
/* The region, then a byte of bits for every 8 blocks */
static void region_put(SnapBuf *b)
{
    snap_pu64(b, gpa_hot.base); snap_pu64(b, gpa_hot.size);
    snap_pu32(b, gpa_hot.shift); snap_pu32(b, gpa_hot.nblk);
    for (uint32_t i = 0; i < gpa_hot.nblk; i += 8) {
        uint8_t m = 0;
        for (uint32_t k = 0; k < 8 && i + k < gpa_hot.nblk; k++) m |= (uint8_t)((gpa_hot.st[i + k] == GPA_HOT_ON) << k);
        snap_pu8(b, m);
    }
}
static int region_get(SnapRd *r, uint8_t *there, uint32_t *non)
{
    uint64_t base, size;
    uint32_t shift, nblk;
    *non = 0;
    if (!snap_gu64(r, &base) || !snap_gu64(r, &size) || !snap_gu32(r, &shift) || !snap_gu32(r, &nblk)) return 0;
    if (base != gpa_hot.base || size != gpa_hot.size || shift != gpa_hot.shift || nblk != gpa_hot.nblk)
        return snap_fail("the snapshot's VM could be given %llu MB of memory in all while it runs, this one %llu MB: start it with that -mem-max",
                         MBU(gpa_total() + size), MBU(gpa_total() + gpa_hot.size));
    for (uint32_t i = 0; i < nblk; i += 8) {
        uint8_t m;
        if (!snap_gu8(r, &m) || (nblk - i < 8 && m >> (nblk - i))) return 0;
        for (uint32_t k = 0; k < 8 && i + k < nblk; k++) { there[i + k] = m >> k & 1; *non += there[i + k]; }
    }
    return 1;
}
uint32_t vmem_hram_head_len(void) { return 24 + (gpa_hot.nblk + 7) / 8; }
void vmem_hram_head(SnapBuf *b) { region_put(b); }
void vmem_snap_begin(void) { memset(gpa_hot.snap, 0, sizeof gpa_hot.snap); gpa_hot.snap_on = gpa_hot.size != 0; }
void vmem_snap_end(void) { gpa_hot.snap_on = 0; }
int vmem_hram_check(SnapRd *r, uint64_t *bytes)
{
    uint32_t non;
    if (!region_get(r, gpa_hot.snap, &non) || !non) return 0;
    *bytes = (uint64_t)non << gpa_hot.shift;
    return 1;
}
int vmem_hram_plug(void)
{
    settle_quiet();
    if (!gpa_hot.snap_on) return 1;
    for (uint32_t i = 0; i < gpa_hot.nblk; i++)
        if (gpa_hot.snap[i] && gpa_hot.st[i] != GPA_HOT_ON && !blk_plug(i))
            return snap_fail("the host has no memory for what the snapshot's guest had been given");
    return 1;
}
/* A load is applied: the blocks the snapshot does not have go. Those the
 * renderer had pointers into are free now: virtio-gpu's section is before
 * this one. */
static void drop_others(void)
{
    for (uint32_t i = 0; i < gpa_hot.nblk; i++)
        if (gpa_hot.st[i] == GPA_HOT_ON && !gpa_hot.snap[i] && !blk_drop(i))
            vlog(LOG_WARN, "virtio-mem: snapshot load: a block is still in use and stays");
}

void snap_save_vmem(SnapBuf *out)
{
    if (!gpa_hot.size) return;   /* without -mem-max a snapshot is as every vslop writes it */
    SnapBuf b = { 0 };
    region_put(&b);
    snap_pu64(&b, vm.asked);
    snap_put_vio(&b, &vm.v);
    snap_section(out, SNAP_T_VMEM, &b);
}
int snap_vmem_had_state(void) { return vm.snap_state; }
int snap_load_vmem(SnapRd *r, int apply)
{
    static uint8_t there[GPA_HOT_BLOCKS];
    uint64_t asked, need = 0;
    uint32_t non;
    char why[200];
    vm.snap_state = 0;
    if (!region_get(r, there, &non) || !snap_gu64(r, &asked)) return 0;
    if (asked > gpa_hot.size || (asked & (blk() - 1)) || memcmp(there, gpa_hot.snap, gpa_hot.nblk)) return 0;   /* HRM0's blocks */
    if (!apply) {
        for (uint32_t i = 0; i < gpa_hot.nblk; i++) need += there[i] && gpa_hot.st[i] == GPA_HOT_OFF ? blk() : 0;
        if (need && !host_has(need, why, sizeof why)) return snap_fail("%s", why);
    }
    vm.snap_state = 1;
    VirtioDev *t = (VirtioDev *)calloc(1, sizeof *t);
    if (!t) return snap_fail("out of memory");
    int ok = snap_get_vio(r, t, &vm.v) && r->i == r->n;
    if (ok && apply) {
        LOCK();
        settle_quiet();
        snap_vio_apply(&vm.v, t);
        drop_others();
        vm.asked = vm.before = asked;
        vm.refused = 0;
        cfg_update();                                  /* never the file's */
        vm.more = 1;                                   /* requests in the ring are served from the poll */
        UNLOCK();
        kick();
    }
    free(t);
    return ok;
}
const char *snap_vmem_needed(void) { return NULL; }
void snap_vmem_absent(void)
{
    if (!gpa_hot.size) return;
    LOCK();
    settle_quiet();
    vio_reset(&vm.v);
    memset(gpa_hot.snap, 0, sizeof gpa_hot.snap);
    drop_others();
    cfg_update();
    UNLOCK();
    log_once(LOG_NOTE, "virtio-mem: the snapshot was taken without -mem-max: its guest has the memory it started with until it restarts");
}
