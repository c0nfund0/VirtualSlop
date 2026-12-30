/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_gpupv.c - the GPU-PV device, phases 1 and 1c: logs what the guest asks,
 * opens the adapter and answers a few vGPU queries in their own layout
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
#define GPV_HEX         96u      /* bytes after the command header shown in hex */
#define ST_SUCCESS      0x00000000u
#define ST_NOT_SUPPORTED 0xC00000BBu

/* DXGK command header: u64 command_id, u32 process, u32 channel type (the
 * vGPU form packs async_msg in bit 8), u32 command_type; 24 bytes with its
 * alignment. Interface version 40 and later put a 16-byte extension
 * header first: u32 command_offset (16), u32 reserved, the vGPU LUID. */
#define CMD_HDR    24u
#define EXT_HDR    16u

enum { CMD_SETIOSPACEREGION = 1010, CMD_CREATEPROCESS = 1000, CMD_DESTROYPROCESS = 1001, CMD_DESTROYSYNCOBJECT = 1003, CMD_OPENSYNCOBJECT = 1002 };
#define GPV_PROCESS_BASE   0x40000040u   /* host process handles CREATEPROCESS returns, after the adapter's (0x40 apart) */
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
    "GETALLOCATIONPRIORITY", "GETCONTEXTSCHEDULINGPRIORITY", "QUERYCLOCKCALIBRATION", "GETREGISTRYKEYS",
    "QUERYRESOURCEINFO", "LOGEVENT", "SETEXISTINGSYSMEMPAGES", "INVALIDATECACHE", "ISFEATUREENABLED"
};
#define NGLOBAL ((uint32_t)(sizeof GLOBAL_NAMES / sizeof GLOBAL_NAMES[0]))
#define NVGPU   ((uint32_t)(sizeof VGPU_NAMES / sizeof VGPU_NAMES[0]))
/* vGPU commands whose result starts with a handle, not an NTSTATUS:
 * answered with zeros (a null handle) */
static const uint32_t HANDLE_FIRST[] = { 0xFFFFFFFFu /* none left */ };
/* Phase 1c (test40: vrd opened the vGPU channel and sent OPENADAPTER): the
 * commands answered with their own result layout (dxgvmbus.h's *_return) */
enum { V_QUERYADAPTERINFO = 2, V_DDIQUERYADAPTERINFO = 3, V_GETDRIVERSTOREFILE = 53, V_GETNEXTHARDLINK = 55, V_GETREGISTRYKEYS = 63, V_OPENADAPTER = 14, V_CLOSEADAPTER = 15, V_ADAPTERSTOP = 30,
       V_CREATEDEVICE = 0, V_DESTROYDEVICE = 1, V_CREATEALLOCATION = 4, V_DESTROYALLOCATION = 5, V_ESCAPE = 13, V_MAKERESIDENT = 11, V_EVICT = 12, V_FREEGPUVA = 16, V_MAPGPUVA = 17, V_RESERVEGPUVA = 18, V_CREATECONTEXTVIRTUAL = 6, V_DESTROYCONTEXT = 7, V_CREATEPAGINGQUEUE = 9, V_DESTROYPAGINGQUEUE = 10, V_CREATESYNCOBJECT = 8, V_SIGNALSYNCOBJECT = 26, V_FLUSHADAPTER = 43, V_QUERYSTATISTICS = 48, V_GETINTERNALADAPTERINFO = 36, V_DDIGETNODEMETADATA = 44, V_LOGEVENT = 65, V_ISFEATUREENABLED = 68,
       V_WAITFROMCPU = 22, V_LOCK2 = 23, V_UNLOCK2 = 24, V_SUBMITCOMMAND = 20, V_WAITFROMGPU = 25, V_FLUSHDEVICE = 42, V_SETCTXPRIO = 33 };
/* handles from one table, 0x40 apart, as a real host's (WSL2 dump, docs/GPUP_PLAN.md):
 * the adapter first, host processes after it */
#define GPV_HOST_ADAPTER   0x40000000u   /* the host adapter handle OPENADAPTER returns */
#define GPV_HOST_LUID_LO   0x5D5B0A1Cu   /* made up: the host adapter's LUID without a host adapter (the instance GUID's start) */
#define GPV_HOST_LUID_HI   0x4C6F6F73u
#define GPV_IF_VERSION     40u           /* DXGK_VMBUS_INTERFACE_VERSION: from here the extension header and 712-byte GIAI */
#define GPV_IF_HOST        44u           /* what a real host offers (config 0xD0) and answers in OPENADAPTER */
#define GPV_IF_LAST_COMPAT 16u           /* DXGK_VMBUS_LAST_COMPATIBLE_INTERFACE_VERSION */
#define GPV_GIAI_PAD_MAX   4096u         /* zero bytes after GETINTERNALADAPTERINFO's result at most */
#define GPV_QAI_MAX        65536u        /* QUERYADAPTERINFO private data answered at most */
#define GPV_DDIQAI_MAX     16384u        /* DDIQUERYADAPTERINFO output answered at most */
#define GPV_DDIQAI_IN_MAX  64u           /* and its input taken (14: 4 bytes) */
/* GETINTERNALADAPTERINFO's result: device types, driver store copy mode,
 * DDI version, flags (4 bytes each), host adapter LUID (8), description
 * (80 UTF-16), instance id (260 UTF-16), host vGPU LUID (8, from
 * interface version 40) */
#define GIAI_DESC          24u
#define GIAI_INST          (GIAI_DESC + 160u)
#define GIAI_VGPU_LUID     (GIAI_INST + 520u)
#define GIAI_LEN           (GIAI_VGPU_LUID + 8u)

typedef struct {
    const char *name;
    int vgpu;
    uint64_t n, replies;
    uint64_t count[NVGPU];   /* per command once the log is full (global: command - 1000) */
    uint64_t other;          /* unknown commands and packets that are not in-band */
} Gpv;
static Gpv gpv[2];
static uint32_t gpv_logged;
/* A refusal's completion: 8 bytes (the status, 4 zeros) unless
 * VSLOP_GPUP_REFUSE_LEN (4..64). Was 64: more than a guest command's
 * return may hold, and a Windows guest's copy of an oversized completion
 * is the suspect for test55's PAGE_FAULT_IN_NONPAGED_AREA after three
 * refusals in a row. */
static uint32_t gpv_refuse_len = 8;
static unsigned gpv_nodes;      /* the host adapter's engine nodes, counted once per host */
static unsigned gpv_vabits;     /* its GPU virtual address bits, once per host */
/* DXGK_NODEMETADATA (74 bytes, see host_nodes()) */
#define NM_LEN      74u
#define NM_FLAGS    68u
#define NM_GPUMMU   72u
#define NM_IOMMU    73u
static unsigned host_nodes(void);
static uint32_t node_metadata(uint32_t na, uint8_t *o, unsigned *etype);
static int gpv_qai48 = 1;      /* VSLOP_GPUP_QAI48=off: QUERYREGISTRY refused, as before test54 */
static uint32_t gpv_delay_s;   /* VSLOP_GPUP_DELAY_OFFER: seconds (or 'replug': only then) */
static int gpv_delay_replug;
static uint64_t gpv_delay_at;
static uint32_t guest_if_version;   /* OPENADAPTER's, 0 before */
static uint8_t gpv_out[GPV_QAI_MAX + GPV_GIAI_PAD_MAX + 64];
static VmbusChan *gpv_vgpu_ch, *gpv_global_ch;
static int gpv_replug_phase;
static uint32_t gpv_processes;
#define KMTQAI_ADAPTERTYPE 15u   /* KMTQUERYADAPTERINFOTYPE (Linux's d3dkmthk.h) */
#define ST_INVALID_PARAMETER 0xC000000Du
#define ST_NAME_NOT_FOUND    0xC0000034u
#define ST_INSUFFICIENT_RESOURCES 0xC000009Au
#define ST_NO_MORE_FILES     0x80000006u
#define CMD_ISFEATUREENABLED_GLOBAL 1022u
/* QUERYADAPTERINFO types answered, with the exact private data size each
 * must have: the ones a real host answered in the WSL2 dump (the guest's
 * user mode asks them after CREATEPROCESS). None carries a pointer.
 * QF_FWD: the host's D3DKMTQueryAdapterInfo on the backing adapter, with
 * any physical adapter index in the input set to 0 (pidx: its offset);
 * QF_ONE: one physical adapter; QF_UMD: UMDRIVERNAME, versions 0..3
 * (D3D9..D3D12: a Windows guest's D3D11 needs them; the WSL2 host
 * refused 0..2 to its Linux guest; UMDNAMES=off: version 3 only);
 * QF_REG: QUERYREGISTRY, D3DDDI_QUERYREGISTRY_INFO (552 bytes) and room
 * for the value after it (test52's guest: 1072 bytes, DRIVERIMAGEPATH),
 * the host's D3DKMT on the backing adapter - only the four query types
 * (service key, adapter key, driver store path, driver image path: the
 * driver's own keys, read-only; docs "GPU paravirtualization", Registry
 * access from UMD), the value name terminated, the physical adapter 0;
 * without a host D3DKMT STATUS_OBJECT_NAME_NOT_FOUND (a real host's
 * answer to the WSL2 guest's one). Everything else: STATUS_NOT_SUPPORTED. */
enum { QF_FWD = 1, QF_ONE, QF_UMD, QF_REG, QF_NODE, QF_UMDPRIV };
#define QREG_LEN      552u     /* D3DDDI_QUERYREGISTRY_INFO with an 8-byte value */
#define QREG_NAME     8u       /* ValueName[260], UTF-16 */
#define QREG_VTYPE    528u
#define QREG_PIDX     532u
#define QREG_OUTSIZE  536u
#define QREG_STATUS   540u
#define QREG_MAX      (QREG_LEN + 32768u)
static const struct { uint8_t type, how; int8_t pidx; uint32_t size; } QAI_OK[] = {
    { 15, QF_FWD, -1, 4 },     /* ADAPTERTYPE */
    { 57, QF_FWD, -1, 4 },     /* ADAPTERTYPE_RENDER */
    { 13, QF_FWD, -1, 4 },     /* DRIVERVERSION */
    { 56, QF_FWD, -1, 4 },     /* DRIVERVERSION_RENDER */
    { 18, QF_FWD, -1, 8 },     /* UMD_DRIVER_VERSION */
    { 17, QF_FWD, -1, 12 },    /* WDDM_1_2_CAPS */
    { 3, QF_FWD, -1, 24 },     /* GETSEGMENTSIZE */
    { 31, QF_FWD, 0, 28 },     /* PHYSICALADAPTERDEVICEIDS: physical adapter index at 0 */
    { 61, QF_FWD, 4, 56 },     /* NODEPERFDATA: node ordinal, physical adapter index at 4 */
    { 62, QF_FWD, 0, 64 },     /* ADAPTERPERFDATA: physical adapter index at 0 */
    { 60, QF_FWD, -1, 80 },    /* QUERY_ADAPTER_UNIQUE_GUID */
    { 65, QF_FWD, -1, 8192 },  /* DRIVER_DESCRIPTION */
    { 66, QF_FWD, -1, 8192 },  /* DRIVER_DESCRIPTION_RENDER */
    { 55, QF_FWD, -1, 4 },     /* CHECKDRIVERUPDATESTATUS_RENDER */
    { 27, QF_FWD, -1, 4 },     /* XBOX */
    { 22, QF_FWD, -1, 4 },     /* WDDM_1_3_CAPS */
    { 49, QF_FWD, -1, 8 },     /* KMD_DRIVER_VERSION */
    { 76, QF_FWD, -1, 4 },     /* CROSSADAPTERRESOURCE_SUPPORT */
    { 24, QF_FWD, -1, 4 },     /* WDDM_2_0_CAPS (test74) */
    { 77, QF_FWD, -1, 4 },     /* WDDM_3_0_CAPS (test74) */
    { 34, QF_FWD, 0, 12 },     /* QUERY_GPUMMU_CAPS (test75): physical adapter index at 0 */
    { 0, QF_UMDPRIV, -1, 65536 },   /* UMDRIVERPRIVATE: the UMD's private query to its KMD, any size up to 64 KB; off unless UMDPRIVATE=on */
    { 25, QF_NODE, -1, 78 },   /* NODEMETADATA: +0 node ordinal and adapter index, +4 the host's node, as DDIGETNODEMETADATA's */
    { 30, QF_ONE, -1, 4 },     /* PHYSICALADAPTERCOUNT */
    { 1, QF_UMD, -1, 524 },    /* UMDRIVERNAME: version, 260 UTF-16 */
    { 48, QF_REG, -1, QREG_LEN },   /* QUERYREGISTRY */
};
static GpupHost gpv_host;   /* the host adapter (gpupv_set_host()), valid 0: none */
static uint64_t iospace_base, iospace_len;
static void ios_reset(void);

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void hex(const uint8_t *p, uint32_t n, char *out, size_t outn);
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
    (void)g;   /* by number: vGPU commands (0..) come on the global channel too with async messages */
    if (cmd >= 1000) return cmd >= 1000 && cmd - 1000 < NGLOBAL && GLOBAL_NAMES[cmd - 1000] ? GLOBAL_NAMES[cmd - 1000] : "unknown";
    return cmd < NVGPU && VGPU_NAMES[cmd] ? VGPU_NAMES[cmd] : "unknown";
}
static void count_cmd(Gpv *g, uint32_t cmd)
{
    if (cmd < 1000) g = &gpv[1];   /* a vGPU command, on whichever channel it came */
    uint32_t i = g->vgpu ? cmd : cmd - 1000;
    if ((g->vgpu || cmd >= 1000) && i < (g->vgpu ? NVGPU : NGLOBAL)) g->count[i]++;
    else g->other++;
}

static uint32_t if_version(void) { return gpv_host.if_version ? gpv_host.if_version : GPV_IF_HOST; }
static uint64_t vgpu_luid(void) { return gpv_host.vgpu_luid ? gpv_host.vgpu_luid : VPCI_VGPU_LUID; }
static uint64_t host_luid(void)
{
    return gpv_host.valid ? (uint64_t)gpv_host.luid_hi << 32 | gpv_host.luid_lo : (uint64_t)GPV_HOST_LUID_HI << 32 | GPV_HOST_LUID_LO;
}

/* GETINTERNALADAPTERINFO's result, n bytes (GIAI_LEN, or 8 fewer below
 * interface version 40): from the host adapter when there is one, else
 * made-up LUIDs and a description; the vGPU LUID last. */
static void giai_pack(uint8_t *r, uint32_t n, const GpupHost *h)
{
    static const char desc[] = "vslop GPU-PV (no host adapter)";
    memset(r, 0, n);
    if (h->valid) {
        put32(r, h->device_types); put32(r + 4, h->copy_mode); put32(r + 8, h->ddi_version); put32(r + 12, h->flags);
        put32(r + 16, h->luid_lo); put32(r + 20, h->luid_hi);
        for (uint32_t i = 0; i < 79 && h->desc[i]; i++) { r[GIAI_DESC + 2 * i] = (uint8_t)h->desc[i]; r[GIAI_DESC + 2 * i + 1] = (uint8_t)(h->desc[i] >> 8); }
        for (uint32_t i = 0; i < 259 && h->inst[i]; i++) { r[GIAI_INST + 2 * i] = (uint8_t)h->inst[i]; r[GIAI_INST + 2 * i + 1] = (uint8_t)(h->inst[i] >> 8); }
    } else {
        put32(r + 16, GPV_HOST_LUID_LO); put32(r + 20, GPV_HOST_LUID_HI);
        for (uint32_t i = 0; desc[i]; i++) r[GIAI_DESC + 2 * i] = (uint8_t)desc[i];
    }
    if (n >= GIAI_LEN) { uint64_t v = vgpu_luid(); put32(r + GIAI_VGPU_LUID, (uint32_t)v); put32(r + GIAI_VGPU_LUID + 4, (uint32_t)(v >> 32)); }
}

/* What GETINTERNALADAPTERINFO sent, field by field (numbers; the strings
 * are the host's or vslop's own, printable ASCII shown, the rest '?'). */
static void giai_show(const uint8_t *r, uint32_t n, uint32_t pad)
{
    char d[81], in[100];
    for (uint32_t i = 0; i < 80; i++) { uint16_t ch = (uint16_t)(r[GIAI_DESC + 2 * i] | r[GIAI_DESC + 2 * i + 1] << 8); d[i] = !ch ? 0 : ch >= 0x20 && ch < 0x7F ? (char)ch : '?'; if (!ch) break; }
    d[80] = 0;
    for (uint32_t i = 0; i < 99; i++) { uint16_t ch = (uint16_t)(r[GIAI_INST + 2 * i] | r[GIAI_INST + 2 * i + 1] << 8); in[i] = !ch ? 0 : ch >= 0x20 && ch < 0x7F ? (char)ch : '?'; if (!ch) break; }
    in[99] = 0;
    vlog(LOG_NOTE, "gpup: GETINTERNALADAPTERINFO as sent (%u bytes + %u zero): +0 device types 0x%08X, +4 driver store copy mode %u, "
         "+8 DDI version 0x%X, +12 flags 0x%08X (secure VM %u, VM reset %u, VAIL %u, HW sched on %u, capable %u, VA-backed %u, async %u, "
         "HW support state %u), +16 host adapter LUID %08X:%08X", (unsigned)n, (unsigned)pad, (unsigned)le32(r), (unsigned)le32(r + 4),
         (unsigned)le32(r + 8), (unsigned)le32(r + 12), (unsigned)(le32(r + 12) & 1), (unsigned)(le32(r + 12) >> 1 & 1),
         (unsigned)(le32(r + 12) >> 2 & 1), (unsigned)(le32(r + 12) >> 3 & 1), (unsigned)(le32(r + 12) >> 4 & 1),
         (unsigned)(le32(r + 12) >> 5 & 1), (unsigned)(le32(r + 12) >> 6 & 1), (unsigned)(le32(r + 12) >> 7 & 3),
         (unsigned)le32(r + 20), (unsigned)le32(r + 16));
    vlog(LOG_NOTE, "gpup: GETINTERNALADAPTERINFO as sent: +24 description \"%s\", +184 instance id \"%s%s\"%s", d, in,
         r[GIAI_INST + 198] ? "..." : "", n >= GIAI_LEN ? "" : ", no vGPU LUID (below interface version 40)");
    if (n >= GIAI_LEN)
        vlog(LOG_NOTE, "gpup: GETINTERNALADAPTERINFO as sent: +704 host vGPU LUID %08X:%08X", (unsigned)le32(r + GIAI_VGPU_LUID + 4),
             (unsigned)le32(r + GIAI_VGPU_LUID));
}

static const char *gpv_getenv(const char *name);
/* ---- Phase 2: the object proxy (docs/GPUP_PLAN.md, "The object model").
 * Every object the guest creates gets a vslop handle from one table
 * (0x40400000 + slot * 0x40: never a host handle); the host object behind
 * it, if any, stays on this side. Limits: GPV_OBJ_MAX in all,
 * GPV_OBJ_PER_PROC per guest process. Torn down at CLOSEADAPTER, when
 * the vGPU channel closes (replug, guest unload), at DESTROYPROCESS for
 * that process's, and at VM exit (the host's device with it). */
enum { GO_FREE = 0, GO_SYNC = 1, GO_DEVICE = 2, GO_CONTEXT = 3, GO_PAGINGQUEUE = 4, GO_RESOURCE = 5, GO_ALLOCATION = 6, GO_VARANGE = 7 };
typedef struct {
    uint8_t type;
    uint8_t sync_type;      /* D3DDDI_SYNCHRONIZATIONOBJECT_TYPE; a context's node */
    uint16_t flags;         /* D3DDDI_SYNCHRONIZATIONOBJECT_FLAGS (the bits taken) */
    uint32_t proc;          /* the guest's process handle (0: the guest's kernel) */
    uint32_t device;        /* the vslop device handle it was made on (0: none) */
    uint32_t host;          /* the host object (0: none, emulated) */
    uint64_t fence;         /* a fence's value */
    uint64_t ios;           /* its page in the guest's IoSpace (guest-physical, the offset in it), 0: none */
    uint64_t va, va_size;   /* a GPU VA range the guest mapped or reserved */
    uint32_t parent;        /* a paging queue's sync object: the queue; a resource's allocation: the resource (the host destroys them with it) */
    uint32_t lock_refs;     /* an allocation's LOCK2s not yet unlocked */
    uint32_t host_wait;     /* a paging queue's sync object: the host's (owned by the host queue, for waits only) */
    uint64_t lock_gpa, lock_va, lock_size, lock_bounce;   /* where the guest sees it, the host's CPU address, the bytes, route B's copy (0: none) */
    uint32_t alias;         /* a sync object OPENSYNCOBJECT made: the one it opened (its host object in host_wait, not owned) */
} GpvObj;
#define GPV_OBJ_MAX      16384u
#define GPV_OBJ_PER_PROC 8192u
#define GPV_OBJ_BASE     0x40400000u
#define GPV_OBJ_GLOBAL   2u           /* a shared object's global handle: its handle + 2 */
static GpvObj gpv_obj[GPV_OBJ_MAX];
static unsigned gpv_nobj;
static uint32_t obj_handle(unsigned slot) { return GPV_OBJ_BASE + ((uint32_t)slot << 6); }
/* the slot of handle h (its global handle too) if it is a live object of type t, else -1 */
static int obj_find(uint32_t h, uint8_t t)
{
    if (h < GPV_OBJ_BASE) return -1;
    uint32_t o = h - GPV_OBJ_BASE;
    if ((o & 0x3Fu) != 0 && (o & 0x3Fu) != GPV_OBJ_GLOBAL) return -1;
    o >>= 6;
    if (o >= GPV_OBJ_MAX || gpv_obj[o].type != t) return -1;
    return (int)o;
}
static int obj_new(uint8_t t, uint32_t proc)
{
    if (gpv_nobj >= GPV_OBJ_MAX) return -1;
    unsigned per = 0;
    for (unsigned i = 0; i < GPV_OBJ_MAX; i++) if (gpv_obj[i].type && gpv_obj[i].proc == proc) per++;
    if (per >= GPV_OBJ_PER_PROC) return -1;
    for (unsigned i = 0; i < GPV_OBJ_MAX; i++)
        if (!gpv_obj[i].type) { memset(&gpv_obj[i], 0, sizeof gpv_obj[i]); gpv_obj[i].type = t; gpv_obj[i].proc = proc; gpv_nobj++; return (int)i; }
    return -1;
}
/* The IoSpace page mapper. The guest sets a window of guest-physical
 * addresses aside for the host (SETIOSPACEREGION, global 1010); host
 * pages the guest must read (a paging queue's fence, a monitored
 * fence's value) are mapped there read-only, one slot of 4 KB each, a
 * host page mapped once however many objects share it (refs). Limits:
 * GPV_IOS_MAX slots, the window's size. The window must be above the
 * guest's RAM, page aligned and inside 46 address bits; it is not
 * changed while pages are mapped. IOSPACE=off maps nothing (the objects
 * that need a page are refused). */
#define GPV_IOS_MAX  16384u   /* 64 MB of the window */
#define GPV_PAGE     4096ull
static struct { uint64_t host; uint32_t refs; } gpv_ios[GPV_IOS_MAX];
static unsigned gpv_ios_used;
static int ios_window_ok(uint64_t base, uint64_t len)
{
    uint64_t ram_top = RAM_HIGH_BASE + ram_high, wb = 0, ws = 0;
    return base && len >= GPV_PAGE && !(base & (GPV_PAGE - 1)) && !(len & (GPV_PAGE - 1)) && base >= ram_top &&
           len <= (1ull << 46) && base <= (1ull << 46) - len &&
           vmbus_mmio_window(&wb, &ws) && base >= wb && len <= ws && base - wb <= ws - len;   /* inside the VMBus MMIO window (review finding 7) */
}
/* host_va's page mapped in the window; *gpa: its guest-physical address
 * with host_va's offset in the page. 0: done. */
static int ios_map(uint64_t host_va, uint64_t *gpa)
{
    const char *v = gpv_getenv("VSLOP_GPUP_IOSPACE");
    if ((v && !strcmp(v, "off")) || !gpv_host.iospace_map || !host_va || !ios_window_ok(iospace_base, iospace_len)) return -1;
    uint64_t page = host_va & ~(GPV_PAGE - 1), off = host_va & (GPV_PAGE - 1);
    uint64_t slots = iospace_len / GPV_PAGE;
    if (slots > GPV_IOS_MAX) slots = GPV_IOS_MAX;
    int fr = -1;
    for (unsigned i = 0; i < slots; i++) {
        if (gpv_ios[i].refs && gpv_ios[i].host == page) { gpv_ios[i].refs++; *gpa = iospace_base + i * GPV_PAGE + off; return 0; }
        if (!gpv_ios[i].refs && fr < 0) fr = (int)i;
    }
    if (fr < 0) return -1;
    uint64_t g = iospace_base + (uint64_t)(unsigned)fr * GPV_PAGE;
    if (gpv_host.iospace_map(g, page, (uint32_t)GPV_PAGE) != 0) return -1;
    gpv_ios[fr].host = page; gpv_ios[fr].refs = 1; gpv_ios_used++;
    *gpa = g + off;
    return 0;
}
/* Read-write ranges (LOCK2): above the page slots, from GPV_RNG_BASE
 * of the window up to GPV_RNG_SPAN more (test77: the guest keeps its
 * allocations locked, 64 MB of slots were not enough), at most
 * GPV_RNG_MAX ranges, sorted by offset, first fit. Never shared. */
#define GPV_RNG_BASE  ((uint64_t)GPV_IOS_MAX * GPV_PAGE)
#define GPV_RNG_SPAN  (4ull << 30)
#define GPV_RNG_MAX   4096u
static struct { uint64_t off, size; } gpv_rng[GPV_RNG_MAX];
static unsigned gpv_nrng;
static uint64_t gpv_rng_bytes;
/* host memory at host_va (page aligned), size bytes, mapped read-write
 * in a free part of the range area; *gpa: where. 0: done. */
static int ios_map_range(uint64_t host_va, uint64_t size, uint64_t *gpa)
{
    const char *v = gpv_getenv("VSLOP_GPUP_IOSPACE");
    if ((v && !strcmp(v, "off")) || !gpv_host.iospace_map_rw || !host_va || (host_va & (GPV_PAGE - 1)) || !size ||
        (size & (GPV_PAGE - 1)) || size > 0xFFFFF000ull || !ios_window_ok(iospace_base, iospace_len) || gpv_nrng >= GPV_RNG_MAX)
        return -1;
    uint64_t lim = iospace_len < GPV_RNG_BASE + GPV_RNG_SPAN ? iospace_len : GPV_RNG_BASE + GPV_RNG_SPAN;
    uint64_t at = GPV_RNG_BASE;
    unsigned i = 0;
    for (; i < gpv_nrng; i++) {   /* at most GPV_RNG_MAX steps */
        if (gpv_rng[i].off >= at && gpv_rng[i].off - at >= size) break;
        at = gpv_rng[i].off + gpv_rng[i].size;
    }
    if (at > lim || lim - at < size) return -1;
    if (gpv_host.iospace_map_rw(iospace_base + at, host_va, (uint32_t)size) != 0) return -1;
    memmove(&gpv_rng[i + 1], &gpv_rng[i], (gpv_nrng - i) * sizeof gpv_rng[0]);
    gpv_rng[i].off = at; gpv_rng[i].size = size;
    gpv_nrng++; gpv_rng_bytes += size;
    *gpa = iospace_base + at;
    return 0;
}
static void ios_unmap_range(uint64_t gpa, uint64_t size)
{
    if (gpa < iospace_base || !size) return;
    uint64_t off = gpa - iospace_base;
    for (unsigned i = 0; i < gpv_nrng; i++)
        if (gpv_rng[i].off == off && gpv_rng[i].size == size) {
            if (gpv_host.iospace_unmap) gpv_host.iospace_unmap(gpa, (uint32_t)size);
            memmove(&gpv_rng[i], &gpv_rng[i + 1], (gpv_nrng - i - 1) * sizeof gpv_rng[0]);
            gpv_nrng--; gpv_rng_bytes -= size;
            return;
        }
}
static void ios_unmap(uint64_t gpa)
{
    if (gpa < iospace_base || gpa - iospace_base >= (uint64_t)GPV_IOS_MAX * GPV_PAGE) return;
    unsigned i = (unsigned)((gpa - iospace_base) / GPV_PAGE);
    if (!gpv_ios[i].refs || --gpv_ios[i].refs) return;
    if (gpv_host.iospace_unmap) gpv_host.iospace_unmap(iospace_base + i * GPV_PAGE, (uint32_t)GPV_PAGE);
    gpv_ios[i].host = 0; gpv_ios_used--;
}
static void ios_reset(void)
{
    for (unsigned i = 0; i < GPV_IOS_MAX; i++)
        if (gpv_ios[i].refs && gpv_host.iospace_unmap) gpv_host.iospace_unmap(iospace_base + i * GPV_PAGE, (uint32_t)GPV_PAGE);
    memset(gpv_ios, 0, sizeof gpv_ios);
    gpv_ios_used = 0;
    for (unsigned i = 0; i < gpv_nrng; i++)
        if (gpv_host.iospace_unmap) gpv_host.iospace_unmap(iospace_base + gpv_rng[i].off, (uint32_t)gpv_rng[i].size);
    gpv_nrng = 0; gpv_rng_bytes = 0;
}
static uint32_t obj_host_device(uint32_t dev)
{
    int d = obj_find(dev, GO_DEVICE);
    return d >= 0 ? gpv_obj[d].host : 0;
}
/* a locked allocation's guest view goes (route B: the guest's bytes
 * back to the host first when host_call), then the host's lock */
static void lock_drop(GpvObj *o, int host_call)
{
    if (!o->lock_refs) return;
    ios_unmap_range(o->lock_gpa, o->lock_size);
    if (o->lock_bounce) {
        if (host_call && o->lock_va) memcpy((void *)(uintptr_t)o->lock_va, (const void *)(uintptr_t)o->lock_bounce, (size_t)o->lock_size);
        if (gpv_host.bounce_free) gpv_host.bounce_free(o->lock_bounce, o->lock_size);
    }
    if (host_call && gpv_host.unlock2) gpv_host.unlock2(obj_host_device(o->device), o->host);
    o->lock_refs = 0; o->lock_gpa = o->lock_va = o->lock_size = o->lock_bounce = 0;
}
static void waits_cancel(int all, uint32_t device);
/* paging queues destroyed with their device, for the guest's own
 * DESTROYPAGINGQUEUE after it (a short ring; an entry answers once) */
#define GPV_PQ_GONE 64u
static struct { uint32_t h, proc; } gpv_pq_gone[GPV_PQ_GONE];
static unsigned gpv_pq_gone_n;
static void obj_free(unsigned slot)
{
    GpvObj *o = &gpv_obj[slot];
    if (o->ios) ios_unmap(o->ios);   /* the guest's view goes before the host object */
    if (o->type == GO_ALLOCATION) lock_drop(o, 1);
    if (o->type == GO_DEVICE) waits_cancel(0, obj_handle(slot));
    if (o->type == GO_PAGINGQUEUE) {   /* its sync object: the host's goes with the queue */
        uint32_t h = obj_handle(slot);
        for (unsigned i = 0; i < GPV_OBJ_MAX; i++)
            if (gpv_obj[i].type == GO_SYNC && gpv_obj[i].parent == h) { if (gpv_obj[i].ios) ios_unmap(gpv_obj[i].ios); memset(&gpv_obj[i], 0, sizeof gpv_obj[i]); gpv_nobj--; }
        if (o->host && gpv_host.pq_destroy) gpv_host.pq_destroy(o->host);
    }
    if (o->type == GO_DEVICE) {   /* what was made on it first, while its host device lives */
        uint32_t h = obj_handle(slot);
        for (unsigned i = 0; i < GPV_OBJ_MAX; i++) if (i != slot && gpv_obj[i].type && gpv_obj[i].device == h) obj_free(i);
    }
    if (o->type == GO_RESOURCE) {   /* its allocations: the host's go with the resource */
        uint32_t h = obj_handle(slot);
        for (unsigned i = 0; i < GPV_OBJ_MAX; i++)   /* an emulated resource's (no host resource): each its own host allocation */
            if (gpv_obj[i].type == GO_ALLOCATION && gpv_obj[i].parent == h) {
                if (!o->host) { obj_free(i); continue; }
                lock_drop(&gpv_obj[i], 1); memset(&gpv_obj[i], 0, sizeof gpv_obj[i]); gpv_nobj--;
            }
        if (o->host && gpv_host.alloc_destroy && !(o->flags & GPV_OF_BORROWED)) gpv_host.alloc_destroy(obj_host_device(o->device), o->host, NULL, 0);
    }
    if (o->type == GO_ALLOCATION && o->host && gpv_host.alloc_destroy && !(o->flags & GPV_OF_BORROWED)) {
        int ps = o->parent ? obj_find(o->parent, GO_RESOURCE) : -1;
        gpv_host.alloc_destroy(obj_host_device(o->device), ps >= 0 ? gpv_obj[ps].host : 0, &o->host, 1);
    }
    if (o->type == GO_VARANGE && o->va_size && gpv_host.free_va) gpv_host.free_va(o->va, o->va_size);
    if (o->type == GO_SYNC) {   /* what OPENSYNCOBJECT made from it loses the host object */
        uint32_t h = obj_handle(slot);
        for (unsigned i = 0; i < GPV_OBJ_MAX; i++)
            if (gpv_obj[i].type == GO_SYNC && gpv_obj[i].alias == h) { gpv_obj[i].alias = 0; gpv_obj[i].host_wait = 0; }
    }
    if (o->type == GO_SYNC && o->host && gpv_host.sync_destroy) gpv_host.sync_destroy(o->host);
    if (o->type == GO_CONTEXT && o->host && gpv_host.context_destroy) gpv_host.context_destroy(o->host);
    if (o->type == GO_DEVICE && o->host && gpv_host.device_destroy) gpv_host.device_destroy(o->host);
    if (o->type) gpv_nobj--;
    memset(o, 0, sizeof *o);
    gpvp_sweep();   /* route B: buffers and borrowed handles whose objects went (after the host's) */
}
/* all of them (proc_only: only process proc's); returns how many */
static unsigned objects_drop(int proc_only, uint32_t proc, const char *why)
{
    unsigned n = 0;
    for (unsigned i = 0; i < GPV_OBJ_MAX; i++)
        if (gpv_obj[i].type && (!proc_only || gpv_obj[i].proc == proc)) { obj_free(i); n++; }
    if (!proc_only) { waits_cancel(1, 0); ios_reset(); }
    if (!proc_only && gpv_host.objects_reset) gpv_host.objects_reset();
    if (n || !proc_only) vlog(LOG_NOTE, "gpup: objects: %u dropped (%s), %u left", n, why, gpv_nobj);
    return n;
}
/* the object table for dev_gpupv_present.c (dev_gpupv.h, internal) */
int gpv_obj_get(uint32_t h, int type, GpvObjInfo *i)
{
    int s = obj_find(h, (uint8_t)type);
    if (s >= 0 && i) {
        const GpvObj *o = &gpv_obj[s];
        i->type = o->type; i->flags = o->flags; i->proc = o->proc; i->device = o->device; i->host = o->host; i->parent = o->parent;
        i->host_wait = o->host_wait;
    }
    return s;
}
int gpv_obj_slot_live(unsigned slot, uint32_t handle) { return slot < GPV_OBJ_MAX && gpv_obj[slot].type && obj_handle(slot) == handle; }
int gpv_obj_add(int type, uint32_t proc, uint32_t device, uint32_t host, uint32_t parent, uint16_t flags)
{
    int s = obj_new((uint8_t)type, proc);
    if (s >= 0) { gpv_obj[s].device = device; gpv_obj[s].host = host; gpv_obj[s].parent = parent; gpv_obj[s].flags = flags; }
    return s;
}
uint32_t gpv_obj_handle_of(unsigned slot) { return obj_handle(slot); }
void gpv_obj_drop(unsigned slot) { if (slot < GPV_OBJ_MAX && gpv_obj[slot].type) obj_free(slot); }
unsigned gpv_obj_count(void) { return gpv_nobj; }
unsigned gpv_obj_children(uint32_t parent, int type, unsigned *slots, unsigned max)
{
    unsigned k = 0;
    for (unsigned i = 0; i < GPV_OBJ_MAX && parent; i++)
        if (gpv_obj[i].type == (uint8_t)type && gpv_obj[i].parent == parent) { if (k < max) slots[k] = i; k++; }
    return k;
}
_Static_assert((int)GO_DEVICE == (int)GPV_GO_DEVICE && (int)GO_RESOURCE == (int)GPV_GO_RESOURCE && (int)GO_ALLOCATION == (int)GPV_GO_ALLOCATION &&
               (int)GO_SYNC == (int)GPV_GO_SYNC && (int)GO_CONTEXT == (int)GPV_GO_CONTEXT && (int)GO_PAGINGQUEUE == (int)GPV_GO_PAGINGQUEUE,
               "dev_gpupv.h object types");
int gpupv_qai_known(uint32_t type)
{
    for (size_t i = 0; i < sizeof QAI_OK / sizeof QAI_OK[0]; i++) if (QAI_OK[i].type == type) return 1;
    return 0;
}
const GpupHost *gpv_host_get(void) { return &gpv_host; }
const char *gpv_env(const char *name) { return gpv_getenv(name); }
int gpv_switch_off(const char *name)
{
    char k[48];
    snprintf(k, sizeof k, "VSLOP_GPUP_%s", name);
    const char *v = gpv_getenv(k);
    return v && !strcmp(v, "off");
}

/* CREATESYNCOBJECT (vGPU 8). The request (the guest's sender, build
 * 26100): +0 hDevice (0: an adapter object), +8 D3DDDI_SYNCHRONIZATION-
 * OBJECTINFO2 (+8 type, +12 flags, +16 the 64-byte union, +80 the shared
 * handle), +88 hSyncObject, +96 the client hint. The return (32 bytes):
 * +0 the sync object, +4 the global (shared) handle - a device-less
 * object must have one -, +8 the fence's GPU VA, +16 its storage address
 * in the IoSpace, +24 the offset there (monitored fences only). Taken:
 * type 3 (FENCE) with flags bits 0..7 (shared, NT sharing, cross
 * adapter, top of pipe, no signal, no wait, no max on TDR, no GPU
 * access); types 1 (MUTEX: +16 its initial state) and 2 (SEMAPHORE:
 * +16 the maximum, +20 the initial count) as host objects the same way
 * (numbers only); refused: CPU notifications (a guest event). Type 5 (MONITORED_FENCE, on a device with a
 * host device: +16 the initial value, +40 the engine affinity): a host
 * monitored fence, its value page mapped read-only in the guest's
 * IoSpace (the IoSpace page mapper), its GPU VA the host's; MONFENCE=off
 * refuses them. */
#define SO_DEVICE   0u
#define SO_TYPE     8u
#define SO_FLAGS    12u
#define SO_INITIAL  16u     /* the union: a fence's initial value */
#define SO_SHARED   80u
#define SO_HINT     96u
#define SO_LEN      100u
#define SO_RET_LEN  32u
static uint32_t create_sync(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    if (after < SO_LEN) { snprintf(wb, wbn, "CREATESYNCOBJECT: %u bytes, not the 100 of the layout: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t dev = le32(a + SO_DEVICE), type = le32(a + SO_TYPE), flags = le32(a + SO_FLAGS), hint = le32(a + SO_HINT);
    const char *v = gpv_getenv("VSLOP_GPUP_SYNC");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "CREATESYNCOBJECT type %u: refused (VSLOP_GPUP_SYNC=off)", (unsigned)type); return ST_NOT_SUPPORTED; }
    const char *mv = gpv_getenv("VSLOP_GPUP_MONFENCE");
    if (type != 1 && type != 2 && type != 3 && !(type == 5 && !(mv && !strcmp(mv, "off")))) {
        snprintf(wb, wbn, "CREATESYNCOBJECT type %u (%s): refused", (unsigned)type, type == 5 ? "monitored fence: MONFENCE=off" : "not taken");
        return ST_NOT_SUPPORTED;
    }
    if (flags & ~0xFFu) { snprintf(wb, wbn, "CREATESYNCOBJECT flags 0x%X: bits past 7, refused", (unsigned)flags); return ST_INVALID_PARAMETER; }
    int ds = dev ? obj_find(dev, GO_DEVICE) : -1;
    if (dev && ds < 0) { snprintf(wb, wbn, "CREATESYNCOBJECT on device 0x%X: not ours, refused", (unsigned)dev); return ST_INVALID_PARAMETER; }
    if (type == 5 && (ds < 0 || !gpv_obj[ds].host || gpv_obj[ds].proc != proc || !gpv_host.sync_create)) {
        snprintf(wb, wbn, "CREATESYNCOBJECT monitored fence on device 0x%X: not this process's device with a host device, refused", (unsigned)dev);
        return ST_INVALID_PARAMETER;
    }
    int s = obj_new(GO_SYNC, proc);
    if (s < 0) { snprintf(wb, wbn, "CREATESYNCOBJECT: %u objects (limit %u, %u per process): refused", gpv_nobj, GPV_OBJ_MAX, GPV_OBJ_PER_PROC); return 0xC000009Au; }
    GpvObj *o = &gpv_obj[s];
    o->sync_type = (uint8_t)type; o->flags = (uint16_t)flags; o->device = dev; o->fence = le64(a + SO_INITIAL);
    int32_t hs = (int32_t)ST_NOT_SUPPORTED;
    const char *hv = gpv_getenv("VSLOP_GPUP_HOSTSYNC");
    uint64_t cva = 0, gva = 0;
    if (type == 5) {
        uint32_t ho = 0;
        hs = gpv_host.sync_create(gpv_obj[ds].host, type, flags & 0xF8u, o->fence, le32(a + SO_INITIAL + 24), &ho, &cva, &gva);
        if (hs >= 0) { o->host = ho; o->va = gva; }
        if (hs < 0 || !ho || ios_map(cva, &o->ios) != 0) {
            uint32_t nh = o->host;
            obj_free((unsigned)s);
            snprintf(wb, wbn, "CREATESYNCOBJECT monitored fence on device 0x%X: host NTSTATUS 0x%08X, %s: refused", (unsigned)dev, (unsigned)hs,
                     hs < 0 || !nh ? "no host fence" : "its page not mapped in the IoSpace (IOSPACE, the window, the limit)");
            return hs < 0 ? (uint32_t)hs : ST_INSUFFICIENT_RESOURCES;
        }
    } else if (gpv_host.sync_create && !(hv && !strcmp(hv, "0"))) {
        uint32_t ho = 0;
        hs = gpv_host.sync_create(ds >= 0 ? gpv_obj[ds].host : 0, type, flags & 0xF8u, o->fence, 0, &ho, &cva, &gva);   /* never shared on the host */
        if (hs >= 0) o->host = ho;
    }
    uint32_t h = obj_handle((unsigned)s);
    memset(r, 0, SO_RET_LEN);
    put32(r, h);
    put32(r + 4, h + GPV_OBJ_GLOBAL);
    if (type == 5) {   /* +8 the GPU VA, +16 the storage page, +24 the offset in it */
        put32(r + 8, (uint32_t)gva); put32(r + 12, (uint32_t)(gva >> 32));
        uint64_t pg = o->ios & ~(GPV_PAGE - 1);
        put32(r + 16, (uint32_t)pg); put32(r + 20, (uint32_t)(pg >> 32));
        put32(r + 24, (uint32_t)(o->ios & (GPV_PAGE - 1)));
        snprintf(wb, wbn, "CREATESYNCOBJECT monitored fence on device 0x%X, initial %llu, process 0x%X: sync object 0x%X, a host monitored "
                 "fence behind it, its page at IoSpace 0x%llX, GPU VA 0x%llX, %u objects", (unsigned)dev, (unsigned long long)o->fence,
                 (unsigned)proc, (unsigned)h, (unsigned long long)o->ios, (unsigned long long)gva, gpv_nobj);
        return ST_SUCCESS;
    }
    snprintf(wb, wbn, "CREATESYNCOBJECT %s, flags 0x%X, client hint %u, process 0x%X: sync object 0x%X, global 0x%X, %s (NTSTATUS 0x%08X)",
             type == 1 ? "mutex" : type == 2 ? "semaphore" : "fence", (unsigned)flags, (unsigned)hint, (unsigned)proc, (unsigned)h,
             (unsigned)(h + GPV_OBJ_GLOBAL), o->host ? "a host object behind it" : "emulated (no host object)", (unsigned)hs);
    return ST_SUCCESS;
}
/* OPENSYNCOBJECT (global 1002): +0 the device (0: none), +4 a sync
 * object's global handle, +8 the engine affinity, +12 the flags
 * (D3DDDI_SYNCHRONIZATIONOBJECT_FLAGS, bits 0..7). The answer (24 bytes):
 * +0 the new handle, +4 an NTSTATUS, +8 a monitored fence's GPU VA, +16
 * its value's guest-physical address in the IoSpace. The new object is
 * this process's; it shares the opened one's host object (host_wait:
 * not destroyed with it) and IoSpace page, and loses the host object
 * when the opened one goes. A paging queue's sync object or one opened
 * already is not opened again. Returns the new handle, 0: refused (the
 * status at +4). */
#define OS_LEN      16u
#define OS_RET_LEN  24u
static uint32_t open_sync(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    if (after < OS_LEN) {
        put32(r + 4, ST_INVALID_PARAMETER);
        snprintf(wb, wbn, "OPENSYNCOBJECT: %u bytes, not the 16 of the layout: STATUS_INVALID_PARAMETER", (unsigned)after);
        return 0;
    }
    uint32_t dev = le32(a), gh = le32(a + 4), aff = le32(a + 8), fl = le32(a + 12);
    int s = gh >= GPV_OBJ_BASE && ((gh - GPV_OBJ_BASE) & 0x3Fu) == GPV_OBJ_GLOBAL ? obj_find(gh, GO_SYNC) : -1;
    int ds = dev ? obj_find(dev, GO_DEVICE) : -1;
    if (s < 0 || gpv_obj[s].parent || gpv_obj[s].alias || (dev && (ds < 0 || gpv_obj[ds].proc != proc)) || (fl & ~0xFFu)) {
        put32(r + 4, ST_INVALID_PARAMETER);
        snprintf(wb, wbn, "OPENSYNCOBJECT global 0x%X, device 0x%X, flags 0x%X, process 0x%X: %s, STATUS_INVALID_PARAMETER", (unsigned)gh,
                 (unsigned)dev, (unsigned)fl, (unsigned)proc, s < 0 ? "not a global handle of ours" : (fl & ~0xFFu) ? "flags past bit 7" :
                 dev && (ds < 0 || gpv_obj[ds].proc != proc) ? "not this process's device" : "a paging queue's or an opened one");
        return 0;
    }
    int n = obj_new(GO_SYNC, proc);
    if (n < 0) {
        put32(r + 4, ST_INSUFFICIENT_RESOURCES);
        snprintf(wb, wbn, "OPENSYNCOBJECT global 0x%X: %u objects (limit %u, %u per process): refused", (unsigned)gh, gpv_nobj, GPV_OBJ_MAX, GPV_OBJ_PER_PROC);
        return 0;
    }
    const GpvObj *src = &gpv_obj[s];
    GpvObj *o = &gpv_obj[n];
    o->sync_type = src->sync_type; o->flags = (uint16_t)fl; o->device = dev; o->fence = src->fence;
    o->host_wait = src->host ? src->host : src->host_wait;
    o->alias = obj_handle((unsigned)s);
    uint32_t h = obj_handle((unsigned)n);
    put32(r + 4, ST_SUCCESS);
    if (src->sync_type == 5) {
        put32(r + 8, (uint32_t)src->va); put32(r + 12, (uint32_t)(src->va >> 32));
        put32(r + 16, (uint32_t)src->ios); put32(r + 20, (uint32_t)(src->ios >> 32));
    }
    snprintf(wb, wbn, "OPENSYNCOBJECT global 0x%X (type %u), device 0x%X, affinity 0x%X, flags 0x%X, process 0x%X: sync object 0x%X, %s, %u objects",
             (unsigned)gh, (unsigned)src->sync_type, (unsigned)dev, (unsigned)aff, (unsigned)fl, (unsigned)proc, (unsigned)h,
             o->host_wait ? "the host object shared" : "emulated (no host object)", gpv_nobj);
    return h;
}
/* DESTROYSYNCOBJECT (global 1003, sent without a completion): +0 the
 * sync object (its handle or its global handle) */
static void destroy_sync(uint32_t proc, const uint8_t *a, uint32_t after, int show)
{
    uint32_t h = after >= 4 ? le32(a) : 0;
    int s = obj_find(h, GO_SYNC);
    int queue = s >= 0 && gpv_obj[s].parent;
    if (s >= 0 && !queue) obj_free((unsigned)s);
    if (show) vlog(LOG_NOTE, "gpup: DESTROYSYNCOBJECT 0x%X (process 0x%X): %s, %u objects", (unsigned)h, (unsigned)proc,
                   queue ? "a paging queue's, ignored" : s >= 0 ? "destroyed" : "not ours, ignored", gpv_nobj);
}

/* CREATEDEVICE (vGPU 0): +0 D3DKMT_CREATEDEVICEFLAGS (bits 0..3:
 * legacy mode, vsync, no GPU timeout, GDI device), +4 a CDD device
 * flag. The guest's sender wants 8 bytes, +0 the device handle (0: it
 * failed). The device is ours (no host device yet: the host's is made
 * with the first object that needs one). DESTROYDEVICE (1): +0 the
 * device; its sync objects go with it; an NTSTATUS. */
static uint32_t create_device(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    uint32_t fl = after >= 4 ? le32(a) : 0, cdd = after >= 5 ? a[4] : 0;
    const char *v = gpv_getenv("VSLOP_GPUP_DEVICE");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "CREATEDEVICE: refused (VSLOP_GPUP_DEVICE=off)"); return ST_NOT_SUPPORTED; }
    const char *cv = gpv_getenv("VSLOP_GPUP_CDD");
    if (cdd && !(cv && !strcmp(cv, "on"))) {
        snprintf(wb, wbn, "CREATEDEVICE for CDD (process 0x%X): refused (VSLOP_GPUP_CDD is not on: the display stays on the display adapter)", (unsigned)proc);
        return ST_NOT_SUPPORTED;
    }
    if (after < 8 || fl & ~0xFu) { snprintf(wb, wbn, "CREATEDEVICE flags 0x%X (%u bytes): refused", (unsigned)fl, (unsigned)after); return ST_INVALID_PARAMETER; }
    int s = obj_new(GO_DEVICE, proc);
    if (s < 0) { snprintf(wb, wbn, "CREATEDEVICE: %u objects (limit %u, %u per process): refused", gpv_nobj, GPV_OBJ_MAX, GPV_OBJ_PER_PROC); return 0xC000009Au; }
    gpv_obj[s].flags = (uint16_t)(fl | (cdd ? 0x100u : 0u));
    int32_t hs = (int32_t)ST_NOT_SUPPORTED;
    const char *hv = gpv_getenv("VSLOP_GPUP_HOSTDEVICE");
    if (gpv_host.device_create && !(hv && !strcmp(hv, "0"))) {
        uint32_t ho = 0;
        hs = gpv_host.device_create(fl & 7u, &ho);   /* never a GDI device on the host */
        if (hs >= 0) gpv_obj[s].host = ho;
    }
    put32(r, obj_handle((unsigned)s));
    snprintf(wb, wbn, "CREATEDEVICE flags 0x%X%s, process 0x%X: device 0x%X, %s (NTSTATUS 0x%08X), %u objects", (unsigned)fl, cdd ? " (CDD)" : "",
             (unsigned)proc, (unsigned)obj_handle((unsigned)s), gpv_obj[s].host ? "a host device behind it" : "emulated (no host device)",
             (unsigned)hs, gpv_nobj);
    return ST_SUCCESS;
}
static uint32_t destroy_device(const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    uint32_t h = after >= 4 ? le32(a) : 0;
    int s = obj_find(h, GO_DEVICE);
    if (s < 0) { snprintf(wb, wbn, "DESTROYDEVICE 0x%X: not ours, STATUS_INVALID_PARAMETER", (unsigned)h); return ST_INVALID_PARAMETER; }
    unsigned kids = 0;
    for (unsigned i = 0; i < GPV_OBJ_MAX; i++)
        if (gpv_obj[i].type && gpv_obj[i].device == h) {
            if (gpv_obj[i].type == GO_PAGINGQUEUE) {   /* the guest destroys its paging queues after the device (test77) */
                gpv_pq_gone[gpv_pq_gone_n % GPV_PQ_GONE].h = obj_handle(i);
                gpv_pq_gone[gpv_pq_gone_n % GPV_PQ_GONE].proc = gpv_obj[i].proc;
                gpv_pq_gone_n++;
            }
            obj_free(i); kids++;
        }
    obj_free((unsigned)s);
    snprintf(wb, wbn, "DESTROYDEVICE 0x%X: destroyed with %u object(s), STATUS_SUCCESS", (unsigned)h, kids);
    return ST_SUCCESS;
}

/* CREATECONTEXTVIRTUAL (vGPU 6): +0 context (out), +4 device, +8 node
 * ordinal, +12 engine affinity, +16 D3DDDI_CREATECONTEXTFLAGS, +20
 * D3DKMT_CLIENTHINT, +24 private driver data size, +28 the private
 * data. The command comes back as the answer (the guest's sender wants
 * at least its own size, the context at +0 and the private data the
 * driver wrote): a host D3DKMTCreateContextVirtual on the device's host
 * device; our handle back (0: failed). DESTROYCONTEXT (7): +0 the
 * context; an NTSTATUS. */
#define CC_PRIV       28u
#define GPV_CTX_PRIV_MAX 8192u
/* the last CREATECONTEXTVIRTUAL the guest sent, as it sent it (gpup ctxprobe) */
static struct { uint32_t dev, node, flags, hint, len; uint8_t priv[GPV_CTX_PRIV_MAX]; } gpv_last_ctx;
static uint32_t create_context(uint32_t proc, uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    if (after < CC_PRIV) { snprintf(wb, wbn, "CREATECONTEXTVIRTUAL: %u bytes: refused", (unsigned)after); return 0; }
    uint32_t dev = le32(a + 4), node = le32(a + 8), aff = le32(a + 12), fl = le32(a + 16), hint = le32(a + 20), ps = le32(a + 24);
    const char *v = gpv_getenv("VSLOP_GPUP_CONTEXT");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "CREATECONTEXTVIRTUAL: refused (VSLOP_GPUP_CONTEXT=off)"); return 0; }
    int ds = obj_find(dev, GO_DEVICE);
    if (ds < 0 || gpv_obj[ds].proc != proc) { snprintf(wb, wbn, "CREATECONTEXTVIRTUAL on device 0x%X: not this process's, refused", (unsigned)dev); return 0; }
    if (ps > GPV_CTX_PRIV_MAX || ps > after - CC_PRIV || node >= host_nodes() || !aff || fl & ~0x1Fu || hint > 64) {
        snprintf(wb, wbn, "CREATECONTEXTVIRTUAL node %u, affinity 0x%X, flags 0x%X, hint %u, private data %u bytes: refused", (unsigned)node,
                 (unsigned)aff, (unsigned)fl, (unsigned)hint, (unsigned)ps);
        return 0;
    }
    if (!gpv_obj[ds].host || !gpv_host.context_create) {
        snprintf(wb, wbn, "CREATECONTEXTVIRTUAL on device 0x%X: no host device behind it, refused", (unsigned)dev);
        return 0;
    }
    int s = obj_new(GO_CONTEXT, proc);
    if (s < 0) { snprintf(wb, wbn, "CREATECONTEXTVIRTUAL: %u objects (limit %u, %u per process): refused", gpv_nobj, GPV_OBJ_MAX, GPV_OBJ_PER_PROC); return 0; }
    static uint8_t priv[GPV_CTX_PRIV_MAX];
    memcpy(priv, a + CC_PRIV, ps);   /* a copy; the driver's answer goes back in the packet's copy */
    gpv_last_ctx.dev = dev; gpv_last_ctx.node = node; gpv_last_ctx.flags = fl & 0x1Bu; gpv_last_ctx.hint = hint; gpv_last_ctx.len = ps;
    memcpy(gpv_last_ctx.priv, priv, ps);
    if (ps && log_ok())   /* the guest driver's private data, whole (hex only): what the host driver gets */
        for (uint32_t o = 0; o < ps; o += 64) {
            char hl[3 * 64 + 8];
            hex(priv + o, ps - o < 64 ? ps - o : 64, hl, sizeof hl);
            vlog(LOG_NOTE, "gpup: CREATECONTEXTVIRTUAL private data +%04X: %s", (unsigned)o, hl);
        }
    uint32_t ho = 0;
    int32_t hs = gpv_host.context_create(gpv_obj[ds].host, node, aff, fl & 0x1Bu, hint, priv, ps, &ho);   /* never "no GPU timeout" */
    if (hs < 0 || !ho) {
        obj_free((unsigned)s);
        snprintf(wb, wbn, "CREATECONTEXTVIRTUAL device 0x%X node %u: the host's D3DKMTCreateContextVirtual NTSTATUS 0x%08X: refused",
                 (unsigned)dev, (unsigned)node, (unsigned)hs);
        return 0;
    }
    gpv_obj[s].host = ho; gpv_obj[s].device = dev; gpv_obj[s].sync_type = (uint8_t)node; gpv_obj[s].flags = (uint16_t)fl;
    memcpy(a + CC_PRIV, priv, ps);
    snprintf(wb, wbn, "CREATECONTEXTVIRTUAL device 0x%X node %u affinity 0x%X flags 0x%X hint %u private %u bytes: context 0x%X, "
             "a host context behind it, %u objects", (unsigned)dev, (unsigned)node, (unsigned)aff, (unsigned)fl, (unsigned)hint, (unsigned)ps,
             (unsigned)obj_handle((unsigned)s), gpv_nobj);
    return obj_handle((unsigned)s);
}
static uint32_t destroy_context(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    uint32_t h = after >= 4 ? le32(a) : 0;
    int s = obj_find(h, GO_CONTEXT);
    if (s < 0 || gpv_obj[s].proc != proc) { snprintf(wb, wbn, "DESTROYCONTEXT 0x%X: not this process's, STATUS_INVALID_PARAMETER", (unsigned)h); return ST_INVALID_PARAMETER; }
    obj_free((unsigned)s);
    snprintf(wb, wbn, "DESTROYCONTEXT 0x%X: destroyed, %u objects", (unsigned)h, gpv_nobj);
    return ST_SUCCESS;
}

/* CREATEPAGINGQUEUE (vGPU 9): the guest's D3DKMT_CREATEPAGINGQUEUE (+0
 * device, +4 priority, +8 the queue, +12 its sync object, +16 the fence
 * CPU VA, +24 the physical adapter index), 32 bytes. The guest's sender
 * wants 24 bytes: +0 the queue, +4 its sync object (0: failed), +8 the
 * fence page in the IoSpace, +16 the offset in it. A host paging queue
 * on the device's host device; its fence page mapped read-only in the
 * IoSpace; our handles for both (the sync object goes with the queue).
 * PAGINGQUEUE=off refuses. DESTROYPAGINGQUEUE (10): +0 the queue. */
#define PQ_RET_LEN 24u
static uint32_t create_pq(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    memset(r, 0, PQ_RET_LEN);
    if (after < 28) { snprintf(wb, wbn, "CREATEPAGINGQUEUE: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t dev = le32(a), pri = le32(a + 4), pai = le32(a + 24);
    const char *v = gpv_getenv("VSLOP_GPUP_PAGINGQUEUE");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "CREATEPAGINGQUEUE: refused (VSLOP_GPUP_PAGINGQUEUE=off)"); return ST_NOT_SUPPORTED; }
    int ds = obj_find(dev, GO_DEVICE);
    if (ds < 0 || gpv_obj[ds].proc != proc || !gpv_obj[ds].host || !gpv_host.pq_create) {
        snprintf(wb, wbn, "CREATEPAGINGQUEUE on device 0x%X: not this process's device with a host device, refused", (unsigned)dev);
        return ST_INVALID_PARAMETER;
    }
    if ((pri != 0 && pri != 1 && pri != 0xFFFFFFFFu) || pai) {
        snprintf(wb, wbn, "CREATEPAGINGQUEUE priority %d, physical adapter %u: refused", (int)pri, (unsigned)pai);
        return ST_INVALID_PARAMETER;
    }
    int q = obj_new(GO_PAGINGQUEUE, proc);
    if (q < 0) { snprintf(wb, wbn, "CREATEPAGINGQUEUE: %u objects: refused", gpv_nobj); return 0xC000009Au; }
    int ss = obj_new(GO_SYNC, proc);
    if (ss < 0) { obj_free((unsigned)q); snprintf(wb, wbn, "CREATEPAGINGQUEUE: %u objects: refused", gpv_nobj); return 0xC000009Au; }
    uint32_t hq = 0, hsy = 0;
    uint64_t cva = 0;
    int32_t hs = gpv_host.pq_create(gpv_obj[ds].host, (int32_t)pri, &hq, &hsy, &cva);
    uint32_t qh = obj_handle((unsigned)q);
    gpv_obj[q].device = dev; gpv_obj[q].host = hs >= 0 ? hq : 0;
    gpv_obj[ss].device = dev; gpv_obj[ss].parent = qh; gpv_obj[ss].sync_type = 5; gpv_obj[ss].host_wait = hs >= 0 ? hsy : 0;
    if (hs < 0 || !hq || ios_map(cva, &gpv_obj[q].ios) != 0) {
        obj_free((unsigned)q);   /* its sync object with it */
        snprintf(wb, wbn, "CREATEPAGINGQUEUE device 0x%X: host NTSTATUS 0x%08X, %s: refused", (unsigned)dev, (unsigned)hs,
                 hs < 0 || !hq ? "no host queue" : "its fence page not mapped in the IoSpace (IOSPACE, the window, the limit)");
        return hs < 0 ? (uint32_t)hs : ST_INSUFFICIENT_RESOURCES;
    }
    uint64_t pg = gpv_obj[q].ios & ~(GPV_PAGE - 1);
    put32(r, qh); put32(r + 4, obj_handle((unsigned)ss));
    put32(r + 8, (uint32_t)pg); put32(r + 12, (uint32_t)(pg >> 32));
    put32(r + 16, (uint32_t)(gpv_obj[q].ios & (GPV_PAGE - 1)));
    snprintf(wb, wbn, "CREATEPAGINGQUEUE device 0x%X priority %d: queue 0x%X, sync object 0x%X, a host queue behind it, its fence at IoSpace 0x%llX, "
             "%u objects, %u IoSpace page(s)", (unsigned)dev, (int)pri, (unsigned)qh, (unsigned)obj_handle((unsigned)ss),
             (unsigned long long)gpv_obj[q].ios, gpv_nobj, gpv_ios_used);
    return ST_SUCCESS;
}
static uint32_t destroy_pq(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    uint32_t h = after >= 4 ? le32(a) : 0;
    int q = obj_find(h, GO_PAGINGQUEUE);
    if (q < 0 || gpv_obj[q].proc != proc) {
        for (unsigned i = 0; i < GPV_PQ_GONE; i++)
            if (gpv_pq_gone[i].h == h && gpv_pq_gone[i].proc == proc) {
                gpv_pq_gone[i].h = 0;
                snprintf(wb, wbn, "DESTROYPAGINGQUEUE 0x%X: destroyed already with its device, STATUS_SUCCESS", (unsigned)h);
                return ST_SUCCESS;
            }
        if (q < 0) snprintf(wb, wbn, "DESTROYPAGINGQUEUE 0x%X: not a live paging queue, STATUS_INVALID_PARAMETER", (unsigned)h);
        else snprintf(wb, wbn, "DESTROYPAGINGQUEUE 0x%X: process 0x%X's, not this process's, STATUS_INVALID_PARAMETER", (unsigned)h,
                             (unsigned)gpv_obj[q].proc);
        return ST_INVALID_PARAMETER;
    }
    obj_free((unsigned)q);
    snprintf(wb, wbn, "DESTROYPAGINGQUEUE 0x%X: destroyed, %u objects, %u IoSpace page(s)", (unsigned)h, gpv_nobj, gpv_ios_used);
    return ST_SUCCESS;
}

/* CREATEALLOCATION (vGPU 4). The request (dxgvmbus.h; the guest's
 * DXG_GUEST_VIRTUALGPU_VMBUS::VmBusSendCreateAllocation): +0 device, +4
 * resource (an existing one, or 0), +8 the runtime's private data size,
 * +12 the resource's driver private data size, +16 the allocation count,
 * +20 D3DKMT_CREATEALLOCATIONFLAGS, +24 the runtime's resource handle,
 * +32 make resident; at +40 count x {flags, driver private data size,
 * VidPN source}; then the runtime's data, the resource's driver data,
 * each allocation's driver data. The return (the guest wants at least
 * 16 + 72 x count + the allocations' data, 8-aligned): +0 the flags, +4
 * the resource, +8 its global share, +12 vGPU flags, at +16 count x 72
 * {+0 the allocation, +4 its driver data size, +8 allocation flags, +16
 * its size, +24 DXGKARG_DESCRIBEALLOCATION}, then the allocations'
 * driver data. A host D3DKMTCreateAllocation2 on the device's host
 * device; our handles back. Not taken: existing system memory or
 * sections (guest pages: docs/GPUP_PLAN.md), sharing, cross adapter,
 * protected, write watch, primaries. The size and description are not
 * known in user mode: 0. ALLOCATION=off refuses all; ALLOCPRIVATE=off
 * refuses those with driver private data (the guest UMD's bytes to the
 * host driver). */
#define CA_INFO      40u
#define CA_RET_HDR   16u
#define CA_RET_EACH  72u
#define CA_FLAGS_OK  0x4785u   /* create_resource, non_secure, read_only, write combined, cached, swap chain back buffer, zeroed */
#define CA_PRIV_MAX  49152u    /* the allocations' driver data, all together (it comes back) */
#define CA_BLOB_MAX  65536u    /* the runtime's and the resource's data, each */
static uint32_t create_alloc(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *rn, char *wb, size_t wbn)
{
    *rn = 0;
    if (after < CA_INFO) { snprintf(wb, wbn, "CREATEALLOCATION: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t dev = le32(a), res = le32(a + 4), rts = le32(a + 8), rps = le32(a + 12), cnt = le32(a + 16), fl = le32(a + 20);
    const char *v = gpv_getenv("VSLOP_GPUP_ALLOCATION");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "CREATEALLOCATION: refused (VSLOP_GPUP_ALLOCATION=off)"); return ST_NOT_SUPPORTED; }
    int ds = obj_find(dev, GO_DEVICE);
    if (ds < 0 || gpv_obj[ds].proc != proc || !gpv_obj[ds].host || !gpv_host.alloc_create) {
        snprintf(wb, wbn, "CREATEALLOCATION on device 0x%X: not this process's device with a host device, refused", (unsigned)dev);
        return ST_INVALID_PARAMETER;
    }
    if (fl & 0x50u) {   /* restrict_shared_access (4), nt_security_sharing (6): NT-handle sharing (CREATENTSHAREDOBJECT), not
                         * taken; create_shared alone is route B's in-VM sharing (below) */
        snprintf(wb, wbn, "CREATEALLOCATION %u allocation(s), flags 0x%X: NT-handle sharing (%s%s%s), not taken (only in-VM create_shared is): refused",
                 (unsigned)cnt, (unsigned)fl, fl & 2u ? "create_shared " : "", fl & 0x10u ? "restrict_shared_access " : "",
                 fl & 0x40u ? "nt_security_sharing" : "");
        return ST_INVALID_PARAMETER;
    }
    /* create_shared (bit 1) with create_resource: shared inside this VM only (OPENRESOURCE), the host's unshared; SHARE=off refuses */
    int shared = (fl & 3u) == 3u && !gpv_switch_off("SHARE");
    if (!cnt || cnt > GPUP_ALLOC_MAX || rts > CA_BLOB_MAX || rps > CA_BLOB_MAX || (fl & ~(CA_FLAGS_OK | (shared ? 2u : 0u))) || (res && (fl & 1u))) {
        snprintf(wb, wbn, "CREATEALLOCATION %u allocation(s), flags 0x%X, runtime %u bytes, resource data %u bytes: refused", (unsigned)cnt,
                 (unsigned)fl, (unsigned)rts, (unsigned)rps);
        return ST_INVALID_PARAMETER;
    }
    int rs = res ? obj_find(res, GO_RESOURCE) : -1;
    if (res && (rs < 0 || gpv_obj[rs].device != dev)) { snprintf(wb, wbn, "CREATEALLOCATION into resource 0x%X: not this device's, refused", (unsigned)res); return ST_INVALID_PARAMETER; }
    uint64_t at = CA_INFO + 12ull * cnt;
    if (at > after) { snprintf(wb, wbn, "CREATEALLOCATION: %u allocation(s) past the packet: refused", (unsigned)cnt); return ST_INVALID_PARAMETER; }
    static GpupAllocInfo ai[GPUP_ALLOC_MAX];
    uint64_t privs = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t *e = a + CA_INFO + 12u * i;
        ai[i].flags = le32(e); ai[i].priv_len = le32(e + 4); ai[i].vidpn = le32(e + 8); ai[i].handle = 0;
        if (ai[i].flags & ~0x4u) { snprintf(wb, wbn, "CREATEALLOCATION allocation %u flags 0x%X (a primary?): refused", (unsigned)i, (unsigned)ai[i].flags); return ST_INVALID_PARAMETER; }
        privs += ai[i].priv_len;
    }
    if (privs > CA_PRIV_MAX || at + rts + rps + privs > after) {
        snprintf(wb, wbn, "CREATEALLOCATION: private data %llu bytes, runtime %u, resource %u in %u bytes: refused", (unsigned long long)privs,
                 (unsigned)rts, (unsigned)rps, (unsigned)after);
        return ST_INVALID_PARAMETER;
    }
    const char *pv = gpv_getenv("VSLOP_GPUP_ALLOCPRIVATE");
    if ((rps || privs) && pv && !strcmp(pv, "off")) { snprintf(wb, wbn, "CREATEALLOCATION with driver private data: refused (VSLOP_GPUP_ALLOCPRIVATE=off)"); return ST_NOT_SUPPORTED; }
    /* one copy of all of it, then the host's pointers into the copy */
    static uint8_t blob[2 * CA_BLOB_MAX + CA_PRIV_MAX];
    uint32_t bl = (uint32_t)(rts + rps + privs);
    memcpy(blob, a + at, bl);
    GpupAlloc q;
    memset(&q, 0, sizeof q);
    q.device = gpv_obj[ds].host; q.resource = rs >= 0 ? gpv_obj[rs].host : 0; q.flags = fl & ~2u; q.count = cnt;
    q.runtime = rts ? blob : NULL; q.runtime_len = rts;
    q.priv = rps ? blob + rts : NULL; q.priv_len = rps;
    uint32_t off = rts + rps;
    for (uint32_t i = 0; i < cnt; i++) { ai[i].priv = ai[i].priv_len ? blob + off : NULL; off += ai[i].priv_len; }
    q.alloc = ai;
    unsigned need = cnt + ((fl & 1u) ? 1u : 0u);
    if (gpv_nobj + need > GPV_OBJ_MAX) { snprintf(wb, wbn, "CREATEALLOCATION: %u objects: refused", gpv_nobj); return ST_INSUFFICIENT_RESOURCES; }
    int32_t hs = gpv_host.alloc_create(&q);
    if (hs < 0) {
        snprintf(wb, wbn, "CREATEALLOCATION device 0x%X, %u allocation(s), flags 0x%X, private data %llu bytes: the host's NTSTATUS 0x%08X",
                 (unsigned)dev, (unsigned)cnt, (unsigned)fl, (unsigned long long)(rps + privs), (unsigned)hs);
        return (uint32_t)hs;
    }
    /* our objects for the host's */
    uint32_t parent = rs >= 0 ? res : 0;
    int nr = -1;
    if (fl & 1u) {
        nr = obj_new(GO_RESOURCE, proc);
        if (nr >= 0) { gpv_obj[nr].device = dev; gpv_obj[nr].host = q.resource_out; parent = obj_handle((unsigned)nr); if (shared) gpv_obj[nr].flags |= GPV_OF_SHARED; }
    }
    static int slots[GPUP_ALLOC_MAX];
    int bad = (fl & 1u) && nr < 0;
    for (uint32_t i = 0; i < cnt; i++) {
        slots[i] = bad ? -1 : obj_new(GO_ALLOCATION, proc);
        if (slots[i] < 0) { bad = 1; continue; }
        gpv_obj[slots[i]].device = dev; gpv_obj[slots[i]].host = ai[i].handle; gpv_obj[slots[i]].parent = parent;
    }
    if (bad) {   /* out of objects: all of it undone (the host's with ours) */
        for (uint32_t i = 0; i < cnt; i++) if (slots[i] >= 0) obj_free((unsigned)slots[i]);
        if (nr >= 0) obj_free((unsigned)nr);
        else if ((fl & 1u) && q.resource_out) gpv_host.alloc_destroy(q.device, q.resource_out, NULL, 0);
        snprintf(wb, wbn, "CREATEALLOCATION: %u objects (limit %u, %u per process): undone, refused", gpv_nobj, GPV_OBJ_MAX, GPV_OBJ_PER_PROC);
        return ST_INSUFFICIENT_RESOURCES;
    }
    uint32_t n = CA_RET_HDR + CA_RET_EACH * cnt + (uint32_t)privs;
    n = (n + 7u) & ~7u;
    memset(r, 0, n);
    put32(r, fl);
    put32(r + 4, (fl & 1u) ? parent : res);
    /* test73: the guest maps a LOCK2 with the size returned here (0: its
     * lock fails, D3D11CreateDevice E_INVALIDARG). User mode learns it
     * from a lock's mapping (ALLOCSIZE, on unless off); not lockable: 0. */
    const char *asv = gpv_getenv("VSLOP_GPUP_ALLOCSIZE");
    int want_size = !(asv && !strcmp(asv, "off")) && gpv_host.alloc_size;
    uint64_t size0 = 0;
    if (shared) put32(r + 8, parent + GPV_OBJ_GLOBAL);   /* the global share OPENRESOURCE takes */
    for (uint32_t i = 0; i < cnt; i++) {
        uint8_t *e = r + CA_RET_HDR + CA_RET_EACH * i;
        put32(e, obj_handle((unsigned)slots[i]));
        put32(e + 4, ai[i].priv_len);
        uint64_t sz = want_size ? gpv_host.alloc_size(q.device, ai[i].handle) : 0;
        if (sz > (1ull << 40)) sz = 0;
        put32(e + 16, (uint32_t)sz); put32(e + 20, (uint32_t)(sz >> 32));
        if (!i) size0 = sz;
    }
    memcpy(r + CA_RET_HDR + CA_RET_EACH * cnt, blob + rts + rps, (size_t)privs);   /* the driver data as sent (the host's answer is not returned in user mode) */
    *rn = n;
    snprintf(wb, wbn, "CREATEALLOCATION device 0x%X, %u allocation(s), flags 0x%X, resource 0x%X, private data %llu bytes%s: host's behind them, "
             "first 0x%X (0x%llX bytes), %u objects", (unsigned)dev, (unsigned)cnt, (unsigned)fl, (unsigned)le32(r + 4), (unsigned long long)(rps + privs),
             a[32] ? ", make resident (not done here)" : "", (unsigned)obj_handle((unsigned)slots[0]), (unsigned long long)size0, gpv_nobj);
    return ST_SUCCESS;
}
/* DESTROYALLOCATION (vGPU 5): +0 device, +4 resource (0: none), +8 the
 * count, +12 D3DDDICB_DESTROYALLOCATION2FLAGS, +16 the allocations. A
 * resource and count 0: it and its allocations. An NTSTATUS. */
static uint32_t destroy_alloc(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    if (after < 16) { snprintf(wb, wbn, "DESTROYALLOCATION: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t dev = le32(a), res = le32(a + 4), cnt = le32(a + 8);
    int ds = obj_find(dev, GO_DEVICE);
    if (ds < 0 || gpv_obj[ds].proc != proc || cnt > GPUP_ALLOC_MAX || 16ull + 4ull * cnt > after) {
        snprintf(wb, wbn, "DESTROYALLOCATION device 0x%X, %u allocation(s): refused", (unsigned)dev, (unsigned)cnt);
        return ST_INVALID_PARAMETER;
    }
    unsigned done = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        int s = obj_find(le32(a + 16 + 4 * i), GO_ALLOCATION);
        if (s >= 0 && gpv_obj[s].device == dev) { obj_free((unsigned)s); done++; }
    }
    int rs = res ? obj_find(res, GO_RESOURCE) : -1;
    int res_gone = 0;
    if (rs >= 0 && gpv_obj[rs].device == dev && !cnt) { obj_free((unsigned)rs); res_gone = 1; }
    snprintf(wb, wbn, "DESTROYALLOCATION device 0x%X: %u of %u allocation(s)%s, %u objects", (unsigned)dev, done, (unsigned)cnt,
             res_gone ? ", the resource with its allocations" : "", gpv_nobj);
    return ST_SUCCESS;
}

/* Guest-visible answers changed over the control port (test only; the
 * owner's option (b), docs/GPUP_PLAN.md "test77"): VSLOP_GPUP_<prefix>_<n>
 * = KEY:OFFSET:HEX (OFFSET and the bytes hex) writes the bytes at OFFSET
 * of every answer whose key is KEY (QAIPATCH: the QUERYADAPTERINFO type,
 * decimal as in QAI_<type>; ESCFAKE: the escape's code at +16, hex). Nothing goes to the host.
 * Returns the number of entries applied, *any the number that matched. */
static unsigned patch_hex(const char *prefix, uint32_t key, uint8_t *d, uint32_t size, unsigned *any)
{
    unsigned np = 0, nm = 0;
    char k[40];
    for (int i = 0; i < 100; i++) {
        snprintf(k, sizeof k, "VSLOP_GPUP_%s_%d", prefix, i);
        const char *pv = gpv_getenv(k);
        if (!pv) continue;
        /* KEY, then optionally :OFFSET and :HEX ("1000090", "1000090::": a match, nothing written) */
        char *e = NULL;
        unsigned long pk = strtoul(pv, &e, strcmp(prefix, "QAIPATCH") ? 16 : 10), off = 0;
        if (e == pv || (*e && *e != ':') || pk != key) continue;
        const char *h = "";
        if (*e == ':') {
            const char *o = e + 1;
            off = strtoul(o, &e, 16);
            if (e == o) off = 0;
            if (*e == ':') h = e + 1;
            else if (*e) continue;
        }
        nm++;
        int wrote = 0;
        for (; h[0] && h[1] && off < size; h += 2, off++) {
            unsigned b;
            if (sscanf(h, "%2x", &b) != 1) break;
            d[off] = (uint8_t)b;
            wrote = 1;
        }
        np += (unsigned)wrote;
    }
    if (any) *any = nm;
    return np;
}

/* ESCAPE (vGPU 13; the guest's VmBusSendEscape): +0 the adapter (ours),
 * +4 device, +8 D3DKMT_ESCAPETYPE, +12 D3DDDI_ESCAPEFLAGS, +16 the
 * private data size (the guest: at most 128 KB), +20 context, +24 the
 * private data. The answer is the private data as the driver left it,
 * exactly its size (shorter: the guest fails it). The host's D3DKMTEscape
 * on the backing adapter, the device and context translated (0, or this
 * process's with a host object behind), type 0 (driver private) only,
 * at most 64 KB, under the exception guard. The guest UMD's bytes go to
 * the host's kernel driver: ESCAPE=on only (off by default, as
 * UMDRIVERPRIVATE). */
#define ESC_DATA     24u
#define ESC_MAX      65536u
static uint32_t do_escape(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, uint32_t *rn, char *wb, size_t wbn)
{
    *rn = 0;
    if (after < ESC_DATA) { snprintf(wb, wbn, "ESCAPE: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t dev = le32(a + 4), type = le32(a + 8), fl = le32(a + 12), ps = le32(a + 16), ctx = le32(a + 20);
    char hx[3 * 32 + 8];
    hex(a + ESC_DATA, after - ESC_DATA < 32 ? after - ESC_DATA : 32, hx, sizeof hx);
    if (type == 0 && ps >= 20 && ps <= ESC_MAX && ps <= after - ESC_DATA) {
        /* ESCFAKE_<n> = CODE:OFFSET:HEX (test only): an escape whose code at
         * +16 is CODE (test72: 0x01000090) answered by vslop with success,
         * the guest's own bytes back with HEX written at OFFSET (HEX may be
         * empty: the bytes unchanged). Not sent to the host. */
        static uint8_t fb[ESC_MAX];
        unsigned nm = 0, np;
        memcpy(fb, a + ESC_DATA, ps);
        np = patch_hex("ESCFAKE", le32(fb + 16), fb, ps, &nm);
        if (nm) {
            char ox[3 * 32 + 8];
            memcpy(r, fb, ps);
            *rn = ps;
            hex(fb, ps < 32 ? ps : 32, ox, sizeof ox);
            snprintf(wb, wbn, "ESCAPE code 0x%08X, %u bytes: answered by vslop with success (ESCFAKE, %u patch(es); not sent to the host), +0: %s",
                     (unsigned)le32(fb + 16), (unsigned)ps, np, ox);
            return ST_SUCCESS;
        }
    }
    const char *v = gpv_getenv("VSLOP_GPUP_ESCAPE");
    if (!(v && !strcmp(v, "on"))) { snprintf(wb, wbn, "ESCAPE type %u, %u bytes (%s): refused (ESCAPE is off)", (unsigned)type, (unsigned)ps, hx); return ST_NOT_SUPPORTED; }
    if (type != 0 || ps > ESC_MAX || ps > after - ESC_DATA || (fl & ~0xCFu) || !gpv_host.escape) {
        snprintf(wb, wbn, "ESCAPE type %u, flags 0x%X, %u bytes: refused", (unsigned)type, (unsigned)fl, (unsigned)ps);
        return ST_INVALID_PARAMETER;
    }
    int ds = dev ? obj_find(dev, GO_DEVICE) : -1;
    int cs = ctx ? obj_find(ctx, GO_CONTEXT) : -1;
    if ((dev && (ds < 0 || gpv_obj[ds].proc != proc || !gpv_obj[ds].host)) || (ctx && (cs < 0 || gpv_obj[cs].device != dev || !gpv_obj[cs].host))) {
        snprintf(wb, wbn, "ESCAPE device 0x%X context 0x%X: not this process's, refused", (unsigned)dev, (unsigned)ctx);
        return ST_INVALID_PARAMETER;
    }
    static uint8_t buf[ESC_MAX];
    memcpy(buf, a + ESC_DATA, ps);
    /* test72: NVIDIA's escape 0x01000090 (60 bytes, header 0x4E564441, "NVDA") carries
     * at +48 the value 2 and at +52 what looks like the guest's process
     * id (2332, 3404: multiples of 4); the host driver refused it
     * (STATUS_INVALID_PARAMETER). ESCPID (on unless off): vslop's own
     * process id there for the host, the guest's back in the answer. */
    uint32_t gpid = 0;
    int pid_swap = 0;
    const char *ep = gpv_getenv("VSLOP_GPUP_ESCPID");
    if (!(ep && !strcmp(ep, "off")) && gpv_host.host_pid && ps == 60 && le32(buf) == 0x4E564441u && le32(buf + 16) == 0x01000090u &&
        le32(buf + 48) == 2) {
        gpid = le32(buf + 52); put32(buf + 52, gpv_host.host_pid); pid_swap = 1;
    }
    int32_t hs = gpv_host.escape(ds >= 0 ? gpv_obj[ds].host : 0, cs >= 0 ? gpv_obj[cs].host : 0, fl, buf, ps);
    if (pid_swap) put32(buf + 52, gpid);
    if (hs < 0) {
        snprintf(wb, wbn, "ESCAPE device 0x%X, %u bytes (%s)%s%u%s%u: the host's NTSTATUS 0x%08X", (unsigned)dev, (unsigned)ps, hx,
                 pid_swap ? ", the guest's process id " : "", pid_swap ? (unsigned)gpid : 0u, pid_swap ? " sent as vslop's " : "",
                 pid_swap ? (unsigned)gpv_host.host_pid : 0u, (unsigned)hs);
        if (gpv_logged <= GPV_LOG_MAX)   /* the whole refused escape, 64 bytes a line (numbers only) */
            for (uint32_t o = 0; o < ps && o < 1024; o += 64) {
                char lx[3 * 64 + 8];
                hex(a + ESC_DATA + o, ps - o < 64 ? ps - o : 64, lx, sizeof lx);
                vlog(LOG_NOTE, "gpup: ESCAPE refused, data +%04X: %s", (unsigned)o, lx);
            }
        return (uint32_t)hs;
    }
    memcpy(r, buf, ps);
    *rn = ps;
    snprintf(wb, wbn, "ESCAPE device 0x%X context 0x%X flags 0x%X, %u bytes (%s): the host driver's, NTSTATUS 0x%08X", (unsigned)dev,
             (unsigned)ctx, (unsigned)fl, (unsigned)ps, hx, (unsigned)hs);
    return ST_SUCCESS;
}

/* GPU virtual addresses and residency (dxgvmbus.h; the guest's senders:
 * public symbols, facts only). All of a guest's GPU addresses live in
 * vslop's one host GPU address space (single process: a known
 * limitation, docs/GPUP_PLAN.md). Every range the guest maps or
 * reserves is kept (an object of its process: freed with it, with the
 * adapter); FREEGPUVIRTUALADDRESS frees only a range the process has.
 * VA=off refuses them, RESIDENCY=off MAKERESIDENT and EVICT.
 *
 * MAPGPUVIRTUALADDRESS (17): D3DDDI_MAPGPUVIRTUALADDRESS (+0 paging
 * queue, +8 base, +16 minimum, +24 maximum, +32 allocation, +40 offset
 * in pages, +48 size in pages, +56 protection, +64 driver protection),
 * +104 the device; the return 24 bytes: +0 the address, +8 the paging
 * fence value, +16 an NTSTATUS. RESERVEGPUVIRTUALADDRESS (18): +0 the
 * adapter, +8 base, +16 minimum, +24 maximum, +32 size, +40 the
 * reservation type, +48 driver protection; the return 16 bytes: the
 * address, the paging fence value (shorter: the guest fails it).
 * FREEGPUVIRTUALADDRESS (16): +0 the adapter, +8 base, +16 size; an
 * NTSTATUS. MAKERESIDENT (11): +0 device, +4 paging queue, +8 flags, +12
 * count, +16 the allocations; the return 24 bytes: the paging fence
 * value, the bytes to trim, an NTSTATUS. EVICT (12): +0 device, +4
 * flags, +8 count, +12 the allocations; the return 8 bytes, the bytes to
 * trim. */
#define GPV_PAGES_MAX   (1ull << 36)   /* 256 TB of 4 KB pages: past any VA */
#define GPV_RES_MAX     4096u          /* allocations a MAKERESIDENT or EVICT */
static int va_new(uint32_t proc, uint32_t dev, uint64_t va, uint64_t size)
{
    int s = obj_new(GO_VARANGE, proc);
    if (s < 0) return -1;
    gpv_obj[s].device = dev; gpv_obj[s].va = va; gpv_obj[s].va_size = size;
    return s;
}
static uint32_t map_va(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    memset(r, 0, 24);
    if (after < 108) { snprintf(wb, wbn, "MAPGPUVIRTUALADDRESS: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    const char *v = gpv_getenv("VSLOP_GPUP_VA");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "MAPGPUVIRTUALADDRESS: refused (VSLOP_GPUP_VA=off)"); return ST_NOT_SUPPORTED; }
    uint32_t pq = le32(a), al = le32(a + 32), dev = le32(a + 104);
    GpupMapVa m;
    memset(&m, 0, sizeof m);
    m.base = le64(a + 8); m.min = le64(a + 16); m.max = le64(a + 24); m.offset = le64(a + 40); m.size = le64(a + 48);
    m.protection = le64(a + 56); m.driver_protection = le64(a + 64);
    int qs = obj_find(pq, GO_PAGINGQUEUE), as = obj_find(al, GO_ALLOCATION);
    if (qs < 0 || as < 0 || gpv_obj[qs].proc != proc || gpv_obj[as].proc != proc || (dev && gpv_obj[qs].device != dev) || !gpv_host.map_va ||
        !m.size || m.size > GPV_PAGES_MAX || m.offset > GPV_PAGES_MAX || (m.protection & ~0x1Full)) {
        snprintf(wb, wbn, "MAPGPUVIRTUALADDRESS queue 0x%X allocation 0x%X, %llu page(s): refused", (unsigned)pq, (unsigned)al, (unsigned long long)m.size);
        return ST_INVALID_PARAMETER;
    }
    if (gpv_nobj >= GPV_OBJ_MAX) { snprintf(wb, wbn, "MAPGPUVIRTUALADDRESS: %u objects: refused", gpv_nobj); return ST_INSUFFICIENT_RESOURCES; }
    m.pq = gpv_obj[qs].host; m.alloc = gpv_obj[as].host;
    int32_t hs = gpv_host.map_va(&m);
    if (hs >= 0 && va_new(proc, gpv_obj[qs].device, m.va, m.size << 12) < 0) {
        if (gpv_host.free_va) gpv_host.free_va(m.va, m.size << 12);
        hs = (int32_t)ST_INSUFFICIENT_RESOURCES;
    }
    put32(r, (uint32_t)m.va); put32(r + 4, (uint32_t)(m.va >> 32));
    put32(r + 8, (uint32_t)m.fence); put32(r + 12, (uint32_t)(m.fence >> 32));
    put32(r + 16, (uint32_t)hs);
    snprintf(wb, wbn, "MAPGPUVIRTUALADDRESS allocation 0x%X, %llu page(s) at +%llu, base 0x%llX: VA 0x%llX, paging fence %llu, NTSTATUS 0x%08X",
             (unsigned)al, (unsigned long long)m.size, (unsigned long long)m.offset, (unsigned long long)m.base, (unsigned long long)m.va,
             (unsigned long long)m.fence, (unsigned)hs);
    return (uint32_t)hs;
}
static uint32_t reserve_va(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    memset(r, 0, 16);
    if (after < 56) { snprintf(wb, wbn, "RESERVEGPUVIRTUALADDRESS: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    const char *v = gpv_getenv("VSLOP_GPUP_VA");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "RESERVEGPUVIRTUALADDRESS: refused (VSLOP_GPUP_VA=off)"); return ST_NOT_SUPPORTED; }
    uint64_t base = le64(a + 8), mn = le64(a + 16), mx = le64(a + 24), size = le64(a + 32), dp = le64(a + 48);
    uint32_t type = le32(a + 40);
    if (!size || size > (GPV_PAGES_MAX << 12) || (size & 0xFFF) || type > 2 || !gpv_host.reserve_va) {
        snprintf(wb, wbn, "RESERVEGPUVIRTUALADDRESS 0x%llX bytes, type %u: refused", (unsigned long long)size, (unsigned)type);
        return ST_INVALID_PARAMETER;
    }
    if (gpv_nobj >= GPV_OBJ_MAX) { snprintf(wb, wbn, "RESERVEGPUVIRTUALADDRESS: %u objects: refused", gpv_nobj); return ST_INSUFFICIENT_RESOURCES; }
    uint64_t va = 0, fence = 0;
    int32_t hs = gpv_host.reserve_va(base, mn, mx, size, type, dp, &va, &fence);
    if (hs >= 0 && va_new(proc, 0, va, size) < 0) { if (gpv_host.free_va) gpv_host.free_va(va, size); hs = (int32_t)ST_INSUFFICIENT_RESOURCES; }
    snprintf(wb, wbn, "RESERVEGPUVIRTUALADDRESS 0x%llX bytes, base 0x%llX, type %u: VA 0x%llX, NTSTATUS 0x%08X", (unsigned long long)size,
             (unsigned long long)base, (unsigned)type, (unsigned long long)va, (unsigned)hs);
    if (hs < 0) return (uint32_t)hs;
    put32(r, (uint32_t)va); put32(r + 4, (uint32_t)(va >> 32)); put32(r + 8, (uint32_t)fence); put32(r + 12, (uint32_t)(fence >> 32));
    return ST_SUCCESS;
}
static uint32_t free_va(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    if (after < 24) { snprintf(wb, wbn, "FREEGPUVIRTUALADDRESS: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint64_t base = le64(a + 8), size = le64(a + 16);
    for (unsigned i = 0; i < GPV_OBJ_MAX; i++)
        if (gpv_obj[i].type == GO_VARANGE && gpv_obj[i].proc == proc && gpv_obj[i].va == base && gpv_obj[i].va_size == size) {
            obj_free(i);
            snprintf(wb, wbn, "FREEGPUVIRTUALADDRESS 0x%llX, 0x%llX bytes: freed, %u objects", (unsigned long long)base, (unsigned long long)size, gpv_nobj);
            return ST_SUCCESS;
        }
    snprintf(wb, wbn, "FREEGPUVIRTUALADDRESS 0x%llX, 0x%llX bytes: not a range of this process, refused", (unsigned long long)base, (unsigned long long)size);
    return ST_INVALID_PARAMETER;
}
/* the host handles of count allocations at a (all this process's and this device's) */
static int res_list(uint32_t proc, uint32_t dev, const uint8_t *a, uint32_t count, uint32_t *out)
{
    for (uint32_t i = 0; i < count; i++) {
        int s = obj_find(le32(a + 4 * i), GO_ALLOCATION);
        if (s < 0 || gpv_obj[s].proc != proc || gpv_obj[s].device != dev || !gpv_obj[s].host) return -1;
        out[i] = gpv_obj[s].host;
    }
    return 0;
}
static uint32_t make_resident(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    memset(r, 0, 24);
    static uint32_t list[GPV_RES_MAX];
    uint32_t dev = after >= 16 ? le32(a) : 0, pq = after >= 16 ? le32(a + 4) : 0, fl = after >= 16 ? le32(a + 8) : 0, cnt = after >= 16 ? le32(a + 12) : 0;
    const char *v = gpv_getenv("VSLOP_GPUP_RESIDENCY");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "MAKERESIDENT: refused (VSLOP_GPUP_RESIDENCY=off)"); put32(r + 16, ST_NOT_SUPPORTED); return ST_NOT_SUPPORTED; }
    int qs = obj_find(pq, GO_PAGINGQUEUE);
    /* the guest sends device 0 with a paging queue: the queue's device then */
    if (!dev && qs >= 0 && gpv_obj[qs].proc == proc) dev = gpv_obj[qs].device;
    if (after < 16 || !cnt || cnt > GPV_RES_MAX || 16ull + 4ull * cnt > after || (fl & ~3u) || qs < 0 || gpv_obj[qs].proc != proc ||
        !dev || gpv_obj[qs].device != dev || !gpv_host.make_resident || res_list(proc, dev, a + 16, cnt, list) != 0) {
        snprintf(wb, wbn, "MAKERESIDENT device 0x%X queue 0x%X, %u allocation(s): refused", (unsigned)dev, (unsigned)pq, (unsigned)cnt);
        put32(r + 16, ST_INVALID_PARAMETER);
        return ST_INVALID_PARAMETER;
    }
    uint64_t fence = 0, trim = 0;
    int32_t hs = gpv_host.make_resident(gpv_obj[qs].host, list, cnt, fl, &fence, &trim);
    put32(r, (uint32_t)fence); put32(r + 4, (uint32_t)(fence >> 32)); put32(r + 8, (uint32_t)trim); put32(r + 12, (uint32_t)(trim >> 32));
    put32(r + 16, (uint32_t)hs);
    snprintf(wb, wbn, "MAKERESIDENT device 0x%X, %u allocation(s): paging fence %llu, %llu bytes to trim, NTSTATUS 0x%08X", (unsigned)dev,
             (unsigned)cnt, (unsigned long long)fence, (unsigned long long)trim, (unsigned)hs);
    return (uint32_t)hs;
}
static uint32_t evict(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    memset(r, 0, 8);
    static uint32_t list[GPV_RES_MAX];
    uint32_t dev = after >= 12 ? le32(a) : 0, fl = after >= 12 ? le32(a + 4) : 0, cnt = after >= 12 ? le32(a + 8) : 0;
    const char *v = gpv_getenv("VSLOP_GPUP_RESIDENCY");
    int ds = obj_find(dev, GO_DEVICE);
    if ((v && !strcmp(v, "off")) || after < 12 || !cnt || cnt > GPV_RES_MAX || 12ull + 4ull * cnt > after || (fl & ~3u) || ds < 0 ||
        gpv_obj[ds].proc != proc || !gpv_host.evict || res_list(proc, dev, a + 12, cnt, list) != 0) {
        snprintf(wb, wbn, "EVICT device 0x%X, %u allocation(s): refused", (unsigned)dev, (unsigned)cnt);
        return ST_INVALID_PARAMETER;
    }
    uint64_t trim = 0;
    int32_t hs = gpv_host.evict(gpv_obj[ds].host, list, cnt, fl, &trim);
    put32(r, (uint32_t)trim); put32(r + 4, (uint32_t)(trim >> 32));
    snprintf(wb, wbn, "EVICT device 0x%X, %u allocation(s): %llu bytes to trim, NTSTATUS 0x%08X", (unsigned)dev, (unsigned)cnt,
             (unsigned long long)trim, (unsigned)hs);
    return hs < 0 ? (uint32_t)hs : ST_SUCCESS;
}

/* WAITFORSYNCOBJECTFROMCPU (vGPU 22; the layout: dxgvmbus.h, the guest's
 * sender and a host's handler, public symbols, facts only): +0 the
 * device, +4 the object count, +8 D3DDDI_WAITFORSYNCHRONIZATIONOBJECT-
 * FROMCPU_FLAGS (bit 0 wait for any), +16 the guest's event (a pointer
 * of the guest's kernel: only echoed, never used here), +24 dereference
 * it when signalled, +32 the handles, then the fence values (u64, right
 * after). The answer: an NTSTATUS (4 bytes) at once; when the wait is
 * over, SIGNALGUESTEVENT (host to VM 0) on the global channel: the
 * 24-byte header (channel type 2, host to VM), +24 the event, +32 0,
 * +40 the dereference flag (48 bytes). Host objects: a host wait with an
 * event of vslop's, looked at from the poll; emulated fences (no host
 * object): their kept values. Limits: 32 objects, GPV_WAIT_MAX waits,
 * GPV_WAIT_PER_PROC a process. Cancelled, never signalled, when their
 * device or process goes. WAIT=off refuses them. */
#define WAIT_MAX_OBJ      32u
#define GPV_WAIT_MAX      256u
#define GPV_WAIT_PER_PROC 64u
#define SGE_LEN           48u
static struct {
    uint8_t used, deref, any, host;
    uint32_t proc, device, count;
    uint64_t event, token;
    int slot[WAIT_MAX_OBJ];
    uint64_t value[WAIT_MAX_OBJ];
} gpv_wait[GPV_WAIT_MAX];
static unsigned gpv_nwait;
static void waits_cancel(int all, uint32_t device)
{
    for (unsigned i = 0; i < GPV_WAIT_MAX; i++) {
        if (!gpv_wait[i].used || (!all && gpv_wait[i].device != device)) continue;
        if (gpv_wait[i].host && gpv_host.wait_end) gpv_host.wait_end(gpv_wait[i].token);
        memset(&gpv_wait[i], 0, sizeof gpv_wait[i]);
        gpv_nwait--;
    }
}
static uint32_t wait_cpu(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    const char *v = gpv_getenv("VSLOP_GPUP_WAIT");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU: refused (VSLOP_GPUP_WAIT=off)"); return ST_NOT_SUPPORTED; }
    uint32_t dev = after >= 32 ? le32(a) : 0, cnt = after >= 32 ? le32(a + 4) : 0, fl = after >= 32 ? le32(a + 8) : 0;
    uint64_t ev = after >= 32 ? le64(a + 16) : 0;
    int ds = obj_find(dev, GO_DEVICE);
    if (after < 32 || !cnt || cnt > WAIT_MAX_OBJ || 32ull + 12ull * cnt > after || (fl & ~1u) || !ev || ds < 0 || gpv_obj[ds].proc != proc) {
        snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU device 0x%X, %u object(s), flags 0x%X: refused", (unsigned)dev, (unsigned)cnt, (unsigned)fl);
        return ST_INVALID_PARAMETER;
    }
    unsigned per = 0, fr = GPV_WAIT_MAX;
    for (unsigned i = 0; i < GPV_WAIT_MAX; i++) {
        if (gpv_wait[i].used && gpv_wait[i].proc == proc) per++;
        if (!gpv_wait[i].used && fr == GPV_WAIT_MAX) fr = i;
    }
    if (fr == GPV_WAIT_MAX || per >= GPV_WAIT_PER_PROC) {
        snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU: %u waits outstanding (%u of this process): refused", gpv_nwait, per);
        return ST_INSUFFICIENT_RESOURCES;
    }
    uint32_t hosts[WAIT_MAX_OBJ];
    int nhost = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t h = le32(a + 32 + 4 * i);
        int s = obj_find(h, GO_SYNC);
        if (s < 0 || gpv_obj[s].proc != proc) { snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU: 0x%X is not this process's sync object, refused", (unsigned)h); return ST_INVALID_PARAMETER; }
        gpv_wait[fr].slot[i] = s;
        gpv_wait[fr].value[i] = le64(a + 32 + 4 * cnt + 8 * i);
        hosts[i] = gpv_obj[s].host ? gpv_obj[s].host : gpv_obj[s].host_wait;
        nhost += hosts[i] != 0;
    }
    if (nhost && (uint32_t)nhost != cnt) { snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU: host and emulated objects mixed, refused"); return ST_NOT_SUPPORTED; }
    if (nhost) {
        if (!gpv_host.wait_start || !gpv_host.wait_poll || !gpv_host.wait_end || !gpv_obj[ds].host) {
            snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU: no host waits, refused");
            return ST_NOT_SUPPORTED;
        }
        int32_t hs = gpv_host.wait_start(gpv_obj[ds].host, hosts, gpv_wait[fr].value, cnt, fl, &gpv_wait[fr].token);
        if (hs < 0) {
            snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU device 0x%X, %u object(s): the host's NTSTATUS 0x%08X", (unsigned)dev, (unsigned)cnt, (unsigned)hs);
            return (uint32_t)hs;
        }
    }
    gpv_wait[fr].used = 1; gpv_wait[fr].host = nhost != 0; gpv_wait[fr].any = (uint8_t)(fl & 1u);
    gpv_wait[fr].deref = after >= 25 ? (uint8_t)(a[24] != 0) : 0;
    gpv_wait[fr].proc = proc; gpv_wait[fr].device = dev; gpv_wait[fr].count = cnt; gpv_wait[fr].event = ev;
    gpv_nwait++;
    snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMCPU device 0x%X, %u object(s) (first 0x%X to %llu)%s: waiting (%s), STATUS_SUCCESS", (unsigned)dev,
             (unsigned)cnt, (unsigned)obj_handle((unsigned)gpv_wait[fr].slot[0]), (unsigned long long)gpv_wait[fr].value[0],
             (fl & 1u) ? " any" : "", nhost ? "a host wait" : "emulated fences");
    return ST_SUCCESS;
}
/* from the poll: the waits that are over signal the guest's event */
static void waits_poll(void)
{
    if (!gpv_nwait) return;
    for (unsigned i = 0; i < GPV_WAIT_MAX; i++) {
        if (!gpv_wait[i].used) continue;
        int done;
        if (gpv_wait[i].host) done = gpv_host.wait_poll(gpv_wait[i].token) != 0;
        else {
            unsigned met = 0, gone = 0;
            for (uint32_t k = 0; k < gpv_wait[i].count; k++) {
                const GpvObj *o = &gpv_obj[gpv_wait[i].slot[k]];
                if (o->type != GO_SYNC || o->proc != gpv_wait[i].proc) gone++;   /* destroyed under the wait */
                else met += o->fence >= gpv_wait[i].value[k];
            }
            if (gone) { memset(&gpv_wait[i], 0, sizeof gpv_wait[i]); gpv_nwait--; continue; }   /* cancelled, not signalled */
            done = gpv_wait[i].any ? met > 0 : met == gpv_wait[i].count;
        }
        if (!done) continue;
        uint8_t pk[SGE_LEN];
        memset(pk, 0, sizeof pk);
        put32(pk + 12, 2);   /* channel type: host to VM; command 0: SIGNALGUESTEVENT */
        put32(pk + 24, (uint32_t)gpv_wait[i].event); put32(pk + 28, (uint32_t)(gpv_wait[i].event >> 32));
        pk[40] = gpv_wait[i].deref;
        int ok = gpv_global_ch && vmbus_send(gpv_global_ch, VMB_PKT_INBAND, 0, 0, pk, SGE_LEN) == 0;
        if (gpv_logged <= GPV_LOG_MAX)
            vlog(LOG_NOTE, "gpup: global -> SIGNALGUESTEVENT: the wait of device 0x%X (%u object(s)) is over%s", (unsigned)gpv_wait[i].device,
                 (unsigned)gpv_wait[i].count, ok ? "" : ", not sent (the channel is not open)");
        if (gpv_wait[i].host) gpv_host.wait_end(gpv_wait[i].token);
        memset(&gpv_wait[i], 0, sizeof gpv_wait[i]);
        gpv_nwait--;
    }
}

/* LOCK2 (vGPU 23): +0 D3DKMT_LOCK2 (+0 the device, +4 the allocation,
 * +8 flags, +16 the data pointer), +24 a legacy lock, +28 its flags, +32
 * private data. The answer (16 bytes): +0 an NTSTATUS, +8 where the
 * bytes are in the guest's IoSpace (guest-physical). The host's
 * D3DKMTLock2; its CPU mapping goes into the IoSpace read-write, or,
 * when the partition cannot map that memory, route B: a copy of vslop's
 * mapped there, the host's bytes copied in now and back at the last
 * UNLOCK2 (vGPU 24: +0 the device, +4 the allocation, +8 legacy; an
 * NTSTATUS). Nested locks count. 64 MB at most. Legacy locks refused.
 * LOCK=off refuses them. */
#define LOCK_MAX_BYTES (64ull << 20)
static uint32_t lock2(uint32_t proc, const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    const char *v = gpv_getenv("VSLOP_GPUP_LOCK");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "LOCK2: refused (VSLOP_GPUP_LOCK=off)"); return ST_NOT_SUPPORTED; }
    uint32_t dev = after >= 24 ? le32(a) : 0, al = after >= 24 ? le32(a + 4) : 0, fl = after >= 24 ? le32(a + 8) : 0;
    int ds = obj_find(dev, GO_DEVICE), as = obj_find(al, GO_ALLOCATION);
    if (after < 24 || ds < 0 || as < 0 || gpv_obj[ds].proc != proc || gpv_obj[as].proc != proc || gpv_obj[as].device != dev ||
        !gpv_obj[as].host || !gpv_obj[ds].host) {
        snprintf(wb, wbn, "LOCK2 device 0x%X allocation 0x%X: refused", (unsigned)dev, (unsigned)al);
        return ST_INVALID_PARAMETER;
    }
    if (after >= 25 && a[24]) { snprintf(wb, wbn, "LOCK2 allocation 0x%X: a legacy lock, STATUS_NOT_SUPPORTED", (unsigned)al); return ST_NOT_SUPPORTED; }
    GpvObj *o = &gpv_obj[as];
    if (o->lock_refs) {
        if (o->lock_refs >= 0xFFFFu) { snprintf(wb, wbn, "LOCK2 allocation 0x%X: locked too often, refused", (unsigned)al); return ST_INSUFFICIENT_RESOURCES; }
        o->lock_refs++;
        uint64_t g = o->lock_gpa + (o->lock_va & (GPV_PAGE - 1));
        put32(r + 8, (uint32_t)g); put32(r + 12, (uint32_t)(g >> 32));
        snprintf(wb, wbn, "LOCK2 allocation 0x%X: locked again (%u), IoSpace 0x%llX", (unsigned)al, (unsigned)o->lock_refs, (unsigned long long)g);
        return ST_SUCCESS;
    }
    if (!gpv_host.lock2 || !gpv_host.unlock2) { snprintf(wb, wbn, "LOCK2 allocation 0x%X: no host locks, STATUS_NOT_SUPPORTED", (unsigned)al); return ST_NOT_SUPPORTED; }
    uint64_t va = 0, size = 0;
    int32_t hs = gpv_host.lock2(gpv_obj[ds].host, o->host, fl, &va, &size);
    if (hs < 0 || !va) {
        snprintf(wb, wbn, "LOCK2 allocation 0x%X: the host's NTSTATUS 0x%08X", (unsigned)al, (unsigned)hs);
        return hs < 0 ? (uint32_t)hs : ST_INVALID_PARAMETER;
    }
    uint64_t base = va & ~(GPV_PAGE - 1);
    size = (size + (va - base) + GPV_PAGE - 1) & ~(GPV_PAGE - 1);
    if (!size || size > LOCK_MAX_BYTES) {
        gpv_host.unlock2(gpv_obj[ds].host, o->host);
        snprintf(wb, wbn, "LOCK2 allocation 0x%X: 0x%llX bytes, refused", (unsigned)al, (unsigned long long)size);
        return ST_INSUFFICIENT_RESOURCES;
    }
    uint64_t gpa = 0, bounce = 0;
    if (ios_map_range(base, size, &gpa) != 0) {   /* route B: a copy */
        bounce = gpv_host.bounce_alloc ? gpv_host.bounce_alloc(size) : 0;
        if (bounce) memcpy((void *)(uintptr_t)bounce, (const void *)(uintptr_t)base, (size_t)size);
        if (!bounce || ios_map_range(bounce, size, &gpa) != 0) {
            if (bounce && gpv_host.bounce_free) gpv_host.bounce_free(bounce, size);
            gpv_host.unlock2(gpv_obj[ds].host, o->host);
            snprintf(wb, wbn, "LOCK2 allocation 0x%X: 0x%llX bytes, no room in the IoSpace (%u range(s), 0x%llX bytes locked, window 0x%llX): refused",
                     (unsigned)al, (unsigned long long)size, gpv_nrng, (unsigned long long)gpv_rng_bytes, (unsigned long long)iospace_len);
            return ST_INSUFFICIENT_RESOURCES;
        }
    }
    o->lock_refs = 1; o->lock_gpa = gpa; o->lock_va = va; o->lock_size = size; o->lock_bounce = bounce;
    uint64_t g = gpa + (va - base);
    put32(r + 8, (uint32_t)g); put32(r + 12, (uint32_t)(g >> 32));
    snprintf(wb, wbn, "LOCK2 allocation 0x%X: 0x%llX bytes at IoSpace 0x%llX (%s)", (unsigned)al, (unsigned long long)size, (unsigned long long)g,
             bounce ? "a copy" : "the host's pages");
    return ST_SUCCESS;
}
static uint32_t unlock2(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    uint32_t dev = after >= 8 ? le32(a) : 0, al = after >= 8 ? le32(a + 4) : 0;
    int ds = obj_find(dev, GO_DEVICE), as = obj_find(al, GO_ALLOCATION);
    if (after < 8 || ds < 0 || as < 0 || gpv_obj[ds].proc != proc || gpv_obj[as].proc != proc || gpv_obj[as].device != dev || !gpv_obj[as].lock_refs) {
        snprintf(wb, wbn, "UNLOCK2 device 0x%X allocation 0x%X: not locked here, refused", (unsigned)dev, (unsigned)al);
        return ST_INVALID_PARAMETER;
    }
    GpvObj *o = &gpv_obj[as];
    if (--o->lock_refs) { snprintf(wb, wbn, "UNLOCK2 allocation 0x%X: still locked (%u)", (unsigned)al, (unsigned)o->lock_refs); return ST_SUCCESS; }
    o->lock_refs = 1;
    int copy = o->lock_bounce != 0;
    lock_drop(o, 1);
    snprintf(wb, wbn, "UNLOCK2 allocation 0x%X: unlocked%s", (unsigned)al, copy ? " (the copy written back)" : "");
    return ST_SUCCESS;
}

/* SIGNALSYNCOBJECT (vGPU 26; async once GIAI's async flag is on): +0
 * object count, +4 D3DDDICB_SIGNALFLAGS (bit 0 at submission, 1 enqueue
 * a CPU event, 2 allow rewind), +8 context count, +16 the fence value,
 * +24 the device (a signal from the CPU) or a guest event, then the
 * object handles and the contexts. Taken: a CPU signal of our fences
 * (no context, no event: the value kept here, the fence emulated - no
 * GPU work runs yet); refused otherwise. */
#define SIG_MAX_OBJ 32u
#define SIG_MAX_CTX 64u
/* GPU signals (SIGNALSYNCOBJECT with contexts): +32 the objects, then
 * the contexts, then (when the packet has room) a monitored fence value
 * per object; +16 the fence value otherwise. Contexts and objects this
 * process's with host objects behind; the host's D3DKMT. SUBMIT=off
 * refuses them with the submissions. */
static uint32_t signal_gpu(uint32_t proc, const uint8_t *a, uint32_t after, uint32_t cnt, uint32_t fl, uint32_t ctx, const int *slot,
                           char *wb, size_t wbn)
{
    const char *v = gpv_getenv("VSLOP_GPUP_SUBMIT");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "SIGNALSYNCOBJECT from the GPU: refused (VSLOP_GPUP_SUBMIT=off)"); return ST_NOT_SUPPORTED; }
    uint32_t hc[SIG_MAX_CTX], ho[SIG_MAX_OBJ];
    for (uint32_t i = 0; i < ctx; i++) {
        uint32_t h = le32(a + 32 + 4 * cnt + 4 * i);
        int cs = obj_find(h, GO_CONTEXT);
        if (cs < 0 || gpv_obj[cs].proc != proc || !gpv_obj[cs].host) {
            snprintf(wb, wbn, "SIGNALSYNCOBJECT from the GPU: context 0x%X not this process's, refused", (unsigned)h);
            return ST_INVALID_PARAMETER;
        }
        hc[i] = gpv_obj[cs].host;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        const GpvObj *o = &gpv_obj[slot[i]];
        ho[i] = o->host ? o->host : o->host_wait;
        if (o->proc != proc || !ho[i]) {
            snprintf(wb, wbn, "SIGNALSYNCOBJECT from the GPU: object 0x%X not this process's host object, refused", (unsigned)obj_handle((unsigned)slot[i]));
            return ST_INVALID_PARAMETER;
        }
    }
    uint64_t mv[SIG_MAX_OBJ];
    uint32_t mo = 32 + 4 * (cnt + ctx);
    int mon = after >= mo + 8ull * cnt;
    if (mon) for (uint32_t i = 0; i < cnt; i++) mv[i] = le64(a + mo + 8 * i);
    if (!gpv_host.signal_gpu) { snprintf(wb, wbn, "SIGNALSYNCOBJECT from the GPU: no host signals, refused"); return ST_NOT_SUPPORTED; }
    int32_t hs = gpv_host.signal_gpu(hc, ctx, ho, cnt, fl & 5u, le64(a + 16), mon ? mv : NULL);
    snprintf(wb, wbn, "SIGNALSYNCOBJECT from the GPU: %u object(s) (first 0x%X), %u context(s) (first 0x%X), %s 0x%llX: NTSTATUS 0x%08X", (unsigned)cnt,
             (unsigned)obj_handle((unsigned)slot[0]), (unsigned)ctx, (unsigned)le32(a + 32 + 4 * cnt), mon ? "monitored value" : "fence value",
             (unsigned long long)(mon ? mv[0] : le64(a + 16)), (unsigned)hs);
    return (uint32_t)hs;
}

/* the last submissions' sizes and host results (gpup ctxprobe) */
#define GPV_SUB_LOG 8u
static struct { uint32_t priv_len, length, status; } gpv_sub_log[GPV_SUB_LOG];
static unsigned gpv_sub_n;
/* SUBMITCOMMAND (vGPU 20; async, no completion; dxgvmbus.h): +0
 * D3DKMT_SUBMITCOMMAND (384 bytes: +0 the command buffer's GPU VA, +8
 * its length, +12 flags, +16 the present history token, +24 the
 * broadcast context count, +28 the contexts (64), +296 the private data
 * size, +300 the written primaries' count, +304 them (16), +368 the
 * history buffers' count), then the history buffers' handles, then the
 * private data. The host's D3DKMTSubmitCommand: contexts, primaries and
 * history buffers translated (this process's, with host objects), the
 * private data (the guest UMD's bytes to the host driver: the owner's
 * "build, default on"). The command buffer's address is in vslop's one
 * GPU address space (single process). Present history tokens: not
 * passed (0). SUBMIT=off refuses them. */
#define SUB_ARGS     384u
#define SUB_PRIV_MAX 65536u
/* SUBMITPRIV_MAX=N (test only; 0 or unset = off): the private data cut
 * to its first N bytes before the host call, to see whether the host's
 * refusal is its size check (the private data at most the context's
 * DmaBufferPrivateDataSize; dxgkrnl facts, docs/GPUP_PLAN.md "test77").
 * The host driver then reads a cut command stream description: the first
 * accepted cut submission is logged loudly, and the fuse: once the host
 * answers one with the device removed (STATUS_DEVICE_REMOVED or any
 * graphics-facility error, 0xC01Exxxx), no more submissions go to the
 * host until the next gpup replug. */
static int env_u32(const char *name, int base, uint32_t *v);
static int gpv_sub_fused, gpv_sub_cut_ok;
static int sub_fatal(uint32_t st) { return st == 0xC00002B6u || (st & 0xFFFF0000u) == 0xC01E0000u; }
static uint32_t submit_cmd(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    const char *v = gpv_getenv("VSLOP_GPUP_SUBMIT");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "SUBMITCOMMAND: refused (VSLOP_GPUP_SUBMIT=off)"); return ST_NOT_SUPPORTED; }
    if (after < SUB_ARGS) { snprintf(wb, wbn, "SUBMITCOMMAND: %u bytes: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    static GpupSubmit s;
    memset(&s, 0, sizeof s);
    s.cmdbuf = le64(a); s.length = le32(a + 8); s.flags = le32(a + 12);
    s.nctx = le32(a + 24); s.priv_len = le32(a + 296); s.nprim = le32(a + 300); s.nhist = le32(a + 368);
    uint64_t token = le64(a + 16);
    if (!s.nctx || s.nctx > GPUP_SUBMIT_CTX || s.nprim > GPUP_SUBMIT_PRIM || s.nhist > GPUP_SUBMIT_HIST || s.priv_len > SUB_PRIV_MAX ||
        (s.flags & ~7u) || (uint64_t)SUB_ARGS + 4ull * s.nhist + s.priv_len > after) {
        snprintf(wb, wbn, "SUBMITCOMMAND: %u context(s), %u primaries, %u history buffers, %u bytes of private data, flags 0x%X in %u bytes: refused",
                 (unsigned)s.nctx, (unsigned)s.nprim, (unsigned)s.nhist, (unsigned)s.priv_len, (unsigned)s.flags, (unsigned)after);
        return ST_INVALID_PARAMETER;
    }
    uint32_t dev = 0;
    for (uint32_t i = 0; i < s.nctx; i++) {
        uint32_t h = le32(a + 28 + 4 * i);
        int cs = obj_find(h, GO_CONTEXT);
        if (cs < 0 || gpv_obj[cs].proc != proc || !gpv_obj[cs].host || (i && gpv_obj[cs].device != dev)) {
            snprintf(wb, wbn, "SUBMITCOMMAND: context 0x%X not this process's (or another device's), refused", (unsigned)h);
            return ST_INVALID_PARAMETER;
        }
        dev = gpv_obj[cs].device;
        s.ctx[i] = gpv_obj[cs].host;
    }
    for (uint32_t i = 0; i < s.nprim + s.nhist; i++) {
        uint32_t h = i < s.nprim ? le32(a + 304 + 4 * i) : le32(a + SUB_ARGS + 4 * (i - s.nprim));
        int as = obj_find(h, GO_ALLOCATION);
        if (as < 0 || gpv_obj[as].proc != proc || gpv_obj[as].device != dev || !gpv_obj[as].host) {
            snprintf(wb, wbn, "SUBMITCOMMAND: allocation 0x%X not this process's on the context's device, refused", (unsigned)h);
            return ST_INVALID_PARAMETER;
        }
        if (i < s.nprim) s.prim[i] = gpv_obj[as].host; else s.hist[i - s.nprim] = gpv_obj[as].host;
    }
    static uint8_t priv[SUB_PRIV_MAX];
    memcpy(priv, a + SUB_ARGS + 4 * s.nhist, s.priv_len);
    s.priv = priv;
    if (!gpv_host.submit) { snprintf(wb, wbn, "SUBMITCOMMAND: no host submissions, refused"); return ST_NOT_SUPPORTED; }
    uint32_t cut = 0, orig = s.priv_len, olen = s.length;
    int test = 0;   /* a test switch changed what goes to the host: the fuse applies */
    const char *pm = gpv_getenv("VSLOP_GPUP_SUBMITPRIV_MAX");
    if (pm && !strcmp(pm, "zero")) { s.priv_len = 0; test = 1; }   /* no private data, a NULL pointer */
    else if (env_u32("VSLOP_GPUP_SUBMITPRIV_MAX", 0, &cut) && cut && cut < SUB_PRIV_MAX) { if (s.priv_len > cut) s.priv_len = cut; test = 1; }
    else cut = 0;
    const char *lz = gpv_getenv("VSLOP_GPUP_SUBMITLEN_ZERO");
    if (lz && !strcmp(lz, "on")) { s.length = 0; test = 1; }   /* dxgkrnl returns before the driver: its own checks alone */
    if (test && gpv_sub_fused) {
        snprintf(wb, wbn, "SUBMITCOMMAND: refused (SUBMITPRIV_MAX fuse: the host reported the device removed; gpup replug resets it)");
        return ST_NOT_SUPPORTED;
    }
    int32_t hs = gpv_host.submit(&s);
    if (test && sub_fatal((uint32_t)hs) && !gpv_sub_fused) {
        gpv_sub_fused = 1;
        vlog(LOG_WARN, "gpup: SUBMITPRIV_MAX %u: the host answered NTSTATUS 0x%08X (device removed): submissions stopped until the next gpup replug",
             (unsigned)cut, (unsigned)hs);
    }
    if (test && s.priv_len < orig && hs >= 0 && !gpv_sub_cut_ok++)
        vlog(LOG_WARN, "gpup: SUBMITPRIV_MAX %u: the host ACCEPTED a cut submission (%u of %u bytes of private data, NTSTATUS 0x%08X): "
             "the refusal was the size check; the host driver now reads cut data", (unsigned)cut, (unsigned)s.priv_len, (unsigned)orig, (unsigned)hs);
    gpv_sub_log[gpv_sub_n % GPV_SUB_LOG].priv_len = s.priv_len;   /* gpup ctxprobe shows them */
    gpv_sub_log[gpv_sub_n % GPV_SUB_LOG].length = s.length;
    gpv_sub_log[gpv_sub_n % GPV_SUB_LOG].status = (uint32_t)hs;
    gpv_sub_n++;
    snprintf(wb, wbn, "SUBMITCOMMAND context 0x%X (%u), GPU VA 0x%llX, 0x%X bytes, flags 0x%X, %u bytes of private data, %u history buffer(s)%s: "
             "NTSTATUS 0x%08X", (unsigned)le32(a + 28), (unsigned)s.nctx, (unsigned long long)s.cmdbuf, (unsigned)s.length, (unsigned)s.flags,
             (unsigned)s.priv_len, (unsigned)s.nhist, token ? ", present history token not passed" : "", (unsigned)hs);
    if (s.priv_len < orig) {
        size_t k = strlen(wb);
        snprintf(wb + k, k < wbn ? wbn - k : 0, " (private data cut from %u bytes, SUBMITPRIV_MAX)", (unsigned)orig);
    }
    if (s.length != olen) {
        size_t k = strlen(wb);
        snprintf(wb + k, k < wbn ? wbn - k : 0, " (command length 0 sent for 0x%X, SUBMITLEN_ZERO)", (unsigned)olen);
    }
    return (uint32_t)hs;
}

/* WAITFORSYNCOBJECTFROMGPU (vGPU 25; dxgvmbus.h): +0 the context, +4
 * the object count, +8 a legacy fence (then 1 object), +16 the fence
 * values (u64 each), then the handles. The host's D3DKMT on the host
 * context; an NTSTATUS. SUBMIT=off refuses them. */
static uint32_t wait_gpu(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    const char *v = gpv_getenv("VSLOP_GPUP_SUBMIT");
    if (v && !strcmp(v, "off")) { snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMGPU: refused (VSLOP_GPUP_SUBMIT=off)"); return ST_NOT_SUPPORTED; }
    uint32_t ctx = after >= 16 ? le32(a) : 0, cnt = after >= 16 ? le32(a + 4) : 0;
    int legacy = after >= 16 && a[8] != 0;
    int cs = obj_find(ctx, GO_CONTEXT);
    if (after < 16 || !cnt || cnt > WAIT_MAX_OBJ || (legacy && cnt != 1) || 16ull + 12ull * cnt > after || cs < 0 || gpv_obj[cs].proc != proc ||
        !gpv_obj[cs].host || !gpv_host.wait_gpu) {
        snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMGPU context 0x%X, %u object(s): refused", (unsigned)ctx, (unsigned)cnt);
        return ST_INVALID_PARAMETER;
    }
    uint32_t ho[WAIT_MAX_OBJ];
    uint64_t vals[WAIT_MAX_OBJ];
    for (uint32_t i = 0; i < cnt; i++) {
        vals[i] = le64(a + 16 + 8 * i);
        uint32_t h = le32(a + 16 + 8 * cnt + 4 * i);
        int s = obj_find(h, GO_SYNC);
        ho[i] = s >= 0 ? (gpv_obj[s].host ? gpv_obj[s].host : gpv_obj[s].host_wait) : 0;
        if (s < 0 || gpv_obj[s].proc != proc || !ho[i]) {
            snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMGPU: 0x%X not this process's host object, refused", (unsigned)h);
            return ST_INVALID_PARAMETER;
        }
    }
    int32_t hs = gpv_host.wait_gpu(gpv_obj[cs].host, ho, cnt, vals, legacy);
    snprintf(wb, wbn, "WAITFORSYNCOBJECTFROMGPU context 0x%X, %u object(s) (first to 0x%llX)%s: NTSTATUS 0x%08X", (unsigned)ctx, (unsigned)cnt,
             (unsigned long long)vals[0], legacy ? ", legacy" : "", (unsigned)hs);
    return (uint32_t)hs;
}

static uint32_t signal_sync(uint32_t proc, const uint8_t *a, uint32_t after, char *wb, size_t wbn)
{
    if (after < 32) { snprintf(wb, wbn, "SIGNALSYNCOBJECT: %u bytes, refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t cnt = le32(a), fl = le32(a + 4), ctx = le32(a + 8);
    uint64_t val = le64(a + 16);
    if (!cnt || cnt > SIG_MAX_OBJ || ctx > SIG_MAX_CTX || after < 32 + 4 * (cnt + ctx)) {
        snprintf(wb, wbn, "SIGNALSYNCOBJECT %u object(s), %u context(s), %u bytes: refused", (unsigned)cnt, (unsigned)ctx, (unsigned)after);
        return ST_INVALID_PARAMETER;
    }
    if (fl & 2u) {
        snprintf(wb, wbn, "SIGNALSYNCOBJECT flags 0x%X: CPU event signals not taken, STATUS_NOT_SUPPORTED", (unsigned)fl);
        return ST_NOT_SUPPORTED;
    }
    int slot[SIG_MAX_OBJ];
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t h = le32(a + 32 + 4 * i);
        if ((slot[i] = obj_find(h, GO_SYNC)) < 0) { snprintf(wb, wbn, "SIGNALSYNCOBJECT: 0x%X is not our sync object, refused", (unsigned)h); return ST_INVALID_PARAMETER; }
    }
    if (ctx) return signal_gpu(proc, a, after, cnt, fl, ctx, slot, wb, wbn);
    /* host objects: the host's signal from the CPU on the device at +24 (all host objects, or none) */
    uint32_t hosts[SIG_MAX_OBJ], nhost = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t hh = gpv_obj[slot[i]].host ? gpv_obj[slot[i]].host : gpv_obj[slot[i]].host_wait;
        if (hh) hosts[nhost++] = hh;
    }
    if (nhost) {
        int ds = obj_find(le32(a + 24), GO_DEVICE);
        if (nhost != cnt || ds < 0 || !gpv_obj[ds].host || !gpv_host.signal_cpu) {
            snprintf(wb, wbn, "SIGNALSYNCOBJECT from the CPU: %u host object(s) of %u, device 0x%X: refused", (unsigned)nhost, (unsigned)cnt, (unsigned)le32(a + 24));
            return ST_INVALID_PARAMETER;
        }
        int32_t hs = gpv_host.signal_cpu(gpv_obj[ds].host, hosts, cnt, val, fl & 4u);
        snprintf(wb, wbn, "SIGNALSYNCOBJECT from the CPU: %u host object(s) to 0x%llX, NTSTATUS 0x%08X", (unsigned)cnt, (unsigned long long)val, (unsigned)hs);
        if (hs < 0) return (uint32_t)hs;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        GpvObj *o = &gpv_obj[slot[i]];
        if (val > o->fence || (fl & 4u)) o->fence = val;
    }
    if (!nhost) snprintf(wb, wbn, "SIGNALSYNCOBJECT from the CPU: %u fence(s) to 0x%llX, STATUS_SUCCESS", (unsigned)cnt, (unsigned long long)val);
    return ST_SUCCESS;
}

/* QUERYSTATISTICS (vGPU 48): D3DKMT_QUERYSTATISTICS (0x328 bytes): +0
 * type, +4 the adapter LUID (the guest's), +16 the process, +24 the
 * result, +0x320 the type's input (indices). The guest's sender wants
 * 784 bytes: +0 NTSTATUS, +4 reserved, +8 the result (0x308). Adapter-
 * level types (0 adapter, 3 segment, 5 node, 7 VidPN source, 10 physical
 * adapter, 11 adapter2, 12 segment2, 16 segment usage, 17 segment group
 * usage, 18 node2) from the host's D3DKMTQueryStatistics for the backing
 * adapter (its LUID, no process; the result is plain numbers); the
 * per-process types (1, 2, 4, 6, 8, 9, 13, 14, 15, 19) success with
 * zeros (the guest's processes are not the host's); others refused. */
#define QS_LEN       0x328u
#define QS_RESULT    24u
#define QS_IN        0x320u
#define QS_RES_LEN   0x308u
#define QS_RET_LEN   (8u + QS_RES_LEN)
static uint32_t query_stats(const uint8_t *a, uint32_t after, uint8_t *r, char *wb, size_t wbn)
{
    if (after < QS_LEN) { snprintf(wb, wbn, "QUERYSTATISTICS: %u bytes, not 808: refused", (unsigned)after); return ST_INVALID_PARAMETER; }
    uint32_t t = le32(a);
    static const uint8_t adapter_types[] = { 0, 3, 5, 7, 10, 11, 12, 16, 17, 18 }, proc_types[] = { 1, 2, 4, 6, 8, 9, 13, 14, 15, 19 };
    int ad = 0, pr = 0;
    for (size_t i = 0; i < sizeof adapter_types; i++) if (t == adapter_types[i]) ad = 1;
    for (size_t i = 0; i < sizeof proc_types; i++) if (t == proc_types[i]) pr = 1;
    memset(r, 0, QS_RET_LEN);
    if (pr) { snprintf(wb, wbn, "QUERYSTATISTICS type %u (per process): STATUS_SUCCESS, zeros", (unsigned)t); return ST_SUCCESS; }
    if (!ad) { snprintf(wb, wbn, "QUERYSTATISTICS type %u: not taken, STATUS_INVALID_PARAMETER", (unsigned)t); return ST_INVALID_PARAMETER; }
    if (!gpv_host.stats) { snprintf(wb, wbn, "QUERYSTATISTICS type %u: no host D3DKMT, STATUS_SUCCESS with zeros", (unsigned)t); return ST_SUCCESS; }
    uint8_t in[8];
    memcpy(in, a + QS_IN, 8);
    int32_t hs = gpv_host.stats(t, in, r + 8, QS_RES_LEN);
    if (hs < 0) memset(r + 8, 0, QS_RES_LEN);
    snprintf(wb, wbn, "QUERYSTATISTICS type %u, input %08X %08X: the host's D3DKMTQueryStatistics, NTSTATUS 0x%08X", (unsigned)t,
             (unsigned)le32(in), (unsigned)le32(in + 4), (unsigned)hs);
    return (uint32_t)hs;
}

/* The answer to a request that wants a completion. c: the command header,
 * after: the bytes past it (vGPU commands answered in their own layout). */
static int answer_override(const char *what, uint32_t n, uint32_t *st);
static const char *gpv_getenv(const char *name);
static uint32_t ddi_qai(uint32_t type, const uint8_t *in, uint32_t isz, uint8_t *d, uint32_t size, char *why, size_t whyn);
static int env_u32(const char *name, int base, uint32_t *v);
static void reply(VmbusChan *ch, Gpv *g, const VmbusPkt *p, uint32_t cmd, int known, int show, const uint8_t *c, uint32_t after)
{
    int isv = cmd < 1000;   /* vGPU commands come on the global channel too once GIAI's async flag is set */
    uint8_t *r = gpv_out;
    uint32_t n = gpv_refuse_len;   /* a refusal: the status and zeros, VSLOP_GPUP_REFUSE_LEN bytes */
    memset(r, 0, GPV_REPLY_LEN);
    uint32_t st = ST_NOT_SUPPORTED;
    const char *what = "STATUS_NOT_SUPPORTED";
    char wb[288];
    if (known && !isv && cmd == CMD_SETIOSPACEREGION) { st = ST_SUCCESS; what = "STATUS_SUCCESS"; n = 8; }   /* a real host: 8 zero bytes */
    if (known && !isv && cmd == CMD_CREATEPROCESS) {   /* the result: a host process handle (a real host sends 8 bytes) */
        st = GPV_PROCESS_BASE + ((gpv_processes++ & 0xFFFu) << 6);
        snprintf(wb, sizeof wb, "host process handle 0x%X (made up)", (unsigned)st);
        what = wb;
        n = 8;
    }
    if (known && !isv && cmd == CMD_DESTROYSYNCOBJECT) {   /* test71: sent with a completion too; destroyed before (on_packet) */
        st = ST_SUCCESS; n = 4; what = "STATUS_SUCCESS";
    }
    if (known && !isv && cmd == CMD_OPENSYNCOBJECT) {   /* +0 the handle, +4 the NTSTATUS */
        st = open_sync(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb); n = OS_RET_LEN; what = wb;
    }
    if (known && !isv && cmd == CMD_DESTROYPROCESS) {   /* its objects go with it */
        st = ST_SUCCESS; n = 4;
        snprintf(wb, sizeof wb, "STATUS_SUCCESS, %u object(s) of process 0x%X dropped", objects_drop(1, le32(c + 8), "DESTROYPROCESS"), (unsigned)le32(c + 8));
        what = wb;
    }
    /* ISFEATUREENABLED (vGPU 68, global 1022): status, the feature
     * descriptor (6 bytes), the result (4): success with all zero - the
     * feature not known, not supported, not enabled */
    if (known && ((isv && cmd == V_ISFEATUREENABLED) || (!isv && cmd == CMD_ISFEATUREENABLED_GLOBAL))) {
        st = ST_SUCCESS; n = 16;
        snprintf(wb, sizeof wb, "STATUS_SUCCESS, feature %u not known, not enabled", after >= 4 ? (unsigned)le32(c + CMD_HDR) : 0u);
        what = wb;
    }
    for (size_t i = 0; known && isv && i < sizeof HANDLE_FIRST / sizeof HANDLE_FIRST[0]; i++)
        if (HANDLE_FIRST[i] == cmd) { st = 0; what = "a null handle"; }
    put32(r, st);
    if (known && isv && gpvp_reply(le32(c + 8), cmd, c + CMD_HDR, after, r, &n, wb, sizeof wb)) what = wb;   /* route B (dev_gpupv_present.c) */
    else if (known && isv) switch (cmd) {
    case V_OPENADAPTER: {   /* host adapter handle, status, interface version, last compatible version */
        uint32_t gv = after >= 8 ? le32(c + CMD_HDR) : 0, gl = after >= 8 ? le32(c + CMD_HDR + 4) : 0;
        uint32_t v = if_version();   /* a real host answers its own version (44 to a guest that sent 40) */
        guest_if_version = gv < v ? gv : v;   /* the layouts follow the lower */
        put32(r, GPV_HOST_ADAPTER); put32(r + 4, ST_SUCCESS); put32(r + 8, v); put32(r + 12, GPV_IF_LAST_COMPAT);
        n = 16;
        snprintf(wb, sizeof wb, "STATUS_SUCCESS, host adapter 0x%X, interface version %u (the guest's %u, last compatible %u)",
                 GPV_HOST_ADAPTER, (unsigned)v, (unsigned)gv, (unsigned)gl);
        what = wb;
        break;
    }
    case V_CLOSEADAPTER: case V_ADAPTERSTOP:   /* an NTSTATUS; the adapter's objects go */
        put32(r, ST_SUCCESS); n = 4;
        snprintf(wb, sizeof wb, "STATUS_SUCCESS, %u object(s) dropped", objects_drop(0, 0, cmd == V_CLOSEADAPTER ? "CLOSEADAPTER" : "ADAPTERSTOP"));
        what = wb;
        break;
    case V_CREATEDEVICE: {   /* 8 bytes: the device handle (0: failed, the guest takes it so) */
        uint32_t ds = create_device(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb);
        what = wb; n = 8;
        if (ds != ST_SUCCESS) memset(r, 0, 8);
        break;
    }
    case V_DESTROYDEVICE:
        put32(r, destroy_device(c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_CREATECONTEXTVIRTUAL: {   /* the command back, the context at +0 of its arguments */
        static uint8_t cc[CMD_HDR + CC_PRIV + GPV_CTX_PRIV_MAX + 8];
        uint32_t len = after > CC_PRIV + GPV_CTX_PRIV_MAX + 4 ? CC_PRIV + GPV_CTX_PRIV_MAX + 4 : after;
        memcpy(cc, c, CMD_HDR + len);   /* a copy: the packet stays the guest's */
        uint32_t ctx = create_context(le32(c + 8), cc + CMD_HDR, len, wb, sizeof wb);
        put32(cc + CMD_HDR, ctx);
        memcpy(r, cc, CMD_HDR + len);
        n = CMD_HDR + len; what = wb;
        break;
    }
    case V_CREATEALLOCATION: {   /* the return, or an 8-byte refusal (shorter than the guest wants: it fails it) */
        uint32_t rn = 0;
        uint32_t as = create_alloc(le32(c + 8), c + CMD_HDR, after, r, &rn, wb, sizeof wb);
        what = wb;
        if (as == ST_SUCCESS) n = rn;
        else { memset(r, 0, 8); put32(r, as); n = 8; }
        break;
    }
    case V_MAPGPUVA:   /* 24 bytes: the address, the paging fence, an NTSTATUS */
        put32(r + 16, map_va(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb));
        n = 24; what = wb;
        break;
    case V_RESERVEGPUVA: {   /* 16 bytes, or an 8-byte refusal */
        uint32_t vs = reserve_va(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb);
        what = wb;
        if (vs == ST_SUCCESS) n = 16;
        else { memset(r, 0, 8); put32(r, vs); n = 8; }
        break;
    }
    case V_FREEGPUVA:
        put32(r, free_va(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_MAKERESIDENT:   /* 24 bytes: the paging fence, the bytes to trim, an NTSTATUS */
        make_resident(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb);
        n = 24; what = wb;
        break;
    case V_EVICT:   /* 8 bytes (the bytes to trim, 0 when refused), as a host's handler sends */
        evict(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb);
        n = 8; what = wb;
        break;
    case V_SUBMITCOMMAND:   /* async; when a completion is asked: an NTSTATUS */
        put32(r, submit_cmd(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_WAITFROMGPU:
        put32(r, wait_gpu(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_FLUSHDEVICE:   /* +0 the device, +4 the reason: nothing queued here (submissions go to the host at once) */
        put32(r, ST_SUCCESS); n = 4;
        snprintf(wb, sizeof wb, "STATUS_SUCCESS, device 0x%X, reason %u (submitted at once)", after >= 4 ? (unsigned)le32(c + CMD_HDR) : 0u,
                 after >= 8 ? (unsigned)le32(c + CMD_HDR + 4) : 0u);
        what = wb;
        break;
    case V_SETCTXPRIO: {   /* +0 the context, +4 the priority, +8 in process: an NTSTATUS. Taken, not given to the host:
                              * a guest does not set the priority of vslop's own GPU work */
        uint32_t h = after >= 12 ? le32(c + CMD_HDR) : 0;
        int cs = h ? obj_find(h, GO_CONTEXT) : -1;
        int ok = cs >= 0 && gpv_obj[cs].proc == le32(c + 8);
        put32(r, ok ? ST_SUCCESS : ST_INVALID_PARAMETER); n = 4;
        snprintf(wb, sizeof wb, "SETCONTEXTSCHEDULINGPRIORITY context 0x%X, priority %d, in process %u: %s", (unsigned)h,
                 after >= 12 ? (int)(int32_t)le32(c + CMD_HDR + 4) : 0, after >= 12 ? (unsigned)c[CMD_HDR + 8] : 0u,
                 ok ? "STATUS_SUCCESS (not given to the host)" : "not this process's context, STATUS_INVALID_PARAMETER");
        what = wb;
        break;
    }
    case V_WAITFROMCPU:   /* an NTSTATUS; the guest's event signalled later */
        put32(r, wait_cpu(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_LOCK2:   /* 16 bytes: the NTSTATUS, the IoSpace address */
        put32(r, lock2(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb)); n = 16; what = wb;
        break;
    case V_UNLOCK2:
        put32(r, unlock2(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_ESCAPE: {   /* the private data back, exactly; an 8-byte refusal */
        uint32_t rn = 0;
        uint32_t es = do_escape(le32(c + 8), c + CMD_HDR, after, r, &rn, wb, sizeof wb);
        what = wb;
        if (es == ST_SUCCESS) n = rn ? rn : 4;
        else { memset(r, 0, 8); put32(r, es); n = 8; }
        if (es == ST_SUCCESS && !rn) put32(r, ST_SUCCESS);
        break;
    }
    case V_DESTROYALLOCATION:
        put32(r, destroy_alloc(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_CREATEPAGINGQUEUE:   /* the return (24 bytes), a null queue and sync object when refused */
        create_pq(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb);
        n = PQ_RET_LEN; what = wb;
        break;
    case V_DESTROYPAGINGQUEUE:
        put32(r, destroy_pq(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_DESTROYCONTEXT:
        put32(r, destroy_context(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_FLUSHADAPTER:   /* +0 the host adapter, +4 the reason, +8 a node mask: an NTSTATUS (no GPU work queued here) */
        put32(r, ST_SUCCESS); n = 4;
        snprintf(wb, sizeof wb, "STATUS_SUCCESS, reason %u, nodes 0x%X (nothing queued)", after >= 8 ? (unsigned)le32(c + CMD_HDR + 4) : 0u,
                 after >= 12 ? (unsigned)le32(c + CMD_HDR + 8) : 0u);
        what = wb;
        break;
    case V_QUERYSTATISTICS: {   /* 784 bytes, or a short refusal */
        uint32_t qs = query_stats(c + CMD_HDR, after, r, wb, sizeof wb);
        what = wb;
        if (qs == ST_SUCCESS || (qs & 0xC0000000u) != 0xC0000000u) { put32(r, qs); n = QS_RET_LEN; }
        else { memset(r, 0, 8); put32(r, qs); n = 8; }
        break;
    }
    case V_SIGNALSYNCOBJECT:
        put32(r, signal_sync(le32(c + 8), c + CMD_HDR, after, wb, sizeof wb)); n = 4; what = wb;
        break;
    case V_CREATESYNCOBJECT: {   /* the return (32 bytes), or a short refusal (the guest fails it) */
        uint32_t ss = create_sync(le32(c + 8), c + CMD_HDR, after, r, wb, sizeof wb);
        what = wb;
        if (ss == ST_SUCCESS) n = SO_RET_LEN;
        else { memset(r, 0, 8); put32(r, ss); n = 8; }
        break;
    }
    case V_GETINTERNALADAPTERINFO: {   /* no status: the information itself */
        n = guest_if_version && guest_if_version < GPV_IF_VERSION ? GIAI_LEN - 8 : GIAI_LEN;
        giai_pack(r, n, &gpv_host);
        uint32_t pad = gpv_host.giai_pad < GPV_GIAI_PAD_MAX ? gpv_host.giai_pad : GPV_GIAI_PAD_MAX;
        if (show) giai_show(r, n, pad);
        memset(r + n, 0, pad);
        n += pad;
        snprintf(wb, sizeof wb, "%s: device types 0x%X, copy mode %u, DDI version 0x%X, flags 0x%X, host adapter LUID %08X:%08X",
                 gpv_host.valid ? "the host adapter" : "made up (no host adapter)", (unsigned)le32(r), (unsigned)le32(r + 4),
                 (unsigned)le32(r + 8), (unsigned)le32(r + 12), (unsigned)le32(r + 20), (unsigned)le32(r + 16));
        what = wb;
        break;
    }
    /* The Windows guest's replies (its dxgkrnl, the public symbols of build
     * 26100's: what the sender of each checks): an empty answer each. */
    case V_GETDRIVERSTOREFILE:   /* 584 bytes at least, the NTSTATUS at +16 */
        n = 584; memset(r, 0, n); put32(r + 16, ST_NO_MORE_FILES);
        what = "STATUS_NO_MORE_FILES (584 bytes, status at +16): no driver store files";
        break;
    case V_GETNEXTHARDLINK:      /* 1052 bytes at least (buffer 1056), the NTSTATUS at +0 */
        n = 1056; memset(r, 0, n); put32(r, ST_NO_MORE_FILES);
        what = "STATUS_NO_MORE_FILES (1056 bytes): no hard links";
        break;
    case V_GETREGISTRYKEYS:      /* count at +0, NTSTATUS at +4, then count entries of 3096 bytes (42 at most):
                                  * the guest checks only that something came, then trusts the count - test58's
                                  * 0x50: our refusal's status read as the count, its stale buffer parsed */
        n = 8; memset(r, 0, n);
        what = "no registry values (count 0, STATUS_SUCCESS)";
        break;
    case V_DDIGETNODEMETADATA: {   /* +0 NodeOrdinalAndAdapterIndex; the guest's sender wants 80 bytes:
                                    * DXGK_NODEMETADATA (74) at +0, the NTSTATUS at +76; one per node
                                    * (DXGK_PHYSICALADAPTERCAPS's or DRIVERCAPS's count), a failure ends
                                    * the adapter's start */
        uint32_t na = after >= 4 ? le32(c + CMD_HDR) : 0xFFFFFFFFu;
        unsigned et = 0;
        n = 80; memset(r, 0, n);
        uint32_t ns = node_metadata(na, r, &et);
        put32(r + 76, ns);
        if (ns == ST_SUCCESS)
            snprintf(wb, sizeof wb, "node %u of %u: engine type %u, flags 0x%X, GpuMmu 1 (STATUS_SUCCESS at +76)", (unsigned)(na & 0xFFFFu),
                     host_nodes(), et, (unsigned)le32(r + NM_FLAGS));
        else snprintf(wb, sizeof wb, "node 0x%X: not one of %u, STATUS_INVALID_PARAMETER at +76", (unsigned)na, host_nodes());
        what = wb;
        break;
    }
    case V_DDIQUERYADAPTERINFO: {   /* the host KMD's DxgkDdiQueryAdapterInfo: status, then the output (test54) */
        /* the request as test54's guest sent it (inferred, no public layout):
         * +0 DXGKQAITYPE (1), +4 0, +8 the output size (0x250), +12 0, then
         * that many bytes (zeros) */
        uint32_t dt = after >= 4 ? le32(c + CMD_HDR) : 0xFFFFFFFFu, osz = after >= 12 ? le32(c + CMD_HDR + 8) : 0;
        if (after < 16 || osz > GPV_DDIQAI_MAX || after < 16 + osz) {
            snprintf(wb, sizeof wb, "DXGKQAITYPE %u, output %u bytes: not the layout seen, STATUS_NOT_SUPPORTED", (unsigned)dt, (unsigned)osz);
            what = wb;
            break;
        }
        /* the completion's size: VMBus carries lengths in 8-byte units, so
         * test57's 4 + 592 arrived as 600 and the guest's sync request
         * failed "buffer too small" (0xC0000023, its ETW). The guest's
         * sender (build 26100) takes the output alone, no status: its
         * buffer is min(asked, 592) rounded to 8, at least the size asked
         * must come or it fails (0xC0000001). Default: the output, the
         * size asked; a refusal: 8 bytes (short: the guest fails it).
         * DDIQAI_LEN: another total; DDIQAI_STATUS=1: the status first */
        uint32_t total = osz, v;
        if (env_u32("VSLOP_GPUP_DDIQAI_LEN", 0, &v) && v >= 4 && v <= GPV_DDIQAI_MAX) total = v;
        const char *sv = gpv_getenv("VSLOP_GPUP_DDIQAI_STATUS");
        int with_status = sv && !strcmp(sv, "1");
        /* the input (the guest's sender: +4 its size, at +12): 13 and 15
         * the physical adapter index, 14 the level (USHORT) and the
         * adapter (USHORT); a copy */
        uint32_t isz = le32(c + CMD_HDR + 4);
        uint8_t in[GPV_DDIQAI_IN_MAX];
        if (isz > GPV_DDIQAI_IN_MAX || after < 12 + isz) isz = 0;
        memset(in, 0, sizeof in);
        memcpy(in, c + CMD_HDR + 12, isz);
        uint8_t *d = r + 4;
        memset(d, 0, osz);
        char why[112];
        uint32_t qs = ddi_qai(dt, in, isz, d, osz, why, sizeof why);
        if (with_status) put32(r, qs);
        else memmove(r, d, osz);   /* the output from offset 0 */
        uint32_t have = with_status ? 4 + osz : osz;
        if (total > have) memset(r + have, 0, total - have);
        n = total;
        if (qs != ST_SUCCESS && !with_status) { memset(r, 0, 8); put32(r, qs); n = 8; }
        char hx8[3 * 16 + 4];
        hex(d, osz < 16 ? osz : 16, hx8, sizeof hx8);
        snprintf(wb, sizeof wb, "DXGKQAITYPE %u, %u bytes: NTSTATUS 0x%08X%s (%s), data %s", (unsigned)dt, (unsigned)osz, (unsigned)qs,
                 with_status ? "" : qs == ST_SUCCESS ? " (not sent: the output alone)" : " (an 8-byte reply: the guest fails it)", why, hx8);
        what = wb;
        break;
    }
    case V_QUERYADAPTERINFO: {   /* status, then the private data the guest asked for (from interface version 40) */
        uint32_t pds = after >= 8 ? le32(c + CMD_HDR + 4) : 0;
        uint32_t qt = after >= 4 ? le32(c + CMD_HDR) : 0;
        int old = guest_if_version && guest_if_version < GPV_IF_VERSION;
        int k = -1;
        for (int i = 0; i < (int)(sizeof QAI_OK / sizeof QAI_OK[0]); i++) if (QAI_OK[i].type == qt) { k = i; break; }
        int size_ok = k >= 0 && (QAI_OK[k].how == QF_REG ? pds >= QREG_LEN && pds <= QREG_MAX :
                                 QAI_OK[k].how == QF_UMDPRIV ? pds >= 1 && pds <= QAI_OK[k].size : pds == QAI_OK[k].size);
        if (!old && size_ok && after >= 8 + pds) {
            uint8_t *d = r + 4;
            memcpy(d, c + CMD_HDR + 8, pds);   /* the guest's input, a copy (the packet stays the guest's) */
            uint32_t qs = ST_NOT_SUPPORTED;
            switch (QAI_OK[k].how) {
            case QF_FWD:
                if (QAI_OK[k].pidx >= 0) put32(d + QAI_OK[k].pidx, 0);
                if (gpv_host.qai) qs = (uint32_t)gpv_host.qai(qt, d, pds);
                else if ((qt == 15 || qt == 57) && gpv_host.kmt_type) { put32(d, gpv_host.kmt_type); qs = ST_SUCCESS; }
                break;
            case QF_ONE: put32(d, 1); qs = ST_SUCCESS; break;
            case QF_UMDPRIV: {   /* guest bytes into the host driver's QueryAdapterInfo: the owner's switch */
                const char *uv = gpv_getenv("VSLOP_GPUP_UMDPRIVATE");
                static unsigned umdq;   /* numbered: their order against CREATECONTEXTVIRTUAL shows in the log */
                char hin[3 * 32 + 8], hout[3 * 32 + 8];
                hex(d, pds < 32 ? pds : 32, hin, sizeof hin);   /* the guest's query, before the host writes over it */
                if (!(uv && !strcmp(uv, "on"))) { memset(d, 0, pds); qs = ST_NOT_SUPPORTED; }
                else if (gpv_host.qai) qs = (uint32_t)gpv_host.qai(qt, d, pds);
                if ((int32_t)qs < 0) memset(d, 0, pds);
                hex(d, pds < 32 ? pds : 32, hout, sizeof hout);
                umdq++;
                if (show) vlog(LOG_NOTE, "gpup: UMDRIVERPRIVATE #%u, process 0x%X, %u bytes: %s, NTSTATUS 0x%08X; guest's +0: %s; answer +0: %s",
                               umdq, (unsigned)le32(c + 8), (unsigned)pds, uv && !strcmp(uv, "on") ? "the host driver's" : "refused (UMDPRIVATE is off)",
                               (unsigned)qs, hin, hout);
                break;
            }
            case QF_NODE: {
                unsigned et;
                qs = node_metadata(le32(d), d + 4, &et);
                if (qs != ST_SUCCESS) memset(d + 4, 0, pds - 4);
                break;
            }
            case QF_UMD: {   /* versions 0..2 (D3D9, D3D10, D3D11) too: a Windows guest's D3D11 needs its UMD's name
                              * (test71: D3D11CreateDevice DXGI_ERROR_UNSUPPORTED with them refused); UMDNAMES=off: D3D12 only */
                const char *un = gpv_getenv("VSLOP_GPUP_UMDNAMES");
                uint32_t ver = le32(d);
                if (ver > 3 || (ver != 3 && ((un && !strcmp(un, "off")) || !gpv_host.qai))) qs = ST_INVALID_PARAMETER;
                else if (gpv_host.qai) { memset(d + 4, 0, pds - 4); qs = (uint32_t)gpv_host.qai(qt, d, pds); }
                break;
            }
            case QF_REG: {
                uint32_t qtype = le32(d);
                memset(d + QREG_NAME + 2 * 259, 0, 2);   /* the name ends inside its 260 characters */
                put32(d + QREG_PIDX, 0);
                memset(d + QREG_OUTSIZE, 0, pds - QREG_OUTSIZE);   /* outputs: the host's alone */
                if (!gpv_qai48) { memset(d, 0, pds); qs = ST_NOT_SUPPORTED; }
                else if (qtype > 3) qs = ST_INVALID_PARAMETER;
                else if (gpv_host.qai) qs = (uint32_t)gpv_host.qai(qt, d, pds);
                else qs = ST_NAME_NOT_FOUND;
                if (show) vlog(LOG_NOTE, "gpup: QUERYREGISTRY query type %u, value type %u, %u bytes: NTSTATUS 0x%08X, "
                               "registry status %u, output %u bytes", (unsigned)qtype, (unsigned)le32(d + QREG_VTYPE), (unsigned)pds,
                               (unsigned)qs, (unsigned)le32(d + QREG_STATUS), (unsigned)le32(d + QREG_OUTSIZE));
                if (show && gpv_qai48) {   /* the whole answer, 64 bytes a line (the host's path: numbers only) */
                    uint32_t last = QREG_LEN - 8 + le32(d + QREG_OUTSIZE);
                    if (last > pds) last = pds;
                    for (uint32_t o = 0; o < last; o += 64) {
                        char hl[3 * 64 + 8];
                        hex(d + o, last - o < 64 ? last - o : 64, hl, sizeof hl);
                        vlog(LOG_NOTE, "gpup: QUERYREGISTRY answer +%03X: %s", (unsigned)o, hl);
                    }
                }
                break;
            }
            default: break;
            }
            if ((int32_t)qs >= 0) {   /* QAIPATCH_<n> = TYPE:OFFSET:HEX (test only): the guest's answer changed */
                unsigned nm = 0, np = patch_hex("QAIPATCH", qt, d, pds, &nm);
                if (nm && show) {
                    char px[3 * 32 + 8];
                    hex(d, pds < 32 ? pds : 32, px, sizeof px);
                    vlog(LOG_NOTE, "gpup: QAIPATCH: type %u answer changed by %u patch(es) (not the host's any more), +0: %s", (unsigned)qt, np, px);
                }
            }
            put32(r, qs);
            n = 4 + pds;
            char hx8[3 * 16 + 4];
            hex(d, pds < 16 ? pds : 16, hx8, sizeof hx8);
            snprintf(wb, sizeof wb, "type %u, %u bytes: NTSTATUS 0x%08X%s, data %s", (unsigned)qt, (unsigned)pds, (unsigned)qs,
                     QAI_OK[k].how == QF_FWD ? (gpv_host.qai ? " (the host's D3DKMT)" : " (no host D3DKMT)") : "", hx8);
            what = wb;
        } else if (pds <= GPV_QAI_MAX) {
            n = (guest_if_version && guest_if_version < GPV_IF_VERSION ? 0 : 4) + pds;
            if (n < 4) n = 4;
            memset(r, 0, n);
            put32(r, ST_NOT_SUPPORTED);
            snprintf(wb, sizeof wb, "type %u: STATUS_NOT_SUPPORTED and %u zero bytes of private data%s", (unsigned)qt, (unsigned)pds,
                     k >= 0 ? " (not the size the type has)" : "");
            what = wb;
        }
        break;
    }
    default:
        break;
    }
    {   /* gpup set ANSWER_N / QAI_N: the status chosen over the control port, zeros after it */
        uint32_t os;
        uint32_t qt = isv && cmd == V_QUERYADAPTERINFO && after >= 4 ? le32(c + CMD_HDR) : 0xFFFFFFFFu;
        /* GETINTERNALADAPTERINFO's return has no status: not overridable */
        if (known && !(isv && cmd == V_GETINTERNALADAPTERINFO) &&
            (answer_override("ANSWER", cmd, &os) || (qt != 0xFFFFFFFFu && answer_override("QAI", qt, &os)))) {
            if (isv && cmd == V_OPENADAPTER) put32(r + 4, os);   /* after the adapter handle */
            else if (isv && cmd == V_DDIQUERYADAPTERINFO) { memset(r, 0, 8); put32(r, os); n = 8; }   /* short: the guest fails it */
            else {   /* the status where the command's return has it: GETDRIVERSTOREFILE +16, GETREGISTRYKEYS +4 (+0: the count),
                      * DDIGETNODEMETADATA +76 */
                memset(r, 0, n);
                put32(r + (isv && cmd == V_GETDRIVERSTOREFILE ? 16 : isv && cmd == V_GETREGISTRYKEYS ? 4 : isv && cmd == V_DDIGETNODEMETADATA ? 76 : 0), os);
            }
            snprintf(wb, sizeof wb, "NTSTATUS 0x%08X set over the control port (%u bytes)", (unsigned)os, (unsigned)n);
            what = wb;
        }
    }
    {   /* gpup set REPLY_LEN_<command>: the completion cut or zero-filled to that many bytes */
        char k[40];
        uint32_t len;
        snprintf(k, sizeof k, "VSLOP_GPUP_REPLY_LEN_%u", (unsigned)cmd);
        if (known && env_u32(k, 0, &len) && len >= 4 && len <= GPV_QAI_MAX) {
            if (len > n) memset(r + n, 0, len - n);
            n = len;
        }
    }
    int ok = vmbus_send(ch, VMB_PKT_COMP, 0, p->trans_id, r, n) == 0;
    if (ok) g->replies++;
    if (show) vlog(LOG_NOTE, "gpup: %s #%llu -> completion trans 0x%llX: %s (%u bytes)%s", g->name, (unsigned long long)g->n,
                   (unsigned long long)p->trans_id, what, (unsigned)n, ok ? "" : ": not sent (ring full or channel stopped)");
}

/* The vGPU commands phase 1c decodes: one more line of their fields. */
static void decode(const Gpv *g, uint32_t cmd, const uint8_t *c, uint32_t after)
{
    const uint8_t *a = c + CMD_HDR;
    (void)g;
    if (cmd == CMD_ISFEATUREENABLED_GLOBAL && after >= 4) vlog(LOG_NOTE, "gpup: ISFEATUREENABLED_GLOBAL: feature id %u", (unsigned)le32(a));
    if (cmd >= 1000) return;
    if (cmd == V_OPENADAPTER && after >= 16)
        vlog(LOG_NOTE, "gpup: vgpu OPENADAPTER: interface version %u, last compatible %u, guest adapter LUID %08X:%08X",
             (unsigned)le32(a), (unsigned)le32(a + 4), (unsigned)le32(a + 12), (unsigned)le32(a + 8));
    else if (cmd == V_CLOSEADAPTER && after >= 4)
        vlog(LOG_NOTE, "gpup: vgpu CLOSEADAPTER: host adapter 0x%X", (unsigned)le32(a));
    else if (cmd == V_QUERYADAPTERINFO && after >= 8)
        vlog(LOG_NOTE, "gpup: vgpu QUERYADAPTERINFO: query type %u (KMTQUERYADAPTERINFOTYPE), private data %u bytes",
             (unsigned)le32(a), (unsigned)le32(a + 4));
    else if (cmd == V_ISFEATUREENABLED && after >= 4)
        vlog(LOG_NOTE, "gpup: vgpu ISFEATUREENABLED: feature id %u", (unsigned)le32(a));
    else if (cmd == V_LOGEVENT && after >= 4) {
        /* no layout in dxgvmbus.h: every u32 word (256 bytes at most), 16 a
         * line; an NTSTATUS-looking word (0xC.......) named as such. Word 1
         * grew from 2 (OPENADAPTER refused, test40) to 5 (after
         * GETINTERNALADAPTERINFO, test42): read as the step vrd failed at */
        uint32_t len = after < 256 ? after & ~3u : 256;
        for (uint32_t line = 0; line < len; line += 64) {
            char t[16 * 34 + 8];
            size_t at = 0;
            t[0] = 0;
            for (uint32_t i = line; i < len && i < line + 64; i += 4) {
                uint32_t w = le32(a + i);
                at += (size_t)snprintf(t + at, sizeof t - at, "%s0x%X%s", i > line ? " " : "", (unsigned)w,
                                       (w & 0xC0000000u) == 0xC0000000u ? (w == 0xC0000001u ? "=STATUS_UNSUCCESSFUL" : "=NTSTATUS error") : "");
            }
            if (!line) vlog(LOG_NOTE, "gpup: vgpu LOGEVENT (%u bytes): stage %u?, words %s%s", (unsigned)after,
                            after >= 8 ? (unsigned)le32(a + 4) : 0u, t, len < after ? " (more not shown)" : "");
            else vlog(LOG_NOTE, "gpup: vgpu LOGEVENT words %u-: %s", (unsigned)(line / 4), t);
        }
    }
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
        if (wants) reply(ch, g, p, 0, 0, show, p->data, 0);
        return;
    }
    const uint8_t *c = p->data + base;
    uint64_t id = le64(c);
    uint32_t proc = le32(c + 8), word = le32(c + 12), cmd = le32(c + 16);
    const char *name = cmd_name(g, cmd);
    int known = strcmp(name, "unknown") != 0;
    count_cmd(g, cmd);
    uint32_t after = p->len > base + CMD_HDR ? p->len - base - CMD_HDR : 0;
    if (cmd == CMD_SETIOSPACEREGION && !g->vgpu && after >= 16) {   /* the window for the IoSpace pages (whether logged or not) */
        uint64_t nb = le64(c + CMD_HDR), nl = le64(c + CMD_HDR + 8);
        if (!gpv_ios_used && !gpv_nrng) { iospace_base = nb; iospace_len = nl; }
        else vlog(LOG_NOTE, "gpup: SETIOSPACEREGION while %u IoSpace page(s) and %u range(s) are mapped: the window kept", gpv_ios_used, gpv_nrng);
        if (!ios_window_ok(nb, nl)) vlog(LOG_NOTE, "gpup: SETIOSPACEREGION 0x%llX+0x%llX: not a usable window (RAM ends at 0x%llX): no IoSpace pages",
                                         (unsigned long long)nb, (unsigned long long)nl, (unsigned long long)(RAM_HIGH_BASE + ram_high));
    }
    if (show) {
        char hx[3 * GPV_HEX + 16], extra[96];
        hex(c + CMD_HDR, after < GPV_HEX ? after : GPV_HEX, hx, sizeof hx);
        extra[0] = 0;
        if (cmd == CMD_SETIOSPACEREGION && after >= 16) {
            snprintf(extra, sizeof extra, " start 0x%llX length 0x%llX", (unsigned long long)le64(c + CMD_HDR),
                     (unsigned long long)le64(c + CMD_HDR + 8));
            if (after >= 20) snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " shared page gpadl 0x%X",
                                      (unsigned)le32(c + CMD_HDR + 16));
        }
        const char *lw = !base ? "" : luid == vgpu_luid() ? " (the vGPU LUID)" : luid == host_luid() ? " (the host adapter LUID)" : " (neither LUID)";
        vlog(LOG_NOTE, "gpup: %s #%llu in-band %u bytes, trans 0x%llX%s: %s%08X:%08X%s %s (%u), channel type %u%s, "
             "process 0x%X, id %llu;%s data[%u]: %s", g->name, (unsigned long long)g->n, (unsigned)p->len,
             (unsigned long long)p->trans_id, wants ? " (completion asked)" : "", base ? "ext LUID " : "no ext header, ",
             (unsigned)(luid >> 32), (unsigned)luid, lw, name, (unsigned)cmd, (unsigned)(g->vgpu ? word & 0xFF : word),
             g->vgpu && ((word >> 8) & 1) ? " async" : "", (unsigned)proc, (unsigned long long)id, extra, (unsigned)after, hx);
    }
    if (show) decode(g, cmd, c, after);
    if (cmd == CMD_DESTROYSYNCOBJECT) destroy_sync(proc, c + CMD_HDR, after, show);
    if (!wants && cmd == V_FREEGPUVA) {   /* sent without a completion */
        char wb[200];
        uint32_t fs2 = free_va(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (NTSTATUS 0x%08X not sent)", wb, (unsigned)fs2);
    }
    if (!wants && cmd == V_DESTROYALLOCATION) {   /* the guest sends it without a completion */
        char wb[160];
        uint32_t ds = destroy_alloc(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (NTSTATUS 0x%08X not sent)", wb, (unsigned)ds);
    }
    if (!wants && cmd == V_DESTROYPAGINGQUEUE) {   /* sent without a completion */
        char wb[160];
        uint32_t ds = destroy_pq(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (NTSTATUS 0x%08X not sent)", wb, (unsigned)ds);
    }
    if (!wants && cmd == V_DESTROYCONTEXT) {   /* sent without a completion (on either channel) */
        char wb[160];
        uint32_t ds = destroy_context(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (NTSTATUS 0x%08X not sent)", wb, (unsigned)ds);
    }
    if (!wants && cmd == V_SUBMITCOMMAND) {   /* async: no completion */
        char wb[288];
        uint32_t ss2 = submit_cmd(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (async, NTSTATUS 0x%08X not sent)", wb, (unsigned)ss2);
    }
    if (!wants && cmd == V_WAITFROMGPU) {
        char wb[200];
        uint32_t ws = wait_gpu(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (async, NTSTATUS 0x%08X not sent)", wb, (unsigned)ws);
    }
    if (!wants && cmd == V_UNLOCK2) {   /* in case it comes without a completion */
        char wb[160];
        uint32_t us = unlock2(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (NTSTATUS 0x%08X not sent)", wb, (unsigned)us);
    }
    if (!wants && cmd == V_SIGNALSYNCOBJECT) {   /* async (on either channel) */
        char wb[160];
        uint32_t ss = signal_sync(proc, c + CMD_HDR, after, wb, sizeof wb);
        if (show) vlog(LOG_NOTE, "gpup: %s (async, NTSTATUS 0x%08X not sent)", wb, (unsigned)ss);
    }
    if (wants) reply(ch, g, p, cmd, known, show, c, after);
}

static void on_opened(VmbusChan *ch, void *ctx)
{
    Gpv *g = ctx;
    if (g->vgpu) guest_if_version = 0;
    vlog(LOG_NOTE, "gpup: %s channel open (relid %u)", g->name, (unsigned)vmbus_relid(ch));
}

static void on_closed(VmbusChan *ch, void *ctx)
{
    Gpv *g = ctx;
    vlog(LOG_NOTE, "gpup: %s channel closed (relid %u): %llu packet(s), %llu completion(s) sent", g->name,
         (unsigned)vmbus_relid(ch), (unsigned long long)g->n, (unsigned long long)g->replies);
    if (g->vgpu) objects_drop(0, 0, "the vGPU channel closed");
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

/* The vGPU channel's instance GUID: the vGPU LUID in its first 8 bytes,
 * the rest zero, as a real host's (WSL2 dump: {94e6d101-0000-0000-0000-
 * 000000000000} for vGPU LUID 0:1D1E694; config 0xD4 and GIAI's host vGPU
 * LUID the same). Windows' vrd takes the vGPU LUID from it: test49 sent
 * the GUID's LUID in its extension headers until GIAI named another one,
 * then stopped at stage 5. */
static void vgpu_inst(uint8_t out[16])
{
    uint64_t l = vgpu_luid();
    memset(out, 0, 16);
    memcpy(out, &l, 8);
}
static int env_u32(const char *name, int base, uint32_t *v);
static const char *gpv_getenv(const char *name);
static uint16_t gpv_flags;
/* The global channel's instance and flags: the fixed instance, flags 1, or
 * VSLOP_GPUP_GLOBAL_INSTANCE (GUID) and VSLOP_GPUP_GLOBAL_FLAGS (hex). */
static void global_params(uint8_t inst[16], uint16_t *flags)
{
    guid(inst, 0x711dad3au, 0x73ce, 0x468b, 0x90a9ede6906841b2ull);
    const char *e = gpv_getenv("VSLOP_GPUP_GLOBAL_INSTANCE");
    unsigned a0, b0, c0, d0, e0, f0, g0, h0, i0, j0, k0;
    if (e && *e) {
        if (strlen(e) == 36 && sscanf(e, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &a0, &b0, &c0, &d0, &e0, &f0, &g0, &h0, &i0, &j0, &k0) == 11) {
            guid(inst, a0, (uint16_t)b0, (uint16_t)c0,
                 (uint64_t)d0 << 56 | (uint64_t)e0 << 48 | (uint64_t)f0 << 40 | (uint64_t)g0 << 32 |
                 (uint64_t)h0 << 24 | (uint64_t)i0 << 16 | (uint64_t)j0 << 8 | k0);
            vlog(LOG_NOTE, "gpup: VSLOP_GPUP_GLOBAL_INSTANCE: the global channel offered with instance {%08X-...}", a0);
        } else vlog(LOG_WARN, "note: VSLOP_GPUP_GLOBAL_INSTANCE: not a GUID (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx), ignored");
    }
    uint32_t f;
    *flags = gpv_flags;
    if (env_u32("VSLOP_GPUP_GLOBAL_FLAGS", 16, &f) && f <= 0xFFFF) {
        *flags = (uint16_t)f;
        vlog(LOG_NOTE, "gpup: VSLOP_GPUP_GLOBAL_FLAGS: the global channel offered with flags 0x%X", (unsigned)f);
    }
}
static int gpv_direct = 1;   /* the two DXGK channels offered as VMBus devices (VSLOP_DEBUG=gpupnodirect: not) */
static uint16_t gpv_flags = 1;   /* the DXGK offers ask for a device interface (flag 1; test40: vrd opened the vGPU channel
                                  * that way); VSLOP_DEBUG=gpupdevnode: 0, a PnP device each */
static int gpv_global = 1;      /* the global channel offered (VSLOP_DEBUG=gpupnoglobal: not) */
static void replug_poll(uint64_t now);
static void gpv_switches(void);
void gpupv_attach(void)
{
    memset(gpv, 0, sizeof gpv);
    gpv_logged = 0;
    gpv_processes = 0;
    guest_if_version = 0;
    ios_reset();
    iospace_base = iospace_len = 0;
    VmbusDev d;
    memset(&d, 0, sizeof d);
    d.opened = on_opened; d.packet = on_packet; d.closed = on_closed;
    d.chn_flags = gpv_flags;
    /* the global DXGK channel {dde9cbc0-5060-4436-9448-ea1254a5d177}; IoSpace for the guest to set aside */
    gpv[0].name = "global"; gpv[0].vgpu = 0;
    d.name = "gpup-global";
    guid(d.type_guid, 0xdde9cbc0u, 0x5060, 0x4436, 0x9448ea1254a5d177ull);
    /* the instance: the fixed DXGK_PER_VM_VMBUS_CHANNEL_INSTANCE_ID
     * {711DAD3A-73CE-468B-90A9-EDE6906841B2}, as a real host offers it (the
     * WSL2 dump) and a Windows guest's dxgkrnl opens it by (test50's ETW:
     * no such offer -> "Failed to create global VM bus channel", 0xC0000001
     * after an 8 s wait). VSLOP_GPUP_GLOBAL_INSTANCE (GUID) and
     * VSLOP_GPUP_GLOBAL_FLAGS (hex) for experiments. */
    global_params(d.inst_guid, &d.chn_flags);
    {   /* IoSpace: a real host offers 8192 MB on this channel (VSLOP_GPUP_IOSPACE_MB: another size) */
        uint32_t mb = 8192;
        if (env_u32("VSLOP_GPUP_IOSPACE_MB", 0, &mb) && (mb < 64 || mb > 32768)) mb = 8192;
        d.mmio_mb = (uint16_t)mb;
    }
    d.ctx = &gpv[0];
    gpv_global_ch = gpv_direct && gpv_global ? vmbus_add(&d) : NULL;
    if (gpv_direct && gpv_global && !gpv_global_ch) vlog(LOG_WARN, "gpup: no room on the VMBus for the global channel");
    /* one virtual GPU's channel {6e382d18-3336-4f4b-acc4-2b7703d4df4a} */
    gpv[1].name = "vgpu"; gpv[1].vgpu = 1;
    d.chn_flags = gpv_flags;
    d.name = "gpup-vgpu";
    guid(d.type_guid, 0x6e382d18u, 0x3336, 0x4f4b, 0xacc42b7703d4df4aull);
    vgpu_inst(d.inst_guid);
    d.mmio_mb = 0;
    d.ctx = &gpv[1];
    gpv_vgpu_ch = gpv_direct ? vmbus_add(&d) : NULL;
    if (gpv_direct && !gpv_vgpu_ch) vlog(LOG_WARN, "gpup: no room on the VMBus for the vGPU channel");
    /* phase 1b: the VMBus PCI bus with the render function 1414:008E, whose
     * configuration space names the vGPU channel (U1: Windows has no driver
     * for the DXGK channels themselves; test31) */
    vpci_attach(d.inst_guid);
    if (gpv_host.valid) vpci_set_dxgk(d.inst_guid, if_version(), vgpu_luid(), gpv_host.host_caps);
    vmbus_set_poll_hook(replug_poll);
    /* VSLOP_GPUP_DELAY_OFFER=SECONDS: the three channels offered that long
     * after start (and after every guest reboot), =replug: only on gpup
     * replug - so a guest the experiment crashes still boots */
    const char *dl = gpv_getenv("VSLOP_GPUP_DELAY_OFFER");
    uint32_t ds = 0;
    gpv_delay_replug = dl && !strcmp(dl, "replug");
    gpv_delay_s = 0;
    gpv_delay_at = 0;
    if (gpv_delay_replug || (env_u32("VSLOP_GPUP_DELAY_OFFER", 0, &ds) && ds >= 1 && ds <= 3600)) {
        gpv_delay_s = ds;
        vmbus_hide(gpv_global_ch, 1); vmbus_hide(gpv_vgpu_ch, 1); vmbus_hide(vpci_channel(), 1);
        vlog(LOG_NOTE, "gpup: VSLOP_GPUP_DELAY_OFFER: the GPU-PV channels are offered %s", gpv_delay_replug ? "on gpup replug only" : "later");
        if (!gpv_delay_replug) vlog(LOG_NOTE, "gpup: ... %u s after start and after each guest reboot", (unsigned)ds);
    }
    gpv_switches();
}

void gpupv_register(void)
{
    static int seen, on;
    if (!debug_on("gpup", &seen, &on)) return;
    static int nd_seen, nd_on;
    gpv_direct = !debug_on("gpupnodirect", &nd_seen, &nd_on);
    static int dn_seen, dn_on, ng_seen, ng_on;
    gpv_flags = debug_on("gpupdevnode", &dn_seen, &dn_on) ? 0 : 1;
    gpv_global = !debug_on("gpupnoglobal", &ng_seen, &ng_on);
    if (!gpv_flags) vlog(LOG_NOTE, "gpup: VSLOP_DEBUG=gpupdevnode: the DXGK channels offered with flags 0 (a PnP device each), "
                         "not as device interfaces");
    if (!gpv_global) vlog(LOG_NOTE, "gpup: VSLOP_DEBUG=gpupnoglobal: the global DXGK channel not offered");
    if (!gpv_direct) vlog(LOG_NOTE, "gpup: VSLOP_DEBUG=gpupnodirect: the DXGK channels only through the PCI function, not offered themselves");
    gpupv_attach();
}

static int env_u32(const char *name, int base, uint32_t *v)
{
    const char *e = gpv_getenv(name);
    if (!e || !*e) return 0;
    char *end = NULL;
    unsigned long x = strtoul(e, &end, base);
    if (!end || *end) { vlog(LOG_WARN, "note: %s: not a number, ignored", name); return 0; }
    *v = (uint32_t)x;
    return 1;
}
static int env_luid(const char *name, uint32_t *hi, uint32_t *lo)
{
    const char *w = gpv_getenv(name);
    unsigned long h, l;
    if (!w || !*w) return 0;
    if (sscanf(w, "%lx:%lx", &h, &l) != 2) { vlog(LOG_WARN, "note: %s: not HI:LO in hex, ignored", name); return 0; }
    *hi = (uint32_t)h; *lo = (uint32_t)l;
    return 1;
}
static void env_str(const char *name, uint16_t *out, size_t n)
{
    const char *e = gpv_getenv(name);
    if (!e || !*e) return;
    memset(out, 0, n * sizeof *out);
    for (size_t k = 0; k + 1 < n && e[k]; k++) out[k] = (uint16_t)(unsigned char)e[k];
}
void gpupv_env(GpupHost *h, int fake)
{
    uint32_t v, hi, lo;
    if (fake && env_luid("VSLOP_GPUP_ADAPTER", &hi, &lo)) {
        h->valid = 1; h->luid_hi = hi; h->luid_lo = lo;
        env_str("VSLOP_GPUP_NAME", h->desc, 80);
        env_str("VSLOP_GPUP_INSTANCE", h->inst, 260);
        h->ddi_version = 0x11007; h->copy_mode = 1; h->flags = 0x60;   /* as a real host (see vslop.c, whp_gpup_host) */
    }
    if (!h->host_caps) h->host_caps = 1;   /* a real host: map_guest_memory (config 0xDC) */
    if (env_u32("VSLOP_GPUP_KMTTYPE", 16, &v)) h->kmt_type = v;
    if (env_u32("VSLOP_GPUP_DDI", 16, &v)) h->ddi_version = v;
    if (env_u32("VSLOP_GPUP_TYPES", 16, &v)) h->device_types = v;
    if (env_u32("VSLOP_GPUP_COPY", 16, &v)) h->copy_mode = v;
    if (env_u32("VSLOP_GPUP_FLAGS", 16, &v)) h->flags = v;
    if (env_u32("VSLOP_GPUP_IFVER", 0, &v)) h->if_version = v;
    if (env_u32("VSLOP_GPUP_HOSTCAPS", 16, &v)) h->host_caps = v;
    if (env_u32("VSLOP_GPUP_GIAI_PAD", 0, &v)) h->giai_pad = v;
    if (env_luid("VSLOP_GPUP_VGPU_LUID", &hi, &lo)) h->vgpu_luid = (uint64_t)hi << 32 | lo;
    env_str("VSLOP_GPUP_STOREPATH", h->store, 260);
}

void gpupv_set_host(const GpupHost *h)
{
    if (h) gpv_host = *h; else memset(&gpv_host, 0, sizeof gpv_host);
    gpv_nodes = 0;
    gpv_vabits = 0;
    uint8_t g[16];
    vgpu_inst(g);
    vmbus_set_instance(gpv_vgpu_ch, g);
    vpci_set_dxgk(g, if_version(), vgpu_luid(), gpv_host.host_caps);
}

uint64_t gpupv_count(int vgpu) { return gpv[vgpu != 0].n; }
uint64_t gpupv_replies(int vgpu) { return gpv[vgpu != 0].replies; }

/* ------------------------------------------------ the control port (gpup ...) */
/* Values set over the control port (gpup set KEY VALUE): looked up before
 * the environment, applied at the next adapter start (gpup replug). Keys
 * are the VSLOP_GPUP_* names (the prefix may be left out) and ANSWER_N
 * (the NTSTATUS, hex, for command N) and QAI_N (for QUERYADAPTERINFO
 * type N). An empty value removes a key. */
#define GPV_SET_MAX 48
static struct { char key[40], val[80]; } gpv_set[GPV_SET_MAX];
static int gpv_nset;
static const char *set_find(const char *key)
{
    for (int i = 0; i < gpv_nset; i++) if (!strcmp(gpv_set[i].key, key)) return gpv_set[i].val;
    return NULL;
}
static const char *gpv_getenv(const char *name)
{
    const char *v = set_find(name);
    return v ? v : getenv(name);
}
/* ANSWER_N / QAI_N: 1 and the status when set */
static int answer_override(const char *what, uint32_t n, uint32_t *st)
{
    if (!gpv_nset) return 0;
    char k[40];
    snprintf(k, sizeof k, "VSLOP_GPUP_%s_%u", what, (unsigned)n);
    const char *v = set_find(k);
    if (!v) return 0;
    char *end = NULL;
    unsigned long x = strtoul(v, &end, 16);
    if (!end || *end) return 0;
    *st = (uint32_t)x;
    return 1;
}

static void gpv_switches(void)
{
    uint32_t v;
    gpv_refuse_len = env_u32("VSLOP_GPUP_REFUSE_LEN", 0, &v) && v >= 4 && v <= GPV_REPLY_LEN ? v : 8;
    const char *q = gpv_getenv("VSLOP_GPUP_QAI48");
    gpv_qai48 = !(q && !strcmp(q, "off"));
    if (!gpv_qai48 || gpv_refuse_len != 8)
        vlog(LOG_NOTE, "gpup: QUERYREGISTRY %s, refusals %u bytes", gpv_qai48 ? "from the host" : "refused (VSLOP_GPUP_QAI48=off)",
             (unsigned)gpv_refuse_len);
}
static GpupHost gpv_base;   /* the host adapter as found, before the VSLOP_GPUP_* values */
static int gpv_base_fake;
void gpupv_host_init(const GpupHost *base, int fake)
{
    GpupHost h;
    if (base) gpv_base = *base; else memset(&gpv_base, 0, sizeof gpv_base);
    gpv_base_fake = fake;
    h = gpv_base;
    gpv_sub_fused = 0; gpv_sub_cut_ok = 0;
    gpupv_env(&h, fake);
    gpupv_set_host(&h);
    gpv_switches();
}

static int key_ok(const char *k)
{
    static const char *const names[] = { "ADAPTER", "NAME", "INSTANCE", "TYPES", "DDI", "COPY", "FLAGS", "IFVER", "HOSTCAPS",
                                         "GIAI_PAD", "VGPU_LUID", "STOREPATH", "KMTTYPE", "GLOBAL_INSTANCE", "GLOBAL_FLAGS",
                                         "QAI48", "REFUSE_LEN", "DELAY_OFFER", "NODES", "NODEFLAGS", "VABITS", "SYNC", "HOSTSYNC", "DEVICE", "HOSTDEVICE", "CONTEXT", "UMDPRIVATE", "CDD", "IOSPACE", "PAGINGQUEUE", "MONFENCE", "ALLOCATION", "ALLOCPRIVATE", "ESCAPE", "VA", "RESIDENCY", "WAIT", "LOCK", "UMDNAMES", "ESCPID", "ALLOCSIZE", "SUBMIT", "SUBMITPRIV_MAX", "SUBMITLEN_ZERO" };
    if (!strcmp(k, "DDIQAI_LEN") || !strcmp(k, "DDIQAI_STATUS")) return 1;
    if (gpvp_key_ok(k)) return 1;   /* route B's switches (dev_gpupv_present.c) */
    if (!strncmp(k, "ANSWER_", 7) || !strncmp(k, "QAI_", 4) || !strncmp(k, "DDIQAI_", 7) || !strncmp(k, "DDIPATCH_", 9) ||
        !strncmp(k, "REPLY_LEN_", 10) || !strncmp(k, "QAIPATCH_", 9) || !strncmp(k, "ESCFAKE_", 8)) {
        const char *d = strrchr(k, '_') + 1;
        if (!*d || strlen(d) > 5) return 0;
        for (; *d; d++) if (*d < '0' || *d > '9') return 0;
        return 1;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!strcmp(k, names[i])) return 1;
    return 0;
}
int gpupv_ctl_set(const char *key, const char *val, char *msg, size_t n)
{
    char k[40];
    const char *kk = !strncmp(key, "VSLOP_GPUP_", 11) ? key + 11 : key;
    if (strlen(kk) > 24 || !key_ok(kk)) { snprintf(msg, n, "gpup set: unknown key (see gpup get)"); return 0; }
    if (strlen(val) >= sizeof gpv_set[0].val) { snprintf(msg, n, "gpup set: value longer than %u bytes", (unsigned)sizeof gpv_set[0].val - 1); return 0; }
    for (const char *c = val; *c; c++) if (*c < 0x20 || *c > 0x7E) { snprintf(msg, n, "gpup set: printable ASCII only"); return 0; }
    snprintf(k, sizeof k, "VSLOP_GPUP_%s", kk);
    int i = 0;
    while (i < gpv_nset && strcmp(gpv_set[i].key, k)) i++;
    if (!*val) {
        if (i < gpv_nset) { gpv_set[i] = gpv_set[gpv_nset - 1]; gpv_nset--; }
        snprintf(msg, n, "%s removed (applied at the next gpup replug)", k);
        return 1;
    }
    if (i == gpv_nset) {
        if (gpv_nset == GPV_SET_MAX) { snprintf(msg, n, "gpup set: %d keys at most", GPV_SET_MAX); return 0; }
        gpv_nset++;
    }
    snprintf(gpv_set[i].key, sizeof gpv_set[i].key, "%s", k);
    snprintf(gpv_set[i].val, sizeof gpv_set[i].val, "%s", val);
    snprintf(msg, n, "%s=%s (%s)", k, val, !strncmp(kk, "ANSWER_", 7) || !strncmp(kk, "QAI_", 4) || !strncmp(kk, "DDI", 3) || !strncmp(kk, "REPLY_LEN_", 10) ||
                                     !strcmp(kk, "SYNC") || !strcmp(kk, "HOSTSYNC") || !strcmp(kk, "DEVICE") || !strcmp(kk, "HOSTDEVICE") || !strcmp(kk, "CONTEXT") || !strcmp(kk, "UMDPRIVATE") || !strcmp(kk, "CDD") || !strcmp(kk, "IOSPACE") || !strcmp(kk, "PAGINGQUEUE") || !strcmp(kk, "MONFENCE") || !strcmp(kk, "ALLOCATION") || !strcmp(kk, "ALLOCPRIVATE") || !strcmp(kk, "ESCAPE") || !strcmp(kk, "VA") || !strcmp(kk, "RESIDENCY") || !strcmp(kk, "WAIT") || !strcmp(kk, "LOCK") || !strcmp(kk, "UMDNAMES") || !strcmp(kk, "ESCPID") || !strcmp(kk, "ALLOCSIZE") || !strcmp(kk, "SUBMIT") || !strcmp(kk, "SUBMITPRIV_MAX") || !strncmp(kk, "QAIPATCH_", 9) || !strncmp(kk, "ESCFAKE_", 8) || !strcmp(kk, "SUBMITLEN_ZERO") ? "applied at once" : "applied at the next gpup replug");
    if (gpvp_key_ok(kk)) snprintf(msg, n, "%s=%s (applied at once)", k, val);   /* route B's switches */
    vlog(LOG_NOTE, "gpup: control port: %s set (applied at the next replug)", k);
    return 1;
}
size_t gpupv_ctl_get(char *out, size_t n)
{
    size_t at = 0;
#define GP(...) do { if (at < n) { int k_ = snprintf(out + at, n - at, __VA_ARGS__); if (k_ > 0) at += (size_t)k_ < n - at ? (size_t)k_ : n - at - 1; } } while (0)
    GP("host adapter %s %08X:%08X, device types 0x%X, copy mode %u, DDI 0x%X, flags 0x%X, D3DKMT type 0x%X, host D3DKMT %s\n",
       gpv_host.valid ? "" : "(none)", (unsigned)gpv_host.luid_hi, (unsigned)gpv_host.luid_lo, (unsigned)gpv_host.device_types,
       (unsigned)gpv_host.copy_mode, (unsigned)gpv_host.ddi_version, (unsigned)gpv_host.flags, (unsigned)gpv_host.kmt_type,
       gpv_host.qai ? "yes" : "no");
    GP("interface version %u, host caps 0x%X, vGPU LUID %08X:%08X, GIAI pad %u, guest interface version %u\n", (unsigned)if_version(),
       (unsigned)gpv_host.host_caps, (unsigned)(vgpu_luid() >> 32), (unsigned)vgpu_luid(), (unsigned)gpv_host.giai_pad,
       (unsigned)guest_if_version);
    GP("channels: global %s, vgpu %s, vpci %s; replug %s\n", gpv_global_ch ? "offered" : "none", gpv_vgpu_ch ? "offered" : "none",
       vpci_channel() ? "offered" : "none", gpv_replug_phase ? "in progress" : "idle");
    GP("IoSpace window 0x%llX+0x%llX: %s; %u page(s), %u range(s) (0x%llX bytes) mapped\n", (unsigned long long)iospace_base,
       (unsigned long long)iospace_len, ios_window_ok(iospace_base, iospace_len) ? "usable" : "not usable (inside the VMBus MMIO window, above RAM, aligned?)",
       gpv_ios_used, gpv_nrng, (unsigned long long)gpv_rng_bytes);
    GP("set over the control port (%d):\n", gpv_nset);
    for (int i = 0; i < gpv_nset; i++) GP("  %s=%s\n", gpv_set[i].key, gpv_set[i].val);
    GP("keys: ADAPTER NAME INSTANCE TYPES DDI COPY FLAGS IFVER HOSTCAPS GIAI_PAD VGPU_LUID STOREPATH KMTTYPE GLOBAL_INSTANCE "
       "GLOBAL_FLAGS ANSWER_<command> QAI_<type> (NTSTATUS in hex), DDIQAI_<DXGKQAITYPE> (0 refuse, 1 zeros, 2 type 0 only: "
       "the host's UMDRIVERPRIVATE, 3 type 1 only: DRIVERCAPS built, 4 types 13/14/15: built), DDIPATCH_<n> (TYPE:OFFSET:HEXBYTES, "
       "TYPE decimal, OFFSET and bytes hex), NODES NODEFLAGS VABITS (next replug), SYNC=off HOSTSYNC=0 DEVICE=off HOSTDEVICE=0 CONTEXT=off UMDPRIVATE=on CDD=on IOSPACE=off PAGINGQUEUE=off MONFENCE=off ALLOCATION=off ALLOCPRIVATE=off ESCAPE=on VA=off RESIDENCY=off (sync objects refused / not backed on the host, devices refused / not backed, contexts refused; UMDRIVERPRIVATE forwarded to the host driver; CDD's devices taken; no IoSpace pages, paging queues, monitored fences, allocations, allocations with driver data; driver escapes forwarded; no GPU VA map/reserve, no MAKERESIDENT/EVICT); tests only: SUBMITPRIV_MAX=N|zero (submit private data cut to N bytes, or none; SUBMITLEN_ZERO=on: command length 0; stopped once the host reports the device removed), QAIPATCH_<n> (TYPE:OFFSET:HEXBYTES on QUERYADAPTERINFO answers, TYPE decimal), ESCFAKE_<n> (CODE:OFFSET:HEXBYTES, CODE hex: escapes with that code at +16 answered by vslop, not the host)\n");
    GP("route B (dev_gpupv_present.c): STDALLOC=off SYSMEMPAGES=off CDDSYNC=off FLUSHHEAP=off OPENRESOURCE=off SHARE=off BLT=off COPY_BUDGET_MB=N (CDD's standard surfaces, guest pages, CPU-access sync, heap flush, opening shares, sharing, CPU blits refused; copy budget per call)\n");
#undef GP
    return at;
}

/* gpup replug: rescind the vPCI bus, the vGPU and the global channel, wait
 * for the guest to release them (10 s at most), apply the values, offer
 * them again: global and vGPU first (a Windows guest opens the global
 * channel when the PCI function's driver is added), the vPCI bus last. */
static uint64_t gpv_replug_deadline;
static void delay_poll(uint64_t now)
{
    VmbusChan *v = vpci_channel();
    if (gpv_delay_replug || !gpv_delay_s || !vmbus_hidden(v)) { gpv_delay_at = 0; return; }
    if (!gpv_delay_at) { gpv_delay_at = now + (uint64_t)gpv_delay_s * 1000000000u; return; }   /* armed at start and after each reset */
    if (now < gpv_delay_at) return;
    gpv_delay_at = 0;
    int a = vmbus_offer_again(gpv_global_ch), b = vmbus_offer_again(gpv_vgpu_ch), c = vmbus_offer_again(v);
    vlog(LOG_NOTE, "gpup: VSLOP_GPUP_DELAY_OFFER: %u s passed, the GPU-PV channels offered (global %d, vgpu %d, vpci %d)",
         (unsigned)gpv_delay_s, a, b, c);
}
static void replug_poll(uint64_t now)
{
    delay_poll(now);
    gpvp_poll();   /* route B copies left over by their budgets */
    waits_poll();
    if (!gpv_replug_phase) return;
    VmbusChan *chs[3] = { vpci_channel(), gpv_vgpu_ch, gpv_global_ch };
    int all = 1;
    for (int i = 0; i < 3; i++) all &= vmbus_released(chs[i]);
    if (!all && now < gpv_replug_deadline) return;
    if (!all) vlog(LOG_WARN, "gpup: replug: the guest did not release every channel within 10 s (vpci %d, vgpu %d, global %d): offering again anyway",
                   vmbus_released(chs[0]), vmbus_released(chs[1]), vmbus_released(chs[2]));
    gpv_replug_phase = 0;
    gpupv_host_init(&gpv_base, gpv_base_fake);
    if (gpv_global_ch) {
        uint8_t inst[16];
        uint16_t fl;
        global_params(inst, &fl);
        vmbus_set_instance(gpv_global_ch, inst);
        vmbus_set_flags(gpv_global_ch, fl);
    }
    int a = vmbus_offer_again(gpv_global_ch), b = vmbus_offer_again(gpv_vgpu_ch), c = vmbus_offer_again(chs[0]);
    vlog(LOG_NOTE, "gpup: replug: offered again (global %d, vgpu %d, vpci %d)", a, b, c);
}
int gpupv_ctl_replug(char *msg, size_t n)
{
    if (gpv_replug_phase) { snprintf(msg, n, "gpup replug: already in progress"); return 0; }
    if (!vmbus_on()) { snprintf(msg, n, "gpup replug: the VMBus is off"); return 0; }
    int a = vmbus_rescind(vpci_channel()), b = vmbus_rescind(gpv_vgpu_ch), c = vmbus_rescind(gpv_global_ch);
    gpv_replug_phase = 1;
    gpv_replug_deadline = host_ns() + 10000000000ull;
    vlog(LOG_NOTE, "gpup: replug: rescinded (vpci %d, vgpu %d, global %d); waiting for the guest to release them", a, b, c);
    snprintf(msg, n, "replug started: rescinded vpci %d, vgpu %d, global %d (gpup log shows the rest)", a, b, c);
    return 1;
}

/* gpup ctxprobe: the host's legacy D3DKMTCreateContext on the host
 * device behind the guest's last CREATECONTEXTVIRTUAL (else any device
 * with a host device), made and destroyed at once: once without private
 * data, once with the guest's last context private data (the bytes the
 * host driver already took for a virtual context). No submission;
 * nothing reaches the GPU. Shows what it returns (D3DKMT_CREATECONTEXT
 * has no DmaBufferPrivateDataSize field) and the last submissions'
 * private data sizes. */
int gpupv_ctl_ctxprobe(char *msg, size_t n)
{
    if (!gpv_host.valid || !gpv_host.ctx_probe) { snprintf(msg, n, "gpup ctxprobe: no host D3DKMTCreateContext"); return 0; }
    int ds = gpv_last_ctx.dev ? obj_find(gpv_last_ctx.dev, GO_DEVICE) : -1;
    if (ds < 0 || !gpv_obj[ds].host)
        for (unsigned i = 0; i < GPV_OBJ_MAX && (ds < 0 || !gpv_obj[ds].host); i++)
            if (gpv_obj[i].type == GO_DEVICE && gpv_obj[i].host) ds = (int)i;
    if (ds < 0 || !gpv_obj[ds].host) { snprintf(msg, n, "gpup ctxprobe: no guest device with a host device yet"); return 0; }
    uint32_t node = gpv_last_ctx.dev ? gpv_last_ctx.node : 0;
    size_t k = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t pl = pass ? gpv_last_ctx.len : 0;
        if (pass && !pl) { k += (size_t)snprintf(msg + k, k < n ? n - k : 0, "; with private data: none kept"); continue; }
        static uint8_t pb[GPV_CTX_PRIV_MAX];
        memcpy(pb, gpv_last_ctx.priv, pl);   /* the driver may write in it */
        GpupCtxProbe pr;
        int32_t st = gpv_host.ctx_probe(gpv_obj[ds].host, node, pass ? gpv_last_ctx.flags : 0, pass ? gpv_last_ctx.hint : 0, pb, pl, &pr);
        k += (size_t)snprintf(msg + k, k < n ? n - k : 0, "%slegacy context, node %u, %u bytes of private data: NTSTATUS 0x%08X, "
                              "CommandBufferSize %u%s, AllocationListSize %u%s, PatchLocationListSize %u%s", pass ? "; " : "",
                              (unsigned)node, (unsigned)pl, (unsigned)st, (unsigned)pr.cmdbuf_size, pr.cmdbuf ? "" : " (no buffer)",
                              (unsigned)pr.alloc_list_size, pr.alloc_list ? "" : " (no list)", (unsigned)pr.patch_list_size,
                              pr.patch_list ? "" : " (no list)");
    }
    unsigned m = gpv_sub_n < GPV_SUB_LOG ? gpv_sub_n : GPV_SUB_LOG;
    k += (size_t)snprintf(msg + k, k < n ? n - k : 0, "; last %u of %u submission(s):", m, gpv_sub_n);
    for (unsigned i = 0; i < m; i++) {
        unsigned j = (gpv_sub_n - m + i) % GPV_SUB_LOG;
        k += (size_t)snprintf(msg + k, k < n ? n - k : 0, " %u bytes private/0x%X command/0x%08X", (unsigned)gpv_sub_log[j].priv_len,
                              (unsigned)gpv_sub_log[j].length, (unsigned)gpv_sub_log[j].status);
    }
    vlog(LOG_NOTE, "gpup: ctxprobe on host device 0x%X: %s", (unsigned)gpv_obj[ds].host, msg);
    return 1;
}

/* DDIQUERYADAPTERINFO (the host KMD's DxgkDdiQueryAdapterInfo, test54):
 * the modes and defaults are at ddi_qai() below. */
/* DXGK_DRIVERCAPS (the public d3dkmddi.h layout: 160 bytes; the guest
 * asks 592, the rest stays zero) for a GPU-PV render adapter, from the
 * documented fields; the offsets (docs/GPUP_PLAN.md has the table): */
#define DC_HIGHEST_ADDR   0u     /* PHYSICAL_ADDRESS */
#define DC_SCHED          64u    /* DXGK_VIDSCHCAPS */
#define DC_VIDMM          68u    /* DXGK_VIDMMCAPS: bits, then PagingNode */
#define DC_NODES          76u    /* DXGK_GPUENGINETOPOLOGY.NbAsymetricProcessingNodes */
#define DC_PREEMPT        92u    /* D3DKMDT_PREEMPTION_CAPS: graphics, compute granularity */
#define DC_PER_ENGINE_TDR 102u   /* BOOLEAN SupportPerEngineTDR */
#define DC_LEN            160u
#define DC_WDDM_VERSION2  336u   /* a WDDM version the guest caps at 0x3200 (its sender masks 48, 52, 60, 64, 68, 576) */
/* D3DKMT_NODEMETADATA: NodeOrdinalAndAdapterIndex (node | adapter << 16),
 * then DXGK_NODEMETADATA. dxgkrnl takes exactly 78 bytes (its
 * DxgkQueryAdapterInfoImpl, build 26100): test59's 80 failed with
 * 0xC000000D, so 0 nodes were counted. DXGK_NODEMETADATA as the guest's
 * dxgkrnl copies it (74 bytes): +0 DXGK_ENGINE_TYPE, +4 WCHAR[32] name,
 * +68 flags (bits 5..15 set: the guest fails the adapter), +72
 * GpuMmuSupported, +73 IoMmuSupported. */
#define KMTQAI_NODEMETADATA 25u
#define KMT_NM_LEN  78u
#define GPV_NODES_MAX 32u
static uint8_t gpv_nm[GPV_NODES_MAX][NM_LEN];   /* the host's node metadata, gpv_nm_have of them */
static unsigned gpv_nm_have;
static unsigned host_nodes(void)
{
    if (gpv_nodes) return gpv_nodes;
    unsigned n = 0;
    int32_t st = (int32_t)ST_NOT_SUPPORTED;
    gpv_nm_have = 0;
    while (gpv_host.qai && n < GPV_NODES_MAX) {
        uint8_t nm[KMT_NM_LEN];
        memset(nm, 0, sizeof nm);
        put32(nm, n);   /* ordinal n on physical adapter 0 */
        st = gpv_host.qai(KMTQAI_NODEMETADATA, nm, KMT_NM_LEN);
        if (st < 0) break;
        memcpy(gpv_nm[n], nm + 4, NM_LEN);
        n++;
    }
    gpv_nm_have = n;
    uint32_t v;
    if (env_u32("VSLOP_GPUP_NODES", 0, &v) && v >= 1 && v <= GPV_NODES_MAX) {
        vlog(LOG_NOTE, "gpup: host adapter: %u engine node(s) from D3DKMT NODEMETADATA, %u set (VSLOP_GPUP_NODES)", n, (unsigned)v);
        n = v;
    } else if (n) vlog(LOG_NOTE, "gpup: host adapter: %u engine node(s) (D3DKMT NODEMETADATA)", n);
    else vlog(LOG_NOTE, "gpup: host adapter: no D3DKMT NODEMETADATA (NTSTATUS 0x%08X): 1 node (3D)", (unsigned)st);
    gpv_nodes = n ? n : 1;
    return gpv_nodes;
}
/* DDIGETNODEMETADATA's answer for NodeOrdinalAndAdapterIndex na: the
 * host's node (else node 0 a 3D engine, the rest copy engines), the
 * flags cleared (VSLOP_GPUP_NODEFLAGS sets them: bits 0..4 only),
 * GpuMmuSupported 1 (DRIVERCAPS says GpuMmu), IoMmuSupported 0 (the
 * guest wants IoMmu caps for it). */
static uint32_t node_metadata(uint32_t na, uint8_t *o, unsigned *etype)
{
    unsigned node = na & 0xFFFFu, nodes = host_nodes();
    if (na >> 16 || node >= nodes) return ST_INVALID_PARAMETER;
    memset(o, 0, NM_LEN);
    if (node < gpv_nm_have) memcpy(o, gpv_nm[node], NM_LEN);
    else {
        static const char *const nm[2] = { "3D", "Copy" };
        const char *s = nm[node ? 1 : 0];
        put32(o, node ? 6u : 1u);   /* DXGK_ENGINE_TYPE_3D, _COPY */
        for (unsigned i = 0; s[i]; i++) o[4 + 2 * i] = (uint8_t)s[i];
    }
    if (le32(o) > 8) put32(o, 0);   /* DXGK_ENGINE_TYPE_OTHER */
    uint32_t f = 0;
    if (env_u32("VSLOP_GPUP_NODEFLAGS", 16, &f)) f &= 0x1Fu;
    put32(o + NM_FLAGS, f);
    o[NM_GPUMMU] = 1;
    o[NM_IOMMU] = 0;
    *etype = le32(o);
    return ST_SUCCESS;
}
static unsigned drivercaps(uint8_t *d, uint32_t size)
{
    if (size < DC_LEN) return 0;
    unsigned nodes = host_nodes();
    put32(d + DC_HIGHEST_ADDR, 0xFFFFFFFFu); put32(d + DC_HIGHEST_ADDR + 4, 0x0000FFFFu);   /* 48-bit DMA */
    put32(d + DC_SCHED, 0x1Du);          /* MultiEngineAware, PreemptionAware, NoDmaPatching, CancelCommandAware */
    put32(d + DC_VIDMM, 0x460u);         /* VirtualAddressingSupported, GpuMmuSupported, ParavirtualizationSupported */
    put32(d + DC_NODES, nodes);
    put32(d + DC_PREEMPT, 100u); put32(d + DC_PREEMPT + 4, 100u);   /* DMA buffer boundary, both */
    d[DC_PER_ENGINE_TDR] = 1;
    if (size >= DC_WDDM_VERSION2 + 4) {   /* the host driver's WDDM version (D3DKMT DRIVERVERSION 3200 -> 0x3200) */
        uint32_t wv = 3000;
        uint8_t q[4] = { 0 };
        if (gpv_host.qai && gpv_host.qai(13, q, 4) >= 0) memcpy(&wv, q, 4);
        if (wv < 2000 || wv > 3200) wv = 3000;
        put32(d + DC_WDDM_VERSION2, (wv / 1000) << 12 | (wv / 100 % 10) << 8 | (wv / 10 % 10) << 4 | wv % 10);
    }
    return nodes;
}
/* The GPU MMU (DXGKQAITYPE 13 GPUMMUCAPS, 14 PAGETABLELEVELDESC) as the
 * guest checks it (its dxgkrnl's ADAPTER_RENDER::Initialize and
 * dxgmms2's VIDMM_PHYSICAL_ADAPTER::InitializeGpuVaState, build 26100):
 * DXGK_GPUMMUCAPS (24 bytes): +0 flags (bit 7: +12 a nonzero 4 KB
 * multiple), +4 page table update mode 0..2, +8 virtual address bits
 * 13..63 (the same on every physical adapter), +12 (see bit 7), +16
 * page table levels 2..6, +20 legacy behaviours. A level (20 bytes; 16
 * below DDI 0x5012), root first: +0 index bits (the root's 1..VA-13; from
 * 3 levels the sum must be VA - 12), +4 page table segment, +8 paging
 * process page table segment (0: none; at most the segment count), +12
 * page table size (not 0), +16 alignment (a power of two). A real host
 * forwards both to its KMD; a user-mode host has only the VA width
 * (D3DKMT QUERY_GPUMMU_CAPS), the levels are built: 9 index bits each
 * under the root, 4 KB pages and tables. */
#define KMTQAI_QUERY_GPUMMU_CAPS 34u   /* D3DKMT_QUERY_GPUMMU_CAPS: +0 physical adapter index, +4 flags, +8 VA bits (12 bytes) */
static unsigned host_vabits(void)
{
    if (gpv_vabits) return gpv_vabits;
    uint32_t v, b = 48;
    int32_t st = (int32_t)ST_NOT_SUPPORTED;
    uint8_t q[12];
    memset(q, 0, sizeof q);
    if (env_u32("VSLOP_GPUP_VABITS", 0, &v) && v >= 32 && v <= 63) b = v;
    else if (gpv_host.qai && (st = gpv_host.qai(KMTQAI_QUERY_GPUMMU_CAPS, q, sizeof q)) >= 0 && le32(q + 8) >= 32 && le32(q + 8) <= 63)
        b = le32(q + 8);
    vlog(LOG_NOTE, "gpup: GPU virtual address bits %u (host D3DKMT QUERY_GPUMMU_CAPS: NTSTATUS 0x%08X, flags 0x%X, %u bits)",
         (unsigned)b, (unsigned)st, (unsigned)le32(q + 4), (unsigned)le32(q + 8));
    gpv_vabits = b;
    return b;
}
static unsigned mmu_levels(unsigned vab, unsigned bits[6])   /* root first; vab 32..63: 3..6 levels */
{
    unsigned rest = vab - 12, k = 0;
    while (rest > 9 && k < 5) { k++; rest -= 9; }
    bits[0] = rest;
    for (unsigned i = 1; i <= k; i++) bits[i] = 9;
    return k + 1;
}
#define MMU_FLAGS 0u
#define MMU_UPDATE_MODE 4u
#define MMU_VABITS 8u
#define MMU_LEVELS 16u
#define MMU_LEN 24u
#define PTL_BITS 0u
#define PTL_SIZE 12u
#define PTL_ALIGN 16u
/* DXGKQAITYPE 15 PHYSICALADAPTERCAPS (32 bytes, 24 below DDI version 27):
 * +0 USHORT execution nodes, +2 USHORT paging node, +8 handle (a real
 * host zeroes it), +16 flags (+24 a node below the count when bit 5). The
 * guest falls back to DRIVERCAPS's nodes and paging node when refused
 * (the default). */
static uint32_t ddi_built(uint32_t type, const uint8_t *in, uint32_t isz, uint8_t *d, uint32_t size, char *why, size_t whyn)
{
    uint32_t pidx = isz >= 4 ? le32(in) : 0;
    if (type == 13) {
        if (size < MMU_LEN || pidx) { snprintf(why, whyn, "GPUMMUCAPS: output %u, adapter %u refused", (unsigned)size, (unsigned)pidx); return ST_INVALID_PARAMETER; }
        unsigned bits[6], vab = host_vabits(), lv = mmu_levels(vab, bits);
        put32(d + MMU_FLAGS, 0); put32(d + MMU_UPDATE_MODE, 0); put32(d + MMU_VABITS, vab); put32(d + MMU_LEVELS, lv);
        snprintf(why, whyn, "DXGK_GPUMMUCAPS built: %u VA bits, %u levels", vab, lv);
        return ST_SUCCESS;
    }
    if (type == 14) {
        unsigned bits[6], lv = mmu_levels(host_vabits(), bits), level = pidx & 0xFFFFu;
        if (size < 16 || isz < 4 || pidx >> 16 || level >= lv) {
            snprintf(why, whyn, "PAGETABLELEVELDESC: level %u adapter %u (of %u levels), output %u refused", level, (unsigned)(pidx >> 16), lv, (unsigned)size);
            return ST_INVALID_PARAMETER;
        }
        put32(d + PTL_BITS, bits[level]);
        put32(d + PTL_SIZE, 4096);
        if (size >= 20) put32(d + PTL_ALIGN, 4096);
        snprintf(why, whyn, "DXGK_PAGE_TABLE_LEVEL_DESC built: level %u, %u index bits, 4096-byte table", level, bits[level]);
        return ST_SUCCESS;
    }
    if (type == 15) {
        if (size < 24 || pidx) { snprintf(why, whyn, "PHYSICALADAPTERCAPS: output %u, adapter %u refused", (unsigned)size, (unsigned)pidx); return ST_INVALID_PARAMETER; }
        unsigned nodes = host_nodes();
        d[0] = (uint8_t)nodes; d[1] = (uint8_t)(nodes >> 8);
        snprintf(why, whyn, "DXGK_PHYSICALADAPTERCAPS built: %u node(s), paging node 0", nodes);
        return ST_SUCCESS;
    }
    snprintf(why, whyn, "refused (no built answer for type %u)", (unsigned)type);
    return ST_NOT_SUPPORTED;
}
/* Per DXGKQAITYPE, VSLOP_GPUP_DDIQAI_<type>: 0 refuse, 1 zeros, 2 (type 0
 * only) the host's UMDRIVERPRIVATE, 3 (type 1) DXGK_DRIVERCAPS built, 4
 * (13, 14, 15) built. Defaults: 1 -> 3, 13 and 14 -> 4, the rest refused
 * (a real host's dxgkrnl answers only 1, 10, 13, 14, 15, 26, 27 and
 * refuses the others: 39 and 47 as test59's guest asked them).
 * VSLOP_GPUP_DDIPATCH_<n> = TYPE:OFFSET:HEX (TYPE decimal, OFFSET and the
 * bytes hex) patches every answer of that type that is sent. in/isz: the
 * guest's input (14: level, physical adapter; 13, 15: adapter index). */
static uint32_t ddi_qai(uint32_t type, const uint8_t *in, uint32_t isz, uint8_t *d, uint32_t size, char *why, size_t whyn)
{
    if (whyn) why[0] = 0;   /* every path's text, set or empty (review finding 9) */
    char k[40];
    snprintf(k, sizeof k, "VSLOP_GPUP_DDIQAI_%u", (unsigned)type);
    const char *v = gpv_getenv(k);
    int mode = v ? atoi(v) : type == 1 ? 3 : type == 13 || type == 14 ? 4 : 0;
    if (mode == 2 && type == 0) {
        if (!gpv_host.qai) { snprintf(why, whyn, "no host D3DKMT"); return ST_NOT_SUPPORTED; }
        if (size > 4096) { snprintf(why, whyn, "UMDRIVERPRIVATE over 4096 bytes refused"); return ST_NOT_SUPPORTED; }
        memset(d, 0, size);
        memcpy(d, in, isz < size ? isz : size);
        snprintf(why, whyn, "the host's UMDRIVERPRIVATE");
        return (uint32_t)gpv_host.qai(0, d, size);
    }
    if (mode != 1 && !(mode == 3 && type == 1) && !(mode == 4 && (type == 13 || type == 14 || type == 15))) {
        snprintf(why, whyn, "refused (DDIQAI_%u=%d)", (unsigned)type, mode);
        return ST_NOT_SUPPORTED;
    }
    memset(d, 0, size);
    unsigned nodes = 0;
    if (mode == 3) nodes = drivercaps(d, size);
    if (mode == 4) {
        uint32_t st = ddi_built(type, in, isz, d, size, why, whyn);
        if (st != ST_SUCCESS) return st;
    }
    unsigned np = 0;
    for (int i = 0; i < 100; i++) {
        snprintf(k, sizeof k, "VSLOP_GPUP_DDIPATCH_%d", i);
        const char *pv = gpv_getenv(k);
        unsigned pt, off;
        int used = 0;
        if (!pv || sscanf(pv, "%u:%x:%n", &pt, &off, &used) != 2 || !used || pt != type) continue;
        const char *h = pv + used;
        for (; h[0] && h[1] && off < size; h += 2, off++) {
            unsigned b;
            if (sscanf(h, "%2x", &b) != 1) break;
            d[off] = (uint8_t)b;
        }
        np++;
    }
    size_t l = strlen(why);
    if (mode == 3) snprintf(why, whyn, "DXGK_DRIVERCAPS built, %u node(s), %u patch(es)", nodes, np);
    else if (mode == 4 && l + 16 < whyn) snprintf(why + l, whyn - l, ", %u patch(es)", np);
    else if (mode == 1) snprintf(why, whyn, "zeros, %u patch(es)", np);
    return ST_SUCCESS;
}
