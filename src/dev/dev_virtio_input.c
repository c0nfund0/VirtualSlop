/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_input.c - see dev_virtio_input.h. */
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio.h"
#include "dev/dev_pci.h"
#include "dev/i8042.h"
#include "dev/dev_nvme.h"

#define VIN_QSIZE       64
#define VIN_CFG_LEN     136u         /* select, subsel, size, reserved[5], u[128] */
enum { VQ_EVENT, VQ_STATUS, VIN_NQ };
enum { VIN_KBD, VIN_TAB, VIN_NDEV };

/* configuration select values (virtio 1.2, 5.8.5) */
enum { CFG_UNSET = 0, CFG_ID_NAME = 1, CFG_ID_SERIAL = 2, CFG_ID_DEVIDS = 3, CFG_PROP_BITS = 0x10,
       CFG_EV_BITS = 0x11, CFG_ABS_INFO = 0x12 };
/* Linux input event types and codes (the virtio-input event format is evdev's) */
enum { EV_SYN = 0, EV_KEY = 1, EV_REL = 2, EV_ABS = 3, EV_LED = 0x11, EV_REP = 0x14 };
#define SYN_REPORT  0
#define REL_WHEEL   8
#define ABS_X       0
#define ABS_Y       1
#define BTN_LEFT    0x110
#define BTN_RIGHT   0x111
#define BTN_MIDDLE  0x112
#define KEY_CODES   0x300            /* KEY_CNT: the held bitmap's size */
#define BUS_VIRTUAL 0x06

#ifndef VINPUT_DEFAULT
#define VINPUT_DEFAULT 0   /* 1: a test build with -virtio-input on by default */
#endif
int g_vinput = VINPUT_DEFAULT;

typedef struct { uint16_t type, code; uint32_t value; } VinEv;
typedef struct {
    VirtioDev v;
    int posted;                        /* the driver has offered event buffers since the last reset */
    VinEv q[VIN_PENDING];              /* events for the guest, oldest at qr */
    uint32_t qr, qw;
    uint64_t dropped, delivered;
    /* keyboard: keys pressed as queued (their releases always have room) */
    uint8_t held[KEY_CODES / 8];
    uint32_t nheld;
    /* tablet: the state as last queued */
    int tx, ty, tb;
} Vin;
static Vin vin[VIN_NDEV];
static VioChain vin_ch;              /* under LOCK(), for either device */
static atom_t vin_waiting;           /* events queued since the last vin_poll() */
static uint8_t vin_keybits[KEY_CODES / 8];   /* the codes vin_code_from_sc() can give */

static int vin_running(const Vin *d)
{
    return g_vinput && d->v.pci && (d->v.status & VIRTIO_S_DRIVER_OK) && !(d->v.status & VIRTIO_S_NEEDS_RST) &&
           vio_dma_ok(&d->v) && d->v.q[VQ_EVENT].enabled;
}
static int vin_active(const Vin *d) { return vin_running(d) && d->posted; }

/* ---- the scan code -> Linux key code table */
uint16_t vin_code_from_sc(uint8_t sc, int ext)
{
    sc &= 0x7F;
    if (!ext) {
        if (sc >= 0x01 && sc <= 0x53) return sc;           /* Esc .. keypad '.': the same numbers */
        switch (sc) {
        case 0x54: return 99;                              /* Alt+PrintScreen: SysRq */
        case 0x56: return 86;                              /* KEY_102ND (< > |) */
        case 0x57: return 87;                              /* F11 */
        case 0x58: return 88;                              /* F12 */
        case 0x70: return 93;                              /* Katakana/Hiragana */
        case 0x73: return 89;                              /* RO */
        case 0x79: return 92;                              /* Henkan */
        case 0x7B: return 94;                              /* Muhenkan */
        case 0x7D: return 124;                             /* Yen */
        }
        return 0;
    }
    switch (sc) {
    case 0x1C: return 96;  case 0x1D: return 97;  case 0x35: return 98;  case 0x37: return 99;   /* KP Enter, RCtrl, KP /, PrtSc */
    case 0x38: return 100; case 0x47: return 102; case 0x48: return 103; case 0x49: return 104;  /* RAlt, Home, Up, PgUp */
    case 0x4B: return 105; case 0x4D: return 106; case 0x4F: return 107; case 0x50: return 108;  /* Left, Right, End, Down */
    case 0x51: return 109; case 0x52: return 110; case 0x53: return 111;                         /* PgDn, Ins, Del */
    case 0x5B: return 125; case 0x5C: return 126; case 0x5D: return 127;                         /* LWin, RWin, Menu */
    }
    return 0;
}

/* ---- the configuration space: the driver writes select and subsel */
static void put_str(uint8_t *u, uint8_t *size, const char *s)
{
    size_t n = strlen(s);
    memcpy(u, s, n);
    *size = (uint8_t)n;
}
static void bits_set(uint8_t *u, unsigned bit) { u[bit / 8] |= (uint8_t)(1u << (bit % 8)); }
/* size = the bitmap's length up to its last non-zero byte */
static uint8_t bits_size(const uint8_t *u, unsigned n)
{
    while (n && !u[n - 1]) n--;
    return (uint8_t)n;
}
static void vin_cfg_update(Vin *d)
{
    uint8_t *c = d->v.devcfg, sel = c[0], sub = c[1], *u = c + 8, size = 0;
    int kbd = d == &vin[VIN_KBD];
    memset(c + 2, 0, VIN_CFG_LEN - 2);
    switch (sel) {
    case CFG_ID_NAME:
        if (!sub) put_str(u, &size, kbd ? "vslop virtio keyboard" : "vslop virtio tablet");
        break;
    case CFG_ID_SERIAL:
        if (!sub) put_str(u, &size, kbd ? "vslop-kbd-0" : "vslop-tablet-0");
        break;
    case CFG_ID_DEVIDS:
        if (!sub) {
            u[0] = BUS_VIRTUAL; u[1] = 0;              /* bustype */
            u[2] = 0xF4; u[3] = 0x1A;                  /* vendor 1AF4h */
            u[4] = kbd ? 1 : 3; u[5] = 0;              /* product */
            u[6] = 1; u[7] = 0;                        /* version */
            size = 8;
        }
        break;
    case CFG_PROP_BITS:
        break;                                         /* none */
    case CFG_EV_BITS:
        switch (sub) {
        case EV_SYN: bits_set(u, SYN_REPORT); size = 1; break;
        case EV_KEY:
            if (kbd) memcpy(u, vin_keybits, sizeof vin_keybits);   /* 96 of the 128 bytes */
            else { bits_set(u, BTN_LEFT); bits_set(u, BTN_RIGHT); bits_set(u, BTN_MIDDLE); }
            size = bits_size(u, 128);
            break;
        case EV_REL: if (!kbd) { bits_set(u, REL_WHEEL); size = bits_size(u, 128); } break;
        case EV_ABS: if (!kbd) { bits_set(u, ABS_X); bits_set(u, ABS_Y); size = 1; } break;
        case EV_LED: if (kbd) { u[0] = 7; size = 1; } break;   /* Num, Caps, Scroll Lock */
        case EV_REP: if (kbd) size = 1; break;         /* any size: the guest repeats keys itself */
        }
        break;
    case CFG_ABS_INFO:
        if (!kbd && (sub == ABS_X || sub == ABS_Y)) {
            memset(u, 0, 20);                          /* min 0, fuzz, flat, res 0 */
            u[4] = 0xFF; u[5] = 0x7F;                  /* max 32767 */
            size = 20;
        }
        break;
    default: break;
    }
    c[2] = size;
}
static void vin_cfg_write(VirtioDev *v, uint32_t off, int sz, uint64_t val)
{
    Vin *d = (Vin *)v->ctx;
    int changed = 0;
    for (int i = 0; i < sz; i++) {
        uint32_t o = off + (uint32_t)i;
        if (o > 1) continue;                           /* only select and subsel are the driver's */
        v->devcfg[o] = (uint8_t)(val >> (8 * i));
        changed = 1;
    }
    if (changed) vin_cfg_update(d);
}

/* ---- events to the guest (under LOCK()) */
static uint32_t vin_room(const Vin *d) { return VIN_PENDING - (d->qw - d->qr); }
static void vin_put(Vin *d, uint16_t type, uint16_t code, uint32_t value)
{
    VinEv *e = &d->q[d->qw++ % VIN_PENDING];
    e->type = type; e->code = code; e->value = value;
}
/* Hand waiting events to the driver's buffers, one per buffer. */
static void vin_flush(Vin *d)
{
    int any = 0;
    if (!vin_running(d)) return;
    for (int k = 0; k < VIN_QSIZE && d->qr != d->qw; k++) {
        int r = virtq_pop(&d->v, VQ_EVENT, &vin_ch);
        if (r <= 0) break;
        d->posted = 1;
        uint32_t w = 0;
        if (vin_ch.wr_len >= 8) {
            const VinEv *e = &d->q[d->qr % VIN_PENDING];
            uint8_t m[8] = { L8(e->type), H8(e->type), L8(e->code), H8(e->code),
                             (uint8_t)e->value, (uint8_t)(e->value >> 8), (uint8_t)(e->value >> 16), (uint8_t)(e->value >> 24) };
            if (vio_write(&d->v, &vin_ch, 0, m, 8) == 8) { w = 8; d->qr++; d->delivered++; }
        }
        virtq_push_id(&d->v, VQ_EVENT, vin_ch.head, w);   /* too small or not writable: back empty, the event stays */
        any = 1;
    }
    if (any) virtq_kick_guest(&d->v, VQ_EVENT);
}
/* Status buffers (LED changes from the driver): taken back unread. */
static void vin_status(Vin *d)
{
    int any = 0;
    if (!vin_running(d)) return;
    for (int k = 0; k < VIN_QSIZE; k++) {
        int r = virtq_pop(&d->v, VQ_STATUS, &vin_ch);
        if (r <= 0) break;
        virtq_push_id(&d->v, VQ_STATUS, vin_ch.head, 0);
        any = 1;
    }
    if (any) virtq_kick_guest(&d->v, VQ_STATUS);
}

static void vin_notify(VirtioDev *v, int q)
{
    Vin *d = (Vin *)v->ctx;
    if (q == VQ_EVENT) {
        if (vin_running(d) && virtq_avail_n(v, VQ_EVENT)) d->posted = 1;
        vin_flush(d);
    } else if (q == VQ_STATUS) vin_status(d);
}

void vin_poll(void)
{
    if (!g_vinput || !ATOM_XCHG(&vin_waiting, 0)) return;
    for (int i = 0; i < VIN_NDEV; i++) vin_flush(&vin[i]);
}
static void vin_queued(void) { ATOM_XCHG(&vin_waiting, 1); kick(); }

/* ---- host input */
int vin_kbd_active(void) { LOCK(); int a = vin_active(&vin[VIN_KBD]); UNLOCK(); return a; }
int vin_tablet_active(void) { LOCK(); int a = vin_active(&vin[VIN_TAB]); UNLOCK(); return a; }
int vin_kbd_pending(void) { LOCK(); int n = (int)(vin[VIN_KBD].qw - vin[VIN_KBD].qr); UNLOCK(); return n; }

/* One key by Linux code; caller holds LOCK(). A press needs room for itself
 * and for the release of every key held, its own included. */
static int vin_code(uint16_t code, int down)
{
    Vin *d = &vin[VIN_KBD];
    if (!code || code >= KEY_CODES) return 0;
    int was = d->held[code / 8] >> (code % 8) & 1;
    if (was == !!down) return 0;                       /* auto-repeat or a stray release: the guest repeats itself */
    if (down && vin_room(d) < 2u * (d->nheld + 2)) { d->dropped++; return 0; }
    if (!down && vin_room(d) < 2) { d->dropped++; return 0; }   /* cannot happen: kept free above */
    vin_put(d, EV_KEY, code, down ? 1 : 0);
    vin_put(d, EV_SYN, SYN_REPORT, 0);
    if (down) { d->held[code / 8] |= (uint8_t)(1u << (code % 8)); d->nheld++; }
    else { d->held[code / 8] &= (uint8_t)~(1u << (code % 8)); d->nheld--; }
    return 1;
}
void vin_key(uint8_t sc, int ext, int down)
{
    if (!g_vinput) return;
    LOCK();
    int q = vin_code(vin_code_from_sc(sc, ext), down);
    UNLOCK();
    if (q) vin_queued();
}
void vin_keyword(uint16_t key)
{
    if (!g_vinput) return;
    uint8_t sc = H8(key), c = L8(key), mod = kbd_modifier(key);
    int ext = !c && sc >= 0x47 && sc <= 0x53 && sc != 0x4A && sc != 0x4C && sc != 0x4E;   /* gray keys */
    if (sc == 0x85) sc = 0x57;                          /* BIOS codes for F11/F12 */
    else if (sc == 0x86) sc = 0x58;
    uint16_t k = vin_code_from_sc(sc, ext), m = mod ? vin_code_from_sc(mod, 0) : 0;
    if (!k) return;
    LOCK();
    int q = 0;
    if (m) q |= vin_code(m, 1);
    q |= vin_code(k, 1);
    q |= vin_code(k, 0);
    if (m) q |= vin_code(m, 0);
    UNLOCK();
    if (q) vin_queued();
}
void vin_tablet(int x, int y, int buttons, int wheel)
{
    if (!g_vinput) return;
    x = x < 0 ? 0 : x > 32767 ? 32767 : x;
    y = y < 0 ? 0 : y > 32767 ? 32767 : y;
    wheel = wheel < -127 ? -127 : wheel > 127 ? 127 : wheel;
    buttons &= 7;
    LOCK();
    Vin *d = &vin[VIN_TAB];
    static const uint16_t btn[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
    uint32_t need = 1 + (x != d->tx) + (y != d->ty) + (wheel != 0);
    for (int i = 0; i < 3; i++) need += ((buttons ^ d->tb) >> i) & 1;
    int q = 0;
    if (need == 1) { }                                  /* nothing changed */
    else if (vin_room(d) < need) d->dropped++;          /* the state is sent whole with the next event */
    else {
        if (x != d->tx) vin_put(d, EV_ABS, ABS_X, (uint32_t)x);
        if (y != d->ty) vin_put(d, EV_ABS, ABS_Y, (uint32_t)y);
        for (int i = 0; i < 3; i++)
            if (((buttons ^ d->tb) >> i) & 1) vin_put(d, EV_KEY, btn[i], (uint32_t)((buttons >> i) & 1));
        if (wheel) vin_put(d, EV_REL, REL_WHEEL, (uint32_t)(int32_t)wheel);
        vin_put(d, EV_SYN, SYN_REPORT, 0);
        d->tx = x; d->ty = y; d->tb = buttons;
        q = 1;
    }
    UNLOCK();
    if (q) vin_queued();
}

void vin_stat(char *out, size_t n)
{
    LOCK();
    const Vin *k = &vin[VIN_KBD], *t = &vin[VIN_TAB];
    snprintf(out, n, "virtio-input: keyboard %s (%u waiting, %llu sent, %llu dropped), tablet %s (%u waiting, %llu sent, %llu dropped)",
             vin_active(k) ? "read by the guest" : "idle", (unsigned)(k->qw - k->qr), (unsigned long long)k->delivered,
             (unsigned long long)k->dropped, vin_active(t) ? "read by the guest" : "idle", (unsigned)(t->qw - t->qr),
             (unsigned long long)t->delivered, (unsigned long long)t->dropped);
    UNLOCK();
}

/* ---- device set-up */
static void vin_dev_reset(VirtioDev *v)
{
    Vin *d = (Vin *)v->ctx;
    d->posted = 0;
    d->qr = d->qw = 0;
    memset(d->held, 0, sizeof d->held);
    d->nheld = 0;
    d->tx = d->ty = -1;   /* the first tablet event sends both axes */
    d->tb = 0;
    v->devcfg[0] = v->devcfg[1] = 0;
    vin_cfg_update(d);
}
static void vin_pci_add_kbd(void) { virtio_pci_add(&vin[VIN_KBD].v); }
static void vin_pci_add_tab(void) { virtio_pci_add(&vin[VIN_TAB].v); }

void virtio_input_register(void)
{
    if (!g_vinput) return;
    memset(vin_keybits, 0, sizeof vin_keybits);
    for (int ext = 0; ext < 2; ext++)
        for (int sc = 1; sc < 0x80; sc++) {
            uint16_t c = vin_code_from_sc((uint8_t)sc, ext);
            if (c) bits_set(vin_keybits, c);
        }
    for (int i = 0; i < VIN_NDEV; i++) {
        Vin *d = &vin[i];
        VirtioDev *v = &d->v;
        /* the keyboard's 10h is NVMe's when it is there (dev_virtio_input.h) */
        v->slot = i == VIN_TAB ? VIN_SLOT_TAB : nvme_present() ? VIN_SLOT_KBD_NVME : VIN_SLOT_KBD;
        v->virtio_id = 18;
        v->class_rev = 0x09800001u;                    /* input device, other */
        v->bar = 0;
        v->nq = VIN_NQ;
        v->qmax[VQ_EVENT] = v->qmax[VQ_STATUS] = VIN_QSIZE;
        v->dev_features = 0;
        memset(v->devcfg, 0, sizeof v->devcfg);
        v->devcfg_len = VIN_CFG_LEN;
        v->queue_notify = vin_notify;
        v->devcfg_write = vin_cfg_write;
        v->dev_reset = vin_dev_reset;
        v->ctx = d;
        vin_dev_reset(v);
        virtio_register(v);
    }
    pci_add_device(vin_pci_add_kbd);
    pci_add_device(vin_pci_add_tab);
}

/* ---------------------------------------------------------- snapshot
 * Both devices: the transport (with select/subsel and the answer in the
 * configuration bytes), whether buffers were posted, the keys held, the
 * tablet's state and the events waiting. */
void snap_save_vin(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_vinput != 0));
    if (g_vinput) {
        LOCK();
        for (int i = 0; i < VIN_NDEV; i++) {
            const Vin *d = &vin[i];
            snap_put_vio(&b, &d->v);
            snap_pu8(&b, (uint8_t)d->posted);
            snap_put(&b, d->held, sizeof d->held);
            snap_pu32(&b, (uint32_t)d->tx); snap_pu32(&b, (uint32_t)d->ty); snap_pu8(&b, (uint8_t)d->tb);
            uint32_t n = d->qw - d->qr;
            snap_pu32(&b, n);
            for (uint32_t k = 0; k < n; k++) {
                const VinEv *e = &d->q[(d->qr + k) % VIN_PENDING];
                snap_pu16(&b, e->type); snap_pu16(&b, e->code); snap_pu32(&b, e->value);
            }
        }
        UNLOCK();
    }
    snap_section(out, SNAP_T_VIN, &b);
}
int snap_load_vin(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_vinput != 0)) return snap_fail("the snapshot was taken %s -virtio-input; this machine is %s it",
                                                      present ? "with" : "without", g_vinput ? "with" : "without");
    if (!present) return 1;
    typedef struct { VirtioDev v; uint8_t posted, tb; uint8_t held[KEY_CODES / 8]; uint32_t nheld, tx, ty, n; VinEv q[VIN_PENDING]; } Staged;
    Staged *s = (Staged *)calloc(VIN_NDEV, sizeof *s);
    if (!s) return snap_fail("out of memory");
    int ok = 1;
    for (int i = 0; ok && i < VIN_NDEV; i++) {
        Staged *t = &s[i];
        ok = snap_get_vio(r, &t->v, &vin[i].v) && snap_gu8(r, &t->posted) && snap_get(r, t->held, sizeof t->held) &&
             snap_gu32(r, &t->tx) && snap_gu32(r, &t->ty) && snap_gu8(r, &t->tb) && snap_gu32(r, &t->n) && t->n <= VIN_PENDING;
        for (uint32_t k = 0; ok && k < t->n; k++)
            ok = snap_gu16(r, &t->q[k].type) && snap_gu16(r, &t->q[k].code) && snap_gu32(r, &t->q[k].value);
        if (!ok) break;
        if (i == VIN_KBD) { t->held[0] &= 0xFE; for (unsigned b = 0; b < KEY_CODES; b++) t->nheld += t->held[b / 8] >> (b % 8) & 1; }
        else memset(t->held, 0, sizeof t->held);
        /* the tablet's last values are compared only, so any number is safe;
         * keys: a press needs room for every held key's release */
        if (2u * t->nheld > VIN_PENDING) ok = snap_fail("the snapshot's virtio keyboard is damaged");
    }
    if (ok && apply) {
        LOCK();
        for (int i = 0; i < VIN_NDEV; i++) {
            Vin *d = &vin[i];
            const Staged *t = &s[i];
            snap_vio_apply(&d->v, &t->v);
            d->posted = t->posted != 0;
            memcpy(d->held, t->held, sizeof d->held);
            d->nheld = t->nheld;
            d->tx = (int)t->tx; d->ty = (int)t->ty; d->tb = t->tb & 7;
            d->qr = 0; d->qw = t->n;
            memcpy(d->q, t->q, t->n * sizeof t->q[0]);
        }
        UNLOCK();
        vin_queued();
    }
    free(s);
    return ok;
}
