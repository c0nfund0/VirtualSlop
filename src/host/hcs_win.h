/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hcs_win.h - "-engine hcs" on Windows (docs/HCS_ENGINE.md): the VM is
 * created and run by the Host Compute Service (computecore.dll, loaded at
 * run time), shown by Windows' own RDP control on the VM worker's
 * basic-session pipe, and given a GPU partition with -gpu partition.
 * The portable decisions (options, disk, documents) are core/hcs_doc.h;
 * the control port's commands ctl/hcs_ctl.h.
 *
 *   hcs_win.c       hcs_run(): checks, the disk's VHD, the compute system's
 *                   life, the control port, the window or the console
 *   hcs_view_win.c  hcs_view_run(): the window and its RDP control
 *   hcs_cert_win.c  the basic session's TLS certificate (-hcs-cert)
 *
 * Moved from research/gpup-hcs (51d33ef, f6333d2): tools/gpup-hcs/
 * gpup_hcs_probe.c (windows mode), gpup_hcs_view.c and vmms_cert.c, which
 * ran on the owner's host (docs/GPUP_PLAN.md 5.8-5.14, run 8).
 */
#ifndef VSLOP_HOST_HCS_WIN_H
#define VSLOP_HOST_HCS_WIN_H
#include <stdint.h>
#include <windows.h>

typedef struct {
    const char *cfg;                /* -config's file, or NULL */
    const char *name;               /* the VM's name for the title (UTF-8; ui_vm_name()) */
    const char *disk;               /* the one hard disk, as vm.cfg / -hda names it */
    uint32_t memory_mb;
    int cpus;
    int gpu;                        /* GPU_NONE or GPU_PARTITION (core/hcs_doc.h) */
    int headless;                   /* -display none: no window; Ctrl-C asks the guest to shut down */
} HcsRun;
/* The whole run; returns vslop's exit code (0: the VM went off). Problems
 * before the VM starts end in die() with what to do. */
int hcs_run(const HcsRun *r);

/* ---- hcs_cert_win.c: the VM worker serves the basic session as RDP
 * over TLS with a certificate in LocalMachine\My that carries the
 * extension 1.3.6.1.4.1.311.62.1.1.1 and whose key the virtual machines
 * group (S-1-5-83-0) may read. Hyper-V's management service makes one; a
 * host that runs VMs only through HCS may have none, and then every
 * connection ends at once (disconnect reason 4). */
int hcs_cert_usable(int quiet);     /* certificates found that are valid and have their key; -1 = store unreadable */
int hcs_cert_command(const char *what);   /* -hcs-cert check|create|remove: the exit code */

/* ---- hcs_view_win.c */
typedef struct {
    const wchar_t *pipe;            /* \\.\pipe\NAME.BasicSession */
    const wchar_t *title;
    int width, height;              /* the VM's mode: the window's first size */
    HANDLE ended;                   /* signalled when the VM is off: the window closes */
    /* the window's close button: 1 = close the window now (the VM is
     * being switched off), 0 = keep it (a shutdown was asked; it closes
     * with `ended`) */
    int (*on_close)(void *ctx, HWND owner);
    void *ctx;
} HcsView;
/* Runs the window's message loop on this thread until it closes. 0 =
 * closed; else the window or the RDP control could not be made (the
 * reason was printed). */
int hcs_view_run(const HcsView *v);

#endif /* VSLOP_HOST_HCS_WIN_H */
