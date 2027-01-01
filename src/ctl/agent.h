/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * agent.h - the host side of the guest agent: shared clipboard and file
 * transfer, and (protocol 2) the guest's addresses, a clean shutdown and
 * setting its clock, over the virtio-serial port (src/dev/dev_virtio_serial.c)
 * or, with -engine hcs, a Hyper-V socket (AgentTransport below), speaking
 * src/ctl/agent_proto.h. docs/GUEST_AGENT.md has the design.
 *
 *   -agent                 the device (also on with -guest-tools; -noagent: off)
 *   -agent-dir DIR         files from the guest land here; `drop NAME` sends
 *                          DIR/NAME. Default: vslop-transfer in the working folder
 *   -agent-clip MODE       both | to-guest | from-guest | off (default both)
 *   -agent-files MODE      the same for files (default off since 0.7.0:
 *                          drops on the window, `drop`, the guest's sends)
 *
 * Threads: all state is under the device lock. The device's callbacks (or
 * the stream transport's, on its own thread) come with it held (vCPU
 * thread); the functions below that the window or the control port call
 * take it themselves. Files are read and written with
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
 *
 * Requests (protocol 2): the host asks, the guest answers. An answer counts
 * only for the one request of its kind waiting, by id; anything else the
 * guest sends of these types is dropped, so answering makes the host do
 * nothing it did not ask for. An agent whose HELLO does not name the cap is
 * not asked (AGENT_R_OLD: "update the guest tools"); one that answers
 * AGP_R_UNKNOWN gets the same. The guest's interface list is bounded and
 * cleaned by agp_parse_info(). Clock setting: on `agent time-sync`, and by
 * itself after a snapshot load, a resume, or when the VM stood still or the
 * host's clock jumped (host sleep) - at most once per AGENT_TSYNC_MIN_S.
 */
#ifndef VSLOP_CTL_AGENT_H
#define VSLOP_CTL_AGENT_H
#include <stddef.h>
#include <stdint.h>
#include "ctl/agent_proto.h"   /* AgpWinList */

#define AGENT_FILE_MAX  (16ull << 30)
#define AGENT_RUN_MAX   (64ull << 30)
#define AGENT_FREE_MIN  (2ull << 30)
#define AGENT_QUEUE     64              /* files waiting to go to the guest */
#ifndef AGENT_RUN_FILES                 /* tests/test_agent.sh sets a small one */
#define AGENT_RUN_FILES 10000u          /* files from the guest per run */
#endif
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
    "            both|to-guest|from-guest|off (clipboard default both, files off:\n" \
    "            -agent-files both for drag and drop). docs/GUEST_AGENT.md\n"
/* "both", "to-guest", "from-guest", "off": 1 = parsed. */
int agent_mode_parse(const char *s, int *mode);
/* Set up the host side and attach it to the device; call after g_vser is
 * set and before the devices register. Never fails: a folder that cannot
 * be opened is reported when a file arrives. */
void agent_init(const AgentCfg *cfg);

/* ---- the transport (docs/GUEST_AGENT.md "Transports"). One agent, two
 * transports: the virtio-serial port on the native engine (agent_init()
 * attaches it to the device) and a byte stream on -engine hcs (a Hyper-V
 * socket: ctl/agent_stream.h, host/agent_hvsock_win.c). Everything above
 * and below - limits, parsers, requests - is the same on both. A transport
 * gives one write function and calls the four events, all with the device
 * lock held. */
typedef struct {
    const char *name;                                   /* for `agent`: "port" (virtio-serial), "Hyper-V socket" */
    /* bytes taken now; 0 = none (room() follows once there is room). Never waits. */
    uint32_t (*write)(const uint8_t *p, uint32_t n);
} AgentTransport;
/* agent_init() on another transport: no device is attached. */
void agent_init_on(const AgentCfg *cfg, const AgentTransport *t);
/* agent_setup() for an engine without the virtio-serial device: the
 * options as parsed (-agent off, -profile secure: off), on t. 1 = on. */
int agent_setup_on(const AgentTransport *t);
/* The transport's events (lock held): the guest side connected (1) or went
 * away (0) - a session is one connection; bytes from it (NULL: bytes were
 * lost, the session waits for a new connection); it takes bytes again; a
 * periodic poll (the clock watch, file data), at least every 100 ms while
 * connected. */
void agent_tr_open(int open);
void agent_tr_bytes(const uint8_t *p, uint32_t n);
void agent_tr_room(void);
void agent_tr_poll(void);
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
/* Files dropped together (the window): one batch, so a protocol 3 guest
 * shows its folder once they are all in. How many were queued (the rest
 * refused: why in err). */
int agent_send_paths(const char *const *paths, int n, char *err, size_t errn);
/* Is sending files to the guest allowed (-agent on, -agent-files both or
 * to-guest)? The window accepts drops only then. */
int agent_files_to_guest(void);
/* The batch being sent, for the window's progress: 1 = one is going on.
 * gen counts finished batches (the window says how one ended when it
 * changes). */
typedef struct {
    int active;
    uint32_t files, ok, failed, waiting, gen;
    char name[201];                     /* the file being sent, "" between files */
    uint64_t sent, size;
} AgentDropState;
int agent_drop_state(AgentDropState *s);
/* Seamless mode (docs/SEAMLESS_DESIGN.md). agent_win_watch(1): ask the
 * guest agent for its windows (AGENT_R_OK, or AGENT_R_OFF/NOAGENT/OLD/
 * BUSY); (0): stop. A new session is asked again while watching.
 * agent_win_able(): a connected agent names AGP_CAP_WINDOWS.
 * agent_win_list(): 1 = a newer list in *out (*gen updated), -1 = the
 * list is gone (the agent went away, or watching stopped), 0 = nothing
 * new. */
int agent_win_watch(int on);
int agent_win_able(void);
int agent_win_list(AgpWinList *out, uint32_t *gen);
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
/* A message half sent or received, and no file transfer: running the
 * guest a moment ends it (the control port's snapshot save does). */
int agent_mid_message(void);

/* ---- protocol 2 requests */
enum { AGENT_REQ_INFO, AGENT_REQ_POWER, AGENT_REQ_TIME, AGENT_REQ_N };
enum {
    AGENT_R_SENT = 1,      /* asked; no answer yet */
    AGENT_R_OK = 0,
    AGENT_R_OFF = -1,      /* -agent off */
    AGENT_R_NOAGENT = -2,  /* no guest agent connected (or it went away) */
    AGENT_R_OLD = -3,      /* the guest agent cannot do this: update the guest tools */
    AGENT_R_BUSY = -4,     /* one of this kind is waiting, or no room to send */
    AGENT_R_DENIED = -5,   /* the guest agent may not (no privilege) */
    AGENT_R_FAILED = -6,   /* it failed in the guest */
    AGENT_R_TIMEOUT = -7   /* no answer in time */
};
#define AGENT_REPLY_MS     3000u   /* how long an answer may take */
#define AGENT_IP_FRESH_MS  10000u  /* `agent ip`: an older list is renewed for the next ask */
#define AGENT_TSYNC_MIN_S  10u     /* automatic clock settings at most this often */
#define AGENT_BUTTON_AFTER_S 30u   /* the guest agent took a shutdown: the power button if still running then */
const char *agent_result_text(int r);
/* Ask (any thread): AGENT_R_SENT and *id, or a result < 0. kind's arg:
 * POWER: AGP_POWER_OFF or AGP_POWER_REBOOT; others 0. An INFO request
 * joins one already waiting. */
int agent_request(int kind, uint32_t arg, uint32_t *id);
/* What became of request id: AGENT_R_SENT while waiting, else the result. */
int agent_result(int kind, uint32_t id);
/* agent_request() and wait up to ms for the result. Not from the vCPU
 * thread (the answer arrives there). */
int agent_wait(int kind, uint32_t arg, uint32_t ms);
/* The guest's interfaces as agp_fmt_ifs() writes them: AGENT_R_OK, or a
 * result < 0 (nothing known). Answers at once from the last list (asked at
 * the agent's hello), asking for a new one for next time when that is
 * older than AGENT_IP_FRESH_MS; waits up to wait_ms only when there is
 * none. */
int agent_ip(char *out, size_t cap, uint32_t wait_ms);
/* The time to send the guest next (a snapshot load, a resume): from the
 * poll, rate-limited. */
void agent_time_sync_soon(void);
/* The host woke from sleep or hibernation (Windows: WM_POWERBROADCAST):
 * the time sent at the next poll, not held back by the rate limit; with no
 * agent connected then, when one says hello. Any thread. */
void agent_host_woke(void);
/* Shut down cleanly (the control port's "shutdown", the manager's and
 * `vslop stop`'s Shut down, a service stop): the guest agent first; the
 * ACPI power button when it cannot (not connected, too old, refused, no
 * answer in AGENT_REPLY_MS) or AGENT_BUTTON_AFTER_S after it agreed, if the
 * guest still runs; switched off after `seconds` (0: never) as
 * pm_shutdown() does. Not from the vCPU thread. 1 = the guest agent took
 * it, 0 = the power button was pressed; *timer_ok 0 when the switch-off
 * watcher could not start. */
int agent_clean_shutdown(unsigned seconds, int *timer_ok);
/* The platform's wall clock, UTC nanoseconds since 1970 (default: time()). */
void agent_set_clock(uint64_t (*utc_ns)(void));
/* A monotonic clock that stops while the host sleeps (Windows:
 * QueryUnbiasedInterruptTime; default host_ns(), on Linux CLOCK_MONOTONIC,
 * which does): the wall clock moving against it says the host slept. */
void agent_set_awake_clock(uint64_t (*ns)(void));

#endif /* VSLOP_CTL_AGENT_H */
