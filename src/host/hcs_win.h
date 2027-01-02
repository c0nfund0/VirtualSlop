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
 *   hcs_view_win.c  hcs_view_run(): the window, its RDP control, vslop's
 *                   menus and host key (vmwin_win.h), the switch between
 *                   the boot view and the fast view
 *   hcs_fast_win.c  the fast view: the guest tools' capture over a Hyper-V
 *                   socket, presented with D3D11
 *   hcs_cert_win.c  the basic session's TLS certificate (-hcs-cert)
 *   hcs_audio_win.c  the guest's sound and microphone: another socket
 *                   (wasapi_out_win.c plays it)
 *   agent_hvsock_win.c  the guest agent's channel: a Hyper-V socket
 *
 * Moved from research/gpup-hcs (51d33ef, f6333d2): tools/gpup-hcs/
 * gpup_hcs_probe.c (windows mode), gpup_hcs_view.c and vmms_cert.c, which
 * ran on the owner's host (docs/GPUP_PLAN.md 5.8-5.14, run 8).
 */
#ifndef VSLOP_HOST_HCS_WIN_H
#define VSLOP_HOST_HCS_WIN_H
#include <stddef.h>
#include <stdint.h>
#include <windows.h>
#include "core/engine.h"

typedef struct {
    const char *cfg;                /* -config's file, or NULL */
    const char *name;               /* the VM's name for the title (UTF-8; ui_vm_name()) */
    const char *disk;               /* the one hard disk, as vm.cfg / -hda names it */
    uint32_t memory_mb;
    int cpus;
    int gpu;                        /* GPU_NONE or GPU_PARTITION (core/hcs_doc.h) */
    int headless;                   /* -display none: no window; Ctrl-C asks the guest to shut down */
    int guest_os;                   /* GUEST_OS_WINDOWS or GUEST_OS_LINUX (core/engine.h) */
    int secure_boot;                /* 1: the guest OS's Secure Boot template */
    const char *host_key;           /* -host-key's name, NULL = Right Ctrl */
    int menu;                       /* -menu: UI_MENU_AUTO or UI_MENU_ALWAYS */
    int tpm;                        /* 1: a virtual TPM (hcs_tpm_wanted()) */
    const char *guest_state;        /* -guest-state, NULL = <disk>.vmgs */
    int tpm_asked;                  /* ... asked for (-tpm / vm.cfg tpm), not the guest OS's default */
    int argc;                       /* the options (-net, -nic: hcs_net_plan()) */
    char **argv;
    const char *hcs_mac;            /* -hcs-mac, NULL = none */
    int profile_secure;             /* -profile secure (the build's default; argv's -profile wins) */
    const char *tools_iso;          /* -guest-tools FILE, NULL = none: a read-only disc on SCSI */
    const char *cdrom;              /* -cdrom FILE, NULL = none: likewise */
    const char *audio;              /* -audio's sink, NULL = no sound; "host" plays it, others: no sound here either (said) */
    int mic;                        /* 1: the microphone's switch is on at the start (-mic on) */
} HcsRun;
/* The whole run; returns vslop's exit code (0: the VM went off). Problems
 * before the VM starts end in die() with what to do. */
int hcs_run(const HcsRun *r);

/* ---- hcn_win.c: the VM's network adapter on Hyper-V's Default Switch.
 * An endpoint for the VM whose disk is seed (its name: hcs_endpoint_name()),
 * with mac ("00-15-5D-.."); an earlier run's endpoint of the same name is
 * deleted first. 1 = made, endpoint_id its id; 0 with why (the VM then
 * runs without a network). hcn_exit(): the endpoint deleted (any thread,
 * once; vslop_exit() calls it on every way out). */
int hcn_endpoint_make(const char *seed, const char *mac, char endpoint_id[40], char *why, size_t n);
void hcn_exit(void);
/* 1: this run's endpoint is on vslop's own network (no Default Switch) */
int hcn_endpoint_own(void);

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
    const GUID *vm;                 /* the VM's id: the fast view listens for it; NULL = no fast view */
    const EngineCaps *caps;         /* what the menus offer (core/engine.h) */
    const char *host_key;           /* -host-key's name, NULL = the default */
    int menu;                       /* UI_MENU_AUTO or UI_MENU_ALWAYS */
    /* the Machine menu: VMC_PAUSE (pause or resume), VMC_POWER_BUTTON,
     * VMC_POWEROFF (ui_vmwin.h); 1 = done, else msg says why not */
    int (*machine)(void *ctx, int cmd, char *msg, size_t n);
    int (*paused)(void *ctx);
    int agent;                      /* the guest agent listens (agent_hvsock_start()): Devices' files, the clipboard */
    int tools;                      /* the VM started with the guest tools disc (-guest-tools) */
} HcsView;
/* Runs the window's message loop on this thread until it closes. 0 =
 * closed; else the window or the RDP control could not be made (the
 * reason was printed). */
int hcs_view_run(const HcsView *v);
/* Any thread: the window to the front (restored if minimised; the
 * foreground needs the caller's AllowSetForegroundWindow, as the
 * manager's View gives). 1 = asked; 0 = no window is open. */
int hcs_view_front(void);
/* Any thread: the open window, or NULL (hcs_win.c's watchdog hides it
 * when its thread hangs after the VM ended) */
HWND hcs_view_hwnd(void);
/* The window was hidden, not taken down, as the VM ended: the RDP control
 * still lives, so the process ends without an orderly exit */
int hcs_view_left(void);

/* ---- hcs_fast_win.c: the fast view, a child window of the VM's window.
 * Posts msg to parent with wParam HCS_FAST_EV_* when its state changes.
 * key_filter sees the child's key messages first (1 = eaten: the host
 * key's). The window's thread only, except where said. */
enum { HCS_FAST_EV_CONNECTED = 1, HCS_FAST_EV_HELLO, HCS_FAST_EV_STATE, HCS_FAST_EV_MOUSE };
typedef struct {
    int conn_up;                    /* the guest's capture service is connected */
    int cap_up;                     /* ... and captures */
    int frames_seen;                /* ... and a first picture that is not black came */
    LONG frames_since_hello, hz;
    ULONGLONG hello_ms, down_since_ms;   /* GetTickCount64(): the last HELLO; when the capture went down */
    int mouse_captured;             /* relative mouse: the pointer is held in the window */
} HcsFastState;
HWND hcs_fast_create(HWND parent, const GUID *vm, UINT msg, int (*key_filter)(UINT, WPARAM, LPARAM));
void hcs_fast_destroy(void);
void hcs_fast_state(HcsFastState *s);           /* any thread */
void hcs_fast_show(int on);                     /* presenting (the fast view shows) or not */
int hcs_fast_view(int rdp);                     /* tell the guest: the boot view chosen by hand (1) or not */
int hcs_fast_action(unsigned what);             /* FV_ACTION: 1 Ctrl+Alt+Del, 2 lock, 3 the Windows key */
int hcs_fast_key(int sc, int ext, int up);      /* any thread */
int hcs_fast_text(const wchar_t *t, size_t n);  /* to type in the guest */
void hcs_fast_release_mouse(void);
uint32_t *hcs_fast_picture(int *w, int *h);     /* a copy of the guest's screen (free()), NULL = none yet */

/* ---- hcs_audio_win.c: the guest's sound on the host's default output and
 * the host's microphone to the guest, over the Hyper-V socket service port
 * HCS_PORT_SOUND bound to the VM. 1 = listening. mic_on: the microphone's
 * switch at the start. All but start and stop: any thread. */
int hcs_audio_start(const wchar_t *vm_id, int mic_on);
void hcs_audio_stop(void);                      /* the devices closed */
int hcs_audio_on(void);
int hcs_audio_mic(void);                        /* the switch */
void hcs_audio_mic_set(int on);                 /* returns at once; the device closes within a few ms */
void hcs_audio_stat(char *out, size_t n);       /* two lines for the control port's stat */

/* ---- agent_hvsock_win.c: the guest agent (ctl/agent.h) on the Hyper-V
 * socket service port HCS_PORT_AGENT, bound to the VM vm_id names (the
 * compute system's id, no braces). 1 = listening; 0 = -agent off, or the
 * socket could not be made (said why). Stop before the VM's id is gone. */
int agent_hvsock_start(const wchar_t *vm_id);
void agent_hvsock_stop(void);

/* ---- sign_hvsock_win.c: the module signing service (ctl/sign_svc.h) on
 * HCS_PORT_SIGN, bound to the VM, signing with key (kept, not closed). 1 =
 * listening. After stop, key may be closed unless sign_hvsock_running()
 * still says 1 (a connection did not end: the key stays open). */
struct SignKey;
int sign_hvsock_start(const wchar_t *vm_id, struct SignKey *key);
void sign_hvsock_stop(void);
int sign_hvsock_running(void);

#endif /* VSLOP_HOST_HCS_WIN_H */
