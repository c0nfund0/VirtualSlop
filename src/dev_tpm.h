/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_tpm.h - TPM 2.0 (Trusted Platform Module), CRB interface (-tpm FILE).
 *
 * Included by vslop_core.h. Windows 11 requires a TPM 2.0; UEFI firmware
 * (OVMF's Tcg2 driver), Windows (tpm.sys) and Linux (tpm_crb) find this one
 * through ACPI (dev_acpi.h: a TPM2 table, and a device MSFT0101 in the DSDT)
 * and talk to it through memory-mapped registers.
 *
 * Only the interface is vslop's own code. The TPM itself - every TPM 2.0
 * command, its keys and its non-volatile memory - is libtpms, the TCG
 * reference implementation as packaged by IBM/Stefan Berger (the library
 * QEMU's swtpm uses; https://github.com/stefanberger/libtpms). libtpms is
 * under the TCG/IBM BSD-style licence and uses OpenSSL 3 (Apache-2.0) for
 * cryptography. Both are compatible with GPLv3 but OpenSSL 3 is not with
 * GPLv2, so a vslop binary built with the TPM (VSLOP_TPM) is distributed
 * under GPLv3 (vslop itself is GPL-2.0-or-later; see README.md, "Licences
 * of linked libraries"). Without VSLOP_TPM this file adds no device and
 * -tpm says the build has none.
 *
 * Command Response Buffer interface (TCG PC Client Platform TPM Profile,
 * "PTP", section 6.5), locality 0 at FED40000h. Offsets in each 4 KB
 * locality page:
 *   00h LOC_STATE   bit 0 tpmEstablished (1: no dynamic launch), 1
 *                   locAssigned, 2-4 activeLocality, 7 tpmRegValidSts
 *   08h LOC_CTRL    write: 1 requestAccess, 2 relinquish, 4 seize,
 *                   8 resetEstablishmentBit
 *   0Ch LOC_STS     0 granted, 1 beenSeized
 *   30h INTF_ID     interface type/version CRB, 64-byte transfers, CRB only,
 *                   vendor 1014h (IBM, libtpms' manufacturer id), device 1
 *   40h CTRL_REQ    write: 1 cmdReady, 2 goIdle; reads 0 (the request is done
 *                   at once, and drivers wait for the bit to clear)
 *   44h CTRL_STS    0 tpmSts (fatal error), 1 tpmIdle
 *   48h CTRL_CANCEL 4Ch CTRL_START (write 1: run the command in the buffer;
 *                   reads 1 until the response is there)
 *   50h INT_ENABLE  54h INT_STS: kept, no interrupts (drivers poll)
 *   58h CMD_SIZE    5Ch/60h CMD address  64h RSP_SIZE  68h RSP address:
 *                   the one buffer at 80h-FFFh, for command and response
 * Only locality 0 exists (INTF_ID CapLocality = 0); the other four pages
 * show LOC_STATE and read zero elsewhere.
 *
 * A command runs to completion inside the write to CTRL_START, on the vCPU
 * thread with the device lock held: RSA key generation (TPM2_CreatePrimary)
 * can take a noticeable fraction of a second, during which this CPU and
 * device emulation wait. Good enough for firmware and OS use; a worker thread
 * would be the improvement.
 *
 * Physical presence interface (PPI 1.3, as QEMU gives OVMF): a 400h-byte
 * area at FED45000h, plain memory that the firmware, the ACPI _DSM
 * (src/tpm_ppi.asl) and the OS share; OVMF finds it through the fw_cfg
 * file etc/tpm/config { le32 address, u8 TPM version 2, u8 PPI version
 * 1 (1.30) }. The OS asks for an operation (clear the TPM, change PCR
 * banks...) through _DSM, the firmware carries it out at the next boot,
 * with a confirmation prompt on its console where the operation needs
 * one. The area outlives a guest reset (that is the point) but not vslop.
 * Memory clear (MOR, the _DSM's second UUID): vslop zeroes all RAM at
 * every reset anyway (gpa_clear_all()), so the request is always met.
 *
 * Permanent state (seeds, NV indices, hierarchy settings: libtpms'
 * "permall" blob) lives in the -tpm FILE: read when vslop starts, written
 * whole (atomically, through the platform's host_save_file()) every time
 * libtpms stores it. Volatile state is not kept: a vslop restart or a guest
 * reset is a TPM power cycle, as on a PC.
 */

#define TPM_MMIO_BASE 0xFED40000u
#define TPM_MMIO_SIZE 0x5000u          /* five localities; only 0 is implemented */
#define CRB_LOC_STATE   0x00
#define CRB_LOC_CTRL    0x08
#define CRB_LOC_STS     0x0C
#define CRB_INTF_ID     0x30
#define CRB_CTRL_EXT    0x38
#define CRB_CTRL_REQ    0x40
#define CRB_CTRL_STS    0x44
#define CRB_CTRL_CANCEL 0x48
#define CRB_CTRL_START  0x4C
#define CRB_INT_ENABLE  0x50
#define CRB_INT_STS     0x54
#define CRB_CMD_SIZE    0x58
#define CRB_CMD_LADDR   0x5C
#define CRB_CMD_HADDR   0x60
#define CRB_RSP_SIZE    0x64
#define CRB_RSP_ADDR    0x68
#define CRB_DATA        0x80
#define CRB_DATA_SIZE   (0x1000u - CRB_DATA)
#define TPM_CTRL_AREA   (TPM_MMIO_BASE + CRB_CTRL_REQ)   /* for the ACPI TPM2 table */
#define TPM_PPI_BASE    0xFED45000u    /* the PPI area (fixed in src/tpm_ppi.asl too) */
#define TPM_PPI_SIZE    0x400u

static const char *g_tpm_path;     /* -tpm FILE; NULL: no TPM */
static int g_tpm;                  /* the device exists (set by tpm_register) */

#ifdef VSLOP_TPM
#include <libtpms/tpm_library.h>
#include <libtpms/tpm_error.h>
#include <libtpms/tpm_memory.h>
#include <libtpms/tpm_nvfilename.h>

static uint8_t crb[0x1000];        /* locality 0's page: registers and buffer */
static int tpm_running;            /* TPMLIB_MainInit done */
static uint8_t *tpm_perm;          /* the permanent state, as in the file */
static uint32_t tpm_perm_n;
static unsigned char *tpm_rsp;     /* libtpms' response buffer, reused */
static uint32_t tpm_rsp_cap;
static int tpm_save_failed;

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
        if (!tpm_save_failed++) fprintf(stderr, "vslop: cannot write the TPM state to %s\n", g_tpm_path);
        return TPM_FAIL;
    }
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
static void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t))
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
static void tpm_reset(void)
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
static void tpm_register(void)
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

#else  /* built without libtpms */

static void tpm_reset(void) { }
static void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t)) { (void)add; }
static void tpm_register(void)
{
    if (g_tpm_path) die("-tpm: this build of vslop has no TPM support (it was built without libtpms)");
}

#endif
