// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vslop.c - libFuzzer harness for vslop's device models.
 *
 * Includes src/core/vslop_core.h with a stub platform layer (no hypervisor, no
 * sockets, no files): guest RAM is a malloc'd buffer (so AddressSanitizer
 * sees any access outside it), disks are memory images, time is a virtual
 * clock the input advances, and host sockets return what the input says.
 * The fuzzer input is a small program of guest actions - port I/O, MMIO at a
 * device's BAR, writes into guest RAM (DMA structures), time steps, device
 * polls and host-side events - run against a freshly reset machine.
 *
 * One source, one binary per target (compile with -DFZ_<TARGET>):
 *   LEGACY  PIC, PIT, port 61h, CMOS/RTC, i8042, UART, VGA CRTC, VGA ports and
 *           DISPI, PCI config space, PM, I/O APIC; host keyboard/mouse/serial
 *           input and the display renderer
 *   IDE     PIIX IDE (ATA + ATAPI, PIO and bus-master DMA)
 *   AHCI    ICH9 AHCI (command lists, PRDTs, NCQ, ATAPI)
 *   E1000E  82574L network card, with the user-mode NAT behind it
 *   NET     the NAT alone (net_user.h): guest frames and host socket events,
 *           with the sender thread's steps (take a job, send, hand it back)
 *           interleaved with the rest as the input says (E1000E: no sender
 *           thread, sends run inline as on a host with no thread)
 *   XHCI    xHCI controller + USB HID tablet/keyboard
 *   FWCFG   fw_cfg ports and DMA (as with -bios)
 *   TPM     TPM 2.0 CRB (with libtpms if built with VSLOP_TPM)
 *   BIOS    the built-in BIOS's INT handlers with guest-chosen registers
 * Input format: see the top of tests/fuzz/make_seeds.py. Build with
 * tests/fuzz/build.sh, run with tests/fuzz/run.sh; findings in SECURITY.md.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------- what vslop_core.h asks for first */
/* -Isrc; linked with the machine's modules and src/host/host_fs_posix.c
 * (tests/fuzz/build.sh) */
#include "core/vslop_core.h"
#ifndef FZ_OWN_LOCK
void plat_lock(void) { }
void plat_unlock(void) { }
#endif
const int snap_plat_here = SNAP_PLAT_NONE;

/* ------------------------------------------------------- the stub platform */
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "fuzz: die() reached: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    /* die() during a run is a guest-triggered VMM exit: report it as a crash */
    abort();
}
void kick(void) { }
/* snapshots' per-vCPU state (src/core/vslop_snap.c): not fuzzed here */
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
static uint64_t fz_now;
uint64_t host_ns(void) { return fz_now; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 16, 3, 12, 34, 56 }; *t = h; }
static uint64_t fz_slept_ms;
void host_sleep_ms(uint32_t ms) { fz_slept_ms += ms; }

/* memory-backed files: 0 hd, 1 cd, 2 fd, 3 hd as VDI */
typedef struct { uint8_t *p; uint64_t n, cap; } MemFile;
static MemFile fz_file[4];
static int fz_ioerr;   /* host_io_error()'s answer */
/* only the VDI hard disk is opened by name (disk_vdi.h's vdi_open()) */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    (void)rw;
    *ro = 0;
    if (strcmp(path, "fuzz.vdi")) return 0;
    *f = 3;
    return 1;
}
uint64_t host_size(HostFile f) { return fz_file[f].n; }
int host_file_id(HostFile f, uint64_t id[2]) { (void)f; (void)id; return 0; }   /* no file ids: a reopen compares sizes and headers only */
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    MemFile *m = &fz_file[f];
    if (off > m->n || n > m->n - off) return 0;
    memcpy(buf, m->p + off, n);
    return 1;
}
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    MemFile *m = &fz_file[f];
    if (off > m->cap || n > m->cap - off) { fz_ioerr = HOST_IO_FULL; return 0; }   /* the "disk" is full */
    memcpy(m->p + off, buf, n);
    if (off + n > m->n) m->n = off + n;
    return 1;
}
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
int host_path_exists(const char *path) { (void)path; return 0; }
/* the disk-safety contract on the memory files: a "full disk" write (past
 * cap) says HOST_IO_FULL, so -werror stop holds the command (case 6 retries
 * it once five seconds of input time have passed); TRIM zeroes */
int host_io_error(void) { int e = fz_ioerr; fz_ioerr = HOST_IO_OK; return e; }
uint64_t host_free_space(const char *path, char *vol, size_t voln) { (void)path; if (vol && voln) vol[0] = 0; return UINT64_MAX; }
int host_punch(HostFile f, uint64_t off, uint64_t n)
{
    MemFile *m = &fz_file[f];
    if (off >= m->n) return 1;
    if (n > m->n - off) n = m->n - off;
    memset(m->p + off, 0, (size_t)n);
    return 1;
}
uint64_t host_alloc_size(HostFile f) { return fz_file[f].n; }
int host_truncate(HostFile f, uint64_t size) { if (size > fz_file[f].cap) return 0; fz_file[f].n = size; return 1; }
int host_flush(HostFile f) { (void)f; return 1; }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
int host_file_private(const char *path) { (void)path; return 1; }

static Regs fz_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
static unsigned fz_msis, fz_injects;
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; fz_msis++; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; hv_msi(addr, data); }
void regs_get(struct Regs *r) { *r = fz_regs; }
void regs_set(const struct Regs *r) { fz_regs = *r; }
int hv_intr_ready(void) { return 1; }
void hv_intr_inject(uint8_t vec) { (void)vec; fz_injects++; }
void hv_intr_window(void) { }
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{ (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
void *host_ram_alloc(uint64_t size)
{
    void *p = calloc(1, (size_t)size);
    if (!p) die("host_ram_alloc");
    return p;
}
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }

/* Host sockets: what the "outside world" sends is queued by the input. */
static uint8_t fz_hrx[4096];
static uint32_t fz_hrx_n, fz_hrx_at;
static int fz_hrx_mode;            /* 0 data, 1 end of stream, 2 error, 3 would block */
static uint8_t fz_poll_mask = 3;
static uint32_t fz_from_ip = 0x08080808u;
static uint16_t fz_from_port = 53;
static int fz_nsock;
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return 100 + (fz_nsock++ & 0xFFFF); }
intptr_t host_udp_open(void) { return 100 + (fz_nsock++ & 0xFFFF); }
static int fz_send_mode;           /* 0 all, 1 part, 2 would block, 3 error */
static uint32_t fz_send_sum;       /* the bytes the last send() saw */
static uint32_t fz_frame_n;        /* the last frame's length (fz_frame, below) */
static uint32_t fz_send_part;
int host_sock_send(intptr_t s, const void *p, int n)
{
    (void)s;
    uint32_t h = 0;   /* every byte read, as send() would (ASan: still there?) */
    for (int i = 0; i < n; i++) h = h * 31 + ((const uint8_t *)p)[i];
    fz_send_sum = h;
    switch (fz_send_mode) {
    case 1: return n > 0 ? (int)(fz_send_part % (uint32_t)n) + 1 : 0;
    case 2: return 0;
    case 3: return -1;
    }
    return n;
}
static int fz_take(void *p, int n)
{
    int k = (int)(fz_hrx_n - fz_hrx_at);
    if (k > n) k = n;
    memcpy(p, fz_hrx + fz_hrx_at, (size_t)k);
    fz_hrx_at += (uint32_t)k;
    return k;
}
int host_sock_recv(intptr_t s, void *p, int n)
{
    (void)s;
    if (fz_hrx_mode == 1) return 0;
    if (fz_hrx_mode == 2) return -2;
    if (fz_hrx_mode == 3 || fz_hrx_at >= fz_hrx_n) return -1;
    return fz_take(p, n);
}
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)ip; (void)port; return n; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    (void)s;
    if (fz_hrx_at >= fz_hrx_n) return -1;
    *ip = fz_from_ip; *port = fz_from_port;
    return fz_take(p, n);
}
/* IPv6 (net_ip6.h): the same fakes; replies from fz_from_ip inside NAT64's 64:ff9b::/96 */
static int fz_route6;   /* host_addr6_check()'s answer, set with the other socket knobs */
intptr_t host_tcp_connect6(const uint8_t ip[16], uint16_t port) { (void)ip; (void)port; return fz_route6 & 8 ? -2 : 100 + (fz_nsock++ & 0xFFFF); }
intptr_t host_udp_open6(void) { return 100 + (fz_nsock++ & 0xFFFF); }
int host_sock_sendto6(intptr_t s, const void *p, int n, const uint8_t ip[16], uint16_t port) { (void)s; (void)p; (void)ip; (void)port; return fz_route6 & 8 ? -2 : n; }
int host_sock_recvfrom6(intptr_t s, void *p, int n, uint8_t ip[16], uint16_t *port)
{
    (void)s;
    if (fz_hrx_at >= fz_hrx_n) return -1;
    static const uint8_t wkp[12] = { 0, 0x64, 0xFF, 0x9B };
    memcpy(ip, wkp, 12);
    ip[12] = (uint8_t)(fz_from_ip >> 24); ip[13] = (uint8_t)(fz_from_ip >> 16); ip[14] = (uint8_t)(fz_from_ip >> 8); ip[15] = (uint8_t)fz_from_ip;
    if ((fz_from_ip >> 24) == 127) { memset(ip, 0, 16); ip[15] = 1; }   /* ::1 */
    *port = fz_from_port;
    return fz_take(p, n);
}
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { (void)s; }
/* control.h / net/usbip.h (the USB/IP client, src/dev/usb_pass.c): no server here */
intptr_t host_tcp_connect_wait(uint32_t ip, uint16_t port, int ms) { (void)ip; (void)port; (void)ms; return -1; }
int host_recv_wait(intptr_t s, void *p, int n, int ms) { (void)s; (void)p; (void)n; (void)ms; return 0; }
int host_send_all(intptr_t s, const void *p, size_t n) { (void)s; (void)p; (void)n; return 0; }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    (void)s;
    int r = 0;
    for (int i = 0; i < n; i++) { got[i] = (uint8_t)((want[i] & fz_poll_mask) | (fz_poll_mask & 4)); if (got[i]) r++; }
    return r;
}
uint32_t host_dns_server(void) { return 0x08080808u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return 0; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max)
{
    if (fz_hrx_at >= fz_hrx_n) return -1;
    *ip = fz_from_ip;
    return fz_take(icmp, max);
}
int host_ping_busy(void) { return 0; }
int host_addr_is_local(uint32_t ip) { (void)ip; return 0; }
int host_addr6_check(const uint8_t ip[16]) { (void)ip; return (fz_route6 & 7) == 7 ? -1 : fz_route6 & 7; }
int host_random(void *p, size_t n) { memset(p, 0x5A, n); return 1; }
/* The NAT's sender thread: NET pretends one started and plays its part
 * itself (fz_job_*); E1000E has none, so sends run on the "vCPU". */
#if defined(FZ_NET)
int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 1; }
#else
int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }
#endif
void *host_event_new(void) { static int e; return &e; }
void host_event_set(void *e) { (void)e; }
void host_event_wait(void *e, uint32_t ms) { (void)e; (void)ms; }
static NuJob fz_job;
static int fz_job_held;
static uint32_t fz_job_sum;
static uint32_t fz_sum(const uint8_t *p, uint32_t n) { uint32_t h = 0; for (uint32_t i = 0; i < n; i++) h = h * 31 + p[i]; return h; }
static void fz_job_take(void)
{
    if (fz_job_held || !(fz_job_held = nu_job_take(&fz_job))) return;
    fz_job_sum = fz_sum(fz_job.p, fz_job.k);
}
/* The send happens here, after whatever ran since the take: the bytes must
 * still be there and unchanged (nothing may write the range a job holds). */
static void fz_job_finish(void)
{
    if (!fz_job_held) return;
    fz_job_held = 0;
    int r = nu_job_send(&fz_job);
    if (fz_send_sum != fz_job_sum) { fprintf(stderr, "fuzz: a sender job's bytes changed under it\n"); abort(); }
    nu_job_done(&fz_job, r, 1000);
}

/* ------------------------------------------------------------ the machine */
#define FZ_RAM_LOW  (2u << 20)
#define FZ_RAM_HIGH (64u << 10)
#define FZ_HD_SIZE  (256u << 10)
#define FZ_CD_SIZE  (512u << 10)
#define FZ_FD_SIZE  163840u
#define FZ_VDI_CAP  (1u << 20)
static uint8_t *fz_tmpl[4];
static uint64_t fz_tmpl_n[4];

static void fz_file_init(int i, uint64_t size, uint64_t cap)
{
    fz_file[i].p = calloc(1, (size_t)cap);
    fz_tmpl[i] = calloc(1, (size_t)cap);
    fz_file[i].cap = cap;
    fz_tmpl_n[i] = size;
}
/* A small dynamic VDI: 4 blocks of 64 KB, blocks 0 and 2 allocated, 3 zero. */
static void fz_make_vdi(uint8_t *p)
{
    uint32_t v;
#define P32(o, x) (v = (x), memcpy(p + (o), &v, 4))
    P32(0x40, 0xBEDA107Fu); P32(0x44, 0x00010001u); P32(0x4C, 1);
    P32(0x154, 0x200); P32(0x158, 0x400);
    P32(0x170, 4u << 16); P32(0x174, 0);
    P32(0x178, 1u << 16); P32(0x17C, 0); P32(0x180, 4); P32(0x184, 2);
    P32(0x200, 0); P32(0x204, 0xFFFFFFFFu); P32(0x208, 1); P32(0x20C, 0xFFFFFFFEu);
#undef P32
    for (uint32_t i = 0; i < 2u << 16; i++) p[0x400 + i] = (uint8_t)(i * 7 + (i >> 9));
}

static void fz_tx_none(uint8_t c) { (void)c; }
static void fz_init_once(void)
{
    ram_size = FZ_RAM_LOW; ram_high = FZ_RAM_HIGH;
#if defined(FZ_AHCI)
    g_ahci = 1;
#else
    g_ahci = 0;
#endif
#if defined(FZ_E1000E) || defined(FZ_NET)
    g_net = 1; g_net_nohost = 0;   /* 10.0.2.2 open, as before 2026-12-18; inputs may change it (case 2) */
#endif
#if defined(FZ_XHCI)
    g_usb = 1;
#endif
#if defined(FZ_FWCFG)
    fw_size = 128u << 10;
    fw_img = calloc(1, fw_size);
    for (uint32_t i = 0; i < fw_size; i++) fw_img[i] = (uint8_t)(i * 31 + 7);
#endif
#if defined(FZ_TPM)
    g_tpm_path = "fuzz-tpm-state";
#endif
    ram = malloc((size_t)ram_size + ram_high + fw_size);
    fw_mem = fw_size ? ram + ram_size + ram_high : NULL;
    /* disk images: a pattern, so reads are not all zero */
    fz_file_init(0, FZ_HD_SIZE, FZ_HD_SIZE);
    fz_file_init(1, FZ_CD_SIZE, FZ_CD_SIZE);
    fz_file_init(2, FZ_FD_SIZE, FZ_FD_SIZE);
    fz_file_init(3, 0x400 + (2u << 16), FZ_VDI_CAP);
    for (uint32_t i = 0; i < FZ_HD_SIZE; i++) fz_tmpl[0][i] = (uint8_t)(i ^ (i >> 9));
    for (uint32_t i = 0; i < FZ_CD_SIZE; i++) fz_tmpl[1][i] = (uint8_t)(i * 3 ^ (i >> 11));
    for (uint32_t i = 0; i < FZ_FD_SIZE; i++) fz_tmpl[2][i] = (uint8_t)(i * 5 ^ (i >> 9));
    fz_make_vdi(fz_tmpl[3]);
    hd.h = 0; hd.ssz = 512; hd.nsec = FZ_HD_SIZE / 512; hd.present = 1; hd_geom(&hd);
    cd.h = 1; cd.ssz = 2048; cd.nsec = FZ_CD_SIZE / 2048; cd.present = 1; cd.ro = 1; cd.drive = 1;
    fd_user.h = 2; fd_user.ssz = 512; fd_user.nsec = FZ_FD_SIZE / 512; fd_user.present = 1; fd_geom(&fd_user);
    legacy_devices_register();
}

/* Device state that machine_reset() leaves alone (a real VM keeps it across
 * a guest reset; here every input starts from the same state). */
static void fz_reset_misc(void)
{
    memset(cmos, 0, sizeof cmos);
    cmos[0x0A] = 0x26; cmos[0x0B] = 0x02; cmos[0x0D] = 0x80;
    cmos_idx = 0; rtc_per_next = rtc_upd_next = 0; rtc_irq_at = 0;
    memset(&com1, 0, sizeof com1);
    for (int i = 0; i < 3; i++) { memset(&pit_ctr[i], 0, sizeof pit_ctr[i]); pit_ctr[i].rl = 3; pit_ctr[i].t0 = fz_now; }
    port61 = 0; port61_t0 = fz_now;
    acc_dx = acc_dy = m_btn = 0; m_last_btn = 0;
    vga_mode = 3; blink_on = 1;
    memset(&ahci.p, 0, sizeof ahci.p);
    fz_hrx_n = fz_hrx_at = 0; fz_hrx_mode = 0; fz_poll_mask = 3;
    fz_from_ip = 0x08080808u; fz_from_port = 53;
    fz_send_mode = 0; fz_send_part = 0; fz_frame_n = 0;
    nu.ip_id = 0; nu.t_poll = 0; nu.iss_seed = 1;   /* connections: freed by net_backend_reset() */
}

static void fz_machine_reset(int vdi)
{
    fz_now = 1000000000ull;
    disk_hold = DG_RUN;   /* a write the last input left held */
    for (int i = 0; i < 4; i++) { memcpy(fz_file[i].p, fz_tmpl[i], (size_t)fz_tmpl_n[i]); fz_file[i].n = fz_tmpl_n[i]; }
    vdi_release_all();
    hd.vdi = NULL; hd.ro = 0;
    hd.h = 0; hd.nsec = FZ_HD_SIZE / 512;
    if (vdi && !vdi_open(&hd, "fuzz.vdi", 1)) abort();
    hd_geom(&hd);
    fz_reset_misc();
    memset(&fz_regs, 0, sizeof fz_regs);
    ATOM_XCHG(&g_reset, 0);
    machine_reset();
    /* A firmware or OS would place the BARs and turn bus mastering on; do it
     * so the fuzzer starts with working devices (it can still undo both). */
    pci_bios_place();
    for (int n = 0; n < pci_nfns; n++) {
        pci_fns[n].cfg[0x04] |= 7;
        if (pci_fns[n].cfg_written) pci_fns[n].cfg_written(&pci_fns[n]);
    }
}

/* ---------------------------------------------------------- input reading */
typedef struct { const uint8_t *p; size_t n; } In;
static int in_left(const In *in) { return in->n > 0; }
static uint8_t u8(In *in) { if (!in->n) return 0; in->n--; return *in->p++; }
static uint16_t u16(In *in) { uint16_t a = u8(in); return (uint16_t)(a | u8(in) << 8); }
static uint32_t u32(In *in) { uint32_t a = u16(in); return a | (uint32_t)u16(in) << 16; }
static uint64_t u64(In *in) { uint64_t a = u32(in); return a | (uint64_t)u32(in) << 32; }

/* ------------------------------------------------------ what can be reached */
typedef struct { uint16_t base, size; } PortRange;
uint16_t pm_base(void);
static uint16_t fz_bm_base(void) { return pci_ide ? pci_io_bar(pci_ide, 0x20) : 0; }
static int fz_ports(PortRange *r)
{
    int n = 0;
#define PR(b, s) do { r[n].base = (uint16_t)(b); r[n].size = (uint16_t)(s); n++; } while (0)
    PR(0xCF8, 8);                                   /* PCI configuration: every target */
#if defined(FZ_LEGACY)
    PR(0x20, 2); PR(0xA0, 2); PR(0x40, 4); PR(0x61, 1); PR(0x70, 2); PR(0x60, 1); PR(0x64, 1);
    PR(0x3F8, 8); PR(0x3D4, 2); PR(0x3DA, 1); PR(0x3C0, 16); PR(0x1CE, 3); PR(pm_base(), 64);
#endif
#if defined(FZ_IDE)
    PR(0x1F0, 8); PR(0x3F6, 1); PR(0x170, 8); PR(0x376, 1); PR(fz_bm_base(), 16);
#endif
#if defined(FZ_E1000E)
    PR(e1k.fn ? pci_bar_addr(e1k.fn, 2) : 0, 32);
#endif
#if defined(FZ_FWCFG)
    PR(0x510, 12);
#endif
#undef PR
    return n;
}
typedef struct { uint64_t base; uint32_t size; } MmioRange;
static int fz_mmio(MmioRange *r)
{
    int n = 0;
#define MR(b, s) do { r[n].base = (b); r[n].size = (s); n++; } while (0)
#if defined(FZ_LEGACY)
    MR(IOAPIC_BASE, 0x1000); MR(vga.pci ? pci_bar_addr(vga.pci, 2) : 0, VGA_MMIO_SIZE);
#endif
#if defined(FZ_AHCI)
    MR(ahci.pci ? pci_bar_addr(ahci.pci, 5) : 0, AHCI_BAR);
#endif
#if defined(FZ_E1000E)
    MR(e1k.fn ? pci_bar_addr(e1k.fn, 0) : 0, E1K_MMIO_SIZE);
#endif
#if defined(FZ_XHCI)
    MR(xhci.base, XHCI_BAR);
#endif
#if defined(FZ_TPM)
    MR(TPM_MMIO_BASE, 0x5000);
#endif
#undef MR
    return n;
}

static uint32_t fz_render_buf[1 << 20];
static void fz_render(void)
{
    int w, h;
    if (vga_fb_mode(&w, &h) && (uint64_t)w * (uint64_t)h <= (1u << 20)) vga_fb_render(fz_render_buf, w, h);
    for (int i = 0; i < 2000; i++) fz_render_buf[i] = disp_cell(i);
    int row, col;
    disp_cursor(&row, &col);
}

static uint8_t fz_frame[20000];
static void fz_extra(In *in)
{
    uint8_t sub = u8(in);
    (void)sub;
#if defined(FZ_LEGACY)
    switch (sub % 6) {
    case 0: kbd_push(u16(in)); break;
    case 1: { uint8_t sc = u8(in), ext = u8(in), down = u8(in); kbd_raw(sc, ext & 1, down & 1, u16(in)); break; }
    case 2: acc_dx += (int8_t)u8(in); acc_dy += (int8_t)u8(in); m_btn = u8(in) & 7; m_en = 1; mouse_flush(); break;
    case 3: com1_push(u8(in)); break;
    case 4: fz_render(); break;
    case 5: { Regs r = fz_regs; int v = u8(in) & 1 ? 0x09 : 0x74; bios_trap(&r, v); break; }
    }
#elif defined(FZ_E1000E) || defined(FZ_NET)
    switch (sub % 8) {
    case 0: {   /* a frame from the guest, straight into the NAT */
        uint32_t n = u16(in) % sizeof fz_frame;
        for (uint32_t i = 0; i < n; i++) fz_frame[i] = u8(in);
        fz_frame_n = n;
        net_backend_tx(fz_frame, n);
        if (n & 1) net_backend_flush();   /* else the next poll's */
        break; }
    case 1: {   /* the outside world sends something */
        fz_hrx_mode = u8(in) & 3;
        uint32_t n = u16(in) % sizeof fz_hrx;
        for (uint32_t i = 0; i < n; i++) fz_hrx[i] = u8(in);
        fz_hrx_n = n; fz_hrx_at = 0;
        break; }
    case 2: {   /* which sockets have something; bits 3-4: -net user,host / restrict=internet */
        uint8_t b = u8(in);
        fz_poll_mask = b & 7; g_net_nohost = !(b & 8); g_net_restrict = (b >> 4) & 1;
        if (b & 0x20) g_net_restrict = (b >> 6) & 3;   /* any restrict= mode */
        fz_route6 = (b >> 6) | ((b & 0x20) ? 0 : 8 * ((b >> 7) & 1));   /* IPv6: what the host says of an address, no route */
        break; }
    case 3: fz_from_ip = u32(in); fz_from_port = u16(in); break;
    case 4: {   /* a frame from the backend to the card */
        uint32_t n = u16(in) % sizeof fz_frame;
        for (uint32_t i = 0; i < n; i++) fz_frame[i] = u8(in);
        e1k_receive(fz_frame, n);
        break; }
    case 5: fz_job_take(); break;   /* the sender takes the next job (NET) */
    case 6:                         /* how the host takes sends from now on; the sender's job ends */
        fz_send_mode = u8(in) & 3; fz_send_part = u16(in);
        fz_job_finish();
        break;
    case 7: {   /* the last frame again, k times, each with the TCP sequence number moved past
                 * the one before: a bulk upload (rings that grow) from a short input */
        uint32_t k = u8(in), n = fz_frame_n;
        if (n < 54 || fz_frame[12] != 8 || fz_frame[13] != 0 || fz_frame[23] != 6) break;
        uint32_t ihl = (fz_frame[14] & 15u) * 4, tl = (uint32_t)fz_frame[16] << 8 | fz_frame[17];
        if (ihl < 20 || 14 + ihl + 20 > n || tl > n - 14 || tl < ihl + 20) break;
        uint8_t *t = fz_frame + 14 + ihl;
        uint32_t thl = (uint32_t)(t[12] >> 4) * 4;
        if (thl < 20 || ihl + thl > tl) break;
        uint32_t pay = tl - ihl - thl;
        for (uint32_t i = 0; i < k; i++) {
            uint32_t seq = ((uint32_t)t[4] << 24 | (uint32_t)t[5] << 16 | (uint32_t)t[6] << 8 | t[7]) + pay;
            t[4] = (uint8_t)(seq >> 24); t[5] = (uint8_t)(seq >> 16); t[6] = (uint8_t)(seq >> 8); t[7] = (uint8_t)seq;
            net_backend_tx(fz_frame, n);
            if (i & 1) net_backend_flush();
        }
        break; }
    }
#elif defined(FZ_XHCI)
    switch (sub % 3) {
    case 0: { int x = (int16_t)u16(in), y = (int16_t)u16(in), b = u8(in); usb_tablet_event(x, y, b, (int8_t)u8(in)); break; }
    case 1: { uint8_t sc = u8(in), ext = u8(in); usb_kbd_scan(sc, ext & 1, u8(in) & 1); break; }
    case 2: usb_kbd_keyword(u16(in)); break;
    }
#elif defined(FZ_BIOS)
    {   /* a BIOS call: real-mode registers, then the INT */
        static const uint8_t vecs[] = { 0x08, 0x09, 0x10, 0x11, 0x12, 0x13, 0x15, 0x16, 0x18, 0x1A, 0x74, 0x00, 0x06 };
        Regs r = fz_regs;
        int vec = vecs[sub % sizeof vecs];
        r.rax = u16(in); r.rbx = u16(in); r.rcx = u16(in); r.rdx = u16(in);
        r.rsi = u16(in); r.rdi = u16(in); r.rbp = u16(in); r.rsp = u16(in);
        set_seg(&r.es, u16(in)); set_seg(&r.ds, u16(in)); set_seg(&r.ss, u16(in)); set_seg(&r.cs, 0xF000);
        r.rip = 0x100 + (uint64_t)vec * 8 + 2;
        r.rfl = 0x202;
        bios_trap(&r, vec);
        fz_regs = r;
        }
#endif
}

static int fz_resets;
static void fz_run(In *in)
{
    PortRange pr[24];
    MmioRange mr[8];
    for (int ops = 0; ops < 1000 && in_left(in); ops++) {
        uint8_t op = u8(in);
        switch (op % 10) {
        case 0: case 1: {   /* port out / in */
            int n = fz_ports(pr);
            uint8_t sel = u8(in), off = u8(in), szb = u8(in);
            PortRange *r = &pr[sel % n];
            uint16_t port = (uint16_t)(r->base + off % (r->size ? r->size : 1));
            int sz = 1 << (szb & 3); if (sz > 4) sz = 4;
            uint32_t v = op % 10 == 0 ? u32(in) : 0;
#if defined(FZ_AVOID_KNOWN) && defined(FZ_IDE)
            /* SEC-003 (empty slave selected mid-command) ends most inputs;
             * this variant keeps the master selected to get past it. */
            if (op % 10 == 0 && (port == 0x1F6 || port == 0x176)) v &= ~0x10u;
#endif
            if (op % 10 == 0) bus_out(port, sz, v); else (void)bus_in(port, sz);
            break; }
        case 2: case 3: {   /* MMIO write / read */
            int n = fz_mmio(mr);
            uint8_t sel = u8(in);
            uint32_t off = u32(in);
            int sz = 1 << (u8(in) & 3);
            if (!n) { if (op % 10 == 2) (void)u64(in); break; }
            MmioRange *r = &mr[sel % n];
            uint64_t a = r->base + off % r->size;
            if (op % 10 == 2) mmio_write(a, sz, u64(in)); else (void)mmio_read(a, sz);
            break; }
        case 4: {   /* guest RAM write */
            uint32_t a = u32(in) % (ram_size + (uint32_t)ram_high);
            uint32_t n = u8(in);
            for (uint32_t i = 0; i < n; i++) { uint8_t b = u8(in); if (a + i < ram_size + ram_high) ram[a + i] = b; }
            break; }
        case 5: fz_now += (uint64_t)u32(in) * 1000u; break;
        case 6: machine_poll(); disk_guard_park(); inject(); break;   /* + a held disk write's retry, when due */
        case 7: fz_extra(in); break;
        case 8: case 9: {   /* PCI configuration space of function n */
            uint8_t fn = u8(in), off = u8(in), szb = u8(in);
            if (!pci_nfns) break;
            PciFn *f = &pci_fns[fn % pci_nfns];
            int sz = 1 << (szb & 3); if (sz > 4) sz = 4;
            uint32_t v = op % 10 == 8 ? u32(in) : 0;
            bus_out(0xCF8, 4, 0x80000000u | (uint32_t)f->dev << 11 | (uint32_t)f->fn << 8 | (off & 0xFCu));
            if (op % 10 == 8) bus_out((uint16_t)(0xCFC + (off & 3)), sz, v); else (void)bus_in((uint16_t)(0xCFC + (off & 3)), sz);
            break; }
        }
        if (ATOM_XCHG(&g_reset, 0) && fz_resets++ < 2) fz_machine_reset(hd.vdi != NULL);
    }
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc; (void)argv;
    com1_tx = fz_tx_none;
    fz_init_once();
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    In in = { data, size };
    uint8_t flags = u8(&in);
    fz_resets = 0;
    fz_job_finish();   /* the last input's job, if it held one (as the thread would end it) */
    fz_machine_reset(flags & 1);
    /* guest RAM: tiled with a pattern from the input, so DMA structures at
     * any address the fuzzer guesses hold fuzzer data */
    uint32_t tl = u16(&in) % 1025;
    if (tl) {
        uint8_t tile[1024];
        for (uint32_t i = 0; i < tl; i++) tile[i] = u8(&in);
        uint64_t total = (uint64_t)ram_size + ram_high;
        for (uint64_t a = (flags & 2) ? 0x100000 : 0; a < total; a += tl)
            memcpy(ram + a, tile, (size_t)(total - a < tl ? total - a : tl));
    }
    fz_run(&in);
    return 0;
}
