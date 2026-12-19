/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vnc.h - "-vnc [ADDR:]PORT[,password=FILE]": the VM's screen, keyboard and
 * pointer over VNC (the RFB protocol, RFC 6143), for any VNC viewer.
 * Written from RFC 6143 and the community RFB extension notes for the
 * pseudo-encodings below; no code from other servers.
 *
 * What a viewer gets:
 *  - RFB 3.8 (3.7 and 3.3 accepted), security None, or VNC authentication
 *    with a password file.
 *  - the framebuffer from src/dev/dev_display.c (text mode, mode 13h, the
 *    VGA's linear modes, virtio-gpu), as Raw or Hextile (Hextile tiles are
 *    sent either as one colour or raw: simple, and a large gain on flat
 *    areas). Only what changed is sent: the server keeps the last picture
 *    it sent and compares 16x16 tiles.
 *  - any true-colour pixel format the viewer asks for (8, 16 or 32 bits
 *    per pixel, either byte order); colour maps are refused.
 *  - DesktopSize (pseudo-encoding -223): the guest changes resolution, the
 *    viewer's window follows. A viewer without it keeps its first size
 *    (the picture is cut or padded).
 *  - keys: with the QEMU extended key event (pseudo-encoding -258), the
 *    viewer sends PC scan codes and the guest's own layout applies (best:
 *    TigerVNC, Remmina, gvncviewer, virt-viewer). Otherwise X keysyms
 *    become the key that types them in the -kbd layout (core/kbd_layout.h),
 *    with the viewer's Shift/AltGr passed through.
 *    Keys go where the window's go (core/input.h): virtio or USB keyboard
 *    when the guest drives one, else PS/2.
 *  - pointer: absolute, through the virtio or USB tablet (-virtio-input,
 *    -usb) when there is one, else as relative PS/2 movements.
 *  - not: clipboard (ClientCutText is read and dropped), audio, resizing
 *    the guest from the viewer (SetDesktopSize), colour maps, ZRLE/Tight.
 *
 * Security (SECURITY.md "VNC"). A viewer has the machine's keyboard and
 * screen: it can do anything a person at the console can.
 *  - 127.0.0.1 unless an address is given; any other address needs
 *    ,password=FILE as well (else vslop refuses to start). So does a
 *    passwordless listener while -net user,host is on: the guest then
 *    reaches this machine's 127.0.0.1 as 10.0.2.2 and would get the
 *    keyboard and screen (AUD-10). The password is
 *    the file's first line, 1-8 characters (the protocol uses 8; longer is
 *    refused rather than cut). VNC authentication is a DES challenge -
 *    weak: it keeps out a casual connection, not an attacker who can see
 *    the traffic or try passwords offline, and the picture and keys are
 *    not encrypted. Across machines, use an SSH tunnel to 127.0.0.1.
 *  - at most VNC_MAX_CLIENTS viewers at once; more are closed at once. A
 *    wrong password costs the viewer 1 s and its connection.
 *  - the viewer's messages are parsed by vnc_feed() (fuzzed:
 *    tests/fuzz/fuzz_vnc.c) with fixed buffers: a message is at most
 *    VNC_IN_MAX bytes; SetEncodings lists and cut text of any length are
 *    walked through, not stored; an unknown message type ends the
 *    connection. Rectangles requested outside the screen are clipped.
 *  - the listening socket is made before the process sandbox applies
 *    (Landlock refuses new TCP listeners after it); the viewers' threads
 *    only accept, read, write and read the screen.
 *
 * Threads: one listener thread, one thread per viewer. A viewer's thread
 * takes the device lock only to hand an input event to the machine and
 * inside display_render(); sends happen without it.
 */
#ifndef VSLOP_CTL_VNC_H
#define VSLOP_CTL_VNC_H
#include "core/base.h"

#define VNC_MAX_CLIENTS 2
#define VNC_IN_MAX      64          /* the longest fixed-size client message we buffer */
#define VNC_ENC_KEEP    32          /* encodings of a SetEncodings list looked at (the rest skipped) */

enum { VNC_ENC_RAW = 0, VNC_ENC_HEXTILE = 5, VNC_ENC_DESKTOP_SIZE = -223, VNC_ENC_QEMU_KEY = -258 };

typedef struct {
    uint8_t bpp, depth, big_endian, true_colour;
    uint16_t rmax, gmax, bmax;
    uint8_t rshift, gshift, bshift;
} VncPixFmt;

/* One viewer's protocol state (no sockets: vnc_feed() takes bytes, the
 * callbacks act). */
typedef struct VncConn VncConn;
typedef struct {
    int  (*send)(VncConn *c, const void *p, size_t n);           /* 1 = sent */
    void (*key)(VncConn *c, int down, uint32_t keysym);
    void (*qkey)(VncConn *c, int down, uint32_t keysym, uint32_t keycode);   /* QEMU extended key event */
    void (*pointer)(VncConn *c, int buttons, int x, int y);
    void (*init)(VncConn *c, int *w, int *h);                    /* the screen's size for ServerInit */
} VncOps;
enum { VS_VERSION, VS_SECTYPE, VS_AUTH, VS_INIT, VS_MSG, VS_CLOSED };
struct VncConn {
    const VncOps *ops;
    void *ctx;
    int st;
    int minor;                       /* 3, 7 or 8: the version agreed */
    int need_auth;                   /* a password is set: VNC authentication */
    uint8_t key[8];                  /* the password as the DES key */
    uint8_t chal[16];
    uint8_t in[VNC_IN_MAX];          /* a message being collected */
    uint32_t in_n;
    uint32_t enc_left;               /* SetEncodings: entries still to come */
    uint32_t enc_seen;
    uint32_t skip;                   /* ClientCutText: bytes still to drop */
    /* what the viewer asked for */
    VncPixFmt pf;
    int hextile, desktop_size, qemu_key;
    int update_wanted, update_full;
    int ux, uy, uw, uh;              /* the last request's rectangle */
    int auth_failed;
    char why[96];                    /* VS_CLOSED: the reason */
};

/* Start a connection: the server's version string goes out. */
void vnc_conn_init(VncConn *c, const VncOps *ops, void *ctx, const char *password);
/* n bytes from the viewer. 1 = go on, 0 = close (c->why says why). */
int vnc_feed(VncConn *c, const uint8_t *p, size_t n);
/* One pixel (0x00RRGGBB) in the viewer's format into out; its size in bytes. */
int vnc_pixel(const VncPixFmt *pf, uint32_t rgb, uint8_t *out);
/* A framebuffer update with the rectangles of cur (w x h) that differ from
 * prev (pw x ph; NULL or another size: all of it) within the viewer's last
 * request; DesktopSize first when the size changed and the viewer knows it.
 * Sent through ops->send. 1 = sent (or nothing to send), 0 = the send failed. */
int vnc_send_update(VncConn *c, const uint32_t *cur, int w, int h, const uint32_t *prev, int pw, int ph, int *sent_any);

/* An X keysym as the PC key (set 1 make code, *ext = E0 prefix) that
 * types it in the -kbd layout; 0 = none. */
uint8_t vnc_keysym_scan(uint32_t ks, int *ext);
/* DES, encrypting one block (ECB), as VNC authentication uses it */
void vnc_des_encrypt(const uint8_t key[8], const uint8_t in[8], uint8_t out[8]);

/* -vnc's value; 1 = ok, else err */
int vnc_parse_opt(const char *v, char *err, size_t errn);
/* 1 = a password is required for this configuration: none given while
 * -net user,host lets the guest reach 127.0.0.1 (AUD-10); err says why. */
int vnc_pw_required(const char *password, char *err, size_t errn);
/* After the options: read the password, listen, start the thread (dies on
 * failure). Before the sandbox applies. */
void vnc_start(void);
extern int g_vnc_on;
#define VNC_USAGE \
    "  -vnc [ADDR:]PORT[,password=FILE]  the screen, keyboard and mouse over VNC (any\n" \
    "            viewer; 127.0.0.1 unless ADDR given, and another ADDR needs a password:\n" \
    "            FILE's first line, up to 8 characters). VNC's password check is weak\n" \
    "            and nothing is encrypted: across machines use an SSH tunnel\n"

#endif /* VSLOP_CTL_VNC_H */
