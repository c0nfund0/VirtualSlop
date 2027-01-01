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
#define HCS_PORT_SOUND   50128u         /* core/fastaudio_proto.h FA_PORT: a Windows guest's sound and microphone */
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
                                     * HCS_PORT_FAST, HCS_PORT_SIGN and HCS_PORT_SOUND (the guest tools' channels) */
    int tpm;                        /* 1: a virtual TPM (SecuritySettings EnableTpm, isolation
                                     * GuestStateOnly); needs guest_state and runtime_state */
    const char *runtime_state;      /* the runtime state file (<disk>.vmrs), or NULL */
    const char *nic_endpoint;       /* the network adapter's HCN endpoint id (host/hcn_win.c), NULL = none */
    const char *nic_mac;            /* ... its MAC, "00-15-5D-XX-XX-XX" */
    const char *tools_iso;          /* the guest tools disc (-guest-tools), absolute; SCSI LUN 1, read-only; NULL = none */
    const char *cdrom;              /* -cdrom, absolute; SCSI LUN 2, read-only; NULL = none */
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
/* The Modify that changes a running VM's memory to mb MB (even, at most
 * HCS_MEM_MB_MAX: 0 otherwise). From Microsoft's HCS schema reference
 * (docs/LIVE_MEMORY.md); never sent yet: ECAP_MEMORY is off for this
 * engine until it was tried on Hyper-V (docs/HCS_ENGINE.md). */
#define HCS_MEM_MB_MAX (1ull << 24)
int hcs_doc_memory(JsonW *w, uint64_t mb);
/* HcsShutDownComputeSystem's options: the guest's shutdown integration
 * service. */
int hcs_doc_shutdown(JsonW *w);
/* NOT SENT YET (engine.c: ECAP_CPU_LIMIT off; docs/CPU_HOTPLUG.md "HCS" has
 * the owner's steps to try it): HcsModifyComputeSystem()'s document that
 * holds a running VM of `cpus` CPUs to milli thousandths of a processor
 * (0 = no limit). HCS_LIMIT_FULL = every CPU of the VM in full: Hyper-V's
 * unit in its WMI interface, assumed to be HCS's too. */
#define HCS_LIMIT_FULL 100000
int hcs_doc_cpu_limit(JsonW *w, int milli, int cpus);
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

/* ------------------------------------------------------------ network
 * One synthetic network adapter on Hyper-V's "Default Switch" (its NAT),
 * or without it on vslop's own network (HCS_OWN_NET_*),
 * through an HCN endpoint (host/hcn_win.c), when the VM has a network
 * card in vm.cfg (any "net" but none; no card: no adapter, as with the
 * native engine). The card's MAC is ,mac= of the first -net when given,
 * else -hcs-mac (vm.cfg "hcs-mac", the manager writes one at the first
 * HCS start so the guest keeps its NIC and DHCP lease), else one made from
 * the disk's path (stable while the VM stays where it is). A card that
 * keeps the guest in (restrict=, nohost, an internal network, a bridge,
 * dns=, dns-hosts=, -profile secure) gets NO adapter: the Default Switch
 * gives the internet, the LAN and this computer (fail closed). Port
 * forwards, capture, rates, IPv6, DNS logging and further cards are named
 * in notes and ignored. */
#define HCS_NET_SWITCH  "Default Switch"
#define HCS_EP_PREFIX   "VirtualSlop-"      /* the endpoints' names: HCS_EP_PREFIX + 16 hex digits */
/* vslop's own network, made only when the Default Switch is missing (the
 * Virtual Machine Platform without the full Hyper-V feature): one for all
 * HCS VMs, by this fixed id and name, an ICS network as WSL's (DHCP, DNS
 * proxy and NAT from Windows' Internet Connection Sharing), non-persistent
 * (gone at a restart), its subnet chosen by Windows; deleted when the last
 * VM on it stops (host/hcn_win.c). The flags ask HNS for a DHCP server:
 * ICS alone gives none (owner's PC, 90e6384: 169.254 in the guest). */
#define HCS_OWN_NET_NAME "VirtualSlop"
#define HCS_OWN_NET_ID   "5d0c3b7e-6a41-4f2c-9e8b-3c1a7f5e2d90"
/* EnableDnsProxy 1 | EnableDhcpServer 2 | EnableNonPersistent 8: the guest
 * asks for its address by DHCP (WSL's own network has no DHCP server: WSL
 * gives its guest the endpoint's address itself) */
#define HCS_NET_FLAG_DHCP  2
#define HCS_OWN_NET_FLAGS  (1 | HCS_NET_FLAG_DHCP | 8)
/* HcnCreateNetwork's settings for it: v2 (Microsoft's published HCN
 * schema 2.0: Name, Type "ICS", Flags HCS_OWN_NET_FLAGS),
 * or v1 = 1 the older form WSL sends (Name, Type, IsolateSwitch, Flags) */
int hcs_doc_own_network(JsonW *w, int v1);
/* An IPv4 prefix in HCN's answer: the first "IpAddressPrefix" or
 * "AddressPrefix" string anywhere in j that is "a.b.c.d/n" (untrusted,
 * bounded). 1 = *addr (host order) and *len set. */
int hcs_json_prefix4(const char *j, uint32_t *addr, int *len);
/* HCN's answer about an endpoint or network (untrusted): the first value
 * of key at any depth (a string, a number, an array's first one) when it
 * is made only of digits, hex letters, '.', ':', '/' and ',' (addresses,
 * a prefix, a number); 1 = out holds it. Nothing else (a name, a path, a
 * SID) comes out, so it may be logged. */
int hcs_json_addr(const char *j, const char *key, char *out, size_t outn);
/* The shape of an HCN answer (untrusted) for a debug log: its key names
 * in order with the nesting, e.g. "{Name Flags Ipams[{Type Subnets[{...}]}]}";
 * no values. A key that is not a plain identifier (letters, digits, '_',
 * at most 40: a name, a GUID or a path used as a key) shows as "?". Each
 * key at most once per object level is not checked: an array of 50
 * objects repeats; out ends in "..." when it is full. */
void hcs_json_keys(const char *j, char *out, size_t outn);

/* A CD image that is a VirtualSlop guest tools disc (ISO 9660, volume id
 * "VSLOP_TOOLS", tools/make_guest_tools.py) of another build than the
 * bundled one (vslop-tools.iso next to the program): an older disc's
 * agent may lack the HCS engine's Hyper-V socket. rd reads n bytes at off
 * (1 = all read); the images are untrusted, compared in bounded chunks.
 * HCS_TOOLS_NOT: not a tools disc (or unreadable); HCS_TOOLS_SAME: the
 * same bytes as the bundled one; HCS_TOOLS_OTHER: a tools disc that
 * differs (or no bundled one to compare with: bsize 0). */
enum { HCS_TOOLS_NOT, HCS_TOOLS_SAME, HCS_TOOLS_OTHER };
typedef int (*HcsRd)(void *ctx, uint64_t off, void *buf, size_t n);
int hcs_tools_disc(HcsRd rd, void *a, uint64_t asize, HcsRd rdb, void *b, uint64_t bsize);
/* "a.b.c.d/n" -> host order; 1 = valid */
int hcs_prefix4_parse(const char *s, size_t n, uint32_t *addr, int *len);
/* 1 = the two IPv4 prefixes share an address */
int hcs_prefix4_overlap(uint32_t a, int alen, uint32_t b, int blen);
enum { HCS_MAC_NONE, HCS_MAC_NET, HCS_MAC_OPT, HCS_MAC_DERIVED };
typedef struct {
    int on;                         /* 1: an adapter */
    char mac[18];                   /* "00-15-5D-XX-XX-XX" */
    int mac_from;                   /* HCS_MAC_* */
    char blocked[300];              /* not empty: the card contains the guest (restrict=, nohost, an
                                     * internal network, a bridge, dns=/dns-hosts=, -profile secure),
                                     * which the Default Switch cannot: no adapter, and why */
} HcsNet;
/* argv as for hcs_args_check(); hcs_mac: -hcs-mac's value or NULL; seed:
 * the disk's absolute path; profile_secure: the build's default profile
 * (argv's -profile overrides it). Fails closed: a first card whose settings
 * keep the guest in (n->blocked says which) gets no adapter. 0 with err
 * for a MAC that is not a unicast one. notes: what of -net is not used
 * (empty: nothing). */
int hcs_net_plan(int argc, char **argv, const char *hcs_mac, const char *seed, int profile_secure, HcsNet *n, char *notes,
                 size_t notesn, char *err, size_t errn);
/* "XX:XX:XX:XX:XX:XX" or with '-': six hex pairs, unicast (bit 0 of the
 * first byte clear), not all zeros. 1 = out holds it as "XX-XX-..",
 * upper case. */
int hcs_mac_parse(const char *s, size_t len, char out[18]);
/* Hyper-V's prefix 00-15-5D and three bytes: from b, or from seed's hash */
void hcs_mac_bytes(const uint8_t b[3], char out[18]);
void hcs_mac_derive(const char *seed, char out[18]);
/* The VM's endpoint name: HCS_EP_PREFIX + 16 hex digits of seed's hash
 * (case folded: Windows paths). */
void hcs_endpoint_name(const char *seed, char *out, size_t outn);
/* HcnCreateEndpoint's settings (schema 2.0): the network, the name, the MAC */
int hcs_doc_endpoint(JsonW *w, const char *network_id, const char *name, const char *mac);
/* Reading HCN's answers (untrusted text, bounded): the string value of
 * key at the top level of a JSON object (1 = found, fit, and has no
 * escapes); the GUID strings of a top-level JSON array (count, at most
 * max; other values skipped). */
int hcs_json_str(const char *j, const char *key, char *out, size_t outn);
int hcs_json_ids(const char *j, char ids[][40], int max);

#endif /* VSLOP_CORE_HCS_DOC_H */
