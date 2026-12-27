/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_tpm.c - see dev_tpm.h. */
#include "dev/dev_tpm.h"
#include "core/bus.h"
#include "bios/bios_disk.h"
#include "dev/dev_virtio_net.h"
#include "dev/dev_smbios.h"   /* g_uuid: what an encrypted state is bound to */
#include "dev/tpm_file.h"

#define CRB_CTRL_EXT    0x38
#define CRB_CTRL_CANCEL 0x48
#define CRB_INT_ENABLE  0x50
#define CRB_INT_STS     0x54
#define TPM_PPI_BASE    0xFED45000u    /* the PPI area (fixed in src/dev/tpm_ppi.asl too) */
#define TPM_PPI_SIZE    0x400u

const char *g_tpm_path;     /* -tpm FILE; NULL: no TPM */
int g_tpm_none;             /* -tpm none */
int g_tpm;                  /* the device exists (set by tpm_register) */

void tpm_default(const char *disk, const char *why_not)
{
    if (g_tpm_path || g_tpm_none) return;
    if (why_not) { fprintf(stderr, "vslop: no TPM: %s (-tpm FILE gives one anyway)\n", why_not); return; }
#ifdef VSLOP_TPM
    size_t n = strlen(disk);
    char *p = (char *)malloc(n + 5);
    if (!p) die("out of memory");
    memcpy(p, disk, n);
    memcpy(p + n, ".tpm", 5);
    g_tpm_path = p;
    fprintf(stderr, "vslop: TPM 2.0, state in %s (the default with -bios and -hda; -tpm none: no TPM)\n", p);
#else
    (void)disk;
    fprintf(stderr, "vslop: no TPM: this build of vslop has none (built without libtpms); -tpm none hides this note\n");
#endif
}

#ifdef VSLOP_TPM

static uint8_t crb[0x1000];        /* locality 0's page: registers and buffer */
static int tpm_running;            /* TPMLIB_MainInit done */
static uint8_t *tpm_perm;          /* the permanent state, as in the file */
static uint32_t tpm_perm_n;
static unsigned char *tpm_rsp;     /* libtpms' response buffer, reused */
static uint32_t tpm_rsp_cap;
/* The state file trails tpm_perm (SEC-013): libtpms stores the whole
 * permanent state after every NV change, and a guest can loop NV writes,
 * so tpm_nv_store() only marks it dirty. tpm_state_poll() starts a write
 * at most once a second; the writer thread does it, off the device lock
 * (CODING 3.2: an fsync must not stall the vCPUs) and apart from the
 * commands. Before a snapshot and at exit
 * the write is done at once, by the lock holder (tpm_state_flush()). A
 * vslop crash loses at most the last second's NV changes. */
#define TPM_WRITE_GAP_NS 1000000000ull   /* at least this between two writes */
#define TPM_RETRY_NS     5000000000ull   /* after a failed write */
static int tpm_dirty;              /* tpm_perm is ahead of the file (or of the write under way) */
static int tpm_save_failed;        /* the last write failed: said so once */
static char tpm_seal_why[300];     /* why the last encryption failed (-tpm-protect user), for that message */
static uint64_t tpm_write_at;      /* host_ns() before which no write is due */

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
    tpmf_free(tpm_perm, tpm_perm_n);   /* the TPM's secrets: zeroed, not left in freed memory */
    tpm_perm = p; tpm_perm_n = len;
    tpm_dirty = 1;          /* the file follows (tpm_state_poll()) */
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

/* VSLOP_DEBUG=tpm: every command (code, sizes, response code; how long
 * it waited for the worker, ran, and waited for the guest to look), every
 * state file write and its time, and the interface's register writes, one
 * line each, stamped with the seconds since the first. */
static int tpm_dbg, tpm_seen;
static int tpm_trace(void) { return debug_on("tpm", &tpm_seen, &tpm_dbg); }
static uint64_t tpm_t0;
static double tpm_stamp(void) { uint64_t t = host_ns(); if (!tpm_t0) tpm_t0 = t; return (double)(t - tpm_t0) / 1e9; }
static uint32_t tpm_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* The command worker (SEC-006, review D23). A command runs on a thread of
 * its own, without the device lock, so RSA key generation does not stop
 * the other CPUs or the window: the CTRL_START write copies the command
 * out of the buffer and hands it over; START reads 1 until the response is
 * back, which is what the CRB protocol says a busy TPM shows and what every
 * driver polls (Linux tpm_crb, Windows tpm.sys, OVMF's Tcg2).
 *
 * Who owns what, by tpm_job:
 *   TJ_IDLE  no command: everything is the lock holder's
 *   TJ_RUN   the worker runs tpm_cmd: it alone touches libtpms, tpm_cmd,
 *            tpm_out, tpm_rsp and the permanent state (tpm_perm,
 *            tpm_perm_n, tpm_dirty: libtpms stores it from inside the
 *            command, through tpm_nv_store())
 *   TJ_DONE  the response is in tpm_out; the next lock holder that looks
 *            (tpm_complete(): any TPM register access, machine_poll())
 *            copies it into the buffer, clears START and makes it TJ_IDLE
 * The worker never takes the device lock; whoever needs libtpms or the
 * permanent state under the lock (reset, snapshot, the state file write
 * at exit) first waits for TJ_RUN to end (tpm_wait()); the poll skips its
 * turn instead. tpm_save_failed and tpm_write_at are only the lock
 * holder's.
 *
 * The state file write, by tpm_wjob (at most one pending):
 *   WJ_IDLE  tpm_wbuf is the lock holder's
 *   WJ_RUN   the writer writes tpm_wbuf (a copy of tpm_perm made under the
 *            lock) to the file; nobody else touches tpm_wbuf, tpm_wfull,
 *            tpm_wns
 *   WJ_OK, WJ_FAIL  written or not (tpm_wfull: the drive is full); the
 *            next lock holder that looks (tpm_write_collect()) takes the
 *            result and makes it WJ_IDLE
 * The writer is a second thread (tpm_writer()), so a command never waits
 * for a write: a write is a create, a flush to the disk and a rename, which
 * a busy host disk or a virus scanner can make take a second or more, and
 * the guest's driver gives most commands 750 ms to 2 s (a user-space TSS
 * opening the TPM gives its first command 1 s) - with the worker doing
 * both, a command queued behind a write timed out in the guest. If the
 * second thread cannot start, the worker writes too, between commands.
 * Without a worker (host_thread() failed; the tests' stub platforms) the
 * command runs in the START write as before.
 *
 * Times (VSLOP_DEBUG=tpm, stat): tpm_q_ns is set by the lock holder before
 * TJ_RUN, tpm_run_ns/tpm_end_ns by the worker before TJ_DONE; the totals
 * (tpm_st) are the lock holder's. */
enum { TJ_IDLE, TJ_RUN, TJ_DONE };
static volatile atom_t tpm_job;
static void *tpm_evt;              /* wakes the worker; NULL: no worker */
static void *tpm_wevt;             /* wakes the writer; NULL: the worker writes */
static uint8_t tpm_cmd[CRB_DATA_SIZE], tpm_out[CRB_DATA_SIZE];
static uint32_t tpm_out_n;
enum { WJ_IDLE, WJ_RUN, WJ_OK, WJ_FAIL };
static volatile atom_t tpm_wjob;
static uint8_t *tpm_wbuf;
static uint32_t tpm_wbuf_n, tpm_wbuf_cap;
static int tpm_wfull;
static uint64_t tpm_q_ns, tpm_run_ns, tpm_end_ns;   /* this command: START, worker began, response ready */
static uint64_t tpm_wq_ns, tpm_wns;                 /* this write: handed over; how long the write took */
static struct {
    uint64_t cmds, writes, wfails;
    uint64_t total_ns, slow_ns, slow_wait_ns;        /* START to response in the buffer; the slowest, its wait */
    uint32_t slow_cc;
    uint64_t wslow_ns, cmds_in_write;                /* the slowest write; commands that ran during a write */
} tpm_st;

/* Run the command in tpm_cmd; the response goes to tpm_out. */
static void tpm_execute(void)
{
    uint8_t *buf = tpm_cmd;
    uint32_t len = tpm_be32(buf + 2), cc = tpm_be32(buf + 6);
    uint32_t n = 0;
    int lib = -1;
    if (len > CRB_DATA_SIZE) len = CRB_DATA_SIZE;
    if (len >= 10 && tpm_running &&
        (lib = (int)TPMLIB_Process(&tpm_rsp, &n, &tpm_rsp_cap, buf, len)) == TPM_SUCCESS && n >= 10 && n <= CRB_DATA_SIZE) {
        memcpy(tpm_out, tpm_rsp, n);
        tpm_out_n = n;
        return;
    }
    /* no answer from libtpms: TPM_ST_NO_SESSIONS, 10 bytes, TPM_RC_FAILURE */
    if (tpm_trace())
        fprintf(stderr, "tpm: cc %08X len %u -> no answer (running %d, libtpms %d, response %u bytes): TPM_RC_FAILURE\n",
                cc, len, tpm_running, lib, n);
    static const uint8_t fail[10] = { 0x80, 0x01, 0, 0, 0, 10, 0, 0, 0x01, 0x01 };
    memcpy(tpm_out, fail, sizeof fail);
    tpm_out_n = sizeof fail;
}

/* Write the state to the -tpm FILE in its form: plain, or encrypted for
 * this Windows user (-tpm-protect user; never plain then: a failed
 * encryption is a failed write, tried again as one). Called by the writer
 * thread (or the worker without one) on its own buffer, or the lock holder
 * (tpm_perm), never both at once (tpm_wjob); tpm_seal_why is written before the result is published. */
static int tpm_file_save(const uint8_t *st, uint32_t n, int *full)
{
    *full = 0;
    if (g_tpm_protect != TPM_PROTECT_USER) {
        int ok = host_save_file(g_tpm_path, st, n);
        *full = !ok && host_io_error() == HOST_IO_FULL;   /* host_io_error() is per thread */
        return ok;
    }
    uint8_t *f;
    size_t fn;
    if (!tpmf_seal(tpm_crypt, g_uuid, st, n, &f, &fn, tpm_seal_why, sizeof tpm_seal_why)) return 0;
    int ok = host_save_file(g_tpm_path, f, fn);
    *full = !ok && host_io_error() == HOST_IO_FULL;
    free(f);   /* ciphertext */
    return ok;
}

/* WJ_RUN: write tpm_wbuf to the file (the writer, or the worker without one) */
static int tpm_do_write(void)
{
    if (ATOM_LOAD(&tpm_wjob) != WJ_RUN) return 0;
    uint64_t t = host_ns();
    int ok = tpm_file_save(tpm_wbuf, tpm_wbuf_n, &tpm_wfull);
    tpm_wns = host_ns() - t;
    ATOM_XCHG(&tpm_wjob, ok ? WJ_OK : WJ_FAIL);          /* tpm_wfull, tpm_wns before this */
    return 1;
}
static void tpm_worker(void *arg)
{
    (void)arg;
    for (;;) {
        int did = 0;
        if (ATOM_LOAD(&tpm_job) == TJ_RUN) {
            tpm_run_ns = host_ns();
            tpm_execute();
            tpm_end_ns = host_ns();
            ATOM_XCHG(&tpm_job, TJ_DONE);    /* tpm_out, the times before this, for the reader's ATOM_LOAD */
            did = 1;
        }
        if (!tpm_wevt) did |= tpm_do_write();
        if (!did) host_event_wait(tpm_evt, 1000);
    }
}
static void tpm_writer(void *arg)
{
    (void)arg;
    for (;;)
        if (!tpm_do_write()) host_event_wait(tpm_wevt, 1000);
}

/* Lock held: a finished command's response into the buffer, START off. */
static void tpm_complete(void)
{
    if (ATOM_LOAD(&tpm_job) != TJ_DONE) return;
    memcpy(crb + CRB_DATA, tpm_out, tpm_out_n);
    crb_set(CRB_CTRL_START, 0);
    ATOM_XCHG(&tpm_job, TJ_IDLE);
    uint64_t now = host_ns(), total = now - tpm_q_ns, wait = tpm_run_ns - tpm_q_ns;
    uint32_t cc = tpm_be32(tpm_cmd + 6);
    tpm_st.cmds++;
    tpm_st.total_ns += total;
    if (total > tpm_st.slow_ns) { tpm_st.slow_ns = total; tpm_st.slow_wait_ns = wait; tpm_st.slow_cc = cc; }
    if (ATOM_LOAD(&tpm_wjob) == WJ_RUN && tpm_run_ns > tpm_wq_ns) tpm_st.cmds_in_write++;
    if (tpm_trace())
        fprintf(stderr, "tpm: %.3f cc %08X len %u -> rc %08X len %u: queued %.1f ms, ran %.1f ms, seen %.1f ms later%s%s\n",
                tpm_stamp(), cc, tpm_be32(tpm_cmd + 2), tpm_be32(tpm_out + 6), tpm_out_n, (double)wait / 1e6,
                (double)(tpm_end_ns - tpm_run_ns) / 1e6, (double)(now - tpm_end_ns) / 1e6,
                tpm_evt ? " (worker)" : "", ATOM_LOAD(&tpm_wjob) == WJ_RUN ? ", a state file write under way" : "");
}
/* Lock held: wait for a running command (it does not need the lock), then
 * complete it; libtpms and the permanent state are the caller's after. */
static void tpm_wait(void)
{
    while (ATOM_LOAD(&tpm_job) == TJ_RUN) host_sleep_ms(1);
    tpm_complete();
}

/* CTRL_START: run the command in the buffer. */
static void tpm_start(void)
{
    uint32_t len = tpm_be32(crb + CRB_DATA + 2);
    memcpy(tpm_cmd, crb + CRB_DATA, len >= 10 && len <= CRB_DATA_SIZE ? len : 10);
    crb_set(CRB_CTRL_START, 1);
    tpm_q_ns = host_ns();
    if (tpm_evt) {
        ATOM_XCHG(&tpm_job, TJ_RUN);     /* tpm_cmd before this */
        host_event_set(tpm_evt);
        return;
    }
    tpm_run_ns = host_ns();
    tpm_execute();
    tpm_end_ns = host_ns();
    ATOM_XCHG(&tpm_job, TJ_DONE);
    tpm_complete();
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
            crb_set(CRB_CTRL_STS, crb_get(CRB_CTRL_STS) & ~2u);   /* a command implies ready */
            tpm_start();
        }
        break;
    case CRB_CTRL_CANCEL:                         /* libtpms cannot stop a command: it finishes */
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
    tpm_complete();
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
    tpm_complete();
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
    tpm_wait();                                   /* a command still running finishes first */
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

/* -tpm-protect: the state as read, opened (decrypted with the user's key
 * when it is encrypted) into tpm_perm, and the file rewritten now when it
 * is in the other form than asked for (turned on: encrypted; turned off:
 * decrypted). host_save_file() replaces the file in one step, so no plain
 * copy is left beside an encrypted one; the old plain bytes on the drive
 * are the file system's (docs/USAGE.md "Encrypting the TPM's state").
 * This runs before the sandbox; a file that cannot be opened stops vslop
 * here, never an empty TPM in its place. */
static void tpm_state_open(uint8_t *file, uint32_t n)
{
    char err[1500];
    uint8_t *st;
    size_t sn;
    int convert;
    int ok = tpmf_load(tpm_crypt, g_tpm_protect, g_uuid, g_tpm_path, file, n, &st, &sn, &convert, err, sizeof err);
    tpmf_free(file, n);
    if (!ok) die("%s", err);
    tpm_perm = st; tpm_perm_n = (uint32_t)sn;   /* sn <= TPMF_STATE_MAX */
    if (!convert) {   /* said at every start, so the user sees encryption is on (a new or already encrypted file) */
        if (g_tpm_protect == TPM_PROTECT_USER)
            fprintf(stderr, "vslop: the TPM's state in %s is encrypted for this Windows user (-tpm-protect user)%s\n",
                    g_tpm_path, n ? "" : "; a new TPM");
        return;
    }
    int full;
    if (!tpm_file_save(tpm_perm, tpm_perm_n, &full))
        die("%s: cannot %s the TPM's state%s%s (the file is unchanged)", g_tpm_path,
            g_tpm_protect == TPM_PROTECT_USER ? "encrypt" : "decrypt", full ? ": host disk full" : tpm_seal_why[0] ? ": " : "",
            full ? "" : tpm_seal_why);
    fprintf(stderr, g_tpm_protect == TPM_PROTECT_USER ?
            "vslop: the TPM's state in %s is now encrypted for this Windows user (-tpm-protect user); keep the guest's "
            "BitLocker recovery key outside the VM: the TPM opens only for this user on this computer\n" :
            "vslop: the TPM's state in %s is now plain again (-tpm-protect none)\n", g_tpm_path);
}

/* -tpm FILE: load the state (if the file exists), set up libtpms, claim the
 * registers. libtpms starts at the first tpm_reset(). */
void tpm_register(void)
{
    if (!g_tpm_path) {
        if (g_tpm_protect == TPM_PROTECT_USER) fprintf(stderr, "vslop: -tpm-protect user: this machine has no TPM, so nothing to encrypt\n");
        return;
    }
    /* -tpm-protect user: DPAPI works for this user and VM, checked before
     * anything is read or made (and before the sandbox) */
    char err[600];
    if (g_tpm_protect == TPM_PROTECT_USER && !tpmf_check(tpm_crypt, g_uuid, err, sizeof err))
        die("-tpm-protect user: %s", err);
    HostFile f;
    int ro;
    uint8_t *file = NULL;
    uint64_t n = 0;
    if (host_open(&f, g_tpm_path, 0, &ro)) {
        n = host_size(f);
        if (n > TPMF_STATE_MAX) die("%s: too large for a TPM state file", g_tpm_path);
        if (n) {
            file = (uint8_t *)malloc((size_t)n);
            if (!file || !host_pread(f, 0, file, (uint32_t)n)) die("cannot read %s", g_tpm_path);
        }
        host_close(f);
    } else if (!host_save_file(g_tpm_path, "", 0)) {   /* empty: no state yet; made private before any is written */
        host_io_error();
        die("cannot create %s", g_tpm_path);
    }
    /* The state holds the TPM's seeds (BitLocker's keys come from them):
     * owner-only (review D24). Every later save replaces the file and keeps
     * that (host_save_file()), the conversion below too. */
    if (!host_file_private(g_tpm_path))
        fprintf(stderr, "vslop: could not make %s readable by this user only; it holds the TPM's secrets\n", g_tpm_path);
    tpm_state_open(file, (uint32_t)n);
    /* libtpms stores its first state at once (in tpm_perm; the file follows) */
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
    if ((tpm_wevt = host_event_new()) && !host_thread(tpm_writer, NULL)) tpm_wevt = NULL;   /* else the worker writes */
    if ((tpm_evt = host_event_new()) && !host_thread(tpm_worker, NULL)) tpm_evt = NULL;     /* else in the START write */
    bus_add_mmio(TPM_MMIO_BASE, TPM_MMIO_BASE + TPM_MMIO_SIZE - 1, tpm_mmio_rd, tpm_mmio_wr, NULL);
    bus_add_mmio(TPM_PPI_BASE, TPM_PPI_BASE + TPM_PPI_SIZE - 1, tpm_ppi_rd, tpm_ppi_wr, NULL);
}

/* Lock held, no command running: the outcome of a state file write. */
static void tpm_write_result(int ok, int full)
{
    if (ok) {
        if (tpm_save_failed) fprintf(stderr, "vslop: the TPM state is saved to %s again\n", g_tpm_path);
        tpm_save_failed = 0;
        return;
    }
    /* The state stays in tpm_perm, which is what libtpms reads back: the
     * guest's TPM goes on, and the write is tried again in 5 s and at exit
     * (a full host drive must not fail BitLocker or measured boot). */
    if (!tpm_save_failed)
        fprintf(stderr, "vslop: cannot write the TPM state to %s%s%s; kept in memory, tried again every 5 s and at exit\n",
                g_tpm_path, full ? ": host disk full, free space there" : tpm_seal_why[0] ? ": " : "", full ? "" : tpm_seal_why);
    tpm_seal_why[0] = 0;
    tpm_save_failed = 1;
    tpm_dirty = 1;
    tpm_write_at = host_ns() + TPM_RETRY_NS;
}
/* Lock held, no command running: a finished worker write's result. */
static void tpm_write_collect(void)
{
    atom_t w = ATOM_LOAD(&tpm_wjob);
    if (w != WJ_OK && w != WJ_FAIL) return;
    tpm_st.writes++;
    tpm_st.wfails += w == WJ_FAIL;
    if (tpm_wns > tpm_st.wslow_ns) tpm_st.wslow_ns = tpm_wns;
    if (tpm_trace())
        fprintf(stderr, "tpm: %.3f state file write of %u bytes %s in %.1f ms (%.1f ms after it was handed over)\n",
                tpm_stamp(), tpm_wbuf_n, w == WJ_OK ? "done" : "FAILED", (double)tpm_wns / 1e6,
                (double)(host_ns() - tpm_wq_ns) / 1e6);
    tpm_write_result(w == WJ_OK, tpm_wfull);
    ATOM_XCHG(&tpm_wjob, WJ_IDLE);
}
/* Lock held, no command or worker write running: write the file here. */
static void tpm_write_now(void)
{
    if (!tpm_dirty) return;
    int full;
    int ok = tpm_file_save(tpm_perm, tpm_perm_n, &full);
    tpm_dirty = 0;
    tpm_write_at = host_ns() + TPM_WRITE_GAP_NS;
    tpm_write_result(ok, full);
}
/* Before a snapshot and at exit the machine is paused or ending, so the
 * write is done here, under the lock, after any command and any worker
 * write (an older copy must not land after a newer one). */
static void tpm_state_flush(void)
{
    tpm_wait();
    while (ATOM_LOAD(&tpm_wjob) == WJ_RUN) host_sleep_ms(1);
    tpm_write_collect();
    tpm_write_now();
}
/* machine_poll(): at most once a second, hand a copy of the state to the
 * worker, which writes it without the lock. A running command owns the
 * state: the poll waits for the next pass. */
void tpm_state_poll(void)
{
    if (!g_tpm || ATOM_LOAD(&tpm_job) == TJ_RUN) return;
    tpm_complete();
    tpm_write_collect();
    if (!tpm_dirty || ATOM_LOAD(&tpm_wjob) != WJ_IDLE) return;
    uint64_t now = host_ns();
    if (now < tpm_write_at) return;
    if (!tpm_evt) { tpm_write_now(); return; }   /* no worker (host_thread() failed): here */
    if (tpm_wbuf_cap < tpm_perm_n) {
        uint8_t *p = (uint8_t *)realloc(tpm_wbuf, tpm_perm_n);
        if (!p) {
            log_once(LOG_WARN, "TPM: out of memory for the state file write; tried again in 5 s");
            tpm_write_at = now + TPM_RETRY_NS;
            return;
        }
        tpm_wbuf = p; tpm_wbuf_cap = tpm_perm_n;
    }
    memcpy(tpm_wbuf, tpm_perm, tpm_perm_n);
    tpm_wbuf_n = tpm_perm_n;
    tpm_dirty = 0;
    tpm_write_at = now + TPM_WRITE_GAP_NS;
    tpm_wq_ns = now;
    ATOM_XCHG(&tpm_wjob, WJ_RUN);                /* tpm_wbuf before this */
    host_event_set(tpm_wevt ? tpm_wevt : tpm_evt);
}
/* control port stat (lock held): commands, the slowest, what is waiting now */
void tpm_stat(char *out, size_t n)
{
    if (!g_tpm) { snprintf(out, n, "tpm: none"); return; }
    uint64_t now = host_ns();
    atom_t j = ATOM_LOAD(&tpm_job), w = ATOM_LOAD(&tpm_wjob);
    char busy[96] = "";
    if (j == TJ_RUN) snprintf(busy, sizeof busy, "; command %08X running for %.1f ms", tpm_be32(tpm_cmd + 6), (double)(now - tpm_q_ns) / 1e6);
    else if (j == TJ_DONE) snprintf(busy, sizeof busy, "; a response waiting for the guest to look");
    char wbusy[64] = "";
    if (w == WJ_RUN) snprintf(wbusy, sizeof wbusy, ", one under way for %.1f ms", (double)(now - tpm_wq_ns) / 1e6);
    snprintf(out, n, "tpm: %llu commands (%s, average %.2f ms), slowest %08X %.1f ms (%.1f ms of it queued)%s; "
             "state file: %llu writes, %llu failed, slowest %.1f ms%s%s, %llu commands ran during one",
             (unsigned long long)tpm_st.cmds, tpm_evt ? "worker" : "inline",
             tpm_st.cmds ? (double)tpm_st.total_ns / (double)tpm_st.cmds / 1e6 : 0.0, tpm_st.slow_cc,
             (double)tpm_st.slow_ns / 1e6, (double)tpm_st.slow_wait_ns / 1e6, busy, (unsigned long long)tpm_st.writes,
             (unsigned long long)tpm_st.wfails, (double)tpm_st.wslow_ns / 1e6, wbusy, tpm_dirty ? ", a change pending" : "",
             (unsigned long long)tpm_st.cmds_in_write);
}
/* machine_save_state(): at exit, whatever is pending. */
void tpm_state_save(void)
{
    if (!g_tpm) return;
    tpm_state_flush();
    if (tpm_dirty) fprintf(stderr, "vslop: the TPM state was NOT saved to %s: the guest's latest TPM changes are lost\n", g_tpm_path);
}
#else  /* built without libtpms */
void tpm_stat(char *out, size_t n) { snprintf(out, n, "tpm: none"); }
void tpm_state_poll(void) { }
void tpm_state_save(void) { }

void tpm_reset(void) { }
void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t)) { (void)add; }
void tpm_register(void)
{
    if (g_tpm_path) die("-tpm: this build of vslop has no TPM support (it was built without libtpms)");
    if (g_tpm_protect == TPM_PROTECT_USER) fprintf(stderr, "vslop: -tpm-protect user: this machine has no TPM, so nothing to encrypt\n");
}

#endif

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ----------------------------------------------------------------- TPM
 * TPM1 (since 2026-12-27; a machine with a TPM): the TPM's permanent state
 * itself (libtpms' NV: seeds, keys, counters, NV indices), the interface
 * page, the PPI area and libtpms' volatile state (PCRs, sessions, loaded
 * objects). A load puts the permanent state back, in libtpms and in the
 * -tpm FILE, so it rolls back the TPM's counters (the dictionary-attack
 * lockout, NV counters, the clock) with everything else, as QEMU + swtpm
 * do. Layout:
 *   u8 layout version (TPM_SNAP_V1)
 *   u8 form: 0 plain, 1 sealed (-tpm-protect user: tpm_file.h's protected
 *      form, DPAPI for this Windows user, bound to the VM's UUID - a copied
 *      VM folder's snapshots do not hand out the TPM's keys)
 *   pbytes permanent state (plain, or the sealed file image), at most
 *          TPMF_STATE_MAX
 *   pbytes interface page, pbytes PPI area (fixed sizes)
 *   pbytes volatile state, at most TPMF_STATE_MAX
 * TPM0 (before 2026-12-27, and a machine without a TPM): u8 present; with a TPM
 * a hash of the permanent state instead of the state, so such a snapshot
 * loads only while the -tpm FILE still holds what it held then. An older
 * vslop does not know TPM1 and refuses a snapshot with it as incomplete
 * (its TPM0 is missing); this one still loads TPM0 by the hash rule.
 * The snapshot is untrusted input: every length is bounded before use,
 * and libtpms checks the blobs (TPMLIB_SetState). */
#define TPM_SNAP_V1 1u
enum { TPM_SNAP_PLAIN, TPM_SNAP_SEALED };
MAYBE_UNUSED static uint64_t snap_fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}
void snap_save_tpm(SnapBuf *out)
{
    SnapBuf b = { 0 };
#ifdef VSLOP_TPM
    if (g_tpm) {
        tpm_state_flush();     /* the file up to date too, if it can be */
        snap_pu8(&b, TPM_SNAP_V1);
        if (g_tpm_protect == TPM_PROTECT_USER) {   /* never plain then: a failed seal fails the save */
            uint8_t *f = NULL;
            size_t fn = 0;
            char why[300];
            if (!tpmf_seal(tpm_crypt, g_uuid, tpm_perm, tpm_perm_n, &f, &fn, why, sizeof why)) {
                snap_fail("cannot encrypt the TPM's state for the snapshot (-tpm-protect user): %s", why);
                snap_save_refuse();
                free(b.p);
                b.p = NULL; b.n = b.cap = 0;
                snap_pu8(&b, TPM_SNAP_V1);   /* a section all the same; the save is refused */
            } else {
                snap_pu8(&b, TPM_SNAP_SEALED);
                snap_pbytes(&b, f, (uint32_t)fn);   /* fn <= TPMF_STATE_MAX */
                free(f);   /* ciphertext */
            }
        } else {
            snap_pu8(&b, TPM_SNAP_PLAIN);
            snap_pbytes(&b, tpm_perm, tpm_perm_n);
        }
        snap_pbytes(&b, crb, sizeof crb);
        snap_pbytes(&b, tpm_ppi, sizeof tpm_ppi);
        unsigned char *vol = NULL; uint32_t vn = 0;
        if (tpm_running && TPMLIB_GetState(TPMLIB_STATE_VOLATILE, &vol, &vn) == TPM_SUCCESS) snap_pbytes(&b, vol, vn);
        else snap_pu32(&b, 0);
        tpmf_free(vol, vn);
        snap_section(out, SNAP_T_TPM1, &b);
        return;
    }
#endif
    snap_pu8(&b, 0);   /* TPM0, no TPM */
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
    tpm_wait();
    if (h != snap_fnv(tpm_perm, tpm_perm_n) || pn != tpm_perm_n)
        return snap_fail("the TPM's state file (%s) has changed since this snapshot was taken (an older vslop's: it "
                         "holds only a hash of that state); its keys and counters would not match", g_tpm_path);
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
void tpm_snap_saved(const char *path)
{
#if defined VSLOP_TPM && defined _WIN32   /* POSIX: host_save_file() made it 0600; a chmod is not in the sandbox's allow-list */
    if (g_tpm && !host_file_private(path))
        fprintf(stderr, "vslop: could not make %s readable by this user only; it holds the TPM's state\n", path);
#else
    (void)path;
#endif
}
int snap_load_tpm1(SnapRd *r, int apply)
{
    if (!g_tpm) return snap_fail("the snapshot was taken with -tpm; this machine has no TPM");
#ifdef VSLOP_TPM
    uint8_t ver, form;
    uint32_t pn, vn;
    uint8_t c[sizeof crb], ppi[sizeof tpm_ppi];
    if (!snap_gu8(r, &ver)) return 0;
    if (ver != TPM_SNAP_V1) return snap_fail("the snapshot's TPM section is in layout %u, from a newer vslop (this one reads %u)", ver, TPM_SNAP_V1);
    if (!snap_gu8(r, &form) || form > TPM_SNAP_SEALED || !snap_gu32(r, &pn)) return 0;
    if (pn > TPMF_STATE_MAX) return snap_fail("the snapshot's TPM state is too large (%u bytes): it is damaged", pn);
    if (pn > r->n - r->i) return 0;
    const uint8_t *perm = r->p + r->i;
    r->i += pn;
    if (!snap_gfixed(r, c, sizeof c) || !snap_gfixed(r, ppi, sizeof ppi) || !snap_gu32(r, &vn)) return 0;
    if (vn > TPMF_STATE_MAX) return snap_fail("the snapshot's TPM state is too large (%u bytes): it is damaged", vn);
    if (vn > r->n - r->i) return 0;
    const uint8_t *vol = r->p + r->i;
    r->i += vn;
    if (r->i != r->n) return 0;
    /* the plain permanent state: opened here in the check pass too, so a
     * snapshot that does not open is refused before anything changes */
    uint8_t *st = NULL;
    size_t sn = 0;
    if (form == TPM_SNAP_SEALED) {
        char why[300];
        if (!tpmf_unseal(tpm_crypt, g_uuid, perm, pn, &st, &sn, why, sizeof why))
            return snap_fail("the snapshot's TPM state is encrypted (-tpm-protect user) and does not open here (%s); "
                             "only its Windows user, on that computer, in this VM can load it", why);
    } else {
        if (tpmf_is_protected(perm, pn)) return 0;   /* plain by its form byte, encrypted by its bytes: damaged */
        if (pn && !(st = (uint8_t *)malloc(pn))) return snap_fail("out of memory");
        if (pn) memcpy(st, perm, pn);
        sn = pn;
    }
    if (!sn || sn > TPMF_STATE_MAX) {   /* a running TPM has stored its state (tpm_register()) */
        tpmf_free(st, sn);
        return snap_fail("the snapshot's TPM state is empty or too large: it is damaged");
    }
    if (!apply) { tpmf_free(st, sn); return 1; }

    /* Lock held, the vCPUs parked: no command, no write under way after this */
    tpm_wait();
    while (ATOM_LOAD(&tpm_wjob) == WJ_RUN) host_sleep_ms(1);
    tpm_write_collect();
    memcpy(crb, c, sizeof crb);
    memcpy(tpm_ppi, ppi, sizeof tpm_ppi);
    if (tpm_running) TPMLIB_Terminate();
    tpm_running = 0;
    uint8_t *old = tpm_perm;
    uint32_t old_n = tpm_perm_n;
    int good = TPMLIB_SetState(TPMLIB_STATE_PERMANENT, st, (uint32_t)sn) == TPM_SUCCESS;
    if (good) {
        tpm_perm = st; tpm_perm_n = (uint32_t)sn;   /* what tpm_nv_load() serves libtpms */
        if (vn && TPMLIB_SetState(TPMLIB_STATE_VOLATILE, vol, vn) != TPM_SUCCESS)
            fprintf(stderr, "vslop: snapshot: libtpms refused the TPM's volatile state; the TPM starts as after a reset\n");
        good = TPMLIB_MainInit() == TPM_SUCCESS;
        if (good) {
            tpmf_free(old, old_n);
        } else {   /* back to the state the file holds */
            TPMLIB_Terminate();
            tpmf_free(tpm_perm, tpm_perm_n);
            tpm_perm = old; tpm_perm_n = old_n;
            /* that state, explicitly: not NULL, which libtpms takes as "no
             * state" and makes a new TPM from (new seeds: the guest's keys
             * and BitLocker's gone, and the file overwritten with it) */
            TPMLIB_SetState(TPMLIB_STATE_PERMANENT, tpm_perm, tpm_perm_n);
            TPMLIB_SetState(TPMLIB_STATE_VOLATILE, NULL, 0);   /* none: as after a reset */
        }
    } else {
        tpmf_free(st, sn);   /* a refused SetState leaves nothing cached: the next start reads tpm_perm (never NULL here, see above) */
    }
    if (!good) {
        /* libtpms refused the snapshot's permanent state: the TPM keeps the
         * one in the file (unchanged), from a power cycle */
        fprintf(stderr, "vslop: snapshot: libtpms refused the TPM's permanent state in the snapshot (damaged?); the TPM keeps "
                "the state in %s, unchanged, and starts as after a reset\n", g_tpm_path);
        tpm_running = TPMLIB_MainInit() == TPM_SUCCESS;
        if (!tpm_running) {
            fprintf(stderr, "vslop: snapshot: the TPM did not start again\n");
            crb_set(CRB_CTRL_STS, 1 | 2);   /* tpmSts: fatal error */
        }
        return 1;
    }
    tpm_running = 1;
    /* the file now: the snapshot's permanent state, in its -tpm-protect form,
     * written whole (host_save_file()) before the load reports success */
    tpm_dirty = 1;
    tpm_write_now();
    if (tpm_dirty)
        fprintf(stderr, "vslop: snapshot loaded, but the TPM's state file %s still holds the state from before the load (it "
                "could not be written; tried again every 5 s and at exit): do not copy it elsewhere until it is\n", g_tpm_path);
    return 1;
#else
    (void)r; (void)apply;
    return 0;
#endif
}
