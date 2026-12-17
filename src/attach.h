/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * attach.h - a running vslop's screen and input for a viewer in another
 * process: the protocol, with no platform calls (src/attach_win.h carries
 * it over a Windows shared-memory section and a named pipe; the viewer is
 * src/attach_view_win.h in vslop-manager.exe). A VM that runs headless
 * (-display none, or as a Windows service) can still be looked at and
 * typed into, and closing the viewer leaves the VM running.
 *
 * The screen: one shared memory block, written only by vslop, mapped
 * read-only by the viewer:
 *
 *   AttHdr at offset 0 (ATT_HDR_SIZE bytes reserved)
 *   pixels at ATT_HDR_SIZE: w * h 0x00RRGGBB, rows of w * 4 bytes, w and h
 *   at most ATT_MAX_W x ATT_MAX_H
 *
 * vslop renders the screen (display_render()), compares it with what it
 * published last, and writes only the rows that changed, inside a sequence
 * lock: `seq` is odd while it writes, and moves by 2 per published picture.
 * A viewer copies, then checks `seq` did not move meanwhile; if it did, it
 * tries again. `frame` counts published changes and y0..y1 says which rows
 * the last one touched: a viewer that has frame - 1 copies only those rows,
 * any other copies the whole picture.
 *
 * Input: messages from the viewer, AttMsg, 12 bytes each, over the pipe;
 * vslop first sends one AttHello (the section's name). Everything from the
 * viewer is checked here (att_msg_ok()): a viewer is another process, and
 * nothing it writes may reach beyond what a keyboard and a mouse could do.
 * The viewer, likewise, trusts nothing in the section: att_view_read()
 * bounds every size against the section's real size.
 *
 * Who may attach is the transport's business (attach_win.h: an access list
 * with the VM's owner and the Administrators only).
 *
 * Unit test: tests/test_attach.c (a writer and a reader thread).
 */
#ifndef VSLOP_ATTACH_H
#define VSLOP_ATTACH_H

#include <stdint.h>
#include <string.h>
#include <stddef.h>

#define ATT_MAGIC     0x414C5356u    /* "VSLA" */
#define ATT_VERSION   1u
#define ATT_HDR_SIZE  4096u
#define ATT_MAX_W     4096u
#define ATT_MAX_H     2400u
#define ATT_SECTION_SIZE ((size_t)ATT_HDR_SIZE + (size_t)ATT_MAX_W * ATT_MAX_H * 4u)
#define ATT_NAME_MAX  48             /* a VM's attach name: letters, digits, - _ . */

enum { ATT_RUNNING = 1, ATT_ENDED = 2 };

typedef struct {
    uint32_t magic, version, hdr_size, max_w, max_h;
    uint32_t seq;          /* even: the picture is whole; odd: being written */
    uint32_t w, h;         /* the picture's size */
    uint32_t frame;        /* published pictures */
    uint32_t y0, y1;       /* rows the last one changed (inclusive) */
    uint32_t tablet;       /* 1: the guest reads the USB tablet (absolute pointer; hide the host's) */
    uint32_t heartbeat;    /* moves about every 100 ms while vslop runs */
    uint32_t state;        /* ATT_RUNNING, ATT_ENDED */
    uint32_t viewer;       /* 1 while a viewer is connected */
} AttHdr;

/* viewer -> vslop */
enum {
    ATT_KEY = 1,           /* a = set 1 scan code (1-7Fh), b = 1 for an E0 key, c = 1 down / 0 up */
    ATT_POINTER = 2,       /* x, y = 0..32767 across the picture, a = buttons (bit 0 left, 1 right, 2 middle), b = wheel (int8) */
    ATT_RELEASE = 3,       /* every key and button up (the viewer lost the focus) */
    ATT_POWER = 4,         /* press the ACPI power button */
};
typedef struct { uint8_t type, a, b, c; int32_t x, y; } AttMsg;   /* 12 bytes */

/* vslop -> viewer, once, as the pipe connects */
typedef struct {
    uint32_t magic, version;
    uint32_t section_size;
    uint16_t section[96];  /* UTF-16, NUL-terminated: the shared memory's name */
} AttHello;

/* ---- ordering. Both sides are x86 (TSO): loads are not reordered with
 * older loads, nor stores with older stores, so only the compiler must be
 * kept from moving them. */
#if defined(_MSC_VER)
#include <intrin.h>
#define ATT_BARRIER() _ReadWriteBarrier()
#else
#define ATT_BARRIER() __asm__ __volatile__("" ::: "memory")
#endif
static inline uint32_t att_load(const volatile uint32_t *p) { uint32_t v = *p; ATT_BARRIER(); return v; }
static inline void att_store(volatile uint32_t *p, uint32_t v) { ATT_BARRIER(); *p = v; ATT_BARRIER(); }

/* A VM's attach name: 1 to ATT_NAME_MAX of A-Z a-z 0-9 - _ . (it becomes
 * part of object names; nothing that could be a path or a namespace). */
static inline int att_name_ok(const char *s)
{
    size_t n = 0;
    for (; s[n]; n++) {
        char c = s[n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return 0;
        if (n >= ATT_NAME_MAX) return 0;
    }
    return n > 0 && s[0] != '.';
}

/* A message from the viewer: 1 if it may be acted on (anything else is
 * dropped). Scan codes are those of a real keyboard's set 1 make codes. */
static inline int att_msg_ok(const AttMsg *m)
{
    switch (m->type) {
    case ATT_KEY: return m->a >= 1 && m->a <= 0x7F && m->b <= 1 && m->c <= 1;
    case ATT_POINTER: return m->x >= 0 && m->x <= 32767 && m->y >= 0 && m->y <= 32767 && m->a <= 7;
    case ATT_RELEASE: case ATT_POWER: return 1;
    default: return 0;
    }
}

/* ------------------------------------------------------------ the writer */
typedef struct {
    volatile AttHdr *hdr;   /* the shared block (never read back: a viewer could have written it) */
    uint32_t *px;           /* its pixels */
    uint32_t *cur, *prev;   /* private: the picture being published, the last one published */
    size_t cap;             /* pixels in cur and prev */
    int pw, ph;             /* the last one's size; 0 = none yet */
    uint32_t seq, frame;
} AttPub;

/* The block is set up (header, a black 0x0 picture). */
static inline void att_pub_init(AttPub *p, void *block)
{
    memset(p, 0, sizeof *p);
    p->hdr = (volatile AttHdr *)block;
    p->px = (uint32_t *)((uint8_t *)block + ATT_HDR_SIZE);
    AttHdr h;
    memset(&h, 0, sizeof h);
    h.magic = ATT_MAGIC; h.version = ATT_VERSION; h.hdr_size = ATT_HDR_SIZE;
    h.max_w = ATT_MAX_W; h.max_h = ATT_MAX_H; h.state = ATT_RUNNING;
    memcpy((void *)p->hdr, &h, sizeof h);
}

/* Room for a w x h picture in cur/prev: the buffer to render into, or NULL
 * (out of memory, or a size beyond ATT_MAX_*: the caller renders nothing). */
static inline uint32_t *att_pub_buffer(AttPub *p, int w, int h, void *(*grow)(void *, size_t))
{
    if (w <= 0 || h <= 0 || (uint32_t)w > ATT_MAX_W || (uint32_t)h > ATT_MAX_H) return NULL;
    size_t n = (size_t)w * (size_t)h;
    if (n > p->cap) {
        uint32_t *a = (uint32_t *)grow(p->cur, n * 4), *b;
        if (!a) return NULL;
        p->cur = a;
        b = (uint32_t *)grow(p->prev, n * 4);
        if (!b) return NULL;
        p->prev = b;
        p->cap = n;
        p->pw = p->ph = 0;          /* prev no longer holds the last picture */
    }
    return p->cur;
}

/* cur holds a w x h picture: publish what changed. 1 = a new frame, 0 = the
 * same picture as before (nothing written). tablet: see AttHdr. */
static inline int att_pub_commit(AttPub *p, int w, int h, int tablet)
{
    volatile AttHdr *H = p->hdr;
    H->tablet = (uint32_t)(tablet != 0);
    if (!p->cur || w <= 0 || h <= 0 || (uint32_t)w > ATT_MAX_W || (uint32_t)h > ATT_MAX_H ||
        (size_t)w * (size_t)h > p->cap) return 0;
    int y0 = 0, y1 = h - 1;
    if (w == p->pw && h == p->ph) {
        size_t row = (size_t)w;
        while (y0 < h && !memcmp(p->cur + (size_t)y0 * row, p->prev + (size_t)y0 * row, row * 4)) y0++;
        if (y0 == h) return 0;
        while (y1 > y0 && !memcmp(p->cur + (size_t)y1 * row, p->prev + (size_t)y1 * row, row * 4)) y1--;
    }
    att_store(&H->seq, ++p->seq);   /* odd: writing */
    memcpy(p->px + (size_t)y0 * (size_t)w, p->cur + (size_t)y0 * (size_t)w, (size_t)(y1 - y0 + 1) * (size_t)w * 4);
    H->w = (uint32_t)w; H->h = (uint32_t)h;
    H->y0 = (uint32_t)y0; H->y1 = (uint32_t)y1;
    H->frame = ++p->frame;
    att_store(&H->seq, ++p->seq);   /* even: whole again */
    uint32_t *t = p->prev; p->prev = p->cur; p->cur = t;
    p->pw = w; p->ph = h;
    return 1;
}

/* ------------------------------------------------------------ the reader */
typedef struct {
    uint32_t frame;         /* the frame dst holds; valid only if have */
    int have, w, h;
} AttView;

/* Copy a new picture, if there is one, from a block of `size` bytes into
 * dst (room for cap pixels). 1 = dst holds frame v->frame, v->w x v->h, and
 * *y0..*y1 are the rows that changed; 0 = nothing new (or vslop is writing:
 * try again soon); -1 = the block is not a valid vslop screen. */
static inline int att_view_read(const volatile void *block, size_t size, AttView *v, uint32_t *dst, size_t cap,
                                int *y0, int *y1)
{
    const volatile AttHdr *H = (const volatile AttHdr *)block;
    if (size < ATT_HDR_SIZE || H->magic != ATT_MAGIC || H->version != ATT_VERSION || H->hdr_size != ATT_HDR_SIZE) return -1;
    const uint32_t *src = (const uint32_t *)((const uint8_t *)block + ATT_HDR_SIZE);
    for (int tries = 0; tries < 3; tries++) {
        uint32_t s1 = att_load(&H->seq);
        if (s1 & 1) return 0;
        uint32_t f = H->frame, w = H->w, h = H->h, a = H->y0, b = H->y1;
        if (v->have && f == v->frame) return 0;
        if (!w || !h) return 0;
        if (w > ATT_MAX_W || h > ATT_MAX_H || (size_t)w * h > cap ||
            (size - ATT_HDR_SIZE) / 4 / w < h) return -1;
        int full = !v->have || f != v->frame + 1 || (int)w != v->w || (int)h != v->h;
        if (full || a > b || b >= h) { a = 0; b = h - 1; full = 1; }
        memcpy(dst + (size_t)a * w, (const void *)(src + (size_t)a * w), (size_t)(b - a + 1) * w * 4);
        ATT_BARRIER();
        if (att_load(&H->seq) != s1) { v->have = 0; continue; }   /* written meanwhile: dst is unknown now */
        v->frame = f; v->w = (int)w; v->h = (int)h; v->have = 1;
        *y0 = (int)a; *y1 = (int)b;
        return 1;
    }
    return 0;
}

#endif
