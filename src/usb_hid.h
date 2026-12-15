/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * usb_hid.h - USB devices for the xHCI controller (dev_xhci.h): a HID tablet
 * (absolute pointer) and a HID boot keyboard.
 *
 * Included by vslop_core.h, before dev_xhci.h. A device here knows nothing
 * about the controller: it answers control requests on endpoint 0 and hands
 * out interrupt-IN reports, the way a USB device does on the wire.
 *
 *  - tablet: X and Y 0-32767 (absolute, so the guest's pointer can follow the
 *    host's without capturing it), three buttons and a wheel; a 6-byte report
 *    (buttons, X, Y, wheel) on interrupt endpoint 1 IN. Not a boot device.
 *  - keyboard: boot protocol keyboard (subclass 1, protocol 1), the standard
 *    8-byte report (modifiers, reserved, six key usages) on endpoint 1 IN; the
 *    guest's LED output report is accepted and ignored. Firmware (OVMF's
 *    UsbKbDxe) and every OS drive it.
 *
 * Both are high-speed USB 2.0 devices with one configuration, one interface
 * and one interrupt endpoint. Host input arrives through usb_tablet_*() and
 * usb_kbd_*() (any thread, under LOCK()); each change becomes a report in a
 * short queue, so a press and release between two guest polls are both seen.
 */

typedef struct UsbDev {
    const char *name;
    uint8_t speed;                 /* xHCI port speed ID: 1 full, 2 low, 3 high */
    uint8_t config;                /* SET_CONFIGURATION value, 0 = unconfigured */
    /* A control request; data has room for wLength bytes (OUT: holds them).
     * Returns the IN byte count (OUT: 0), or -1 to stall. */
    int (*control)(struct UsbDev *d, const uint8_t *setup, uint8_t *data);
    /* An interrupt IN transaction on endpoint `ep`: the report's length, or
     * -1 if there is nothing to send (NAK). */
    int (*int_in)(struct UsbDev *d, int ep, uint8_t *buf, int max);
    void (*reset)(struct UsbDev *d);   /* bus reset */
} UsbDev;

#define USB_REPQ 32
typedef struct {
    UsbDev u;
    int kind;                      /* 0 tablet, 1 keyboard */
    uint8_t protocol, idle;        /* HID SET_PROTOCOL / SET_IDLE */
    uint8_t leds;
    uint8_t rep[USB_REPQ][8];      /* reports waiting for the guest */
    int rn;
    uint8_t cur[8];                /* current state, as a report */
} UsbHid;

static UsbHid usb_tablet, usb_kbd;

/* ---- descriptors */
static const uint8_t USB_DEV_DESC[2][18] = {
    { 18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x27, 0x06, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1 },   /* tablet */
    { 18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x27, 0x06, 0x01, 0x00, 0x01, 0x01, 1, 4, 5, 1 },   /* keyboard */
};
static const uint8_t USB_TABLET_REPORT[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,       /* Generic Desktop, Mouse, Collection (Application) */
    0x09, 0x01, 0xA1, 0x00,                   /*   Pointer, Collection (Physical) */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03,       /*     Buttons 1-3 */
    0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,   /* 3 x 1 bit, Input (Data,Var,Abs) */
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,       /*     5 bits padding */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31,       /*     X, Y */
    0x15, 0x00, 0x26, 0xFF, 0x7F, 0x35, 0x00, 0x46, 0xFF, 0x7F,   /* 0-32767 */
    0x75, 0x10, 0x95, 0x02, 0x81, 0x02,       /*     2 x 16 bits, Input (Data,Var,Abs) */
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x35, 0x00, 0x45, 0x00,   /* Wheel -127..127 */
    0x75, 0x08, 0x95, 0x01, 0x81, 0x06,       /*     8 bits, Input (Data,Var,Rel) */
    0xC0, 0xC0,
};
static const uint8_t USB_KBD_REPORT[] = {     /* the HID specification's boot keyboard */
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,       /* Generic Desktop, Keyboard, Collection (Application) */
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,       /*   modifiers: 8 x 1 bit */
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,       /*   reserved byte */
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,   /* LEDs: 5 bits out */
    0x95, 0x01, 0x75, 0x03, 0x91, 0x01,       /*   padding */
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0xFF, 0x05, 0x07, 0x19, 0x00, 0x29, 0xFF, 0x81, 0x00,
    0xC0,                                     /*   six key usages, Input (Data,Array) */
};
static const char *const USB_STRINGS[] = { NULL, "VirtualSlop", "vslop USB Tablet", "1", "vslop USB Keyboard", "2" };

/* Configuration + interface + HID + endpoint descriptors (34 bytes). */
static int usb_hid_config_desc(const UsbHid *h, uint8_t *o)
{
    int kb = h->kind == 1;
    int rlen = kb ? (int)sizeof USB_KBD_REPORT : (int)sizeof USB_TABLET_REPORT;
    const uint8_t d[34] = {
        9, 2, 34, 0, 1, 1, 0, 0xA0, 50,                         /* config 1, bus powered, remote wakeup, 100 mA */
        9, 4, 0, 0, 1, 3, (uint8_t)(kb ? 1 : 0), (uint8_t)(kb ? 1 : 0), 0,   /* interface: HID */
        9, 0x21, 0x11, 0x01, 0, 1, 0x22, (uint8_t)rlen, 0,      /* HID 1.11, one report descriptor */
        7, 5, 0x81, 3, 8, 0, 4,                                 /* EP1 IN, interrupt, 8 bytes, every 1 ms (HS) */
    };
    memcpy(o, d, sizeof d);
    return (int)sizeof d;
}

/* ---- control requests */
static int usb_hid_control(UsbDev *d, const uint8_t *s, uint8_t *data)
{
    UsbHid *h = (UsbHid *)d;
    uint8_t rt = s[0], req = s[1];
    uint16_t val = (uint16_t)(s[2] | s[3] << 8), len = (uint16_t)(s[6] | s[7] << 8);
    uint8_t buf[256];
    int n = -1;
    switch ((rt << 8) | req) {
    case 0x8006: case 0x8106:                         /* GET_DESCRIPTOR (device / interface) */
        switch (val >> 8) {
        case 1: if (rt == 0x80) { memcpy(buf, USB_DEV_DESC[h->kind], 18); n = 18; } break;
        case 2: if (rt == 0x80) n = usb_hid_config_desc(h, buf); break;
        case 3: {                                     /* string */
            int i = val & 0xFF;
            if (!i) { buf[0] = 4; buf[1] = 3; buf[2] = 0x09; buf[3] = 0x04; n = 4; break; }
            if (i >= (int)(sizeof USB_STRINGS / sizeof USB_STRINGS[0])) break;
            const char *t = USB_STRINGS[i];
            n = 2;
            for (; *t && n < 254; t++) { buf[n++] = (uint8_t)*t; buf[n++] = 0; }
            buf[0] = (uint8_t)n; buf[1] = 3;
            break; }
        case 0x21: {                                  /* HID descriptor */
            uint8_t c[34]; usb_hid_config_desc(h, c);
            memcpy(buf, c + 18, 9); n = 9;
            break; }
        case 0x22:                                    /* report descriptor */
            if (h->kind) { memcpy(buf, USB_KBD_REPORT, sizeof USB_KBD_REPORT); n = (int)sizeof USB_KBD_REPORT; }
            else { memcpy(buf, USB_TABLET_REPORT, sizeof USB_TABLET_REPORT); n = (int)sizeof USB_TABLET_REPORT; }
            break;
        }
        break;
    case 0x8000: case 0x8100: case 0x8200:            /* GET_STATUS */
        buf[0] = buf[1] = 0; n = 2; break;
    case 0x0001: case 0x0101: case 0x0201:            /* CLEAR_FEATURE */
    case 0x0003: case 0x0103: case 0x0203:            /* SET_FEATURE */
        n = 0; break;
    case 0x0005: n = 0; break;                        /* SET_ADDRESS (the controller handles it) */
    case 0x8008: buf[0] = h->u.config; n = 1; break;  /* GET_CONFIGURATION */
    case 0x0009:                                      /* SET_CONFIGURATION */
        if ((val & 0xFF) > 1) break;
        h->u.config = (uint8_t)val; n = 0; break;
    case 0x810A: buf[0] = 0; n = 1; break;            /* GET_INTERFACE */
    case 0x010B: if (!val) n = 0; break;              /* SET_INTERFACE: alternate 0 only */
    case 0xA101:                                      /* HID GET_REPORT */
        memcpy(buf, h->cur, 8); n = h->kind ? 8 : 6; break;
    case 0xA102: buf[0] = h->idle; n = 1; break;      /* GET_IDLE */
    case 0xA103: buf[0] = h->protocol; n = 1; break;  /* GET_PROTOCOL */
    case 0x2109: if (h->kind && len) h->leds = data[0]; n = 0; break;  /* SET_REPORT (keyboard LEDs) */
    case 0x210A: h->idle = (uint8_t)(val >> 8); n = 0; break;          /* SET_IDLE */
    case 0x210B: h->protocol = (uint8_t)val; n = 0; break;             /* SET_PROTOCOL */
    }
    if (n > 0) { if (n > len) n = len; memcpy(data, buf, (size_t)n); }
    return n;
}

static int usb_hid_int_in(UsbDev *d, int ep, uint8_t *buf, int max)
{
    UsbHid *h = (UsbHid *)d;
    if (ep != 1 || !h->rn || !d->config) return -1;
    int n = h->kind ? 8 : 6;
    if (n > max) n = max;
    memcpy(buf, h->rep[0], (size_t)n);
    memmove(h->rep, h->rep + 1, (size_t)(--h->rn) * sizeof h->rep[0]);
    return n;
}

static void usb_hid_reset(UsbDev *d)
{
    UsbHid *h = (UsbHid *)d;
    d->config = 0;
    h->protocol = 1; h->idle = 0; h->rn = 0;
}

static void usb_hid_init(UsbHid *h, int kind)
{
    memset(h, 0, sizeof *h);
    h->kind = kind;
    h->u.name = kind ? "keyboard" : "tablet";
    h->u.speed = 3;
    h->u.control = usb_hid_control;
    h->u.int_in = usb_hid_int_in;
    h->u.reset = usb_hid_reset;
    usb_hid_reset(&h->u);
}

/* Queue the current state as a report. For the tablet a report that only
 * moves the pointer replaces a waiting one with the same buttons. */
static void usb_hid_queue(UsbHid *h)
{
    if (!h->kind && h->rn && h->rep[h->rn - 1][0] == h->cur[0] && !h->rep[h->rn - 1][5] && !h->cur[5]) {
        memcpy(h->rep[h->rn - 1], h->cur, 8);
        return;
    }
    if (h->rn == USB_REPQ) memmove(h->rep, h->rep + 1, (size_t)(--h->rn) * sizeof h->rep[0]);
    memcpy(h->rep[h->rn++], h->cur, 8);
}

/* ---- host input (any thread) */
static void kick(void);
static void xhci_input(void);   /* dev_xhci.h: deliver waiting reports soon */

/* Tablet: absolute position 0-32767 on each axis, buttons bit 0 left, 1
 * right, 2 middle; wheel: notches, positive = away from the user. */
MAYBE_UNUSED static void usb_tablet_event(int x, int y, int buttons, int wheel)
{
    x = x < 0 ? 0 : x > 32767 ? 32767 : x;
    y = y < 0 ? 0 : y > 32767 ? 32767 : y;
    wheel = wheel < -127 ? -127 : wheel > 127 ? 127 : wheel;
    LOCK();
    uint8_t *c = usb_tablet.cur;
    c[0] = (uint8_t)(buttons & 7);
    c[1] = L8(x); c[2] = H8(x); c[3] = L8(y); c[4] = H8(y);
    c[5] = (uint8_t)(int8_t)wheel;
    usb_hid_queue(&usb_tablet);
    c[5] = 0;
    UNLOCK();
    xhci_input();
}

/* Keyboard: a key by its scan code (set 1, as a PC keyboard sends it with
 * translation on; ext = it came after an E0h prefix) goes down or up. */
static uint8_t usb_usage_from_sc(uint8_t sc, int ext)
{
    static const uint8_t plain[0x59] = {
        0, 0x29, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x2E, 0x2A, 0x2B,   /* 00-0F */
        0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30, 0x28, 0xE0, 0x04, 0x16, /* 10-1F */
        0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34, 0x35, 0xE1, 0x31, 0x1D, 0x1B, 0x06, 0x19, /* 20-2F */
        0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xE5, 0x55, 0xE2, 0x2C, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, /* 30-3F */
        0x3F, 0x40, 0x41, 0x42, 0x43, 0x53, 0x47, 0x5F, 0x60, 0x61, 0x56, 0x5C, 0x5D, 0x5E, 0x57, 0x59, /* 40-4F */
        0x5A, 0x5B, 0x62, 0x63, 0x46, 0, 0x64, 0x44, 0x45,                                              /* 50-58 */
    };
    sc &= 0x7F;
    if (!ext) return sc < sizeof plain ? plain[sc] : 0;
    switch (sc) {
    case 0x1C: return 0x58; case 0x1D: return 0xE4; case 0x35: return 0x54; case 0x37: return 0x46;
    case 0x38: return 0xE6; case 0x47: return 0x4A; case 0x48: return 0x52; case 0x49: return 0x4B;
    case 0x4B: return 0x50; case 0x4D: return 0x4F; case 0x4F: return 0x4D; case 0x50: return 0x51;
    case 0x51: return 0x4E; case 0x52: return 0x49; case 0x53: return 0x4C; case 0x5B: return 0xE3;
    case 0x5C: return 0xE7; case 0x5D: return 0x65;
    }
    return 0;
}

static void usb_kbd_usage(uint8_t u, int down)   /* caller holds LOCK() */
{
    uint8_t *c = usb_kbd.cur;
    if (!u) return;
    if (u >= 0xE0) {
        uint8_t bit = (uint8_t)(1 << (u - 0xE0));
        uint8_t was = c[0];
        c[0] = down ? (uint8_t)(c[0] | bit) : (uint8_t)(c[0] & ~bit);
        if (c[0] == was) return;
    } else {
        int at = -1;
        for (int i = 2; i < 8; i++) if (c[i] == u) at = i;
        if (down) {
            if (at >= 0) return;          /* auto-repeat: the guest repeats on its own */
            for (int i = 2; i < 8 && at < 0; i++) if (!c[i]) at = i;
            if (at < 0) return;           /* six keys down already */
            c[at] = u;
        } else {
            if (at < 0) return;
            memmove(c + at, c + at + 1, (size_t)(7 - at));
            c[7] = 0;
        }
    }
    usb_hid_queue(&usb_kbd);
}

MAYBE_UNUSED static void usb_kbd_scan(uint8_t sc, int ext, int down)
{
    LOCK();
    usb_kbd_usage(usb_usage_from_sc(sc, ext), down);
    UNLOCK();
    xhci_input();
}

/* A BIOS key word (scan code << 8 | ASCII) as from kbd_push(): press and
 * release, with Shift or Ctrl around it if the character needs one. */
static uint8_t kbd_modifier(uint16_t key);
MAYBE_UNUSED static void usb_kbd_keyword(uint16_t key)
{
    uint8_t sc = H8(key), c = L8(key), mod = kbd_modifier(key);
    int ext = !c && sc >= 0x47 && sc <= 0x53 && sc != 0x4A && sc != 0x4C && sc != 0x4E;  /* gray keys */
    if (sc == 0x85) sc = 0x57;                  /* BIOS codes for F11/F12 */
    else if (sc == 0x86) sc = 0x58;
    uint8_t u = usb_usage_from_sc(sc, ext), m = mod ? usb_usage_from_sc(mod, 0) : 0;
    if (!u) return;
    LOCK();
    usb_kbd_usage(m, 1);
    usb_kbd_usage(u, 1);
    usb_kbd_usage(u, 0);
    usb_kbd_usage(m, 0);
    UNLOCK();
    xhci_input();
}
MAYBE_UNUSED static int usb_kbd_pending(void) { LOCK(); int n = usb_kbd.rn; UNLOCK(); return n; }
