/* SPDX-License-Identifier: GPL-2.0-or-later */
/* dev_tpm.c - see dev_tpm.h. */
#include "dev/dev_tpm.h"
#include "core/bus.h"
#include "bios/bios_disk.h"
#include "dev/dev_virtio_net.h"

#define CRB_CTRL_EXT    0x38
#define CRB_CTRL_CANCEL 0x48
#define CRB_INT_ENABLE  0x50
#define CRB_INT_STS     0x54
#define TPM_PPI_BASE    0xFED45000u    /* the PPI area (fixed in src/dev/tpm_ppi.asl too) */
#define TPM_PPI_SIZE    0x400u

const char *g_tpm_path;     /* -tpm FILE; NULL: no TPM */
int g_tpm;                  /* the device exists (set by tpm_register) */

#ifdef VSLOP_TPM

static uint8_t crb[0x1000];        /* locality 0's page: registers and buffer */
static int tpm_running;            /* TPMLIB_MainInit done */
static uint8_t *tpm_perm;          /* the permanent state, as in the file */
static uint32_t tpm_perm_n;
static unsigned char *tpm_rsp;     /* libtpms' response buffer, reused */
static uint32_t tpm_rsp_cap;
static int tpm_save_failed;        /* the file is behind tpm_perm (a failed write) */
static uint64_t tpm_retry_at;

static uint32_t crb_get(int off) { uint32_t v; memcpy(&v, crb + off, 4); return v; }
static void crb_set(int off, uint32_t v) { memcpy(crb + off, &v, 4); }

/* libtpms' storage callbacks: the permanent state in memory and in the file */
static TPM_RESULT tpm_nv_init(void) { return TPM_SUCCESS; }
static TPM_RESULT tpm_nv_load(unsigned char **data, uint32_t *len, uint32_t tpm, const char *name)
{
    (void)tpm;
    if (strcmp(name, TPM_PERMANENT_ALL_NAME) || !tpm_perm_n) return TPM_RETRY;   /* nothing stored */
    if (TPM_Malloc(data, tpm_perm_n) != TPM_SUCCESS) return TPM_FAIL;
    memcpy(*data, tpm_perm, tpm_perm_n);
    *len = tpm_perm_n;
    return TPM_SUCCESS;
}
static TPM_RESULT tpm_nv_store(const unsigned char *data, uint32_t len, uint32_t tpm, const char *name)
{
    (void)tpm;
    if (strcmp(name, TPM_PERMANENT_ALL_NAME)) return TPM_SUCCESS;   /* volatile state: not kept */
    uint8_t *p = (uint8_t *)malloc(len ? len : 1);
    if (!p) return TPM_FAIL;
    memcpy(p, data, len);
    free(tpm_perm);
    tpm_perm = p; tpm_perm_n = len;
    if (!host_save_file(g_tpm_path, data, len)) {
        /* The state is in tpm_perm, which is what libtpms reads back: the
         * guest's command goes on, and tpm_state_poll() (every 5 s) and
         * tpm_state_save() (at exit) try the file again - a full host
         * drive must not fail the guest's TPM (BitLocker, measured boot). */
        int full = host_io_error() == HOST_IO_FULL;
        if (!tpm_save_failed++)
            fprintf(stderr, "vslop: cannot write the TPM state to %s%s; kept in memory, tried again every 5 s and at exit\n",
                    g_tpm_path, full ? ": host disk full, free space there" : "");
        tpm_retry_at = host_ns() + 5000000000ull;
        return TPM_SUCCESS;
    }
    if (tpm_save_failed) fprintf(stderr, "vslop: the TPM state is saved to %s again\n", g_tpm_path);
    tpm_save_failed = 0;
    return TPM_SUCCESS;
}
static TPM_RESULT tpm_nv_delete(uint32_t tpm, const char *name, TPM_BOOL must_exist)
{
    (void)tpm; (void)name; (void)must_exist;
    return TPM_SUCCESS;
}
static TPM_RESULT tpm_io_init(void) { return TPM_SUCCESS; }
static TPM_RESULT tpm_io_locality(TPM_MODIFIER_INDICATOR *loc, uint32_t tpm) { (void)tpm; *loc = 0; return TPM_SUCCESS; }
static TPM_RESULT tpm_io_pp(TPM_BOOL *pp, uint32_t tpm) { (void)tpm; *pp = 0; return TPM_SUCCESS; }

/* VSLOP_DEBUG=tpm: every command (code, sizes, response code, time) and
 * the interface's register writes, one line each. */
static int tpm_dbg, tpm_seen;
static int tpm_trace(void) { return debug_on("tpm", &tpm_seen, &tpm_dbg); }
static uint32_t tpm_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* Run the command in the buffer; the response replaces it. */
static void tpm_run(void)
{
    uint8_t *buf = crb + CRB_DATA;
    uint32_t len = tpm_be32(buf + 2), cc = tpm_be32(buf + 6);
    uint32_t n = 0;
    uint64_t t0 = host_ns();
    int lib = -1;
    if (len > CRB_DATA_SIZE) len = CRB_DATA_SIZE;
    if (len >= 10 && tpm_running &&
        (lib = (int)TPMLIB_Process(&tpm_rsp, &n, &tpm_rsp_cap, buf, len)) == TPM_SUCCESS && n >= 10 && n <= CRB_DATA_SIZE) {
        memcpy(buf, tpm_rsp, n);
        if (tpm_trace())
            fprintf(stderr, "tpm: cc %08X len %u -> rc %08X len %u, %.1f ms\n", cc, len, tpm_be32(buf + 6), n,
                    (double)(host_ns() - t0) / 1e6);
        return;
    }
    /* no answer from libtpms: TPM_ST_NO_SESSIONS, 10 bytes, TPM_RC_FAILURE */
    if (tpm_trace())
        fprintf(stderr, "tpm: cc %08X len %u -> no answer (running %d, libtpms %d, response %u bytes): TPM_RC_FAILURE\n",
                cc, len, tpm_running, lib, n);
    static const uint8_t fail[10] = { 0x80, 0x01, 0, 0, 0, 10, 0, 0, 0x01, 0x01 };
    memcpy(buf, fail, sizeof fail);
}

static void crb_ctrl_write(int off, uint32_t v)
{
    if (tpm_trace() && off != CRB_CTRL_START)
        fprintf(stderr, "tpm: write %02X = %08X\n", (unsigned)off, v);
    switch (off) {
    case CRB_LOC_CTRL:
        if (v & 1) {                              /* request access: granted at once */
            crb_set(CRB_LOC_STATE, (crb_get(CRB_LOC_STATE) & ~0x1Cu) | 2);   /* locAssigned, locality 0 */
            crb_set(CRB_LOC_STS, 1);
        } else if (v & 2) {                       /* relinquish */
            crb_set(CRB_LOC_STATE, crb_get(CRB_LOC_STATE) & ~2u);
            crb_set(CRB_LOC_STS, 0);
        }
        break;                                    /* seize, reset establishment: locality 0 cannot */
    case CRB_CTRL_REQ:
        if (v & 1) crb_set(CRB_CTRL_STS, crb_get(CRB_CTRL_STS) & ~2u);      /* cmdReady: not idle */
        else if (v & 2) crb_set(CRB_CTRL_STS, crb_get(CRB_CTRL_STS) | 2);   /* goIdle */
        break;
    case CRB_CTRL_START:
        if ((v & 1) && !(crb_get(CRB_CTRL_START) & 1)) {
            crb_set(CRB_CTRL_START, 1);
            crb_set(CRB_CTRL_STS, crb_get(CRB_CTRL_STS) & ~2u);   /* a command implies ready */
            tpm_run();
            crb_set(CRB_CTRL_START, 0);
        }
        break;
    case CRB_CTRL_CANCEL:                         /* commands finish inside START: nothing to cancel */
        crb_set(CRB_CTRL_CANCEL, v & 1);
        break;
    case CRB_INT_ENABLE: crb_set(off, v); break;
    case CRB_INT_STS: crb_set(off, crb_get(off) & ~v); break;   /* write 1 to clear */
    default: break;   /* identification and buffer addresses are fixed */
    }
}

static uint64_t tpm_mmio_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    uint32_t page = (uint32_t)((a - TPM_MMIO_BASE) >> 12), off = (uint32_t)(a - TPM_MMIO_BASE) & 0xFFF;
    uint64_t v = 0;
    for (int i = 0; i < sz && off + (uint32_t)i < 0x1000; i++) {
        uint32_t o = off + (uint32_t)i;
        uint8_t b = page == 0 || o < 4 ? crb[o] : 0;   /* LOC_STATE is in every page */
        v |= (uint64_t)b << (8 * i);
    }
    return v;
}
static void tpm_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    uint32_t page = (uint32_t)((a - TPM_MMIO_BASE) >> 12), off = (uint32_t)(a - TPM_MMIO_BASE) & 0xFFF;
    if (page) return;
    if (off >= CRB_DATA) {                        /* the buffer: plain memory */
        for (int i = 0; i < sz && off + (uint32_t)i < 0x1000; i++) crb[off + (uint32_t)i] = (uint8_t)(v >> (8 * i));
        return;
    }
    /* registers: one 32-bit register at a time (an 8-byte write is two) */
    for (int i = 0; i < sz; ) {
        uint32_t o = off + (uint32_t)i, r = o & ~3u;
        int n = 4 - (int)(o & 3);
        if (n > sz - i) n = sz - i;
        uint32_t part = (uint32_t)(v >> (8 * i)) & (n == 4 ? 0xFFFFFFFFu : (1u << (8 * n)) - 1);
        crb_ctrl_write((int)r, part << (8 * (o & 3)));
        i += n;
    }
}

/* The PPI area: plain memory, any access size inside it. */
static uint8_t tpm_ppi[TPM_PPI_SIZE];
static uint64_t tpm_ppi_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    uint64_t off = a - TPM_PPI_BASE, v = 0;
    for (int i = 0; i < sz && off + (uint64_t)i < TPM_PPI_SIZE; i++) v |= (uint64_t)tpm_ppi[off + (uint64_t)i] << (8 * i);
    return v;
}
static void tpm_ppi_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    uint64_t off = a - TPM_PPI_BASE;
    for (int i = 0; i < sz && off + (uint64_t)i < TPM_PPI_SIZE; i++) tpm_ppi[off + (uint64_t)i] = (uint8_t)(v >> (8 * i));
}

/* etc/tpm/config for the firmware (dev_fwcfg.h): where the PPI area is. */
void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t))
{
    if (!g_tpm) return;
    uint8_t cfg[6];
    uint32_t base = TPM_PPI_BASE;
    memcpy(cfg, &base, 4);
    cfg[4] = 2;                                   /* TPM 2.0 */
    cfg[5] = 1;                                   /* PPI 1.30 */
    add("etc/tpm/config", cfg, sizeof cfg);
}

/* Power-on state of the interface, and a TPM power cycle (_TPM_Init). */
void tpm_reset(void)
{
    if (!g_tpm) return;
    memset(crb, 0, sizeof crb);
    crb_set(CRB_LOC_STATE, 0x81);                 /* register valid, not established */
    crb_set(CRB_INTF_ID, 1 | 1u << 4 | 3u << 11 | 1u << 14 | 1u << 17);   /* CRB active, v1, 64-byte transfers, CapCRB, CRB selected */
    crb_set(CRB_INTF_ID + 4, 0x1014 | 1u << 16);  /* vendor IBM, device 1 */
    crb_set(CRB_CTRL_STS, 2);                     /* idle */
    crb_set(CRB_CMD_SIZE, CRB_DATA_SIZE);
    crb_set(CRB_CMD_LADDR, TPM_MMIO_BASE + CRB_DATA);
    crb_set(CRB_RSP_SIZE, CRB_DATA_SIZE);
    crb_set(CRB_RSP_ADDR, TPM_MMIO_BASE + CRB_DATA);
    if (tpm_running) TPMLIB_Terminate();
    tpm_running = TPMLIB_MainInit() == TPM_SUCCESS;
    if (!tpm_running) {
        fprintf(stderr, "vslop: the TPM did not start (state file %s damaged?)\n", g_tpm_path);
        crb_set(CRB_CTRL_STS, 1 | 2);             /* tpmSts: fatal error */
    }
}

/* -tpm FILE: load the state (if the file exists), set up libtpms, claim the
 * registers. libtpms starts at the first tpm_reset(). */
void tpm_register(void)
{
    if (!g_tpm_path) return;
    HostFile f;
    int ro;
    if (host_open(&f, g_tpm_path, 0, &ro)) {
        uint64_t n = host_size(f);
        if (n > (16u << 20)) die("%s: too large for a TPM state file", g_tpm_path);
        if (n) {
            tpm_perm = (uint8_t *)malloc((size_t)n);
            if (!tpm_perm || !host_pread(f, 0, tpm_perm, (uint32_t)n)) die("cannot read %s", g_tpm_path);
            tpm_perm_n = (uint32_t)n;
        }
        host_close(f);
    }
    /* a new file is created when libtpms first stores its state, at once */
    static struct libtpms_callbacks cb;
    cb.sizeOfStruct = sizeof cb;
    cb.tpm_nvram_init = tpm_nv_init;
    cb.tpm_nvram_loaddata = tpm_nv_load;
    cb.tpm_nvram_storedata = tpm_nv_store;
    cb.tpm_nvram_deletename = tpm_nv_delete;
    cb.tpm_io_init = tpm_io_init;
    cb.tpm_io_getlocality = tpm_io_locality;
    cb.tpm_io_getphysicalpresence = tpm_io_pp;
    if (TPMLIB_ChooseTPMVersion(TPMLIB_TPM_VERSION_2) != TPM_SUCCESS || TPMLIB_RegisterCallbacks(&cb) != TPM_SUCCESS)
        die("libtpms: cannot set up a TPM 2.0");
    uint32_t lo, hi;
    TPMLIB_SetBufferSize(CRB_DATA_SIZE, &lo, &hi);     /* the TPM reports this as its maximum command size */
    g_tpm = 1;
    bus_add_mmio(TPM_MMIO_BASE, TPM_MMIO_BASE + TPM_MMIO_SIZE - 1, tpm_mmio_rd, tpm_mmio_wr, NULL);
    bus_add_mmio(TPM_PPI_BASE, TPM_PPI_BASE + TPM_PPI_SIZE - 1, tpm_ppi_rd, tpm_ppi_wr, NULL);
}

/* A failed state write, again (machine_poll(); at exit with force). */
static void tpm_state_retry(int force)
{
    if (!tpm_save_failed || !tpm_perm || (!force && host_ns() < tpm_retry_at)) return;
    if (host_save_file(g_tpm_path, tpm_perm, tpm_perm_n)) {
        fprintf(stderr, "vslop: the TPM state is saved to %s again\n", g_tpm_path);
        tpm_save_failed = 0;
    } else {
        host_io_error();
        tpm_retry_at = host_ns() + 5000000000ull;
        if (force) fprintf(stderr, "vslop: the TPM state was NOT saved to %s: the guest's latest TPM changes are lost\n", g_tpm_path);
    }
}
void tpm_state_poll(void) { tpm_state_retry(0); }
void tpm_state_save(void) { tpm_state_retry(1); }
#else  /* built without libtpms */
void tpm_state_poll(void) { }
void tpm_state_save(void) { }

void tpm_reset(void) { }
void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t)) { (void)add; }
void tpm_register(void)
{
    if (g_tpm_path) die("-tpm: this build of vslop has no TPM support (it was built without libtpms)");
}

#endif

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ----------------------------------------------------------------- TPM
 * The interface page, the PPI area, libtpms' volatile state (PCRs,
 * sessions, loaded objects), and a hash of the permanent state: libtpms
 * keeps that in the -tpm FILE (docs/ROADMAP.md Stage V "TPM"), so a
 * snapshot only fits while the file still holds what it held then. */
MAYBE_UNUSED static uint64_t snap_fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}
void snap_save_tpm(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_tpm != 0));
#ifdef VSLOP_TPM
    if (g_tpm) {
        snap_pu64(&b, snap_fnv(tpm_perm, tpm_perm_n)); snap_pu32(&b, tpm_perm_n);
        snap_pbytes(&b, crb, sizeof crb);
        snap_pbytes(&b, tpm_ppi, sizeof tpm_ppi);
        unsigned char *vol = NULL; uint32_t vn = 0;
        if (tpm_running && TPMLIB_GetState(TPMLIB_STATE_VOLATILE, &vol, &vn) == TPM_SUCCESS) snap_pbytes(&b, vol, vn);
        else snap_pu32(&b, 0);
        free(vol);
    }
#endif
    snap_section(out, SNAP_T_TPM, &b);
}
int snap_load_tpm(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_tpm != 0)) return snap_fail("the snapshot was taken %s -tpm; this machine is the other way", present ? "with" : "without");
    if (!present) return 1;
#ifdef VSLOP_TPM
    uint64_t h; uint32_t pn, vn;
    uint8_t c[sizeof crb], ppi[sizeof tpm_ppi];
    if (!snap_gu64(r, &h) || !snap_gu32(r, &pn) || !snap_gfixed(r, c, sizeof c) || !snap_gfixed(r, ppi, sizeof ppi) ||
        !snap_gu32(r, &vn) || vn > r->n - r->i) return 0;
    const uint8_t *vol = r->p + r->i;
    r->i += vn;
    if (h != snap_fnv(tpm_perm, tpm_perm_n) || pn != tpm_perm_n)
        return snap_fail("the TPM's state file (%s) has changed since the snapshot was taken: the snapshot's keys and "
                         "counters would not match it", g_tpm_path);
    if (!apply) return 1;
    memcpy(crb, c, sizeof crb);
    memcpy(tpm_ppi, ppi, sizeof tpm_ppi);
    if (tpm_running) TPMLIB_Terminate();
    if (vn && TPMLIB_SetState(TPMLIB_STATE_VOLATILE, vol, vn) != TPM_SUCCESS)
        fprintf(stderr, "vslop: snapshot: libtpms refused the TPM's volatile state; the TPM starts as after a reset\n");
    tpm_running = TPMLIB_MainInit() == TPM_SUCCESS;
    if (!tpm_running) fprintf(stderr, "vslop: snapshot: the TPM did not start again\n");
    return 1;
#else
    (void)apply;
    return 0;
#endif
}
