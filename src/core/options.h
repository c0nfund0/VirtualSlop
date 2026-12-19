/* SPDX-License-Identifier: GPL-2.0-or-later */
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
    int ram_given;           /* -m was given (else -kernel picks its default) */
    int noapic;              /* -noapic: PIC only */
    int nested;              /* VT-x/AMD-V for the guest: on unless -nested off, -noapic or
                              * -profile secure (set at the end of opts_parse()); the
                              * platform turns it off where the host refuses it */
    int nested_opt;          /* what the command line said: 0 nothing, 1 -nested [on], -1 -nested off */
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
     * took argv[*i] (and its value) */
    int (*hook)(int argc, char **argv, int *i);
    const char *help;        /* lines for the usage text, or NULL */
} OptDef;
#define OPT_S(n, p, h)          { n, OPT_STR, p, NULL, 0, NULL, NULL, NULL, h }
#define OPT_F(n, p, v, h)       { n, OPT_SET, NULL, p, v, NULL, NULL, NULL, h }
#define OPT_V(n, f, bad, h)     { n, OPT_FN, NULL, NULL, 0, f, bad, NULL, h }
#define OPT_H(f, h)             { NULL, OPT_HOOK, NULL, NULL, 0, NULL, NULL, f, h }
#define OPT_END                 { NULL, -1, NULL, NULL, 0, NULL, NULL, NULL, NULL }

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
} OptPlat;

/* -config, then every option, then -profile's checks (profile_finish())
 * and the defaults that depend on other options (-nested); a run needs
 * something to boot. Returns -1 to go on, else the exit code
 * main() returns (-version, -compact, -create, usage). argc and argv may be
 * replaced (by -config's lines). */
int opts_parse(int *argc, char ***argv, const OptPlat *p);
void opts_usage(const OptPlat *p);

#endif /* VSLOP_CORE_OPTIONS_H */
