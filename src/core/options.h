/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * options.h - the command line, shared by both platform files.
 *
 * One table (opts_machine[] in options.c, opts_ctl[] in src/ctl/ctl_options.c)
 * holds every option that is not WHP-, KVM- or window-specific: its name,
 * what it sets and its help text. opts_parse() walks argv once (after
 * -config's lines are put in place by cfg_expand_argv()), and gives what no
 * table knows to the platform's own callback; opts_usage() prints the help
 * from the same tables plus the platform's own text.
 *
 * Not here: what the platform does with the result (open disks, make the
 * partition), -create (host file APIs), and options of one platform only
 * (Linux: -keys, -expect, -display sdl..., Windows: -display none, -attach,
 * -service, -gditext...), which stay in the platform file.
 *
 * "--opt" is accepted for every "-opt".
 */
#ifndef VSLOP_CORE_OPTIONS_H
#define VSLOP_CORE_OPTIONS_H
#include "core/base.h"

/* What main() needs from the command line besides the modules' own
 * settings (which the table writes straight into their globals). */
typedef struct VmOpts {
    const char *hda, *fda, *cdrom, *kernel, *initrd, *append, *bios;
    const char *tools_iso;   /* -guest-tools: the disc's file, NULL without */
    const char *tools_default;   /* the bundled guest tools disc (vslop-tools.iso beside vslop), for `cdrom insert tools` */
    int ram_given;           /* -m was given (else -kernel picks its default) */
    int noapic;              /* -noapic: PIC only */
    int x2apic;              /* the CPUs' local APICs also offer x2APIC mode: on by default (x2apic_default()) */
    int x2apic_opt;          /* what the command line said: 0 nothing, 1 -x2apic [on], -1 -x2apic off */
    int nested;              /* VT-x/AMD-V for the guest: only with -nested [on] (off by
                              * default; set at the end of opts_parse()) */
    int nested_opt;          /* what the command line said: 0 nothing, 1 -nested [on], -1 -nested off */
    uint32_t hyperv;         /* -hyperv: HVF_* features asked for (core/cpu_hyperv.h); the
                              * platform's vm_create() narrows it to what the guest got */
    int hyperv_named;        /* 1: a list of names (all of them, or refuse to start);
                              * 0: "on" (what the host can give) or nothing */
    int engine;              /* -engine: ENGINE_NATIVE (WHP/KVM) or ENGINE_HCS (core/hcs_doc.h) */
    int gpu;                 /* -gpu: GPU_NONE or GPU_PARTITION (-engine hcs only) */
    int guest_os;            /* -guest-os: GUEST_OS_* (core/engine.h), -1 not given (vm.cfg's "os", else Windows) */
    int secure_boot;         /* -secure-boot: 1 on, 0 off, -1 not given (-engine hcs: on) */
    const char *guest_state; /* -guest-state: -engine hcs's guest state file, NULL = the disk's name + .vmgs */
    const char *hcs_mac;     /* -hcs-mac: -engine hcs's network adapter's MAC (core/hcs_doc.h hcs_net_plan()), NULL = none */
} VmOpts;
extern VmOpts vm_opts;

enum { OPT_STR, OPT_SET, OPT_FN, OPT_HOOK };
typedef struct OptDef {
    const char *name;        /* "-usb"; NULL for OPT_HOOK */
    int kind;
    const char **str;        /* OPT_STR: *str = the value */
    int *flag, val;          /* OPT_SET: *flag = val (a switch, no value) */
    int (*fn)(const char *v);   /* OPT_FN: 0 = bad value: die(bad) */
    const char *bad;
    /* OPT_HOOK: a module's own parser (disk_guard_option() etc.): 1 = it
     * took argv[*i] (and its value). The entry's name is the one option
     * it is asked about (a hook that knows several has one entry each,
     * the help text on the first), so the table names every option. */
    int (*hook)(int argc, char **argv, int *i);
    const char *help;        /* lines for the usage text, or NULL */
    int run;                 /* 1: belongs to one run, not to a VM (-control, -serial,
                              * -record): -check-args says "run", and vslop-manager's
                              * import of a command line leaves it out */
} OptDef;
#define OPT_S(n, p, h)          { n, OPT_STR, p, NULL, 0, NULL, NULL, NULL, h, 0 }
#define OPT_F(n, p, v, h)       { n, OPT_SET, NULL, p, v, NULL, NULL, NULL, h, 0 }
#define OPT_V(n, f, bad, h)     { n, OPT_FN, NULL, NULL, 0, f, bad, NULL, h, 0 }
#define OPT_VR(n, f, bad, h)    { n, OPT_FN, NULL, NULL, 0, f, bad, NULL, h, 1 }   /* one run's */
#define OPT_H(n, f, h)          { n, OPT_HOOK, NULL, NULL, 0, NULL, NULL, f, h, 0 }
#define OPT_HR(n, f, h)         { n, OPT_HOOK, NULL, NULL, 0, NULL, NULL, f, h, 1 }   /* one run's */
#define OPT_END                 { NULL, -1, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0 }

extern const OptDef opts_machine[];   /* options.c */
extern const OptDef opts_ctl[];       /* src/ctl/ctl_options.c: -control, -serial */

typedef struct OptPlat {
    const char *version;     /* what -version prints: "vslop 0.1.0 (Linux/KVM)" */
    const char *features;    /* -version's second line, "features: tpm sdl" ("features:" alone
                              * for none); scripts grep it (tests/vslop_features.sh) */
    const char *built;       /* -version's third line, "built: 2026-12-19" (VSLOP_BUILD_DATE), or NULL */
    const char *head;        /* usage: the first lines (synopsis) */
    const char *help;        /* usage: the platform's own options */
    const char *tail;        /* usage: last lines, or NULL */
    const OptDef *const *tables;   /* NULL-terminated: opts_machine, opts_ctl... */
    /* The platform's options: 1 = taken (*i moved past a value); 0 = not
     * known (usage, exit 1). May set *rc >= 0 to end vslop with that code
     * (-create). */
    int (*option)(int argc, char **argv, int *i, int *rc);
    const char *(*guest_tools_default)(void);   /* -guest-tools without FILE */
    const char *(*exe_dir)(void);   /* vslop's own folder (no trailing separator), or NULL: bundled:NAME (core/fw_bundled.h) */
    /* Options only the other build has (NULL-terminated), and its name: an
     * unknown option that is one of them says so instead of just "unknown". */
    const char *const *other_opts;
    const char *other_name;
} OptPlat;

/* -config, then every option, then -profile's checks (profile_finish())
 * and the defaults that depend on other options (-nested); a run needs
 * something to boot. Returns -1 to go on, else the exit code
 * main() returns (-version, -compact, -create, usage). argc and argv may be
 * replaced (by -config's lines). */
int opts_parse(int *argc, char ***argv, const OptPlat *p);
void opts_usage(const OptPlat *p);

/* "vslop -check-args OPTIONS...": every option checked by the same tables
 * and platform callback as a run (values too), nothing started, no file
 * made (-create, -compact are not run). main() calls it before anything
 * else with argv[0] = "-check-args". Prints to stdout, one line each,
 * fields split by tabs (vslop-manager's "Import command line" reads it;
 * src/manager_import.h):
 *     vslop-check 1 <version>
 *     ok <i> <n> <class> <-name>          argv[i..i+n-1] is one option
 *     bad <i> <n> <class> <-name> <why>   its value is refused (n: words taken)
 *     unknown <i>                         argv[i] is no option
 *     error <why>                         the options together (-profile
 *                                         secure's checks, -nested, nothing to boot)
 *     end
 * class: vm (a VM setting: a vm.cfg key), run (one run's: the table's run
 * flag, or a platform option vm.cfg has no key for), extra (a VM setting
 * vm.cfg has no key for: vslop-manager keeps it as an extra option).
 * Other lines (vslop's notes on stderr) may come between. Returns 0. */
int opts_check(int argc, char **argv, const OptPlat *p);
/* The same check without output, for the options in argv[1..argc) (argv[0]
 * unused): 1 = all taken, else 0 and why (the option's own message).
 * vslop set (src/ctl/vmlib.c) checks a vm.cfg value with it. */
int opts_check_words(int argc, char **argv, const OptPlat *p, char *why, size_t whyn);
/* die() calls it first: during opts_check() it does not return (the
 * option is reported as bad and the check goes on); else it returns. */
void opts_check_die(const char *msg);

#endif /* VSLOP_CORE_OPTIONS_H */
