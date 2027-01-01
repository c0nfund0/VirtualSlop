/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_engine.h - vslop-manager and the engines (docs/ENGINES.md,
 * docs/HCS_ENGINE.md "From vslop-manager"), the part without Windows
 * calls, tested on Linux by tests/test_manager.c:
 *
 *  - the VM's engine settings as vm.cfg holds them ("engine", "gpu",
 *    "secure-boot", "tpm", the guest OS from "guest-os" or "os"), read
 *    and written back (mgr_engine_sel(), mgr_engine_apply());
 *  - what the manager greys for a VM's engine, and why: the capabilities
 *    come from engine_caps() (core/engine.c), never from a list here; the
 *    only rules of this file's own are which vm.cfg options an engine
 *    reads (mgr_engine_ui());
 *  - the one place that decides a start needs administrator rights
 *    (mgr_run_elevated()): an HCS VM with a GPU partition, or any HCS VM
 *    while the user is not in "Hyper-V Administrators" (owner,
 *    2026-12-30: a prompt, explained, until the user has joined the group
 *    - the manager never changes a group itself);
 *  - what a failed HCS start's log asks the user to do (mgr_hcs_hint());
 *  - the disk an HCS VM runs on, and its one-time conversion into a VHD
 *    (mgr_hcs_disk(), mgr_hcs_convert()): core/hcs_doc.c's plan, the
 *    image read by disk/img_read.c (the reader the appliance import uses
 *    on hostile images) and written by disk/vhd_write.c, as vslop.exe's
 *    own conversion at a first start writes it.
 *
 * Untrusted input: vm.cfg (anyone could edit it: every value is compared,
 * never pasted), the disk image (img_read.c bounds every header field),
 * and vslop's console.log (only searched for fixed phrases).
 */
#ifndef VSLOP_MANAGER_ENGINE_H
#define VSLOP_MANAGER_ENGINE_H
#include "manager_core.h"
#include "core/engine.h"
#include "core/hcs_doc.h"
#include "disk/img_read.h"
#include "disk/vhd_write.h"
#include "disk/disk_vhdx.h"
#include "disk/fve_probe.h"

/* --------------------------------------------------- vm.cfg's values */
static int mgr_vm_engine(const MgrVm *vm)
{
    const char *e = mgr_other_get(vm, "engine");
    return e && !strcmp(e, "hcs") ? ENGINE_HCS : ENGINE_NATIVE;
}
static int mgr_vm_gpu(const MgrVm *vm)
{
    const char *g = mgr_other_get(vm, "gpu");
    return g && !strcmp(g, "partition") ? GPU_PARTITION : GPU_NONE;
}
/* "guest-os" when vm.cfg has one, else the manager's "os" (windows11,
 * linux, linux-secure; "other" and none: Windows), as vslop.exe decides */
static int mgr_guest_os_of(const char *guest_os, const char *os)
{
    int g = hcs_guest_os_parse(guest_os);
    if (g < 0) g = hcs_guest_os_parse(os);
    return g < 0 ? GUEST_OS_WINDOWS : g;
}
static int mgr_vm_guest_os(const MgrVm *vm) { return mgr_guest_os_of(mgr_other_get(vm, "guest-os"), vm->os); }
static void mgr_vm_engine_cfg(const MgrVm *vm, EngineCfg *c)
{
    c->engine = mgr_vm_engine(vm);
    c->gpu = mgr_vm_gpu(vm);
    c->guest_os = mgr_vm_guest_os(vm);
}

/* The Engine page's choices. secure_boot and tpm are the HCS engine's
 * (Hyper-V's UEFI and vTPM); the native engine's Secure Boot is its UEFI
 * store's keys (New VM) and its TPM the Security page's state file. */
typedef struct { int engine, gpu, secure_boot, tpm; } MgrEngineSel;

static void mgr_engine_sel(const MgrVm *vm, MgrEngineSel *s)
{
    const char *sb = mgr_other_get(vm, "secure-boot");
    s->engine = mgr_vm_engine(vm);
    s->gpu = mgr_vm_gpu(vm);
    s->secure_boot = !(sb && !strcmp(sb, "off"));       /* on by default */
    s->tpm = hcs_tpm_wanted(vm->tpm[0] != 0, !strcmp(vm->tpm, "none"), mgr_vm_guest_os(vm));
}

/* What the VM has that cfg's engine cannot do: 1 = nothing, else err
 * names the first such setting, the engine's reason and what to do. Not a
 * refusal any more (those settings stay in vm.cfg for the native engine). */
MAYBE_UNUSED
static int mgr_engine_conflicts(const MgrVm *vm, const EngineCfg *cfg, char *err, size_t errn)
{
    EngineCaps c;
    engine_caps(cfg, &c);
    const char *au = mgr_other_get(vm, "audio");
    struct { int has, cap; const char *what, *where; } k[] = {
        { vm->nshare > 0, ECAP_SHARE, "Shared folders", "Shared folders" },
        { au && strcmp(au, "off"), ECAP_AUDIO, "The sound card", "Sound" },
        { vm->nusb > 0, ECAP_USB, "Host USB devices", "USB devices" },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        if (!k[i].has || engine_can(&c, k[i].cap)) continue;
        snprintf(err, errn, "%s: %s (engine %s). Take that out on the %s page, or keep the engine %s.", k[i].what,
                 c.why[k[i].cap] ? c.why[k[i].cap] : "not with this engine", engine_desc(cfg->engine), k[i].where,
                 engine_desc(ENGINE_NATIVE));
        return 0;
    }
    return 1;
}

/* s into vm (vm->os already the chosen one). The native engine writes no
 * "engine" or "gpu" line (its defaults) and leaves "secure-boot" and
 * "tpm" as they are (the Security page's); HCS writes "engine = hcs",
 * "gpu = partition" when chosen, "secure-boot = off" when unticked (on
 * is its default) and the vTPM as "tpm": "none" for off, and for on no
 * line where the guest OS has it by default (Windows), else "on". A TPM
 * state file name the VM already has is kept (it means "on" to HCS and
 * stays the native engine's file). 1 = done; 0 with err: a GPU partition
 * without HCS, a setting the engine cannot run, or vm.cfg full. */
static int mgr_engine_apply(MgrVm *vm, const MgrEngineSel *s, char *err, size_t errn)
{
    EngineCfg cfg = { s->engine == ENGINE_HCS ? ENGINE_HCS : ENGINE_NATIVE, s->gpu == GPU_PARTITION ? GPU_PARTITION : GPU_NONE,
                      mgr_vm_guest_os(vm) };
    EngineCaps c;
    engine_caps(&cfg, &c);
    if (cfg.gpu == GPU_PARTITION && !engine_can(&c, ECAP_GPU_PARTITION)) {
        snprintf(err, errn, "GPU partition: %s.", c.why[ECAP_GPU_PARTITION] ? c.why[ECAP_GPU_PARTITION] : "not with this engine");
        return 0;
    }
    /* vslop's own devices (shares, USB, 3D; a Linux guest's sound) are kept for the native
     * engine: the HCS start does not pass them, vslop ignores vm.cfg's with
     * a note (owner, 0.7.0: one VM for both engines); mgr_engine_conflicts()
     * names them for the Engine page */
    int ok = mgr_other_set(vm, "engine", cfg.engine == ENGINE_HCS ? "hcs" : NULL) &&
             mgr_other_set(vm, "gpu", cfg.gpu == GPU_PARTITION ? "partition" : NULL);
    if (ok && cfg.engine == ENGINE_HCS) {
        ok = mgr_other_set(vm, "secure-boot", s->secure_boot ? NULL : "off");
        int dflt = hcs_tpm_wanted(0, 0, cfg.guest_os);
        if (!s->tpm) {
            if (dflt || vm->tpm[0]) snprintf(vm->tpm, sizeof vm->tpm, "none");   /* off where it would be on */
        } else if (!vm->tpm[0] || !strcmp(vm->tpm, "none")) {
            if (dflt) vm->tpm[0] = 0;
            else snprintf(vm->tpm, sizeof vm->tpm, "on");
        }
    }
    if (!ok) { snprintf(err, errn, "Too many other options in vm.cfg."); return 0; }
    return 1;
}

/* -------------------------------------------------------- greying */
#define MGR_HCS_NET_NOTE "Network (HCS): the first card is one adapter on Hyper-V's Default Switch (NAT; without it, vslop's own \"VirtualSlop\" network): the guest gets an " \
    "address by DHCP from Windows and reaches the internet, the LAN and this computer. A card that is restricted (internet " \
    "only, this computer only, isolated, no host access), on an internal network, bridged, or with DNS control gets NO " \
    "network with HCS: the Default Switch cannot keep to that. Port forwarding is not used. No card: no network."
/* What the manager greys for an engine. The capabilities are
 * engine_caps()'s answer; the vm.cfg options (MUI_SECURE_BOOT,
 * MUI_TPM_FILE) are which engine reads them. why: the reason shown, a
 * phrase; NULL when on. */
enum { MUI_GPU, MUI_SECURE_BOOT, MUI_TPM_FILE, MUI_SNAPSHOTS, MUI_SAVESTATE, MUI_RESET, MUI_RECORD, MUI_NATIVE_DEVICES, MUI_AUDIO, MUI_NET,
       MUI_VIEW, MUI_SHOT, MUI_DISK_HOTPLUG, MUI_DISK_GROW, MUI_CPU_LIMIT, MUI_CPU_COUNT, MUI_MEMORY, MUI_N };
typedef struct { int on[MUI_N]; const char *why[MUI_N]; } MgrEngineUi;

static void mgr_engine_ui(const EngineCfg *cfg, MgrEngineUi *u)
{
    static const int caps[MUI_N] = { [MUI_GPU] = ECAP_GPU_PARTITION, [MUI_SECURE_BOOT] = -1, [MUI_TPM_FILE] = -1,
                                     [MUI_SNAPSHOTS] = ECAP_SNAPSHOT, [MUI_SAVESTATE] = ECAP_SAVESTATE, [MUI_RESET] = ECAP_RESET,
                                     [MUI_RECORD] = ECAP_RECORD, [MUI_NATIVE_DEVICES] = -1, [MUI_AUDIO] = ECAP_AUDIO, [MUI_NET] = -1,
                                     [MUI_VIEW] = -1, [MUI_SHOT] = -1, [MUI_DISK_HOTPLUG] = ECAP_DISK_HOTPLUG,
                                     [MUI_DISK_GROW] = ECAP_DISK_GROW,
                                     [MUI_CPU_LIMIT] = ECAP_CPU_LIMIT, [MUI_CPU_COUNT] = ECAP_CPU_COUNT, [MUI_MEMORY] = ECAP_MEMORY };
    EngineCaps c;
    engine_caps(cfg, &c);
    for (int i = 0; i < MUI_N; i++) {
        if (caps[i] < 0) continue;
        u->on[i] = engine_can(&c, caps[i]);
        u->why[i] = u->on[i] ? NULL : c.why[caps[i]] ? c.why[caps[i]] : "not with this engine";
    }
    int hcs = cfg->engine == ENGINE_HCS;
    u->on[MUI_SECURE_BOOT] = hcs;
    u->why[MUI_SECURE_BOOT] = hcs ? NULL : "with this engine, Secure Boot is the UEFI variables the VM was made with (New VM)";
    /* vslop's own devices (3D virtio-gpu, shared folders, USB devices,
     * virtio input): kept in vm.cfg for that engine; the HCS start does not
     * pass them and vslop -engine hcs ignores vm.cfg's with a note */
    u->on[MUI_NATIVE_DEVICES] = !hcs;
    u->why[MUI_NATIVE_DEVICES] = hcs ? "3D graphics (vslop's virtio-gpu; with Hyper-V use GPU partition), shared folders and USB devices "
                                       "are vslop's own engine's: kept in vm.cfg for it, ignored with the HCS engine. Sound and the microphone work "
                                       "in a Windows guest that has the guest tools" : NULL;
    /* the network: with HCS, a card in vm.cfg is one adapter on Hyper-V's
     * Default Switch; the cards' own settings are the native engine's */
    u->on[MUI_NET] = 1;
    u->why[MUI_NET] = hcs ? MGR_HCS_NET_NOTE : NULL;
    /* the manager's running-VM actions that are vslop's own window or
     * control commands (ctl/hcs_ctl.c answers the rest): greyed with why */
    u->on[MUI_VIEW] = 1;   /* HCS: its own window to the front (ctl/hcs_ctl.c "window") */
    u->why[MUI_VIEW] = NULL;
    u->on[MUI_SHOT] = !hcs;
    u->why[MUI_SHOT] = hcs ? "take it in the VM's window: Machine > Screenshot" : NULL;
    u->on[MUI_TPM_FILE] = !hcs;
    u->why[MUI_TPM_FILE] = hcs ? "Hyper-V keeps its vTPM in the guest state file (<disk>.vmgs), not in a file of its own" : NULL;
}

/* The manager's part of the HCS network (core/hcs_doc.h hcs_net_plan()):
 * a VM with a network card and no MAC of its own (,mac= or "hcs-mac")
 * gets "hcs-mac" with Hyper-V's prefix and rnd's three bytes, so the
 * guest keeps its NIC and DHCP lease across starts. 1 = added (vm.cfg is
 * to be saved), 0 = nothing to do. */
static int mgr_hcs_mac_ensure(MgrVm *vm, const uint8_t rnd[3])
{
    if (mgr_vm_engine(vm) != ENGINE_HCS || !vm->net[0] || mgr_net_has_prefix(vm->net, "mac=") || mgr_other_get(vm, "hcs-mac")) return 0;
    char m[18];
    snprintf(m, sizeof m, "00:15:5d:%02x:%02x:%02x", rnd[0], rnd[1], rnd[2]);
    return mgr_other_set(vm, "hcs-mac", m);
}

/* The engine's limits as lines "name: why" (the Engine page's note),
 * every capability engine_caps() turns off. 1 = it fit. */
static int mgr_engine_limits(const EngineCfg *cfg, char *out, size_t outn)
{
    EngineCaps c;
    size_t o = 0;
    engine_caps(cfg, &c);
    out[0] = 0;
    for (int i = 0; i < ECAP_COUNT; i++) {
        if (engine_can(&c, i)) continue;
        int w = snprintf(out + o, outn - o, "%s%s: %s", o ? "\r\n" : "", engine_cap_name(i), c.why[i] ? c.why[i] : "no");
        if (w < 0 || (size_t)w >= outn - o) return 0;
        o += (size_t)w;
    }
    return 1;
}

/* ------------------------------------------------------- elevation */
/* The one decision whether a start of vm needs administrator rights: a
 * GPU partition, which Hyper-V gives only to an elevated process; and
 * any HCS VM while this user's token is not in "Hyper-V Administrators"
 * (Windows lets only administrators and that group use the Host Compute
 * Service). The native engine never needs it. admin: the manager itself
 * already runs elevated (its children are, too); hvadmin: the token is in
 * "Hyper-V Administrators". 1 = start vslop.exe through one elevation
 * prompt ("runas"). */
static int mgr_run_elevated(const MgrVm *vm, int admin, int hvadmin)
{
    return !admin && mgr_vm_engine(vm) == ENGINE_HCS && (mgr_vm_gpu(vm) == GPU_PARTITION || !hvadmin);
}

#define MGR_HVADMINS_CMD "net localgroup \"Hyper-V Administrators\" %USERNAME% /add"
/* The explanation shown before the first such prompt of a manager run
 * (not for a GPU partition, which needs the prompt anyway). pending: the
 * account is in the group already, the token not yet (it was added after
 * signing in). */
static void mgr_hvadmin_text(int pending, char *out, size_t outn)
{
    if (pending)
        snprintf(out, outn,
                 "Your account is already in \"Hyper-V Administrators\", but Windows gives a group's rights only when you sign in. "
                 "Sign out of Windows and in again to finish; until then Windows asks for permission at each start of an HCS VM.");
    else
        snprintf(out, outn,
                 "Windows lets only administrators and members of \"Hyper-V Administrators\" run Hyper-V VMs, so for now Windows "
                 "will ask for permission at each start of an HCS VM.\n\n"
                 "To stop the prompts, add yourself once from an elevated command prompt:\n\n    %s\n\n"
                 "then sign out of Windows and in again. The group gives control over all Hyper-V VMs on this PC. "
                 "vslop never changes groups itself.", MGR_HVADMINS_CMD);
}
/* ShellExecuteEx's error for a declined elevation prompt (ERROR_CANCELLED) */
#define MGR_RUNAS_DECLINED 1223ul

/* What vslop.exe's log of a failed HCS start asks of the user (the
 * phrases src/host/hcs_win.c prints): MGR_HINT_HVADMINS, join the group;
 * MGR_HINT_CERT, add the VM worker's certificate; 0, neither. */
enum { MGR_HINT_NONE, MGR_HINT_HVADMINS, MGR_HINT_CERT };
/* An elevated start's console.log: vslop.exe writes its first line into it
 * at once (vslop.c console_log_to()), so a log with no "vslop:" line means
 * it never could; its messages then are in MGR_LOG_FALLBACK, FOLDER being
 * the VM folder's name. 1 = no line of vslop's. */
#define MGR_LOG_FALLBACK "%LOCALAPPDATA%\\VirtualSlop\\FOLDER-console.log"
static int mgr_log_vslop_silent(const char *log)
{
    if (!log) return 1;
    for (const char *l = log; *l; ) {
        if (!strncmp(l, "vslop:", 6)) return 0;
        const char *nl = strchr(l, '\n');
        if (!nl) break;
        l = nl + 1;
    }
    return 1;
}
static int mgr_hcs_hint(const char *log)
{
    if (!log) return MGR_HINT_NONE;
    if (strstr(log, "-engine hcs:") && strstr(log, "\"Hyper-V Administrators\"") && strstr(log, "net localgroup"))
        return MGR_HINT_HVADMINS;
    if (strstr(log, "-engine hcs:") && strstr(log, "TLS certificate") && strstr(log, "-hcs-cert create"))
        return MGR_HINT_CERT;
    return MGR_HINT_NONE;
}

/* ------------------------------------------------------------ disk */
/* The disk an HCS VM runs on: hda (relative to vmdir) as src, and the
 * VHD it runs on (hcs_disk_plan(): the disk itself for a .vhd or .vhdx,
 * else <vmdir>/<name>.vhd, made from it once). HCS_DISK_USE,
 * HCS_DISK_CONVERT, or 0 with err. */
static int mgr_hcs_disk(const MgrVm *vm, const char *vmdir, char *src, size_t srcn, char *vhd, size_t vhdn, char *err, size_t errn)
{
    if (!vm->hda[0]) { snprintf(err, errn, "The HCS engine runs a VM from its hard disk, and this VM has none."); return 0; }
    if (mgr_path_abs(vm->hda) ? !mgr_copy(src, srcn, vm->hda) : !mgr_join(vmdir, vm->hda, src, srcn)) {
        snprintf(err, errn, "The disk's path is too long.");
        return 0;
    }
    char e[300];
    int k = hcs_disk_plan(src, vmdir, vhd, vhdn, e, sizeof e);
    if (!k) snprintf(err, errn, "%s", e);
    return k;
}

/* The conversion: the image src (any size up to VHD_MAX_BYTES; raw when
 * in no known format) into a dynamic VHD through wr. id: random;
 * timestamp: seconds since 2000-01-01. progress may be NULL; cancel (may
 * be NULL) is read between blocks. 1 = written; 0 with err (the caller
 * deletes the file). */
typedef struct {
    Img *im;
    volatile int *cancel;
    char *err; size_t errn;
} MgrConvRd;
static int mgr_conv_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    MgrConvRd *r = (MgrConvRd *)ctx;
    if (r->cancel && *r->cancel) { snprintf(r->err, r->errn, "cancelled"); return 0; }
    return img_read(r->im, off, (uint8_t *)buf, n, r->err, r->errn);
}
static int mgr_hcs_convert(const ImgSrc *src, VhdWriteFn wr, void *wr_ctx, VhdProgressFn progress, void *progress_ctx,
                           volatile int *cancel, const uint8_t id[16], uint32_t timestamp, uint64_t *stored, char *err, size_t errn)
{
    char e[300] = "";
    Img *im = img_open(src, VHD_MAX_BYTES, 1, NULL, NULL, e, sizeof e);
    if (!im) { snprintf(err, errn, "%s", e[0] ? e : "the image cannot be read"); return 0; }
    MgrConvRd r = { im, cancel, e, sizeof e };
    VhdWriteJob j;
    memset(&j, 0, sizeof j);
    j.size = img_size(im);
    memcpy(j.id, id, 16);
    j.timestamp = timestamp;
    j.rd = mgr_conv_read; j.rd_ctx = &r;
    j.wr = wr; j.wr_ctx = wr_ctx;
    j.progress = progress; j.progress_ctx = progress_ctx;
    char ve[300] = "";
    int ok = vhd_write_dynamic(&j, stored, ve, sizeof ve);
    img_close(im);
    if (!ok) snprintf(err, errn, "%s", e[0] ? e : ve);
    return ok;
}

/* ------------------------------------------------ BitLocker and engines
 * Each engine has its own virtual TPM (vslop's TPM file; Hyper-V's in the
 * .vmgs), so a Windows that uses BitLocker with the TPM asks for its
 * recovery key after the engine is switched. Before the manager saves an
 * engine change it looks at the VM's disks, read-only, for a BitLocker
 * volume (disk/fve_probe.h) through the readers it already has: VHDX
 * (disk/disk_vhdx.c), else VDI, VHD and raw (disk/img_read.c). A disk that
 * cannot be read (a differencing VDI, a VHDX with a log to replay, a
 * broken table) is "could not be checked", never "no BitLocker". */
typedef struct { Img *im; Vhdx *vx; char *err; size_t errn; } MgrFveRd;
static int mgr_fve_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    MgrFveRd *r = (MgrFveRd *)ctx;
    return r->vx ? vhdx_read(r->vx, off, buf, n) : img_read(r->im, off, (uint8_t *)buf, n, r->err, r->errn);
}
/* FVE_FOUND, FVE_NONE or FVE_UNKNOWN (why) for the image src */
static int mgr_fve_image(const ImgSrc *src, char *why, size_t whyn)
{
    uint8_t head[8];
    char e[300] = "";
    MgrFveRd r = { NULL, NULL, e, sizeof e };
    uint64_t size;
    if (src->size < sizeof head || !src->pread(src->ctx, 0, head, sizeof head)) { snprintf(why, whyn, "the disk cannot be read"); return FVE_UNKNOWN; }
    if (vhdx_probe(head, sizeof head)) {
        VhdxIo io;
        memset(&io, 0, sizeof io);
        io.pread = src->pread; io.ctx = src->ctx; io.size = src->size;
        if (!(r.vx = vhdx_open(&io, 0, 0, e, sizeof e))) { snprintf(why, whyn, "the VHDX cannot be read: %s", e); return FVE_UNKNOWN; }
        VhdxInfo inf;
        vhdx_info(r.vx, &inf);
        size = inf.size;
    } else {
        if (!(r.im = img_open(src, (uint64_t)1 << 50, 1, NULL, NULL, e, sizeof e))) {
            snprintf(why, whyn, "the disk cannot be read: %s", e[0] ? e : "unknown format");
            return FVE_UNKNOWN;
        }
        size = img_size(r.im);
    }
    char fw[200] = "";
    int k = fve_scan(mgr_fve_read, &r, size, NULL, NULL, fw, sizeof fw);
    if (k == FVE_UNKNOWN) snprintf(why, whyn, "%s", e[0] ? e : fw);
    if (r.vx) vhdx_close(r.vx);
    if (r.im) img_close(r.im);
    return k;
}
/* The dialog's text before an engine change of a VM: found (1) or could
 * not be checked (0, why: the disk's reason). from, to: engine_desc(). */
static void mgr_fve_text(int found, const char *disk, const char *why, const char *from, const char *to, char *out, size_t n)
{
    if (found)
        snprintf(out, n, "This VM's disk %s has a Windows volume that uses BitLocker.\n\n"
                 "The engines never share a TPM: each has its own virtual TPM, and an engine may have none at all (the HCS engine on a PC "
                 "without the full Hyper-V feature, or with the TPM off in Security). "
                 "So after switching from %s to %s Windows will probably ask for the BitLocker recovery key at the next start (with no "
                 "TPM: at every start), and Windows Hello PINs may need setting up again.\n\n"
                 "Have the recovery key before you switch: it is in the Microsoft account the PC was set up with "
                 "(account.microsoft.com/devices/recoverykey), or run in the VM, as administrator:  manage-bde -protectors -get C:\n\n"
                 "Switch anyway?  Yes: switch to %s.  No: stay on %s.", disk, from, to, to, from);
    else
        snprintf(out, n, "Whether this VM's disk %s uses BitLocker could not be checked (%s).\n\n"
                 "If Windows in it uses BitLocker: the engines never share a TPM (and an engine may have none), so after switching from "
                 "%s to %s Windows will probably ask for the BitLocker recovery key (with no TPM: at every start), and Windows Hello "
                 "PINs may need setting up again. Have the key first "
                 "(the Microsoft account, or in the VM as administrator:  manage-bde -protectors -get C:).\n\n"
                 "Switch anyway?  Yes: switch to %s.  No: stay on %s.", disk, why, from, to, to, from);
}

/* An HCS VM asked to stop, from its `stat` (untrusted text, only searched
 * for fixed phrases): MGR_STOP_CLEANING the VM is off and vslop cleans up
 * (the network, the guest state's sealing: console.log names the step),
 * MGR_STOP_FAILED Hyper-V refused to switch it off (it still runs),
 * MGR_STOP_RUNNING otherwise. */
enum { MGR_STOP_RUNNING, MGR_STOP_CLEANING, MGR_STOP_FAILED };
static int mgr_hcs_stop_state(const char *stat)
{
    const char *st = stat ? strstr(stat, "\nstate: ") : NULL;
    if (!st) return MGR_STOP_RUNNING;
    st += 8;
    size_t n = strcspn(st, "\n");
    if (n >= 16 && !strncmp(st, "off, cleaning up", 16)) return MGR_STOP_CLEANING;
    for (const char *p = st; p + 20 <= st + n; p++)
        if (!strncmp(p, "switching off failed", 20)) return MGR_STOP_FAILED;
    return MGR_STOP_RUNNING;
}

#endif /* VSLOP_MANAGER_ENGINE_H */
