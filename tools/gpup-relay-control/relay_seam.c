/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * relay_seam.c - dev_gpupv.c behind a fake VMBus in one host process, and
 * the D3DKMT calls expressed as its vGPU commands (relay_seam.h). The
 * command layouts are the ones dev_gpupv.c parses (its comments name each
 * offset); nothing here decides what reaches the host: dev_gpupv.c does.
 */
#include "relay_seam.h"
#include "dev/vmbus.h"
#include "dev/dev_vpci.h"
#include "core/guest_mem.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define ST_SUCCESS            0x00000000u
#define ST_UNSUCCESSFUL       0xC0000001u
#define ST_INVALID_HANDLE     0xC0000008u
#define ST_INVALID_PARAMETER  0xC000000Du
#define ST_NOT_SUPPORTED      0xC00000BBu
#define ST_DEVICE_REMOVED     0xC00002B6u

/* vGPU and global command numbers (dxgvmbus.h; dev_gpupv.c's) */
enum { V_CREATEDEVICE = 0, V_DESTROYDEVICE = 1, V_QUERYADAPTERINFO = 2, V_CREATEALLOCATION = 4, V_DESTROYALLOCATION = 5,
       V_CREATECONTEXTVIRTUAL = 6, V_DESTROYCONTEXT = 7, V_CREATESYNCOBJECT = 8, V_CREATEPAGINGQUEUE = 9, V_DESTROYPAGINGQUEUE = 10,
       V_MAKERESIDENT = 11, V_EVICT = 12, V_ESCAPE = 13, V_OPENADAPTER = 14, V_FREEGPUVA = 16, V_MAPGPUVA = 17, V_RESERVEGPUVA = 18,
       V_SUBMITCOMMAND = 20, V_WAITFROMCPU = 22, V_LOCK2 = 23, V_UNLOCK2 = 24, V_WAITFROMGPU = 25, V_SIGNALSYNCOBJECT = 26,
       V_SETCTXPRIO = 33 };
enum { G_CREATEPROCESS = 1000, G_DESTROYSYNCOBJECT = 1003, G_SETIOSPACEREGION = 1010 };
#define CMD_HDR   24u
#define EXT_HDR   16u
#define GPV_HOST_ADAPTER 0x40000000u   /* what OPENADAPTER answers (dev_gpupv.c) */
/* the IoSpace window the seam's "guest" sets aside (above 4 GB of no RAM,
 * inside the fake bus's MMIO window) */
#define RS_MMIO_BASE 0x4000000000ull
#define RS_MMIO_SIZE 0x400000000ull
#define RS_IOS_BASE  RS_MMIO_BASE
#define RS_IOS_LEN   0x200000000ull

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void *ptr(uint64_t a) { return (void *)(uintptr_t)a; }

/* ---- what dev_gpupv.c needs from the machine: a fake bus, no guest RAM */
struct VmbusChan { VmbusDev d; };
static struct VmbusChan rs_ch[2];   /* 0 global, 1 vGPU (gpupv_attach()'s order) */
static int rs_nch;
static void (*rs_poll_hook)(uint64_t now);
uint64_t ram_high;
static uint8_t rs_comp[VMB_PKT_MAX];
static int64_t rs_comp_len = -1;
#define RS_FIRED_MAX 1024u
static uint64_t rs_fired[RS_FIRED_MAX];
static unsigned rs_nfired;

VmbusChan *vmbus_add(const VmbusDev *d)
{
    if (rs_nch >= 2) return NULL;
    rs_ch[rs_nch].d = *d;
    return &rs_ch[rs_nch++];
}
int vmbus_send(VmbusChan *ch, uint16_t type, uint16_t flags, uint64_t trans_id, const void *data, uint32_t len)
{
    (void)flags; (void)trans_id;
    const uint8_t *d = data;
    if (type == VMB_PKT_COMP) {
        if (len > sizeof rs_comp) return -1;
        memcpy(rs_comp, d, len);
        rs_comp_len = len;
        return 0;
    }
    /* SIGNALGUESTEVENT (host to VM, command 0, channel type 2): +24 the event */
    if (type == VMB_PKT_INBAND && ch == &rs_ch[0] && len >= 48 && le32(d + 12) == 2 && le32(d + 16) == 0) {
        if (rs_nfired < RS_FIRED_MAX) rs_fired[rs_nfired++] = le64(d + 24);
        return 0;
    }
    return 0;
}
uint32_t vmbus_relid(const VmbusChan *ch) { return ch == &rs_ch[0] ? 1u : 2u; }
int vmbus_rescind(VmbusChan *ch) { (void)ch; return 0; }
int vmbus_released(const VmbusChan *ch) { (void)ch; return 1; }
int vmbus_offer_again(VmbusChan *ch) { (void)ch; return 0; }
void vmbus_hide(VmbusChan *ch, int sticky) { (void)ch; (void)sticky; }
int vmbus_hidden(const VmbusChan *ch) { (void)ch; return 0; }
void vmbus_set_flags(VmbusChan *ch, uint16_t flags) { (void)ch; (void)flags; }
void vmbus_set_poll_hook(void (*fn)(uint64_t now)) { rs_poll_hook = fn; }
void vmbus_set_instance(VmbusChan *ch, const uint8_t inst[16]) { (void)ch; (void)inst; }
int vmbus_on(void) { return 1; }
int vmbus_mmio_window(uint64_t *base, uint64_t *size) { *base = RS_MMIO_BASE; *size = RS_MMIO_SIZE; return 1; }
void vpci_attach(const uint8_t vgpu_inst[16]) { (void)vgpu_inst; }
VmbusChan *vpci_channel(void) { return NULL; }
void vpci_set_dxgk(const uint8_t vgpu_inst[16], uint32_t version, uint64_t vgpu_luid, uint32_t host_caps)
{
    (void)vgpu_inst; (void)version; (void)vgpu_luid; (void)host_caps;
}
/* no guest RAM: route B's guest pages never exist here */
uint8_t *gpa_ptr(uint64_t a, uint64_t n) { (void)a; (void)n; return NULL; }
int gpa_read(uint64_t a, void *dst, uint64_t n) { (void)a; (void)dst; (void)n; return -1; }
int gpa_write(uint64_t a, const void *src, uint64_t n) { (void)a; (void)src; (void)n; return -1; }
int debug_on(const char *name, int *seen, int *on) { (void)name; (void)seen; (void)on; return 0; }
uint64_t host_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
#endif
}
static void (*rs_log_fn)(const char *line);
static char rs_line[1024];
void rs_set_log(void (*fn)(const char *line)) { rs_log_fn = fn; }
const char *rs_last_line(void) { return rs_line; }
void vlog(int level, const char *fmt, ...)
{
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rs_line, sizeof rs_line, fmt, ap);
    va_end(ap);
    if (rs_log_fn) rs_log_fn(rs_line);
    else fprintf(stderr, "relay: %s\n", rs_line);
}

/* ---- the IoSpace: guest-physical address -> the host's address */
#define RS_IOS_N 32768u
static struct { uint64_t gpa, va; uint32_t size; } rs_ios[RS_IOS_N];
static unsigned rs_nios;
static int ios_map_cb(uint64_t gpa, uint64_t host_va, uint32_t size)
{
    if (rs_nios >= RS_IOS_N || !size) return -1;
    rs_ios[rs_nios].gpa = gpa; rs_ios[rs_nios].va = host_va; rs_ios[rs_nios].size = size;
    rs_nios++;
    return 0;
}
static void ios_unmap_cb(uint64_t gpa, uint32_t size)
{
    for (unsigned i = 0; i < rs_nios; i++)
        if (rs_ios[i].gpa == gpa && rs_ios[i].size == size) { rs_ios[i] = rs_ios[--rs_nios]; return; }
}
uint64_t rs_ios_va(uint64_t gpa)
{
    for (unsigned i = 0; i < rs_nios; i++)
        if (gpa >= rs_ios[i].gpa && gpa - rs_ios[i].gpa < rs_ios[i].size) return rs_ios[i].va + (gpa - rs_ios[i].gpa);
    return 0;
}

/* ---- events */
static uint64_t rs_next_event = 0x5E1A0000ull;
uint64_t rs_event_new(void) { return ++rs_next_event; }
int rs_event_take(uint64_t token)
{
    for (unsigned i = 0; i < rs_nfired; i++)
        if (rs_fired[i] == token) { rs_fired[i] = rs_fired[--rs_nfired]; return 1; }
    return 0;
}
void rs_event_forget(uint64_t token) { while (rs_event_take(token)) { } }
void rs_poll(void) { if (rs_poll_hook) rs_poll_hook(host_ns()); }

/* ---- sending one command */
static uint32_t rs_proc;
static uint64_t rs_cmd_id, rs_trans;
static uint8_t rs_pkt[VMB_PKT_MAX];
static int rs_send(int vgpu, uint32_t cmd, const void *args, uint32_t len, const uint8_t **reply, uint32_t *rlen)
{
    VmbusChan *ch = &rs_ch[vgpu ? 1 : 0];
    if (!ch->d.packet || (uint64_t)EXT_HDR + CMD_HDR + len > VMB_PKT_MAX - 16) return -1;   /* vmbus_send()'s limit, as a guest's */
    memset(rs_pkt, 0, EXT_HDR + CMD_HDR);
    put32(rs_pkt, EXT_HDR);
    put64(rs_pkt + 8, gpv_host_get()->vgpu_luid);
    uint8_t *c = rs_pkt + EXT_HDR;
    put64(c, ++rs_cmd_id);
    put32(c + 8, rs_proc);
    put32(c + 12, vgpu ? 1u : 0u);   /* channel type: VM to host (the vGPU's: async bit 8 clear) */
    put32(c + 16, cmd);
    if (len) memcpy(c + CMD_HDR, args, len);
    VmbusPkt p;
    memset(&p, 0, sizeof p);
    p.type = VMB_PKT_INBAND; p.flags = VMB_PKT_FLAG_COMPLETION; p.trans_id = ++rs_trans;
    p.data = rs_pkt; p.len = EXT_HDR + CMD_HDR + len;
    rs_comp_len = -1;
    rs_line[0] = 0;
    ch->d.packet(ch, ch->d.ctx, &p);
    if (rs_comp_len < 0) return -1;
    *reply = rs_comp; *rlen = (uint32_t)rs_comp_len;
    return 0;
}
int rs_vgpu(uint32_t cmd, const void *args, uint32_t len, const uint8_t **reply, uint32_t *rlen) { return rs_send(1, cmd, args, len, reply, rlen); }
int rs_global(uint32_t cmd, const void *args, uint32_t len, const uint8_t **reply, uint32_t *rlen) { return rs_send(0, cmd, args, len, reply, rlen); }

static int rs_escpid;
void rs_set_escpid(int on) { rs_escpid = on; }
int rs_init(const GpupHost *h, char *err, size_t errn)
{
    GpupHost hh = *h;
    if (!rs_escpid) hh.host_pid = 0;   /* no guest process id here: ESCPID's rewrite off (relay_seam.h) */
    hh.iospace_map = ios_map_cb; hh.iospace_map_rw = ios_map_cb; hh.iospace_unmap = ios_unmap_cb;
    char m[160];
    if (!gpupv_ctl_set("UMDPRIVATE", "on", m, sizeof m) || !gpupv_ctl_set("ESCAPE", "on", m, sizeof m)) {
        snprintf(err, errn, "the relay refused its test switches: %s", m);
        return -1;
    }
    gpupv_host_init(&hh, 0);
    gpupv_attach();
    if (rs_nch != 2) { snprintf(err, errn, "the relay offered %d channel(s), not 2", rs_nch); return -1; }
    for (int i = 0; i < 2; i++) if (rs_ch[i].d.opened) rs_ch[i].d.opened(&rs_ch[i], rs_ch[i].d.ctx);
    const uint8_t *r;
    uint32_t n;
    if (rs_global(G_CREATEPROCESS, NULL, 0, &r, &n) || n < 4 || !le32(r)) { snprintf(err, errn, "CREATEPROCESS: no process handle"); return -1; }
    rs_proc = le32(r);
    uint8_t a[16];
    put64(a, RS_IOS_BASE); put64(a + 8, RS_IOS_LEN);
    if (rs_global(G_SETIOSPACEREGION, a, 16, &r, &n) || n < 4 || le32(r)) { snprintf(err, errn, "SETIOSPACEREGION refused"); return -1; }
    put32(a, 44); put32(a + 4, 16);   /* the interface version a 24H2 guest sends, the last compatible */
    if (rs_vgpu(V_OPENADAPTER, a, 8, &r, &n) || n < 8 || le32(r + 4)) { snprintf(err, errn, "OPENADAPTER refused"); return -1; }
    return 0;
}

/* ---- handles: the caller's -> the relay's */
#define RS_MAP_N 65536u
static struct { uint32_t app, relay; uint8_t type, sub, used; } rs_m[RS_MAP_N];   /* used: 0 empty, 1 live, 2 removed */
static unsigned rs_mlive;
static unsigned rs_hash(uint32_t app, int type) { return ((app >> 6) * 2654435761u + (unsigned)type) & (RS_MAP_N - 1); }
static int rs_find(uint32_t app, int type)
{
    unsigned i = rs_hash(app, type);
    for (unsigned k = 0; k < RS_MAP_N; k++, i = (i + 1) & (RS_MAP_N - 1)) {
        if (!rs_m[i].used) return -1;
        if (rs_m[i].used == 1 && rs_m[i].app == app && rs_m[i].type == type) return (int)i;
    }
    return -1;
}
static void rs_map_put(uint32_t app, uint32_t relay, int type, int sub)
{
    int f = rs_find(app, type);
    if (f >= 0) { rs_m[f].relay = relay; rs_m[f].sub = (uint8_t)sub; return; }
    if (rs_mlive >= RS_MAP_N / 2) return;   /* far past the relay's own 16384 objects */
    unsigned i = rs_hash(app, type);
    while (rs_m[i].used == 1) i = (i + 1) & (RS_MAP_N - 1);
    rs_m[i].app = app; rs_m[i].relay = relay; rs_m[i].type = (uint8_t)type; rs_m[i].sub = (uint8_t)sub; rs_m[i].used = 1;
    rs_mlive++;
}
/* entries whose relay object is gone (destroyed, or with its device) */
static void rs_map_sweep(void)
{
    for (unsigned i = 0; i < RS_MAP_N; i++)
        if (rs_m[i].used == 1 && gpv_obj_get(rs_m[i].relay, rs_m[i].type, NULL) < 0) { rs_m[i].used = 2; rs_mlive--; }
}
uint32_t rs_map_get(uint32_t app, int type) { int f = rs_find(app, type); return f >= 0 ? rs_m[f].relay : 0; }
int rs_map_subtype(uint32_t app) { int f = rs_find(app, GPV_GO_SYNC); return f >= 0 ? rs_m[f].sub : -1; }
unsigned rs_map_count(void) { return rs_mlive; }
uint32_t rs_app_handle(uint32_t rh, int type)
{
    GpvObjInfo i;
    memset(&i, 0, sizeof i);
    if (gpv_obj_get(rh, type, &i) < 0) return 0;
    return i.host ? i.host : i.host_wait ? i.host_wait : rh;
}

/* ---- the fuse */
static int rk_fused;
int rk_fuse_blown(void) { return rk_fused; }
void rk_fuse_note(int32_t st)
{
    uint32_t s = (uint32_t)st;
    if (s == ST_DEVICE_REMOVED || (s & 0xFFFF0000u) == 0xC01E0000u) rk_fused = 1;
}

/* ---- the calls */
static uint8_t rk_m[VMB_PKT_MAX];
static char rk_why[320];
static int32_t seam_fail(const char **why, uint32_t st, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(rk_why, sizeof rk_why, fmt, ap);
    va_end(ap);
    *why = rk_why;
    return (int32_t)st;
}
static int32_t relay_said(const char **why, uint32_t st) { *why = rs_line; return (int32_t)st; }
#define NO_ANSWER(why) seam_fail(why, ST_UNSUCCESSFUL, "no completion from the relay (or too large for a VMBus packet)")
/* the relay handle of the caller's handle h (0 allowed when opt) */
#define XLATE(out, h, type, opt, why) do { \
        (out) = (h) ? rs_map_get((h), (type)) : 0; \
        if (!(out) && ((h) || !(opt))) return seam_fail((why), ST_INVALID_HANDLE, "handle 0x%X (type %d) was not made through the relay", (unsigned)(h), (type)); \
    } while (0)

int32_t rk_qai(RkQai *q, const char **why)
{
    *why = "";
    if (q->size > 65536u || (q->size && !q->data)) return seam_fail(why, ST_INVALID_PARAMETER, "QUERYADAPTERINFO: %u bytes", (unsigned)q->size);
    put32(rk_m, q->type); put32(rk_m + 4, q->size);
    if (q->size) memcpy(rk_m + 8, ptr(q->data), q->size);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_QUERYADAPTERINFO, rk_m, 8 + q->size, &r, &n) || n < 4) return NO_ANSWER(why);
    uint32_t st = le32(r);
    if ((int32_t)st >= 0 && n >= 4 + q->size && q->size) memcpy(ptr(q->data), r + 4, q->size);
    return relay_said(why, st);
}
int32_t rk_create_device(RkCreateDevice *d, const char **why)
{
    put32(rk_m, d->flags); put32(rk_m + 4, 0);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_CREATEDEVICE, rk_m, 8, &r, &n) || n < 4) return NO_ANSWER(why);
    uint32_t h = le32(r);
    if (!h) return relay_said(why, ST_UNSUCCESSFUL);
    uint32_t app = rs_app_handle(h, GPV_GO_DEVICE);
    rs_map_put(app, h, GPV_GO_DEVICE, 0);
    d->hDevice = app;
    d->cmd = d->alloc = d->patch = 0; d->cmd_size = d->alloc_size = d->patch_size = 0;   /* not a legacy device */
    return relay_said(why, ST_SUCCESS);
}
int32_t rk_destroy_device(uint32_t hDevice, const char **why)
{
    uint32_t rh;
    XLATE(rh, hDevice, GPV_GO_DEVICE, 0, why);
    put32(rk_m, rh);
    const uint8_t *r; uint32_t n;
    int bad = rs_vgpu(V_DESTROYDEVICE, rk_m, 4, &r, &n) || n < 4;
    rs_map_sweep();
    return bad ? NO_ANSWER(why) : relay_said(why, le32(r));
}
int32_t rk_create_context(RkCreateCtx *c, const char **why)
{
    uint32_t dev;
    XLATE(dev, c->hDevice, GPV_GO_DEVICE, 0, why);
    if (c->priv_len > 65536u || (c->priv_len && !c->priv)) return seam_fail(why, ST_INVALID_PARAMETER, "CREATECONTEXTVIRTUAL: %u bytes of private data", (unsigned)c->priv_len);
    memset(rk_m, 0, 28);
    put32(rk_m + 4, dev); put32(rk_m + 8, c->node); put32(rk_m + 12, c->affinity); put32(rk_m + 16, c->flags);
    put32(rk_m + 20, c->hint); put32(rk_m + 24, c->priv_len);
    if (c->priv_len) memcpy(rk_m + 28, ptr(c->priv), c->priv_len);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_CREATECONTEXTVIRTUAL, rk_m, 28 + c->priv_len, &r, &n) || n < CMD_HDR + 4) return NO_ANSWER(why);
    uint32_t h = le32(r + CMD_HDR);   /* the command back: its header, then the arguments with the context at +0 */
    if (!h) return relay_said(why, ST_UNSUCCESSFUL);
    if (c->priv_len && n >= CMD_HDR + 28 + c->priv_len) memcpy(ptr(c->priv), r + CMD_HDR + 28, c->priv_len);   /* the driver's answer */
    uint32_t app = rs_app_handle(h, GPV_GO_CONTEXT);
    rs_map_put(app, h, GPV_GO_CONTEXT, 0);
    c->hContext = app;
    return relay_said(why, ST_SUCCESS);
}
static int32_t rk_simple(uint32_t cmd, int global, uint32_t h, int type, const char **why)
{
    uint32_t rh;
    XLATE(rh, h, type, 0, why);
    put32(rk_m, rh);
    const uint8_t *r; uint32_t n;
    int bad = (global ? rs_global(cmd, rk_m, 4, &r, &n) : rs_vgpu(cmd, rk_m, 4, &r, &n)) || n < 4;
    rs_map_sweep();
    return bad ? NO_ANSWER(why) : relay_said(why, le32(r));
}
int32_t rk_destroy_context(uint32_t hContext, const char **why) { return rk_simple(V_DESTROYCONTEXT, 0, hContext, GPV_GO_CONTEXT, why); }
int32_t rk_destroy_pq(uint32_t hPq, const char **why) { return rk_simple(V_DESTROYPAGINGQUEUE, 0, hPq, GPV_GO_PAGINGQUEUE, why); }
int32_t rk_destroy_sync(uint32_t hSync, const char **why) { return rk_simple(G_DESTROYSYNCOBJECT, 1, hSync, GPV_GO_SYNC, why); }
int32_t rk_ctx_prio(const RkCtxPrio *p, const char **why)
{
    uint32_t ctx;
    XLATE(ctx, p->hContext, GPV_GO_CONTEXT, 0, why);
    memset(rk_m, 0, 12);
    put32(rk_m, ctx); put32(rk_m + 4, (uint32_t)p->prio);   /* +8 in process: 0 (D3DKMTSetContextSchedulingPriority) */
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_SETCTXPRIO, rk_m, 12, &r, &n) || n < 4) return NO_ANSWER(why);
    return relay_said(why, le32(r));
}
int32_t rk_escape(RkEscape *e, const char **why)
{
    uint32_t dev, ctx;
    XLATE(dev, e->hDevice, GPV_GO_DEVICE, 1, why);
    XLATE(ctx, e->hContext, GPV_GO_CONTEXT, 1, why);
    if (e->priv_len > 131072u || (e->priv_len && !e->priv)) return seam_fail(why, ST_INVALID_PARAMETER, "ESCAPE: %u bytes", (unsigned)e->priv_len);
    put32(rk_m, GPV_HOST_ADAPTER); put32(rk_m + 4, dev); put32(rk_m + 8, e->type); put32(rk_m + 12, e->flags);
    put32(rk_m + 16, e->priv_len); put32(rk_m + 20, ctx);
    if (e->priv_len) memcpy(rk_m + 24, ptr(e->priv), e->priv_len);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_ESCAPE, rk_m, 24 + e->priv_len, &r, &n) || n < 4) return NO_ANSWER(why);
    /* success: the private data back, exactly its size (4 bytes of status
     * when there is none); a refusal: 8 bytes, the status first. An 8-byte
     * escape is told apart by its first word (an error status, then 0). */
    int refused = e->priv_len == 0 ? (int32_t)le32(r) < 0 :
                  n != e->priv_len ? 1 : e->priv_len == 8 && (le32(r) & 0xC0000000u) == 0xC0000000u && !le32(r + 4);
    if (refused) return relay_said(why, n >= 4 ? le32(r) : ST_UNSUCCESSFUL);
    if (e->priv_len) memcpy(ptr(e->priv), r, e->priv_len);
    return relay_said(why, ST_SUCCESS);
}
int32_t rk_create_pq(RkCreatePq *q, const char **why)
{
    uint32_t dev;
    XLATE(dev, q->hDevice, GPV_GO_DEVICE, 0, why);
    memset(rk_m, 0, 32);
    put32(rk_m, dev); put32(rk_m + 4, (uint32_t)q->prio); put32(rk_m + 24, q->pai);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_CREATEPAGINGQUEUE, rk_m, 32, &r, &n) || n < 24) return NO_ANSWER(why);
    uint32_t hq = le32(r), hs = le32(r + 4);
    if (!hq || !hs) return relay_said(why, ST_UNSUCCESSFUL);
    uint64_t va = rs_ios_va(le64(r + 8));
    if (!va) return seam_fail(why, ST_UNSUCCESSFUL, "CREATEPAGINGQUEUE: IoSpace 0x%llX is not mapped", (unsigned long long)le64(r + 8));
    uint32_t aq = rs_app_handle(hq, GPV_GO_PAGINGQUEUE), as = rs_app_handle(hs, GPV_GO_SYNC);
    rs_map_put(aq, hq, GPV_GO_PAGINGQUEUE, 0);
    rs_map_put(as, hs, GPV_GO_SYNC, 5);
    q->hPq = aq; q->hSync = as; q->fence_cpu = va + le32(r + 16);
    return relay_said(why, ST_SUCCESS);
}
int32_t rk_create_alloc(RkCreateAlloc *c, const char **why)
{
    uint32_t dev, res;
    XLATE(dev, c->hDevice, GPV_GO_DEVICE, 0, why);
    XLATE(res, c->hResource, GPV_GO_RESOURCE, 1, why);
    if (!c->count || c->count > GPUP_ALLOC_MAX || !c->info) return seam_fail(why, ST_INVALID_PARAMETER, "CREATEALLOCATION: %u allocations", (unsigned)c->count);
    RkAllocInfo2 *ai = ptr(c->info);
    uint64_t total = 40ull + 12ull * c->count + c->runtime_len + c->priv_len;
    for (uint32_t i = 0; i < c->count; i++) {
        if (ai[i].sysmem)
            return seam_fail(why, ST_NOT_SUPPORTED, "COVERAGE: allocation %u has pSystemMem (existing system memory): the relay's CREATEALLOCATION has no "
                             "form for it (a guest sends its pages separately)", (unsigned)i);
        total += ai[i].priv_len;
    }
    if (total > VMB_PKT_MAX - 16 - EXT_HDR - CMD_HDR)
        return seam_fail(why, ST_INVALID_PARAMETER, "COVERAGE: CREATEALLOCATION of %llu bytes does not fit one VMBus packet", (unsigned long long)total);
    memset(rk_m, 0, 40);
    put32(rk_m, dev); put32(rk_m + 4, res); put32(rk_m + 8, c->runtime_len); put32(rk_m + 12, c->priv_len);
    put32(rk_m + 16, c->count); put32(rk_m + 20, c->flags); put64(rk_m + 24, c->runtime_handle);
    uint32_t at = 40;
    for (uint32_t i = 0; i < c->count; i++, at += 12) { put32(rk_m + at, ai[i].flags); put32(rk_m + at + 4, ai[i].priv_len); put32(rk_m + at + 8, ai[i].vidpn); }
    if (c->runtime_len) { memcpy(rk_m + at, ptr(c->runtime), c->runtime_len); at += c->runtime_len; }
    if (c->priv_len) { memcpy(rk_m + at, ptr(c->priv), c->priv_len); at += c->priv_len; }
    for (uint32_t i = 0; i < c->count; i++)
        if (ai[i].priv_len) { memcpy(rk_m + at, ptr(ai[i].priv), ai[i].priv_len); at += ai[i].priv_len; }
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_CREATEALLOCATION, rk_m, at, &r, &n) || n < 4) return NO_ANSWER(why);
    uint64_t want = 16ull + 72ull * c->count;
    if (n < want) return relay_said(why, le32(r));   /* an 8-byte refusal */
    if (c->flags & 1u) {
        uint32_t rr = le32(r + 4), ar = rs_app_handle(rr, GPV_GO_RESOURCE);
        rs_map_put(ar, rr, GPV_GO_RESOURCE, 0);
        c->hResource = ar;
    }
    uint64_t off = want;
    for (uint32_t i = 0; i < c->count; i++) {
        uint32_t ah = le32(r + 16 + 72 * i), app = rs_app_handle(ah, GPV_GO_ALLOCATION);
        rs_map_put(app, ah, GPV_GO_ALLOCATION, 0);
        ai[i].hAllocation = app;
        if (ai[i].priv_len && off + ai[i].priv_len <= n) memcpy(ptr(ai[i].priv), r + off, ai[i].priv_len);   /* the driver's answer */
        off += ai[i].priv_len;
    }
    return relay_said(why, ST_SUCCESS);
}
int32_t rk_create_alloc_v1(RkCreateAlloc *c, const char **why)
{
    static RkAllocInfo2 a2[GPUP_ALLOC_MAX];
    if (!c->count || c->count > GPUP_ALLOC_MAX || !c->info) return seam_fail(why, ST_INVALID_PARAMETER, "CREATEALLOCATION (v1): %u allocations", (unsigned)c->count);
    RkAllocInfo1 *a1 = ptr(c->info);
    memset(a2, 0, sizeof a2[0] * c->count);
    for (uint32_t i = 0; i < c->count; i++) {
        a2[i].sysmem = a1[i].sysmem; a2[i].priv = a1[i].priv; a2[i].priv_len = a1[i].priv_len;
        a2[i].vidpn = a1[i].vidpn; a2[i].flags = a1[i].flags;
    }
    RkCreateAlloc k = *c;
    k.info = (uint64_t)(uintptr_t)a2;
    int32_t st = rk_create_alloc(&k, why);
    if (st >= 0) {
        c->hResource = k.hResource;
        for (uint32_t i = 0; i < c->count; i++) a1[i].hAllocation = a2[i].hAllocation;
    }
    return st;
}
int32_t rk_destroy_alloc(const RkDestroyAlloc2 *d, int v1, const char **why)
{
    uint32_t dev, res;
    XLATE(dev, d->hDevice, GPV_GO_DEVICE, 0, why);
    XLATE(res, d->hResource, GPV_GO_RESOURCE, 1, why);
    if (d->count > GPUP_ALLOC_MAX || (d->count && !d->list)) return seam_fail(why, ST_INVALID_PARAMETER, "DESTROYALLOCATION: %u allocations", (unsigned)d->count);
    put32(rk_m, dev); put32(rk_m + 4, res); put32(rk_m + 8, d->count); put32(rk_m + 12, v1 ? 0 : d->flags);
    const uint32_t *l = ptr(d->list);
    for (uint32_t i = 0; i < d->count; i++) {
        uint32_t a;
        XLATE(a, l[i], GPV_GO_ALLOCATION, 0, why);
        put32(rk_m + 16 + 4 * i, a);
    }
    const uint8_t *r; uint32_t n;
    int bad = rs_vgpu(V_DESTROYALLOCATION, rk_m, 16 + 4 * d->count, &r, &n) || n < 4;
    rs_map_sweep();
    return bad ? NO_ANSWER(why) : relay_said(why, le32(r));
}
int32_t rk_map_va(RkMapVa *m, const char **why)
{
    RkMapVa k = *m;
    XLATE(k.pq, m->pq, GPV_GO_PAGINGQUEUE, 0, why);
    XLATE(k.alloc, m->alloc, GPV_GO_ALLOCATION, 0, why);
    memcpy(rk_m, &k, sizeof k);
    put32(rk_m + 104, 0);   /* the device: none (the queue's) */
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_MAPGPUVA, rk_m, 108, &r, &n) || n < 24) return NO_ANSWER(why);
    m->va = le64(r); m->fence = le64(r + 8);
    return relay_said(why, le32(r + 16));
}
int32_t rk_reserve_va(RkReserveVa *v, const char **why)
{
    RkReserveVa k = *v;
    k.adapter = 0;   /* the relay reserves on its own adapter */
    memcpy(rk_m, &k, sizeof k);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_RESERVEGPUVA, rk_m, sizeof k, &r, &n) || n < 4) return NO_ANSWER(why);
    if (n < 16) return relay_said(why, le32(r));
    v->va = le64(r); v->fence = le64(r + 8);
    return relay_said(why, ST_SUCCESS);
}
int32_t rk_free_va(const RkFreeVa *f, const char **why)
{
    RkFreeVa k = *f;
    k.adapter = 0;
    memcpy(rk_m, &k, sizeof k);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_FREEGPUVA, rk_m, sizeof k, &r, &n) || n < 4) return NO_ANSWER(why);
    return relay_said(why, le32(r));
}
static int32_t alloc_list(uint8_t *out, uint64_t list, uint32_t count, const char **why)
{
    const uint32_t *l = ptr(list);
    if (count > 4096u || (count && !l)) return seam_fail(why, ST_INVALID_PARAMETER, "%u allocations", (unsigned)count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t a;
        XLATE(a, l[i], GPV_GO_ALLOCATION, 0, why);
        put32(out + 4 * i, a);
    }
    return 0;
}
int32_t rk_make_resident(RkMakeResident *m, const char **why)
{
    uint32_t pq;
    XLATE(pq, m->pq, GPV_GO_PAGINGQUEUE, 0, why);
    put32(rk_m, 0); put32(rk_m + 4, pq); put32(rk_m + 8, m->flags); put32(rk_m + 12, m->count);
    int32_t e = alloc_list(rk_m + 16, m->list, m->count, why);
    if (e) return e;
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_MAKERESIDENT, rk_m, 16 + 4 * m->count, &r, &n) || n < 24) return NO_ANSWER(why);
    m->fence = le64(r); m->trim = le64(r + 8);
    return relay_said(why, le32(r + 16));
}
int32_t rk_evict(RkEvict *ev, const char **why)
{
    uint32_t dev;
    XLATE(dev, ev->dev, GPV_GO_DEVICE, 0, why);
    put32(rk_m, dev); put32(rk_m + 4, ev->flags); put32(rk_m + 8, ev->count);
    int32_t e = alloc_list(rk_m + 12, ev->list, ev->count, why);
    if (e) return e;
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_EVICT, rk_m, 12 + 4 * ev->count, &r, &n) || n < 8) return NO_ANSWER(why);
    ev->trim = le64(r);
    return relay_said(why, ST_SUCCESS);   /* EVICT's answer carries no status: a guest gets success */
}
int32_t rk_lock2(RkLock2 *l, const char **why)
{
    uint32_t dev, al;
    XLATE(dev, l->dev, GPV_GO_DEVICE, 0, why);
    XLATE(al, l->alloc, GPV_GO_ALLOCATION, 0, why);
    memset(rk_m, 0, 32);
    put32(rk_m, dev); put32(rk_m + 4, al); put32(rk_m + 8, l->flags);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_LOCK2, rk_m, 32, &r, &n) || n < 16) return NO_ANSWER(why);
    uint32_t st = le32(r);
    if ((int32_t)st < 0) return relay_said(why, st);
    uint64_t va = rs_ios_va(le64(r + 8));
    if (!va) return seam_fail(why, ST_UNSUCCESSFUL, "LOCK2: IoSpace 0x%llX is not mapped", (unsigned long long)le64(r + 8));
    l->data = va;
    return relay_said(why, st);
}
int32_t rk_unlock2(const RkUnlock2 *u, const char **why)
{
    uint32_t dev, al;
    XLATE(dev, u->dev, GPV_GO_DEVICE, 0, why);
    XLATE(al, u->alloc, GPV_GO_ALLOCATION, 0, why);
    memset(rk_m, 0, 12);
    put32(rk_m, dev); put32(rk_m + 4, al);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_UNLOCK2, rk_m, 12, &r, &n) || n < 4) return NO_ANSWER(why);
    return relay_said(why, le32(r));
}
int32_t rk_create_sync(RkCreateSync2 *s, const char **why)
{
    uint32_t dev;
    XLATE(dev, s->hDevice, GPV_GO_DEVICE, 1, why);
    RkCreateSync2 k = *s;
    k.hDevice = dev; k.hSync = 0;
    memcpy(rk_m, &k, sizeof k);
    put32(rk_m + 96, 0);   /* the client hint */
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_CREATESYNCOBJECT, rk_m, 100, &r, &n) || n < 4) return NO_ANSWER(why);
    if (n < 32) return relay_said(why, le32(r));
    uint32_t h = le32(r), app = rs_app_handle(h, GPV_GO_SYNC);
    if (s->type == 5) {
        uint64_t va = rs_ios_va(le64(r + 16));
        if (!va) return seam_fail(why, ST_UNSUCCESSFUL, "CREATESYNCOBJECT: IoSpace 0x%llX is not mapped", (unsigned long long)le64(r + 16));
        s->u[1] = va + le32(r + 24);   /* FenceValueCPUVirtualAddress */
        s->u[2] = le64(r + 8);         /* FenceValueGPUVirtualAddress */
    }
    rs_map_put(app, h, GPV_GO_SYNC, (int)s->type);
    s->hSync = app;
    return relay_said(why, ST_SUCCESS);
}
int32_t rk_create_sync_v1(RkCreateSync1 *s, const char **why)
{
    RkCreateSync2 k;
    memset(&k, 0, sizeof k);
    k.hDevice = s->hDevice; k.type = s->type;
    memcpy(k.u, s->u, sizeof s->u);
    int32_t st = rk_create_sync(&k, why);
    if (st >= 0) s->hSync = k.hSync;
    return st;
}
static int32_t sync_list(uint8_t *out, const uint32_t *objs, uint32_t count, int *monitored, const char **why)
{
    *monitored = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t s;
        XLATE(s, objs[i], GPV_GO_SYNC, 0, why);
        put32(out + 4 * i, s);
        if (rs_map_subtype(objs[i]) == 5) *monitored = 1;
    }
    return 0;
}
int32_t rk_wait_cpu(const RkWaitCpu *w, uint64_t *token, const char **why)
{
    *token = 0;
    uint32_t dev;
    XLATE(dev, w->dev, GPV_GO_DEVICE, 0, why);
    if (!w->count || w->count > 64u || !w->objs || !w->values) return seam_fail(why, ST_INVALID_PARAMETER, "WAITFORSYNCOBJECTFROMCPU: %u objects", (unsigned)w->count);
    uint64_t t = rs_event_new();
    memset(rk_m, 0, 32);
    put32(rk_m, dev); put32(rk_m + 4, w->count); put32(rk_m + 8, w->flags); put64(rk_m + 16, t);
    int mon;
    int32_t e = sync_list(rk_m + 32, ptr(w->objs), w->count, &mon, why);
    if (e) return e;
    memcpy(rk_m + 32 + 4 * w->count, ptr(w->values), 8u * w->count);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_WAITFROMCPU, rk_m, 32 + 12 * w->count, &r, &n) || n < 4) return NO_ANSWER(why);
    uint32_t st = le32(r);
    if ((int32_t)st >= 0) *token = t;
    return relay_said(why, st);
}
int32_t rk_signal_cpu(const RkSignalCpu *s, const char **why)
{
    uint32_t dev;
    XLATE(dev, s->dev, GPV_GO_DEVICE, 0, why);
    if (!s->count || s->count > 64u || !s->objs || !s->values) return seam_fail(why, ST_INVALID_PARAMETER, "SIGNALSYNCOBJECT: %u objects", (unsigned)s->count);
    const uint64_t *v = ptr(s->values);
    memset(rk_m, 0, 32);
    put32(rk_m, s->count); put32(rk_m + 4, s->flags); put64(rk_m + 16, v[0]); put32(rk_m + 24, dev);
    int mon;
    int32_t e = sync_list(rk_m + 32, ptr(s->objs), s->count, &mon, why);
    if (e) return e;
    for (uint32_t i = 1; i < s->count; i++)
        if (v[i] != v[0]) return seam_fail(why, ST_NOT_SUPPORTED, "COVERAGE: CPU signal with different values per object; the relay's command carries one");
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_SIGNALSYNCOBJECT, rk_m, 32 + 4 * s->count, &r, &n) || n < 4) return NO_ANSWER(why);
    return relay_said(why, le32(r));
}
int32_t rk_wait_gpu(const RkWaitGpu *w, const char **why)
{
    uint32_t ctx;
    XLATE(ctx, w->ctx, GPV_GO_CONTEXT, 0, why);
    if (!w->count || w->count > 64u || !w->objs) return seam_fail(why, ST_INVALID_PARAMETER, "WAITFORSYNCOBJECTFROMGPU: %u objects", (unsigned)w->count);
    int mon;
    memset(rk_m, 0, 16);
    put32(rk_m, ctx); put32(rk_m + 4, w->count);
    int32_t e = sync_list(rk_m + 16 + 8 * w->count, ptr(w->objs), w->count, &mon, why);
    if (e) return e;
    if (mon) {
        if (!w->u[0]) return seam_fail(why, ST_INVALID_PARAMETER, "WAITFORSYNCOBJECTFROMGPU: no monitored values");
        memcpy(rk_m + 16, ptr(w->u[0]), 8u * w->count);
    } else {
        rk_m[8] = 1;   /* a legacy fence: the one value */
        for (uint32_t i = 0; i < w->count; i++) put64(rk_m + 16 + 8 * i, w->u[0]);
    }
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_WAITFROMGPU, rk_m, 16 + 12 * w->count, &r, &n) || n < 4) return NO_ANSWER(why);
    return relay_said(why, le32(r));
}
/* SIGNALSYNCOBJECT with contexts: +0 count, +4 flags, +8 contexts, +16
 * the fence value, the objects at +32, the contexts, the monitored
 * values (when mvalues) */
static int32_t signal_ctx(const uint32_t *objs, uint32_t count, const uint32_t *ctxs, uint32_t nctx, uint32_t flags, uint64_t value,
                          const uint64_t *mvalues, const char **why)
{
    if (!count || count > 32u || !objs || !nctx || nctx > 64u) return seam_fail(why, ST_INVALID_PARAMETER, "SIGNALSYNCOBJECT: %u objects, %u contexts", (unsigned)count, (unsigned)nctx);
    memset(rk_m, 0, 32);
    put32(rk_m, count); put32(rk_m + 4, flags); put32(rk_m + 8, nctx); put64(rk_m + 16, value);
    int mon;
    int32_t e = sync_list(rk_m + 32, objs, count, &mon, why);
    if (e) return e;
    uint32_t at = 32 + 4 * count;
    for (uint32_t i = 0; i < nctx; i++, at += 4) {
        uint32_t c;
        XLATE(c, ctxs[i], GPV_GO_CONTEXT, 0, why);
        put32(rk_m + at, c);
    }
    if (mvalues) { memcpy(rk_m + at, mvalues, 8u * count); at += 8 * count; }
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_SIGNALSYNCOBJECT, rk_m, at, &r, &n) || n < 4) return NO_ANSWER(why);
    return relay_said(why, le32(r));
}
int32_t rk_signal_gpu(const RkWaitGpu *s, const char **why)
{
    if (!s->u[0]) return seam_fail(why, ST_INVALID_PARAMETER, "SIGNALSYNCHRONIZATIONOBJECTFROMGPU: no monitored values");
    return signal_ctx(ptr(s->objs), s->count, &s->ctx, 1, 0, 0, ptr(s->u[0]), why);
}
int32_t rk_signal_gpu2(const RkSignalGpu2 *s, const char **why)
{
    if (!s->bc || !s->objs) return seam_fail(why, ST_INVALID_PARAMETER, "SIGNALSYNCHRONIZATIONOBJECTFROMGPU2: no objects or contexts");
    int mon = 0;
    const uint32_t *o = ptr(s->objs);
    for (uint32_t i = 0; i < s->count && i < 32u; i++) if (rs_map_subtype(o[i]) == 5) mon = 1;
    if (mon && !s->u[0]) return seam_fail(why, ST_INVALID_PARAMETER, "SIGNALSYNCHRONIZATIONOBJECTFROMGPU2: no monitored values");
    return signal_ctx(o, s->count, ptr(s->bc), s->nbc, s->flags, mon ? 0 : s->u[0], mon ? ptr(s->u[0]) : NULL, why);
}
int32_t rk_signal2(const RkSignal2 *s, const char **why)
{
    uint32_t ctx[65];
    if (s->nbc > 64u || s->count > 32u) return seam_fail(why, ST_INVALID_PARAMETER, "SIGNALSYNCHRONIZATIONOBJECT2: %u objects, %u contexts", (unsigned)s->count, (unsigned)s->nbc);
    ctx[0] = s->ctx;
    memcpy(ctx + 1, s->bc, 4u * s->nbc);
    return signal_ctx(s->objs, s->count, ctx, 1 + s->nbc, s->flags, s->u[0], NULL, why);
}
int32_t rk_submit(const RkSubmit *s, const char **why)
{
    if (rk_fused) return seam_fail(why, ST_DEVICE_REMOVED, "not forwarded: the fuse (an earlier submission came back device removed)");
    if (s->nctx > 64u || s->nprim > 16u || s->nhist > 256u || s->priv_len > 65536u || (s->nhist && !s->hist) || (s->priv_len && !s->priv))
        return seam_fail(why, ST_INVALID_PARAMETER, "SUBMITCOMMAND: %u contexts, %u primaries, %u history buffers, %u bytes", (unsigned)s->nctx,
                         (unsigned)s->nprim, (unsigned)s->nhist, (unsigned)s->priv_len);
    RkSubmit k = *s;
    for (uint32_t i = 0; i < s->nctx; i++) XLATE(k.ctx[i], s->ctx[i], GPV_GO_CONTEXT, 0, why);
    for (uint32_t i = 0; i < s->nprim; i++) XLATE(k.prim[i], s->prim[i], GPV_GO_ALLOCATION, 0, why);
    k.priv = 0; k.hist = 0;
    memcpy(rk_m, &k, sizeof k);
    const uint32_t *h = ptr(s->hist);
    for (uint32_t i = 0; i < s->nhist; i++) {
        uint32_t a;
        XLATE(a, h[i], GPV_GO_ALLOCATION, 0, why);
        put32(rk_m + sizeof k + 4 * i, a);
    }
    if (s->priv_len) memcpy(rk_m + sizeof k + 4 * s->nhist, ptr(s->priv), s->priv_len);
    const uint8_t *r; uint32_t n;
    if (rs_vgpu(V_SUBMITCOMMAND, rk_m, (uint32_t)sizeof k + 4 * s->nhist + s->priv_len, &r, &n) || n < 4) return NO_ANSWER(why);
    uint32_t st = le32(r);
    rk_fuse_note((int32_t)st);
    return relay_said(why, st);
}

_Static_assert(sizeof(RkQai) == 24 && sizeof(RkCreateDevice) == 64 && sizeof(RkCreateCtx) == 40 && sizeof(RkEscape) == 32 &&
               sizeof(RkCreatePq) == 32 && sizeof(RkAllocInfo2) == 96 && sizeof(RkCreateAlloc) == 72 && sizeof(RkDestroyAlloc2) == 24 &&
               sizeof(RkMapVa) == 104 && sizeof(RkReserveVa) == 72 && sizeof(RkFreeVa) == 24 && sizeof(RkMakeResident) == 48 &&
               sizeof(RkEvict) == 32 && sizeof(RkLock2) == 24 && sizeof(RkCreateSync2) == 96 && sizeof(RkWaitCpu) == 40 &&
               sizeof(RkSignalCpu) == 32 && sizeof(RkWaitGpu) == 80 && sizeof(RkSignalGpu2) == 96 && sizeof(RkSignal2) == 464 &&
               sizeof(RkSubmit) == 384 && sizeof(RkAllocInfo1) == 40 && sizeof(RkCreateSync1) == 76, "d3dkmthk.h x64 layouts");
