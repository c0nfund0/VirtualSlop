/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hcs_ctl.h - the control port's commands while -engine hcs runs the VM
 * (docs/HCS_ENGINE.md, core/hcs_doc.h). control.c keeps the listeners,
 * the tokens and the session rule; with ctl_engine_cmd set to
 * hcs_ctl_command() every command line comes here instead of to the
 * machine's commands, which would touch a machine that does not exist.
 *
 *   help, version, quit     as always (docs/CONTROL_API.md)
 *   stat                    the engine's state: running, the guest's
 *                           shutdown asked, the GPU partition, the disk
 *   shutdown [SECONDS]      ask the guest to shut down through its
 *                           shutdown integration service; with SECONDS
 *                           (1-3600), switch it off after that long
 *                           unless it is down first
 *   poweroff                switch the VM off at once (as pulling the plug)
 *   pause, resume           Hyper-V's pause and resume (as the window's
 *                           Machine > Pause); idempotent: "paused" or
 *                           "resumed" / "was not paused"
 *   window                  bring the VM's window to the front (the
 *                           manager's View); ERR with why when it has none
 *   mic [on|off]            the microphone's switch (a Windows guest's
 *                           sound, src/host/hcs_audio_win.c); as natively
 *   agent, clipboard, drop  control.c's own, when the guest agent runs on
 *                           its Hyper-V socket (ctl_engine_agent); else as below
 * Every other command of the protocol answers "ERR <command> is not
 * available with -engine hcs"; anything else "ERR unknown command".
 *
 * The client is a network peer (or a local user): the line is bounded by
 * control.c (CTL_LINE_MAX), numbers are parsed strictly with their range,
 * and no text from the line is echoed back except the command word when
 * it is one of the known names.
 */
#ifndef VSLOP_CTL_HCS_CTL_H
#define VSLOP_CTL_HCS_CTL_H
#include <stddef.h>

/* What the engine does for the commands (src/host/hcs_win.c sets them
 * before ctl_start()). Called on the control port's server thread. */
typedef struct {
    void *ctx;
    int (*shutdown)(void *ctx, unsigned seconds);   /* 1 = asked; seconds 0 = no deadline */
    void (*poweroff)(void *ctx);
    void (*stat)(void *ctx, char *out, size_t n);   /* lines ending in '\n'; the first "paused P, engine hcs" */
    /* pause (on 1) or resume: idempotent; *was = paused before; 1 = done,
     * 0 = msg says why not */
    int (*pause)(void *ctx, int on, int *was, char *msg, size_t n);
    /* the VM's window to the front: 1 = done, 0 = msg says why not (no window) */
    int (*window)(void *ctx, char *msg, size_t n);
    /* the microphone: on 1 or 0 sets it, -1 asks; returns the switch, -1 = the VM has no sound */
    int (*mic)(void *ctx, int on);
} HcsCtlOps;
extern HcsCtlOps hcs_ctl_ops;

/* ctl_engine_cmd's signature (control.h): CTL_ENG_* and the reply text */
int hcs_ctl_command(const char *line, char *out, size_t outn);

#endif /* VSLOP_CTL_HCS_CTL_H */
