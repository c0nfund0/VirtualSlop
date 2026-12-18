/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * agent_proto.h - the guest agent protocol (clipboard, file transfer)
 * spoken over the virtio-serial port "org.virtualslop.agent.0". Pure code:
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
#define AGP_MAGIC       0x5356u          /* "VS" */
#define AGP_VERSION     1u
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
    AGP_FILE_CANCEL = 7   /* u32 id */
};
/* HELLO flags: the host asks the guest to send its HELLO (again), as at
 * the start of a session on the host side (after a snapshot load) */
#define AGP_HELLO_REQUEST        1u
/* caps: what a side does (guest) or allows (host) */
#define AGP_CAP_CLIP_TO_GUEST    1u
#define AGP_CAP_CLIP_FROM_GUEST  2u
#define AGP_CAP_FILES_TO_GUEST   4u
#define AGP_CAP_FILES_FROM_GUEST 8u
#define AGP_CAP_ALL              15u
/* FILE_DONE status */
enum {
    AGP_E_OK = 0, AGP_E_REFUSED = 1, AGP_E_NAME = 2, AGP_E_TOO_BIG = 3, AGP_E_NOSPACE = 4,
    AGP_E_IO = 5, AGP_E_PROTO = 6, AGP_E_BUSY = 7, AGP_E_CANCELLED = 8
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

/* Valid UTF-8 (no overlong forms, surrogates or code points past
 * U+10FFFF) without NUL bytes. */
int agp_utf8_ok(const uint8_t *p, size_t n);
/* A received file name made safe on Windows and POSIX (see
 * docs/GUEST_AGENT.md): out gets a NUL-terminated name of at most
 * AGP_NAME_OUT bytes. Returns its length, 0 = refused. */
size_t agp_name_clean(const uint8_t *in, size_t n, char out[AGP_NAME_OUT + 1]);
/* "stem (k).ext" for name "stem.ext" (k 1-99), into out (cap bytes).
 * 0 = does not fit. */
size_t agp_name_variant(const char *name, int k, char *out, size_t cap);

#endif /* VSLOP_CTL_AGENT_PROTO_H */
