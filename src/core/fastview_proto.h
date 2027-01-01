/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fastview_proto.h - the fast display stream of the HCS engine
 * (docs/HCS_ENGINE.md) between the guest tools' VSlopScreen service
 * (tools/guest-agent/win/vslop-screen.c: its capture process in the
 * guest's console session) and vslop.exe's window on the host, over an
 * HvSocket (service port 50125). Pure declarations, shared by both sides;
 * the host's checks of what the guest sends are in fastview_proto.c. The
 * wire format is the one the research tools ran on the owner's host
 * (docs/GPUP_PLAN.md 5.15-5.27): do not change a message, add new types.
 *
 * Every message: struct fv_hdr, then `len` bytes. Little-endian, packed.
 * The guest is untrusted: the host checks every length and rectangle.
 *
 * guest -> host
 *   FV_HELLO    struct fv_hello
 *   FV_FRAME    struct fv_frame, then `nrects` times struct fv_rect followed
 *               by w*h*4 bytes of BGRA (rows top-down, no padding)
 *   FV_POINTER  struct fv_pointer (position and visibility)
 *   FV_SHAPE    struct fv_shape, then pitch*h bytes (DXGI pointer shape)
 *   FV_PONG     struct fv_ping (host_t echoed, guest_t filled in)
 *   FV_STATS    text: the guest's once-a-second line
 *   FV_MARKACK  struct fv_markack: when the guest had replayed the input
 *               before mark `id` (its SendInput returned)
 *   FV_FRAME24  like FV_FRAME, pixels as w*h*3 bytes BGR (a quarter less to
 *               send; the default)
 *   FV_PTRMODE  struct fv_ptrmode: the foreground program hid or clipped
 *               the pointer (a game): the host should send relative moves
 *   FV_CAPTURE  struct fv_capture: the capture works on the input desktop
 *               (up 1) or not / the desktop is changing (up 0); sent on
 *               every change and at connect (the window shows the fast
 *               view only while it is up and frames came since)
 * host -> guest
 *   FV_PING     struct fv_ping (host_t)
 *   FV_MOUSE    struct fv_mouse (absolute, in guest desktop pixels)
 *   FV_KEY      struct fv_key (scan code)
 *   FV_MARK     struct fv_mark: sent right after a click or key press, to
 *               time input to picture; the first frame presented after
 *               the guest replayed it carries the id in fv_frame.mark
 *   FV_MOUSEREL struct fv_mouse with x, y as a relative move (mickeys)
 *   FV_ACTION   struct fv_action: 1 Ctrl+Alt+Del (the guest service
 *               calls SendSAS), 2 lock the guest, 3 the Windows key; keys
 *               the host itself would act on
 *   FV_TEXT     UTF-16 text to type (the clipboard), at most 120
 *               characters a message; the guest types it with SendInput
 *   FV_VIEW     struct fv_view: the user chose RDP by hand (1) or not (0);
 *               sent on each hand switch and when the guest connects. The
 *               guest's service then turns the virtual monitor off, so RDP
 *               (Hyper-V Video) shows the live desktop
 * All input goes out of one host thread and is replayed by one guest
 * thread, in order: moves, buttons and wheel are never reordered.
 */
#ifndef VSLOP_CORE_FASTVIEW_PROTO_H
#define VSLOP_CORE_FASTVIEW_PROTO_H

#include <stdint.h>

#define FV_PORT 50125u
#define FV_MAGIC 0x31465356u /* "VSF1" */
#define FV_MAX_W 7680
#define FV_MAX_H 4320
#define FV_MAX_RECTS 4096
#define FV_MAX_MSG (FV_MAX_W * FV_MAX_H * 4 + 65536)
#define FV_MAX_SHAPE (256 * 256 * 4 * 2)

enum {
    FV_HELLO = 1,
    FV_FRAME = 2,
    FV_POINTER = 3,
    FV_SHAPE = 4,
    FV_PONG = 5,
    FV_STATS = 6,
    FV_MARKACK = 7,
    FV_FRAME24 = 8,
    FV_PTRMODE = 9,
    FV_CAPTURE = 16,
    FV_PING = 10,
    FV_MOUSE = 11,
    FV_KEY = 12,
    FV_MARK = 13,
    FV_MOUSEREL = 14,
    FV_VIEW = 15,
    FV_ACTION = 17,
    FV_TEXT = 18,
};

#pragma pack(push, 1)
struct fv_hdr {
    uint32_t magic, type, len;
};
struct fv_hello {
    uint32_t w, h;     /* desktop size; a new HELLO means a mode change */
    uint32_t capture;  /* 1 desktop duplication, 2 GDI */
    uint32_t hz;       /* the captured output's refresh rate (0 unknown) */
    uint64_t qpc_freq; /* the guest's QueryPerformanceFrequency */
};
struct fv_frame {
    uint64_t present_t; /* guest QPC when the frame was presented (or captured) */
    uint64_t send_t;    /* guest QPC just before sending */
    uint32_t seq;       /* frame number */
    uint32_t accumulated; /* desktop updates merged into this one */
    uint32_t nrects;
    uint32_t mark; /* the input mark this frame is the first answer to, 0 none */
};
struct fv_rect {
    int32_t x, y, w, h;
};
struct fv_pointer {
    int32_t x, y;
    uint32_t visible;
};
struct fv_shape {
    uint32_t type; /* DXGI_OUTDUPL_POINTER_SHAPE_TYPE: 1 mono, 2 color, 4 masked color */
    uint32_t w, h, pitch;
    int32_t hot_x, hot_y;
};
struct fv_ping {
    uint64_t host_t;  /* host QPC, in host ticks */
    uint64_t guest_t; /* guest QPC when answered */
};
struct fv_mouse {
    int32_t x, y;
    uint32_t buttons; /* bit 0 left, 1 right, 2 middle */
    int32_t wheel;    /* WHEEL_DELTA units, 0 none */
};
struct fv_key {
    uint32_t scan;  /* set 1 scan code */
    uint32_t flags; /* bit 0 key up, bit 1 extended (E0) */
};
struct fv_mark {
    uint32_t id; /* never 0 */
    uint32_t reserved;
    uint64_t host_t; /* host QPC when the input was sent */
};
struct fv_ptrmode {
    uint32_t relative; /* 1: pointer hidden or clipped by the foreground program */
    uint32_t why;      /* bit 0 hidden, bit 1 clipped */
};
struct fv_capture {
    uint32_t up;
    uint32_t session;
    char desktop[32]; /* "Default", "Winlogon", ...; NUL-terminated */
};
struct fv_action {
    uint32_t what; /* 1 Ctrl+Alt+Del, 2 lock, 3 the Windows key */
    uint32_t reserved;
};
struct fv_view {
    uint32_t rdp; /* 1: RDP chosen by hand */
    uint32_t reserved;
};
struct fv_markack {
    uint32_t id;
    uint32_t reserved;
    uint64_t guest_t; /* guest QPC after the input before it was replayed */
};
#pragma pack(pop)

#endif
