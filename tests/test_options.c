/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_options.c - the shared command line (src/core/options.c) on the
 * stub platform: options reach their modules, --opt works, values are
 * checked, the platform callback gets what the tables do not know, every
 * -config key is an option, and -version/-compact/usage end the parse.
 */
#include <stdint.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include "control_stub.h"
#include "core/cpu_hyperv.h"
#include "core/hcs_doc.h"
#include "core/engine.h"
#include "core/cpu_prio.h"
#include "dev/tpm_file.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static int plat_calls, plat_create;
static int plat_option(int argc, char **argv, int *i, int *rc)
{
    plat_calls++;
    if (!strcmp(argv[*i], "-plat")) return 1;
    if (!strcmp(argv[*i], "-create") && *i + 2 < argc) { plat_create++; *rc = 7; return 1; }
    return 0;
}
static const char *tools_default(void) { return "default-tools.iso"; }
static const char *fw_exe_dir(void) { return "build/options-test/exe"; }   /* bundled:NAME (core/fw_bundled.h) */
static const OptDef *const tables[] = { opts_machine, opts_ctl, NULL };
static const OptPlat plat = {
    .version = "vslop test (stub)", .head = "HEAD\n", .help = "  -plat     the platform's own\n",
    .tail = "TAIL\n", .tables = tables, .option = plat_option, .guest_tools_default = tools_default,
    .exe_dir = fw_exe_dir,
};

/* Parse a NULL-terminated list (argv[0] added); returns opts_parse()'s answer. */
static int parse(const char *first, ...)
{
    static char *argv[64];
    int argc = 0;
    va_list ap;
    argv[argc++] = (char *)"vslop";
    va_start(ap, first);
    for (const char *s = first; s && argc < 63; s = va_arg(ap, const char *)) argv[argc++] = strdup(s);
    va_end(ap);
    argv[argc] = NULL;
    char **av = argv;
    memset(&vm_opts, 0, sizeof vm_opts);
    return opts_parse(&argc, &av, &plat);
}

/* A parse that must die (bad value): run it in a child. */
static int dies(const char *opt, const char *val)
{
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        parse(opt, val, "-fda", "x.img", (char *)NULL);
        _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFSIGNALED(st);   /* the stub's die() aborts */
}

/* The same for a whole list (NULL-terminated, up to 8 words). */
static int dies_list(const char *first, ...)
{
    const char *w[9] = { first };
    va_list ap;
    va_start(ap, first);
    for (int k = 1; k < 8 && w[k - 1]; k++) w[k] = va_arg(ap, const char *);
    va_end(ap);
    fflush(NULL);
    pid_t p = fork();
    if (p == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        parse(w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], (char *)NULL);
        _exit(0);
    }
    int st = 0;
    waitpid(p, &st, 0);
    return WIFSIGNALED(st);
}

int main(void)
{
    /* the defaults (owner, 2026-12-19): nested off, -kbd fi, -rtc utc, no
     * -tpm given (the default TPM is picked when the disk opens) */
    CHECK(parse("-fda", "x", (char *)NULL) == -1);
    CHECK(vm_opts.nested == 0 && vm_opts.nested_opt == 0);
    CHECK(g_kbd_fi == 1 && g_rtc_utc == 1 && !g_tpm_path && !g_tpm_none);
    /* their off switches (-nested off: accepted, off anyway) */
    CHECK(parse("-nested", "off", "-kbd", "us", "-rtc", "local", "-tpm", "none", "-fda", "x", (char *)NULL) == -1);
    CHECK(vm_opts.nested == 0 && vm_opts.nested_opt == -1);
    CHECK(g_kbd_fi == 0 && g_rtc_utc == 0 && !g_tpm_path && g_tpm_none);
    CHECK(parse("-kbd", "fi", "-rtc", "utc", "-tpm", "t.tpm", "-fda", "x", (char *)NULL) == -1);
    CHECK(g_kbd_fi == 1 && g_rtc_utc == 1 && !strcmp(g_tpm_path, "t.tpm") && !g_tpm_none);
    CHECK(parse("-tpm", "t.tpm", "-tpm", "none", "-fda", "x", (char *)NULL) == -1 && !g_tpm_path && g_tpm_none);   /* the last wins */
    CHECK(parse("-tpm", "none", "-tpm", "u.tpm", "-fda", "x", (char *)NULL) == -1 && !strcmp(g_tpm_path, "u.tpm") && !g_tpm_none);
    g_tpm_path = NULL;
    /* -tpm-protect: none, the default; user only in the Windows build (DPAPI) */
    CHECK(g_tpm_protect == TPM_PROTECT_NONE);
    CHECK(parse("-tpm-protect", "none", "-fda", "x", (char *)NULL) == -1 && g_tpm_protect == TPM_PROTECT_NONE);
    CHECK(dies_list("-tpm-protect", "user", "-fda", "x", NULL));
    CHECK(dies_list("-tpm-protect", "yes", "-fda", "x", NULL));
    CHECK(g_tpm_protect == TPM_PROTECT_NONE);
    /* the guest agent: on by default, -agent off / -noagent turn it off, the last word wins */
    CHECK(parse("-fda", "x", (char *)NULL) == -1); agent_setup(0); CHECK(g_vser == 1);
    CHECK(parse("-agent", "off", "-fda", "x", (char *)NULL) == -1); agent_setup(1); CHECK(g_vser == 0);
    CHECK(parse("-agent", "-fda", "x", (char *)NULL) == -1); agent_setup(0); CHECK(g_vser == 1);
    CHECK(parse("-noagent", "-fda", "x", (char *)NULL) == -1); agent_setup(0); CHECK(g_vser == 0);
    CHECK(parse("-noagent", "-agent", "on", "-fda", "x", (char *)NULL) == -1); agent_setup(0); CHECK(g_vser == 1);
    /* its file transfer (drag and drop) off unless the owner turns it on (0.7.0) */
    CHECK(!agent_files_to_guest());
    CHECK(parse("-agent-files", "both", "-fda", "x", (char *)NULL) == -1); agent_setup(0); CHECK(agent_files_to_guest());
    CHECK(parse("-agent-files", "off", "-fda", "x", (char *)NULL) == -1); agent_setup(0); CHECK(!agent_files_to_guest());
    /* -nested [on]: explicit; the last word wins (a -config line, then the command line) */
    CHECK(parse("-nested", "-fda", "x", (char *)NULL) == -1 && vm_opts.nested == 1 && vm_opts.nested_opt == 1);
    CHECK(parse("-nested", "on", "-fda", "x", (char *)NULL) == -1 && vm_opts.nested == 1 && vm_opts.nested_opt == 1);
    CHECK(parse("-nested", "off", "-nested", "-fda", "x", (char *)NULL) == -1 && vm_opts.nested == 1);
    CHECK(parse("--nested", "off", "-fda", "x", (char *)NULL) == -1 && vm_opts.nested == 0);
    /* -noapic: nested stays off; an explicit -nested with it is an error */
    CHECK(parse("-noapic", "-fda", "x", (char *)NULL) == -1 && vm_opts.nested == 0);
    CHECK(parse("-noapic", "-nested", "off", "-fda", "x", (char *)NULL) == -1 && vm_opts.nested == 0);
    CHECK(dies("-nested", "-noapic"));
    /* -noapic with a UEFI firmware: refused (no ACPI tables, no PCI interrupt
     * routing the guest can use); with the built-in BIOS or -kernel: fine */
    CHECK(dies_list("-noapic", "-bios", "fw.fd", (char *)NULL));
    CHECK(dies_list("-bios", "fw.fd", "-noapic", "-hda", "d.img", (char *)NULL));
    CHECK(dies_list("-noapic", "-kernel", "bzImage", (char *)NULL) == 0);
    CHECK(dies_list("-bios", "fw.fd", (char *)NULL) == 0);
    CHECK(dies("-nested", "on") == 0);
    /* -priority: the words of core/cpu_prio.h, the last one wins; others refused */
    CHECK(g_cpu_prio == PRIO_DEFAULT && !g_cpu_prio_given);
    CHECK(parse("-priority", "mmcss", "-fda", "x", (char *)NULL) == -1 && g_cpu_prio == PRIO_MMCSS && g_cpu_prio_given);
    CHECK(parse("-priority", "high", "--priority", "normal", "-fda", "x", (char *)NULL) == -1 && g_cpu_prio == PRIO_NORMAL);
    CHECK(parse("-priority", "auto", "-fda", "x", (char *)NULL) == -1 && g_cpu_prio == PRIO_AUTO);
    CHECK(dies("-priority", "realtime") && dies("-priority", "HIGH") && dies("-priority", ""));
    CHECK(parse("-cpu-limit", "35", "-fda", "x", (char *)NULL) == -1 && g_cpu_limit == 35);
    CHECK(dies("-cpu-limit", "0") && dies("-cpu-limit", "101") && dies("-cpu-limit", "50%"));
    g_cpu_prio = PRIO_DEFAULT; g_cpu_prio_given = 0; g_cpu_limit = 0;
    /* -profile secure: nested off; -nested off accepted, -nested [on] refused */
    CHECK(parse("-profile", "secure", "-bios", "OVMF.fd", (char *)NULL) == -1 && vm_opts.nested == 0);
    CHECK(parse("-profile", "secure", "-nested", "off", "-bios", "OVMF.fd", (char *)NULL) == -1 && vm_opts.nested == 0);
    CHECK(dies_list("-profile", "secure", "-nested", "-bios", "OVMF.fd", (char *)NULL));
    CHECK(dies_list("-profile", "secure", "-nested", "on", "-bios", "OVMF.fd", (char *)NULL));
    g_profile_secure = 0;
    memset(&vm_opts, 0, sizeof vm_opts);
    g_vga_virtio = 1; g_usb = 0; g_ahci = 0;

    /* -hyperv: off by default; alone or "on" every feature (not named); a
     * list exactly those (named); a word that is no value stays a word */
    CHECK(parse("-fda", "x", (char *)NULL) == -1 && vm_opts.hyperv == 0);
    CHECK(parse("-hyperv", "-fda", "x", (char *)NULL) == -1 && vm_opts.hyperv == HVF_ALL && !vm_opts.hyperv_named);
    CHECK(parse("-hyperv", "on", "-fda", "x", (char *)NULL) == -1 && vm_opts.hyperv == HVF_ALL && !vm_opts.hyperv_named);
    CHECK(parse("-hyperv", "relaxed,vpindex,time", "-fda", "x", (char *)NULL) == -1 &&
          vm_opts.hyperv == (HVF_RELAXED | HVF_VPINDEX | HVF_TIME) && vm_opts.hyperv_named);
    CHECK(parse("-hyperv", "relaxed", "-hyperv", "off", "-fda", "x", (char *)NULL) == -1 && vm_opts.hyperv == 0 && !vm_opts.hyperv_named);
    CHECK(parse("--hyperv", "-fda", "x", (char *)NULL) == -1 && vm_opts.hyperv == HVF_ALL);
    CHECK(parse("-noapic", "-hyperv", "on", "-fda", "x", (char *)NULL) == -1 && vm_opts.hyperv == HVF_ALL);   /* the platform leaves out */
    CHECK(parse("-noapic", "-hyperv", "relaxed,time", "-fda", "x", (char *)NULL) == -1);
    CHECK(dies("-hyperv", "fast"));
    CHECK(dies("-hyperv", "synic"));
    CHECK(dies("-hyperv", "relaxed,relaxed"));
    CHECK(dies_list("-noapic", "-hyperv", "vpindex,synic", "-fda", "x", (char *)NULL));
    CHECK(dies("-hyperv", "vpindex,synic") == 0);
    memset(&vm_opts, 0, sizeof vm_opts);

    /* the machine table: plain values, switches, functions, hooks */
    CHECK(parse("-m", "64", "-hda", "a.img", "-cdrom", "c.iso", "-boot", "dc", "-smp", "4", "-usb",
                "-noapic", "-ahci", "-kbd", "fi", "-rtc", "utc", "-vga", "std",
                "-tpm", "t.tpm", "-snapdir", "snaps", "-werror", "report", "-on-crash", "exit",
                "-hd-bus", "virtio", "-virtio-input", (char *)NULL) == -1);
    CHECK(vm_opts.ram_given && ram_size == (64u << 20));
    CHECK(vm_opts.hda && !strcmp(vm_opts.hda, "a.img") && !strcmp(vm_opts.cdrom, "c.iso"));
    CHECK(!strcmp(boot_order, "dc") && g_ncpu == 4 && g_usb && vm_opts.noapic && !vm_opts.nested && g_ahci);
    CHECK(g_kbd_fi && g_rtc_utc && !g_vga_virtio && !strcmp(g_tpm_path, "t.tpm") && !strcmp(g_snapdir, "snaps"));
    CHECK(!g_werror_stop && g_on_crash == VM_CRASH_EXIT && g_hd_bus == HD_BUS_VIRTIO && g_vinput);
    CHECK(plat_calls == 0);   /* the tables took everything */

    /* -m's bound (AUD-14): 2^24 MB = 16 TiB is the most; mb << 20 must not wrap */
    CHECK(parse("-m", "16777216", "-fda", "x.img", (char *)NULL) == -1 && vm_opts.ram_given && ram_size == 0xC0000000u);
    CHECK(ram_high == (16777216ull << 20) - 0xC0000000ull);   /* split low/high without wrap */
    CHECK(dies("-m", "16777217"));                          /* just over: refused */
    CHECK(dies("-m", "17592186044416"));                    /* 2^44 MB: would wrap mb << 20 */
    CHECK(dies("-m", "99999999999999999999999999"));        /* strtoull overflow */

    /* -drive (disk/drives.h): FILE first or file= last, options either side, commas in names */
    g_ndrives = 0;
    CHECK(parse("-drive", "a.img", "--drive", "b,c.vdi,bus=virtio,ro", "-drive", "media=cdrom,bus=ide,file=x,ro.iso",
                "-drive", "d.img,bus=sata,media=disk", (char *)NULL) == -1);
    CHECK(g_ndrives == 4 && !strcmp(g_drives[0].file, "a.img") && g_drives[0].bus == -1 && !g_drives[0].cdrom);
    CHECK(!strcmp(g_drives[1].file, "b,c.vdi") && g_drives[1].bus == HD_BUS_VIRTIO && g_drives[1].ro);
    CHECK(!strcmp(g_drives[2].file, "x,ro.iso") && g_drives[2].cdrom && g_drives[2].bus == HD_BUS_IDE && !g_drives[2].ro);
    CHECK(!strcmp(g_drives[3].file, "d.img") && g_drives[3].bus == HD_BUS_AHCI);
    {
        char err[200];
        CHECK(!drive_parse("x.img,bus=scsi", err, sizeof err) && strstr(err, "bus="));
        CHECK(!drive_parse("x.iso,media=cdrom,bus=virtio", err, sizeof err) && strstr(err, "CD"));
        CHECK(!drive_parse("bus=ahci", err, sizeof err) && strstr(err, "no file"));
        CHECK(!drive_parse(",ro", err, sizeof err) && strstr(err, "no file"));
        for (int k = g_ndrives; k < DRIVE_MAX; k++) CHECK(drive_parse("more.img", err, sizeof err));
        CHECK(!drive_parse("one-too-many.img", err, sizeof err) && strstr(err, "at most"));
    }
    g_ndrives = 0;

    /* -nic (net_user.h): cards beside -net's, at most NET_CARDS; -net none drops them */
    net_nextra = 0;
    CHECK(parse("-net", "user", "-nic", "user,host,model=e1000e", "--nic", "user,restrict=internet", "-fda", "x", (char *)NULL) == -1);
    CHECK(g_net && net_nextra == 2 && net_ncards() == 3);
    CHECK(!net_cards[1].virtio && !net_cards[1].nohost && net_cards[2].virtio && net_cards[2].nohost && net_cards[2].restrict_);
    CHECK(dies("-nic", "user,host,nohost") && dies("-nic", "none") && dies("-nic", "tap"));
    CHECK(parse("-nic", "user", "-net", "none", "-fda", "x", (char *)NULL) == -1 && !g_net && net_nextra == 0 && net_ncards() == 0);
    CHECK(nic_option("user") && nic_option("user") && nic_option("user") && net_nextra == 3);
    net_nextra = 0;

    /* --opt as -opt (hooks too), -ide after -ahci, -guest-tools with and without FILE */
    CHECK(parse("--ahci", "--ide", "--werror", "stop", "--fda", "f.img", "-guest-tools", (char *)NULL) == -1);
    CHECK(!g_ahci && g_werror_stop && !strcmp(vm_opts.fda, "f.img"));
    CHECK(vm_opts.tools_iso && !strcmp(vm_opts.tools_iso, "default-tools.iso"));
    CHECK(parse("-guest-tools", "-nofast", "-kernel", "bz", (char *)NULL) == -1);
    CHECK(!strcmp(vm_opts.tools_iso, "default-tools.iso") && !g_bios_fast && !strcmp(vm_opts.kernel, "bz"));
    CHECK(parse("-guest-tools", "mine.iso", "-bios", "OVMF.fd", "-bios-vars", "v.fd", (char *)NULL) == -1);
    CHECK(!strcmp(vm_opts.tools_iso, "mine.iso") && !strcmp(vm_opts.bios, "OVMF.fd") && !strcmp(g_bios_vars, "v.fd"));
    CHECK(parse("-guest-tools", "on", "-fda", "f.img", (char *)NULL) == -1 && !strcmp(vm_opts.tools_iso, "default-tools.iso"));
    CHECK(parse("-guest-tools", "off", "-fda", "f.img", (char *)NULL) == -1 && !vm_opts.tools_iso);

    /* the platform's own options, and its exit code */
    plat_calls = 0;
    CHECK(parse("-plat", "-fda", "x", (char *)NULL) == -1 && plat_calls == 1);
    CHECK(parse("-create", "d.img", "10", (char *)NULL) == 7 && plat_create == 1);

    /* the end of the parse: -version, nothing to boot, unknown options, a missing value */
    CHECK(parse("-version", (char *)NULL) == 0);
    CHECK(parse("-m", "64", (char *)NULL) == 1);              /* nothing to boot: usage */
    CHECK(parse("-nosuch", "-fda", "x", (char *)NULL) == 1);
    CHECK(parse("-fda", "x", "-hda", (char *)NULL) == 1);     /* -hda without its value */

    /* bad values die with the option's message */
    CHECK(dies("-smp", "0"));
    CHECK(dies("-kbd", "de"));
    CHECK(dies("-vga", "cirrus"));
    CHECK(dies("-rtc", "mars"));
    CHECK(dies("-uuid", "nope"));
    CHECK(dies("-net", "tap"));
    CHECK(dies("-serial", "com9"));
    CHECK(!dies("-net", "user"));
    /* -mem-pages: small by default (owner, 2026-12-19), large/auto by request */
    CHECK(g_mem_pages == MP_SMALL);
    CHECK(parse("-mem-pages", "large", "-fda", "x", (char *)NULL) == -1 && g_mem_pages == MP_LARGE);
    CHECK(parse("--mem-pages", "auto", "-fda", "x", (char *)NULL) == -1 && g_mem_pages == MP_AUTO);
    CHECK(parse("-mem-pages", "small", "-fda", "x", (char *)NULL) == -1 && g_mem_pages == MP_SMALL);
    CHECK(dies("-mem-pages", "huge"));
    /* -sandbox is gone (the sandbox is always on): refused, either value */
    CHECK(dies("-sandbox", "off"));
    CHECK(dies("-sandbox", "on"));
    CHECK(dies("--sandbox", "off"));
    /* -engine, -gpu (docs/HCS_ENGINE.md): hcs and partition are vslop.exe's */
    CHECK(parse("-engine", "native", "-fda", "x", (char *)NULL) == -1 && vm_opts.engine == ENGINE_NATIVE);
    CHECK(parse("-engine", "kvm", "-gpu", "none", "-fda", "x", (char *)NULL) == -1 && vm_opts.gpu == GPU_NONE);
    CHECK(dies("-engine", "hcs"));
    CHECK(dies("-engine", "bogus"));
    CHECK(dies("-gpu", "partition"));
    CHECK(dies("-gpu", "all"));
    CHECK(parse("-fda", "x", (char *)NULL) == -1 && vm_opts.guest_os == -1 && vm_opts.secure_boot == -1);   /* not given */
    CHECK(parse("-guest-os", "linux", "-secure-boot", "off", "-fda", "x", (char *)NULL) == -1 &&
          vm_opts.guest_os == GUEST_OS_LINUX && vm_opts.secure_boot == 0);
    CHECK(parse("-guest-os", "windows11", "-secure-boot", "on", "-fda", "x", (char *)NULL) == -1 &&
          vm_opts.guest_os == GUEST_OS_WINDOWS && vm_opts.secure_boot == 1);
    CHECK(dies("-guest-os", "macos"));
    CHECK(dies("-secure-boot", "yes"));
    CHECK(parse("-fda", "x", (char *)NULL) == -1 && !vm_opts.guest_state);
    CHECK(parse("-hcs-mac", "00:15:5D:0a:0b:0c", "-fda", "x", (char *)NULL) == -1 && vm_opts.hcs_mac && !strcmp(vm_opts.hcs_mac, "00:15:5D:0a:0b:0c"));
    CHECK(dies("-hcs-mac", "01:00:00:00:00:00"));
    CHECK(dies("-hcs-mac", "00:15:5d"));
    CHECK(parse("-guest-state", "w\\disk-tpm.vmgs", "-fda", "x", (char *)NULL) == -1 && vm_opts.guest_state &&
          !strcmp(vm_opts.guest_state, "w\\disk-tpm.vmgs"));

    /* every -config key (vslop_config.h) is an option of the tables or a
     * platform's (those the stub platform does not know are listed) */
    static const char *const plat_keys[] = { "display", "close", "menu", "host-key", "accel", "gditext", NULL };
    for (size_t k = 0; k < sizeof cfg_opts / sizeof cfg_opts[0]; k++) {
        const CfgOpt *o = &cfg_opts[k];
        if (o->kind == CFG_INFO || o->kind == CFG_GONE || o->kind == CFG_FORMAT) continue;
        int platform = 0;
        for (int j = 0; plat_keys[j]; j++) platform |= !strcmp(plat_keys[j], o->key);
        char opt[40];
        snprintf(opt, sizeof opt, "-%s", o->kind == CFG_DRIVE ? "drive" : o->key);   /* disk = ... is -drive */
        const char *val = (o->kind == CFG_FLAG || o->kind == CFG_ONOFF) ? NULL : !strcmp(o->key, "net") ? "user"
                        : !strcmp(o->key, "werror") ? "stop" : !strcmp(o->key, "on-crash") ? "stop"
                        : !strcmp(o->key, "kbd") ? "us" : !strcmp(o->key, "rtc") ? "utc"
                        : !strcmp(o->key, "vga") ? "virtio" : !strcmp(o->key, "hd-bus") ? "ahci"
                        : !strcmp(o->key, "profile") ? "default" : !strcmp(o->key, "uuid") ? "00000000-0000-0000-0000-000000000000"
                        : !strcmp(o->key, "control") ? "5555" : !strcmp(o->key, "serial") ? "tcp:5556"
                        : !strcmp(o->key, "share") ? "tag=." : !strcmp(o->key, "agent-clip") ? "both"
                        : !strcmp(o->key, "agent-files") ? "both" : !strcmp(o->key, "smp") ? "1"
                        : !strcmp(o->key, "disk-reserve") ? "0" : !strcmp(o->key, "audio") ? "none"
                        : !strcmp(o->key, "menu") ? "auto" : !strcmp(o->key, "host-key") ? "ralt" : !strcmp(o->key, "nic") ? "user" : !strcmp(o->key, "vnc") ? "5900" : !strcmp(o->key, "mem-pages") ? "small"
                        : !strcmp(o->key, "hyperv") ? "relaxed,time" : !strcmp(o->key, "priority") ? "above"
                        : !strcmp(o->key, "tpm-protect") ? "none" : !strcmp(o->key, "engine") ? "native"
                        : !strcmp(o->key, "gpu") ? "none" : !strcmp(o->key, "guest-os") ? "linux"
                        : !strcmp(o->key, "secure-boot") ? "off" : !strcmp(o->key, "hcs-mac") ? "00:15:5d:01:02:03" : !strcmp(o->key, "mic") ? "off" : "1";
        plat_calls = 0;
        int r = val ? parse(opt, val, "-fda", "x", (char *)NULL) : parse(opt, "-fda", "x", (char *)NULL);
        if (platform) CHECK(r == 1 && plat_calls == 1);
        else {
            if (r != -1 || plat_calls) fprintf(stderr, "-config key %s: not in the option tables\n", o->key);
            CHECK(r == -1 && plat_calls == 0);
        }
    }

    /* -bios / -bios-vars-from bundled:NAME: the firmware next to vslop, or
     * in its firmware/ folder (the Linux tarball); only the shipped names */
    {
        mkdir("build/options-test/exe", 0700);
        mkdir("build/options-test/exe/firmware", 0700);
        int fd = open("build/options-test/exe/OVMF_CODE.fd", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) close(fd);
        fd = open("build/options-test/exe/firmware/OVMF_VARS.fd", O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) close(fd);
        CHECK(parse("-bios", "bundled:OVMF_CODE.fd", "-bios-vars-from", "bundled:OVMF_VARS.fd", "-fda", "x", (char *)NULL) == -1 &&
              !strcmp(vm_opts.bios, "build/options-test/exe/OVMF_CODE.fd") && !strcmp(g_bios_vars_from, "build/options-test/exe/firmware/OVMF_VARS.fd"));
        g_bios_vars_from = NULL;
        CHECK(parse("-bios", "bundled-OVMF.fd", "-fda", "x", (char *)NULL) == -1 && !strcmp(vm_opts.bios, "bundled-OVMF.fd"));   /* a file name */
        CHECK(dies("-bios", "bundled:OVMF.fd"));           /* a shipped name, but not there */
        CHECK(dies("-bios", "bundled:my.fd"));             /* not a shipped name */
        CHECK(dies("-bios", "bundled:../OVMF_CODE.fd"));   /* never a path */
        CHECK(dies("-bios", "bundled:"));
        CHECK(dies("-bios-vars-from", "bundled:firmware/OVMF_VARS.fd"));
        memset(&vm_opts, 0, sizeof vm_opts);
    }

    /* the help: the platform's parts around the tables' */
    fflush(stdout);
    printf("---- usage ----\n");
    opts_usage(&plat);
    printf("---- end ----\n");
    printf("%s: %d checks\n", fails ? "FAIL" : "options OK", checks);
    return fails ? 1 : 0;
}
