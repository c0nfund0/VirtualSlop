/* SPDX-License-Identifier: GPL-3.0-or-later */
/* options.c - see options.h. */
#include "core/options.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include "core/vslop_config.h"
#include "core/fw_bundled.h"
#include "core/kbd_layout.h"
#include "core/machine.h"
#include "core/vm_crash.h"
#include "core/sandbox.h"
#include "core/profile.h"
#include "core/mem_pages.h"
#include "core/vslop_snap.h"
#include "core/cpu_hyperv.h"
#include "core/cpu_prio.h"
#include "core/capture.h"
#include "core/hcs_doc.h"
#include "core/engine.h"
#include "bios/bios_disk.h"
#include "disk/disk_vdi.h"
#include "disk/disk_guard.h"
#include "disk/drives.h"
#include "disk/disk_snap.h"
#include "disk/disk_resize.h"
#include "dev/dev_fw.h"
#include "dev/dev_tpm.h"
#include "dev/tpm_file.h"
#include "dev/dev_smbios.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_blk.h"
#include "dev/dev_hda.h"
#include "dev/usb_pass.h"
#include "dev/dev_virtiofs.h"
#include "net/net_user.h"
#include "ctl/agent.h"
#include "dev/dev_virtio_rng.h"
#include "dev/dev_cpuhp.h"
#include "dev/dev_virtio_mem.h"

VmOpts vm_opts;

/* Help text that differs between the builds: WL(windows, linux). */
#ifdef _WIN32
#define WL(w, l) w
#else
#define WL(w, l) l
#endif

static int opt_m(const char *v)
{
    uint64_t mb = strtoull(v, NULL, 10);
    if (mb > RAM_MB_MAX) return 0;   /* 16 TiB and up: mb << 20 would wrap uint64_t near 2^44 (AUD-14) */
    ram_set_mb(mb); vm_opts.ram_given = 1; return 1;
}
static int opt_mb(const char *v, uint64_t *out)   /* a number of MB, 1 to RAM_MB_MAX, and nothing after it */
{
    char *e;
    if (*v < '0' || *v > '9') return 0;
    uint64_t mb = strtoull(v, &e, 10);
    if (*e || !mb || mb > RAM_MB_MAX) return 0;
    *out = mb << 20;
    return 1;
}
static int opt_mem_max(const char *v) { return opt_mb(v, &g_mem_max); }
static int opt_mem_now(const char *v) { return opt_mb(v, &g_mem_now); }
static int opt_smp(const char *v) { g_ncpu = atoi(v); return g_ncpu >= 1 && g_ncpu <= 64; }
static int opt_mem_pages(const char *v) { return mem_pages_option(v); }
static int opt_uuid(const char *v) { return smbios_uuid_parse(v, g_uuid); }
static int opt_net(const char *v) { return net_option(v); }
static int opt_nic(const char *v) { return nic_option(v); }
static int opt_kbd(const char *v)
{
    if (!strcmp(v, "fi") || !strcmp(v, "se")) g_kbd_fi = 1;
    else if (!strcmp(v, "us")) g_kbd_fi = 0;
    else return 0;
    return 1;
}
static int opt_vga(const char *v)
{
    if (!strcmp(v, "virtio")) g_vga_virtio = 1;
    else if (!strcmp(v, "std")) g_vga_virtio = 0;
    else return 0;
    return 1;
}
/* -monitors N: the virtio GPU's scanouts, 1-4 */
static int opt_monitors(const char *v)
{
    if (v[0] < '1' || v[0] > '0' + VGPU_MAX_SCANOUTS || v[1]) return 0;
    g_monitors = v[0] - '0';
    return 1;
}
/* -gpu3d, -gpu3d on, -gpu3d off (the value optional, as -nested's: a
 * following word is taken as it only when it is on or off, so a disk name
 * after a bare -gpu3d stays a disk) */
static int gpu3d_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-gpu3d")) return 0;
    const char *v = *i + 1 < argc ? argv[*i + 1] : "";
    if (!strcmp(v, "off")) { g_gpu3d = 0; ++*i; }
    else { g_gpu3d = 1; if (!strcmp(v, "on")) ++*i; }
    return 1;
}
static int opt_rtc(const char *v)
{
    if (!strcmp(v, "utc")) g_rtc_utc = 1;
    else if (!strcmp(v, "local") || !strcmp(v, "localtime")) g_rtc_utc = 0;
    else return 0;
    return 1;
}
/* -tpm FILE, or -tpm none: no TPM, not even the default one (tpm_default()) */
static int opt_tpm(const char *v)
{
    if (!*v) return 0;
    g_tpm_none = !strcmp(v, "none");
    g_tpm_path = g_tpm_none ? NULL : v;
    return 1;
}
/* -tpm-protect user|none: a separate option rather than -tpm FILE,protect=
 * because -tpm's value is a path (vm.cfg resolves it against the VM's
 * folder, and a Windows file name may hold a comma) or the word none, and
 * the default TPM (DISK.tpm) has no -tpm at all to carry it. The Linux
 * build has no DPAPI: user is refused here, with the reason. */
static int opt_tpm_protect(const char *v)
{
    if (!strcmp(v, "none")) { g_tpm_protect = TPM_PROTECT_NONE; return 1; }
#ifdef _WIN32
    if (!strcmp(v, "user")) { g_tpm_protect = TPM_PROTECT_USER; return 1; }
#endif
    return 0;
}
/* -nested, -nested on, -nested off (the value is optional: vslop has no
 * arguments that are not options, so a following on/off can only be it) */
static int nested_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-nested")) return 0;
    const char *v = *i + 1 < argc ? argv[*i + 1] : "";
    if (!strcmp(v, "off")) { vm_opts.nested_opt = -1; ++*i; }
    else { vm_opts.nested_opt = 1; if (!strcmp(v, "on")) ++*i; }
    return 1;
}
/* -x2apic, -x2apic on, -x2apic off (the value optional, as -nested's) */
static int x2apic_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-x2apic")) return 0;
    const char *v = *i + 1 < argc ? argv[*i + 1] : "";
    if (!strcmp(v, "off")) { vm_opts.x2apic_opt = -1; ++*i; }
    else { vm_opts.x2apic_opt = 1; if (!strcmp(v, "on")) ++*i; }
    return 1;
}
/* -hyperv [on|off|LIST]: the value is optional ("-hyperv" alone is on); a
 * following word is taken as it only when it looks like one (hv_is_value()),
 * so the Linux build's bare disk name after it stays a disk. */
static int hyperv_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-hyperv")) return 0;
    const char *v = *i + 1 < argc && hv_is_value(argv[*i + 1]) ? argv[++*i] : "on";
    char err[300];
    if (!hv_parse(v, &vm_opts.hyperv, &vm_opts.hyperv_named, err, sizeof err)) die("%s", err);
    return 1;
}
static int opt_priority(const char *v)
{
    int p = cpu_prio_parse(v);
    if (p < 0) return 0;
    g_cpu_prio = p; g_cpu_prio_given = 1;
    return 1;
}
static int opt_cpu_limit(const char *v)
{
    int n = cpu_limit_parse(v);
    if (n < 0) return 0;
    g_cpu_limit = n;
    return 1;
}
/* -engine native|hcs: hcs is the Windows build's (src/host/hcs_win.c);
 * whp and kvm name the native engine of their own build */
static int opt_engine(const char *v)
{
    if (!strcmp(v, "native") || !strcmp(v, WL("whp", "kvm"))) { vm_opts.engine = ENGINE_NATIVE; return 1; }
#ifdef _WIN32
    if (!strcmp(v, "hcs")) { vm_opts.engine = ENGINE_HCS; return 1; }
#endif
    return 0;
}
/* -gpu none|partition: partition needs -engine hcs (checked by vslop.c
 * once every option is read; the Linux build has none) */
static int opt_gpu(const char *v)
{
    if (!strcmp(v, "none") || !strcmp(v, "off")) { vm_opts.gpu = GPU_NONE; return 1; }
#ifdef _WIN32
    if (!strcmp(v, "partition")) { vm_opts.gpu = GPU_PARTITION; return 1; }
#endif
    return 0;
}
/* -guest-os windows|linux (vm.cfg "guest-os"; the manager's "os" values
 * windows11 and linux-secure too): -engine hcs's Secure Boot template and
 * guest tools */
static int opt_guest_os(const char *v)
{
    int g = hcs_guest_os_parse(v);
    if (g < 0) return 0;
    vm_opts.guest_os = g;
    return 1;
}
/* -secure-boot on|off: -engine hcs's UEFI (on by default there); the
 * native engine's Secure Boot is its UEFI store's keys (-bios-vars) */
static int opt_secure_boot(const char *v)
{
    if (!strcmp(v, "on")) vm_opts.secure_boot = 1;
    else if (!strcmp(v, "off")) vm_opts.secure_boot = 0;
    else return 0;
    return 1;
}
/* -guest-state FILE: -engine hcs's guest state file (UEFI variables, the
 * vTPM's state) in place of the disk's name + .vmgs (vm.cfg resolves it
 * against the VM's folder) */
static int opt_guest_state(const char *v)
{
    if (!*v) return 0;
    vm_opts.guest_state = v;
    return 1;
}
static int opt_hcs_mac(const char *v)
{
    char m[18];
    if (!hcs_mac_parse(v, strlen(v), m)) return 0;
    vm_opts.hcs_mac = v;
    return 1;
}
static int opt_share(const char *v)
{
    char err[200];
    if (!vfs_parse_opt(v, err, sizeof err)) die("%s", err);
    return 1;
}

const OptDef opts_machine[] = {
    OPT_V("-m", opt_m, NULL, NULL),
    OPT_V("-mem-max", opt_mem_max, "-mem-max: a number of MB (up to 16777216)", VMEM_USAGE),
    OPT_V("-mem-now", opt_mem_now, "-mem-now: a number of MB (up to 16777216)", NULL),
    OPT_S("-hda", &vm_opts.hda, NULL),
    OPT_S("-fda", &vm_opts.fda, NULL),
    OPT_S("-cdrom", &vm_opts.cdrom, NULL),
    OPT_H("-cd-drive", cd_drive_option,
          WL("  -cd-drive [on|off]  without -cdrom, an empty CD drive all the same (default on),\n"
             "            for a disc put in while the machine runs (Devices > Insert disc...,\n"
             "            the control port's cdrom insert); off: none\n",
             "  -cd-drive [on|off]  without -cdrom, an empty CD drive all the same (default on),\n"
             "            for a disc put in while the machine runs (the control port's\n"
             "            cdrom insert); off: none\n")),
    OPT_S("-initrd", &vm_opts.initrd, NULL),
    OPT_S("-append", &vm_opts.append, NULL),
    OPT_S("-kernel", &vm_opts.kernel,
          WL("  -kernel   start a Linux kernel directly, no window: this console is its\n"
             "            serial console (default command line: console=ttyS0; default\n"
             "            RAM 256 MB). Ctrl-] quits\n",
             "  -kernel   start a Linux kernel directly; the terminal becomes its serial\n"
             "            console (default command line: console=ttyS0; default RAM 256 MB)\n")),
    OPT_S("-boot", &boot_order,
          "  -boot     boot order letters: a=floppy c=hard disk d=cdrom (default cda)\n"),
    OPT_F("-nofast", &g_bios_fast, 0,
          "  -nofast   answer every BIOS call in the host (slower; for comparison)\n"),
    OPT_F("-noapic", &vm_opts.noapic, 1,
          "  -noapic   no local or I/O APIC: interrupts through the PIC only\n"),
    OPT_H("-x2apic", x2apic_option,
          WL("  -x2apic [on|off]  the local APICs offer x2APIC mode (MSR access: cheaper\n"
             "            interrupts and IPIs for a guest that turns it on). On by default (off\n"
             "            with -noapic, or where this Windows lacks it: a note)\n",
             "  -x2apic [on|off]  the local APICs offer x2APIC mode (MSR access) to the\n"
             "            guest. On by default (off with -noapic)\n")),
    OPT_V("-smp", opt_smp, "-smp must be between 1 and 64",
          "  -smp N    N virtual CPUs (default 1; needs the APIC)\n"),
    OPT_V("-max-cpus", cpu_max_option, "-max-cpus must be between 1 and 64",
          "  -max-cpus M  the CPU count can be changed while a Linux guest runs, up to M (the\n"
          "            control port's \"cpu count N\"); it starts with -smp. Every CPU is then a\n"
          "            socket of its own. Not for Windows, which takes no CPU while it runs\n"),
    OPT_V("-priority", opt_priority, "-priority: auto, normal, above, highest, critical, mmcss or high",
          WL("  -priority P  how the threads that run the guest CPUs compete with this\n"
             "            computer's other programs (the window and helpers stay normal):\n"
             "            normal; above, highest, critical (thread priority; critical: time\n"
             "            critical); mmcss (the Multimedia Class Scheduler's Games task: stalls\n"
             "            of about 2 ms by design); high (the whole process, as start /high).\n"
             "            auto (default): critical, or above when -smp is more than this\n"
             "            computer's logical processors less two. At normal, a busy host (a\n"
             "            browser download) took up to a quarter of the guest's CPU time\n",
             "  -priority P  Windows only (auto, normal, above, highest, critical, mmcss,\n"
             "            high): here the guest CPUs' threads stay at normal priority (a note)\n")),
    OPT_V("-cpu-limit", opt_cpu_limit, "-cpu-limit: a whole percent, 1 to 100",
          "  -cpu-limit PERCENT  the guest CPUs get at most PERCENT of this computer's CPU\n"
          "            time, counted over all its logical processors together (on 16 of them,\n"
          "            25 = 4 processors' worth); none by default. A busy guest pauses once its\n"
          "            share of a moment is used up (stalls by design): for background VMs.\n"
          "            The control port's \"cpu limit\" changes it while the VM runs\n"),
    OPT_V("-mem-pages", opt_mem_pages, "-mem-pages: small, large or auto",
          WL("  -mem-pages small|large|auto  guest RAM in large (2 MB) pages, for big working\n"
             "            sets (fewer TLB misses). Needs the Windows right \"Lock pages in memory\"\n"
             "            (granted once by an administrator; vslop says how); the RAM is locked\n"
             "            (never paged out). small: normal pages (default); large: refuse to\n"
             "            start without (the window asks); auto: large when it can, else normal\n",
             "  -mem-pages small|large|auto  guest RAM in transparent huge pages (2 MB), for\n"
             "            big working sets; no privilege, needs THP madvise or always on the\n"
             "            host. small: normal pages (default); large: refuse to start where THP is\n"
             "            off; auto: huge pages when it can, else normal with a note\n")),
    OPT_H("-nested", nested_option,
          WL("  -nested [on|off]  nested virtualization: the guest gets VT-x or AMD-V and can run\n"
             "            its own hypervisor (Hyper-V, WSL2, KVM). Off by default (a Windows guest\n"
             "            that sees it turns on its own Hyper-V: slower); needs the APIC.\n"
             "            A snapshot cannot be saved while the guest has it on\n",
             "  -nested [on|off]  nested virtualization: the guest gets VT-x or AMD-V if this\n"
             "            host's kvm_intel/kvm_amd has nested=1 (else a note). Off by default;\n"
             "            needs the APIC. A snapshot cannot be saved while the guest has it on\n")),
    OPT_H("-hyperv", hyperv_option,
          WL("  -hyperv [on|off|LIST]  Hyper-V enlightenments: Windows guests use the\n"
             "            hypervisor's paravirtual timers, interrupts and hypercalls instead of\n"
             "            emulated hardware (less CPU at idle). Off by default. on: all that this\n"
             "            Windows and the options allow (the rest left out, with a note); LIST\n"
             "            (e.g. relaxed,vpindex,time,synic,stimer,frequencies): exactly those, or\n"
             "            refuse to start. Features: relaxed vpindex runtime time synic stimer\n"
             "            stimer-direct frequencies vapic ipi tlbflush idle. No snapshots with it\n",
             "  -hyperv [on|off|LIST]  Hyper-V enlightenments, given by KVM: the guest sees\n"
             "            Microsoft's hypervisor interface (paravirtual clock, SynIC, timers).\n"
             "            Off by default. on: all that this KVM and the options allow; LIST (e.g.\n"
             "            relaxed,vpindex,time,synic,stimer,frequencies): exactly those, or\n"
             "            refuse to start. Features: relaxed vpindex runtime time synic stimer\n"
             "            stimer-direct frequencies vapic ipi tlbflush idle. No snapshots with it\n")),
    OPT_S("-bios", &vm_opts.bios,
          WL("  -bios F   start firmware image F (e.g. OVMF.fd, UEFI) instead of the built-in BIOS;\n"
             "            the window shows its screen, this console its serial port; bundled:NAME\n"
             "            is the firmware that comes with vslop (" FW_BUNDLED_NAMES ")\n",
             "  -bios F   start firmware image F (e.g. OVMF.fd, UEFI) instead of the built-in BIOS;\n"
             "            bundled:NAME is the firmware that comes with vslop (" FW_BUNDLED_NAMES ")\n")),
    OPT_S("-bios-vars", &g_bios_vars,
          "  -bios-vars F  UEFI variables (boot entries, Secure Boot keys) kept in F across runs:\n"
          "            the variable store becomes a flash chip, saved to F as OVMF writes it.\n"
          "            -bios OVMF.fd: F is created from its own store; -bios OVMF_CODE.fd:\n"
          "            copy the matching OVMF_VARS.fd to F first, or add -bios-vars-from\n"),
    OPT_S("-bios-vars-from", &g_bios_vars_from,
          "  -bios-vars-from T  while F does not exist, create it from the store T (e.g.\n"
          "            OVMF_VARS_4M.ms.fd: Microsoft's Secure Boot keys enrolled); T is only read\n"),
    OPT_F("-ahci", &g_ahci, 1,
          "  -ahci     -hda and -cdrom on the AHCI (SATA) controller, ports 0 and 1\n"
          "            (the default with -bios); -ide: on the IDE controller (default otherwise)\n"),
    OPT_F("-ide", &g_ahci, 0, NULL),
    OPT_H("-hd-bus", vblk_option, VBLK_USAGE),
    OPT_H("-virtio-blk-empty", vblk_option, NULL),
    OPT_H("-drive", drive_option, DRIVE_USAGE),
    OPT_S("-vbox-snapshot", &vdi_snapshot,
          "  -hda MyVM.vbox  a VirtualBox VM's disk in its current state (snapshots included);\n"
          "            -vbox-snapshot NAME: as in that snapshot instead, writes kept in memory only\n"),
    OPT_H("-guest-tools", NULL,   /* -guest-tools [FILE]: opts_parse() itself (the platform's default FILE) */
          "  -guest-tools [on|off]  the guest tools disc (drivers, install scripts) as a\n"
          "            second, read-only CD drive beside -cdrom: vslop-tools.iso next to\n"
          "            vslop (built by tools/make_guest_tools.py). Another disc, for tests\n"
          "            and on the command line only: -guest-tools FILE\n"),
    OPT_V("-net", opt_net, "-net: none, internal=NAME (with ,model=, ,mac= and ,capture=), bridge,ifname=NAME (the same), or user with ,host (or ,nohost), ,restrict=internet|hostonly|isolated, ,model=e1000e or ,model=virtio, ,mac=XX:XX:XX:XX:XX:XX, ,capture=FILE[,capture-max=MB], ,dns-hosts=FILE, ,dns=sinkhole:IP, ,redirect=IP:PORT-HOSTPORT and ,ipv6=on|off; every card also ,rate=, ,rate-in=, ,rate-out= and ,link=on|off",
          "  -net user network card (virtio-net) with user-mode NAT: the guest\n"
          "            gets 10.0.2.15 by DHCP; -net none: no card (default)\n"
          "  -net user,host  the same, and the guest may reach this host: 10.0.2.2 is its\n"
          "            127.0.0.1. Without ,host it cannot (not 10.0.2.2, not the host's own\n"
          "            addresses; DNS, the LAN and the internet work); ,nohost: the same\n"
          "  -net user,restrict=internet  public internet only: no LAN (10/8,\n"
          "            172.16/12, 192.168/16), link-local 169.254/16, CGNAT 100.64/10\n"
          "  -net user,restrict=hostonly  this host only: 10.0.2.2 (its 127.0.0.1) and DNS;\n"
          "            no LAN, no internet. restrict=isolated: nothing at all (DHCP; the\n"
          "            NAT answers DNS itself: no such name)\n"
          "  -net user,capture=FILE[,capture-max=MB]  every frame the card sends and\n"
          "            receives into FILE (pcap, for Wireshark), at most MB (default 1024)\n"
          "  -net user,dns-hosts=FILE  own DNS answers for the guest, in hosts-file form\n"
          "            (IP name..., *.domain, \"block name\"; IPv4 and IPv6); dns=sinkhole:IP:\n"
          "            every other name answered with IP (one IPv4, one IPv6 address);\n"
          "            redirect=IP:PORT-HOSTPORT: the guest's TCP and UDP to IP:PORT go to\n"
          "            this host's 127.0.0.1:HOSTPORT (also isolated; IPv4 only)\n"
          "  -net user,ipv6=off  no IPv6. On by default: the guest gets an address in\n"
          "            fd56:736c:6f70:2::/64 (SLAAC) and DNS on ::3; IPv6 beyond it only when\n"
          "            this host has IPv6 itself, under the same rules (,host: ::2 is ::1)\n"
          "  -net bridge,ifname=NAME  the guest on this computer's LAN, a machine of its\n"
          "            own (its own MAC, the LAN's DHCP): NAME is a TAP adapter the owner\n"
          "            bridged with the LAN adapter (docs/BRIDGED_NET.md); takes ,model=,\n"
          "            ,mac=, ,capture= and ,rate=\n"
          "  -net user,rate=10M  at most 10 megabits a second each way (k, M, G; 64k to\n"
          "            100G); rate-in= to the guest only, rate-out= from it only. Frames\n"
          "            over the rate wait (a fifth of a second's worth), on every card kind\n"
          "  -net user,link=off  start with the card's cable pulled out (every card kind):\n"
          "            the guest sees no link until Devices > Network cable or the control\n"
          "            port's nic N link on plugs it in\n"
          "  -net internal=NAME  a card on internal network NAME, shared by every VM of\n"
          "            this user on this computer with a card on NAME: the guests reach\n"
          "            each other, nothing else (no DHCP: static addresses); takes\n"
          "            ,model=, ,mac= and ,capture=\n"
          WL("  -net user,model=e1000e  the Intel e1000e instead of virtio-net (the default:\n"
             "            fewer VM exits, 64 KB TCP packets; Linux has its driver, Windows needs\n"
             "            netkvm from -guest-tools); options combine: user,host,model=e1000e\n",
             "  -net user,model=e1000e  the Intel e1000e instead of virtio-net (the default:\n"
             "            fewer VM exits, 64 KB TCP packets); options combine: user,host,model=e1000e\n")
          "  -net user,mac=52:54:00:AB:CD:EF  the card's MAC address (a unicast one); default\n"
          "            52:54:00:12:34:56, the next cards ...57, ...58 (vslop clone sets new ones)\n"),
    OPT_V("-nic", opt_nic, "-nic: internal=NAME (with ,model=, ,mac= and ,capture=), bridge,ifname=NAME (the same), or user with ,host (or ,nohost), ,restrict=internet|hostonly|isolated, ,model=e1000e or ,model=virtio, ,mac=XX:XX:XX:XX:XX:XX, ,capture=FILE[,capture-max=MB], ,dns-hosts=FILE, ,dns=sinkhole:IP, ,redirect=IP:PORT-HOSTPORT and ,ipv6=on|off; every card also ,rate=, ,rate-in=, ,rate-out= and ,link=on|off", NIC_USAGE),
    OPT_F("-usb", &g_usb, 1,
          WL("  -usb      USB 3 (xHCI) controller with a USB tablet and keyboard: once the\n"
             "            guest drives them, the pointer follows the host's, no capture\n",
             "  -usb      USB 3 (xHCI) controller with a USB tablet and keyboard; in -keys,\n"
             "            \\U types on the USB keyboard, \\S back, \\pX,Y,B; moves the tablet\n"
             "            to X,Y (0-32767) with buttons B\n")),
    OPT_H("-usbdev", usb_pass_option, USB_PASS_USAGE),
    OPT_H("-audio", hda_option, HDA_USAGE),
    OPT_H("-mic", hda_mic_option, HDA_MIC_USAGE),
    OPT_H("-virtio-input", profile_option,
          WL("  -virtio-input  virtio keyboard and tablet (PCI 00:10.0, 00:11.0): used once\n"
             "            the guest's driver runs (Linux built in; Windows: vioinput from\n"
             "            -guest-tools), before that USB or PS/2 as without it\n",
             "  -virtio-input  virtio keyboard and tablet (PCI 00:10.0, 00:11.0): used once\n"
             "            the guest's driver runs (Linux built in), before that USB or PS/2;\n"
             "            \\U and \\p in -keys go to them too\n")),
    OPT_H("-profile", profile_option,
          "  -profile secure  only paravirtual devices: needs -bios (OVMF); virtio-gpu,\n"
          "            virtio-input, virtio-net (internet only), AHCI only for -cdrom;\n"
          "            no IDE, e1000e, USB; refuses options that would add them\n"),
    OPT_V("-kbd", opt_kbd, "-kbd: us or fi (Finnish/Swedish)",
          "  -kbd L    the guest's keyboard layout, for typing text into it (Right Ctrl+V,\n"
          WL("            the control port's keys): fi (Finnish/Swedish, the default) or us\n",
             "            -keys, the control port's keys): fi (Finnish/Swedish, the default) or us\n")),
    OPT_V("-rtc", opt_rtc, "-rtc: utc or local",
          "  -rtc R    the guest's hardware clock: utc (the default, as Linux and macOS expect)\n"
          "            or local (as Windows expects: give Windows guests -rtc local, or their\n"
          "            clock is hours off; or set RealTimeIsUniversal in the guest)\n"),
    OPT_V("-vga", opt_vga, "-vga: std or virtio",
          "  -vga V    display: virtio (default: virtio-vga, the standard VGA plus a virtio\n"
          "            GPU, 2D; Linux virtio_gpu, Windows viogpudo from -guest-tools; the\n"
          "            pointer is drawn by vslop) or std (the bochs/QEMU standard VGA only)\n"),
    OPT_V("-monitors", opt_monitors, "-monitors: 1 to 4",
          "  -monitors N  monitors for -vga virtio, 1 (the default) to 4: the guest sees N\n"
          WL("            displays, each in its own window (titled \"NAME - Monitor 2\" ...);\n"
             "            Linux's virtio_gpu uses them all, Windows' viogpudo only monitor 1\n",
             "            displays (Linux's virtio_gpu uses them all; Windows' viogpudo only the\n"
             "            first); see them with -vnc ...,monitor=N or the control port's screen\n")),
    OPT_H("-gpu3d", gpu3d_option,
          WL("  -gpu3d [on|off]  3D acceleration for -vga virtio (off by default): the guest's\n"
             "            Vulkan (the virtio-gpu Venus capset) runs on the host GPU through\n"
             "            virglrenderer. Windows/WHP host first; without a host backend (a build\n"
             "            without virglrenderer, or Linux/KVM for now) the guest sees no 3D\n"
             "            capset and every 3D command is refused\n",
             "  -gpu3d [on|off]  3D acceleration for -vga virtio (off by default): the guest's\n"
             "            Vulkan (the virtio-gpu Venus capset) runs on the host GPU through\n"
             "            virglrenderer. Windows/WHP host first; without a host backend (a build\n"
             "            without virglrenderer, or Linux/KVM for now) the guest sees no 3D\n"
             "            capset and every 3D command is refused\n")),
    OPT_V("-engine", opt_engine,
          WL("-engine: native (or whp) or hcs", "-engine: native (or kvm); hcs is vslop.exe's on Windows (Hyper-V's Host Compute Service)"),
          WL("  -engine E  what runs the VM: native (whp, the default: vslop's own machine on\n"
             "            the Windows Hypervisor Platform) or hcs (Hyper-V runs a Windows guest\n"
             "            through the Host Compute Service, for -gpu partition; needs an\n"
             "            elevated vslop and the basic-session certificate, -hcs-cert; one VHD\n"
             "            made from the VM's disk; no snapshots, shares or USB devices yet:\n"
             "            docs/HCS_ENGINE.md)\n",
             "  -engine E  what runs the VM: native (kvm, the default); hcs (Hyper-V's Host\n"
             "            Compute Service) is vslop.exe's on Windows: docs/HCS_ENGINE.md\n")),
    OPT_V("-gpu", opt_gpu,
          WL("-gpu: none or partition", "-gpu: none (partition is vslop.exe's, with -engine hcs)"),
          WL("  -gpu G    none (default) or partition: with -engine hcs, the guest gets a\n"
             "            partition of every host GPU (Hyper-V's GPU-P; the guest needs the\n"
             "            host's driver files copied in once: docs/HCS_ENGINE.md)\n",
             "  -gpu G    none (default); partition (Hyper-V's GPU-P) is vslop.exe's, with\n"
             "            -engine hcs\n")),
    OPT_V("-guest-os", opt_guest_os, "-guest-os: windows or linux",
          "  -guest-os O  windows or linux: with -engine hcs, which Secure Boot keys the\n"
          "            VM gets and which guest tools apply (default: vm.cfg's os, else windows)\n"),
    OPT_V("-secure-boot", opt_secure_boot, "-secure-boot: on or off",
          "  -secure-boot S  on or off: with -engine hcs, Hyper-V's UEFI checks the boot\n"
          "            loader's signature (on by default there); the native engine's Secure\n"
          "            Boot is its UEFI store's keys (-bios-vars)\n"),
    OPT_V("-guest-state", opt_guest_state, "-guest-state: a file name",
          "  -guest-state F  with -engine hcs, the VM's guest state file (UEFI variables,\n"
          "            the vTPM's state); default: the disk's name + .vmgs next to it\n"),
    OPT_V("-hcs-mac", opt_hcs_mac, "-hcs-mac: a unicast MAC address, XX:XX:XX:XX:XX:XX",
          "  -hcs-mac M  with -engine hcs, the network adapter's MAC (vslop-manager writes\n"
          "            one at the first HCS start; ,mac= of -net comes first)\n"),
    OPT_V("-uuid", opt_uuid, "-uuid: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits)",
          "  -uuid U   the machine's UUID in SMBIOS (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx;\n"
          "            default all zeros, \"not set\"); keep it the same for one VM\n"),
    OPT_V("-tpm", opt_tpm, "-tpm: a file name, or none",
          "  -tpm F    TPM 2.0 (CRB interface, for UEFI and the OS); its permanent state\n"
          "            (keys, NV memory) is kept in file F, created if missing. Default with\n"
          "            -bios and a writable -hda: F = the disk's name + .tpm (win11.img.tpm,\n"
          "            DEV.vbox.tpm); -tpm none: no TPM. With -engine hcs: Hyper-V's vTPM, on\n"
          "            for Windows guests (any value but none), -tpm on for Linux ones\n"),
    OPT_V("-tpm-protect", opt_tpm_protect,
          WL("-tpm-protect: user or none",
             "-tpm-protect: only none in this build (user, the TPM's state encrypted for the Windows user with DPAPI, "
             "is vslop.exe's on Windows)"),
          WL("  -tpm-protect user  the TPM's state file encrypted for this Windows user (DPAPI),\n"
             "            bound to the VM's -uuid: a copied VM folder or backup gives no one\n"
             "            the TPM's keys; the VM then starts only for this user on this\n"
             "            computer. Turned on or off, the file is converted at the next\n"
             "            start. Default none\n",
             "  -tpm-protect none  the TPM's state file is plain (the default; user, encrypted\n"
             "            for a Windows user, is the Windows build's)\n")),
    OPT_H("-rng", rng_option, RNG_USAGE),
    OPT_H("-agent", agent_opt, AGENT_USAGE),
    OPT_H("-noagent", agent_opt, NULL),
    OPT_H("-agent-dir", agent_opt, NULL),
    OPT_H("-agent-clip", agent_opt, NULL),
    OPT_H("-agent-files", agent_opt, NULL),
    OPT_V("-share", opt_share, NULL,
          "  -share TAG=DIR[,ro][,reserve=MB]\n"
          WL("            shared folder (virtio-fs): host folder DIR; Windows guests:\n"
             "            virtio-win viofs + WinFsp; Linux: mount -t virtiofs TAG /mnt;\n",
             "            shared folder (virtio-fs): host folder DIR, mounted in the\n"
             "            guest by TAG (Linux: mount -t virtiofs TAG /mnt);\n")
          "            ,ro = read-only; ,reserve=MB: guest writes fail (ENOSPC) while the\n"
          "            host drive has less than MB free; up to 8 shares\n"),
    OPT_S("-snapdir", &g_snapdir,
          "  -snapdir DIR  where the control port's \"snapshot save/load NAME\" files are (default: the\n"
          "            working folder); NAME is always a bare file name, never a path\n"),
    OPT_HR("-record", capture_option, CAPTURE_USAGE),   /* one run's: vslop-manager has a Record button */
    OPT_H("-capture-dir", capture_option, NULL),
    OPT_H("-on-crash", vm_crash_option,
          "  -on-crash stop|exit  the hypervisor fails or the guest does what vslop cannot handle:\n"
          "            stop = every CPU stops, the control port and window stay (stat says why;\n"
          "            reset or poweroff), exit = vslop ends; default stop with -control or a\n"
          "            window, else exit\n"),
    OPT_H("-werror", disk_guard_option,
          "  -werror stop|report  a disk write the host drive refuses (full): stop = pause the\n"
          "            machine and retry it (default), report = the guest gets a disk error\n"),
    OPT_H("-disk-reserve", disk_guard_option,
          "  -disk-reserve MB  pause the machine while the drive holding a writable disk image\n"
          "            has less than MB free (default 2048, 0 = off); resumes by itself\n"),
    OPT_END
};

/* The help's start: what every build has before its own synopsis lines. */
static const char *const opts_common_head =
    "  vslop -config vm.cfg [more options]\n"
    "  vslop -version\n"
    "  vslop -create disk.img SIZE_MB   a blank disk (sparse); disk.vdi: a growing VDI image (for drives\n"
    "            without sparse files: exFAT, FAT32); disk.vhdx: a growing VHDX image (both engines run it)\n"
    "  vslop -compact IMAGE    give an image's unused space back to the host drive (VM stopped)\n"
    "  vslop -resize IMAGE SIZE   make a disk image larger (SIZE: MB, or 40G; VM stopped, no snapshots)\n"
    "  vslop -snapshot VM list|take NAME|restore NAME|delete NAME   disk snapshots of a powered-off\n"
    "            VM (its folder or vm.cfg); vslop -snapshot alone explains\n"
    "  vslop list|show|start|stop|open|snapshot NAME ...   vslop-manager's VMs by name (vslop help)\n\n"
    "  -config F options from file F, one per line (\"m = 4096\", \"usb\"; see README.md);\n"
    "            options after it on the command line win\n";

void opts_usage(const OptPlat *p)
{
    fputs(p->head, stdout);
    fputs(opts_common_head, stdout);
    for (const OptDef *const *t = p->tables; *t; t++)
        for (const OptDef *o = *t; o->kind >= 0; o++)
            if (o->help) fputs(o->help, stdout);
    if (p->help) fputs(p->help, stdout);
    if (p->tail) fputs(p->tail, stdout);
    fflush(stdout);
}

/* -nested: off unless asked for (owner, 2026-12-19: a Windows 11 guest
 * that sees VMX/SVM turns on its own Hyper-V - VBS, Memory integrity -
 * which is slower, and a snapshot cannot be saved then). Where it cannot
 * work an explicit -nested is an error (-noapic: WHP refuses nested
 * virtualization without its local APIC; -profile secure leaves it out,
 * and its check refuses -nested before this). The platform refuses it
 * where the host does (vslop.c: an error; vslop_kvm.c: a note). */
static void nested_default(void)
{
    vm_opts.nested = vm_opts.nested_opt > 0;
    if (vm_opts.nested) {
        const char *why = vm_opts.noapic ? "-noapic" : g_profile_secure ? "-profile secure" : NULL;
        if (why) die("-nested and %s: nested virtualization needs the APIC (leave out one of them)", why);
    }
    /* -hyperv LIST with -noapic: refused here, as the platform would (the
     * features that need the local APIC); "on" just leaves them out there */
    if (vm_opts.hyperv_named && vm_opts.noapic && (vm_opts.hyperv & hv_apic_feats())) {
        char n[160];
        die("-hyperv %s and -noapic: that needs the APIC (leave out -noapic, or those features)",
            hv_names(vm_opts.hyperv & hv_apic_feats(), n, sizeof n));
    }
}

/* -noapic with a UEFI firmware (-bios): vslop gives no ACPI tables without
 * the APIC, so the firmware's guest has no PCI interrupt routing it can
 * use (no _PRT, no $PIR: that table is the built-in BIOS's); Linux even
 * clears the ELCR expecting ACPI to set it, and level interrupts are lost.
 * -noapic is for the built-in BIOS and -kernel, which route the PIRQs. */
static void noapic_firmware(void)
{
    if (vm_opts.noapic && vm_opts.bios)
        die("-noapic and -bios: without the APIC a UEFI firmware gets no ACPI tables and its guest no working "
            "PCI interrupts; -noapic works with the built-in BIOS and -kernel (leave out one of them)");
}
/* -x2apic: on unless -x2apic off or -noapic (owner, 2026-12-25: x2APIC's
 * MSR access makes IPIs 3-5 times cheaper on WHP). x2APIC is a mode of
 * the local APIC, so -noapic simply turns it off; an explicit -x2apic on
 * gets a note then. Where the platform lacks the mode, vslop.c falls back
 * to xAPIC (an error only for an explicit -x2apic on). */
static void x2apic_default(void)
{
    vm_opts.x2apic = vm_opts.x2apic_opt >= 0 && !vm_opts.noapic;
    if (vm_opts.x2apic_opt > 0 && vm_opts.noapic)
        fprintf(stderr, "vslop: -x2apic with -noapic: no local APIC, so no x2APIC either\n");
}
static void opts_together(void)
{
    if (cpuhp_on() && vm_opts.noapic) die("-max-cpus needs the local APICs: not with -noapic");
    cpuhp_options_done();
    x2apic_default();
    nested_default();
    noapic_firmware();
    if (vm_opts.engine == ENGINE_NATIVE) vmem_options();
}

/* An option nothing took: say why on stderr, one line, so the reason is
 * not lost above the long help text. */
static void opt_unknown(const char *a, int last, const OptPlat *p)
{
    if (a[0] != '-') {
        fprintf(stderr, "vslop: \"%s\" is not an option (options start with -; a value belongs after its option)\n", a);
        return;
    }
    for (const OptDef *const *t = p->tables; *t; t++)
        for (const OptDef *o = *t; o->kind >= 0; o++)
            if (!strcmp(a, o->name) && last && o->kind != OPT_SET && o->kind != OPT_HOOK) {
                fprintf(stderr, "vslop: %s needs a value after it\n", a);
                return;
            }
    for (const char *const *q = p->other_opts; q && *q; q++)
        if (!strcmp(a, *q)) {
            fprintf(stderr, "vslop: %s is an option of %s only, not of this one\n", a, p->other_name ? p->other_name : "the other build");
            return;
        }
    fprintf(stderr, "vslop: unknown option %s\n", a);
}

/* One table entry against argv[*i]: 1 = taken. */
static int opt_try(const OptDef *o, int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (strcmp(a, o->name)) return 0;
    if (o->kind == OPT_HOOK) return o->hook && o->hook(argc, argv, i);
    if (o->kind == OPT_SET) { *o->flag = o->val; return 1; }
    if (*i + 1 >= argc) return 0;   /* no value: not this option (usage) */
    const char *v = argv[++*i];
    if (o->kind == OPT_STR) *o->str = v;
    else if (!o->fn(v)) die("%s", o->bad);
    return 1;
}

/* -bios / -bios-vars-from bundled:NAME (core/fw_bundled.h): the file next to
 * vslop, or in its firmware/ folder (the Linux tarball). Anything else is
 * left as it is. */
static void fw_bundled_fix(const char **v, const char *opt, const OptPlat *p)
{
    const char *n = fw_bundled_of(*v);
    if (!n) return;
    if (!fw_bundled_name(n)) die("%s %s: not a firmware file vslop comes with (bundled: takes %s)", opt, *v, FW_BUNDLED_NAMES);
    const char *d = p->exe_dir ? p->exe_dir() : NULL;
    if (!d) die("%s %s: cannot tell which folder vslop runs from; give the firmware file's path instead", opt, *v);
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    size_t need = strlen(d) + strlen(n) + 16;
    char *f = (char *)malloc(need);
    if (!f) die("out of memory");
    for (int sub = 0; sub < 2; sub++) {
        if (sub) snprintf(f, need, "%s%cfirmware%c%s", d, sep, sep, n);
        else snprintf(f, need, "%s%c%s", d, sep, n);
        FILE *t = fopen(f, "rb");
        if (t) { fclose(t); *v = f; return; }   /* kept for the run */
    }
    die("%s %s: %s is not in %s nor in its firmware folder; it comes in vslop's download", opt, *v, n, d);
}

int opts_parse(int *argcp, char ***argvp, const OptPlat *p)
{
    char cfg_err[400];
    vm_opts.guest_os = vm_opts.secure_boot = -1;   /* not given (-engine hcs decides) */
    if (!cfg_expand_argv(argcp, argvp, cfg_err, sizeof cfg_err)) die("%s", cfg_err);   /* -config FILE: its options, in place */
    int argc = *argcp;
    char **argv = *argvp;
    if (argc > 1 && !strcmp(argv[1], "-snapshot")) return dsnap_main(argc - 2, argv + 2);   /* disk snapshots: a command, not a VM */
    if (p->guest_tools_default) vm_opts.tools_default = p->guest_tools_default();
    if (cfg_file) {   /* save state: a "Saved state" snapshot to resume (disk/disk_snap.h) */
        char *rp = NULL, rfile[40], rmsg[900];
        uint32_t rsnap = 0;
        int r = dsnap_resume_prepare(cfg_file, &rp, &rsnap, rfile, rmsg, sizeof rmsg);
        if (r < 0) die("%s: %s", cfg_file, rmsg);
        if (r > 0) {   /* src/ctl/control.c's ctl_start() takes it from here */
            dsnap_resume.path = rp;
            dsnap_resume.snap = rsnap;
            snprintf(dsnap_resume.file, sizeof dsnap_resume.file, "%s", rfile);
            rp = NULL;
            fprintf(stderr, "vslop: resuming the saved state\n");
        }
        free(rp);
    }
    dsnap_cfg_apply(cfg_file, argc, argv);   /* disk snapshots: the current state's images (disk/disk_snap.h) */
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') argv[i]++;   /* --opt as well as -opt */
        const char *a = argv[i];
        if (!strcmp(a, "-help") || !strcmp(a, "-h") || !strcmp(a, "-?")) { opts_usage(p); return 0; }
        if (!strcmp(a, "-version")) {
            printf("%s\nfeatures:%s\n", p->version, p->features ? p->features : "");
            if (p->built) printf("built: %s\n", p->built);
            return 0;
        }
        if (!strcmp(a, "-sandbox")) die("-sandbox: " SANDBOX_GONE "; it has no off switch (SECURITY.md \"The process sandbox\")");
        if (!strcmp(a, "-compact") && i + 1 < argc) return disk_compact(argv[i + 1]) ? 0 : 1;
        if (!strcmp(a, "-resize") && i + 2 < argc) return disk_resize_main(argv[i + 1], argv[i + 2]);
        if (!strcmp(a, "-guest-tools")) {   /* FILE is optional: the next word unless it is an option */
            const char *v = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : "on";   /* on, off or FILE */
            vm_opts.tools_iso = !strcmp(v, "off") ? NULL : !strcmp(v, "on") ? p->guest_tools_default() : v;
            continue;
        }
        int taken = 0, rc = -1;
        for (const OptDef *const *t = p->tables; *t && !taken; t++)
            for (const OptDef *o = *t; o->kind >= 0 && !taken; o++)
                taken = opt_try(o, argc, argv, &i);
        if (!taken) taken = p->option(argc, argv, &i, &rc);
        if (rc >= 0) return rc;
        if (!taken) {
            opt_unknown(argv[i], i + 1 >= argc, p);
            fputs("vslop: \"vslop -help\" lists every option\n", stderr);
            return 1;
        }
    }
    fw_bundled_fix(&vm_opts.bios, "-bios", p);
    fw_bundled_fix(&g_bios_vars_from, "-bios-vars-from", p);
    profile_finish(argc, argv);   /* -profile secure: checks the options, sets the devices */
    opts_together();
    if (!vm_opts.hda && !vm_opts.fda && !vm_opts.cdrom && !vm_opts.kernel && !vm_opts.bios && !g_ndrives) {
        if (argc <= 1) { opts_usage(p); return 1; }   /* no options at all: the help */
        fputs("vslop: nothing to start from: give a disk or firmware (-hda, -fda, -cdrom, -drive, -kernel, -bios)"
              " or -config vm.cfg\nvslop: \"vslop -help\" lists every option\n", stderr);
        return 1;
    }
    return -1;
}

/* ------------------------------------------------------- -check-args */
static jmp_buf *chk_jmp;        /* set while one option (or a final check) is parsed */
static char chk_msg[512];

void opts_check_die(const char *msg)
{
    if (!chk_jmp) return;
    snprintf(chk_msg, sizeof chk_msg, "%s", msg);
    for (char *c = chk_msg; *c; c++) if (*c == '\n' || *c == '\r' || *c == '\t') *c = ' ';
    jmp_buf *j = chk_jmp;
    chk_jmp = NULL;
    longjmp(*j, 1);
}

static const OptDef *opt_entry(const OptPlat *p, const char *name)
{
    for (const OptDef *const *t = p->tables; *t; t++)
        for (const OptDef *o = *t; o->kind >= 0; o++)
            if (o->name && !strcmp(o->name, name)) return o;
    return NULL;
}
/* vm, run or extra (options.h) */
static const char *opt_class(const OptDef *o, const char *name)
{
    if (o && o->run) return "run";
    const CfgOpt *c = cfg_find_opt(name + 1);
    if (c && c->kind != CFG_INFO && c->kind != CFG_FORMAT && c->kind != CFG_GONE) return "vm";
    return o ? "extra" : "run";   /* a platform option vm.cfg has no key for: -keys, -attach... */
}

/* What a run would do with argv, option by option (options.h). The words
 * are those of the command line itself: no -config expansion (refused:
 * a VM file is imported as a folder, not as a command line). */
int opts_check(int argc, char **argv, const OptPlat *p)
{
    static jmp_buf jb;
    static int i, start;        /* static: kept across longjmp */
    static const OptDef *o;
    static const char *cls;
    static char name[64];
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);   /* one block, not mixed into stderr's notes */
    printf("vslop-check 1 %s\n", p->version);
    for (i = 1; i < argc; i++) {
        start = i;
        if (argv[i][0] == '-' && argv[i][1] == '-' && argv[i][2]) argv[i]++;
        const char *a = argv[i];
        snprintf(name, sizeof name, "%s", a);
        o = opt_entry(p, a);
        cls = opt_class(o, a);
        if (a[0] != '-' || !a[1]) {   /* the Linux build takes a bare name as -fda; a VM should say -fda */
            printf("unknown\t%d\n", i);
            continue;
        }
        if (!strcmp(a, "-version") || !strcmp(a, "-help") || !strcmp(a, "-h") || !strcmp(a, "-check-args")) {
            printf("ok\t%d\t1\trun\t%s\n", i, a);
            continue;
        }
        if (!strcmp(a, "-create") || !strcmp(a, "-compact") || !strcmp(a, "-resize")) {   /* tools, not a VM; never run here */
            int n = strcmp(a, "-compact") ? 3 : 2;
            if (i + n - 1 >= argc) n = argc - i;
            printf("ok\t%d\t%d\trun\t%s\n", i, n, a);
            i += n - 1;
            continue;
        }
        if (!strcmp(a, "-config")) {
            int n = i + 1 < argc ? 2 : 1;
            printf("bad\t%d\t%d\trun\t%s\ta VM file: vslop-manager imports a command line, not -config (copy the VM's folder into the library instead)\n", i, n, a);
            i += n - 1;
            continue;
        }
        if (!strcmp(a, "-guest-tools")) {   /* as opts_parse(): FILE only when the next word is not an option */
            int n = i + 1 < argc && argv[i + 1][0] != '-' ? 2 : 1;
            int file = n == 2 && strcmp(argv[i + 1], "on") && strcmp(argv[i + 1], "off");
            printf("ok\t%d\t%d\t%s\t%s\n", i, n, file ? "extra" : "vm", a);   /* vm.cfg's guest-tools is a switch: no FILE */
            i += n - 1;
            continue;
        }
        static int taken, rc;
        taken = 0; rc = -1;
        chk_jmp = &jb;
        if (setjmp(jb)) {
            chk_jmp = NULL;
            int n = i - start + 1;
            if (n < 1) n = 1;
            if (start + n > argc) n = argc - start;
            printf("bad\t%d\t%d\t%s\t%s\t%s\n", start, n, cls, name, chk_msg);
            i = start + n - 1;
            continue;
        }
        for (const OptDef *const *t = p->tables; *t && !taken; t++)
            for (const OptDef *e = *t; e->kind >= 0 && !taken; e++)
                taken = opt_try(e, argc, argv, &i);
        if (!taken && strcmp(a, "-create")) taken = p->option(argc, argv, &i, &rc);
        chk_jmp = NULL;
        if (taken) printf("ok\t%d\t%d\t%s\t%s\n", start, i - start + 1, cls, name);
        else if (o) printf("bad\t%d\t1\t%s\t%s\t%s needs a value\n", start, cls, name, name);
        else printf("unknown\t%d\n", start);
    }
    /* the options together, as opts_parse() ends */
    static int step;
    for (step = 0; step < 3; step++) {
        chk_jmp = &jb;
        if (setjmp(jb)) { chk_jmp = NULL; printf("error\t%s\n", chk_msg); continue; }
        if (step == 0) profile_finish(argc, argv);
        else if (step == 1) opts_together();
        else if (!vm_opts.hda && !vm_opts.fda && !vm_opts.cdrom && !vm_opts.kernel && !vm_opts.bios && !g_ndrives)
            printf("error\tnothing to start from: give -hda, -cdrom, -fda, -drive, -bios or -kernel\n");
        chk_jmp = NULL;
    }
    printf("end\n");
    fflush(stdout);
    return 0;
}

/* opts_check() without its output: every word of argv[1..argc) an option
 * of the tables (vslop set's check of one vm.cfg value, ctl/vmlib.h). */
int opts_check_words(int argc, char **argv, const OptPlat *p, char *why, size_t whyn)
{
    static jmp_buf jb;
    static int i, ok;            /* static: kept across longjmp */
    static char name[64];
    ok = 1;
    for (i = 1; i < argc && ok; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-' && argv[i][2]) argv[i]++;
        snprintf(name, sizeof name, "%s", argv[i]);
        if (argv[i][0] != '-' || !argv[i][1] || !strcmp(argv[i], "-config") || !strcmp(argv[i], "-create") ||
            !strcmp(argv[i], "-compact") || !strcmp(argv[i], "-resize") || !strcmp(argv[i], "-check-args")) {
            snprintf(why, whyn, "%s is not a VM option", name);
            return 0;
        }
        if (!strcmp(argv[i], "-guest-tools")) {   /* opts_parse()'s own: FILE is any path */
            if (i + 1 < argc && argv[i + 1][0] != '-') i++;
            continue;
        }
        chk_jmp = &jb;
        if (setjmp(jb)) {
            chk_jmp = NULL;
            snprintf(why, whyn, "%s", chk_msg);
            return 0;
        }
        static int taken, rc;
        taken = 0; rc = -1;
        for (const OptDef *const *t = p->tables; *t && !taken; t++)
            for (const OptDef *e = *t; e->kind >= 0 && !taken; e++)
                taken = opt_try(e, argc, argv, &i);
        if (!taken) taken = p->option(argc, argv, &i, &rc);
        chk_jmp = NULL;
        if (!taken) {
            snprintf(why, whyn, opt_entry(p, name) ? "%s needs a value" : "%s is not a vslop option", name);
            ok = 0;
        }
    }
    return ok;
}
