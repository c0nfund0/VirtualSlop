/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_vpci.c - the VMBus PCI bus with the GPU-PV render function
 * (dev_vpci.h; docs/GPUP_PLAN.md, phase 1b). Message numbers and layouts
 * are those of Linux's drivers/pci/controller/pci-hyperv.c, the
 * configuration offsets those of drivers/hv/dxgkrnl (facts only: those
 * files are GPL-2.0; this code is vslop's own). Packets arrive as copies
 * (vmbus.h): each field is read once and checked; only numbers reach the
 * log.
 */
#include "dev/dev_vpci.h"
#include "dev/vmbus.h"
#include "dev/dev_ioapic.h"   /* g_ncpu */
#include "core/bus.h"

#define MSG_BASE        0x42490000u
enum {
    M_BUS_RELATIONS = 0x00, M_QUERY_BUS_RELATIONS = 0x01, M_POWER_STATE_CHANGE = 0x04,
    M_QUERY_RESOURCE_REQUIREMENTS = 0x05, M_QUERY_RESOURCE_RESOURCES = 0x06, M_BUS_D0ENTRY = 0x07,
    M_BUS_D0EXIT = 0x08, M_READ_BLOCK = 0x09, M_WRITE_BLOCK = 0x0A, M_EJECT = 0x0B, M_QUERY_STOP = 0x0C,
    M_REENABLE = 0x0D, M_QUERY_STOP_FAILED = 0x0E, M_EJECTION_COMPLETE = 0x0F, M_RESOURCES_ASSIGNED = 0x10,
    M_RESOURCES_RELEASED = 0x11, M_INVALIDATE_BLOCK = 0x12, M_QUERY_PROTOCOL_VERSION = 0x13,
    M_CREATE_INTERRUPT = 0x14, M_DELETE_INTERRUPT = 0x15, M_RESOURCES_ASSIGNED2 = 0x16,
    M_CREATE_INTERRUPT2 = 0x17, M_DELETE_INTERRUPT2 = 0x18, M_BUS_RELATIONS2 = 0x19,
    M_RESOURCES_ASSIGNED3 = 0x1A, M_CREATE_INTERRUPT3 = 0x1B, M_RESET_DEVICE = 0x1C, M_COUNT = 0x1D
};
static const char *const M_NAMES[M_COUNT] = {
    "BUS_RELATIONS", "QUERY_BUS_RELATIONS", "2", "3", "POWER_STATE_CHANGE", "QUERY_RESOURCE_REQUIREMENTS",
    "QUERY_RESOURCE_RESOURCES", "BUS_D0ENTRY", "BUS_D0EXIT", "READ_BLOCK", "WRITE_BLOCK", "EJECT", "QUERY_STOP",
    "REENABLE", "QUERY_STOP_FAILED", "EJECTION_COMPLETE", "RESOURCES_ASSIGNED", "RESOURCES_RELEASED",
    "INVALIDATE_BLOCK", "QUERY_PROTOCOL_VERSION", "CREATE_INTERRUPT_MESSAGE", "DELETE_INTERRUPT_MESSAGE",
    "RESOURCES_ASSIGNED2", "CREATE_INTERRUPT_MESSAGE2", "DELETE_INTERRUPT_MESSAGE2", "BUS_RELATIONS2",
    "RESOURCES_ASSIGNED3", "CREATE_INTERRUPT_MESSAGE3", "RESET_DEVICE"
};

#define ST_SUCCESS          0x00000000u
#define ST_INVALID_PARAM    0xC000000Du
#define ST_NO_SUCH_DEVICE   0xC000000Eu
#define ST_REVISION_MISMATCH 0xC0000059u
#define ST_NOT_SUPPORTED    0xC00000BBu
#define VER_1_1             0x10001u
#define VER_1_3             0x10003u
#define VER_1_4             0x10004u
#define VER_1_5             0x10005u   /* adds RESET_DEVICE (answered); 1.6 (Windows 11 asks it first) is unknown here */
#define VER_REPLY           VER_1_3    /* the version word in the reply: OpenVMM's vpci server (MIT, read
                                        * 2026-12-29) answers 1.3 to every request it accepts below 1.7 */
#define SERIAL              0x5d5b0a1cu   /* the function's serial: the bus instance GUID's first field, as OpenVMM */
#define CFG_WINDOW          0x2000u   /* slot select page, then the configuration page */
#define CFG_PAGE            0x1000u
#define LOG_MAX             20000u
#define FUNC_SLOT           0u        /* device 0, function 0 */

static struct {
    VmbusChan *ch;
    uint32_t version;          /* negotiated; 0 before */
    uint64_t win;              /* the configuration window while in D0, else 0 */
    int mmio_h;                /* its MMIO handle (added once, moved) */
    uint32_t sel;              /* the slot the guest selected */
    uint8_t cfg[256];          /* the function's configuration space (the rest reads 0) */
    uint32_t guest_caps;       /* written at 212; reads there give the LUID */
    int ejecting;
    uint32_t cfg_reads, cfg_writes;   /* through the window, since D0 entry (the first are logged) */
    uint32_t dxgk_reads;              /* of 0xC0..0xFF, counted apart */
    int msi_raised;                   /* the one test MSI after the interface version write */
    uint64_t n, replies;
    uint32_t logged;
    uint64_t last_cfg, last_msg;      /* host_ns() of the last config window access, the last message */
    int stall_told;                   /* the 2 s line for this last_cfg logged */
    uint32_t stall_lines;
} vp = { .mmio_h = -1 };

static int show(void)
{
    if (vp.logged < LOG_MAX) { vp.logged++; return 1; }
    if (vp.logged == LOG_MAX) { vp.logged++; vlog(LOG_NOTE, "vpci: %u lines logged: no more", LOG_MAX); }
    return 0;
}
#define VLOG(...) do { if (show()) vlog(LOG_NOTE, __VA_ARGS__); } while (0)

static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static const char *mname(uint32_t t) { return t >= MSG_BASE && t - MSG_BASE < M_COUNT ? M_NAMES[t - MSG_BASE] : "unknown"; }

/* -------------------------------------------- the function's config space */
/* The capability chain (test37: Windows reads the Status register first
 * and stops at 0): Status has the capability list bit, and below the DXGK
 * fields at 192 sit power management, PCI Express (an endpoint, version 2)
 * and 64-bit MSI. Writable bits are in cfg_wmask; everything else is
 * read-only. */
#define CAP_PM     0x40u   /* ID 01: PMC, PMCSR */
#define CAP_PCIE   0x50u   /* ID 10: 0x3C bytes, version 2 */
#define CAP_MSI    0x90u   /* ID 05: control, address low/high, data (14 bytes) */
static uint8_t cfg_wmask[256];
static void wmask(uint32_t off, uint32_t n, uint32_t bits)
{
    for (uint32_t i = 0; i < n && off + i < sizeof cfg_wmask; i++) cfg_wmask[off + i] = (uint8_t)(bits >> (8 * i));
}
static void cfg_init(const uint8_t vgpu_inst[16])
{
    uint8_t *c = vp.cfg;
    memset(c, 0, sizeof vp.cfg);
    memset(cfg_wmask, 0, sizeof cfg_wmask);
    put16(c + 0x00, VPCI_VENDOR); put16(c + 0x02, VPCI_DEVICE);
    put16(c + 0x06, 0x0010);         /* Status: capability list */
    c[0x08] = 0;                     /* revision */
    c[0x09] = 0; c[0x0A] = 0x02; c[0x0B] = 0x03;   /* 3D controller (0x030200), as a real host's GPU-PV function */
    c[0x0E] = 0x00;                  /* header type 0, one function */
    /* subsystem 0000:0000, as a real host's (WSL2 on Windows 11 24H2) */
    c[0x34] = CAP_PM;                /* capabilities pointer */
    /* c[0x3D] = 0: no INTx pin; MSI only */
    wmask(0x04, 2, 0x0407);          /* command: I/O, memory, bus master, INTx disable */
    wmask(0x0C, 2, 0xFFFF);          /* cache line size, latency timer */
    wmask(0x3C, 1, 0xFF);            /* interrupt line */
    /* power management: version 3, D0 and D3hot; PMCSR power state writable */
    c[CAP_PM] = 0x01; c[CAP_PM + 1] = CAP_PCIE;
    put16(c + CAP_PM + 2, 0x0003);
    put16(c + CAP_PM + 4, 0x0008);   /* PMCSR: no soft reset on D3hot -> D0 */
    wmask(CAP_PM + 4, 2, 0x0003);
    /* PCI Express: version 2, endpoint; 256-byte payload; a x16 link, 8 GT/s, up */
    c[CAP_PCIE] = 0x10; c[CAP_PCIE + 1] = CAP_MSI;
    put16(c + CAP_PCIE + 0x02, 0x0002);              /* PCIe caps: version 2, device type 0 (endpoint) */
    put32(c + CAP_PCIE + 0x04, 0x00008001u);         /* device caps: max payload 256, role-based error reporting */
    put16(c + CAP_PCIE + 0x08, 0x2810);              /* device control: relaxed ordering, 512-byte read requests */
    wmask(CAP_PCIE + 0x08, 2, 0x7FFF);
    put32(c + CAP_PCIE + 0x0C, 0x00000103u | 16u << 4);   /* link caps: 8 GT/s, x16, port 0 */
    put16(c + CAP_PCIE + 0x12, 0x0103 | 16u << 4);   /* link status: 8 GT/s, x16 */
    wmask(CAP_PCIE + 0x10, 2, 0x0FFB);               /* link control */
    put32(c + CAP_PCIE + 0x24, 0x00000010u);         /* device caps 2: completion timeout disable */
    wmask(CAP_PCIE + 0x28, 2, 0x07FF);               /* device control 2 */
    put32(c + CAP_PCIE + 0x2C, 0x0000000Eu);         /* link caps 2: 2.5, 5, 8 GT/s */
    wmask(CAP_PCIE + 0x30, 2, 0x0FFF);               /* link control 2 */
    /* MSI, 64-bit, one vector (multiple message capable 0); enable and multiple message enable writable */
    c[CAP_MSI] = 0x05; c[CAP_MSI + 1] = 0x00;
    put16(c + CAP_MSI + 2, 0x0080);
    wmask(CAP_MSI + 2, 2, 0x0071);
    wmask(CAP_MSI + 4, 4, 0xFFFFFFFCu);   /* address low, dword aligned */
    wmask(CAP_MSI + 8, 4, 0xFFFFFFFFu);   /* address high */
    wmask(CAP_MSI + 12, 2, 0xFFFF);       /* data */
    /* Linux's dxgkrnl, 192..223 */
    memcpy(c + 192, vgpu_inst, 16);  /* DXGK_VMBUS_CHANNEL_ID_OFFSET */
    put32(c + 208, VPCI_DXGK_VERSION);   /* DXGK_VMBUS_VERSION_OFFSET (the guest writes its own back) */
    wmask(208, 4, 0xFFFFFFFFu);
    put64(c + 212, VPCI_VGPU_LUID);  /* DXGK_VMBUS_VGPU_LUID_OFFSET: the vGPU's LUID (= GETINTERNALADAPTERINFO's host vGPU LUID) */
    put32(c + 220, 1);               /* DXGK_VMBUS_HOSTCAPS_OFFSET: map_guest_memory, as a real host */
    vp.guest_caps = 0;
}
/* Any size at any offset: byte by byte, so a 2-byte read at 6 is Status. */
static uint64_t cfg_rd(uint32_t off, int sz)
{
    uint64_t v = 0;
    for (int i = 0; i < sz; i++) {
        uint32_t o = off + (uint32_t)i;
        v |= (uint64_t)(o < sizeof vp.cfg ? vp.cfg[o] : 0) << (8 * i);
    }
    return v;
}
/* Writes merge into what is there, bit by bit through cfg_wmask; 212..215
 * keep the LUID for reads and take the guest's capabilities. */
static void cfg_wr(uint32_t off, int sz, uint64_t v)
{
    for (int i = 0; i < sz; i++) {
        uint32_t o = off + (uint32_t)i;
        uint8_t b = (uint8_t)(v >> (8 * i));
        if (o >= 212 && o < 216) vp.guest_caps = (vp.guest_caps & ~(0xFFu << (8 * (o - 212)))) | (uint32_t)b << (8 * (o - 212));
        else if (o < sizeof vp.cfg) vp.cfg[o] = (uint8_t)((vp.cfg[o] & ~cfg_wmask[o]) | (b & cfg_wmask[o]));
    }
}

/* The configuration window: a 32-bit slot select at +0, the selected
 * function's configuration space at +4 KB. Any other slot reads all ones. */
#define CFG_LOG 1024u   /* configuration accesses logged after each D0 entry */
static uint64_t win_rd_(uint64_t a, int sz)
{
    uint64_t off = a - vp.win;
    if (!vp.win || off >= CFG_WINDOW || (sz != 1 && sz != 2 && sz != 4)) return ~0ull;
    if (off < CFG_PAGE) return off == 0 && sz == 4 ? vp.sel : 0;
    off -= CFG_PAGE;
    if (vp.sel != FUNC_SLOT || off + (uint64_t)sz > CFG_PAGE) return sz == 4 ? 0xFFFFFFFFull : sz == 2 ? 0xFFFFull : 0xFFull;
    return cfg_rd((uint32_t)off, sz);
}
static uint64_t win_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    vp.last_cfg = host_ns();
    vp.stall_told = 0;
    uint64_t v = win_rd_(a, sz);
    uint64_t off = a - vp.win;
    if (off >= CFG_PAGE + 0xC0 && off < CFG_PAGE + 0x100) {   /* the DXGK fields: logged apart from the cap */
        if (++vp.dxgk_reads <= CFG_LOG)
            VLOG("vpci: config read of the DXGK area +0x%llX (%d bytes): 0x%llX (%s)", (unsigned long long)(off - CFG_PAGE), sz,
                 (unsigned long long)v, off - CFG_PAGE < 0xD0 ? "vGPU channel instance" : off - CFG_PAGE < 0xD4 ? "interface version" :
                 off - CFG_PAGE < 0xDC ? "vGPU LUID" : off - CFG_PAGE < 0xE0 ? "host capabilities" : "past the DXGK fields");
        return v;
    }
    if (++vp.cfg_reads <= CFG_LOG)
        VLOG("vpci: config window read +0x%llX (%d bytes), slot %u: 0x%llX%s", (unsigned long long)(a - vp.win), sz,
             (unsigned)vp.sel, (unsigned long long)v, vp.cfg_reads == CFG_LOG ? " (no more reads logged)" : "");
    return v;
}
static void win_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    vp.last_cfg = host_ns();
    vp.stall_told = 0;
    uint64_t off = a - vp.win;
    if (++vp.cfg_writes <= CFG_LOG)
        VLOG("vpci: config window write +0x%llX (%d bytes) = 0x%llX%s", (unsigned long long)off, sz, (unsigned long long)v,
             vp.cfg_writes == CFG_LOG ? " (no more writes logged)" : "");
    if (!vp.win || off >= CFG_WINDOW || (sz != 1 && sz != 2 && sz != 4)) return;
    if (off < CFG_PAGE) { if (off == 0 && sz == 4) vp.sel = (uint32_t)v; return; }
    off -= CFG_PAGE;
    if (vp.sel == FUNC_SLOT && off + (uint64_t)sz <= CFG_PAGE) {
        if (off >= 208 && off < 216)
            VLOG("vpci: config write 0x%X (%d bytes) = 0x%llX%s", (unsigned)off, sz, (unsigned long long)v,
                 off < 212 ? ": DXGK interface version" : ": DXGK guest capabilities");
        int msi_was = vp.cfg[CAP_MSI + 2] & 1;
        cfg_wr((uint32_t)off, sz, v);
        int msi_now = vp.cfg[CAP_MSI + 2] & 1;
        if (msi_was != msi_now)
            VLOG("vpci: MSI %s: address 0x%08X%08X, data 0x%04X", msi_now ? "enabled" : "disabled",
                 (unsigned)le32(vp.cfg + CAP_MSI + 8), (unsigned)le32(vp.cfg + CAP_MSI + 4), (unsigned)(vp.cfg[CAP_MSI + 12] | vp.cfg[CAP_MSI + 13] << 8));
        /* test38: after writing the interface version vrd gave up without
         * opening a channel. Does it wait for an interrupt? One MSI, once per
         * D0 entry, when the version is written with MSI on */
        if (off <= 208 && off + (uint64_t)sz > 208 && msi_now && !vp.msi_raised) {
            uint64_t addr = (uint64_t)le32(vp.cfg + CAP_MSI + 8) << 32 | le32(vp.cfg + CAP_MSI + 4);
            uint32_t data = (uint32_t)(vp.cfg[CAP_MSI + 12] | vp.cfg[CAP_MSI + 13] << 8);
            vp.msi_raised = 1;
            if ((addr & 0xFFF00000u) == 0xFEE00000u && (addr >> 32) == 0) {
                VLOG("vpci: MSI raised once after the interface version write (address 0x%llX, data 0x%X): does vrd wait for one?",
                     (unsigned long long)addr, (unsigned)data);
                hv_msi(addr, data);
            } else VLOG("vpci: MSI address 0x%llX is not the local APICs': not raised", (unsigned long long)addr);
        }
    }
}
static void win_set(uint64_t base)
{
    vp.win = base;
    vp.sel = 0;
    vp.cfg_reads = vp.cfg_writes = vp.dxgk_reads = 0;
    vp.msi_raised = 0;
    if (vp.mmio_h >= 0) {
        if (base) bus_move_mmio(vp.mmio_h, base, base + CFG_WINDOW - 1);
        else bus_move_mmio(vp.mmio_h, 1, 0);
    }
}

/* ---------------------------------------------------------- the messages */
static void complete(const VmbusPkt *p, const uint8_t *r, uint32_t n)
{
    if (!(p->flags & VMB_PKT_FLAG_COMPLETION)) return;
    if (vmbus_send(vp.ch, VMB_PKT_COMP, 0, p->trans_id, r, n) == 0) {
        vp.replies++;
        VLOG("vpci: -> completion trans 0x%llX: status 0x%X, %u bytes", (unsigned long long)p->trans_id, (unsigned)le32(r), (unsigned)n);
    } else VLOG("vpci: completion trans 0x%llX not sent (ring full or channel stopped)", (unsigned long long)p->trans_id);
}
static void status(const VmbusPkt *p, uint32_t st)
{
    uint8_t r[4];
    put32(r, st);
    complete(p, r, sizeof r);
}

/* BUS_RELATIONS(2): the one function, 20 (28) bytes after the count. */
static void send_relations(void)
{
    uint8_t m[8 + 28];
    memset(m, 0, sizeof m);
    int two = vp.version >= VER_1_3;   /* the longer description (NUMA node) from 1.3 */
    put32(m, MSG_BASE + (two ? M_BUS_RELATIONS2 : M_BUS_RELATIONS));
    put32(m + 4, 1);
    uint8_t *f = m + 8;
    put16(f, VPCI_VENDOR); put16(f + 2, VPCI_DEVICE);
    f[4] = vp.cfg[0x08]; f[5] = vp.cfg[0x09]; f[6] = vp.cfg[0x0A]; f[7] = vp.cfg[0x0B];
    put32(f + 8, 0);   /* subsystem: 0000:0000, as in the configuration space */
    put32(f + 12, FUNC_SLOT);
    put32(f + 16, SERIAL);
    /* f + 20: flags 0, virtual NUMA node 0 */
    uint32_t n = two ? 8 + 28 : 8 + 20;
    int ok = vmbus_send(vp.ch, VMB_PKT_INBAND, 0, 0, m, n) == 0;
    if (ok) vmbus_kick(vp.ch);   /* unasked for: signal even if the guest is still reading */
    VLOG("vpci: -> %s: 1 function, %04X:%04X class %02X%02X%02X, slot %u%s", two ? "BUS_RELATIONS2" : "BUS_RELATIONS",
         VPCI_VENDOR, VPCI_DEVICE, vp.cfg[0x0B], vp.cfg[0x0A], vp.cfg[0x09], FUNC_SLOT, ok ? "" : ": not sent");
}

void vpci_eject(void)
{
    if (!vp.ch || !vp.version) return;
    uint8_t m[8];
    put32(m, MSG_BASE + M_EJECT);
    put32(m + 4, FUNC_SLOT);
    vp.ejecting = vmbus_send(vp.ch, VMB_PKT_INBAND, 0, 0, m, sizeof m) == 0;
    VLOG("vpci: -> EJECT slot %u%s", FUNC_SLOT, vp.ejecting ? "" : ": not sent");
}

/* CREATE_INTERRUPT_MESSAGE(2/3): an x86 MSI for the vector, aimed at the
 * first CPU asked for. vec, mode, count, cpus and n as the guest gave them. */
static void create_interrupt(const VmbusPkt *p, uint32_t vec, uint32_t mode, uint32_t count, uint32_t cpu, int nk)
{
    uint8_t r[24];
    memset(r, 0, sizeof r);
    uint32_t st = ST_SUCCESS;
    if (vec < 0x10 || vec > 0xFF || count == 0 || count > 32 || cpu >= (uint32_t)g_ncpu || mode > 7) st = ST_INVALID_PARAM;
    put32(r, st);
    /* r + 4 reserved; tran_int_desc at +8: u16 reserved, u16 count, u32 data, u64 address */
    if (st == ST_SUCCESS) {
        put16(r + 10, (uint16_t)count);
        put32(r + 12, vec);
        put64(r + 16, 0xFEE00000ull | (uint64_t)cpu << 12);
    }
    VLOG("vpci: <- CREATE_INTERRUPT_MESSAGE%s vector 0x%X, mode %u, %u vector(s), CPU %u -> %s",
         nk == 1 ? "" : nk == 2 ? "2" : "3", (unsigned)vec, (unsigned)mode, (unsigned)count, (unsigned)cpu,
         st == ST_SUCCESS ? "MSI address 0xFEE..., data = vector" : "STATUS_INVALID_PARAMETER");
    complete(p, r, sizeof r);
}

/* RESOURCES_ASSIGNED(2/3): u32 type, slot, six 20-byte memory resources,
 * u32 MSI count, u32 reserved (136 bytes), then the MSI resources (16, 72
 * or 80 bytes each). The answer (OpenVMM's DeviceTranslateReply): status,
 * slot, the memory resources, the count, reserved, and each MSI resource
 * remapped - u16 reserved, u16 count, u32 data, u64 address - in an
 * element of the same size. */
#define ASSIGN_FIXED  136u
#define ASSIGN_MSIS   32u
static void resources_assigned(const VmbusPkt *p, uint32_t k, uint32_t slot, int child)
{
    static uint8_t r[ASSIGN_FIXED + ASSIGN_MSIS * 80];
    const uint8_t *d = p->data;
    uint32_t len = p->len;
    uint32_t el = k == M_RESOURCES_ASSIGNED3 ? 80u : k == M_RESOURCES_ASSIGNED2 ? 72u : 16u;
    uint32_t msis = len >= ASSIGN_FIXED ? le32(d + 128) : 0;
    uint32_t st = child && slot == FUNC_SLOT && len >= ASSIGN_FIXED ? ST_SUCCESS : ST_NO_SUCH_DEVICE;
    if (st == ST_SUCCESS && (msis > ASSIGN_MSIS || (uint64_t)msis * el > len - ASSIGN_FIXED)) st = ST_INVALID_PARAM;
    memset(r, 0, sizeof r);
    put32(r, st);
    uint32_t n = 4;
    if (st == ST_SUCCESS) {
        put32(r + 4, slot);
        memcpy(r + 8, d + 8, 120);
        put32(r + 128, msis);
        for (uint32_t i = 0; i < msis; i++) {
            const uint8_t *m = d + ASSIGN_FIXED + i * el;
            uint8_t *o = r + ASSIGN_FIXED + i * el;
            uint32_t vec, count, cpu = 0;
            if (el == 16) {       /* u8 vector, u8 mode, u16 count, u32 reserved, u64 processor mask */
                uint64_t mask = le64(m + 8);
                vec = m[0]; count = (uint32_t)(m[2] | m[3] << 8);
                while (cpu < 63 && !(mask >> cpu & 1)) cpu++;
            } else if (el == 72) { /* u8 vector, u8 mode, u16 count, u16 processors, u16 array[32] */
                vec = m[0]; count = (uint32_t)(m[2] | m[3] << 8); cpu = (uint32_t)(m[6] | m[7] << 8);
            } else {               /* u32 vector, u8 mode, u8 reserved, u16 count, u16 processors, u16 array[32] */
                vec = le32(m); count = (uint32_t)(m[6] | m[7] << 8); cpu = (uint32_t)(m[10] | m[11] << 8);
            }
            if (cpu >= (uint32_t)g_ncpu) cpu = 0;
            put16(o + 2, (uint16_t)(count > 32 ? 32 : count));
            put32(o + 4, vec & 0xFF);
            put64(o + 8, 0xFEE00000ull | (uint64_t)cpu << 12);
        }
        n = ASSIGN_FIXED + msis * el;
    }
    VLOG("vpci: slot %u resources assigned (%s, %u MSI resource(s) of %u bytes): %s", (unsigned)slot, mname(p->len >= 4 ? le32(d) : 0),
         (unsigned)msis, (unsigned)el, st == ST_SUCCESS ? "taken, remapped" : st == ST_INVALID_PARAM ? "too many MSI resources" : "no such function");
    complete(p, r, n);
}

static void on_packet(VmbusChan *ch, void *ctx, const VmbusPkt *p)
{
    (void)ch; (void)ctx;
    vp.n++;
    vp.last_msg = host_ns();
    if (p->type != VMB_PKT_INBAND) { VLOG("vpci: packet type %u (%u bytes): ignored", (unsigned)p->type, (unsigned)p->len); return; }
    if (p->len < 4) { VLOG("vpci: packet of %u bytes: dropped", (unsigned)p->len); return; }
    const uint8_t *d = p->data;
    uint32_t t = le32(d), len = p->len;
    uint32_t k = t - MSG_BASE;
    int child = len >= 8;
    uint32_t slot = child ? le32(d + 4) : ~0u;
    VLOG("vpci: <- %s (0x%X), %u bytes, trans 0x%llX%s", mname(t), (unsigned)t, (unsigned)len,
         (unsigned long long)p->trans_id, (p->flags & VMB_PKT_FLAG_COMPLETION) ? " (completion asked)" : "");
    if (t < MSG_BASE || k >= M_COUNT) { status(p, ST_NOT_SUPPORTED); return; }
    if (k != M_QUERY_PROTOCOL_VERSION && !vp.version) {
        VLOG("vpci: %s before QUERY_PROTOCOL_VERSION: refused", mname(t));
        status(p, ST_INVALID_PARAM);
        return;
    }
    switch (k) {
    case M_QUERY_PROTOCOL_VERSION: {
        uint32_t v = len >= 8 ? le32(d + 4) : 0;
        int ok = v >= VER_1_1 && v <= VER_1_5;
        if (ok) vp.version = v;
        VLOG("vpci: protocol %u.%u: %s", (unsigned)(v >> 16), (unsigned)(v & 0xFFFF), ok ? "accepted" : "STATUS_REVISION_MISMATCH");
        uint8_t r[8];   /* status, then a protocol version word */
        put32(r, ok ? ST_SUCCESS : ST_REVISION_MISMATCH);
        put32(r + 4, VER_REPLY);
        complete(p, r, sizeof r);
        break;
    }
    case M_BUS_D0ENTRY: {   /* u32 type, u32 reserved, u64 the configuration window */
        uint64_t base = len >= 16 ? le64(d + 8) : 0, wb = 0, ws = 0;
        int ok = len >= 16 && vmbus_mmio_window(&wb, &ws) && !(base & 0xFFF) && base >= wb && base - wb <= ws - CFG_WINDOW;
        VLOG("vpci: D0 entry: configuration window at 0x%llX%s", (unsigned long long)base,
             ok ? "" : ": outside the VMBus MMIO window, not page aligned or short: refused");
        if (ok) win_set(base);
        /* Windows' wvpci does not ask for the relations (test34/35): the
         * relations go first, then the completion, as OpenVMM's server does */
        if (ok) send_relations();
        status(p, ok ? ST_SUCCESS : ST_INVALID_PARAM);
        /* test36: the guest read the relations and made no child. Once more
         * after the completion, as an arrival in D0 (a bus driver compares
         * relations with the ones it has: a repeat changes nothing) */
        if (ok) { VLOG("vpci: relations again, after the D0 completion"); send_relations(); }
        break;
    }
    case M_BUS_D0EXIT:
        VLOG("vpci: D0 exit: configuration window removed");
        win_set(0);
        status(p, ST_SUCCESS);
        break;
    case M_QUERY_BUS_RELATIONS:
        send_relations();
        status(p, ST_SUCCESS);   /* only if asked: Linux does not */
        break;
    case M_QUERY_RESOURCE_REQUIREMENTS: {   /* status, then the six BARs' size masks: none */
        uint8_t r[4 + 24];
        memset(r, 0, sizeof r);
        uint32_t st = child && slot == FUNC_SLOT ? ST_SUCCESS : ST_NO_SUCH_DEVICE;
        put32(r, st);
        VLOG("vpci: slot %u resource requirements: %s", (unsigned)slot, st == ST_SUCCESS ? "no BARs" : "no such function");
        complete(p, r, sizeof r);
        break;
    }
    case M_QUERY_RESOURCE_RESOURCES:
        /* GET_RESOURCES: refused. test38 refused it and Windows went on to
         * RESOURCES_ASSIGNED3; test39 answered it with OpenVMM's partial
         * resource list (status, version 1, revision 1, count 6, six 20-byte
         * descriptors) and Windows stopped with bug check 0x50 right after */
        VLOG("vpci: slot %u current resources: refused (not supported)", (unsigned)slot);
        status(p, ST_NOT_SUPPORTED);
        break;
    case M_RESOURCES_ASSIGNED: case M_RESOURCES_ASSIGNED2: case M_RESOURCES_ASSIGNED3:
        resources_assigned(p, k, slot, child);
        break;
    case M_RESOURCES_RELEASED:
        VLOG("vpci: slot %u resources released", (unsigned)slot);
        status(p, ST_SUCCESS);
        break;
    case M_POWER_STATE_CHANGE: {   /* wslot, u32 state; answer: status, wslot, resulting state, reserved */
        uint32_t state = len >= 12 ? le32(d + 8) : 0;
        uint8_t r[16];
        memset(r, 0, sizeof r);
        uint32_t st = child && slot == FUNC_SLOT && state <= 5 ? ST_SUCCESS : ST_INVALID_PARAM;
        put32(r, st); put32(r + 4, slot); put32(r + 8, state);
        VLOG("vpci: slot %u power state D%u: %s", (unsigned)slot, (unsigned)state, st == ST_SUCCESS ? "taken" : "refused");
        complete(p, r, sizeof r);
        break;
    }
    case M_CREATE_INTERRUPT:   /* wslot, u8 vector, u8 mode, u16 count, u32 reserved, u64 cpu mask */
        if (len < 24 || slot != FUNC_SLOT) { status(p, ST_INVALID_PARAM); break; }
        {
            uint64_t mask = le64(d + 16);
            uint32_t cpu = 0;
            while (cpu < 64 && !(mask >> cpu & 1)) cpu++;
            create_interrupt(p, d[8], d[9], (uint32_t)(d[10] | d[11] << 8), mask ? cpu : 64, 1);
        }
        break;
    case M_CREATE_INTERRUPT2:   /* wslot, u8 vector, u8 mode, u16 count, u16 ncpu, u16 cpus[32] */
    case M_CREATE_INTERRUPT3: { /* wslot, u32 vector, u8 mode, u8 reserved, u16 count, u16 ncpu, u16 cpus[32] */
        int three = k == M_CREATE_INTERRUPT3;
        uint32_t at = three ? 8 + 8 : 8 + 6;   /* the processor count */
        if (len < at + 4 || slot != FUNC_SLOT) { status(p, ST_INVALID_PARAM); break; }
        uint32_t vec = three ? le32(d + 8) : d[8];
        uint32_t mode = three ? d[12] : d[9];
        uint32_t count = three ? (uint32_t)(d[14] | d[15] << 8) : (uint32_t)(d[10] | d[11] << 8);
        uint32_t ncpu = (uint32_t)(d[at] | d[at + 1] << 8);
        uint32_t cpu = ncpu >= 1 && ncpu <= 32 ? (uint32_t)(d[at + 2] | d[at + 3] << 8) : 64;
        create_interrupt(p, vec, mode, count, cpu, three ? 3 : 2);
        break;
    }
    case M_DELETE_INTERRUPT:
        VLOG("vpci: slot %u interrupt deleted", (unsigned)slot);
        status(p, ST_SUCCESS);
        break;
    case M_RESET_DEVICE:
        VLOG("vpci: slot %u reset", (unsigned)slot);
        if (slot == FUNC_SLOT) { vp.cfg[0x04] = 0; vp.cfg[CAP_MSI + 2] &= (uint8_t)~0x71u; }
        status(p, slot == FUNC_SLOT ? ST_SUCCESS : ST_NO_SUCH_DEVICE);
        break;
    case M_EJECTION_COMPLETE:
        VLOG("vpci: slot %u ejection complete%s", (unsigned)slot, vp.ejecting ? "" : " (not asked)");
        vp.ejecting = 0;
        break;
    case M_READ_BLOCK: {   /* configuration blocks: none; status, then no bytes */
        uint8_t r[4];
        put32(r, ST_NOT_SUPPORTED);
        complete(p, r, sizeof r);
        break;
    }
    default:
        status(p, ST_NOT_SUPPORTED);
        break;
    }
}

static void on_opened(VmbusChan *ch, void *ctx)
{
    (void)ctx;
    vp.version = 0;
    vp.ejecting = 0;
    VLOG("vpci: PCI bus channel open (relid %u)", (unsigned)vmbus_relid(ch));
}
static void on_closed(VmbusChan *ch, void *ctx)
{
    (void)ctx;
    win_set(0);
    vp.version = 0;
    vlog(LOG_NOTE, "vpci: PCI bus channel closed (relid %u): %llu message(s), %llu completion(s)", (unsigned)vmbus_relid(ch),
         (unsigned long long)vp.n, (unsigned long long)vp.replies);
}

/* test39's first run hung after the capability walk with nothing more
 * logged: 2 s after the last config window access with no message since,
 * the channel's ring indices (did the guest write a message vslop never
 * read, or write nothing?). Once per such quiet spell, 20 times at most. */
static void stall_check(VmbusChan *ch, uint64_t now)
{
    if (!vp.last_cfg || vp.stall_told || vp.last_msg > vp.last_cfg || now - vp.last_cfg < 2000000000u) return;
    vp.stall_told = 1;
    if (vp.stall_lines >= 20) return;
    vp.stall_lines++;
    vmbus_log_rings(ch, "no message for 2 s after the last config window access");
}
static void on_tick(VmbusChan *ch, void *ctx, uint64_t now)
{
    (void)ctx;
    stall_check(ch, now);
}

void vpci_attach(const uint8_t vgpu_inst[16])
{
    int h = vp.mmio_h;
    memset(&vp, 0, sizeof vp);
    if (h < 0) h = bus_add_mmio(1, 0, win_rd, win_wr, NULL);   /* once: placed at D0 entry */
    vp.mmio_h = h;
    cfg_init(vgpu_inst);
    VmbusDev d;
    memset(&d, 0, sizeof d);
    d.name = "vpci";
    /* PCI pass-through class {44c4f61d-4444-4400-9d52-802e27ede19f}, wire order */
    static const uint8_t type[16] = { 0x1d, 0xf6, 0xc4, 0x44, 0x44, 0x44, 0x00, 0x44,
                                      0x9d, 0x52, 0x80, 0x2e, 0x27, 0xed, 0xe1, 0x9f };
    /* instance {5d5b0a1c-6f73-4c6f-8a70-76736c6f7033}; bytes 4-5 give Linux its PCI domain */
    static const uint8_t inst[16] = { 0x1c, 0x0a, 0x5b, 0x5d, 0x73, 0x6f, 0x6f, 0x4c,
                                      0x8a, 0x70, 0x76, 0x73, 0x6c, 0x6f, 0x70, 0x33 };
    memcpy(d.type_guid, type, 16);
    memcpy(d.inst_guid, inst, 16);
    d.mmio_mb = 0;   /* no BARs */
    d.opened = on_opened; d.packet = on_packet; d.closed = on_closed; d.tick = on_tick;
    vp.ch = vmbus_add(&d);
    if (!vp.ch) vlog(LOG_WARN, "vpci: no room on the VMBus for the PCI bus channel");
    else vlog(LOG_NOTE, "vpci: offering a VMBus PCI bus with %04X:%04X (GPU-PV render function), "
              "DXGK interface %u, vGPU channel instance in its configuration space", VPCI_VENDOR, VPCI_DEVICE, VPCI_DXGK_VERSION);
}

VmbusChan *vpci_channel(void) { return vp.ch; }
void vpci_set_dxgk(const uint8_t vgpu_inst[16], uint32_t version, uint64_t vgpu_luid, uint32_t host_caps)
{
    memcpy(vp.cfg + 192, vgpu_inst, 16);
    put32(vp.cfg + 208, version);
    put64(vp.cfg + 212, vgpu_luid);
    put32(vp.cfg + 220, host_caps);
    vlog(LOG_NOTE, "vpci: DXGK fields: vGPU channel instance starting %02X%02X%02X%02X-%02X%02X%02X%02X (the host adapter LUID), "
         "interface version %u, vGPU LUID %08X:%08X, host capabilities 0x%X", vgpu_inst[3], vgpu_inst[2], vgpu_inst[1], vgpu_inst[0],
         vgpu_inst[7], vgpu_inst[6], vgpu_inst[5], vgpu_inst[4], (unsigned)version, (unsigned)(vgpu_luid >> 32), (unsigned)vgpu_luid,
         (unsigned)host_caps);
}
uint64_t vpci_cfg64(uint32_t off) { return off + 8 <= sizeof vp.cfg ? le64(vp.cfg + off) : 0; }
uint64_t vpci_count(void) { return vp.n; }
unsigned vpci_stall_lines(uint64_t now) { if (vp.ch) stall_check(vp.ch, now); return vp.stall_lines; }
uint64_t vpci_replies(void) { return vp.replies; }
uint64_t vpci_window(void) { return vp.win; }
