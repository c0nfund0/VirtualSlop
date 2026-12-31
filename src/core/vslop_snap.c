/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslop_snap.c - see vslop_snap.h. */
#include "dev/dev_cpuhp.h"
#include "core/vslop_snap.h"
#include "disk/disk_guard.h"
#include "core/guest_mem.h"
#include "core/doorbell.h"
#include "core/boot_trace.h"
#include "dev/pic_pit.h"
#include "dev/cmos.h"
#include "dev/i8042.h"
#include "dev/uart.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "dev/dev_ata.h"
#include "dev/dev_ahci.h"
#include "dev/dev_pm.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_tpm.h"
#include "dev/dev_fwcfg.h"
#include "dev/dev_vga.h"
#include "dev/dev_e1000e.h"
#include "dev/dev_xhci.h"
#include "dev/dev_virtiofs.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_serial.h"
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio_blk.h"
#include "dev/dev_virtio_mem.h"
#include "core/vslop_snap_dev.h"
#include "dev/dev_fw.h"
#include "core/options.h"
#include "core/cpu_hyperv.h"
const char *g_snapdir = ".";
const SnapHvOps *snap_hv_ops;
const SnapNestOps *snap_nest_ops;
/* snap_fmt.h's Hyper-V sizes match core/cpu_hyperv.h: a negative array size
   stops the build otherwise (MSVC's C mode here has no _Static_assert). */
typedef char snap_hv_sizes_match[SNAP_HV_MSR_MAX >= HV_SNAP_NMSRS && SNAP_HV_NBLOBS == HV_NBLOBS &&
                                 SNAP_HV_BLOB_MAX == HV_SNAP_BLOB_MAX ? 1 : -1];
int snap_name_ok(const char *s, size_t n)
{
    if (!n || n > 200) return 0;
    if (n == 1 && s[0] == '.') return 0;
    if (n == 2 && s[0] == '.' && s[1] == '.') return 0;
    if (s[n - 1] == '.' || s[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] == '/' || s[i] == '\\' || s[i] == ':' || s[i] == 0) return 0;
    size_t base_n = 0;
    while (base_n < n && s[base_n] != '.') base_n++;
    while (base_n > 0 && s[base_n - 1] == ' ') base_n--;   /* trailing spaces before the dot (or the end) */
    if (base_n > 0 && base_n <= 7) {
        char up[8];
        for (size_t i = 0; i < base_n; i++) {
            char c = s[i];
            up[i] = (char)(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
        }
        up[base_n] = 0;
        static const char *const win_dev[] = {
            "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$",
            "COM0", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
            "LPT0", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
        };
        for (size_t i = 0; i < sizeof win_dev / sizeof win_dev[0]; i++)
            if (!strcmp(up, win_dev[i])) return 0;
    }
    return 1;
}
/* 1 = ok, *out holds the joined path; 0 = name rejected or too long. */
int snap_path(const char *name, size_t n, char *out, size_t outn)
{
    if (!snap_name_ok(name, n)) return 0;
    size_t dn = strlen(g_snapdir);
    if (dn + 1 + n + 1 > outn) return 0;
    memcpy(out, g_snapdir, dn);
    out[dn] = '/';
    memcpy(out + dn + 1, name, n);
    out[dn + 1 + n] = 0;
    return 1;
}

/* One CPU's section. `s` came from cpu_state_get() (here, or on the CPU's
 * own thread: see snap_build()). hv (format 6, -hyperv): followed by the
 * CPU's Hyper-V state - u32 count, (u32 MSR, u64 value) pairs, then each
 * of the hypervisor's blocks as u32 length + bytes. nest (format 7): then
 * the guest hypervisor's state - u32 count, (u32 MSR, u64 value) pairs of
 * SNAP_NEST_MSRS, u32 length + the platform's nested-state block (0: this
 * CPU has none). */
static void snap_save_cpu(SnapBuf *out, int cpu, const CpuState *sp, int hv, int nest)
{
    const CpuState *s = sp;
    SnapBuf b = { 0 };
    snap_pu32(&b, (uint32_t)cpu);
    for (int i = 0; i < 16; i++) snap_pu64(&b, s->gpr[i]);
    snap_pu64(&b, s->rip); snap_pu64(&b, s->rflags);
    snap_pu64(&b, s->cr0); snap_pu64(&b, s->cr2); snap_pu64(&b, s->cr3);
    snap_pu64(&b, s->cr4); snap_pu64(&b, s->cr8); snap_pu64(&b, s->efer);
    for (int i = 0; i < 6; i++) snap_put_seg(&b, &s->seg[i]);
    snap_put_seg(&b, &s->ldtr); snap_put_seg(&b, &s->tr);
    snap_pu64(&b, s->gdtr_base); snap_pu64(&b, s->idtr_base);
    snap_pu16(&b, s->gdtr_limit); snap_pu16(&b, s->idtr_limit);
    for (int i = 0; i < 4; i++) snap_pu64(&b, s->dr[i]);
    snap_pu64(&b, s->dr6); snap_pu64(&b, s->dr7);
    snap_pu8(&b, (uint8_t)s->halted);
    snap_pu8(&b, s->plat);
    snap_pu64(&b, s->xcr0);
    uint32_t nm = s->nmsr > SNAP_MSR_MAX ? SNAP_MSR_MAX : s->nmsr;
    snap_pu32(&b, nm);
    for (uint32_t i = 0; i < nm; i++) { snap_pu32(&b, s->msr_idx[i]); snap_pu64(&b, s->msr_val[i]); }
    uint32_t ln = s->lapic_n > SNAP_LAPIC_MAX ? 0 : s->lapic_n;
    uint32_t xn = s->xsave_n > SNAP_XSAVE_MAX ? 0 : s->xsave_n;
    uint32_t en = s->ev_n > SNAP_EV_MAX ? 0 : s->ev_n;
    snap_pu32(&b, ln); snap_put(&b, s->lapic, ln);
    snap_pu32(&b, xn); snap_put(&b, s->xsave, xn);
    snap_pu32(&b, en); snap_put(&b, s->ev, en);
    if (hv) {
        uint32_t hn = s->hv_n > SNAP_HV_MSR_MAX ? SNAP_HV_MSR_MAX : s->hv_n;
        snap_pu32(&b, hn);
        for (uint32_t i = 0; i < hn; i++) { snap_pu32(&b, s->hv_idx[i]); snap_pu64(&b, s->hv_val[i]); }
        for (int k = 0; k < SNAP_HV_NBLOBS; k++) {
            uint32_t bn = s->hv_blob_n[k] > SNAP_HV_BLOB_MAX ? 0 : s->hv_blob_n[k];
            snap_pu32(&b, bn); snap_put(&b, s->hv_blob[k], bn);
        }
    }
    if (nest) {
        uint32_t xn = s->nx_n > SNAP_NEST_MSR_MAX ? SNAP_NEST_MSR_MAX : s->nx_n;
        snap_pu32(&b, xn);
        for (uint32_t i = 0; i < xn; i++) { snap_pu32(&b, s->nx_idx[i]); snap_pu64(&b, s->nx_val[i]); }
        uint32_t nn = s->nest_n > SNAP_NEST_MAX ? 0 : s->nest_n;
        snap_pu32(&b, nn); snap_put(&b, s->nest, nn);
    }
    snap_section(out, SNAP_T_CPU, &b);
}
/* A CPU section's Hyper-V part (format 6), from an untrusted file: every
 * MSR one this machine's -hyperv features have, each once, with a value
 * the guest could have written (hv_snap_msr_ok()); the hypervisor's
 * blocks only from WHP, each of a size it gives (hv_snap_blob_ok()). */
static int snap_load_cpu_hv(SnapRd *r, uint32_t cpu, CpuState *s)
{
    if (!snap_gu32(r, &s->hv_n) || s->hv_n > SNAP_HV_MSR_MAX) return 0;
    for (uint32_t i = 0; i < s->hv_n; i++) {
        uint64_t old;
        uint32_t idx;
        if (!snap_gu32(r, &idx) || snap_hv_find(s, idx, &old)) return 0;   /* an MSR twice: damaged */
        s->hv_idx[i] = idx;
        if (!snap_gu64(r, &s->hv_val[i])) return 0;
        if (!hv_snap_msr_ok(idx, s->hv_val[i], vm_opts.hyperv))
            return snap_fail("the snapshot's Hyper-V state is damaged (CPU %u, MSR %08X = %016llX)", cpu, idx,
                             (unsigned long long)s->hv_val[i]);
    }
    for (int k = 0; k < SNAP_HV_NBLOBS; k++) {
        uint32_t n;
        if (!snap_gu32(r, &n) || !hv_snap_blob_ok(k, n, vm_opts.hyperv) || (n && s->plat == SNAP_PLAT_KVM) ||
            !snap_get(r, s->hv_blob[k], n))
            return snap_fail("the snapshot's Hyper-V state is damaged (CPU %u, block %d)", cpu, k);
        s->hv_blob_n[k] = n;
    }
    return 1;
}
/* Nested virtualization (format 7): the bits that say a guest hypervisor
 * holds state, and the layouts of the platforms' nested-state blocks that
 * are checked here (the rest is the host's to check: KVM_SET_NESTED_STATE,
 * WHvSetVirtualProcessorState refuse what they do not take, and a load
 * tries it before anything changes: snap_nest_ops->try_set). */
#define SNAP_CR4_VMXE  (1ull << 13)
#define SNAP_EFER_SVME (1ull << 12)
/* linux/kvm.h struct kvm_nested_state: u16 flags, u16 format, u32 size,
 * a 120-byte header (VMX: u64 vmxon_pa, u64 vmcs12_pa, ...; SVM: u64
 * vmcb_pa), then the data - VMX: vmcs12 and shadow vmcs12, 4 KB each when
 * present; SVM: the vmcb12, 4 KB, in guest mode. */
#define KVMN_HDR 128u
#define KVMN_PAGE 4096u
#define KVMN_FMT_VMX 0
#define KVMN_FMT_SVM 1
#define KVMN_GUEST_MODE  0x0001u
#define KVMN_RUN_PENDING 0x0002u
#define KVMN_EVMCS       0x0004u
#define KVMN_MTF_PENDING 0x0008u
#define KVMN_GIF_SET     0x0100u
/* WinHvPlatformDefs.h WHV_X64_NESTED_STATE (Windows SDK 10.0.26100;
 * mingw-w64 master, 2026-12): 8192 bytes, UINT32 Vendor
 * (WHvNestedStateTypeVmx 0, ...Svm 1), then a UINT32 of flags - VMX: 6
 * defined (GuestMode, Vmxon, CurrentVmcsValid, VmEntryPending,
 * VmcsEnlightened, EnlightenedVmEntry), SVM: 4 (GuestMode,
 * VmEntryPending, HostSaveGpaValid, CurrentVmcbValid); the others must
 * be 0. */
#define WHPN_SIZE 8192u
static uint32_t snap_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void snap_wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint64_t snap_le64(const uint8_t *p) { return (uint64_t)snap_le32(p) | (uint64_t)snap_le32(p + 4) << 32; }
int snap_nest_check(uint32_t cpu, const CpuState *s)
{
    for (uint32_t i = 0; i < s->nx_n; i++) {
        uint32_t idx = s->nx_idx[i];
        uint64_t v = s->nx_val[i];
        int known = 0;
        for (int k = 0; k < SNAP_NEST_NMSRS; k++) known |= SNAP_NEST_MSRS[k] == idx;
        for (uint32_t j = 0; j < i; j++) known &= s->nx_idx[j] != idx;   /* each once */
        if (!known || (idx == 0xC0010117u && (v & 0xFFF || v >> 52)) ||  /* VM_HSAVE_PA: a page below 2^52 */
            (idx == 0xC0010114u && v >> 5))                             /* VM_CR: bits 0-4 */
            return snap_fail("the snapshot's nested virtualization state is damaged (CPU %u, MSR %08X = %016llX)",
                             cpu, idx, (unsigned long long)v);
    }
    int virt = (s->cr4 & SNAP_CR4_VMXE) || (s->efer & SNAP_EFER_SVME);
    if (!s->nest_n) {
        if (virt) return snap_fail("the snapshot is damaged: CPU %u has %s on and no state of its hypervisor", cpu,
                                   (s->cr4 & SNAP_CR4_VMXE) ? "VMX" : "SVM");
        return 1;
    }
    const uint8_t *p = s->nest;
    uint32_t n = s->nest_n;
    int ok = 0;
    if (s->plat == SNAP_PLAT_KVM && n >= KVMN_HDR) {
        uint32_t flags = (uint32_t)p[0] | (uint32_t)p[1] << 8, fmt = (uint32_t)p[2] | (uint32_t)p[3] << 8;
        uint32_t size = snap_le32(p + 4);
        if (fmt == KVMN_FMT_VMX)
            ok = !(flags & ~(KVMN_GUEST_MODE | KVMN_RUN_PENDING | KVMN_EVMCS | KVMN_MTF_PENDING)) &&
                 (n == KVMN_HDR || n == KVMN_HDR + KVMN_PAGE || n == KVMN_HDR + 2 * KVMN_PAGE) &&
                 (!(flags & KVMN_GUEST_MODE) || snap_le64(p + 8) != ~0ull);   /* a nested guest needs VMX operation */
        else if (fmt == KVMN_FMT_SVM)
            ok = !(flags & ~(KVMN_GUEST_MODE | KVMN_RUN_PENDING | KVMN_GIF_SET)) &&
                 (n == KVMN_HDR || n == KVMN_HDR + KVMN_PAGE) && (s->efer & SNAP_EFER_SVME);   /* SVM state: SVME on (also a nested guest's EFER) */
        ok = ok && size == n && (!(flags & (KVMN_RUN_PENDING | KVMN_MTF_PENDING)) || (flags & KVMN_GUEST_MODE));
    } else if (s->plat == SNAP_PLAT_WHP && n == WHPN_SIZE) {
        uint32_t vendor = snap_le32(p), flags = snap_le32(p + 4);
        ok = (vendor == 0 && !(flags >> 6)) || (vendor == 1 && !(flags >> 4));
    }
    if (!ok) return snap_fail("the snapshot's nested virtualization state is damaged (CPU %u, %u bytes)", cpu, n);
    return 1;
}
/* A CPU section's nested part (format 7), from an untrusted file. */
static int snap_load_cpu_nest(SnapRd *r, uint32_t cpu, CpuState *s)
{
    if (!snap_gu32(r, &s->nx_n) || s->nx_n > SNAP_NEST_MSR_MAX) return 0;
    for (uint32_t i = 0; i < s->nx_n; i++)
        if (!snap_gu32(r, &s->nx_idx[i]) || !snap_gu64(r, &s->nx_val[i])) return 0;
    if (!snap_gu32(r, &s->nest_n) || s->nest_n > SNAP_NEST_MAX || !snap_get(r, s->nest, s->nest_n)) return 0;
    return r->i == r->n && snap_nest_check(cpu, s);
}
/* Parses one CPU section into *s (the caller's, zeroed by this); with hv
 * the Hyper-V part follows the rest (format 6, or 7 with HYV0), with nest
 * the nested part (format 7). 0 = bad. */
static int snap_load_cpu(SnapRd *r, uint32_t *cpu_out, CpuState *s, int hv, int nest)
{
    memset(s, 0, sizeof *s);
    uint32_t cpu;
    uint8_t halted, plat;
    if (!snap_gu32(r, &cpu)) return 0;
    for (int i = 0; i < 16; i++) if (!snap_gu64(r, &s->gpr[i])) return 0;
    if (!snap_gu64(r, &s->rip) || !snap_gu64(r, &s->rflags)) return 0;
    if (!snap_gu64(r, &s->cr0) || !snap_gu64(r, &s->cr2) || !snap_gu64(r, &s->cr3) ||
        !snap_gu64(r, &s->cr4) || !snap_gu64(r, &s->cr8) || !snap_gu64(r, &s->efer)) return 0;
    for (int i = 0; i < 6; i++) if (!snap_get_seg(r, &s->seg[i])) return 0;
    if (!snap_get_seg(r, &s->ldtr) || !snap_get_seg(r, &s->tr)) return 0;
    if (!snap_gu64(r, &s->gdtr_base) || !snap_gu64(r, &s->idtr_base)) return 0;
    if (!snap_gu16(r, &s->gdtr_limit) || !snap_gu16(r, &s->idtr_limit)) return 0;
    for (int i = 0; i < 4; i++) if (!snap_gu64(r, &s->dr[i])) return 0;
    if (!snap_gu64(r, &s->dr6) || !snap_gu64(r, &s->dr7) || !snap_gu8(r, &halted)) return 0;
    s->halted = halted;
    if (!snap_gu8(r, &plat) || !snap_gu64(r, &s->xcr0) || !snap_gu32(r, &s->nmsr) || s->nmsr > SNAP_MSR_MAX) return 0;
    s->plat = plat;
    for (uint32_t i = 0; i < s->nmsr; i++)
        if (!snap_gu32(r, &s->msr_idx[i]) || !snap_gu64(r, &s->msr_val[i])) return 0;
    if (!snap_gu32(r, &s->lapic_n) || s->lapic_n > SNAP_LAPIC_MAX || !snap_get(r, s->lapic, s->lapic_n)) return 0;
    if (!snap_gu32(r, &s->xsave_n) || s->xsave_n > SNAP_XSAVE_MAX || !snap_get(r, s->xsave, s->xsave_n)) return 0;
    if (!snap_gu32(r, &s->ev_n) || s->ev_n > SNAP_EV_MAX || !snap_get(r, s->ev, s->ev_n)) return 0;
    if (cpu >= (uint32_t)g_ncpu || cpu >= 64) return 0;
    if (hv && !snap_load_cpu_hv(r, cpu, s)) return 0;
    if (nest && !snap_load_cpu_nest(r, cpu, s)) return 0;
    if (hv && !nest && r->i != r->n) return 0;   /* format 5 sections were never checked for this: kept so */
    *cpu_out = cpu;
    return 1;
}

/* Builds the whole snapshot in memory (snap_save() writes it with one
 * host_save_file() call). RAM goes straight into the output buffer with
 * snap_reserve() (bench report 18:13: one RAM copy, not two). `cpus`: each
 * vCPU's state, as the control port collects it on the CPUs' own threads
 * (g_ncpu entries); NULL reads it here with cpu_state_get() (the tests).
 * The machine must be stopped (every CPU parked). 0 = refused: snap_err
 * says why; *out is untouched. */
/* Nested virtualization (-nested; off by default): a CPU with VMX or SVM
 * switched on (CR4.VMXE, EFER.SVME) holds state of the guest's own
 * hypervisor - the VMXON region and current VMCS, AMD's host save area,
 * and with a nested guest running its VMCS or VMCB, kept in the host
 * hypervisor. Format 7 carries it: the platform reads it with the CPU's
 * state (KVM_GET_NESTED_STATE; WHP's nested-state block) into nest[],
 * and also when the CPU's own registers do not show it (an Intel CPU
 * running a nested guest shows the nested guest's CR4). A CPU with VMX or
 * SVM on and no such state - a host that cannot read it - is refused at
 * save, with how to get out of it. 1 = refused (snap_err says why). */
static int snap_virt_refused(int cpu, const CpuState *s)
{
    if (!(s->cr4 & SNAP_CR4_VMXE) && !(s->efer & SNAP_EFER_SVME)) return 0;
    if (s->nest_n) return 0;
    char why[200];
    why[0] = 0;
    if (snap_nest_ops && snap_nest_ops->can_save) snap_nest_ops->can_save(why, sizeof why);
    snap_fail("CPU %d has %s on: a hypervisor runs in the guest (nested virtualization) and %s; stop it in "
              "the guest (its VMs, then e.g. rmmod kvm_intel / kvm_amd) or start vslop without -nested", cpu,
              (s->cr4 & SNAP_CR4_VMXE) ? "VMX (CR4.VMXE)" : "SVM (EFER.SVME)",
              why[0] ? why : "this vslop cannot save its state on this host");
    return 1;
}

/* Hyper-V enlightenments (-hyperv; off by default): their state is the
 * hypervisor's - the synthetic MSRs, SynIC's pages, the synthetic timers,
 * the partition's reference time. The platform file reads and sets it
 * (snap_hv_ops; format 6); a host where it cannot refuses the save, with
 * what is missing. 1 = refused (snap_err says why). */
static int snap_hyperv_refused(void)
{
    if (!vm_opts.hyperv) return 0;
    char why[160];
    why[0] = 0;
    if (snap_hv_ops && snap_hv_ops->get && snap_hv_ops->set && (!snap_hv_ops->can_save || snap_hv_ops->can_save(why, sizeof why)))
        return 0;
    snap_fail("Hyper-V enlightenments are on (-hyperv) and %s; start vslop without -hyperv to take snapshots",
              why[0] ? why : "this vslop cannot save their state on this host");
    return 1;
}

/* Where block i of the memory added while running is in the guest */
static uint64_t snap_hot_gpa(uint32_t i) { return gpa_hot.base + ((uint64_t)i << gpa_hot.shift); }

/* ram_inline 0: the RAM section's header only (its length, no bytes):
 * snap_save_ex() writes the bytes from guest memory itself; HRM0's (the
 * memory added while running, dev/dev_virtio_mem.h) the same way. */
static int snap_build_cpus(SnapBuf *out, const CpuState *cpus, int ram_inline);
static int snap_build_ex(SnapBuf *out, const CpuState *cpus, int ram_inline)
{
    snap_err[0] = 0;
    if (snap_hyperv_refused()) return 0;
    if (cpus) return snap_build_cpus(out, cpus, ram_inline);
    /* the tests: every CPU's state read here first (the format depends on it) */
    int n = g_ncpu < 64 ? g_ncpu : 64;
    CpuState *tmp = (CpuState *)calloc((size_t)n, sizeof *tmp);
    if (!tmp) return snap_fail("out of memory");
    for (int i = 0; i < n; i++)
        if (cpu_on(i) && !cpu_state_get(i, &tmp[i])) { free(tmp); return snap_fail("cannot read CPU %d's state", i); }
    int ok = snap_build_cpus(out, tmp, ram_inline);
    free(tmp);
    return ok;
}
static int snap_build_cpus(SnapBuf *out, const CpuState *cpus, int ram_inline)
{
    int nest = 0;
    for (int i = 0; i < g_ncpu && i < 64; i++) {
        if (!cpu_on(i)) continue;
        if (snap_virt_refused(i, &cpus[i])) return 0;
        nest |= cpus[i].nest_n != 0;
    }
    if (!snap_dev_check()) return 0;
    snap_save_bad = 0;
    uint64_t now = snap_now_ns ? snap_now_ns : host_ns();   /* as of the CPU states (snap_fmt.h) */
    const int hv = vm_opts.hyperv != 0;   /* format 6 only with -hyperv: other snapshots load in older vslops */
    SnapHvPart hvp;
    memset(&hvp, 0, sizeof hvp);
    if (hv && !snap_hv_ops->get(&hvp)) return snap_fail("cannot read the Hyper-V enlightenments' reference time");
    SnapBuf b = { 0 };
    snap_pu32(&b, SNAP_MAGIC);
    snap_pu32(&b, nest ? SNAP_VERSION_NEST : hv ? SNAP_VERSION_HV : SNAP_VERSION);   /* 7 only with a guest hypervisor's state */
    snap_pu32(&b, ram_size);
    snap_pu64(&b, ram_high);
    uint64_t total = gpa_total();
    snap_pu32(&b, SNAP_T_RAM);
    snap_pu64(&b, total);
    if (total && ram_inline) {
        uint8_t *at = snap_reserve(&b, (size_t)total);
        if (!at) { free(b.p); return snap_fail("out of memory for %llu MB of RAM", (unsigned long long)(total >> 20)); }
        gpa_save_all(at);
    }
    uint32_t hf = 0, hn = 0;
    if (vmem_plugged(&hf, &hn)) {   /* HRM0: the memory added while running, right after RAM0 */
        uint64_t hot = 0;
        for (; vmem_plugged(&hf, &hn); hf += hn) hot += (uint64_t)hn << gpa_hot.shift;
        snap_pu32(&b, SNAP_T_HRAM);
        snap_pu64(&b, vmem_hram_head_len() + hot);
        vmem_hram_head(&b);
        for (hf = 0; ram_inline && vmem_plugged(&hf, &hn); hf += hn) {
            uint64_t n = (uint64_t)hn << gpa_hot.shift;
            uint8_t *at = snap_reserve(&b, (size_t)n);
            if (!at) { free(b.p); return snap_fail("out of memory for %llu MB of RAM", (unsigned long long)(n >> 20)); }
            gpa_read(snap_hot_gpa(hf), at, n);
        }
    }
    snap_save_pic(&b);
    snap_save_pit(&b, now);
    snap_save_port61(&b, now);
    snap_save_cmos(&b, now);
    snap_save_kbd(&b);
    snap_save_uart(&b);
    snap_dev_save_all(&b);
    if (snap_save_bad) { free(b.p); return 0; }   /* a device could not save (snap_err says why) */
    if (hv) {   /* HYV0, before the CPUs: a load sets the reference time before any CPU's timers */
        SnapBuf h = { 0 };
        snap_pu32(&h, vm_opts.hyperv);
        snap_pu8(&h, hvp.plat); snap_pu8(&h, hvp.has_time); snap_pu64(&h, hvp.time);
        snap_section(&b, SNAP_T_HYV, &h);
    }
    for (int i = 0; i < g_ncpu && i < 64; i++) if (cpu_on(i)) snap_save_cpu(&b, i, &cpus[i], hv, nest);
    if (!b.p) return snap_fail("out of memory");
    *out = b;
    return 1;
}
int snap_build(SnapBuf *out) { return snap_build_ex(out, NULL, 1); }
int snap_can_save(void)
{
    snap_err[0] = 0;
    if (snap_hyperv_refused()) return 0;
    LOCK();
    int ok = snap_dev_lasting();
    UNLOCK();
    return ok;
}

/* 1 = something is at path, even a file vslop cannot open (held
 * exclusively, no read access): save never replaces it. */
int snap_exists(const char *path) { return host_path_exists(path); }
/* snap_progress(): op and percent are atomics any thread reads; the byte
 * counts belong to the one thread saving or loading (the control port's,
 * or a window's worker). */
static volatile atom_t snap_prog_op, snap_prog_pct;
static uint64_t snap_prog_done, snap_prog_total;
static void snap_prog_begin(int op, uint64_t total)
{
    snap_prog_done = 0;
    snap_prog_total = total;
    ATOM_XCHG(&snap_prog_pct, 0);
    ATOM_XCHG(&snap_prog_op, op);
}
static void snap_prog_add(void *ctx, uint64_t n)
{
    (void)ctx;
    snap_prog_done += n;
    uint64_t t = snap_prog_total;
    long pct = !t ? 0 : snap_prog_done >= t ? 100 : (long)(snap_prog_done * 100 / t);
    ATOM_XCHG(&snap_prog_pct, pct);
}
static void snap_prog_end(void) { ATOM_XCHG(&snap_prog_op, SNAP_PROG_NONE); ATOM_XCHG(&snap_prog_pct, 0); }
int snap_progress(int *pct)
{
    if (pct) *pct = (int)ATOM_LOAD(&snap_prog_pct);
    return (int)ATOM_LOAD(&snap_prog_op);
}

/* The device sections are built in memory under the device lock; the
 * file is then written as pieces - the header up to the RAM bytes, the
 * RAM straight from guest memory (gpa_ram_span()), the memory added while
 * running if there is any (HRM0: its head, its blocks), the rest - with
 * the lock released. Guest RAM does not change meanwhile: every vCPU is
 * parked and the control port holds them there for the whole save
 * (ctl_snap_busy, src/ctl/control.c); machine_poll() runs only on CPU 0's
 * way into the guest, and a disk or share request in flight was refused
 * by snap_dev_check(). No copy of the RAM is made. */
static int snap_save_body(const char *path, const CpuState *cpus);
int snap_save_ex(const char *path, const CpuState *cpus)
{
    snap_prog_begin(SNAP_PROG_SAVE, 0);   /* 0%: the device sections are built first */
    doorbell_hold(1);   /* notifications signalled so far run now; later ones wait for the RAM to be written */
    int ok = snap_save_body(path, cpus);
    doorbell_hold(0);
    snap_prog_end();
    return ok;
}
static int snap_save_body(const char *path, const CpuState *cpus)
{
    snap_err[0] = 0;
    if (snap_exists(path)) return snap_fail("the file already exists");
    SnapBuf out = { 0 };
    LOCK();   /* the devices still for the copy; not for the file write */
    int built = snap_build_ex(&out, cpus, 0);
    UNLOCK();
    if (!built) return 0;
    /* HRM0's runs of blocks, and its head in `out`, right after RAM0's */
    uint32_t hf = 0, hn = 0, runs = 0;
    uint64_t total = gpa_total(), hot = 0;
    for (; vmem_plugged(&hf, &hn); hf += hn) { runs++; hot += (uint64_t)hn << gpa_hot.shift; }
    size_t hh = runs ? 12 + (size_t)vmem_hram_head_len() : 0;
    uint64_t size = out.n + total + hot;
    /* Disk safety (src/disk/disk_guard.h): a snapshot must not be what
     * fills the host drive under the guest's disk - refused unless it fits
     * with the -disk-reserve to spare. A write that fails anyway leaves no
     * partial file (host_save_pieces() writes NAME.new and renames it). */
    char vol[512];
    uint64_t fr = host_free_space(path, vol, sizeof vol);
    if (fr != UINT64_MAX && (fr < size || fr - size < g_disk_reserve)) {
        free(out.p);
        return snap_fail("not enough free space on %s: the snapshot is %llu MB and %llu MB are to stay free "
                         "(-disk-reserve); %llu MB free", vol, (unsigned long long)(size >> 20),
                         (unsigned long long)(g_disk_reserve >> 20), (unsigned long long)(fr >> 20));
    }
    const uint8_t *ramp = gpa_ram_span(0, total);
    if (out.n < SNAP_RAM_AT + hh || (total && !ramp) || total > SIZE_MAX) { free(out.p); return snap_fail("internal error (RAM layout)"); }
    HostPiece *v = (HostPiece *)malloc((4 + (size_t)runs) * sizeof *v);
    if (!v) { free(out.p); return snap_fail("out of memory"); }
    int nv = 0;
    v[nv].p = out.p; v[nv++].n = SNAP_RAM_AT;
    v[nv].p = ramp; v[nv++].n = (size_t)total;
    if (hh) { v[nv].p = out.p + SNAP_RAM_AT; v[nv++].n = hh; }
    for (hf = 0; vmem_plugged(&hf, &hn); hf += hn) {
        v[nv].n = (size_t)hn << gpa_hot.shift;
        v[nv].p = gpa_ptr(snap_hot_gpa(hf), v[nv].n);
        nv++;
    }
    v[nv].p = out.p + SNAP_RAM_AT + hh; v[nv++].n = out.n - SNAP_RAM_AT - hh;
    host_io_error();
    snap_prog_total = size;
    int ok = host_save_pieces_ex(path, v, nv, snap_prog_add, NULL);
    free(v);
    free(out.p);
    if (ok) tpm_snap_saved(path);   /* with a TPM: this user only, as the -tpm FILE */
    if (ok) return 1;
    return snap_fail(host_io_error() == HOST_IO_FULL ? "could not write the file: host disk full (nothing was left behind)"
                                                     : "could not write the file (nothing was left behind)");
}
int snap_save(const char *path) { return snap_save_ex(path, NULL); }

/* Parses buf and, with apply, writes it into the running machine.
 * apply 0 checks everything - format, sizes, this machine's configuration
 * against the snapshot's, every section present - and changes nothing;
 * snap_apply() runs it first, so a refused file leaves the machine as it
 * was. apply 1 then writes RAM and devices; each vCPU's state goes to
 * `cpus` (g_ncpu entries) for the CPU's own thread to set (the control
 * port), or with cpus NULL straight through cpu_state_set() (the tests).
 * An unrecognised section is skipped (a newer vslop's extra module); one
 * truncated off the end is caught by the required-sections check. 0 =
 * refused; snap_err says why. */
#define SNAP_NREQ 7   /* RAM and Stage 2's sections; the devices' are snap_sects[] */
/* 1 = a format this vslop reads and this machine's -hyperv agrees with:
 * format 6 is a snapshot taken with -hyperv and loads only with it,
 * format 5 only without it; format 7 (a guest hypervisor's state) either
 * way, HYV0 saying which (snap_apply_core()), and only with -nested on a
 * host that can set that state. */
static int snap_version_ok(uint32_t version)
{
    char n1[HV_LIST_MAX];
    if (version != SNAP_VERSION && version != SNAP_VERSION_HV && version != SNAP_VERSION_NEST)
        return snap_fail("snapshot format %u; this vslop reads formats %u to %u", version, SNAP_VERSION, SNAP_VERSION_NEST);
    if (version == SNAP_VERSION_NEST && !vm_opts.nested)
        return snap_fail("the snapshot was taken while a hypervisor ran in the guest (nested virtualization), and this VM "
                         "has nested virtualization off: start it with -nested (vm.cfg \"nested = on\"; the manager's "
                         "Settings, System) to load this snapshot");
    if (version == SNAP_VERSION_NEST && !snap_nest_ops)
        return snap_fail("the snapshot holds the state of a hypervisor that ran in the guest, and this vslop cannot set "
                         "that state on this host");
    if (version == SNAP_VERSION && vm_opts.hyperv)
        return snap_fail("the snapshot was taken without Hyper-V enlightenments, and this VM has them on (-hyperv %s): "
                         "start it without -hyperv to load this snapshot", hv_names(vm_opts.hyperv, n1, sizeof n1));
    if (version == SNAP_VERSION_HV && !vm_opts.hyperv)
        return snap_fail("the snapshot was taken with Hyper-V enlightenments on (-hyperv), and this VM has them off: "
                         "start it with the same -hyperv setting to load this snapshot");
    return 1;
}
/* HYV0 (format 6): the features the snapshot's guest had must be exactly
 * this machine's (vm_opts.hyperv: what the guest got here), and its
 * reference time this platform's; apply sets the time, before any CPU. */
static int snap_load_hyperv(SnapRd *r, int apply)
{
    uint32_t feats;
    SnapHvPart p;
    memset(&p, 0, sizeof p);
    if (!snap_gu32(r, &feats) || !snap_gu8(r, &p.plat) || !snap_gu8(r, &p.has_time) || !snap_gu64(r, &p.time) ||
        r->i != r->n || p.has_time > 1)
        return snap_fail("the snapshot is damaged (HYV0)");
    if (feats != vm_opts.hyperv) {
        char n1[HV_LIST_MAX], n2[HV_LIST_MAX];
        return snap_fail("the snapshot's Hyper-V enlightenments (-hyperv %s) differ from this VM's (%s); start it "
                         "with the snapshot's list", hv_names(feats & HVF_ALL, n1, sizeof n1), hv_names(vm_opts.hyperv, n2, sizeof n2));
    }
    if (p.plat != SNAP_PLAT_HERE && SNAP_PLAT_HERE != SNAP_PLAT_NONE)
        return snap_fail("the snapshot's Hyper-V state was taken on another platform (%s)",
                         p.plat == SNAP_PLAT_KVM ? "Linux/KVM" : p.plat == SNAP_PLAT_WHP ? "Windows/WHP" : "unknown");
    if (!snap_hv_ops || !snap_hv_ops->set) return snap_fail("this vslop cannot restore Hyper-V enlightenments on this host");
    if (apply && !snap_hv_ops->set(&p)) return snap_fail("the Hyper-V reference time could not be set");
    return 1;
}
static uint32_t snap_unknown;   /* the last load's last unknown section tag, 0 none */
int snap_fail_missing(void)
{
    if (!snap_unknown) return snap_fail("the snapshot is incomplete (a section is missing)");
    char t[5];
    for (int i = 0; i < 4; i++) {   /* from the file: only letters and digits reach the message */
        char c = (char)(snap_unknown >> (8 * i));
        t[i] = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? c : '?';
    }
    t[4] = 0;
    return snap_fail("the snapshot is from a newer vslop: it holds a section this one does not know (%s) in the place of "
                     "one it needs; load it with that vslop or a newer one", t);
}
/* ram_ext: buf is snap_open()'s - the RAM section's length is 0 there
 * and its bytes are the file's (snap_load_ram()); else they are in buf. */
/* VSLOP_DEBUG=snapslow: every section a load applies takes 20 ms more, as
 * on a machine with slower devices (tests/test_snap_tsc_linux.sh: the
 * guest's clocks must still agree after the load) */
static int snap_slow(void)
{
    static int seen, on;
    return debug_on("snapslow", &seen, &on);
}
static int snap_apply_all(const uint8_t *buf, size_t sz, int apply, CpuState *cpus, int ram_ext)
{
    SnapRd r = { buf, sz, 0, 0 };
    uint32_t magic, version, rsz; uint64_t rhigh;
    if (!snap_gu32(&r, &magic) || magic != SNAP_MAGIC) return snap_fail("not a vslop snapshot");
    if (!snap_gu32(&r, &version)) return snap_fail("not a vslop snapshot");
    if (!snap_version_ok(version)) return 0;
    if (!snap_gu32(&r, &rsz) || !snap_gu64(&r, &rhigh)) return snap_fail("the snapshot is damaged (header)");
    if (rsz != ram_size || rhigh != ram_high)
        return snap_fail("the snapshot has %llu MB of RAM, this machine %llu MB (-m)",
                         (unsigned long long)(((uint64_t)rsz + rhigh) >> 20), (unsigned long long)(gpa_total() >> 20));
    uint64_t now = snap_now_ns ? snap_now_ns : host_ns();   /* a load's moment, the CPUs' TSCs' too (control.c ctl_snap_moment()) */
    uint32_t seen = 0;
    uint64_t cpu_seen = 0;   /* bit i: vCPU i's section was seen */
    uint32_t dev_seen = 0;   /* bit k: snap_sects[k] was seen */
    snap_unknown = 0;
    cpuhp_load_begin();
    CpuState *cs = (CpuState *)malloc(sizeof *cs);
    if (!cs) return snap_fail("out of memory");
    int ok = 1, hyv_seen = 0, hram = 0;
    uint8_t cpu_plat = 0;
    while (ok && r.i < r.n) {
        uint32_t tag;
        uint64_t len;
        /* `len > r.n - r.i`, not `r.i + len > r.n`: r.i <= r.n always holds
         * here, so r.n - r.i cannot wrap, where r.i + len could if len is a
         * huge value from a corrupt or hostile file (guest_mem.h's rule). */
        if (!snap_gu32(&r, &tag) || !snap_gu64(&r, &len) || len > r.n - r.i) { ok = 0; break; }
        SnapRd body = { r.p + r.i, (size_t)len, 0, 0 };
        int bit = -1;
        if (apply && snap_slow()) host_sleep_ms(20);
        switch (tag) {
        case SNAP_T_RAM:
            ok = ram_ext ? len == 0 : len == gpa_total();
            if (ok && apply && !ram_ext) gpa_load_all(body.p);
            bit = 0; break;
        case SNAP_T_HRAM: {   /* right after RAM0, once: the devices' addresses are checked against its blocks */
            uint64_t bytes;
            ok = seen == 1 && !hram && vmem_hram_check(&body, &bytes) && body.n - body.i == (ram_ext ? 0 : bytes);
            hram = 1;
            if (!ok || !apply || ram_ext) break;
            if (!vmem_hram_plug()) { ok = 0; break; }
            const uint8_t *from = body.p + body.i;
            for (uint32_t i = 0; i < gpa_hot.nblk; i++)
                if (gpa_hot.snap[i]) { gpa_write(snap_hot_gpa(i), from, 1ull << gpa_hot.shift); from += (size_t)1 << gpa_hot.shift; }
            break; }
        case SNAP_T_PIC:  ok = snap_load_pic(&body, apply); bit = 1; break;
        case SNAP_T_PIT:  ok = snap_load_pit(&body, now, apply); bit = 2; break;
        case SNAP_T_P61:  ok = snap_load_port61(&body, now, apply); bit = 3; break;
        case SNAP_T_CMOS: ok = snap_load_cmos(&body, now, apply); bit = 4; break;
        case SNAP_T_KBD:  ok = snap_load_kbd(&body, apply); bit = 5; break;
        case SNAP_T_UART: ok = snap_load_uart(&body, apply); bit = 6; break;
        case SNAP_T_HYV:   /* format 6 or 7, once, before every CPU */
            if (version == SNAP_VERSION_NEST && !vm_opts.hyperv && !hyv_seen && !cpu_seen) {
                ok = snap_fail("the snapshot was taken with Hyper-V enlightenments on (-hyperv), and this VM has them off: "
                               "start it with the same -hyperv setting to load this snapshot");
                break;
            }
            ok = (version == SNAP_VERSION_HV || version == SNAP_VERSION_NEST) && !hyv_seen && !cpu_seen && snap_load_hyperv(&body, apply);
            hyv_seen = 1;
            break;
        case SNAP_T_CPU: {
            uint32_t which = 0;
            if (version == SNAP_VERSION_NEST && vm_opts.hyperv && !hyv_seen) {
                char n1[HV_LIST_MAX];
                ok = snap_fail("the snapshot was taken without Hyper-V enlightenments, and this VM has them on (-hyperv %s): "
                               "start it without -hyperv to load this snapshot", hv_names(vm_opts.hyperv, n1, sizeof n1));
                break;
            }
            ok = (version != SNAP_VERSION_HV || hyv_seen) &&
                 snap_load_cpu(&body, &which, cs, version == SNAP_VERSION_HV || (version == SNAP_VERSION_NEST && hyv_seen),
                               version == SNAP_VERSION_NEST);
            if (ok && (cpu_seen >> which & 1)) ok = snap_fail("the snapshot has CPU %u twice", which);
            if (ok && cs->plat != SNAP_PLAT_HERE && SNAP_PLAT_HERE != SNAP_PLAT_NONE)
                ok = snap_fail("the snapshot was taken on %s; its CPU state cannot be loaded on %s",
                               cs->plat == SNAP_PLAT_KVM ? "Linux/KVM" : cs->plat == SNAP_PLAT_WHP ? "Windows/WHP" : "another platform",
                               SNAP_PLAT_HERE == SNAP_PLAT_KVM ? "Linux/KVM" : "Windows/WHP");
            if (ok && cpu_seen && cs->plat != cpu_plat) ok = 0;
            uint64_t abase = 0;   /* a CPU in x2APIC mode needs a machine that offers it (x2APIC on, the default) */
            if (ok && !vm_opts.x2apic && snap_msr_find(cs, 0x1B, &abase) && (abase & (1ull << 10)))
                ok = snap_fail("CPU %u was in x2APIC mode, and this VM has x2APIC off: turn it on to load this snapshot "
                               "(-x2apic on; vm.cfg \"x2apic = on\" or no x2apic line; the manager's Settings, System, x2APIC)", which);
            cpu_plat = cs->plat;
            if (ok) {
                cpu_seen |= 1ull << which;
                if (cpus) cpus[which] = *cs;   /* the check pass too: the control port tries the CPUs' state (nested, Hyper-V) before anything changes */
                else if (apply && !cpu_state_set((int)which, cs)) ok = snap_fail("cannot set CPU %u's state", which);
            }
            break; }
        default: {        /* a device's (vslop_snap_dev.c), or an unrecognised one from a newer vslop: skipped */
            int k = snap_sect_find(tag);
            if (k < 0) { snap_unknown = tag; break; }
            ok = !(dev_seen >> k & 1) && snap_sects[k].load(&body, apply);   /* a section twice: damaged */
            dev_seen |= 1u << k;
            break; }
        }
        if (ok && bit >= 0) {
            if (seen >> bit & 1) ok = 0;   /* a section twice: damaged */
            seen |= 1u << bit;
        }
        if (ok && body.bad) ok = 0;
        r.i += len;
    }
    free(cs);
    if (!ok) { if (!snap_err[0]) snap_fail("the snapshot is damaged"); return 0; }
    uint64_t cpu_required = 0;
    for (int i = 0; i < g_ncpu && i < 64; i++) if (cpuhp_load_has(i)) cpu_required |= 1ull << i;
    if (seen != (1u << SNAP_NREQ) - 1) return snap_fail_missing();
    if (version == SNAP_VERSION_HV && !hyv_seen) return snap_fail("the snapshot is incomplete (a section is missing)");
    if (!snap_dev_complete(dev_seen, 0)) return 0;
    if (cpuhp_on() && !(dev_seen >> snap_sect_find(SNAP_T_CPUHP) & 1)) return snap_fail("%s", snap_cpuhp_needed());
    if (cpu_seen != cpu_required) return snap_fail("the snapshot's CPU count differs from this machine's (-smp)");
    if (!snap_dev_complete(dev_seen, 1)) return 0;
    if (apply) { snap_dev_finish(); doorbell_after_load(); bt_stop("a snapshot was loaded"); }
    if (apply && hyv_seen && !cpus) snap_hv_after_cpus();   /* the CPUs were set above; else the control port's (ctl_snap_set_all()) */
    return 1;
}
static int snap_apply_core(const uint8_t *buf, size_t sz, int apply, CpuState *cpus, int ram_ext)
{
    if (apply && !ram_ext && !vmem_hram_plug()) return 0;   /* a memory request half done ends before RAM changes */
    vmem_snap_begin();
    int ok = snap_apply_all(buf, sz, apply, cpus, ram_ext);
    vmem_snap_end();
    return ok;
}
void snap_hv_after_cpus(void)
{
    if (vm_opts.hyperv && snap_hv_ops && snap_hv_ops->after_cpus) snap_hv_ops->after_cpus();
}
int snap_apply_ex(const uint8_t *buf, size_t sz, int apply, CpuState *cpus) { return snap_apply_core(buf, sz, apply, cpus, 0); }
int snap_apply_file(const SnapFile *sf, int apply, CpuState *cpus) { return snap_apply_core(sf->buf, sf->n, apply, cpus, 1); }
/* Both passes: refused files change nothing. */
MAYBE_UNUSED static int snap_apply_cpus(const uint8_t *buf, size_t sz, CpuState *cpus)
{
    snap_err[0] = 0;
    return snap_apply_ex(buf, sz, 0, NULL) && snap_apply_ex(buf, sz, 1, cpus);
}
int snap_apply(const uint8_t *buf, size_t sz) { return snap_apply_cpus(buf, sz, NULL); }

/* Reads a snapshot file into memory (*buf is the caller's to free). Its
 * size is bounded before anything is allocated: this machine's RAM plus
 * SNAP_DEV_BYTES_MAX for everything else (a larger file cannot be one this
 * machine loads). Read in pieces of SNAP_READ_CHUNK (host_pread() takes
 * 32 bits; a test makes it small). */
#ifndef SNAP_READ_CHUNK
#define SNAP_READ_CHUNK (1u << 30)
#endif
int snap_read(const char *path, uint8_t **buf, size_t *n)
{
    HostFile f; int ro;
    snap_err[0] = 0;
    if (!host_open(&f, path, 0, &ro)) return snap_fail("cannot open the file");
    uint64_t sz = host_size(f), max = gpa_total() + gpa_hot.size + SNAP_DEV_BYTES_MAX;
    if (sz < 8 || sz > max || sz > SIZE_MAX) {
        host_close(f);
        return snap_fail(sz < 8 ? "not a vslop snapshot"
                                : "the file is larger than a snapshot of this machine can be (%llu MB of RAM)",
                         (unsigned long long)(gpa_total() >> 20));
    }
    uint8_t *p = (uint8_t *)malloc((size_t)sz);
    int ok = p != NULL;
    for (uint64_t at = 0; ok && at < sz; ) {
        uint32_t k = sz - at < SNAP_READ_CHUNK ? (uint32_t)(sz - at) : SNAP_READ_CHUNK;
        ok = host_pread(f, at, p + at, k);
        at += k;
    }
    host_close(f);
    if (!p) return snap_fail("out of memory for the file (%llu MB)", (unsigned long long)(sz >> 20));
    if (!ok) { free(p); return snap_fail("cannot read the file"); }
    *buf = p; *n = (size_t)sz;
    return 1;
}
/* DSN0 (vslop_snap.h) */
static struct { int on; uint32_t snap; char file[40]; } snap_link;
void snap_link_set(uint32_t snap, const char *file)
{
    snap_link.on = file != NULL;
    snap_link.snap = snap;
    snprintf(snap_link.file, sizeof snap_link.file, "%s", file ? file : "");
}
void snap_save_link(SnapBuf *out)
{
    if (!snap_link.on) return;
    SnapBuf b = { 0 };
    snap_pu32(&b, snap_link.snap);
    snap_pbytes(&b, snap_link.file, (uint32_t)strlen(snap_link.file));
    snap_section(out, SNAP_T_DSN, &b);
}
int snap_load_link(SnapRd *r, int apply)
{
    (void)apply;
    uint32_t id = 0;
    char f[40];
    uint32_t n = 0;
    if (!snap_gu32(r, &id) || !snap_gu32(r, &n) || n >= sizeof f || !snap_get(r, f, n)) return snap_fail("the snapshot is damaged (DSN0)");
    f[n] = 0;
    if (!snap_link.on) return snap_fail("this is the running state of a disk snapshot; restore it by the snapshot's name");
    if (id != snap_link.snap || strcmp(f, snap_link.file)) return snap_fail("the state file is not this snapshot's");
    return 1;
}
const char *snap_link_needed(void) { return snap_link.on ? "the state file is not this snapshot's (it names none)" : NULL; }

/* A streamed load (the control port): everything but the RAM's bytes is
 * read into sf->buf, with the RAM section's length set to 0, for
 * snap_apply_file() to check (and later apply); the file stays open at
 * the RAM for snap_load_ram(). The file must have the RAM section first,
 * as every vslop writes it, of exactly this machine's size. 0 = refused
 * (snap_err), nothing held. */
int snap_open(const char *path, SnapFile *sf)
{
    int ro;
    memset(sf, 0, sizeof *sf);
    snap_err[0] = 0;
    if (!host_open(&sf->f, path, 0, &ro)) return snap_fail("cannot open the file");
    uint64_t sz = host_size(sf->f), total = gpa_total();
    uint8_t h[SNAP_RAM_AT];
    if (sz < SNAP_RAM_AT || !host_pread(sf->f, 0, h, SNAP_RAM_AT)) { host_close(sf->f); return snap_fail("not a vslop snapshot"); }
    SnapRd r = { h, sizeof h, 0, 0 };
    uint32_t magic, version, rsz, tag; uint64_t rhigh, len;
    snap_gu32(&r, &magic); snap_gu32(&r, &version); snap_gu32(&r, &rsz); snap_gu64(&r, &rhigh);
    snap_gu32(&r, &tag); snap_gu64(&r, &len);
    int ok = 0;
    if (magic != SNAP_MAGIC) snap_fail("not a vslop snapshot");
    else if (!snap_version_ok(version)) { /* snap_err says why */ }
    else if (rsz != ram_size || rhigh != ram_high)
        snap_fail("the snapshot has %llu MB of RAM, this machine %llu MB (-m)",
                  (unsigned long long)(((uint64_t)rsz + rhigh) >> 20), (unsigned long long)(total >> 20));
    else if (tag != SNAP_T_RAM || len != total || sz - SNAP_RAM_AT < total) snap_fail("the snapshot is damaged (RAM)");
    else ok = 1;
    /* HRM0 next, when the guest had been given memory: its head is kept in
     * front of the rest, with a length that says no contents */
    uint8_t hr[12 + 24 + GPA_HOT_BLOCKS / 8];
    size_t hh = 0;
    uint64_t hot = 0, at0 = SNAP_RAM_AT + total;
    if (ok && sz - at0 >= 12) ok = host_pread(sf->f, at0, hr, 12) ? 1 : snap_fail("cannot read the file");
    if (ok && sz - at0 >= 12 && snap_le32(hr) == SNAP_T_HRAM) {
        uint64_t len = snap_le64(hr + 4), hn = vmem_hram_head_len();
        if (!gpa_hot.size)
            ok = snap_fail("the snapshot was taken while the VM had more memory than it started with, and this VM has no maximum "
                           "(-mem-max): start it with the snapshot's");
        else if (len < hn || len > sz - at0 - 12) ok = snap_fail("the snapshot is damaged (HRM0)");
        else if (!host_pread(sf->f, at0 + 12, hr + 12, (uint32_t)hn)) ok = snap_fail("cannot read the file");
        else {
            SnapRd h2 = { hr + 12, (size_t)hn, 0, 0 };
            vmem_snap_begin();
            ok = vmem_hram_check(&h2, &hot);
            vmem_snap_end();
            if (!ok || hot != len - hn) { if (!snap_err[0]) snap_fail("the snapshot is damaged (HRM0)"); ok = 0; }
            hh = 12 + (size_t)hn;
            snap_wr64(hr + 4, hn);
            sf->hot_at = at0 + hh;
        }
    }
    if (ok && sz - at0 - hh - hot > SNAP_DEV_BYTES_MAX) ok = snap_fail("the file is larger than a snapshot of this machine can be");
    size_t rest = ok ? (size_t)(sz - at0 - hh - hot) : 0;
    if (ok) { snap_prog_begin(SNAP_PROG_LOAD, sz); snap_prog_add(NULL, SNAP_RAM_AT); }   /* the head, read above */
    if (ok && !(sf->buf = (uint8_t *)malloc(SNAP_RAM_AT + hh + rest))) ok = snap_fail("out of memory");
    if (ok) {
        memcpy(sf->buf, h, SNAP_RAM_AT);
        memset(sf->buf + SNAP_RAM_AT - 8, 0, 8);   /* the RAM section's length: its bytes stay in the file */
        memcpy(sf->buf + SNAP_RAM_AT, hr, hh);
        snap_prog_add(NULL, hh);
        sf->n = SNAP_RAM_AT + hh + rest;
        sf->ram_at = SNAP_RAM_AT;
        for (size_t at = 0; ok && at < rest; ) {
            uint32_t k = rest - at < SNAP_READ_CHUNK ? (uint32_t)(rest - at) : SNAP_READ_CHUNK;
            ok = host_pread(sf->f, at0 + hh + hot + at, sf->buf + SNAP_RAM_AT + hh + at, k);
            if (!ok) snap_fail("cannot read the file");
            at += k;
            if (ok) snap_prog_add(NULL, k);
        }
    }
    if (!ok) { free(sf->buf); sf->buf = NULL; host_close(sf->f); snap_prog_end(); return 0; }
    sf->open = 1;
    return 1;
}
/* The RAM's bytes from the file straight into guest memory, in pieces of
 * SNAP_READ_CHUNK, every vCPU parked. Call only after snap_apply_file(sf,
 * 0) accepted the file. 0 = a read failed part-way: RAM is now partly the
 * snapshot's and partly not (the caller marks the machine crashed). */
static int snap_load_hot(const SnapFile *sf);
int snap_load_ram(const SnapFile *sf)
{
    uint64_t total = gpa_total();
    LOCK();
    vmem_snap_begin();
    uint64_t bytes = 0;
    int ok = 1;
    if (sf->hot_at) {
        SnapRd r = { sf->buf + SNAP_RAM_AT + 12, vmem_hram_head_len(), 0, 0 };
        ok = vmem_hram_check(&r, &bytes);
    }
    ok = ok && vmem_hram_plug();   /* the blocks the snapshot has are there; nothing half done writes to RAM */
    UNLOCK();
    if (ok) ok = snap_load_hot(sf);
    LOCK();
    vmem_snap_end();
    UNLOCK();
    if (!ok) return snap_err[0] ? 0 : snap_fail("the snapshot is damaged (HRM0)");
    /* in steps of at most 32 MB: the progress bar moves (snap_progress()) */
    const uint32_t step = SNAP_READ_CHUNK < (32u << 20) ? SNAP_READ_CHUNK : (32u << 20);
    for (uint64_t at = 0; at < total; ) {
        uint32_t k = total - at < step ? (uint32_t)(total - at) : step;
        uint8_t *p = gpa_ram_span(at, k);
        if (!p || !host_pread(sf->f, sf->ram_at + at, p, k))
            return snap_fail("reading the snapshot's RAM failed at %llu MB", (unsigned long long)(at >> 20));
        at += k;
        snap_prog_add(NULL, k);
    }
    return 1;
}
/* The same for HRM0's blocks (gpa_hot.snap[]), one after the other */
static int snap_load_hot(const SnapFile *sf)
{
    const uint32_t step = SNAP_READ_CHUNK < (32u << 20) ? SNAP_READ_CHUNK : (32u << 20);
    const uint64_t bs = 1ull << gpa_hot.shift;
    uint64_t from = sf->hot_at;
    for (uint32_t i = 0; from && i < gpa_hot.nblk; i++) {
        if (!gpa_hot.snap[i]) continue;
        for (uint64_t at = 0; at < bs; ) {
            uint32_t k = bs - at < step ? (uint32_t)(bs - at) : step;
            uint8_t *p = gpa_ptr(snap_hot_gpa(i) + at, k);
            if (!p || !host_pread(sf->f, from, p, k)) return snap_fail("reading the snapshot's added memory failed");
            at += k; from += k;
            snap_prog_add(NULL, k);
        }
    }
    return 1;
}
void snap_close(SnapFile *sf)
{
    if (sf->open) snap_prog_end();
    if (sf->open) host_close(sf->f);
    free(sf->buf);
    memset(sf, 0, sizeof *sf);
}
MAYBE_UNUSED static int snap_load(const char *path)
{
    uint8_t *buf = NULL; size_t n = 0;
    if (!snap_read(path, &buf, &n)) return 0;
    int ok = snap_apply(buf, n);
    free(buf);
    return ok;
}
