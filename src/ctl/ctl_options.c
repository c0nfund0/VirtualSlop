/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ctl_options.c - -control and -serial for the shared option table
 * (core/options.h). Here rather than in options.c because the control
 * port and COM1-over-TCP are linked only with src/ctl (tests/srcs.sh's
 * CTL_SRCS), not with every machine test. */
#include "core/options.h"
#include "ctl/control.h"
#include "ctl/serial_tcp.h"
#include "ctl/vnc.h"

#ifdef _WIN32
#define WL(w, l) w
#else
#define WL(w, l) l
#endif

static int opt_control(const char *v)
{
    char err[200];
    if (!ctl_parse_opt(v, err, sizeof err)) die("%s", err);
    return 1;
}
static int opt_serial(const char *v) { return stcp_parse_opt(v); }
static int opt_vnc(const char *v)
{
    char err[300];
    if (!vnc_parse_opt(v, err, sizeof err)) die("%s", err);
    return 1;
}

const OptDef opts_ctl[] = {
    OPT_VR("-control", opt_control, NULL,   /* run: vslop-manager adds its own pipe */
          "  -control [ADDR:]PORT[,token=SECRET]  control port: another program types, clicks,\n"
          WL("            takes screenshots, reads registers and memory (tools\\vslop_ctl.py);\n",
             "            takes screenshots, reads registers and memory (tools/vslop_ctl.py);\n")
          "            127.0.0.1 unless ADDR given; a random token is printed if none is given.\n"
          WL("            Full control of this machine: see README.md\n"
             "  -control pipe:NAME[,token=SECRET]  the same on \\\\.\\pipe\\vslop-NAME, for this user\n"
             "            only (no token needed); may be given besides a TCP port\n",
             "            Full control of this machine: see README.md. Without a batch option\n"
             "            and a terminal, runs until stopped\n"
             "  -control pipe:NAME[,token=SECRET]  the same on the AF_UNIX socket\n"
             "            $XDG_RUNTIME_DIR/vslop-NAME (NAME with a '/': that path), mode 0600,\n"
             "            this user only (no token needed); may be given besides a TCP port\n")),
    OPT_V("-vnc", opt_vnc, NULL, VNC_USAGE),
    OPT_VR("-serial", opt_serial, "-serial: expected tcp:[ADDR:]PORT[,token=SECRET] or pipe:NAME[,token=SECRET]",
          WL("  -serial tcp:[ADDR:]PORT[,token=T]  COM1 on a TCP port (one client) instead of this\n"
             "            console; with token=, the client's first line must be T\n"
             "  -serial pipe:NAME[,token=T]  COM1 on \\\\.\\pipe\\vslop-NAME (this user only), as\n"
             "            WinDbg opens it: -k com:pipe,port=\\\\.\\pipe\\vslop-NAME\n",
             "  -serial tcp:[ADDR:]PORT[,token=T]  COM1 on a TCP port (one client) instead of the\n"
             "            terminal; with token=, the client's first line must be T\n"
             "  -serial pipe:NAME[,token=T]  COM1 on the AF_UNIX socket $XDG_RUNTIME_DIR/vslop-NAME\n"
             "            (NAME with a '/': that path), mode 0600\n")),
    OPT_END
};
