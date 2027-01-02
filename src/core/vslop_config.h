/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vslop_config.h - "-config FILE": a VM's settings in a text file.
 *
 * One option per line, in the command line's own words without the dash:
 *
 *     # Windows 11
 *     m      = 8192
 *     smp    = 2
 *     bios   = C:\vslop\OVMF.fd
 *     hda    = win11.img            relative: to this file's folder
 *     cdrom  = D:\iso\Win11 23H2.iso
 *     tpm    = win11.tpm
 *     usb
 *     net    = user
 *
 * A line is "key = value", "key value", or a bare "key" for a switch; a key
 * may keep its dash ("-usb", "--usb"). "#" starts a comment, but only at the
 * start of a line, so values (paths) may hold "#", spaces and any UTF-8.
 * A value in double quotes keeps leading and trailing spaces; there are no
 * escapes. A switch may say "= on" / "= off" (also yes/no, true/false, 1/0);
 * for nested, agent, rng, gpu3d and x2apic "= off" is "-nested off" / "-agent off" / ...
 * "tpm = none" is -tpm none (no TPM), not a file. "hyperv" alone is
 * "hyperv = on" (-hyperv's value is optional).
 * "name" and "os" describe the VM for the manager and are ignored here.
 *
 * Format 2 (docs/VM_FORMAT.md, 2026-12-19) adds, for one VM folder with
 * one file: "format = 2" (a higher number is refused: a newer vslop wrote
 * it), "note" and "icon" (ignored here, like name/os), repeatable "disk"
 * lines (-drive: FILE[,bus=..][,media=..][,ro], or file=FILE after the
 * options; FILE relative to the folder) and repeatable "net" lines (the
 * first -net, each further one -nic). Format 1 files read as before.
 *
 * cfg_expand_argv() replaces "-config FILE" in argv with the options the file
 * holds, so the ordinary parser (opts_parse(), core/options.h) reads them and nothing is parsed twice;
 * options after -config on the command line win over the file's (the parser
 * takes the last value). Paths that are not absolute are made relative to
 * the file's folder.
 *
 * The file is untrusted input: at most CFG_MAX_FILE bytes, CFG_MAX_LINE per
 * line, CFG_MAX_ITEMS options, valid UTF-8 with no control characters, and
 * only the keys in cfg_opts[] - each one an option the command line already
 * has, so a config can do nothing a command line could not. -config itself
 * and -create are not keys: no recursion, no file creation.
 *
 * Windows: vslop.exe's manifest sets the process code page to UTF-8, so the
 * UTF-8 paths read here reach CreateFileA() as they are.
 *
 * Included by src/vslop.c and src/vslop_kvm.c (and the manager, for the
 * lexer); tests/test_config.c tests it.
 */
#ifndef VSLOP_CORE_VSLOP_CONFIG_H
#define VSLOP_CORE_VSLOP_CONFIG_H
#include "core/base.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CFG_MAX_FILE  65536
#define CFG_MAX_LINE  4096
#define CFG_MAX_ITEMS 256
#define CFG_MAX_KEY   31

/* CFG_ONOFF: a switch with an explicit off (agent: on by default; nested:
 * off by default, "nested = off" kept for older files): "key" or
 * "key = on" is -key, "key = off" is "-key off".
 * CFG_AUDIO: "audio" alone (or = on) is the switch -audio, "audio = off"
 * leaves it out, any other value is -audio's sink (wav:FILE: FILE is a path).
 * CFG_GONE: a key older files may still have, for an option that no longer
 * exists; read and ignored with a one-line note on stderr, so the VM still
 * starts ("sandbox": the process sandbox is always on since 2026-12-19). */
/* Format 2 (docs/VM_FORMAT.md): CFG_FORMAT "format = N" (N above
 * CFG_FORMAT_MAX: refused, the file needs a newer vslop); CFG_DRIVE "disk"
 * lines become -drive with the file made relative to the folder; CFG_NET
 * "net" lines: the first is -net, each further one -nic (one card each). */
enum { CFG_FLAG, CFG_VALUE, CFG_PATH, CFG_SHARE, CFG_INFO, CFG_AUDIO, CFG_GONE, CFG_ONOFF, CFG_FORMAT, CFG_DRIVE, CFG_NET };
#define CFG_FORMAT_MAX 2
typedef struct { const char *key; int kind; } CfgOpt;
static const CfgOpt cfg_opts[] = {
    { "m", CFG_VALUE },      { "smp", CFG_VALUE },    { "bios", CFG_PATH },    { "bios-vars", CFG_PATH },  { "bios-vars-from", CFG_PATH },
    { "kernel", CFG_PATH },  { "initrd", CFG_PATH },  { "append", CFG_VALUE },
    { "hda", CFG_PATH },     { "fda", CFG_PATH },     { "cdrom", CFG_PATH },
    { "cd-drive", CFG_ONOFF },   /* since 0.7: on by default, "cd-drive = off" */
    { "boot", CFG_VALUE },   { "tpm", CFG_PATH },     { "tpm-protect", CFG_VALUE },   /* since 0.6.5 */
    { "net", CFG_NET },       { "nic", CFG_VALUE },
    { "kbd", CFG_VALUE },    { "rtc", CFG_VALUE },    { "vga", CFG_VALUE },    { "uuid", CFG_VALUE },
    { "gpu3d", CFG_ONOFF },  { "monitors", CFG_VALUE },   /* since 0.7 */
    { "engine", CFG_VALUE }, { "gpu", CFG_VALUE },   /* since 0.7: -engine hcs, -gpu partition */
    { "guest-os", CFG_VALUE }, { "secure-boot", CFG_VALUE },   /* since 0.7 (-engine hcs) */
    { "guest-state", CFG_PATH }, { "hcs-mac", CFG_VALUE },   /* since 0.7 */
    { "control", CFG_VALUE },{ "serial", CFG_VALUE },
    { "accel", CFG_VALUE },  { "display", CFG_VALUE },{ "close", CFG_VALUE },   { "menu", CFG_VALUE },   { "share", CFG_SHARE },
    { "host-key", CFG_VALUE },   /* since 0.4.3 */
    { "usb", CFG_FLAG },     { "nested", CFG_ONOFF }, { "hyperv", CFG_VALUE }, { "ahci", CFG_FLAG },
    { "ide", CFG_FLAG },     { "noapic", CFG_FLAG },  { "nofast", CFG_FLAG },
    { "x2apic", CFG_ONOFF },  /* since 0.6.1: on by default, "x2apic = off" */
    { "gditext", CFG_FLAG }, { "guest-tools", CFG_ONOFF },   /* vslop's own disc; before 0.7.0 a path (read as on) */
    { "werror", CFG_VALUE }, { "disk-reserve", CFG_VALUE }, { "on-crash", CFG_VALUE }, { "hd-bus", CFG_VALUE }, { "sandbox", CFG_GONE },
    { "agent", CFG_ONOFF },  { "rng", CFG_ONOFF },  { "noagent", CFG_FLAG }, { "agent-dir", CFG_PATH },
    { "agent-clip", CFG_VALUE }, { "agent-files", CFG_VALUE },
    { "virtio-input", CFG_FLAG }, { "virtio-blk-empty", CFG_FLAG }, { "profile", CFG_VALUE },
    { "audio", CFG_AUDIO },  { "capture-dir", CFG_PATH }, { "mem-pages", CFG_VALUE },
    { "mic", CFG_VALUE },    /* since 0.7: "mic = on" (off by default) */
    { "mem-max", CFG_VALUE }, { "mem-now", CFG_VALUE },   /* since 0.7 */
    { "priority", CFG_VALUE }, { "cpu-limit", CFG_VALUE },   /* since 0.6.4 */
    { "max-cpus", CFG_VALUE },   /* since 0.7: the CPU count changes while the VM runs */
    { "snapdir", CFG_PATH }, { "vnc", CFG_VALUE },  { "usbdev", CFG_VALUE },
    { "name", CFG_INFO },    { "os", CFG_INFO },
    /* format 2 */
    { "format", CFG_FORMAT },{ "disk", CFG_DRIVE },   { "drive", CFG_DRIVE },
    { "note", CFG_INFO },    { "icon", CFG_INFO },
    { "usb-device", CFG_INFO },   /* vslop-manager and "vslop start" find its bus ID; -config alone leaves it out */
};
const CfgOpt *cfg_find_opt(const char *key);
#ifdef _WIN32
extern int cfg_win_paths;
#else
extern int cfg_win_paths;
#endif
size_t cfg_utf8_len(const unsigned char *s, size_t n);

/* Called for each option line: key (lower case, no dash) and value (NULL
 * when the line has none). Return 0 with err set to stop. */
typedef int (*cfg_item_fn)(void *ctx, int line, const char *key, const char *val, char *err, size_t errn);
int cfg_lex(char *buf, size_t n, cfg_item_fn fn, void *ctx, char *err, size_t errn);
/* The same with other limits (snapshots.cfg, src/disk/disk_snap.h). */
int cfg_lex_lim(char *buf, size_t n, size_t max_file, int max_items, cfg_item_fn fn, void *ctx, char *err, size_t errn);
int cfg_is_abs(const char *p);
/* 1 = path (n bytes) names a file inside the config's folder: relative,
 * no ':' and no ".." part (vm.cfg's files vslop writes: audio = wav:) */
int cfg_path_inside(const char *path, size_t n);
/* 1 = path is one of those files as -config FILE made it (its folder and
 * the name): capture=, dns-log=, dns-hosts=, audio = wav:. *dirlen (may be
 * NULL): the bytes of path that are the VM's folder, 0 = the working
 * folder. cfg_path_inside() read the text only; whoever opens such a file
 * opens it from the VM folder's handle and refuses a folder link that
 * leads out (SEC-015: host_capture_create(), host_confined_read()). */
int cfg_confined(const char *path, size_t *dirlen);
char **cfg_parse(const char *path, char *buf, size_t n, int *count, char *err, size_t errn);
int cfg_expand_argv(int *argc, char ***argv, char *err, size_t errn);
/* The file -config named (as given), NULL without one: screenshots go
 * next to it (core/capture.h). */
extern const char *cfg_file;
/* vm.cfg's disk lines, kept current by `disk attach|detach` (0.6,
 * ctl/control.c). cfg_disk_line(): the line number (from 1) of the first
 * disk/drive line of txt (n bytes, the file at path) whose file resolves
 * as -config would to exactly `file`; 0 = none (or the text does not
 * parse). cfg_disk_edit(): txt without line drop_line (0: none) and, when
 * add is not NULL, with a "disk = ADD" line at its end, into out (cap
 * bytes): its length, 0 = does not fit. */
int cfg_disk_line(const char *path, const char *txt, size_t n, const char *file);
/* cfg_key_edit(): txt with "key = val" in the place of the key's first line
 * (at the end without one), its other lines gone, the rest as it was;
 * val NULL: without the key. 1 = done, *outn bytes in out; 0 = txt is not a readable vm.cfg, or
 * out is too small. */
int cfg_key_edit(const char *txt, size_t n, const char *key, const char *val, char *out, size_t cap, size_t *outn);
size_t cfg_disk_edit(const char *txt, size_t n, int drop_line, const char *add, char *out, size_t cap);

#endif /* VSLOP_CORE_VSLOP_CONFIG_H */
