/* SPDX-License-Identifier: GPL-2.0-or-later */
/* vslop_snap.c - see vslop_snap.h. */
#include "core/vslop_snap.h"
#include "disk/disk_guard.h"
#include "core/guest_mem.h"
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
#include "core/vslop_snap_dev.h"
#include "dev/dev_fw.h"
const char *g_snapdir = ".";
static int snap_name_ok(const char *s, size_t n)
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
 * own thread: see snap_build()). */
static void snap_save_cpu(SnapBuf *out, int cpu, const CpuState *sp)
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
    snap_section(out, SNAP_T_CPU, &b);
}
/* Parses one CPU section into *s (the caller's, zeroed by this). 0 = bad. */
static int snap_load_cpu(SnapRd *r, uint32_t *cpu_out, CpuState *s)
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
static int snap_build_ex(SnapBuf *out, const CpuState *cpus)
{
    snap_err[0] = 0;
    if (!snap_dev_check()) return 0;
    uint64_t now = host_ns();
    SnapBuf b = { 0 };
    snap_pu32(&b, SNAP_MAGIC);
    snap_pu32(&b, SNAP_VERSION);
    snap_pu32(&b, ram_size);
    snap_pu64(&b, ram_high);
    uint64_t total = gpa_total();
    snap_pu32(&b, SNAP_T_RAM);
    snap_pu64(&b, total);
    if (total) {
        uint8_t *at = snap_reserve(&b, (size_t)total);
        if (!at) { free(b.p); return snap_fail("out of memory for %llu MB of RAM", (unsigned long long)(total >> 20)); }
        gpa_save_all(at);
    }
    snap_save_pic(&b);
    snap_save_pit(&b, now);
    snap_save_port61(&b, now);
    snap_save_cmos(&b, now);
    snap_save_kbd(&b);
    snap_save_uart(&b);
    snap_dev_save_all(&b);
    CpuState *tmp = cpus ? NULL : (CpuState *)malloc(sizeof *tmp);
    if (!cpus && !tmp) { free(b.p); return snap_fail("out of memory"); }
    for (int i = 0; i < g_ncpu && i < 64; i++) {
        if (cpus) { snap_save_cpu(&b, i, &cpus[i]); continue; }
        memset(tmp, 0, sizeof *tmp);
        if (!cpu_state_get(i, tmp)) { free(tmp); free(b.p); return snap_fail("cannot read CPU %d's state", i); }
        snap_save_cpu(&b, i, tmp);
    }
    free(tmp);
    if (!b.p) return snap_fail("out of memory");
    *out = b;
    return 1;
}
int snap_build(SnapBuf *out) { return snap_build_ex(out, NULL); }

/* 1 = something is at path (bench OPEN item: this used to open the file,
 * which a file another process holds exclusively - a running instance's
 * own disk - fails, so it read as "not there"; host_path_exists() asks the
 * file system without opening anything). */
int snap_exists(const char *path) { return host_path_exists(path); }
/* host_save_file()'s length is a single uint32_t, same limit as
 * snap_load()'s host_pread(): refuse cleanly past it rather than repeat
 * the truncate-and-say-"OK" bug (bench report 18:13) the other way. */
int snap_save_ex(const char *path, const CpuState *cpus)
{
    snap_err[0] = 0;
    if (gpa_total() > 0xFFF00000u) return snap_fail("RAM of 4 GB or more is not supported yet (one 32-bit file write)");
    if (snap_exists(path)) return snap_fail("the file already exists");
    SnapBuf out = { 0 };
    LOCK();   /* the devices still for the copy; not for the file write */
    int built = snap_build_ex(&out, cpus);
    UNLOCK();
    if (!built) return 0;
    /* Disk safety (src/disk/disk_guard.h): a snapshot must not be what
     * fills the host drive under the guest's disk - refused unless it fits
     * with the -disk-reserve to spare. A write that fails anyway leaves no
     * partial file (host_save_file() writes NAME.new and renames it). */
    char vol[512];
    uint64_t fr = host_free_space(path, vol, sizeof vol);
    if (fr != UINT64_MAX && (fr < out.n || fr - out.n < g_disk_reserve)) {
        free(out.p);
        return snap_fail("not enough free space on %s: the snapshot is %llu MB and %llu MB are to stay free "
                         "(-disk-reserve); %llu MB free", vol, (unsigned long long)(out.n >> 20),
                         (unsigned long long)(g_disk_reserve >> 20), (unsigned long long)(fr >> 20));
    }
    host_io_error();
    int ok = out.n <= 0xFFFFFFFFu && host_save_file(path, out.p, (uint32_t)out.n);
    free(out.p);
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
#define SNAP_NREQ 22
int snap_apply_ex(const uint8_t *buf, size_t sz, int apply, CpuState *cpus)
{
    SnapRd r = { buf, sz, 0, 0 };
    uint32_t magic, version, rsz; uint64_t rhigh;
    if (!snap_gu32(&r, &magic) || magic != SNAP_MAGIC) return snap_fail("not a vslop snapshot");
    if (!snap_gu32(&r, &version) || version != SNAP_VERSION)
        return snap_fail("snapshot format %u; this vslop reads format %u only", version, SNAP_VERSION);
    if (!snap_gu32(&r, &rsz) || !snap_gu64(&r, &rhigh)) return snap_fail("the snapshot is damaged (header)");
    if (rsz != ram_size || rhigh != ram_high)
        return snap_fail("the snapshot has %llu MB of RAM, this machine %llu MB (-m)",
                         (unsigned long long)(((uint64_t)rsz + rhigh) >> 20), (unsigned long long)(gpa_total() >> 20));
    uint64_t now = host_ns();
    uint32_t seen = 0;
    uint64_t cpu_seen = 0;   /* bit i: vCPU i's section was seen */
    int vser_seen = 0, vin_seen = 0;   /* optional sections (not in SNAP_NREQ): since 2026-12-18 / -19 */
    int vblk_seen = 0;       /* ... and since 2026-12-19 (virtio-blk) */
    CpuState *cs = (CpuState *)malloc(sizeof *cs);
    if (!cs) return snap_fail("out of memory");
    int ok = 1;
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
        switch (tag) {
        case SNAP_T_RAM:
            ok = len == gpa_total();
            if (ok && apply) gpa_load_all(body.p);
            bit = 0; break;
        case SNAP_T_PIC:  ok = snap_load_pic(&body, apply); bit = 1; break;
        case SNAP_T_PIT:  ok = snap_load_pit(&body, now, apply); bit = 2; break;
        case SNAP_T_P61:  ok = snap_load_port61(&body, now, apply); bit = 3; break;
        case SNAP_T_CMOS: ok = snap_load_cmos(&body, now, apply); bit = 4; break;
        case SNAP_T_KBD:  ok = snap_load_kbd(&body, apply); bit = 5; break;
        case SNAP_T_UART: ok = snap_load_uart(&body, apply); bit = 6; break;
        case SNAP_T_IOA:  ok = snap_load_ioapic(&body, apply); bit = 7; break;
        case SNAP_T_PM:   ok = snap_load_pm(&body, apply); bit = 8; break;
        case SNAP_T_FWC:  ok = snap_load_fwcfg(&body, apply); bit = 9; break;
        case SNAP_T_BIOS: ok = snap_load_bios(&body, apply); bit = 10; break;
        case SNAP_T_VGA:  ok = snap_load_vga(&body, apply); bit = 11; break;
        case SNAP_T_DISK: ok = snap_load_disks(&body, apply); bit = 12; break;
        case SNAP_T_ATA:  ok = snap_load_ata(&body, apply); bit = 13; break;
        case SNAP_T_AHCI: ok = snap_load_ahci(&body, apply); bit = 14; break;
        case SNAP_T_XHCI: ok = snap_load_xhci(&body, apply); bit = 15; break;
        case SNAP_T_E1K:  ok = snap_load_e1k(&body, apply); bit = 16; break;
        case SNAP_T_VGPU: ok = snap_load_vgpu(&body, apply); bit = 17; break;
        case SNAP_T_VFS:  ok = snap_load_vfs(&body, apply); bit = 18; break;
        case SNAP_T_TPM:  ok = snap_load_tpm(&body, apply); bit = 19; break;
        case SNAP_T_PCI:  ok = snap_load_pci(&body, apply); bit = 20; break;
        case SNAP_T_FWV:  ok = snap_load_fwvars(&body, apply); bit = 21; break;
        case SNAP_T_VSER: ok = !vser_seen++ && snap_load_vser(&body, apply); break;
        case SNAP_T_VIN:  ok = !vin_seen++ && snap_load_vin(&body, apply); break;
        case SNAP_T_VBLK: ok = !vblk_seen++ && snap_load_vblk(&body, apply); break;
        case SNAP_T_CPU: {
            uint32_t which = 0;
            ok = snap_load_cpu(&body, &which, cs);
            if (ok && (cpu_seen >> which & 1)) ok = snap_fail("the snapshot has CPU %u twice", which);
            if (ok && cs->plat != SNAP_PLAT_HERE && SNAP_PLAT_HERE != SNAP_PLAT_NONE)
                ok = snap_fail("the snapshot was taken on %s; its CPU state cannot be loaded on %s",
                               cs->plat == SNAP_PLAT_KVM ? "Linux/KVM" : cs->plat == SNAP_PLAT_WHP ? "Windows/WHP" : "another platform",
                               SNAP_PLAT_HERE == SNAP_PLAT_KVM ? "Linux/KVM" : "Windows/WHP");
            if (ok && cpu_seen && cs->plat != cpu_plat) ok = 0;
            cpu_plat = cs->plat;
            if (ok) {
                cpu_seen |= 1ull << which;
                if (apply && cpus) cpus[which] = *cs;
                else if (apply && !cpu_state_set((int)which, cs)) ok = snap_fail("cannot set CPU %u's state", which);
            }
            break; }
        default: break;   /* an unrecognised section from a newer vslop: skip it */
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
    uint64_t cpu_required = g_ncpu >= 64 ? ~0ull : (1ull << g_ncpu) - 1;
    if (seen != (1u << SNAP_NREQ) - 1) return snap_fail("the snapshot is incomplete (a section is missing)");
    if (cpu_seen != cpu_required) return snap_fail("the snapshot's CPU count differs from this machine's (-smp)");
    if (g_vser && !vser_seen) return snap_fail("the snapshot was taken without -agent; this machine has it");
    if (g_vinput && !vin_seen) return snap_fail("the snapshot was taken without -virtio-input; this machine has it");
    if (vb.v.pci && vb.disk && !vblk_seen) return snap_fail("the snapshot was taken without -hd-bus virtio; this machine has it");
    if (apply) snap_dev_finish();
    return 1;
}
/* Both passes: refused files change nothing. */
MAYBE_UNUSED static int snap_apply_cpus(const uint8_t *buf, size_t sz, CpuState *cpus)
{
    snap_err[0] = 0;
    return snap_apply_ex(buf, sz, 0, NULL) && snap_apply_ex(buf, sz, 1, cpus);
}
int snap_apply(const uint8_t *buf, size_t sz) { return snap_apply_cpus(buf, sz, NULL); }

/* Reads a snapshot file into memory (*buf is the caller's to free). */
int snap_read(const char *path, uint8_t **buf, size_t *n)
{
    HostFile f; int ro;
    snap_err[0] = 0;
    if (!host_open(&f, path, 0, &ro)) return snap_fail("cannot open the file");
    uint64_t sz = host_size(f);
    /* host_pread()'s length is a single uint32_t: a file at or past 4 GiB
     * would need more than one read (bench report 18:13 - a `(uint32_t)sz`
     * cast silently truncated it). Refused for now. */
    if (sz < 8 || sz > 0xFFFFFFFFu) { host_close(f); return snap_fail(sz < 8 ? "not a vslop snapshot" : "files of 4 GB or more are not supported yet"); }
    uint8_t *p = (uint8_t *)malloc((size_t)sz);
    if (!p || !host_pread(f, 0, p, (uint32_t)sz)) { free(p); host_close(f); return snap_fail("cannot read the file"); }
    host_close(f);
    *buf = p; *n = (size_t)sz;
    return 1;
}
MAYBE_UNUSED static int snap_load(const char *path)
{
    uint8_t *buf = NULL; size_t n = 0;
    if (!snap_read(path, &buf, &n)) return 0;
    int ok = snap_apply(buf, n);
    free(buf);
    return ok;
}
