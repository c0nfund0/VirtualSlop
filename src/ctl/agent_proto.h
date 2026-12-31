/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * agent_proto.h - the guest agent protocol (clipboard, file transfer;
 * from protocol 2 also the guest's addresses, shutdown and its clock)
 * spoken over the virtio-serial port "org.virtualslop.agent.0" or a Hyper-V
 * socket (AGP_HVSOCK_PORT); from protocol 3 the host also marks a batch of
 * dropped files. Pure code:
 * no host, guest or device calls, only <stdint.h>/<string.h>, so the host
 * (src/ctl/agent.c) and both guest agents (tools/guest-agent/) link the
 * same file. docs/GUEST_AGENT.md describes the protocol.
 *
 * Wire format: messages of an 8-byte header, little-endian
 *     u16 magic AGP_MAGIC, u16 type, u32 body length
 * and the body. Everything read from the other side is untrusted: the
 * decoder refuses a bad magic or a body longer than AGP_BODY_MAX before
 * reading it, body parsers check every length, file names go through
 * agp_name_clean() before any use.
 */
#ifndef VSLOP_CTL_AGENT_PROTO_H
#define VSLOP_CTL_AGENT_PROTO_H
#include <stddef.h>
#include <stdint.h>

#define AGP_PORT_NAME   "org.virtualslop.agent.0"
/* The same protocol's second transport (docs/GUEST_AGENT.md "Transports"):
 * a Hyper-V socket, service id <port as 8 hex digits>-facb-11e6-bd58-
 * 64006a7986d3 (core/hcs_doc.h HCS_PORT_AGENT); a Linux guest reaches it
 * as AF_VSOCK, CID 2 (the host), this port. */
#define AGP_HVSOCK_PORT 50126u
#define AGP_MAGIC       0x5356u          /* "VS" */
#define AGP_VERSION     3u               /* 1: 0.3's agents (clipboard, files); 2: 0.4's (requests) */
#define AGP_HDR         8u
#define AGP_CLIP_MAX    (1u << 20)       /* clipboard text, bytes of UTF-8 */
#define AGP_CHUNK       65536u           /* file data per FILE_DATA */
#define AGP_BODY_MAX    (AGP_CLIP_MAX + 16u)
#define AGP_NAME_MAX    255u             /* a file name on the wire, bytes */
#define AGP_NAME_OUT    200u             /* a cleaned file name, bytes (room for " (99)" and a prefix) */
#define AGP_AGENT_NAME_MAX 64u

enum {
    AGP_HELLO = 1,        /* u16 version, u16 flags, u32 caps, name */
    AGP_CLIP_TEXT = 2,    /* UTF-8 text */
    AGP_FILE_START = 3,   /* u32 id, u32 0, u64 size, name */
    AGP_FILE_DATA = 4,    /* u32 id, data */
    AGP_FILE_END = 5,     /* u32 id */
    AGP_FILE_DONE = 6,    /* u32 id, u32 status */
    AGP_FILE_CANCEL = 7,  /* u32 id */
    /* protocol 2: requests from the host, each answered by the guest */
    AGP_INFO_REQ = 8,     /* host: u32 id - the guest's network interfaces */
    AGP_INFO = 9,         /* guest: u32 id, u8 count, interfaces (agp_parse_info()) */
    AGP_POWER = 10,       /* host: u32 id, u32 AGP_POWER_OFF or AGP_POWER_REBOOT */
    AGP_TIME_SET = 11,    /* host: u32 id, u32 nanoseconds, u64 seconds since 1970 (UTC) */
    AGP_REPLY = 12,       /* guest: u32 id, u16 the request's type, u16 AGP_R_* */
    /* protocol 3: a batch of files dropped on the host's window (or sent by
     * `drop`), sent only to a guest whose HELLO names AGP_CAP_DROP. The
     * files themselves are FILE_START..FILE_END as before; no answer. */
    AGP_DROP_BEGIN = 13,  /* host: u32 batch, u32 files (1..AGP_DROP_FILES_MAX) */
    AGP_DROP_END = 14,    /* host: u32 batch, u32 files received well (<= the batch's files) */
    /* protocol 3, seamless mode (docs/SEAMLESS_DESIGN.md): the guest's
     * top-level windows as rectangles, only while the host watches */
    AGP_WIN_WATCH = 15,   /* host: u32 on (0 or 1); only to a guest naming AGP_CAP_WINDOWS */
    AGP_WIN_LIST = 16     /* guest: u32 seq, u16 screen w, u16 screen h, u16 count, u16 0, count x AgpRect */
};
#define AGP_DROP_FILES_MAX       4096u
/* HELLO flags: the host asks the guest to send its HELLO (again), as at
 * the start of a session on the host side (after a snapshot load) */
#define AGP_HELLO_REQUEST        1u
/* caps: what a side does (guest) or allows (host) */
#define AGP_CAP_CLIP_TO_GUEST    1u
#define AGP_CAP_CLIP_FROM_GUEST  2u
#define AGP_CAP_FILES_TO_GUEST   4u
#define AGP_CAP_FILES_FROM_GUEST 8u
#define AGP_CAP_ALL              15u
/* protocol 2: what the guest agent can do (the host's HELLO sets none) */
#define AGP_CAP_INFO             16u
#define AGP_CAP_POWER            32u
#define AGP_CAP_TIME             64u
#define AGP_CAP_V2               (AGP_CAP_INFO | AGP_CAP_POWER | AGP_CAP_TIME)
/* protocol 3 (guest): takes DROP_BEGIN/DROP_END (shows the folder once a
 * batch is in) */
#define AGP_CAP_DROP             128u
/* protocol 3 (guest): reports its windows for seamless mode */
#define AGP_CAP_WINDOWS          256u
/* AGP_POWER actions */
#define AGP_POWER_OFF            1u
#define AGP_POWER_REBOOT         2u
/* AGP_REPLY status. A guest agent answers a message type it does not know
 * with AGP_R_UNKNOWN (protocol 2 on); protocol 1 agents answer nothing, so
 * the host asks them nothing their caps do not name. */
enum { AGP_R_OK = 0, AGP_R_UNKNOWN = 1, AGP_R_DENIED = 2, AGP_R_FAILED = 3, AGP_R_BAD = 4 };
const char *agp_reply_text(uint32_t r);
/* AGP_TIME_SET's seconds: what a guest accepts (2000-01-01 to 2200-01-01) */
#define AGP_TIME_MIN             946684800ull
#define AGP_TIME_MAX             7258118400ull
/* FILE_DONE status */
enum {
    AGP_E_OK = 0, AGP_E_REFUSED = 1, AGP_E_NAME = 2, AGP_E_TOO_BIG = 3, AGP_E_NOSPACE = 4,
    AGP_E_IO = 5, AGP_E_PROTO = 6, AGP_E_BUSY = 7, AGP_E_CANCELLED = 8,
    AGP_E_LIMIT = 9       /* protocol 3: too many files this run */
};
const char *agp_err_text(uint32_t e);

/* little-endian fields */
static inline uint16_t agp_g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t agp_g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t agp_g64(const uint8_t *p) { return (uint64_t)agp_g32(p) | (uint64_t)agp_g32(p + 4) << 32; }
static inline void agp_p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void agp_p32(uint8_t *p, uint32_t v) { agp_p16(p, v & 0xFFFFu); agp_p16(p + 2, v >> 16); }
static inline void agp_p64(uint8_t *p, uint64_t v) { agp_p32(p, (uint32_t)v); agp_p32(p + 4, (uint32_t)(v >> 32)); }

/* A message header into out[AGP_HDR]. */
void agp_put_hdr(uint8_t *out, uint16_t type, uint32_t len);

/* Incremental decoder. body: the caller's buffer of AGP_BODY_MAX bytes. */
typedef struct {
    uint8_t hdr[AGP_HDR];
    uint32_t hn;              /* header bytes so far */
    uint16_t type;
    uint32_t len, got;        /* body length, bytes so far */
    uint8_t *body;
    int ready;                /* a whole message is in type/body/len */
    int bad;                  /* stream broken: feed() takes nothing until agp_dec_init() */
} AgpDec;
void agp_dec_init(AgpDec *d, uint8_t *body);
/* Take up to n bytes; returns how many were taken. Stops right after a
 * whole message (d->ready = 1): handle it, call agp_dec_next(), feed the
 * rest. Sets d->bad (and takes nothing more) on a bad header. */
size_t agp_dec_feed(AgpDec *d, const uint8_t *p, size_t n);
void agp_dec_next(AgpDec *d);
/* Is a message partly received? (for snapshots) */
int agp_dec_busy(const AgpDec *d);

/* Body parsers: 1 = well formed. */
int agp_parse_hello(const uint8_t *b, uint32_t n, uint16_t *ver, uint32_t *caps, char name[AGP_AGENT_NAME_MAX + 1]);
int agp_parse_file_start(const uint8_t *b, uint32_t n, uint32_t *id, uint64_t *size,
                         const uint8_t **name, uint32_t *name_len);
int agp_parse_id(const uint8_t *b, uint32_t n, uint32_t *id);                  /* FILE_END, FILE_CANCEL */
int agp_parse_done(const uint8_t *b, uint32_t n, uint32_t *id, uint32_t *status);
/* DROP_BEGIN (files 1..AGP_DROP_FILES_MAX) and DROP_END (files 0..
 * AGP_DROP_FILES_MAX): u32 batch (not 0), u32 files. */
int agp_parse_drop(uint16_t type, const uint8_t *b, uint32_t n, uint32_t *batch, uint32_t *files);

/* Valid UTF-8 (no overlong forms, surrogates or code points past
 * U+10FFFF) without NUL bytes. */
int agp_utf8_ok(const uint8_t *p, size_t n);
/* A received file name made safe on Windows and POSIX (see
 * docs/GUEST_AGENT.md): out gets a NUL-terminated name of at most
 * AGP_NAME_OUT bytes. Returns its length, 0 = refused. */
size_t agp_name_clean(const uint8_t *in, size_t n, char out[AGP_NAME_OUT + 1]);
/* A cleaned name from the guest made harmless to open its host folder
 * with: Explorer reads shortcuts and shell files (.lnk, .url, .scf,
 * .library-ms, .searchConnector-ms, desktop.ini, ...) when it only shows
 * the folder, and one pointing at \\server\icon makes Windows send the
 * user's NTLM hash there. Such a name gets a '_' at its end ("x.url" ->
 * "x.url_"). name has cap bytes; returns the new length (unchanged when
 * harmless), 0 = no room. */
size_t agp_name_defuse(char *name, size_t cap);
/* "stem (k).ext" for name "stem.ext" (k 1-99), into out (cap bytes).
 * 0 = does not fit. */
size_t agp_name_variant(const char *name, int k, char *out, size_t cap);

/* ------------------------------------------------------------ the guest's windows (seamless)
 * WIN_LIST's body: u32 seq, u16 screen width, u16 screen height (1..
 * AGP_WIN_SCREEN_MAX), u16 count (<= AGP_WIN_MAX), u16 0, then count
 * rectangles of 16 bytes: i32 x, i32 y, u32 width, u32 height, guest
 * screen pixels. The parser clips each to the screen and drops empty
 * ones, so out holds only rectangles inside 0..w x 0..h. */
#define AGP_WIN_MAX          64u
#define AGP_WIN_SCREEN_MAX   16384u
#define AGP_WINLIST_MAX      (12u + 16u * AGP_WIN_MAX)
typedef struct { int32_t x, y; uint32_t w, h; } AgpRect;
typedef struct { uint32_t seq; uint16_t sw, sh; uint32_t n; AgpRect r[AGP_WIN_MAX]; } AgpWinList;
/* 1 = well formed (out filled, clipped); 0 = refused as a whole. */
int agp_parse_winlist(const uint8_t *b, uint32_t n, AgpWinList *out);
/* The body for l (counts to AGP_WIN_MAX): its length, 0 = cap too small. */
uint32_t agp_put_winlist(uint8_t *out, uint32_t cap, const AgpWinList *l);

/* ------------------------------------------------------------ the guest's interfaces
 * AGP_INFO's body: u32 id, u8 count (<= AGP_IFS), then per interface
 *   u8 name length (1..AGP_IFNAME_MAX), name, u8 MAC length (0 or 6), MAC,
 *   u8 address count (<= AGP_IF_ADDRS), per address u8 family (4 or 6),
 *   u8 prefix length (<= 32 or 128), 4 or 16 address bytes.
 * Nothing else may follow. Addresses are binary, so there is no text to
 * parse; names are display text only, cleaned to printable ASCII without
 * spaces or ';' (anything else becomes '_'). */
#define AGP_IFS          16u
#define AGP_IF_ADDRS     8u
#define AGP_IFNAME_MAX   63u
#define AGP_INFO_MAX     (5u + AGP_IFS * (1u + AGP_IFNAME_MAX + 7u + 1u + AGP_IF_ADDRS * 18u))
typedef struct { uint8_t family, prefix; uint8_t a[16]; } AgpAddr;        /* family 4 or 6 */
typedef struct {
    char name[AGP_IFNAME_MAX + 1];
    uint8_t mac[6], has_mac, naddr;
    AgpAddr addr[AGP_IF_ADDRS];
} AgpIf;
typedef struct { uint32_t n; AgpIf ifs[AGP_IFS]; } AgpIfList;
/* 1 = well formed (out filled); 0 = refused as a whole. */
int agp_parse_info(const uint8_t *b, uint32_t n, uint32_t *id, AgpIfList *out);
/* The body for l (names cut to AGP_IFNAME_MAX, counts to the limits):
 * its length, 0 = out (cap bytes) too small. */
uint32_t agp_put_info(uint8_t *out, uint32_t cap, uint32_t id, const AgpIfList *l);
/* "10.0.2.15/24", "fec0::5054:ff:fe12:3456/64" (RFC 5952: lower case, the
 * longest run of two or more zero groups as "::"): its length. cap >= 44. */
size_t agp_fmt_addr(const AgpAddr *a, char *out, size_t cap);
/* One line: "NAME MAC ADDR/P ...; NAME - ADDR/P" ("-": no MAC), whole
 * interfaces only, " ..." when the rest did not fit; "none" for no
 * interfaces. Its length (< cap). */
size_t agp_fmt_ifs(const AgpIfList *l, char *out, size_t cap);
/* AGP_REPLY's body */
int agp_parse_reply(const uint8_t *b, uint32_t n, uint32_t *id, uint16_t *type, uint16_t *status);

#endif /* VSLOP_CTL_AGENT_PROTO_H */
