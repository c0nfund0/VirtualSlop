/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_usb.h - the host's USB devices as usbipd-win reports them, and
 * the bus ID of each "usb-device" entry of a VM (manager_core.h MgrUsb):
 *   - mgr_usbipd_state_parse(): the JSON of "usbipd state" (usbipd-win
 *     2.2.0 and later) into a list of MgrUsbHost;
 *   - mgr_usb_resolve(): for each usb-device entry, the one connected
 *     device with its VID:PID (and serial), or a note why there is none;
 *   - mgr_usb_clean(): a string from outside made safe to show.
 *
 * Plain C, no Windows calls (tests/test_manager.c, fuzz target usbipd).
 *
 * Attacker (SECURITY.md "Host USB devices in vslop-manager"): the text
 * usbipd prints is a local program's output, but it carries strings that
 * come from the USB devices themselves (a device's description, its
 * serial number inside the instance ID), and a program named usbipd could
 * be anything. So: the input is bounded (MGR_USBIPD_MAX bytes), the JSON
 * reader is a small recursive one with a depth limit and no allocation,
 * every string has a fixed buffer (longer ones are cut, at a UTF-8
 * boundary), at most MGR_USBIPD_DEVS devices are kept, malformed JSON is
 * refused as a whole (no half-read list), and every string shown passes
 * mgr_usb_clean(): control characters (C0, DEL, C1) and the bidirectional
 * overrides become '?'. A bus ID, VID, PID or serial that is not well
 * formed leaves that device out.
 */
#ifndef MANAGER_USB_H
#define MANAGER_USB_H
#include "manager_core.h"

#define MGR_USBIPD_MAX   (256u << 10)  /* bytes of usbipd output read */
#define MGR_USBIPD_DEVS  64            /* devices kept */
#define MGR_USBIPD_DEPTH 16            /* JSON nesting */
#define MGR_USB_DESC     128

/* Getting usbipd-win (its winget package: microsoft/winget-pkgs
 * manifests/d/dorssel/usbipd-win), shown wherever it is missing: the
 * manager's USB page, the VM window's USB menu, "vslop usb" */
#define MGR_USBIPD_WINGET_ID "dorssel.usbipd-win"
#define MGR_USBIPD_WINGET    "winget install --exact --id " MGR_USBIPD_WINGET_ID
#define MGR_USBIPD_URL       "https://github.com/dorssel/usbipd-win/releases"
#define MGR_USBIPD_HOWTO     MGR_USBIPD_WINGET ", or the .msi from " MGR_USBIPD_URL
#define MGR_USBIPD_STEPS     "Manual install of usbipd-win:\n1. On " MGR_USBIPD_URL ", under the newest release's Assets, " \
                             "download the .msi file.\n2. Run it (Windows asks for administrator rights).\n" \
                             "3. Come back and press Check again (or open the USB menu again)."

typedef struct MgrUsbHost {
    char busid[MGR_USB_BUSID];         /* empty: known to usbipd but not plugged in */
    char vid[5], pid[5];               /* lower-case hex; empty: not a USB\VID_x&PID_y instance */
    char serial[MGR_USB_SERIAL + 1];   /* from the instance ID; empty: none (Windows made the ID) */
    char desc[MGR_USB_DESC];           /* cleaned (mgr_usb_clean) */
    int shared;                        /* bound: "PersistedGuid" is set */
    int attached;                      /* a client has it now: "ClientIPAddress" is set */
} MgrUsbHost;

/* s made safe to show, in place: valid UTF-8 kept, but C0/DEL/C1 controls,
 * U+200E/F, U+202A-202E, U+2066-2069 and invalid bytes become '?' */
static void mgr_usb_clean(char *s)
{
    size_t n = strlen(s), o = 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i];
        size_t l = cfg_utf8_len((const unsigned char *)s + i, n - i);
        uint32_t cp = 0;
        if (l == 2) cp = (uint32_t)(c & 0x1F) << 6 | ((unsigned char)s[i + 1] & 0x3F);
        if (l == 3) cp = (uint32_t)(c & 0x0F) << 12 | (uint32_t)((unsigned char)s[i + 1] & 0x3F) << 6 | ((unsigned char)s[i + 2] & 0x3F);
        if (!l || c < 0x20 || c == 0x7F || (cp >= 0x80 && cp <= 0x9F) || cp == 0x200E || cp == 0x200F ||
            (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) {
            s[o++] = '?';
            i += l ? l : 1;
            continue;
        }
        memmove(s + o, s + i, l);
        o += l; i += l;
    }
    s[o] = 0;
}

/* ASCII letters without case (no strcasecmp in MSVC): 0 = equal; n bytes, or all with n = (size_t)-1 */
static int mgr_ascii_ncmp(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x != y || !x) return x - y;
    }
    return 0;
}

/* ------------------------------------------------------------ JSON */
typedef struct { const char *p, *e; int depth; } MgrJson;
static void mgr_json_ws(MgrJson *j) { while (j->p < j->e && strchr(" \t\r\n", *j->p) && *j->p) j->p++; }
static int mgr_json_lit(MgrJson *j, const char *w)
{
    size_t l = strlen(w);
    if ((size_t)(j->e - j->p) < l || memcmp(j->p, w, l)) return 0;
    j->p += l;
    return 1;
}
static int mgr_json_hex4(const char *p, uint32_t *v)
{
    *v = 0;
    for (int i = 0; i < 4; i++) {
        int c = (unsigned char)p[i], d = isdigit(c) ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        *v = *v << 4 | (uint32_t)d;
    }
    return 1;
}
/* a string (j->p at its quote) into out (cut to outn - 1 bytes at a
 * character boundary; out NULL: skipped). 1 = ok. */
static int mgr_json_str(MgrJson *j, char *out, size_t outn)
{
    size_t o = 0;
    int full = 0;
    if (j->p >= j->e || *j->p != '"') return 0;
    j->p++;
    while (j->p < j->e && *j->p != '"') {
        unsigned char c = (unsigned char)*j->p;
        char u[4];
        size_t ul = 1;
        if (c < 0x20) return 0;
        if (c == '\\') {
            if (j->e - j->p < 2) return 0;
            char x = j->p[1];
            j->p += 2;
            if (x == 'u') {
                uint32_t cp, lo;
                if (j->e - j->p < 4 || !mgr_json_hex4(j->p, &cp)) return 0;
                j->p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (j->e - j->p < 6 || j->p[0] != '\\' || j->p[1] != 'u' || !mgr_json_hex4(j->p + 2, &lo) || lo < 0xDC00 || lo > 0xDFFF) return 0;
                    j->p += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) return 0;
                if (cp < 0x80) u[0] = (char)cp;
                else if (cp < 0x800) { u[0] = (char)(0xC0 | cp >> 6); u[1] = (char)(0x80 | (cp & 0x3F)); ul = 2; }
                else if (cp < 0x10000) { u[0] = (char)(0xE0 | cp >> 12); u[1] = (char)(0x80 | (cp >> 6 & 0x3F)); u[2] = (char)(0x80 | (cp & 0x3F)); ul = 3; }
                else { u[0] = (char)(0xF0 | cp >> 18); u[1] = (char)(0x80 | (cp >> 12 & 0x3F)); u[2] = (char)(0x80 | (cp >> 6 & 0x3F)); u[3] = (char)(0x80 | (cp & 0x3F)); ul = 4; }
            } else {
                const char *m = strchr("\"\"\\\\//b\bf\fn\nr\rt\t", x);
                if (!x || !m || (m - "\"\"\\\\//b\bf\fn\nr\rt\t") % 2) return 0;
                u[0] = m[1];
            }
        } else {
            ul = cfg_utf8_len((const unsigned char *)j->p, (size_t)(j->e - j->p));
            if (!ul) return 0;
            memcpy(u, j->p, ul);
            j->p += ul;
        }
        if (out && !full) {
            if (o + ul < outn) { memcpy(out + o, u, ul); o += ul; }
            else full = 1;   /* cut here: the rest is read but not kept */
        }
    }
    if (j->p >= j->e) return 0;
    j->p++;
    if (out && outn) out[o] = 0;
    return 1;
}
static int mgr_json_skip(MgrJson *j);
/* an object or array (j->p at its opening bracket); item(ctx, key or NULL) is
 * called with j->p at each value and must read the value. 1 = ok. */
typedef int (*MgrJsonItem)(MgrJson *j, void *ctx, const char *key);
static int mgr_json_each(MgrJson *j, int obj, MgrJsonItem item, void *ctx)
{
    if (j->p >= j->e || *j->p != (obj ? '{' : '[')) return 0;
    if (++j->depth > MGR_USBIPD_DEPTH) return 0;
    j->p++;
    mgr_json_ws(j);
    if (j->p < j->e && *j->p == (obj ? '}' : ']')) { j->p++; j->depth--; return 1; }
    for (;;) {
        char key[64] = "";
        mgr_json_ws(j);
        if (obj) {
            if (!mgr_json_str(j, key, sizeof key)) return 0;
            mgr_json_ws(j);
            if (j->p >= j->e || *j->p != ':') return 0;
            j->p++;
            mgr_json_ws(j);
        }
        if (!(item ? item(j, ctx, obj ? key : NULL) : mgr_json_skip(j))) return 0;
        mgr_json_ws(j);
        if (j->p >= j->e) return 0;
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p != (obj ? '}' : ']')) return 0;
        j->p++;
        j->depth--;
        return 1;
    }
}
static int mgr_json_skip(MgrJson *j)
{
    if (j->p >= j->e) return 0;
    char c = *j->p;
    if (c == '"') return mgr_json_str(j, NULL, 0);
    if (c == '{' || c == '[') return mgr_json_each(j, c == '{', NULL, NULL);
    if (mgr_json_lit(j, "true") || mgr_json_lit(j, "false") || mgr_json_lit(j, "null")) return 1;
    const char *s = j->p;
    while (j->p < j->e && *j->p && strchr("+-0123456789.eE", *j->p)) j->p++;
    return j->p > s;
}
/* a string or null into out ("" for null): 1 = ok, *isnull set */
static int mgr_json_str_or_null(MgrJson *j, char *out, size_t outn, int *isnull)
{
    *isnull = mgr_json_lit(j, "null");
    if (*isnull) { out[0] = 0; return 1; }
    return mgr_json_str(j, out, outn);
}

/* "USB\VID_xxxx&PID_xxxx\SERIAL" into d's vid, pid, serial (serial only
 * when Windows took it from the device: no '&', mgr_usb_serial_ok()) */
static void mgr_usb_instance(const char *id, MgrUsbHost *d)
{
    d->vid[0] = d->pid[0] = d->serial[0] = 0;
    if (strlen(id) < 22 || mgr_ascii_ncmp(id, "USB\\VID_", 8) || mgr_ascii_ncmp(id + 12, "&PID_", 5) || id[21] != '\\') return;
    if (!mgr_usb_hex4(id + 8, 4, d->vid) || !mgr_usb_hex4(id + 17, 4, d->pid)) { d->vid[0] = d->pid[0] = 0; return; }
    const char *s = id + 22;
    if (mgr_usb_serial_ok(s)) mgr_copy(d->serial, sizeof d->serial, s);   /* fits: at most MGR_USB_SERIAL */
}

typedef struct { MgrUsbHost *out; int max, n, total, have_devices; MgrUsbHost cur; int bad; } MgrStateCtx;
static int mgr_state_dev_field(MgrJson *j, void *ctx, const char *key)
{
    MgrStateCtx *c = (MgrStateCtx *)ctx;
    char v[512];
    int isnull;
    if (!strcmp(key, "BusId")) {
        if (!mgr_json_str_or_null(j, v, sizeof v, &isnull)) return 0;
        if (!isnull && !mgr_usb_busid_ok(v)) c->bad = 1;
        else if (!isnull) mgr_copy(c->cur.busid, sizeof c->cur.busid, v);   /* fits: mgr_usb_busid_ok() */
    } else if (!strcmp(key, "Description")) {
        if (!mgr_json_str_or_null(j, c->cur.desc, sizeof c->cur.desc, &isnull)) return 0;
        mgr_usb_clean(c->cur.desc);
    } else if (!strcmp(key, "InstanceId")) {
        if (!mgr_json_str_or_null(j, v, sizeof v, &isnull)) return 0;
        mgr_usb_instance(v, &c->cur);
    } else if (!strcmp(key, "PersistedGuid")) {
        if (!mgr_json_str_or_null(j, v, sizeof v, &isnull)) return 0;
        c->cur.shared = !isnull && v[0];
    } else if (!strcmp(key, "ClientIPAddress")) {
        if (!mgr_json_str_or_null(j, v, sizeof v, &isnull)) return 0;
        c->cur.attached = !isnull && v[0];
    } else return mgr_json_skip(j);
    return 1;
}
static int mgr_state_dev(MgrJson *j, void *ctx, const char *key)
{
    MgrStateCtx *c = (MgrStateCtx *)ctx;
    (void)key;
    memset(&c->cur, 0, sizeof c->cur);
    c->bad = 0;
    if (j->p >= j->e || *j->p != '{') return 0;
    if (!mgr_json_each(j, 1, mgr_state_dev_field, c)) return 0;
    c->total++;
    if (!c->bad && c->cur.vid[0] && c->n < c->max) c->out[c->n++] = c->cur;   /* a USB device with a well-formed ID */
    return 1;
}
static int mgr_state_top(MgrJson *j, void *ctx, const char *key)
{
    MgrStateCtx *c = (MgrStateCtx *)ctx;
    if (strcmp(key, "Devices")) return mgr_json_skip(j);
    if (c->have_devices++) return 0;   /* twice: not usbipd's */
    return mgr_json_each(j, 0, mgr_state_dev, c);
}
/* "usbipd state"'s n bytes into out[max]: the count, or -1 (err says why:
 * too long, not JSON, no "Devices"). */
static int mgr_usbipd_state_parse(const char *buf, size_t n, MgrUsbHost *out, int max, char *err, size_t errn)
{
    MgrStateCtx c;
    memset(&c, 0, sizeof c);
    c.out = out; c.max = max < MGR_USBIPD_DEVS ? max : MGR_USBIPD_DEVS;
    if (n > MGR_USBIPD_MAX) { snprintf(err, errn, "usbipd's answer is longer than %u KB", MGR_USBIPD_MAX >> 10); return -1; }
    MgrJson j = { buf, buf + n, 0 };
    if (n >= 3 && !memcmp(buf, "\xEF\xBB\xBF", 3)) j.p += 3;
    mgr_json_ws(&j);
    if (!mgr_json_each(&j, 1, mgr_state_top, &c)) { snprintf(err, errn, "usbipd's answer is not the JSON \"usbipd state\" gives"); return -1; }
    mgr_json_ws(&j);
    if (j.p != j.e || !c.have_devices) { snprintf(err, errn, "usbipd's answer is not the JSON \"usbipd state\" gives"); return -1; }
    return c.n;
}

/* ------------------------------------------------------------ bus IDs */
static int mgr_usb_port(const MgrUsb *u) { return u->port ? u->port : 3240; }
/* For each usb-device entry of vm on server port `port` (-1: every
 * entry), u->at = the bus ID of the one device of h[] that is plugged in,
 * has its VID:PID and (if given) its serial, is shared and is not in use
 * by another client; else u->at stays empty and a line goes into notes
 * (our own text with checked IDs only, '\n' after each, appended).
 * Two entries never get one device, nor one a usbdev line names. Count
 * found. */
static int mgr_usb_resolve(MgrVm *vm, const MgrUsbHost *h, int nh, int port, char *notes, size_t notesn)
{
    int found = 0;
    size_t o = notes && notesn ? strlen(notes) : 0;
#define NOTE(...) do { if (notes && o < notesn) { int w_ = snprintf(notes + o, notesn - o, __VA_ARGS__); if (w_ > 0) o += (size_t)w_; if (o >= notesn) o = notesn - 1; } } while (0)
    for (int i = 0; i < vm->nusb && i < MGR_USB; i++) {
        MgrUsb *u = &vm->usbd[i];
        if (!u->vid[0] || (port >= 0 && mgr_usb_port(u) != port)) continue;
        u->at[0] = 0;
        char what[96];
        snprintf(what, sizeof what, "%s:%s%s%s", u->vid, u->pid, u->serial[0] ? " serial " : "", u->serial);
        int match = -1, nmatch = 0;
        for (int k = 0; k < nh; k++) {
            const MgrUsbHost *d = &h[k];
            if (!d->busid[0] || strcmp(d->vid, u->vid) || strcmp(d->pid, u->pid)) continue;
            if (u->serial[0] && mgr_ascii_ncmp(d->serial, u->serial, (size_t)-1)) continue;   /* Windows keeps serials in upper case */
            nmatch++;
            match = k;
        }
        if (!nmatch) { NOTE("USB device %s is not plugged in: left out\n", what); continue; }
        if (nmatch > 1) { NOTE("%d plugged-in USB devices are %s: left out (give its serial number in Settings > USB devices)\n", nmatch, what); continue; }
        const MgrUsbHost *d = &h[match];
        if (!d->shared) { NOTE("USB device %s (bus ID %s) is not shared: left out (once, as administrator: usbipd bind --busid %s)\n", what, d->busid, d->busid); continue; }
        if (d->attached) { NOTE("USB device %s (bus ID %s) is in use by another USB/IP client: left out\n", what, d->busid); continue; }
        int dup = 0;
        for (int k = 0; k < vm->nusb && k < MGR_USB; k++)
            if (k != i && (!strcmp(vm->usbd[k].at, d->busid) || (!vm->usbd[k].vid[0] && mgr_usb_loopback(&vm->usbd[k]) &&
                           mgr_usb_port(&vm->usbd[k]) == mgr_usb_port(u) && !strcmp(vm->usbd[k].busid, d->busid)))) dup = 1;
        if (dup) { NOTE("USB device %s (bus ID %s) is already in this VM's list: left out once\n", what, d->busid); continue; }
        mgr_copy(u->at, sizeof u->at, d->busid);
        found++;
    }
#undef NOTE
    return found;
}

#endif /* MANAGER_USB_H */
