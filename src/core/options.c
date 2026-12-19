/* SPDX-License-Identifier: GPL-2.0-or-later */
/* options.c - see options.h. */
#include "core/options.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/vslop_config.h"
#include "core/kbd_layout.h"
#include "core/machine.h"
#include "core/vm_crash.h"
#include "core/sandbox.h"
#include "core/profile.h"
#include "core/mem_pages.h"
#include "core/vslop_snap.h"
#include "core/capture.h"
#include "bios/bios_disk.h"
#include "disk/disk_vdi.h"
#include "disk/disk_guard.h"
#include "disk/drives.h"
#include "disk/disk_snap.h"
#include "dev/dev_fw.h"
#include "dev/dev_tpm.h"
#include "dev/dev_smbios.h"
#include "dev/dev_ioapic.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_blk.h"
#include "dev/dev_hda.h"
#include "dev/dev_virtiofs.h"
#include "net/net_user.h"
#include "ctl/agent.h"

VmOpts vm_opts;

/* Help text that differs between the builds: WL(windows, linux). */
#ifdef _WIN32
#define WL(w, l) w
#else
#define WL(w, l) l
#endif

static int opt_m(const char *v) { ram_set_mb(strtoull(v, NULL, 10)); vm_opts.ram_given = 1; return 1; }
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
static int opt_share(const char *v)
{
    char err[200];
    if (!vfs_parse_opt(v, err, sizeof err)) die("%s", err);
    return 1;
}

const OptDef opts_machine[] = {
    OPT_V("-m", opt_m, NULL, NULL),
    OPT_S("-hda", &vm_opts.hda, NULL),
    OPT_S("-fda", &vm_opts.fda, NULL),
    OPT_S("-cdrom", &vm_opts.cdrom, NULL),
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
    OPT_V("-smp", opt_smp, "-smp must be between 1 and 64",
          "  -smp N    N virtual CPUs (default 1; needs the APIC)\n"),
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
    OPT_H(nested_option,                            /* -nested [on|off] */
          WL("  -nested [on|off]  nested virtualization: the guest gets VT-x or AMD-V and can run\n"
             "            its own hypervisor (Hyper-V, WSL2, KVM). Off by default (a Windows guest\n"
             "            that sees it turns on its own Hyper-V: slower); needs the APIC.\n"
             "            A snapshot cannot be saved while the guest has it on\n",
             "  -nested [on|off]  nested virtualization: the guest gets VT-x or AMD-V if this\n"
             "            host's kvm_intel/kvm_amd has nested=1 (else a note). Off by default;\n"
             "            needs the APIC. A snapshot cannot be saved while the guest has it on\n")),
    OPT_S("-bios", &vm_opts.bios,
          WL("  -bios F   start firmware image F (e.g. OVMF.fd, UEFI) instead of the built-in BIOS;\n"
             "            the window shows its screen, this console its serial port\n",
             "  -bios F   start firmware image F (e.g. OVMF.fd, UEFI) instead of the built-in BIOS\n")),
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
    OPT_H(vblk_option, VBLK_USAGE),                 /* -hd-bus */
    OPT_H(drive_option, DRIVE_USAGE),               /* -drive */
    OPT_S("-vbox-snapshot", &vdi_snapshot,
          "  -hda MyVM.vbox  a VirtualBox VM's disk in its current state (snapshots included);\n"
          "            -vbox-snapshot NAME: as in that snapshot instead, writes kept in memory only\n"),
    OPT_H(NULL,   /* -guest-tools [FILE]: opts_parse() itself (the platform's default FILE) */
          "  -guest-tools [FILE]  the guest tools disc (drivers, install scripts) as a\n"
          "            second, read-only CD drive beside -cdrom; FILE defaults to\n"
          "            vslop-tools.iso next to vslop. Build it: tools/make_guest_tools.py\n"),
    OPT_V("-net", opt_net, "-net: none, or user with ,host (or ,nohost), ,restrict=internet and ,model=e1000e or ,model=virtio",
          "  -net user network card (virtio-net) with user-mode NAT: the guest\n"
          "            gets 10.0.2.15 by DHCP; -net none: no card (default)\n"
          "  -net user,host  the same, and the guest may reach this host: 10.0.2.2 is its\n"
          "            127.0.0.1. Without ,host it cannot (not 10.0.2.2, not the host's own\n"
          "            addresses; DNS, the LAN and the internet work); ,nohost: the same\n"
          "  -net user,restrict=internet  public internet only: no LAN (10/8,\n"
          "            172.16/12, 192.168/16), link-local 169.254/16, CGNAT 100.64/10\n"
          WL("  -net user,model=e1000e  the Intel e1000e instead of virtio-net (the default:\n"
             "            fewer VM exits, 64 KB TCP packets; Linux has its driver, Windows needs\n"
             "            netkvm from -guest-tools); options combine: user,host,model=e1000e\n",
             "  -net user,model=e1000e  the Intel e1000e instead of virtio-net (the default:\n"
             "            fewer VM exits, 64 KB TCP packets); options combine: user,host,model=e1000e\n")),
    OPT_V("-nic", opt_nic, "-nic: user with ,host (or ,nohost), ,restrict=internet and ,model=e1000e or ,model=virtio", NIC_USAGE),
    OPT_F("-usb", &g_usb, 1,
          WL("  -usb      USB 3 (xHCI) controller with a USB tablet and keyboard: once the\n"
             "            guest drives them, the pointer follows the host's, no capture\n",
             "  -usb      USB 3 (xHCI) controller with a USB tablet and keyboard; in -keys,\n"
             "            \\U types on the USB keyboard, \\S back, \\pX,Y,B; moves the tablet\n"
             "            to X,Y (0-32767) with buttons B\n")),
    OPT_H(hda_option, HDA_USAGE),                   /* -audio */
    OPT_H(profile_option,                           /* -profile, -virtio-input */
          WL("  -virtio-input  virtio keyboard and tablet (PCI 00:10.0, 00:11.0): used once\n"
             "            the guest's driver runs (Linux built in; Windows: vioinput from\n"
             "            -guest-tools), before that USB or PS/2 as without it\n",
             "  -virtio-input  virtio keyboard and tablet (PCI 00:10.0, 00:11.0): used once\n"
             "            the guest's driver runs (Linux built in), before that USB or PS/2;\n"
             "            \\U and \\p in -keys go to them too\n")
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
    OPT_V("-uuid", opt_uuid, "-uuid: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits)",
          "  -uuid U   the machine's UUID in SMBIOS (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx;\n"
          "            default all zeros, \"not set\"); keep it the same for one VM\n"),
    OPT_V("-tpm", opt_tpm, "-tpm: a file name, or none",
          "  -tpm F    TPM 2.0 (CRB interface, for UEFI and the OS); its permanent state\n"
          "            (keys, NV memory) is kept in file F, created if missing. Default with\n"
          "            -bios and a writable -hda: F = the disk's name + .tpm (win11.img.tpm,\n"
          "            DEV.vbox.tpm); -tpm none: no TPM\n"),
    OPT_H(agent_opt, AGENT_USAGE),                  /* -agent, -noagent, -agent-dir/-clip/-files */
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
    OPT_H(capture_option, CAPTURE_USAGE),           /* -record, -capture-dir */
    OPT_H(vm_crash_option,                          /* -on-crash */
          "  -on-crash stop|exit  the hypervisor fails or the guest does what vslop cannot handle:\n"
          "            stop = every CPU stops, the control port and window stay (stat says why;\n"
          "            reset or poweroff), exit = vslop ends; default stop with -control or a\n"
          "            window, else exit\n"),
    OPT_H(disk_guard_option,                        /* -werror, -disk-reserve */
          "  -werror stop|report  a disk write the host drive refuses (full): stop = pause the\n"
          "            machine and retry it (default), report = the guest gets a disk error\n"
          "  -disk-reserve MB  pause the machine while the drive holding a writable disk image\n"
          "            has less than MB free (default 2048, 0 = off); resumes by itself\n"),
    OPT_END
};

/* The help's start: what every build has before its own synopsis lines. */
static const char *const opts_common_head =
    "  vslop -config vm.cfg [more options]\n"
    "  vslop -version\n"
    "  vslop -create disk.img SIZE_MB\n"
    "  vslop -compact IMAGE    give an image's unused space back to the host drive (VM stopped)\n"
    "  vslop -snapshot VM list|take NAME|restore NAME|delete NAME   disk snapshots of a powered-off\n"
    "            VM (its folder or vm.cfg); vslop -snapshot alone explains\n\n"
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
    if (!vm_opts.nested) return;
    const char *why = vm_opts.noapic ? "-noapic" : g_profile_secure ? "-profile secure" : NULL;
    if (why) die("-nested and %s: nested virtualization needs the APIC (leave out one of them)", why);
}

/* One table entry against argv[*i]: 1 = taken. */
static int opt_try(const OptDef *o, int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (o->kind == OPT_HOOK) return o->hook && o->hook(argc, argv, i);
    if (strcmp(a, o->name)) return 0;
    if (o->kind == OPT_SET) { *o->flag = o->val; return 1; }
    if (*i + 1 >= argc) return 0;   /* no value: not this option (usage) */
    const char *v = argv[++*i];
    if (o->kind == OPT_STR) *o->str = v;
    else if (!o->fn(v)) die("%s", o->bad);
    return 1;
}

int opts_parse(int *argcp, char ***argvp, const OptPlat *p)
{
    char cfg_err[400];
    if (!cfg_expand_argv(argcp, argvp, cfg_err, sizeof cfg_err)) die("%s", cfg_err);   /* -config FILE: its options, in place */
    int argc = *argcp;
    char **argv = *argvp;
    if (argc > 1 && !strcmp(argv[1], "-snapshot")) return dsnap_main(argc - 2, argv + 2);   /* disk snapshots: a command, not a VM */
    dsnap_cfg_apply(cfg_file, argc, argv);   /* disk snapshots: the current state's images (disk/disk_snap.h) */
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') argv[i]++;   /* --opt as well as -opt */
        const char *a = argv[i];
        if (!strcmp(a, "-version")) {
            printf("%s\nfeatures:%s\n", p->version, p->features ? p->features : "");
            if (p->built) printf("built: %s\n", p->built);
            return 0;
        }
        if (!strcmp(a, "-sandbox")) die("-sandbox: " SANDBOX_GONE "; it has no off switch (SECURITY.md \"The process sandbox\")");
        if (!strcmp(a, "-compact") && i + 1 < argc) return disk_compact(argv[i + 1]) ? 0 : 1;
        if (!strcmp(a, "-guest-tools")) {   /* FILE is optional: the next word unless it is an option */
            vm_opts.tools_iso = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : p->guest_tools_default();
            continue;
        }
        int taken = 0, rc = -1;
        for (const OptDef *const *t = p->tables; *t && !taken; t++)
            for (const OptDef *o = *t; o->kind >= 0 && !taken; o++)
                taken = opt_try(o, argc, argv, &i);
        if (!taken) taken = p->option(argc, argv, &i, &rc);
        if (rc >= 0) return rc;
        if (!taken) { opts_usage(p); return 1; }
    }
    profile_finish(argc, argv);   /* -profile secure: checks the options, sets the devices */
    nested_default();
    if (!vm_opts.hda && !vm_opts.fda && !vm_opts.cdrom && !vm_opts.kernel && !vm_opts.bios && !g_ndrives) { opts_usage(p); return 1; }
    return -1;
}
