/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_gpupv.c - the GPU-PV device, phase 1: logs what the guest asks
 * (dev_gpupv.h; docs/GPUP_PLAN.md). The command numbers and header
 * layouts are those of Linux's drivers/hv/dxgkrnl/dxgvmbus.h (facts only:
 * that file is GPL-2.0; this code is vslop's own). Packets arrive as
 * copies (vmbus.h), so each field is read once; only numbers and hex
 * reach the log, never guest text.
 */
#include "dev/dev_gpupv.h"
#include "dev/vmbus.h"
#include "dev/dev_vpci.h"

#define GPV_LOG_MAX     20000u   /* packets logged in full; after that only counted */
#define GPV_REPLY_LEN   64u      /* every completion: an NTSTATUS or handle first, zeros after */
#define GPV_HEX         32u      /* bytes after the command header shown in hex */
#define ST_SUCCESS      0x00000000u
#define ST_NOT_SUPPORTED 0xC00000BBu

/* DXGK command header: u64 command_id, u32 process, u32 channel type (the
 * vGPU form packs async_msg in bit 8), u32 command_type; 24 bytes with its
 * alignment. Interface version 40 and later put a 16-byte extension
 * header first: u32 command_offset (16), u32 reserved, the vGPU LUID. */
#define CMD_HDR    24u
#define EXT_HDR    16u

enum { CMD_SETIOSPACEREGION = 1010, CMD_CREATEPROCESS = 1000 };
static const char *const GLOBAL_NAMES[] = {   /* 1000.. */
    "CREATEPROCESS", "DESTROYPROCESS", "OPENSYNCOBJECT", "DESTROYSYNCOBJECT", "CREATENTSHAREDOBJECT",
    "DESTROYNTSHAREDOBJECT", "SIGNALFENCE", "NOTIFYPROCESSFREEZE", "NOTIFYPROCESSTHAW", "QUERYETWSESSION",
    "SETIOSPACEREGION", "COMPLETETRANSACTION", NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    "SHAREOBJECTWITHHOST", "ISFEATUREENABLED_GLOBAL"
};
static const char *const VGPU_NAMES[] = {     /* 0.. */
    "CREATEDEVICE", "DESTROYDEVICE", "QUERYADAPTERINFO", "DDIQUERYADAPTERINFO", "CREATEALLOCATION",
    "DESTROYALLOCATION", "CREATECONTEXTVIRTUAL", "DESTROYCONTEXT", "CREATESYNCOBJECT", "CREATEPAGINGQUEUE",
    "DESTROYPAGINGQUEUE", "MAKERESIDENT", "EVICT", "ESCAPE", "OPENADAPTER", "CLOSEADAPTER",
    "FREEGPUVIRTUALADDRESS", "MAPGPUVIRTUALADDRESS", "RESERVEGPUVIRTUALADDRESS", "UPDATEGPUVIRTUALADDRESS",
    "SUBMITCOMMAND", "QUERYVIDEOMEMORYINFO", "WAITFORSYNCOBJECTFROMCPU", "LOCK2", "UNLOCK2",
    "WAITFORSYNCOBJECTFROMGPU", "SIGNALSYNCOBJECT", "SIGNALFENCENTSHAREDBYREF", "GETDEVICESTATE",
    "MARKDEVICEASERROR", "ADAPTERSTOP", "SETQUEUEDLIMIT", "OPENRESOURCE", "SETCONTEXTSCHEDULINGPRIORITY",
    "PRESENTHISTORYTOKEN", "SETREDIRECTEDFLIPFENCEVALUE", "GETINTERNALADAPTERINFO", "FLUSHHEAPTRANSITIONS",
    "BLT", "DDIGETSTANDARDALLOCATIONDRIVERDATA", "CDDGDICOMMAND", "QUERYALLOCATIONRESIDENCY", "FLUSHDEVICE",
    "FLUSHADAPTER", "DDIGETNODEMETADATA", "SETEXISTINGSYSMEMSTORE", "ISSYNCOBJECTSIGNALED", "CDDSYNCGPUACCESS",
    "QUERYSTATISTICS", "CHANGEVIDEOMEMORYRESERVATION", "CREATEHWQUEUE", "DESTROYHWQUEUE",
    "SUBMITCOMMANDTOHWQUEUE", "GETDRIVERSTOREFILE", "READDRIVERSTOREFILE", "GETNEXTHARDLINK",
    "UPDATEALLOCATIONPROPERTY", "OFFERALLOCATIONS", "RECLAIMALLOCATIONS", "SETALLOCATIONPRIORITY",
    "GETALLOCATIONPRIORITY", "GETCONTEXTSCHEDULINGPRIORITY", "QUERYCLOCKCALIBRATION", NULL,
    "QUERYRESOURCEINFO", "LOGEVENT", "SETEXISTINGSYSMEMPAGES", "INVALIDATECACHE", "ISFEATUREENABLED"
};
#define NGLOBAL ((uint32_t)(sizeof GLOBAL_NAMES / sizeof GLOBAL_NAMES[0]))
#define NVGPU   ((uint32_t)(sizeof VGPU_NAMES / sizeof VGPU_NAMES[0]))
/* vGPU commands whose result starts with a handle, not an NTSTATUS:
 * answered with zeros (a null handle) */
static const uint32_t HANDLE_FIRST[] = { 0 /* CREATEDEVICE */, 2 /* QUERYADAPTERINFO */, 6 /* CREATECONTEXTVIRTUAL */,
                                         9 /* CREATEPAGINGQUEUE */, 13 /* ESCAPE */, 36 /* GETINTERNALADAPTERINFO */ };

typedef struct {
    const char *name;
    int vgpu;
    uint64_t n, replies;
    uint64_t count[NVGPU];   /* per command once the log is full (global: command - 1000) */
    uint64_t other;          /* unknown commands and packets that are not in-band */
} Gpv;
static Gpv gpv[2];
static uint32_t gpv_logged;
static uint64_t iospace_base, iospace_len;

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int log_ok(void)
{
    if (gpv_logged < GPV_LOG_MAX) { gpv_logged++; return 1; }
    if (gpv_logged == GPV_LOG_MAX) {
        gpv_logged++;
        vlog(LOG_NOTE, "gpup: %u packets logged: the rest are only counted (summary when a channel closes)", GPV_LOG_MAX);
    }
    return 0;
}

static const char *cmd_name(const Gpv *g, uint32_t cmd)
{
    if (!g->vgpu) return cmd >= 1000 && cmd - 1000 < NGLOBAL && GLOBAL_NAMES[cmd - 1000] ? GLOBAL_NAMES[cmd - 1000] : "unknown";
    return cmd < NVGPU && VGPU_NAMES[cmd] ? VGPU_NAMES[cmd] : "unknown";
}
static void count_cmd(Gpv *g, uint32_t cmd)
{
    uint32_t i = g->vgpu ? cmd : cmd - 1000;
    if ((g->vgpu || cmd >= 1000) && i < (g->vgpu ? NVGPU : NGLOBAL)) g->count[i]++;
    else g->other++;
}

/* The answer to a request that wants a completion. */
static void reply(VmbusChan *ch, Gpv *g, const VmbusPkt *p, uint32_t cmd, int known, int show)
{
    uint8_t r[GPV_REPLY_LEN];
    memset(r, 0, sizeof r);
    uint32_t st = ST_NOT_SUPPORTED;
    const char *what = "STATUS_NOT_SUPPORTED";
    if (known && !g->vgpu && cmd == CMD_SETIOSPACEREGION) { st = ST_SUCCESS; what = "STATUS_SUCCESS"; }
    if (known && !g->vgpu && cmd == CMD_CREATEPROCESS) { st = 0; what = "a null process handle"; }
    for (size_t i = 0; known && g->vgpu && i < sizeof HANDLE_FIRST / sizeof HANDLE_FIRST[0]; i++)
        if (HANDLE_FIRST[i] == cmd) { st = 0; what = "a null handle"; }
    memcpy(r, &st, 4);
    int ok = vmbus_send(ch, VMB_PKT_COMP, 0, p->trans_id, r, sizeof r) == 0;
    if (ok) g->replies++;
    if (show) vlog(LOG_NOTE, "gpup: %s #%llu -> completion trans 0x%llX: %s (%u bytes)%s", g->name, (unsigned long long)g->n,
                   (unsigned long long)p->trans_id, what, GPV_REPLY_LEN, ok ? "" : ": not sent (ring full or channel stopped)");
}

static void hex(const uint8_t *p, uint32_t n, char *out, size_t outn)
{
    size_t at = 0;
    if (outn) out[0] = 0;
    for (uint32_t i = 0; i < n && at + 4 < outn; i++)
        at += (size_t)snprintf(out + at, outn - at, "%s%02X", i && !(i % 8) ? " " : "", p[i]);
}

static void on_packet(VmbusChan *ch, void *ctx, const VmbusPkt *p)
{
    Gpv *g = ctx;
    g->n++;
    int show = log_ok();
    int wants = (p->flags & VMB_PKT_FLAG_COMPLETION) != 0;
    if (p->type != VMB_PKT_INBAND) {
        g->other++;
        if (show) vlog(LOG_NOTE, "gpup: %s #%llu packet type %u%s, %u bytes, trans 0x%llX, flags 0x%X: not answered", g->name,
                       (unsigned long long)g->n, (unsigned)p->type, p->type == VMB_PKT_COMP ? " (completion)" : "",
                       (unsigned)p->len, (unsigned long long)p->trans_id, (unsigned)p->flags);
        return;
    }
    uint32_t base = 0;
    uint64_t luid = 0;
    if (p->len >= EXT_HDR + CMD_HDR && le32(p->data) == EXT_HDR) { base = EXT_HDR; luid = le64(p->data + 8); }
    if (p->len < base + CMD_HDR - 4) {   /* the 20 bytes of fields, without the alignment padding */
        g->other++;
        if (show) vlog(LOG_NOTE, "gpup: %s #%llu in-band %u bytes, trans 0x%llX: shorter than a command header",
                       g->name, (unsigned long long)g->n, (unsigned)p->len, (unsigned long long)p->trans_id);
        if (wants) reply(ch, g, p, 0, 0, show);
        return;
    }
    const uint8_t *c = p->data + base;
    uint64_t id = le64(c);
    uint32_t proc = le32(c + 8), word = le32(c + 12), cmd = le32(c + 16);
    const char *name = cmd_name(g, cmd);
    int known = strcmp(name, "unknown") != 0;
    count_cmd(g, cmd);
    if (show) {
        char hx[3 * GPV_HEX + 8], extra[96];
        uint32_t after = p->len > base + CMD_HDR ? p->len - base - CMD_HDR : 0;
        hex(c + CMD_HDR, after < GPV_HEX ? after : GPV_HEX, hx, sizeof hx);
        extra[0] = 0;
        if (!g->vgpu && cmd == CMD_SETIOSPACEREGION && after >= 16) {
            iospace_base = le64(c + CMD_HDR);
            iospace_len = le64(c + CMD_HDR + 8);
            snprintf(extra, sizeof extra, " start 0x%llX length 0x%llX", (unsigned long long)iospace_base,
                     (unsigned long long)iospace_len);
            if (after >= 20) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " shared page gpadl 0x%X",
                                      (unsigned)le32(c + CMD_HDR + 16));
        }
        vlog(LOG_NOTE, "gpup: %s #%llu in-band %u bytes, trans 0x%llX%s: %s%08X:%08X %s (%u), channel type %u%s, "
             "process 0x%X, id %llu;%s data[%u]: %s", g->name, (unsigned long long)g->n, (unsigned)p->len,
             (unsigned long long)p->trans_id, wants ? " (completion asked)" : "", base ? "ext LUID " : "no ext header, ",
             (unsigned)(luid >> 32), (unsigned)luid, name, (unsigned)cmd, (unsigned)(g->vgpu ? word & 0xFF : word),
             g->vgpu && ((word >> 8) & 1) ? " async" : "", (unsigned)proc, (unsigned long long)id, extra, (unsigned)after, hx);
    }
    if (wants) reply(ch, g, p, cmd, known, show);
}

static void on_opened(VmbusChan *ch, void *ctx)
{
    Gpv *g = ctx;
    vlog(LOG_NOTE, "gpup: %s channel open (relid %u)", g->name, (unsigned)vmbus_relid(ch));
}

static void on_closed(VmbusChan *ch, void *ctx)
{
    Gpv *g = ctx;
    vlog(LOG_NOTE, "gpup: %s channel closed (relid %u): %llu packet(s), %llu completion(s) sent", g->name,
         (unsigned)vmbus_relid(ch), (unsigned long long)g->n, (unsigned long long)g->replies);
    if (gpv_logged <= GPV_LOG_MAX) return;   /* everything was logged line by line */
    uint32_t n = g->vgpu ? NVGPU : NGLOBAL;
    for (uint32_t i = 0; i < n; i++)
        if (g->count[i]) vlog(LOG_NOTE, "gpup: %s %s (%u): %llu", g->name, cmd_name(g, g->vgpu ? i : i + 1000),
                              (unsigned)(g->vgpu ? i : i + 1000), (unsigned long long)g->count[i]);
    if (g->other) vlog(LOG_NOTE, "gpup: %s other packets: %llu", g->name, (unsigned long long)g->other);
}

/* A GUID in the wire's order: the first three fields little-endian, the
 * last eight bytes as written. */
static void guid(uint8_t out[16], uint32_t a, uint16_t b, uint16_t c, uint64_t d)
{
    memcpy(out, &a, 4); memcpy(out + 4, &b, 2); memcpy(out + 6, &c, 2);
    for (int i = 0; i < 8; i++) out[8 + i] = (uint8_t)(d >> (56 - 8 * i));
}

static int gpv_direct = 1;
static uint16_t gpv_flags;   /* VSLOP_DEBUG=gpupiface: the DXGK offers ask for a device interface (flag 1) */   /* the two DXGK channels offered as VMBus devices (VSLOP_DEBUG=gpupnodirect: not) */
void gpupv_attach(void)
{
    memset(gpv, 0, sizeof gpv);
    gpv_logged = 0;
    iospace_base = iospace_len = 0;
    VmbusDev d;
    memset(&d, 0, sizeof d);
    d.opened = on_opened; d.packet = on_packet; d.closed = on_closed;
    d.chn_flags = gpv_flags;
    /* the global DXGK channel {dde9cbc0-5060-4436-9448-ea1254a5d177}; IoSpace for the guest to set aside */
    gpv[0].name = "global"; gpv[0].vgpu = 0;
    d.name = "gpup-global";
    guid(d.type_guid, 0xdde9cbc0u, 0x5060, 0x4436, 0x9448ea1254a5d177ull);
    guid(d.inst_guid, 0x5d5b0a1cu, 0x6f73, 0x4c6f, 0x8a7076736c6f7031ull);
    d.mmio_mb = 1024;
    d.ctx = &gpv[0];
    if (gpv_direct && !vmbus_add(&d)) vlog(LOG_WARN, "gpup: no room on the VMBus for the global channel");
    /* one virtual GPU's channel {6e382d18-3336-4f4b-acc4-2b7703d4df4a} */
    gpv[1].name = "vgpu"; gpv[1].vgpu = 1;
    d.name = "gpup-vgpu";
    guid(d.type_guid, 0x6e382d18u, 0x3336, 0x4f4b, 0xacc42b7703d4df4aull);
    guid(d.inst_guid, 0x5d5b0a1cu, 0x6f73, 0x4c6f, 0x8a7076736c6f7032ull);
    d.mmio_mb = 0;
    d.ctx = &gpv[1];
    if (gpv_direct && !vmbus_add(&d)) vlog(LOG_WARN, "gpup: no room on the VMBus for the vGPU channel");
    /* phase 1b: the VMBus PCI bus with the render function 1414:008E, whose
     * configuration space names the vGPU channel (U1: Windows has no driver
     * for the DXGK channels themselves; test31) */
    vpci_attach(d.inst_guid);
}

void gpupv_register(void)
{
    static int seen, on;
    if (!debug_on("gpup", &seen, &on)) return;
    static int nd_seen, nd_on;
    gpv_direct = !debug_on("gpupnodirect", &nd_seen, &nd_on);
    static int if_seen, if_on;
    gpv_flags = debug_on("gpupiface", &if_seen, &if_on) ? 1 : 0;
    if (gpv_flags) vlog(LOG_NOTE, "gpup: VSLOP_DEBUG=gpupiface: the DXGK channels offered with flag 1 (enumerate as a device "
                        "interface, not a PnP device): a test whether vrd finds its channel that way");
    if (!gpv_direct) vlog(LOG_NOTE, "gpup: VSLOP_DEBUG=gpupnodirect: the DXGK channels only through the PCI function, not offered themselves");
    gpupv_attach();
}

uint64_t gpupv_count(int vgpu) { return gpv[vgpu != 0].n; }
uint64_t gpupv_replies(int vgpu) { return gpv[vgpu != 0].replies; }
