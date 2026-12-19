/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * manager_core.h - the VM manager's logic without any user interface:
 * a VM's vm.cfg read into a struct and written back, the manager's own
 * settings, VM (folder) name rules, Windows command-line quoting, the
 * one-VM-per-disk check, and the import of a VirtualBox .vbox file.
 *
 * Plain C on UTF-8 strings; no Windows calls, so tests/test_manager.c runs
 * it on Linux with ASan+UBSan. src/manager_win.c is the Win32 window around
 * it. vm.cfg is lexed with vslop's own -config lexer (vslop_config.h), so the
 * manager accepts exactly what vslop accepts.
 *
 * Untrusted input: vm.cfg files (anyone could edit them) and .vbox files.
 * Both are bounded in size; every string copy is bounded; .vbox XML is read
 * by a small tokenizer that refuses DOCTYPE (so no entity definitions, no
 * expansion, no external files), knows only the five predefined entities and
 * character references, and limits attribute values, depth and counts.
 */
#ifndef MANAGER_CORE_H
#define MANAGER_CORE_H

#include "core/vslop_config.h"
#include <ctype.h>
#include <stdint.h>

#define MGR_PATH      1024     /* bytes of UTF-8 in a path */
#define MGR_NAME      100      /* bytes in a VM name */
#define MGR_SHARES    8
#define MGR_OTHER     32       /* vm.cfg options the manager keeps without showing */
#define MGR_TOKEN     64
#define MGR_EXTRA     1024
#define MGR_NOTE      1024

typedef struct { char key[CFG_MAX_KEY + 1]; char val[MGR_PATH]; int has_val; } MgrOther;

/* One VM: what vm.cfg holds, plus the manager's per-VM extras (manager.cfg
 * in the VM's folder: debug flags and extra command-line options, which are
 * not vm.cfg options) */
typedef struct {
    char name[MGR_NAME];
    char os[16];                  /* windows11, linux, other */
    unsigned ram_mb;              /* 0: vslop's default */
    int cpus;                     /* 0: vslop's default (1) */
    char bios[MGR_PATH];          /* firmware file; empty: built-in BIOS */
    char hda[MGR_PATH];
    char cdrom[MGR_PATH];
    char boot[8];                 /* e.g. "dc"; empty: vslop's default */
    char net[64];                 /* "user", "user,nohost"...; empty: no card */
    int usb;
    int nested;                   /* 1 (vslop's default since 2026-12-19); 0: "nested = off" */
    char tpm[MGR_PATH];           /* empty: vslop's default (DISK.tpm with UEFI and a disk,
                                   * mgr_tpm_file()); "none": no TPM */
    char kbd[8];                  /* empty: vslop's default (fi since 2026-12-19); "us"; "fi" */
    int control_port;             /* 0: no control port */
    char control_token[MGR_TOKEN + 1];
    char share[MGR_SHARES][MGR_PATH];  /* TAG=DIR[,ro] */
    int nshare;
    MgrOther other[MGR_OTHER];    /* options this struct has no field for, kept as they were */
    int nother;
    char note[MGR_NOTE];          /* the comment lines at the top of vm.cfg, kept */
    /* manager.cfg */
    char debug[128];              /* VSLOP_DEBUG for the child, e.g. "stat,net" */
    char extra[MGR_EXTRA];        /* more command-line options, appended */
} MgrVm;

/* the manager's own settings */
typedef struct {
    char library[MGR_PATH];       /* folder holding one folder per VM */
    char ovmf[MGR_PATH];          /* where OVMF.fd is */
} MgrSettings;

static int mgr_copy(char *dst, size_t n, const char *src)
{
    size_t l = strlen(src);
    if (l >= n) return 0;
    memcpy(dst, src, l + 1);
    return 1;
}

/* One ,OPT of a "-net user,..." value (net_option() in src/net/net_user.c):
 * mgr_net_has() 1 = there; mgr_net_set() adds or removes it, keeping the
 * rest in order (with ,host it also drops the old ,nohost, which vslop
 * refuses beside it). 0 = no room. */
static int mgr_net_has(const char *net, const char *opt)
{
    size_t k = strlen(opt);
    for (const char *p = strchr(net, ','); p; p = strchr(p + 1, ','))
        if (!strncmp(p + 1, opt, k) && (p[1 + k] == ',' || !p[1 + k])) return 1;
    return 0;
}
static int mgr_net_set(char *net, size_t n, const char *opt, int on)
{
    char out[64];
    const char *p = strchr(net, ',');
    size_t o = p ? (size_t)(p - net) : strlen(net), k = strlen(opt);
    if (!o || o >= sizeof out) return 0;
    memcpy(out, net, o);
    for (; p; p = strchr(p + 1, ',')) {
        const char *e = strchr(p + 1, ',');
        size_t l = e ? (size_t)(e - (p + 1)) : strlen(p + 1);
        if ((l == k && !strncmp(p + 1, opt, k)) || (on && !strcmp(opt, "host") && l == 6 && !strncmp(p + 1, "nohost", 6))) continue;
        if (o + 1 + l >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, p + 1, l); o += l;
    }
    if (on) {
        if (o + 1 + k >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, opt, k); o += k;
    }
    out[o] = 0;
    return mgr_copy(net, n, out);
}

/* a value the manager can write: one line, valid UTF-8 (cfg_lex's rules) */
static int mgr_value_ok(const char *s)
{
    size_t n = strlen(s);
    if (n > CFG_MAX_LINE - 40) return 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F) return 0;
        size_t l = cfg_utf8_len((const unsigned char *)s + i, n - i);
        if (!l) return 0;
        i += l;
    }
    return 1;
}

/* "PORT" or "PORT,token=T" (127.0.0.1 only: the manager's form). Changes
 * nothing unless it returns 1 (a bad value is kept in other[] as it is). */
static int mgr_parse_control(const char *v, int *port, char *token)
{
    char *end, tok[MGR_TOKEN + 1] = "";
    if (!isdigit((unsigned char)v[0])) return 0;
    long p = strtol(v, &end, 10);
    if (p < 1 || p > 65535) return 0;
    if (*end == ',') {
        if (strncmp(end + 1, "token=", 6) || !mgr_copy(tok, sizeof tok, end + 7)) return 0;
        for (const char *t = tok; *t; t++)
            if (!isalnum((unsigned char)*t) && !strchr("-_.~+/=", *t)) return 0;
    } else if (*end) return 0;
    *port = (int)p;
    memcpy(token, tok, sizeof tok);
    return 1;
}

static int mgr_switch(const char *val, int *out)
{
    if (!val || !strcmp(val, "on") || !strcmp(val, "yes") || !strcmp(val, "true") || !strcmp(val, "1")) { *out = 1; return 1; }
    if (!strcmp(val, "off") || !strcmp(val, "no") || !strcmp(val, "false") || !strcmp(val, "0")) { *out = 0; return 1; }
    return 0;
}

static int mgr_vm_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrVm *vm = (MgrVm *)ctx;
    const CfgOpt *o = cfg_find_opt(key);
    if (!o) { snprintf(err, errn, "line %d: unknown option '%s'", line, key); return 0; }
    if (o->kind == CFG_GONE) return 1;   /* an option that no longer exists (sandbox): dropped at the next save */
    if (o->kind != CFG_FLAG && o->kind != CFG_ONOFF && o->kind != CFG_AUDIO && !val) { snprintf(err, errn, "line %d: '%s' needs a value", line, key); return 0; }
    int ok = 1;
    if (!strcmp(key, "name")) ok = mgr_copy(vm->name, sizeof vm->name, val);
    else if (!strcmp(key, "os")) ok = mgr_copy(vm->os, sizeof vm->os, val);
    else if (!strcmp(key, "m")) {
        char *end; unsigned long v = strtoul(val, &end, 10);
        ok = isdigit((unsigned char)val[0]) && !*end && v >= 1 && v <= 1u << 22;
        vm->ram_mb = (unsigned)v;
    } else if (!strcmp(key, "smp")) {
        char *end; long v = strtol(val, &end, 10);
        ok = isdigit((unsigned char)val[0]) && !*end && v >= 1 && v <= 64;
        vm->cpus = (int)v;
    }
    else if (!strcmp(key, "bios")) ok = mgr_copy(vm->bios, sizeof vm->bios, val);
    else if (!strcmp(key, "hda")) ok = mgr_copy(vm->hda, sizeof vm->hda, val);
    else if (!strcmp(key, "cdrom")) ok = mgr_copy(vm->cdrom, sizeof vm->cdrom, val);
    else if (!strcmp(key, "boot")) ok = mgr_copy(vm->boot, sizeof vm->boot, val);
    else if (!strcmp(key, "net")) {
        if (!strcmp(val, "none")) vm->net[0] = 0;
        else ok = mgr_copy(vm->net, sizeof vm->net, val);
    }
    else if (!strcmp(key, "usb")) ok = mgr_switch(val, &vm->usb);
    else if (!strcmp(key, "nested")) ok = mgr_switch(val, &vm->nested);
    else if (!strcmp(key, "tpm")) ok = mgr_copy(vm->tpm, sizeof vm->tpm, val);
    else if (!strcmp(key, "kbd")) ok = mgr_copy(vm->kbd, sizeof vm->kbd, val);
    else if (!strcmp(key, "control") && mgr_parse_control(val, &vm->control_port, vm->control_token)) ;
    else if (!strcmp(key, "share")) {
        if (vm->nshare >= MGR_SHARES) { snprintf(err, errn, "line %d: more than %d shared folders", line, MGR_SHARES); return 0; }
        ok = mgr_copy(vm->share[vm->nshare++], MGR_PATH, val);
    } else {                                    /* kept as it is */
        if (vm->nother >= MGR_OTHER) { snprintf(err, errn, "line %d: too many options", line); return 0; }
        MgrOther *x = &vm->other[vm->nother];
        snprintf(x->key, sizeof x->key, "%s", key);
        x->has_val = val != NULL;
        ok = mgr_copy(x->val, sizeof x->val, val ? val : "");
        if (ok) vm->nother++;
    }
    if (!ok) { snprintf(err, errn, "line %d: bad or too long value for '%s'", line, key); return 0; }
    return 1;
}

/* the comment lines the manager writes at the top of every vm.cfg */
#define MGR_HEAD1 "# vslop VM settings. Written by vslop-manager; one option per line, as on"
#define MGR_HEAD2 "# vslop's command line (see README.md). vslop -config vm.cfg starts it."
/* the comment lines before the first option, but for those */
static void mgr_take_note(const char *buf, size_t n, char *note, size_t noten)
{
    size_t o = 0;
    const char *p = buf, *end = buf + n;
    if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    note[0] = 0;
    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        const char *q = p;
        while (q < e && (*q == ' ' || *q == '\t')) q++;
        if (q < e && *q != '#' && *q != '\r') break;
        size_t l = (size_t)(e - p);
        if (l && p[l - 1] == '\r') l--;
        int ours = (l == strlen(MGR_HEAD1) && !memcmp(p, MGR_HEAD1, l)) || (l == strlen(MGR_HEAD2) && !memcmp(p, MGR_HEAD2, l));
        if (q < e && *q == '#' && !ours && o + l + 2 < noten) {
            memcpy(note + o, p, l); o += l; note[o++] = '\n'; note[o] = 0;
        }
        p = e + 1;
    }
}

/* vm.cfg's n bytes (buf[n] writable) into vm. 1 = ok, else err. */
static int mgr_vm_parse(char *buf, size_t n, MgrVm *vm, char *err, size_t errn)
{
    char debug[sizeof vm->debug], extra[sizeof vm->extra];
    memcpy(debug, vm->debug, sizeof debug);    /* manager.cfg's, read separately */
    memcpy(extra, vm->extra, sizeof extra);
    memset(vm, 0, sizeof *vm);
    vm->nested = 1;                             /* vslop's default: on unless "nested = off" */
    memcpy(vm->debug, debug, sizeof debug);
    memcpy(vm->extra, extra, sizeof extra);
    if (n > CFG_MAX_FILE) { snprintf(err, errn, "larger than %d KB", CFG_MAX_FILE / 1024); return 0; }
    mgr_take_note(buf, n, vm->note, sizeof vm->note);
    return cfg_lex(buf, n, mgr_vm_item, vm, err, errn);
}

/* one "key = value" line; quoted when the lexer would otherwise change it */
static int mgr_put(char *out, size_t outn, size_t *o, const char *key, const char *val)
{
    int w;
    if (!val) w = snprintf(out + *o, outn - *o, "%s\n", key);
    else {
        if (!mgr_value_ok(val) || !*val) return 0;
        size_t l = strlen(val);
        int q = val[0] == ' ' || val[0] == '\t' || val[0] == '"' || val[l - 1] == ' ' || val[l - 1] == '\t';
        w = snprintf(out + *o, outn - *o, q ? "%s = \"%s\"\n" : "%s = %s\n", key, val);
    }
    if (w < 0 || (size_t)w >= outn - *o) return 0;
    *o += (size_t)w;
    return 1;
}

/* vm as vm.cfg text. 1 = ok; 0: a value cannot be written (control
 * characters, too long) or out is too small - err says which. */
static int mgr_vm_write(const MgrVm *vm, char *out, size_t outn, char *err, size_t errn)
{
    size_t o = 0;
    char num[MGR_TOKEN + 32];
    int ok = 1;
#define PUT(k, v) do { if (ok && !mgr_put(out, outn, &o, k, v)) { ok = 0; snprintf(err, errn, "cannot write '%s': a value with control characters, or too long", k); } } while (0)
    int w = snprintf(out, outn, MGR_HEAD1 "\n" MGR_HEAD2 "\n%s", vm->note);
    if (w < 0 || (size_t)w >= outn) { snprintf(err, errn, "too long"); return 0; }
    o = (size_t)w;
    if (vm->name[0]) PUT("name", vm->name);
    if (vm->os[0]) PUT("os", vm->os);
    if (vm->ram_mb) { snprintf(num, sizeof num, "%u", vm->ram_mb); PUT("m", num); }
    if (vm->cpus) { snprintf(num, sizeof num, "%d", vm->cpus); PUT("smp", num); }
    if (vm->bios[0]) PUT("bios", vm->bios);
    if (vm->hda[0]) PUT("hda", vm->hda);
    if (vm->cdrom[0]) PUT("cdrom", vm->cdrom);
    if (vm->boot[0]) PUT("boot", vm->boot);
    if (vm->net[0]) PUT("net", vm->net);
    if (vm->usb) PUT("usb", NULL);
    if (!vm->nested) PUT("nested", "off");      /* on is vslop's default */
    if (vm->tpm[0]) PUT("tpm", vm->tpm);
    if (vm->kbd[0]) PUT("kbd", vm->kbd);
    if (vm->control_port) {
        if (vm->control_token[0]) snprintf(num, sizeof num, "%d,token=%s", vm->control_port, vm->control_token);
        else snprintf(num, sizeof num, "%d", vm->control_port);
        PUT("control", num);
    }
    for (int i = 0; i < vm->nshare; i++) PUT("share", vm->share[i]);
    for (int i = 0; i < vm->nother; i++) PUT(vm->other[i].key, vm->other[i].has_val ? vm->other[i].val : NULL);
#undef PUT
    return ok;
}

/* manager.cfg (per VM) and the manager's settings: small key = value files */
typedef struct { MgrVm *vm; MgrSettings *s; } MgrSideCtx;
static int mgr_side_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrSideCtx *c = (MgrSideCtx *)ctx;
    int ok = 1;
    if (c->vm && !strcmp(key, "debug")) ok = mgr_copy(c->vm->debug, sizeof c->vm->debug, val ? val : "");
    else if (c->vm && !strcmp(key, "extra")) ok = mgr_copy(c->vm->extra, sizeof c->vm->extra, val ? val : "");
    else if (c->s && !strcmp(key, "library")) ok = mgr_copy(c->s->library, sizeof c->s->library, val ? val : "");
    else if (c->s && !strcmp(key, "ovmf")) ok = mgr_copy(c->s->ovmf, sizeof c->s->ovmf, val ? val : "");
    else { snprintf(err, errn, "line %d: unknown setting '%s'", line, key); return 0; }
    if (!ok) { snprintf(err, errn, "line %d: value too long", line); return 0; }
    return 1;
}
static int mgr_vmside_parse(char *buf, size_t n, MgrVm *vm, char *err, size_t errn)
{
    MgrSideCtx c = { vm, NULL };
    vm->debug[0] = vm->extra[0] = 0;
    return cfg_lex(buf, n, mgr_side_item, &c, err, errn);
}
static int mgr_vmside_write(const MgrVm *vm, char *out, size_t outn)
{
    size_t o = 0;
    int w = snprintf(out, outn, "# vslop-manager's own settings for this VM (not vslop options)\n");
    if (w < 0 || (size_t)w >= outn) return 0;
    o = (size_t)w;
    if (vm->debug[0] && !mgr_put(out, outn, &o, "debug", vm->debug)) return 0;
    if (vm->extra[0] && !mgr_put(out, outn, &o, "extra", vm->extra)) return 0;
    return 1;
}
static int mgr_settings_parse(char *buf, size_t n, MgrSettings *s, char *err, size_t errn)
{
    MgrSideCtx c = { NULL, s };
    return cfg_lex(buf, n, mgr_side_item, &c, err, errn);
}
static int mgr_settings_write(const MgrSettings *s, char *out, size_t outn)
{
    size_t o = 0;
    int w = snprintf(out, outn, "# vslop-manager settings\n");
    if (w < 0 || (size_t)w >= outn) return 0;
    o = (size_t)w;
    if (s->library[0] && !mgr_put(out, outn, &o, "library", s->library)) return 0;
    if (s->ovmf[0] && !mgr_put(out, outn, &o, "ovmf", s->ovmf)) return 0;
    return 1;
}

/* OS presets for a new VM */
enum { MGR_OS_WIN11, MGR_OS_LINUX, MGR_OS_OTHER, MGR_OS_SECURE, MGR_OS_N };
static const char *const mgr_os_ids[] = { "windows11", "linux", "other", "linux-secure" };
static const char *const mgr_os_names[] = { "Windows 11", "Linux (UEFI)", "Other (BIOS)", "Linux, secure profile (virtio only)" };
static int mgr_os_index(const char *id)
{
    for (int i = 0; i < MGR_OS_N; i++) if (!strcmp(id, mgr_os_ids[i])) return i;
    return MGR_OS_OTHER;
}
/* Set or remove (val NULL) an option the struct has no field for, such as
 * "rtc": the options vslop gains are kept in other[], so presets can set
 * them without a field or a control of their own. 1 = done. */
static int mgr_other_set(MgrVm *vm, const char *key, const char *val)
{
    int i;
    for (i = 0; i < vm->nother && strcmp(vm->other[i].key, key); i++) {}
    if (!val) {
        if (i < vm->nother) { memmove(&vm->other[i], &vm->other[i + 1], (size_t)(vm->nother - i - 1) * sizeof vm->other[0]); vm->nother--; }
        return 1;
    }
    if (i == vm->nother) {
        if (vm->nother >= MGR_OTHER) return 0;
        vm->nother++;
    }
    snprintf(vm->other[i].key, sizeof vm->other[i].key, "%s", key);
    snprintf(vm->other[i].val, sizeof vm->other[i].val, "%s", val);
    vm->other[i].has_val = 1;
    return 1;
}

/* an option without a value (vm.cfg: a key alone, e.g. virtio-input): on or off */
static int mgr_other_flag(MgrVm *vm, const char *key, int on)
{
    if (!on) return mgr_other_set(vm, key, NULL);
    if (!mgr_other_set(vm, key, "")) return 0;
    for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, key)) vm->other[i].has_val = 0;
    return 1;
}

static void mgr_preset(MgrVm *vm, int os, const char *ovmf)
{
    snprintf(vm->os, sizeof vm->os, "%s", mgr_os_ids[os]);
    vm->bios[0] = vm->tpm[0] = vm->net[0] = 0;
    vm->usb = 0;
    vm->nested = 1;                               /* vslop's default */
    mgr_other_set(vm, "rtc", NULL);               /* vslop's default: UTC */
    mgr_other_set(vm, "profile", NULL);
    if (os == MGR_OS_WIN11) {
        vm->ram_mb = 8192; vm->cpus = 2; vm->usb = 1;
        snprintf(vm->net, sizeof vm->net, "user");
        snprintf(vm->tpm, sizeof vm->tpm, "tpm.state");
        snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
        mgr_other_set(vm, "rtc", "local");        /* Windows keeps the hardware clock in local time */
    } else if (os == MGR_OS_LINUX) {
        vm->ram_mb = 4096; vm->cpus = 2; vm->usb = 1;
        snprintf(vm->net, sizeof vm->net, "user");
        snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
        mgr_other_set(vm, "rtc", "utc");          /* Linux keeps the hardware clock in UTC */
    } else if (os == MGR_OS_SECURE) {             /* -profile secure (src/core/profile.h): virtio devices only */
        vm->ram_mb = 4096; vm->cpus = 2;
        snprintf(vm->net, sizeof vm->net, "user,restrict=internet");
        snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
        mgr_other_set(vm, "rtc", "utc");
        mgr_other_set(vm, "profile", "secure");
        vm->nested = 0;                           /* not part of the profile (vslop turns it off anyway) */
    } else {
        vm->ram_mb = 512; vm->cpus = 1;
    }
}

/* ------------------------------------------------------------ names */
/* A VM's name is its folder's name. 1 = ok, else why. */
static int mgr_name_ok(const char *name, char *why, size_t whyn)
{
    size_t n = strlen(name);
    if (!n) { snprintf(why, whyn, "The name is empty."); return 0; }
    if (n >= MGR_NAME - 1) { snprintf(why, whyn, "The name is too long (at most %d bytes).", MGR_NAME - 2); return 0; }
    if (!mgr_value_ok(name)) { snprintf(why, whyn, "The name has control characters."); return 0; }
    for (const char *p = name; *p; p++)
        if (strchr("\\/:*?\"<>|\t", *p)) { snprintf(why, whyn, "A name cannot contain \\ / : * ? \" < > |"); return 0; }
    if (name[n - 1] == '.' || name[n - 1] == ' ') { snprintf(why, whyn, "A name cannot end with a dot or a space."); return 0; }
    if (name[0] == ' ') { snprintf(why, whyn, "A name cannot start with a space."); return 0; }
    if (!strcmp(name, ".") || !strcmp(name, "..")) { snprintf(why, whyn, "Not a usable name."); return 0; }
    /* CON, PRN, AUX, NUL, COM1-9, LPT1-9, also with an extension ("nul.txt") */
    static const char *const res[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    size_t base = strcspn(name, ".");
    while (base && name[base - 1] == ' ') base--;
    char up[16];
    if (base < sizeof up) {
        for (size_t i = 0; i < base; i++) up[i] = (char)toupper((unsigned char)name[i]);
        up[base] = 0;
        int bad = 0;
        for (size_t i = 0; i < sizeof res / sizeof res[0]; i++) if (!strcmp(up, res[i])) bad = 1;
        if (base == 4 && (!strncmp(up, "COM", 3) || !strncmp(up, "LPT", 3)) && up[3] >= '0' && up[3] <= '9') bad = 1;
        /* COM¹ COM² COM³ (superscript digits, UTF-8 C2 B9/B2/B3) are reserved too */
        if (base == 5 && (!strncmp(up, "COM", 3) || !strncmp(up, "LPT", 3)) && (unsigned char)up[3] == 0xC2 &&
            ((unsigned char)up[4] == 0xB9 || (unsigned char)up[4] == 0xB2 || (unsigned char)up[4] == 0xB3)) bad = 1;
        if (bad) { snprintf(why, whyn, "\"%s\" is a reserved device name in Windows.", up); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------- command line */
/* One argument quoted for a Windows command line, so that both
 * CommandLineToArgvW and the C runtime give it back unchanged: 2n
 * backslashes before a quote mean n backslashes, 2n+1 mean n and a
 * literal quote; backslashes elsewhere are literal. 1 = ok. */
static int mgr_quote_arg(const char *in, char *out, size_t outn)
{
    size_t o = 0;
#define QOUT(c) do { if (o + 1 >= outn) return 0; out[o++] = (c); } while (0)
    if (*in && !strpbrk(in, " \t\n\v\"")) {
        for (const char *p = in; *p; p++) QOUT(*p);
        out[o] = 0;
        return 1;
    }
    QOUT('"');
    for (const char *p = in; ; p++) {
        size_t bs = 0;
        while (*p == '\\') { bs++; p++; }
        if (!*p) { for (size_t i = 0; i < bs * 2; i++) QOUT('\\'); break; }
        if (*p == '"') { for (size_t i = 0; i < bs * 2 + 1; i++) QOUT('\\'); QOUT('"'); }
        else { for (size_t i = 0; i < bs; i++) QOUT('\\'); QOUT(*p); }
    }
    QOUT('"');
#undef QOUT
    out[o] = 0;
    return 1;
}
/* exe and args as one command line. 1 = ok. */
static int mgr_cmdline(const char *const *args, int n, char *out, size_t outn)
{
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        if (i) { if (o + 2 >= outn) return 0; out[o++] = ' '; out[o] = 0; }
        if (!mgr_quote_arg(args[i], out + o, outn - o)) return 0;
        o += strlen(out + o);
    }
    return 1;
}
/* A command line split the way CommandLineToArgvW does for arguments after
 * the first (and the C runtime since 2008). Used for the "extra options"
 * text: up to max pieces of at most each bytes into out[]. Count or -1. */
static int mgr_split_args(const char *s, char out[][MGR_PATH], int max)
{
    int n = 0;
    for (;;) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) return n;
        if (n >= max) return -1;
        size_t o = 0;
        int inq = 0;
        char *d = out[n];
        while (*s && (inq || (*s != ' ' && *s != '\t'))) {
            size_t bs = 0;
            while (*s == '\\') { bs++; s++; }
            if (*s == '"') {
                for (size_t i = 0; i < bs / 2; i++) { if (o + 1 >= MGR_PATH) return -1; d[o++] = '\\'; }
                if (bs & 1) { if (o + 1 >= MGR_PATH) return -1; d[o++] = '"'; s++; }
                else if (inq && s[1] == '"') { if (o + 1 >= MGR_PATH) return -1; d[o++] = '"'; s += 2; }
                else { inq = !inq; s++; }
            } else {
                for (size_t i = 0; i < bs; i++) { if (o + 1 >= MGR_PATH) return -1; d[o++] = '\\'; }
                if (*s && (inq || (*s != ' ' && *s != '\t'))) { if (o + 1 >= MGR_PATH) return -1; d[o++] = *s++; }
            }
        }
        d[o] = 0;
        n++;
    }
}
/* The "extra options" text: it must split cleanly and not load another
 * config file or make a disk. 1 = ok, else why. */
static int mgr_extra_ok(const char *extra, char *why, size_t whyn)
{
    static char a[64][MGR_PATH];
    if (!mgr_value_ok(extra)) { snprintf(why, whyn, "Extra options: control characters, or too long."); return 0; }
    int n = mgr_split_args(extra, a, 64);
    if (n < 0) { snprintf(why, whyn, "Extra options: too many, or one is too long."); return 0; }
    for (int i = 0; i < n; i++) {
        const char *s = a[i];
        if (s[0] == '-' && s[1] == '-') s++;
        if (!strcmp(s, "-config") || !strcmp(s, "-create")) {
            snprintf(why, whyn, "Extra options cannot contain %s.", a[i]);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------ paths */
static int mgr_path_abs(const char *p) { return cfg_is_abs(p); }
/* rel against dir (no separator needed at its end); absolute paths as they are */
static int mgr_join(const char *dir, const char *rel, char *out, size_t outn)
{
    if (mgr_path_abs(rel) || !dir[0]) return mgr_copy(out, outn, rel);
    size_t dl = strlen(dir);
    int sep = dir[dl - 1] == '/' || (cfg_win_paths && dir[dl - 1] == '\\');
    int w = snprintf(out, outn, "%s%s%s", dir, sep ? "" : cfg_win_paths ? "\\" : "/", rel);
    return w >= 0 && (size_t)w < outn;
}
/* the folder part of a file's path, without the final separator */
static void mgr_dirname(const char *path, char *out, size_t outn)
{
    size_t cut = 0;
    for (size_t i = 0; path[i]; i++)
        if (path[i] == '/' || (cfg_win_paths && path[i] == '\\')) cut = i;
    if (cut >= outn) cut = outn - 1;
    memcpy(out, path, cut);
    out[cut] = 0;
}
/* Same file? For paths already made absolute: Windows compares without case
 * (ASCII letters; the manager normalises with GetFullPathName first) and
 * takes / and \ as one. */
static int mgr_same_path(const char *a, const char *b)
{
    for (;; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (cfg_win_paths) {
            if (ca == '/') ca = '\\';
            if (cb == '/') cb = '\\';
            ca = tolower(ca); cb = tolower(cb);
        }
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
}
/* index in used[] (n absolute paths of running VMs' disks) of the one that is
 * disk too, or -1 */
static int mgr_disk_in_use(const char *disk, const char *const *used, int n)
{
    if (!disk || !*disk) return -1;
    for (int i = 0; i < n; i++) if (used[i] && mgr_same_path(disk, used[i])) return i;
    return -1;
}

/* ------------------------------------------- headless VMs and services
 * A VM's attach name (vslop -attach ID, the viewer's "Open screen") and its
 * Windows service's name ("vslop-" ID) come from its name: letters, digits,
 * - _ . kept, anything else '-'; if that changed the name or it is too long,
 * a hash of the whole name keeps two VMs apart. At most 42 bytes, so that
 * "vslop-" ID fits vslop's 48 (attach.h ATT_NAME_MAX). */
#define MGR_ID_MAX 42
static void mgr_attach_id(const char *name, char *out, size_t outn)
{
    char t[MGR_ID_MAX + 1];
    size_t o = 0, n = strlen(name);
    int changed = n > MGR_ID_MAX || !n;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        h = (h ^ c) * 16777619u;
        int ok = c < 0x80 && (isalnum(c) || c == '-' || c == '_' || (c == '.' && i > 0));
        if (!ok) changed = 1;
        if (!ok && o && t[o - 1] == '-') continue;   /* one '-' for a run of others (a UTF-8 letter is several bytes) */
        if (o < 33) t[o++] = ok ? (char)c : '-';
    }
    t[o] = 0;
    if (changed) {
        if (o > 33) o = 33;
        snprintf(t + o, sizeof t - o, "%s%08x", o ? "-" : "vm-", (unsigned)h);
    }
    snprintf(out, outn, "%s", t);
}
static void mgr_service_name(const char *name, char *out, size_t outn)
{
    char id[MGR_ID_MAX + 1];
    mgr_attach_id(name, id, sizeof id);
    snprintf(out, outn, "vslop-%s", id);
}
/* "S-1-" and digits and dashes: a SID as a string (the owner of a service VM) */
static int mgr_sid_ok(const char *s)
{
    size_t n = strlen(s);
    if (n < 5 || n > 184 || strncmp(s, "S-1-", 4)) return 0;
    for (size_t i = 4; i < n; i++) if (!isdigit((unsigned char)s[i]) && !(s[i] == '-' && s[i - 1] != '-')) return 0;
    return s[n - 1] != '-';
}
/* The value of an option kept in other[] (vga, uuid, display, ...), or NULL */
static const char *mgr_other_get(const MgrVm *vm, const char *key)
{
    for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, key)) return vm->other[i].has_val ? vm->other[i].val : "";
    return NULL;
}

/* the sound card (vm.cfg "audio", alone or with a sink): on keeps a sink
 * the file already names (audio = wav:FILE), off removes the line */
static int mgr_audio_set(MgrVm *vm, int on)
{
    const char *au = mgr_other_get(vm, "audio");
    if (!on) return mgr_other_set(vm, "audio", NULL);
    if (au && *au && strcmp(au, "off")) return 1;
    return mgr_other_flag(vm, "audio", 1);
}
/* A UUID from 16 random bytes (version 4, as SMBIOS shows it) */
static void mgr_uuid_from(const uint8_t r[16], char *out, size_t outn)
{
    uint8_t b[16];
    memcpy(b, r, 16);
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    snprintf(out, outn, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
static int mgr_uuid_ok(const char *s)
{
    if (strlen(s) != 36) return 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; }
        else if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

/* The command line the service runs (after vslop.exe itself): store[] holds
 * the strings, args[] points into it. Count, or -1 (extra options that do
 * not split, too many). */
#define MGR_SVC_ARGS 80
static int mgr_service_args(const MgrVm *vm, const char *cfg, const char *sid, unsigned timeout,
                            const char **args, char store[][MGR_PATH], int max)
{
    char id[MGR_ID_MAX + 1], svc[MGR_ID_MAX + 8];
    int n = 0, k = 0;
    if (max < 16) return -1;
    mgr_attach_id(vm->name, id, sizeof id);
    mgr_service_name(vm->name, svc, sizeof svc);
#define SA(s) do { snprintf(store[k], MGR_PATH, "%s", (s)); args[n++] = store[k++]; } while (0)
    SA("-service"); SA(svc);
    SA("-config"); SA(cfg);
    SA("-display"); SA("none");
    SA("-attach"); SA(id);
    { char cp[MGR_ID_MAX + 8]; snprintf(cp, sizeof cp, "pipe:%s", id); SA("-control"); SA(cp); }   /* the manager's own */
    if (sid && *sid) { SA("-attach-owner"); SA(sid); }
    if (timeout) { char t[16]; snprintf(t, sizeof t, "%u", timeout); SA("-service-timeout"); SA(t); }
#undef SA
    if (vm->extra[0]) {
        int ne = mgr_split_args(vm->extra, store + k, max - k);
        if (ne < 0) return -1;
        for (int i = 0; i < ne; i++) args[n++] = store[k + i];
    }
    return n;
}

/* The TPM state file vslop uses for this VM: vm->tpm, or - no tpm line,
 * UEFI firmware and a disk, not -profile secure - its default, the disk's
 * name + ".tpm" (tpm_default() in src/dev/dev_tpm.c), in buf. NULL: no TPM
 * ("tpm = none", or no default). */
static const char *mgr_tpm_file(const MgrVm *vm, char *buf, size_t n)
{
    const char *prof = mgr_other_get(vm, "profile");
    if (!strcmp(vm->tpm, "none")) return NULL;
    if (vm->tpm[0]) return vm->tpm;
    if (!vm->bios[0] || !vm->hda[0] || (prof && !strcmp(prof, "secure"))) return NULL;
    int w = snprintf(buf, n, "%s.tpm", vm->hda);
    return w > 0 && (size_t)w < n ? buf : NULL;
}

/* What the service's account must be able to open, outside the VM's own
 * folder (which it gets whole, with write access): every file and folder
 * vm.cfg names, vslop.exe and the default guest tools disc. vmdir and exe
 * absolute. */
typedef struct { char path[MGR_PATH]; int write, dir; } MgrGrant;
/* `own`: the file has an access list of its own even inside the VM's
 * folder (vslop makes the -tpm state owner-only, cut from the folder's:
 * host_file_private()), so the folder's grant does not reach it */
static int mgr_grant_add_own(MgrGrant *g, int n, int max, const char *vmdir, const char *p, int write, int dir, int own)
{
    char full[MGR_PATH];
    if (!p || !*p || n >= max || !mgr_join(vmdir, p, full, sizeof full)) return n;
    size_t dl = strlen(vmdir);
    if (!own && dl && strlen(full) > dl && (full[dl] == '\\' || full[dl] == '/') && !strstr(full + dl, "..")) {
        char head[MGR_PATH];
        memcpy(head, full, dl); head[dl] = 0;
        if (mgr_same_path(head, vmdir)) return n;   /* inside the VM's folder: it has that already */
    }
    for (int i = 0; i < n; i++) if (mgr_same_path(g[i].path, full)) { g[i].write |= write; return n; }
    snprintf(g[n].path, MGR_PATH, "%s", full);
    g[n].write = write; g[n].dir = dir;
    return n + 1;
}
static int mgr_grant_add(MgrGrant *g, int n, int max, const char *vmdir, const char *p, int write, int dir)
{
    return mgr_grant_add_own(g, n, max, vmdir, p, write, dir, 0);
}
static int mgr_service_grants(const MgrVm *vm, const char *vmdir, const char *exe, const char *tools_iso, MgrGrant *g, int max)
{
    int n = 0;
    if (max < 1) return 0;
    snprintf(g[0].path, MGR_PATH, "%s", vmdir);
    g[0].write = 1; g[0].dir = 1;
    n = 1;
    n = mgr_grant_add(g, n, max, vmdir, exe, 0, 0);
    n = mgr_grant_add(g, n, max, vmdir, vm->bios, 0, 0);
    n = mgr_grant_add(g, n, max, vmdir, vm->hda, 1, 0);
    n = mgr_grant_add(g, n, max, vmdir, vm->cdrom, 0, 0);
    char tpmd[MGR_PATH];
    n = mgr_grant_add_own(g, n, max, vmdir, mgr_tpm_file(vm, tpmd, sizeof tpmd), 1, 0, 1);
    for (int i = 0; i < vm->nshare; i++) {
        char d[MGR_PATH];
        const char *eq = strchr(vm->share[i], '=');
        if (!eq) continue;
        snprintf(d, sizeof d, "%s", eq + 1);
        size_t l = strlen(d);
        int ro = l > 3 && !strcmp(d + l - 3, ",ro");
        if (ro) d[l - 3] = 0;
        n = mgr_grant_add(g, n, max, vmdir, d, !ro, 1);
    }
    for (int i = 0; i < vm->nother; i++) {
        const CfgOpt *o = cfg_find_opt(vm->other[i].key);
        if (!o || o->kind != CFG_PATH || !vm->other[i].has_val) continue;
        int w = !strcmp(vm->other[i].key, "fda");
        n = mgr_grant_add(g, n, max, vmdir, vm->other[i].val, w, 0);
    }
    if (tools_iso && mgr_other_get(vm, "guest-tools") && !*mgr_other_get(vm, "guest-tools")) n = mgr_grant_add(g, n, max, vmdir, tools_iso, 0, 0);
    return n;
}

/* ------------------------------------------------------- VirtualBox */
#define VBOX_MAX_FILE  (4u << 20)
#define VBOX_MAX_ATTR  4096
#define VBOX_MAX_ATTRS 48
#define VBOX_MAX_DEPTH 64
#define VBOX_MAX_MEDIA 256

typedef struct {
    char name[MGR_NAME];
    unsigned ram_mb;
    int cpus, efi, tpm, usb, nic;
    char hda[MGR_PATH], cdrom[MGR_PATH];   /* absolute */
    char warn[512];                        /* things not imported */
    int use_vbox;                          /* the disk is a snapshot chain or registered globally:
                                              hda must be the .vbox itself (vslop opens the chain) */
} MgrVbox;

typedef struct { char uuid[48]; char loc[MGR_PATH]; int dvd, diff, children; } VboxMedium;
typedef struct {
    MgrVbox *out;
    const char *dir;
    VboxMedium media[VBOX_MAX_MEDIA]; int nmedia;
    char attached_hd[VBOX_MAX_MEDIA][48]; int nhd;
    char attached_dvd[VBOX_MAX_MEDIA][48]; int ndvd;
    char cur_attach[16];                   /* type of the AttachedDevice we are in */
    char stack[VBOX_MAX_DEPTH][32]; int depth;
    int medium_stack[VBOX_MAX_DEPTH];      /* media index of open HardDisk elements, -1 */
    int machines;
    int last_medium;                       /* media index the last element added, -1 */
} VboxCtx;

/* "&amp;" and friends and &#N; / &#xN; in [s, e) into out (UTF-8). 1 = ok. */
static int vbox_unescape(const char *s, const char *e, char *out, size_t outn)
{
    size_t o = 0;
    while (s < e) {
        unsigned long c;
        if (*s == '&') {
            const char *semi = memchr(s, ';', (size_t)(e - s));
            if (!semi || semi - s > 12) return 0;
            size_t l = (size_t)(semi - s - 1);
            const char *nm = s + 1;
            if (l == 3 && !memcmp(nm, "amp", 3)) c = '&';
            else if (l == 2 && !memcmp(nm, "lt", 2)) c = '<';
            else if (l == 2 && !memcmp(nm, "gt", 2)) c = '>';
            else if (l == 4 && !memcmp(nm, "quot", 4)) c = '"';
            else if (l == 4 && !memcmp(nm, "apos", 4)) c = '\'';
            else if (l >= 2 && nm[0] == '#') {
                char num[12]; char *end;
                memcpy(num, nm + 1, l - 1); num[l - 1] = 0;
                int hex = num[0] == 'x';
                if (!num[hex]) return 0;
                for (const char *q = num + hex; *q; q++) if (hex ? !isxdigit((unsigned char)*q) : !isdigit((unsigned char)*q)) return 0;
                c = strtoul(num + hex, &end, hex ? 16 : 10);
                if (!c || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return 0;
            } else return 0;                 /* no other entities: none can be defined */
            s = semi + 1;
        } else {
            size_t l = cfg_utf8_len((const unsigned char *)s, (size_t)(e - s));
            if (!l) return 0;
            if (o + l >= outn) return 0;
            memcpy(out + o, s, l); o += l; s += l;
            continue;
        }
        if (c < 0x20 && c != '\t') return 0;   /* no control characters in what we keep */
        char u[4]; size_t ul;
        if (c < 0x80) { u[0] = (char)c; ul = 1; }
        else if (c < 0x800) { u[0] = (char)(0xC0 | c >> 6); u[1] = (char)(0x80 | (c & 63)); ul = 2; }
        else if (c < 0x10000) { u[0] = (char)(0xE0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 63)); u[2] = (char)(0x80 | (c & 63)); ul = 3; }
        else { u[0] = (char)(0xF0 | c >> 18); u[1] = (char)(0x80 | (c >> 12 & 63)); u[2] = (char)(0x80 | (c >> 6 & 63)); u[3] = (char)(0x80 | (c & 63)); ul = 4; }
        if (o + ul >= outn) return 0;
        memcpy(out + o, u, ul); o += ul;
    }
    out[o] = 0;
    return 1;
}

typedef struct { char name[32]; char val[VBOX_MAX_ATTR + 1]; } VboxAttr;
static const char *vbox_attr(const VboxAttr *a, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(a[i].name, name)) return a[i].val;
    return NULL;
}
static int vbox_uuid_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return !*a && !*b;
}

static int vbox_element(VboxCtx *c, const char *el, const VboxAttr *a, int na, char *err, size_t errn)
{
    const char *parent = c->depth ? c->stack[c->depth - 1] : "";
    const char *v;
    MgrVbox *o = c->out;
    for (int i = 0; i < c->depth; i++)      /* a snapshot's saved hardware is not the VM's */
        if (!strcmp(c->stack[i], "Snapshot")) return 1;
    if (!strcmp(el, "Machine")) {
        if (++c->machines > 1) { snprintf(err, errn, "more than one Machine element"); return 0; }
        if ((v = vbox_attr(a, na, "name"))) snprintf(o->name, sizeof o->name, "%.*s", (int)sizeof o->name - 1, v);
    } else if (!strcmp(el, "Memory") && (v = vbox_attr(a, na, "RAMSize"))) {
        unsigned long m = strtoul(v, NULL, 10);
        o->ram_mb = m >= 1 && m <= (1u << 22) ? (unsigned)m : 0;
    } else if (!strcmp(el, "CPU")) {
        long n = (v = vbox_attr(a, na, "count")) ? strtol(v, NULL, 10) : 1;
        o->cpus = n >= 1 && n <= 64 ? (int)n : 1;
    } else if (!strcmp(el, "Firmware") && (v = vbox_attr(a, na, "type"))) {
        o->efi = !strncmp(v, "EFI", 3);
    } else if (!strcmp(el, "TrustedPlatformModule") && (v = vbox_attr(a, na, "type"))) {
        o->tpm = !strcmp(v, "v2_0");
        if (o->tpm) snprintf(o->warn + strlen(o->warn), sizeof o->warn - strlen(o->warn), "The TPM starts empty: BitLocker or Windows Hello keys from VirtualBox's TPM are not carried over. ");
        if (!strcmp(v, "v1_2")) snprintf(o->warn + strlen(o->warn), sizeof o->warn - strlen(o->warn), "TPM 1.2 not imported (vslop has TPM 2.0). ");
    } else if (!strcmp(el, "Controller") && !strcmp(parent, "Controllers")) {
        o->usb = 1;
    } else if (!strcmp(el, "Adapter") && (v = vbox_attr(a, na, "enabled")) && !strcmp(v, "true")) {
        o->nic = 1;
    } else if ((!strcmp(el, "HardDisk") && (!strcmp(parent, "HardDisks") || !strcmp(parent, "HardDisk"))) ||
               (!strcmp(el, "Image") && !strcmp(parent, "DVDImages"))) {
        const char *u = vbox_attr(a, na, "uuid"), *l = vbox_attr(a, na, "location");
        if (!u || !l) return 1;
        if (c->nmedia >= VBOX_MAX_MEDIA) { snprintf(err, errn, "too many media"); return 0; }
        VboxMedium *m = &c->media[c->nmedia];
        if (!mgr_copy(m->uuid, sizeof m->uuid, u) || !mgr_join(c->dir, l, m->loc, sizeof m->loc)) { snprintf(err, errn, "a medium's uuid or location is too long"); return 0; }
        m->dvd = el[0] == 'I';
        m->diff = !strcmp(parent, "HardDisk");
        if (m->diff && c->depth && c->medium_stack[c->depth - 1] >= 0) c->media[c->medium_stack[c->depth - 1]].children++;
        c->last_medium = c->nmedia++;
    } else if (!strcmp(el, "AttachedDevice")) {
        snprintf(c->cur_attach, sizeof c->cur_attach, "%.15s", (v = vbox_attr(a, na, "type")) ? v : "");
    } else if (!strcmp(el, "Image") && !strcmp(parent, "AttachedDevice") && (v = vbox_attr(a, na, "uuid"))) {
        if (!strcmp(c->cur_attach, "HardDisk") && c->nhd < VBOX_MAX_MEDIA) snprintf(c->attached_hd[c->nhd++], 48, "%.47s", v);
        if (!strcmp(c->cur_attach, "DVD") && c->ndvd < VBOX_MAX_MEDIA) snprintf(c->attached_dvd[c->ndvd++], 48, "%.47s", v);
    }
    return 1;
}

/* A .vbox file (n bytes) from folder dir into out. 1 = ok, else err. */
static int mgr_vbox_parse(const char *buf, size_t n, const char *dir, MgrVbox *out, char *err, size_t errn)
{
    static VboxCtx cx;   /* large; the manager is single-threaded here */
    static VboxAttr attrs[VBOX_MAX_ATTRS];
    VboxCtx *c = &cx;
    memset(c, 0, sizeof *c);
    memset(out, 0, sizeof *out);
    out->cpus = 1;
    c->out = out;
    c->dir = dir;
    if (n > VBOX_MAX_FILE) { snprintf(err, errn, "larger than %u MB", VBOX_MAX_FILE >> 20); return 0; }
    const char *p = buf, *end = buf + n;
    if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) break;
        p = lt + 1;
        if (p < end && *p == '?') {
            const char *q = p;
            while (q + 1 < end && !(q[0] == '?' && q[1] == '>')) q++;
            if (q + 1 >= end) { snprintf(err, errn, "unterminated <?"); return 0; }
            p = q + 2; continue;
        }
        if (end - p >= 3 && !memcmp(p, "!--", 3)) {
            const char *q = p + 3;
            while (q + 2 < end && memcmp(q, "-->", 3)) q++;
            if (q + 2 >= end) { snprintf(err, errn, "unterminated comment"); return 0; }
            p = q + 3; continue;
        }
        if (end - p >= 8 && !memcmp(p, "![CDATA[", 8)) {
            const char *q = p + 8;
            while (q + 2 < end && memcmp(q, "]]>", 3)) q++;
            if (q + 2 >= end) { snprintf(err, errn, "unterminated CDATA"); return 0; }
            p = q + 3; continue;
        }
        if (p < end && *p == '!') { snprintf(err, errn, "DOCTYPE and entity declarations are not accepted"); return 0; }
        int closing = p < end && *p == '/';
        if (closing) p++;
        char el[32]; size_t k = 0;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == ':' || *p == '-' || *p == '.')) {
            if (k + 1 >= sizeof el) { snprintf(err, errn, "element name too long"); return 0; }
            el[k++] = *p++;
        }
        el[k] = 0;
        if (!k) { snprintf(err, errn, "not XML: '<' without a name"); return 0; }
        if (closing) {
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end || *p != '>') { snprintf(err, errn, "bad end tag </%s", el); return 0; }
            p++;
            if (!c->depth || strcmp(c->stack[c->depth - 1], el)) { snprintf(err, errn, "</%s> does not match", el); return 0; }
            c->depth--;
            if (!strcmp(el, "AttachedDevice")) c->cur_attach[0] = 0;
            continue;
        }
        int na = 0, selfclose = 0;
        for (;;) {
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end) { snprintf(err, errn, "unterminated <%s", el); return 0; }
            if (*p == '>') { p++; break; }
            if (*p == '/' && p + 1 < end && p[1] == '>') { p += 2; selfclose = 1; break; }
            char an[32]; size_t al = 0;
            while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == ':' || *p == '-' || *p == '.')) {
                if (al + 1 >= sizeof an) { snprintf(err, errn, "attribute name too long in <%s>", el); return 0; }
                an[al++] = *p++;
            }
            an[al] = 0;
            while (p < end && isspace((unsigned char)*p)) p++;
            if (!al || p >= end || *p != '=') { snprintf(err, errn, "bad attribute in <%s>", el); return 0; }
            p++;
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end || (*p != '"' && *p != '\'')) { snprintf(err, errn, "unquoted attribute in <%s>", el); return 0; }
            char qc = *p++;
            const char *vs = p, *ve = memchr(p, qc, (size_t)(end - p));
            if (!ve) { snprintf(err, errn, "unterminated attribute in <%s>", el); return 0; }
            if (ve - vs > VBOX_MAX_ATTR || memchr(vs, '<', (size_t)(ve - vs))) { snprintf(err, errn, "attribute %s of <%s> too long or holds '<'", an, el); return 0; }
            if (na >= VBOX_MAX_ATTRS) { snprintf(err, errn, "too many attributes in <%s>", el); return 0; }
            memcpy(attrs[na].name, an, al + 1);
            if (!vbox_unescape(vs, ve, attrs[na].val, sizeof attrs[na].val)) { snprintf(err, errn, "attribute %s of <%s>: bad character or entity", an, el); return 0; }
            na++;
            p = ve + 1;
        }
        c->last_medium = -1;
        if (!vbox_element(c, el, attrs, na, err, errn)) return 0;
        if (!selfclose) {
            if (c->depth >= VBOX_MAX_DEPTH) { snprintf(err, errn, "nested too deeply"); return 0; }
            memcpy(c->stack[c->depth], el, k + 1);
            c->medium_stack[c->depth] = !strcmp(el, "HardDisk") ? c->last_medium : -1;
            c->depth++;
        }
    }
    if (c->depth) { snprintf(err, errn, "<%s> is not closed", c->stack[c->depth - 1]); return 0; }
    if (!c->machines) { snprintf(err, errn, "not a VirtualBox machine file (no <Machine>)"); return 0; }
    /* the first hard disk attached, the first DVD with an image */
    if (c->nhd) {
        int found = 0;
        for (int i = 0; i < c->nmedia; i++) {
            VboxMedium *m = &c->media[i];
            if (m->dvd || !vbox_uuid_eq(m->uuid, c->attached_hd[0])) continue;
            found = 1;
            if (m->diff || m->children) out->use_vbox = 1;   /* snapshots: vslop follows the chain */
            else snprintf(out->hda, sizeof out->hda, "%s", m->loc);
            break;
        }
        if (!found) out->use_vbox = 1;   /* in VirtualBox's global registry (linked clones, older VMs): vslop reads it */
        if (out->use_vbox)
            snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn),
                     "The disk has snapshots or is registered in VirtualBox's own list: the VM uses its .vbox file, and vslop "
                     "runs its current state, writing only into the newest snapshot file. ");
        if (c->nhd > 1) snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn), "Only the first of %d disks was imported. ", c->nhd);
    }
    for (int j = 0; j < c->ndvd && !out->cdrom[0]; j++)
        for (int i = 0; i < c->nmedia; i++)
            if (c->media[i].dvd && vbox_uuid_eq(c->media[i].uuid, c->attached_dvd[j])) { snprintf(out->cdrom, sizeof out->cdrom, "%s", c->media[i].loc); break; }
    return 1;
}

/* An imported VirtualBox machine as a VM: its disks in place. */
static void mgr_vbox_to_vm(const MgrVbox *b, const char *ovmf, MgrVm *vm)
{
    memset(vm, 0, sizeof *vm);
    vm->nested = 1;
    snprintf(vm->name, sizeof vm->name, "%s", b->name);
    snprintf(vm->os, sizeof vm->os, "%s", b->tpm ? "windows11" : b->efi ? "linux" : "other");
    vm->ram_mb = b->ram_mb;
    vm->cpus = b->cpus;
    if (b->efi) snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
    snprintf(vm->hda, sizeof vm->hda, "%s", b->hda);
    snprintf(vm->cdrom, sizeof vm->cdrom, "%s", b->cdrom);
    if (b->nic) snprintf(vm->net, sizeof vm->net, "user");
    vm->usb = b->usb;
    if (b->tpm) snprintf(vm->tpm, sizeof vm->tpm, "tpm.state");
    if (b->tpm) mgr_other_set(vm, "rtc", "local");   /* Windows: the hardware clock in local time */
    snprintf(vm->note, sizeof vm->note,
             "# Imported from VirtualBox. Its disk is used in place: never run this VM\n"
             "# in VirtualBox and in vslop at the same time.\n");
}

#endif /* MANAGER_CORE_H */
