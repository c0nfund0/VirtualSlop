/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmlib.h - "vslop list|show|start|stop|open|snapshot|set|clone|import|export ...": vslop-manager's
 * VM library from the command line, as VBoxManage does it for VirtualBox
 * (docs/USAGE.md "vslop commands").
 *
 * A bare word as vslop's first argument is one of these commands; every
 * VM option still starts with a dash. A command runs before any VM is
 * made: main() calls vmlib_main() first, so nothing here touches a
 * partition, a device or the process sandbox (the started VM is another
 * vslop process, which applies its own sandbox as every run does).
 *
 * What it shares with vslop-manager.exe, so that a VM started here is one
 * the manager sees and controls, and the other way round:
 *   - the library: the manager's settings file (its "library" line,
 *     read with manager_core.h's parser), --library DIR or VSLOP_LIBRARY
 *     first, else the manager's default (%USERPROFILE%\vslop VMs; on Linux
 *     ~/vslop VMs);
 *   - each VM folder's vm.cfg and manager.cfg, read with the manager's code
 *     (mgr_vm_parse, mgr_vmside_parse: untrusted input, bounded);
 *   - the command line: mgr_run_args() (EXE -config vm.cfg -attach ID
 *     -control pipe:ID [extra options]), so the manager's Open screen, Shut
 *     down and Reset work on it; the Linux build has no -attach and leaves
 *     that pair out;
 *   - running.pid in the VM folder ("PID START"), which the manager reads
 *     to find VMs it did not start, and console.log;
 *   - vm.cfg's usb-device lines: their bus IDs found at start, as the
 *     manager does (mgr_usb_resolve(), through usb_list below);
 *   - the one-VM-per-disk check (mgr_disk_in_use) against every running VM
 *     of the library;
 *   - Shut down = the control pipe's "shutdown 120" (else the attach
 *     pipe's power button), Stop = "poweroff" (else the process ends).
 *
 * Everything that calls the operating system is in the VmlibHost the
 * platform passes (src/vmlib_win.h, src/vmlib_posix.h), so
 * tests/test_vmlib.c runs the commands against a scratch library.
 */
#ifndef VSLOP_CTL_VMLIB_H
#define VSLOP_CTL_VMLIB_H
#include <stddef.h>
#include "disk/disk_copy.h"
#include "disk/ova.h"
#include "disk/ova_export.h"

struct MgrUsbHost;   /* src/manager_usb.h */
typedef struct VmlibHost {
    int has_attach;          /* -attach exists (Windows): start passes it, open uses it */
    const char *exe;         /* vslop itself, a full path: what start runs */
    const char *platform;    /* "Windows", "Linux": for messages */
    /* the manager's settings file; the library when nothing names one */
    void (*settings_file)(char *out, size_t n);
    void (*default_library)(char *out, size_t n);
    /* a whole file of at most max bytes, malloc'ed and NUL-terminated
     * (*n bytes); NULL when missing, unreadable or larger */
    char *(*read_file)(const char *path, size_t max, size_t *n);
    int (*is_dir)(const char *path);
    int (*is_file)(const char *path);
    /* path made absolute and normalised (the current folder for a relative
     * one); 1 = ok */
    int (*full_path)(const char *path, char *out, size_t n);
    /* fn(ctx, name) for each folder in dir (not "." or ".."); 0 = dir
     * cannot be read */
    int (*list_dirs)(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx);
    /* 1 = the vslop running.pid in vmdir names is running (*pid) */
    int (*running)(const char *vmdir, long *pid);
    /* start args[0..n) (args[0] the program) in vmdir, detached: input
     * from nowhere, output into console.log (the last one kept as
     * console.old.log), VSLOP_DEBUG = debug (removed when ""), running.pid
     * written. 1 = started (*pid); 0 = err says why */
    int (*spawn)(const char *vmdir, const char *const *args, int n, const char *debug, long *pid, char *err, size_t errn);
    /* one command on the VM's control pipe (-control pipe:ID): 1 = OK
     * (the answer after "OK " in reply), 0 = refused or failed (err),
     * -1 = there is no such pipe */
    int (*ctl)(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn);
    /* (how long ctl() waits for the answer: VMLIB_CTL_WAIT_MS(cmd)) */
    /* the ACPI power button through the attach pipe; NULL where there is none */
    int (*power_button)(const char *id, char *err, size_t errn);
    /* end the VM's process now (pid as running() gave it) */
    int (*kill)(const char *vmdir, long pid);
    /* the VM's Windows service (name "vslop-ID"); NULL without services.
     * op 0: its state - -1 none, 0 stopped, 1 running, 2 starting,
     * 3 stopping; op 1 start, op 2 stop: 1 = done, 0 = err */
    int (*service)(const char *svc, int op, char *err, size_t errn);
    /* the screen of a VM started with -attach ID in a window; returns when
     * it is closed. NULL where there is no viewer. 1 = shown, 0 = err */
    int (*open_screen)(const char *id, const char *title, char *err, size_t errn);
    /* vslop -snapshot's code (dsnap_main(): argv[0] the VM folder) */
    int (*snapshot)(int argc, char **argv);
    void (*sleep_ms)(int ms);
    /* the host's USB devices a USB/IP server on 127.0.0.1:port shares,
     * for vm.cfg's usb-device lines (manager_usb.h) and "vslop usb":
     * Windows "usbipd state", Linux the server's device list. Count, or -1
     * and why, or -2: usbipd-win is not installed. NULL: usb-device lines
     * are left out */
    int (*usb_list)(int port, struct MgrUsbHost *out, int max, char *err, size_t errn);
    /* vslop set: vslop's own check of the options argv[1..argc)
     * (opts_check_words(), core/options.h): 1 = taken, else 0 and why.
     * NULL: only the manager's checks */
    int (*check_opt)(int argc, char **argv, char *why, size_t whyn);
    /* vslop set: vm.cfg replaced by these n bytes through host_save_file()
     * (core/base.h: a new file, renamed over it). 1 = ok. NULL: set is
     * refused */
    int (*save_file)(const char *path, const void *p, size_t n);
    /* vslop clone: the plan's files (dcopy_clone(), disk/disk_copy.h);
     * random bytes for the new SMBIOS UUID. NULL: clone is refused */
    int (*clone)(const DcPlan *p, char *err, size_t errn);
    int (*random)(void *p, size_t n);
    /* vslop clone --linked: dcopy_linked_image() (disk/disk_copy.h). NULL:
     * --linked is refused */
    int (*linked_image)(const char *src_dir, const char *snap, const char *disk, char *out, size_t n, char *err, size_t errn);
    /* vslop import: an appliance read (ova_read(), disk/ova.h) and made
     * into a VM folder (ova_import()). NULL: import is refused */
    int (*ova_read)(const char *path, OvfVm *vm, uint8_t hash[32], char *info, size_t infon, char *err, size_t errn);
    int (*ova_import)(const OvaPlan *p, char *err, size_t errn);
    /* vslop export: a VM written as an appliance (ova_export(),
     * disk/ova_export.h). NULL: export is refused */
    int (*ova_export)(OvaExport *x, char *err, size_t errn);
    /* No usb_share hook (option B, 2026-12-20): vslop never binds (shares) a
     * device itself - that needs administrator rights and is done from
     * vslop-manager, which is not sandboxed, or by hand (usbipd bind). */
} VmlibHost;

/* ms the answer to cmd may take: a snapshot or save state writes or reads
 * the guest's RAM (gigabytes) and switches its disks; a USB import waits
 * for the USB/IP server (the manager's Attach now waits as long) */
#define VMLIB_CTL_WAIT_MS(cmd) (!strncmp((cmd), "snapshot ", 9) || !strcmp((cmd), "savestate") ? 900000 : !strncmp((cmd), "usb ", 4) ? 15000 : 5000)

/* 1 = word is one of the commands (list, show, start, stop, open,
 * snapshot, set, clone, import, export, usb, help) */
int vmlib_is_command(const char *word);
/* args[0..n) as one Windows command line (each quoted so that
 * CommandLineToArgvW gives it back: the manager's mgr_cmdline()). 1 = ok */
int vmlib_cmdline(const char *const *args, int n, char *out, size_t outn);
/* The library VM whose disk snapshots froze disk (a path as given to
 * -hda or -drive): frozen_in(VM folder, disk's full path) is asked for each
 * VM of the library (disk_snap.h dsnap_frozen_in()). 1 = found, its name
 * (vm.cfg's, else the folder's; untrusted text) in vm; 0 = none, or no
 * library to look in. */
int vmlib_disk_owner(const VmlibHost *h, const char *disk, int (*frozen_in)(const char *folder, const char *path),
                     char *vm, size_t vmn);
/* argv[1] is a word that does not start with '-': the command. Exit
 * status (an unknown word: 1 and a hint). */
int vmlib_main(int argc, char **argv, const VmlibHost *h);

/* A running VM without a control pipe (started by an older vslop): what
 * vslop snapshot NAME take|restore says, as the manager's Snapshots window
 * does (SN_OLD_VSLOP in src/manager_snap_win.h). %s: take or restore. */
#define VMLIB_OLD_VSLOP "This VM was started by an older vslop: power it off and start it again from the manager to %s live snapshots"

#endif /* VSLOP_CTL_VMLIB_H */
