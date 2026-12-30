/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hcs_doc.h - the portable half of "-engine hcs" (docs/HCS_ENGINE.md): a
 * Windows guest run by Hyper-V through the Host Compute Service (HCS,
 * computecore.dll) instead of vslop's own machine, so that it can get a
 * GPU partition. The HCS calls, the window and the certificate are
 * Windows-only (src/host/hcs_win.c, hcs_view_win.c, hcs_cert_win.c); what
 * is decided before them is here, in plain C, so it is tested on Linux:
 *
 *  - which of the VM's options this mode uses, which it leaves out with a
 *    note, and which it refuses (hcs_args_check());
 *  - which disk file the VM runs on (hcs_disk_plan(), hcs_disk_header_ok());
 *  - the documents sent to HCS (hcs_doc_create(), hcs_doc_gpu(),
 *    hcs_doc_shutdown()), written with core/json_w.h, so every value is
 *    escaped and nothing from vm.cfg is pasted into the JSON.
 *
 * Attackers (docs/CODING.md 2): vm.cfg and the disk image are files the
 * user opens. Paths the owner named in vm.cfg are trusted as paths, but
 * their text is still only ever a JSON string value; the disk's header is
 * read as untrusted bytes. The guest never reaches this code: in this mode
 * the guest runs under Hyper-V, and vslop only drives the VM from outside.
 *
 * Facts used: Microsoft's public HCS documentation (schema 2.x) and the
 * JSON microsoft/WSL sends (MIT; field names and call order only), as
 * proven on the owner's host by tools/gpup-hcs/gpup_hcs_probe.c on
 * research/gpup-hcs (docs/GPUP_PLAN.md option C, 5.8-5.14). Written fresh.
 */
#ifndef VSLOP_CORE_HCS_DOC_H
#define VSLOP_CORE_HCS_DOC_H
#include <stddef.h>
#include <stdint.h>
#include "core/json_w.h"

/* -engine and -gpu (core/options.c) */
enum { ENGINE_NATIVE, ENGINE_HCS };     /* native: WHP on Windows, KVM on Linux */
enum { GPU_NONE, GPU_PARTITION };

#define HCS_SCHEMA_MINOR 7              /* schema 2.7: WSL's on Windows 11, the probe's */
#define HCS_MEM_MIN_MB   512u
#define HCS_MEM_MAX_MB   (1u << 20)     /* 1 TB */
#define HCS_CPUS_MAX     64
#define HCS_RES_W        1600           /* the synthetic video's mode */
#define HCS_RES_H        900
#define HCS_OWNER        "VirtualSlop"

/* Hyper-V socket ports (service id <port>-facb-11e6-bd58-64006a7986d3,
 * the Linux AF_VSOCK port number). The guest agent's channel, the fast
 * view's own picture stream (docs/ENGINES.md: why it is apart), and the
 * module signing service (DKMS in a Linux guest with Secure Boot). */
#define HCS_PORT_AGENT   50126u
#define HCS_PORT_FAST    50125u         /* core/fastview_proto.h FV_PORT */
#define HCS_PORT_SIGN    50127u         /* ctl/sign_svc.h SGN_PORT: modules signed for a Linux guest */
/* Secure Boot templates of Hyper-V's UEFI: Microsoft's Windows keys (a
 * Windows guest), Microsoft's UEFI CA (third-party loaders: Ubuntu's shim) */
#define HCS_SB_WINDOWS   "1734c6e8-3154-4dda-ba5f-a874cc483422"
#define HCS_SB_UEFI_CA   "272e7447-90a4-4563-a4b9-8e4ab00526ce"

/* ------------------------------------------------------------ options
 * argv: the run's options after -config is expanded (cfg_expand_argv()),
 * argv[0] the program. Every word starting with '-' is looked up in the
 * mode's table: used, left out (named in notes, one line), or refused (1
 * line in err, saying what to remove). A word no table knows is refused:
 * fail closed, so an option added later is refused here until someone
 * decides what it means for this mode. Exactly one hard disk (-hda or a
 * -drive that is not a CD) must be given. 1 = ok. */
int hcs_args_check(int argc, char **argv, char *err, size_t errn, char *notes, size_t notesn);
/* The same, knowing which options were given by hand: hand_argv is the
 * command line before -config's expansion. An option refused (or unknown)
 * that came only from vm.cfg - a native-engine setting of a VM that runs on
 * both engines (-gpu3d, -audio, -share, -serial, ...) - is named in
 * ignored instead ("ignored with the HCS engine") and the start goes on;
 * given by hand it is still refused. hand_argv NULL: all by hand. */
int hcs_args_check_src(int argc, char **argv, int hand_argc, char **hand_argv, char *err, size_t errn, char *notes, size_t notesn,
                       char *ignored, size_t ignoredn);

/* --------------------------------------------------------------- disk
 * The disk the VM runs on. A .vhd or .vhdx is used as it is (Hyper-V
 * opens it in place). Any other image vslop reads (raw, VDI) is converted
 * once into a dynamic VHD in the VM's folder, named after the image
 * (disk.vdi -> disk.vhd), and that VHD is the VM's disk from then on
 * while the engine is hcs; the image is no longer written. A .vbox
 * (VirtualBox's machine file) is refused: its snapshots and chain are
 * not this mode's. folder: the VM's folder (vm.cfg's), or NULL for the
 * image's own folder. out: the VHD's path. Returns HCS_DISK_USE,
 * HCS_DISK_CONVERT, or 0 with err. */
enum { HCS_DISK_USE = 1, HCS_DISK_CONVERT = 2 };
int hcs_disk_plan(const char *disk, const char *folder, char *out, size_t outn, char *err, size_t errn);
/* The first bytes of the image (n of them, untrusted): 0 with err for a
 * VDI that is a differencing image (a VirtualBox snapshot, or a linked
 * clone's disk): not this mode's yet. 1 otherwise. */
int hcs_disk_header_ok(const uint8_t *p, size_t n, char *err, size_t errn);

/* ---------------------------------------------------------- documents */
typedef struct {
    const char *vhd;                /* the VM's disk: absolute path */
    uint32_t memory_mb;             /* HCS_MEM_MIN_MB..HCS_MEM_MAX_MB */
    int cpus;                       /* 1..HCS_CPUS_MAX */
    int width, height;              /* synthetic video, 640x480..7680x4320 */
    const char *view_pipe;          /* basic-session pipe (\\.\pipe\NAME.BasicSession), NULL = none */
    const char *user_sid;           /* who may open it: S-1-..., with view_pipe */
    int guest_os;                   /* GUEST_OS_WINDOWS or GUEST_OS_LINUX (core/engine.h): the template */
    int secure_boot;                /* 1: Secure Boot with the guest's template */
    const char *guest_state;        /* the guest state file (<disk>.vmgs: UEFI variables, the vTPM), or
                                     * NULL: fresh variables in memory each run */
    int guest_ports;                /* 1: the Hyper-V socket service table for HCS_PORT_AGENT,
                                     * HCS_PORT_FAST and HCS_PORT_SIGN (the guest tools' channels) */
    int tpm;                        /* 1: a virtual TPM (SecuritySettings EnableTpm, isolation
                                     * GuestStateOnly); needs guest_state and runtime_state */
    const char *runtime_state;      /* the runtime state file (<disk>.vmrs), or NULL */
} HcsVmDoc;
/* The create document: schema 2.HCS_SCHEMA_MINOR, the compute system ends
 * with its last handle (vslop's process), Hyper-V's UEFI with or without
 * Secure Boot (no BootThis: with fresh variables it boots
 * \EFI\BOOT\BOOTX64.EFI from the disk's ESP; Linux's shim then adds its
 * entry and resets, which StopOnReset false allows), the guest state file
 * when given, the Shutdown and Heartbeat integration services,
 * the VHD on synthetic SCSI, synthetic video (with the basic-session pipe
 * when asked), keyboard and mouse, and HvSocket for SYSTEM and
 * Administrators only. 1 = written into w (fresh from jw_init()); 0 with
 * err for a value out of its bounds. */
int hcs_doc_create(const HcsVmDoc *d, JsonW *w, char *err, size_t errn);
/* The Modify that gives the VM a GPU partition after it started: every
 * host GPU, "Mirror", with the vendor extension (as WSL; "List" was
 * accepted but gave no vGPU, docs/GPUP_PLAN.md 5.9). */
int hcs_doc_gpu(JsonW *w);
/* HcsShutDownComputeSystem's options: the guest's shutdown integration
 * service. */
int hcs_doc_shutdown(JsonW *w);
/* The guest state file for VHD: the same path with ".vmgs" in place of
 * its extension (disk.vhd -> disk.vmgs), next to it. 1 = it fit. */
int hcs_guest_state_path(const char *vhd, char *out, size_t outn);
/* The same with ".vmrs": the runtime state file a vTPM needs. */
int hcs_runtime_state_path(const char *vhd, char *out, size_t outn);
/* -tpm / vm.cfg "tpm" for -engine hcs: "none" = off, any other value =
 * on (the vTPM's state lives in the guest state file, not in a file of
 * its own), not given = the guest OS's default (owner, 2026-12-29: on
 * for Windows, off for Linux). */
int hcs_tpm_wanted(int given, int none, int guest_os);/* -guest-os windows|linux, or vm.cfg's "os" (the manager's windows11,
 * linux, linux-secure, other): GUEST_OS_*, or -1 for an unknown value */
int hcs_guest_os_parse(const char *v);
/* The basic-session pipe's name for compute system id (a GUID's text):
 * \\.\pipe\vslop-hcs-ID.BasicSession. 1 = it fit. */
int hcs_view_pipe_name(const char *id, char *out, size_t outn);

#endif /* VSLOP_CORE_HCS_DOC_H */
