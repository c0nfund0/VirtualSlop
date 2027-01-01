/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hcs_ctl.c - see hcs_ctl.h. */
#include "ctl/hcs_ctl.h"
#include <stdio.h>
#include <string.h>
#include "ctl/control.h"   /* CTL_ENG_*, CTL_API */
#include "version.h"

HcsCtlOps hcs_ctl_ops;

static const char HCS_CTL_HELP[] =
    "commands with -engine hcs (Hyper-V runs this VM; docs/HCS_ENGINE.md):\n"
    "  help                 this list\n"
    "  version              vslop's version and the protocol's (api)\n"
    "  stat                 the engine's state\n"
    "  shutdown [SECONDS]   ask the guest to shut down (its shutdown service); with\n"
    "                       SECONDS (1-3600): switch it off then unless it is down first\n"
    "  poweroff             switch the VM off at once\n"
    "  pause, resume        stop the VM's CPUs, and go on (Hyper-V's pause)\n"
    "  window               bring the VM's window to the front\n"
    "  mic [on|off]         the microphone: whether the guest hears this computer's\n"
    "                       microphone while it records\n"
    "  agent [ip | shutdown | reboot | time-sync], clipboard [set TEXT], drop NAME\n"
    "                       the guest agent, as with the native engine (over its\n"
    "                       Hyper-V socket; not with -agent off)\n"
    "  quit                 end this session (the VM runs on)\n";

/* the protocol's other commands (control.c CTL_HELP): known, not here */
static const char *const hcs_ctl_machine_cmds[] = {
    "screen", "text", "screenshot", "record", "keys", "key", "mouse", "reset",
    "snapshot", "savestate", "regs", "read", "debug", "kbd", "resize", "agent", "clipboard", "drop",
    "usb", "cdrom", "disk", "capture", "dns", "gdb", NULL
};

/* the next space-separated word of *p: its start and length (0 = none) */
static const char *hcs_word(const char **p, size_t *n)
{
    const char *s = *p;
    while (*s == ' ' || *s == '\t') s++;
    const char *e = s;
    while (*e && *e != ' ' && *e != '\t') e++;
    *n = (size_t)(e - s);
    *p = e;
    return s;
}
static int hcs_is(const char *w, size_t n, const char *name) { return strlen(name) == n && !memcmp(w, name, n); }

int hcs_ctl_command(const char *line, char *out, size_t outn)
{
    const char *p = line;
    size_t n, an, xn;
    const char *w = hcs_word(&p, &n);
    const char *a = hcs_word(&p, &an);
    hcs_word(&p, &xn);
    if (hcs_is(w, n, "shutdown")) {
        unsigned sec = 0;
        if (xn) { snprintf(out, outn, "shutdown [SECONDS 1-3600]"); return CTL_ENG_ERR; }
        if (an && hcs_is(a, an, "button")) {
            snprintf(out, outn, "shutdown button: Hyper-V's machine has no power button here; "
                     "\"shutdown\" asks the guest's shutdown service");
            return CTL_ENG_ERR;
        }
        if (an) {
            if (an > 4 || a[0] == '0') { snprintf(out, outn, "shutdown [SECONDS 1-3600]"); return CTL_ENG_ERR; }
            for (size_t i = 0; i < an; i++) {
                if (a[i] < '0' || a[i] > '9') { snprintf(out, outn, "shutdown [SECONDS 1-3600]"); return CTL_ENG_ERR; }
                sec = sec * 10 + (unsigned)(a[i] - '0');
            }
            if (sec < 1 || sec > 3600) { snprintf(out, outn, "shutdown [SECONDS 1-3600]"); return CTL_ENG_ERR; }
        }
        if (!hcs_ctl_ops.shutdown || !hcs_ctl_ops.shutdown(hcs_ctl_ops.ctx, sec)) {
            snprintf(out, outn, "shutdown: the VM is not running");
            return CTL_ENG_ERR;
        }
        if (sec) snprintf(out, outn, "guest asked to shut down; switching off in %u s unless it is down first", sec);
        else snprintf(out, outn, "guest asked to shut down");
        return CTL_ENG_OK;
    }
    if (hcs_is(w, n, "window")) {
        if (an) { snprintf(out, outn, "window takes no arguments"); return CTL_ENG_ERR; }
        char why[200] = "";
        if (!hcs_ctl_ops.window || !hcs_ctl_ops.window(hcs_ctl_ops.ctx, why, sizeof why)) {
            snprintf(out, outn, "window: %s", why[0] ? why : "the VM has no window");
            return CTL_ENG_ERR;
        }
        snprintf(out, outn, "window shown");
        return CTL_ENG_OK;
    }
    if (hcs_is(w, n, "mic")) {
        if (xn || (an && !hcs_is(a, an, "on") && !hcs_is(a, an, "off"))) { snprintf(out, outn, "mic [on|off]"); return CTL_ENG_ERR; }
        int on = hcs_ctl_ops.mic ? hcs_ctl_ops.mic(hcs_ctl_ops.ctx, !an ? -1 : hcs_is(a, an, "on")) : -1;
        if (on < 0) { snprintf(out, outn, "mic: this VM has no sound (a Windows guest started with -audio has)"); return CTL_ENG_ERR; }
        snprintf(out, outn, "mic %s", on ? "on" : "off");
        return CTL_ENG_OK;
    }
    static const char *const noarg[] = { "help", "version", "stat", "poweroff", "quit", "pause", "resume", NULL };
    for (int i = 0; noarg[i]; i++) {
        if (!hcs_is(w, n, noarg[i])) continue;
        if (an) { snprintf(out, outn, "%s takes no arguments", noarg[i]); return CTL_ENG_ERR; }
        switch (i) {
        case 0: snprintf(out, outn, "%s", HCS_CTL_HELP); return CTL_ENG_DATA;
        case 1: snprintf(out, outn, "vslop %s api %d", VSLOP_VERSION_NUM, CTL_API); return CTL_ENG_OK;
        case 2:
            out[0] = 0;
            if (hcs_ctl_ops.stat) hcs_ctl_ops.stat(hcs_ctl_ops.ctx, out, outn);
            if (!out[0]) snprintf(out, outn, "engine: hcs\n");
            return CTL_ENG_DATA;
        case 3:
            if (hcs_ctl_ops.poweroff) hcs_ctl_ops.poweroff(hcs_ctl_ops.ctx);
            snprintf(out, outn, "poweroff");
            return CTL_ENG_OK;
        case 4: snprintf(out, outn, "bye"); return CTL_ENG_BYE;
        default: {
            int on = i == 5, was = 0;
            char why[200] = "";
            if (!hcs_ctl_ops.pause || !hcs_ctl_ops.pause(hcs_ctl_ops.ctx, on, &was, why, sizeof why)) {
                snprintf(out, outn, "%s: %s", noarg[i], why[0] ? why : "not available");
                return CTL_ENG_ERR;
            }
            snprintf(out, outn, "%s", on ? "paused" : was ? "resumed" : "was not paused");
            return CTL_ENG_OK;
        }
        }
    }
    for (int i = 0; hcs_ctl_machine_cmds[i]; i++)
        if (hcs_is(w, n, hcs_ctl_machine_cmds[i])) {
            snprintf(out, outn, "%s is not available with -engine hcs (Hyper-V runs this VM; try help)", hcs_ctl_machine_cmds[i]);
            return CTL_ENG_ERR;
        }
    snprintf(out, outn, "unknown command (try help)");
    return CTL_ENG_ERR;
}
