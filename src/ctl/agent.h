/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * agent.h - the host side of the guest agent: shared clipboard and file
 * transfer over the virtio-serial port (src/dev/dev_virtio_serial.c),
 * speaking src/ctl/agent_proto.h. docs/GUEST_AGENT.md has the design.
 *
 *   -agent                 the device (also on with -guest-tools; -noagent: off)
 *   -agent-dir DIR         files from the guest land here; `drop NAME` sends
 *                          DIR/NAME. Default: vslop-transfer in the working folder
 *   -agent-clip MODE       both | to-guest | from-guest | off (default both)
 *   -agent-files MODE      the same for files
 *
 * Threads: all state is under the device lock. The device's callbacks come
 * with it held (vCPU thread); the functions below that the window or the
 * control port call take it themselves. Files are read and written with
 * the hfs_* contract (src/host/host_fs_*.c): one checked name at a time
 * under a folder, no links or reparse points followed.
 *
 * The guest is untrusted (docs/CODING.md 2): its messages are bounded by
 * the decoder; one incoming file at a time, at most AGENT_FILE_MAX bytes
 * each and AGENT_RUN_MAX per run, never leaving less than AGENT_FREE_MIN
 * free; names through agp_name_clean() and never replacing a file; a
 * half-written file is deleted on any error, cancel or session end. Text
 * from the guest's clipboard is only kept here; the window decides when it
 * reaches the host's clipboard (only while it is focused).
 */
#ifndef VSLOP_CTL_AGENT_H
#define VSLOP_CTL_AGENT_H
#include <stddef.h>
#include <stdint.h>

#define AGENT_FILE_MAX  (16ull << 30)
#define AGENT_RUN_MAX   (64ull << 30)
#define AGENT_FREE_MIN  (2ull << 30)
#define AGENT_QUEUE     64              /* files waiting to go to the guest */
#define AGENT_PATH_MAX  1024

enum { AGENT_OFF = 0, AGENT_TO_GUEST = 1, AGENT_FROM_GUEST = 2, AGENT_BOTH = 3 };
typedef struct {
    const char *dir;                    /* NULL: "vslop-transfer" in the working folder */
    int clip, files;                    /* AGENT_* */
} AgentCfg;

/* Both platform files' option parsing: 1 = argv[*i] was one of the
 * options above (its value taken, *i moved on; a bad value dies). */
int agent_opt(int argc, char **argv, int *i);
/* After parsing, before the devices register: the device on unless
 * -agent off (-noagent), or -profile secure without -agent; then
 * agent_init(). */
void agent_setup(int guest_tools);
int agent_profile_secure(void);   /* -profile secure: see agent.c */
#define AGENT_USAGE \
    "  -agent [on|off]  the guest agent's port (virtio-serial, PCI 00:06.0): shared\n" \
    "            clipboard and file transfer with vslop-agent in the guest. On by default\n" \
    "            (not with -profile secure); -agent off (or -noagent): no port. Files\n" \
    "            from the guest land in -agent-dir DIR (default:\n" \
    "            vslop-transfer in the working folder); -agent-clip and -agent-files\n" \
    "            both|to-guest|from-guest|off (default both). docs/GUEST_AGENT.md\n"
/* "both", "to-guest", "from-guest", "off": 1 = parsed. */
int agent_mode_parse(const char *s, int *mode);
/* Set up the host side and attach it to the device; call after g_vser is
 * set and before the devices register. Never fails: a folder that cannot
 * be opened is reported when a file arrives. */
void agent_init(const AgentCfg *cfg);
int agent_connected(void);              /* the guest agent said hello */
/* Host clipboard text (UTF-8) to the guest. 1 = sent, 0 = no agent or not
 * allowed (or the same text the guest just sent), -1 = not UTF-8 (or a NUL)
 * or longer than AGP_CLIP_MAX, -2 = busy (nothing could be queued). */
int agent_clip_to_guest(const char *utf8, size_t n);
/* The guest's clipboard text, if it changed since *gen: a malloc'd,
 * NUL-terminated copy (the caller frees it) and *gen updated; else NULL. */
char *agent_clip_from_guest(uint32_t *gen, size_t *n);
uint32_t agent_clip_gen(void);
/* Send a host file to the guest: a path the owner gave (a drop on the
 * window), or a bare name in the -agent-dir folder (the control port).
 * 1 = queued; 0 = refused, with the reason in err. */
int agent_send_path(const char *path, char *err, size_t errn);
int agent_send_name(const char *name, char *err, size_t errn);
/* The folder files from the guest land in, as given (or the default). */
const char *agent_dir(void);
/* The sandbox (core/sandbox.c): the folder file transfer reads from (and,
 * *rw = 1, writes into), NULL when file transfer is off. The default
 * folder is made here when files come from the guest, so a rule can name it. */
const char *agent_sandbox_dir(int *rw);
/* Files received so far (the window may offer to open the folder). */
uint32_t agent_received(void);
/* Human-readable state for the control port's `agent`. */
void agent_status(char *out, size_t cap);
/* For snapshots: a message half sent or received, or a file transfer
 * running. 1 = busy (and why in *why). */
int agent_busy(const char **why);

#endif /* VSLOP_CTL_AGENT_H */
