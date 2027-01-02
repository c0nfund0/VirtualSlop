/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_core.h - the VM manager's logic without any user interface:
 * a VM's vm.cfg read into a struct and written back, the manager's own
 * settings, VM (folder) name rules, Windows command-line quoting, the
 * one-VM-per-disk check, and the import of a VirtualBox .vbox file.
 *
 * Plain C on UTF-8 strings; no Windows calls, so tests/test_manager.c runs
 * it on Linux with ASan+UBSan. src/manager_win.c is the Win32 window around
 * it. vm.cfg is lexed with vslop's own -config lexer (vslop_config.h), so the
 * manager accepts exactly what vslop accepts.
 *
 * Untrusted input: vm.cfg files (anyone could edit them) and .vbox files.
 * Both are bounded in size; every string copy is bounded; .vbox XML is read
 * by a small tokenizer that refuses DOCTYPE (so no entity definitions, no
 * expansion, no external files), knows only the five predefined entities and
 * character references, and limits attribute values, depth and counts.
 */
#ifndef MANAGER_CORE_H
#define MANAGER_CORE_H

#include "core/vslop_config.h"
#include "manager_labels.h"   /* labels.cfg: the group and tags */
#include "core/fw_bundled.h"    /* bios = bundled:NAME */
#include <ctype.h>
#include <stdint.h>

#define MGR_PATH      1024     /* bytes of UTF-8 in a path */
#define MGR_NAME      100      /* bytes in a VM name */
#define MGR_SHARES    8
#define MGR_OTHER     48       /* vm.cfg options the manager keeps without showing (32 until 0.6.4: every key at once no longer fit) */
#define MGR_TOKEN     64
#define MGR_EXTRA     1024
#define MGR_NOTE      1024
#define MGR_DISKS     8        /* "disk" lines (-drive), besides hda and cdrom */
#define MGR_NICS      3        /* network cards after the first (-nic); 4 in all */
#define MGR_NET       1200     /* a "net" line's value (",capture=PATH" fits) */

typedef struct { char key[CFG_MAX_KEY + 1]; char val[MGR_PATH]; int has_val; } MgrOther;
/* One "disk" line (vslop -drive FILE[,bus=..][,media=cdrom][,ro]) */
typedef struct { char file[MGR_PATH]; char bus[8]; int cdrom, ro; } MgrDisk;
/* bytes for a disk line's value: the file name (< MGR_PATH) with every
 * option and "file=" ("bus=virtio,media=cdrom,ro,file=" is 32) */
#define MGR_DISK_LINE (MGR_PATH + 40)
/* One "share" line (vslop -share TAG=DIR[,ro][,uid=N][,gid=N][,reserve=MB]),
 * as the Shared folders page edits it; -1 / 0: not given */
typedef struct { char tag[64]; char dir[MGR_PATH]; int ro; long uid, gid, reserve; } MgrShare;
/* "vnc = [ADDR:]PORT[,password=FILE]" */
typedef struct { char addr[16]; int port; char password[MGR_PATH]; } MgrVnc;
/* One host USB device (docs/USB_PASSTHROUGH.md "Manager"), either
 *   usb-device = VID:PID[,serial=S][,server=HOST[:PORT]]  - the device
 *     itself; its bus ID (which changes with the port it is plugged into)
 *     is found at each start from the local usbipd's list
 *     (mgr_usb_resolve() in manager_usb.h) and passed as -usbdev; the
 *     server must be this computer (that list is local); or
 *   usbdev = [usbip:HOST[:PORT],busid=]ID  - vslop's own option: a fixed
 *     bus ID, on any server the owner names. */
#define MGR_USB        4       /* USB_PASS_MAX in src/dev/usb_pass.h */
#define MGR_USB_SERIAL 63
#define MGR_USB_BUSID  32      /* usbip_busid_ok(): at most 31 */
typedef struct {
    char vid[5], pid[5];       /* 4 lower-case hex digits; empty: a usbdev line */
    char serial[MGR_USB_SERIAL + 1];   /* empty: any serial */
    char host[16];             /* empty: 127.0.0.1 */
    int port;                  /* 0: 3240 */
    char busid[MGR_USB_BUSID]; /* usbdev: its bus ID */
    char at[MGR_USB_BUSID];    /* usb-device: the bus ID found at start; never in vm.cfg */
} MgrUsb;

/* One VM: what vm.cfg holds, plus the manager's per-VM extras (manager.cfg
 * in the VM's folder: debug flags and extra command-line options, which are
 * not vm.cfg options) */
typedef struct {
    char name[MGR_NAME];
    char os[16];                  /* windows11, linux, other */
    unsigned ram_mb;              /* 0: vslop's default */
    int cpus;                     /* 0: vslop's default (1) */
    char bios[MGR_PATH];          /* firmware file; empty: built-in BIOS */
    char hda[MGR_PATH];
    char cdrom[MGR_PATH];
    char boot[8];                 /* e.g. "dc"; empty: vslop's default */
    char net[MGR_NET];            /* "user", "user,nohost"...; empty: no card */
    int usb;
    int nested;                   /* 1: "nested = on"; 0: vslop's default (off), also "nested = off" */
    char tpm[MGR_PATH];           /* empty: vslop's default (DISK.tpm with UEFI and a disk,
                                   * mgr_tpm_file()); "none": no TPM */
    char kbd[8];                  /* empty: vslop's default (fi since 2026-12-19); "us"; "fi" */
    int control_port;             /* 0: no control port */
    char control_token[MGR_TOKEN + 1];
    char share[MGR_SHARES][MGR_PATH];  /* TAG=DIR[,ro][,uid=N]... (mgr_share_parse) */
    int nshare;
    /* format 2 (docs/VM_FORMAT.md) */
    MgrDisk disk[MGR_DISKS];      /* more disks and CDs: "disk" lines */
    int ndisk;
    char nic[MGR_NICS][MGR_NET];  /* more network cards: the second, third... "net" line */
    int nnic;
    char vnc[MGR_PATH];           /* "vnc" value; empty: none */
    char desc[MGR_NOTE];          /* "note" (one line, shown in the details pane) */
    char icon[16];                /* "icon": windows, linux, dos, other; empty: from os */
    MgrUsb usbd[MGR_USB];         /* "usb-device" and "usbdev" lines, in file order */
    int nusb;
    MgrOther other[MGR_OTHER];    /* options this struct has no field for, kept as they were */
    int nother;
    char note[MGR_NOTE];          /* the comment lines at the top of vm.cfg, kept */
    /* manager.cfg */
    char debug[128];              /* VSLOP_DEBUG for the child, e.g. "stat,net" */
    char extra[MGR_EXTRA];        /* more command-line options, appended */
    /* labels.cfg (0.6, manager_labels.h): read after vm.cfg (mgr_vm_parse() clears it) */
    MgrLabels lbl;                /* the group and tags */
} MgrVm;

/* the manager's own settings */
typedef struct {
    char library[MGR_PATH];       /* folder holding one folder per VM */
    char ovmf[MGR_PATH];          /* where OVMF.fd is */
    int hcs_rights_note_off;      /* "hcs-rights-note = off": the HCS start's explanation of its prompt not shown */
} MgrSettings;

/* bios / bios-vars-from = bundled:NAME (core/fw_bundled.h): defined with the
 * paths below. mgr_fw_dir: the folder of the firmware vslop-manager comes
 * with (its own); empty (tests, `vslop start`): bundled:NAME stays a word,
 * which vslop itself resolves. */
static char mgr_fw_dir[1024];
static int mgr_fw_in(char *dst, size_t n, const char *val);
static int mgr_fw_out(const char *path, char *out, size_t n);
static int mgr_copy(char *dst, size_t n, const char *src)
{
    size_t l = strlen(src);
    if (l >= n) return 0;
    memcpy(dst, src, l + 1);
    return 1;
}

/* One ,OPT of a "-net user,..." value (net_option() in src/net/net_user.c):
 * mgr_net_has() 1 = there; mgr_net_set() adds or removes it, keeping the
 * rest in order (with ,host it also drops the old ,nohost, which vslop
 * refuses beside it). 0 = no room. */
static int mgr_net_has(const char *net, const char *opt)
{
    size_t k = strlen(opt);
    for (const char *p = strchr(net, ','); p; p = strchr(p + 1, ','))
        if (!strncmp(p + 1, opt, k) && (p[1 + k] == ',' || !p[1 + k])) return 1;
    return 0;
}
/* an ,OPT starting with prefix ("capture=") */
static int mgr_net_has_prefix(const char *net, const char *prefix)
{
    for (const char *p = strchr(net, ','); p; p = strchr(p + 1, ','))
        if (!strncmp(p + 1, prefix, strlen(prefix))) return 1;
    return 0;
}
/* The card's network mode (-net user,restrict=...): 0 internet and LAN,
 * 1 internet only, 2 this computer only, 3 isolated. */
static const char *const mgr_net_modes[4] = { "", "restrict=internet", "restrict=hostonly", "restrict=isolated" };
static int mgr_net_mode(const char *net)
{
    for (int i = 3; i > 0; i--) if (mgr_net_has(net, mgr_net_modes[i])) return i;
    return 0;
}
static int mgr_net_set(char *net, size_t n, const char *opt, int on);
/* Set the mode: the other restrict= values removed; host only drops a
 * ,nohost (vslop refuses the two together). 0 = no room. */
static int mgr_net_set_mode(char *net, size_t n, int mode)
{
    int ok = 1;
    for (int i = 1; i < 4; i++) ok &= mgr_net_set(net, n, mgr_net_modes[i], 0);
    if (mode == 2) ok &= mgr_net_set(net, n, "nohost", 0);
    if (mode > 0 && mode < 4) ok &= mgr_net_set(net, n, mgr_net_modes[mode], 1);
    return ok;
}
static const char *mgr_net_mode_text(const char *net)
{
    static const char *const t[4] = { "internet and LAN", "internet only", "this computer only", "isolated" };
    return t[mgr_net_mode(net)];
}
/* ,mac=: drop any (whatever its value), then add MAC if given. 0 = no room. */
MAYBE_UNUSED static int mgr_net_mac(char *net, size_t n, const char *mac)
{
    char out[MGR_NET];
    const char *p = strchr(net, ',');
    size_t o = p ? (size_t)(p - net) : strlen(net);
    if (!o || o >= sizeof out) return 0;
    memcpy(out, net, o);
    for (; p; p = strchr(p + 1, ',')) {
        const char *e = strchr(p + 1, ',');
        size_t l = e ? (size_t)(e - (p + 1)) : strlen(p + 1);
        if (l >= 4 && !strncmp(p + 1, "mac=", 4)) continue;
        if (o + 1 + l >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, p + 1, l); o += l;
    }
    if (mac) {
        size_t k = strlen(mac);
        if (o + 5 + k >= sizeof out) return 0;
        memcpy(out + o, ",mac=", 5); o += 5;
        memcpy(out + o, mac, k); o += k;
    }
    out[o] = 0;
    return mgr_copy(net, n, out);
}
static int mgr_net_set(char *net, size_t n, const char *opt, int on)
{
    char out[MGR_NET];
    const char *p = strchr(net, ',');
    size_t o = p ? (size_t)(p - net) : strlen(net), k = strlen(opt);
    if (!o || o >= sizeof out) return 0;
    memcpy(out, net, o);
    for (; p; p = strchr(p + 1, ',')) {
        const char *e = strchr(p + 1, ',');
        size_t l = e ? (size_t)(e - (p + 1)) : strlen(p + 1);
        if ((l == k && !strncmp(p + 1, opt, k)) || (on && !strcmp(opt, "host") && l == 6 && !strncmp(p + 1, "nohost", 6))) continue;
        if (o + 1 + l >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, p + 1, l); o += l;
    }
    if (on) {
        if (o + 1 + k >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, opt, k); o += k;
    }
    out[o] = 0;
    return mgr_copy(net, n, out);
}

/* A card on an internal network ("internal=NAME[,model=...][,capture=...]",
 * src/net/net_inet.h). mgr_inet_name_ok(): NAME as vslop takes it
 * (inet_name_ok() in src/net/net_inet_proto.c; test_manager.c checks the
 * two agree). mgr_net_internal(): 1 = such a card, name = NAME (cut to n). */
static int mgr_inet_name_ok(const char *s)
{
    size_t n = strlen(s), base = strcspn(s, ".");
    if (!n || n > 32 || s[0] == '.' || s[n - 1] == '.') return 0;
    for (size_t i = 0; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-' || s[i] == '_' || s[i] == '.'))
            return 0;
    static const char *const dev[] = { "con", "prn", "aux", "nul", "com", "lpt" };   /* Windows' device names, also "nul.x" */
    for (unsigned d = 0; d < 6; d++) {
        if (base < 3 || (s[0] | 0x20) != dev[d][0] || (s[1] | 0x20) != dev[d][1] || (s[2] | 0x20) != dev[d][2]) continue;
        if ((base == 3 && d < 4) || (base == 4 && d >= 4 && s[3] >= '0' && s[3] <= '9')) return 0;
    }
    return 1;
}
static int mgr_net_internal(const char *net, char *name, size_t n)
{
    if (strncmp(net, "internal=", 9)) return 0;
    size_t l = strcspn(net + 9, ",");
    if (n) { if (l >= n) l = n - 1; memcpy(name, net + 9, l); name[l] = 0; }
    return 1;
}
/* The card moved to internal network NAME (name NULL: back to the NAT,
 * "user"; also from a bridged card): model=, mac=, capture= / capture-max=
 * rate= / rate-in= / rate-out= and link= kept, the NAT's own parts
 * dropped (vslop refuses them on an internal card; a card going back to
 * the NAT starts with its defaults). 0 = an invalid name or no room. */
static int mgr_net_to_internal(char *net, size_t n, const char *name)
{
    char out[MGR_NET];
    if (name && !mgr_inet_name_ok(name)) return 0;
    int o = snprintf(out, sizeof out, "%s%s", name ? "internal=" : "user", name ? name : "");
    for (const char *p = strchr(net, ','); p; p = strchr(p + 1, ',')) {
        size_t l = strcspn(p + 1, ",");
        if (strncmp(p + 1, "model=", 6) && strncmp(p + 1, "mac=", 4) && strncmp(p + 1, "capture=", 8) && strncmp(p + 1, "capture-max=", 12) &&
            strncmp(p + 1, "rate", 4) && strncmp(p + 1, "link=", 5)) continue;
        if ((size_t)o + 1 + l >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, p + 1, l); o += (int)l;
    }
    out[o] = 0;
    return mgr_copy(net, n, out);
}

/* A bridged card ("bridge,ifname=NAME[,...]", src/net/net_bridge.h, 0.6).
 * mgr_bridge_name_ok(): NAME as vslop takes it (bridge_name_ok();
 * test_manager.c checks the two agree). mgr_net_bridge(): 1 = such a card,
 * name = NAME (cut to n; "" when ifname= is missing). mgr_net_to_bridge():
 * the card moved to adapter NAME, the parts mgr_net_to_internal() keeps
 * kept; 0 = an invalid name or no room. */
static int mgr_bridge_name_ok(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > 63 || s[0] == ' ' || s[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == ' ' || c == '-' || c == '_' || c == '.' || c == ':' || c == '{' || c == '}')) return 0;
    }
    return 1;
}
static int mgr_net_get(const char *net, const char *prefix, char *out, size_t outn);
static int mgr_net_bridge(const char *net, char *name, size_t n)
{
    if (strncmp(net, "bridge", 6) || (net[6] && net[6] != ',')) return 0;
    if (n && !mgr_net_get(net, "ifname=", name, n)) name[0] = 0;
    return 1;
}
static int mgr_net_to_bridge(char *net, size_t n, const char *name)
{
    char out[MGR_NET];
    if (!mgr_bridge_name_ok(name)) return 0;
    if (!mgr_copy(out, sizeof out, net) || !mgr_net_to_internal(out, sizeof out, NULL)) return 0;   /* "user,..." with the kept parts */
    char b[MGR_NET];
    if (snprintf(b, sizeof b, "bridge,ifname=%s%s", name, out + 4) >= (int)sizeof b) return 0;
    return mgr_copy(net, n, b);
}
/* A bandwidth limit as vslop takes it (net_rate.h): digits and k/M/G,
 * 64k to 100G bits a second. */
static int mgr_rate_ok(const char *s)
{
    unsigned long long v = 0, mul = 1;
    size_t i = 0;
    for (; s[i] >= '0' && s[i] <= '9'; i++) { if (v > 100000000000ull) return 0; v = v * 10 + (unsigned)(s[i] - '0'); }
    if (!i) return 0;
    if (s[i]) {
        char c = s[i++];
        mul = c == 'k' || c == 'K' ? 1000ull : c == 'm' || c == 'M' ? 1000000ull : c == 'g' || c == 'G' ? 1000000000ull : 0;
        if (!mul || s[i]) return 0;
    }
    if (v > 100000000000ull / mul) return 0;
    v *= mul;
    return v >= 64000ull && v <= 100000000000ull;
}
/* The card's limits ("" = none): one rate= when both are the same, else
 * rate-in= / rate-out=; the old ones replaced. 0 = refused (err). */
static int mgr_net_put(char *net, size_t n, const char *prefix, const char *value);
static int mgr_net_set_rate(char *net, size_t n, const char *in, const char *out, char *err, size_t errn)
{
    if ((in[0] && !mgr_rate_ok(in)) || (out[0] && !mgr_rate_ok(out))) {
        snprintf(err, errn, "A speed limit is bits a second: a number with k, M or G, 64k to 100G (for example 10M).");
        return 0;
    }
    char t[MGR_NET];
    snprintf(t, sizeof t, "%s", net);
    int same = in[0] && !strcmp(in, out);
    int ok = mgr_net_put(t, sizeof t, "rate=", same ? in : NULL) && mgr_net_put(t, sizeof t, "rate-in=", !same && in[0] ? in : NULL) &&
             mgr_net_put(t, sizeof t, "rate-out=", !same && out[0] ? out : NULL);
    if (!ok || !mgr_copy(net, n, t)) { snprintf(err, errn, "The card's settings are too long."); return 0; }
    return 1;
}
/* The limits a card has now, as the dialog shows them ("" = none). */
static void mgr_net_rates(const char *net, char *in, char *out, size_t n)
{
    char both[32] = "";
    mgr_net_get(net, "rate=", both, sizeof both);
    if (!mgr_net_get(net, "rate-in=", in, n)) snprintf(in, n, "%s", both);
    if (!mgr_net_get(net, "rate-out=", out, n)) snprintf(out, n, "%s", both);
}

/* The value of a card's ,PREFIXVALUE part (prefix "dns-hosts="): 1 = there
 * (out = VALUE, cut to outn). */
static int mgr_net_get(const char *net, const char *prefix, char *out, size_t outn)
{
    size_t k = strlen(prefix);
    for (const char *p = strchr(net, ','); p; p = strchr(p + 1, ','))
        if (!strncmp(p + 1, prefix, k)) {
            size_t l = strcspn(p + 1 + k, ",");
            if (outn) { if (l >= outn) l = outn - 1; memcpy(out, p + 1 + k, l); out[l] = 0; }
            return 1;
        }
    return 0;
}
/* Every ,PREFIX... part removed, then ,PREFIXVALUE added (not with value
 * NULL). 0 = no room. */
static int mgr_net_put(char *net, size_t n, const char *prefix, const char *value)
{
    char out[MGR_NET];
    const char *p = strchr(net, ',');
    size_t o = p ? (size_t)(p - net) : strlen(net), k = strlen(prefix);
    if (!o || o >= sizeof out) return 0;
    memcpy(out, net, o);
    for (; p; p = strchr(p + 1, ',')) {
        size_t l = strcspn(p + 1, ",");
        if (l >= k && !strncmp(p + 1, prefix, k)) continue;
        if (o + 1 + l >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, p + 1, l); o += l;
    }
    if (value) {
        size_t v = strlen(value);
        if (o + 1 + k + v >= sizeof out) return 0;
        out[o++] = ','; memcpy(out + o, prefix, k); o += k; memcpy(out + o, value, v); o += v;
    }
    out[o] = 0;
    return mgr_copy(net, n, out);
}
/* The card's DNS part (the Network card dialog): dns-log on or off (off
 * drops dns-log, dns-log=FILE and dns-log-max=; on keeps a FILE/max set
 * by hand), the hosts file's name inside the VM's folder ("" none) and
 * the sinkhole's address ("" none). A name or address vslop would refuse
 * is not written: 0 and err says why. */
static int mgr_ip4_ok(const char *s)
{
    int parts = 0;
    while (parts < 4) {
        int v = 0, d = 0;
        while (*s >= '0' && *s <= '9' && d < 4) { v = v * 10 + (*s++ - '0'); d++; }
        if (!d || d > 3 || v > 255) return 0;
        parts++;
        if (parts < 4 && *s++ != '.') return 0;
    }
    return !*s;
}
static int mgr_value_ok(const char *s);
static int mgr_net_set_dns(char *net, size_t n, int log, const char *hosts, const char *sink, char *err, size_t errn)
{
    char t[MGR_NET];
    snprintf(t, sizeof t, "%s", net);
    if (hosts[0]) {
        if (strpbrk(hosts, ",\\/:") || !strcmp(hosts, ".") || !strcmp(hosts, "..") || !mgr_value_ok(hosts)) {
            snprintf(err, errn, "The hosts file must be a file in the VM's folder, its name without a comma.");
            return 0;
        }
    }
    if (sink[0] && !mgr_ip4_ok(sink)) { snprintf(err, errn, "The sinkhole address must be an IPv4 address such as 192.0.2.1."); return 0; }
    int had = mgr_net_has(t, "dns-log") || mgr_net_has_prefix(t, "dns-log=");
    char v[40];
    snprintf(v, sizeof v, "sinkhole:%s", sink);
    int ok = mgr_net_put(t, sizeof t, "dns-hosts=", hosts[0] ? hosts : NULL) && mgr_net_put(t, sizeof t, "dns=", sink[0] ? v : NULL);
    if (ok && !log) ok = mgr_net_put(t, sizeof t, "dns-log", NULL);   /* dns-log, dns-log=, dns-log-max= */
    if (ok && log && !had) ok = mgr_net_set(t, sizeof t, "dns-log", 1);
    if (!ok || !mgr_copy(net, n, t)) { snprintf(err, errn, "The card's settings are too long."); return 0; }
    return 1;
}

/* a value the manager can write: one line, valid UTF-8 (cfg_lex's rules) */
static int mgr_value_ok(const char *s)
{
    size_t n = strlen(s);
    if (n > CFG_MAX_LINE - 40) return 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20 && c != '\t') || c == 0x7F) return 0;
        size_t l = cfg_utf8_len((const unsigned char *)s + i, n - i);
        if (!l) return 0;
        i += l;
    }
    return 1;
}

/* "PORT" or "PORT,token=T" (127.0.0.1 only: the manager's form). Changes
 * nothing unless it returns 1 (a bad value is kept in other[] as it is). */
static int mgr_parse_control(const char *v, int *port, char *token)
{
    char *end, tok[MGR_TOKEN + 1] = "";
    if (!isdigit((unsigned char)v[0])) return 0;
    long p = strtol(v, &end, 10);
    if (p < 1 || p > 65535) return 0;
    if (*end == ',') {
        if (strncmp(end + 1, "token=", 6) || !mgr_copy(tok, sizeof tok, end + 7)) return 0;
        for (const char *t = tok; *t; t++)
            if (!isalnum((unsigned char)*t) && !strchr("-_.~+/=", *t)) return 0;
    } else if (*end) return 0;
    *port = (int)p;
    memcpy(token, tok, sizeof tok);
    return 1;
}

/* A "disk" line's value: FILE[,bus=B][,media=M][,ro], or the options
 * first and file=FILE last (vslop_config.c reads both). 1 = ok. */
static int mgr_disk_parse(const char *v, MgrDisk *d)
{
    char buf[MGR_DISK_LINE];   /* the limit is the file name's, as mgr_disk_format() writes it back */
    memset(d, 0, sizeof *d);
    if (!mgr_copy(buf, sizeof buf, v)) return 0;
    char *file = NULL, *p = buf;
    /* leading options up to file= */
    for (;;) {
        if (!strncmp(p, "file=", 5)) { file = p + 5; break; }
        char *c = strchr(p, ',');
        size_t l = c ? (size_t)(c - p) : strlen(p);
        int known = (l == 2 && !strncmp(p, "ro", 2)) || !strncmp(p, "bus=", 4) || !strncmp(p, "media=", 6);
        if (!known || !c) break;
        if (l == 2) d->ro = 1;
        else if (p[0] == 'b') { if (l - 4 >= sizeof d->bus) return 0; memcpy(d->bus, p + 4, l - 4); d->bus[l - 4] = 0; }
        else { if (l == 11 && !strncmp(p + 6, "cdrom", 5)) d->cdrom = 1; else if (!(l == 10 && !strncmp(p + 6, "disk", 4))) return 0; }
        p = c + 1;
    }
    if (!file) {
        file = p;   /* not an option alone ("disk = bus=ahci"): vslop says "no file" too */
        if (!strcmp(p, "ro") || !strncmp(p, "bus=", 4) || !strncmp(p, "media=", 6)) return 0;
    }
    /* trailing known options after the file name */
    for (;;) {
        char *c = strrchr(file, ',');
        if (!c) break;
        const char *o = c + 1;
        if (!strcmp(o, "ro")) d->ro = 1;
        else if (!strncmp(o, "bus=", 4) && strlen(o + 4) < sizeof d->bus) snprintf(d->bus, sizeof d->bus, "%s", o + 4);
        else if (!strcmp(o, "media=cdrom")) d->cdrom = 1;
        else if (!strcmp(o, "media=disk")) d->cdrom = 0;
        else break;
        *c = 0;
    }
    if (d->bus[0] && strcmp(d->bus, "ide") && strcmp(d->bus, "ahci") && strcmp(d->bus, "virtio")) return 0;
    if (d->cdrom && !strcmp(d->bus, "virtio")) return 0;
    return *file && mgr_copy(d->file, sizeof d->file, file);
}
/* a disk as its line's value: the options first, then file=FILE, so any file name reads back */
static int mgr_disk_format(const MgrDisk *d, char *out, size_t outn)
{
    const char *c = strrchr(d->file, ',');   /* a name that ends like an option would not read back */
    if (c && (!strcmp(c, ",ro") || !strncmp(c, ",bus=", 5) || !strncmp(c, ",media=", 7))) return 0;
    int w = snprintf(out, outn, "%s%s%s%s%sfile=%s", d->bus[0] ? "bus=" : "", d->bus, d->bus[0] ? "," : "",
                     d->cdrom ? "media=cdrom," : "", d->ro ? "ro," : "", d->file);
    return w > 0 && (size_t)w < outn;
}
/* "TAG=DIR[,ro][,uid=N][,gid=N][,reserve=MB]" both ways. The options are
 * taken from the end, so a folder name may hold commas. 1 = ok. */
static int mgr_share_parse(const char *v, MgrShare *s)
{
    char buf[MGR_PATH];
    memset(s, 0, sizeof *s);
    s->uid = s->gid = -1;
    if (!mgr_copy(buf, sizeof buf, v)) return 0;
    char *eq = strchr(buf, '=');
    if (!eq || eq == buf || (size_t)(eq - buf) >= sizeof s->tag) return 0;
    memcpy(s->tag, buf, (size_t)(eq - buf)); s->tag[eq - buf] = 0;
    char *dir = eq + 1;
    for (;;) {
        char *c = strrchr(dir, ',');
        if (!c) break;
        const char *o = c + 1;
        char *end;
        if (!strcmp(o, "ro")) s->ro = 1;
        else if (!strncmp(o, "uid=", 4) && isdigit((unsigned char)o[4])) { s->uid = strtol(o + 4, &end, 10); if (*end) break; }
        else if (!strncmp(o, "gid=", 4) && isdigit((unsigned char)o[4])) { s->gid = strtol(o + 4, &end, 10); if (*end) break; }
        else if (!strncmp(o, "reserve=", 8) && isdigit((unsigned char)o[8])) { s->reserve = strtol(o + 8, &end, 10); if (*end) break; }
        else break;
        *c = 0;
    }
    for (const char *t = s->tag; *t; t++) if ((unsigned char)*t < 0x20 || *t == ',') return 0;
    return *dir && mgr_copy(s->dir, sizeof s->dir, dir);
}
static int mgr_share_format(const MgrShare *s, char *out, size_t outn)
{
    char o[96] = "";
    size_t k = 0;
    if (s->ro) k += (size_t)snprintf(o + k, sizeof o - k, ",ro");
    if (s->uid >= 0) k += (size_t)snprintf(o + k, sizeof o - k, ",uid=%ld", s->uid);
    if (s->gid >= 0) k += (size_t)snprintf(o + k, sizeof o - k, ",gid=%ld", s->gid);
    if (s->reserve > 0) snprintf(o + k, sizeof o - k, ",reserve=%ld", s->reserve);
    if (!s->tag[0] || !s->dir[0] || strchr(s->tag, '=') || strchr(s->tag, ',')) return 0;
    int w = snprintf(out, outn, "%s=%s%s", s->tag, s->dir, o);
    return w > 0 && (size_t)w < outn;
}
/* "[ADDR:]PORT[,password=FILE]" both ways; addr empty: 127.0.0.1. 1 = ok */
static int mgr_vnc_parse(const char *v, MgrVnc *x)
{
    memset(x, 0, sizeof *x);
    const char *c = strchr(v, ','), *colon = strchr(v, ':');
    size_t al = c ? (size_t)(c - v) : strlen(v);
    const char *port = v;
    if (colon && (size_t)(colon - v) < al) {
        if ((size_t)(colon - v) >= sizeof x->addr) return 0;
        memcpy(x->addr, v, (size_t)(colon - v)); x->addr[colon - v] = 0;
        port = colon + 1;
        for (const char *q = x->addr; *q; q++) if (!isdigit((unsigned char)*q) && *q != '.') return 0;
    }
    char *end;
    long p = strtol(port, &end, 10);
    if (!isdigit((unsigned char)*port) || p < 1 || p > 65535 || end != v + al) return 0;
    x->port = (int)p;
    if (c) {
        if (strncmp(c + 1, "password=", 9) || !c[10]) return 0;
        if (!mgr_copy(x->password, sizeof x->password, c + 10)) return 0;
    }
    return 1;
}
static int mgr_vnc_format(const MgrVnc *x, char *out, size_t outn)
{
    int w = snprintf(out, outn, "%s%s%d%s%s", x->addr, x->addr[0] ? ":" : "", x->port, x->password[0] ? ",password=" : "", x->password);
    return x->port >= 1 && x->port <= 65535 && w > 0 && (size_t)w < outn;
}
/* vslop's own rule (vnc_parse_opt): another address than 127.x needs a password */
static int mgr_vnc_ok(const MgrVnc *x)
{
    return !x->addr[0] || !strncmp(x->addr, "127.", 4) || x->password[0];
}

/* ---- host USB devices (MgrUsb). Every field bounded and checked here:
 * vm.cfg is untrusted, and these values go onto vslop's command line. */
static int mgr_usb_hex4(const char *s, size_t n, char *out)
{
    if (n != 4) return 0;
    for (size_t i = 0; i < 4; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
        out[i] = (char)tolower((unsigned char)s[i]);
    }
    out[4] = 0;
    return 1;
}
/* a USB/IP bus ID as vslop takes it (usbip_busid_ok() in src/net/usbip.c) */
static int mgr_usb_busid_ok(const char *s)
{
    size_t n = strlen(s);
    if (!n || n >= MGR_USB_BUSID) return 0;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && !strchr("-.:", s[i])) return 0;
    return 1;
}
/* a serial number as Windows keeps it in a device's instance ID:
 * printable ASCII without space , = " \ & (Windows makes its own ID,
 * with '&', for a device whose serial has others) */
static int mgr_usb_serial_ok(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > MGR_USB_SERIAL) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7F || strchr(",=\"\\&", c)) return 0;
    }
    return 1;
}
/* "HOST[:PORT]" (n bytes) into u: HOST empty, "localhost" or four numbers
 * 0-255 (what usb_pass_parse_server() takes), PORT 1-65535. 1 = ok. */
static int mgr_usb_server_parse(const char *s, size_t n, MgrUsb *u)
{
    char b[24];
    if (n >= sizeof b) return 0;
    memcpy(b, s, n); b[n] = 0;
    u->host[0] = 0; u->port = 0;
    char *colon = strchr(b, ':');
    if (colon) {
        *colon = 0;
        const char *p = colon + 1;
        size_t pl = strlen(p);
        long v = 0;
        if (!pl || pl > 5) return 0;
        for (size_t i = 0; i < pl; i++) { if (!isdigit((unsigned char)p[i])) return 0; v = v * 10 + (p[i] - '0'); }
        if (v < 1 || v > 65535) return 0;
        u->port = (int)v;
    }
    if (!b[0] || !strcmp(b, "localhost")) return mgr_copy(u->host, sizeof u->host, b);
    int part = 0, digits = 0, val = 0;
    for (const char *q = b; ; q++) {
        if (isdigit((unsigned char)*q)) { if (++digits > 3) return 0; val = val * 10 + (*q - '0'); continue; }
        if ((*q != '.' && *q) || !digits || val > 255) return 0;
        part++; digits = 0; val = 0;
        if (!*q) break;
    }
    return part == 4 && mgr_copy(u->host, sizeof u->host, b);
}
static int mgr_usb_loopback(const MgrUsb *u)
{
    return !u->host[0] || !strcmp(u->host, "localhost") || !strncmp(u->host, "127.", 4);
}
/* a "usb-device" or "usbdev" (key) line's value into u. 1 = ok. */
static int mgr_usb_parse(const char *key, const char *v, MgrUsb *u)
{
    memset(u, 0, sizeof *u);
    if (strcmp(key, "usbdev")) {
        const char *c = strchr(v, ',');
        size_t idl = c ? (size_t)(c - v) : strlen(v);
        const char *colon = memchr(v, ':', idl);
        if (!colon || !mgr_usb_hex4(v, (size_t)(colon - v), u->vid) || !mgr_usb_hex4(colon + 1, idl - (size_t)(colon - v) - 1, u->pid)) return 0;
        int had_serial = 0, had_server = 0;
        while (c) {
            const char *o = c + 1;
            c = strchr(o, ',');
            size_t ol = c ? (size_t)(c - o) : strlen(o);
            if (ol > 7 && !strncmp(o, "serial=", 7) && !had_serial++) {
                if (ol - 7 > MGR_USB_SERIAL) return 0;
                memcpy(u->serial, o + 7, ol - 7); u->serial[ol - 7] = 0;
                if (!mgr_usb_serial_ok(u->serial)) return 0;
            } else if (ol > 7 && !strncmp(o, "server=", 7) && !had_server++) {
                if (!mgr_usb_server_parse(o + 7, ol - 7, u)) return 0;
            } else return 0;
        }
        return mgr_usb_loopback(u);   /* the bus ID comes from this computer's usbipd */
    }
    const char *id = v;
    if (!strncmp(v, "usbip:", 6)) {
        const char *c = strchr(v + 6, ',');
        if (!c || strncmp(c + 1, "busid=", 6) || !mgr_usb_server_parse(v + 6, (size_t)(c - v - 6), u)) return 0;
        id = c + 7;
    } else if (!strncmp(v, "busid=", 6)) id = v + 6;
    return mgr_usb_busid_ok(id) && mgr_copy(u->busid, sizeof u->busid, id);
}
/* u as its vm.cfg line: *key and the value. 1 = ok. */
static int mgr_usb_format(const MgrUsb *u, const char **key, char *out, size_t outn)
{
    char srv[32] = "";
    if (u->port) snprintf(srv, sizeof srv, "%s:%d", u->host, u->port);
    else snprintf(srv, sizeof srv, "%s", u->host);
    int w;
    if (u->vid[0]) {
        *key = "usb-device";
        w = snprintf(out, outn, "%s:%s%s%s%s%s", u->vid, u->pid, u->serial[0] ? ",serial=" : "", u->serial,
                     srv[0] ? ",server=" : "", srv);
    } else {
        *key = "usbdev";
        w = srv[0] ? snprintf(out, outn, "usbip:%s,busid=%s", srv, u->busid) : snprintf(out, outn, "%s", u->busid);
    }
    return w > 0 && (size_t)w < outn;
}
/* the -usbdev value for a usb-device entry found at bus ID u->at */
static int mgr_usb_arg(const MgrUsb *u, char *out, size_t outn)
{
    int w = snprintf(out, outn, "usbip:%s:%d,busid=%s", u->host[0] ? u->host : "127.0.0.1", u->port ? u->port : 3240, u->at);
    return u->vid[0] && mgr_usb_busid_ok(u->at) && w > 0 && (size_t)w < outn;
}

static int mgr_switch(const char *val, int *out)
{
    if (!val || !strcmp(val, "on") || !strcmp(val, "yes") || !strcmp(val, "true") || !strcmp(val, "1")) { *out = 1; return 1; }
    if (!strcmp(val, "off") || !strcmp(val, "no") || !strcmp(val, "false") || !strcmp(val, "0")) { *out = 0; return 1; }
    return 0;
}

static int mgr_other_set(MgrVm *vm, const char *key, const char *val);
static int mgr_vm_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrVm *vm = (MgrVm *)ctx;
    const CfgOpt *o = cfg_find_opt(key);
    if (!o) { snprintf(err, errn, "line %d: unknown option '%s'", line, key); return 0; }
    if (o->kind == CFG_GONE) return 1;   /* an option that no longer exists (sandbox): dropped at the next save */
    if (!strcmp(key, "guest-tools")) {   /* a switch; a path (before 0.7.0) is on, and written so at the next save */
        int on = 1;
        if (!mgr_switch(val, &on)) on = 1;
        if (!on || mgr_other_set(vm, key, "on")) return 1;
        snprintf(err, errn, "line %d: too many options", line);
        return 0;
    }
    if (o->kind != CFG_FLAG && o->kind != CFG_ONOFF && o->kind != CFG_AUDIO && !val) { snprintf(err, errn, "line %d: '%s' needs a value", line, key); return 0; }
    int ok = 1;
    if (!strcmp(key, "name")) ok = mgr_copy(vm->name, sizeof vm->name, val);
    else if (!strcmp(key, "os")) ok = mgr_copy(vm->os, sizeof vm->os, val);
    else if (!strcmp(key, "m")) {
        char *end; unsigned long v = strtoul(val, &end, 10);
        ok = isdigit((unsigned char)val[0]) && !*end && v >= 1 && v <= 1u << 22;
        vm->ram_mb = (unsigned)v;
    } else if (!strcmp(key, "smp")) {
        char *end; long v = strtol(val, &end, 10);
        ok = isdigit((unsigned char)val[0]) && !*end && v >= 1 && v <= 64;
        vm->cpus = (int)v;
    }
    else if (!strcmp(key, "bios")) ok = mgr_fw_in(vm->bios, sizeof vm->bios, val);
    else if (!strcmp(key, "hda")) ok = mgr_copy(vm->hda, sizeof vm->hda, val);
    else if (!strcmp(key, "cdrom")) ok = mgr_copy(vm->cdrom, sizeof vm->cdrom, val);
    else if (!strcmp(key, "boot")) ok = mgr_copy(vm->boot, sizeof vm->boot, val);
    else if (!strcmp(key, "net") || !strcmp(key, "nic")) {
        if (!strcmp(val, "none")) {
            if (key[1] == 'i' || vm->net[0] || vm->nnic) { snprintf(err, errn, "line %d: net = none after a network card", line); return 0; }
        } else if (!vm->net[0] && key[1] == 'e') ok = mgr_copy(vm->net, sizeof vm->net, val);
        else if (vm->nnic >= MGR_NICS) { snprintf(err, errn, "line %d: more than %d network cards", line, MGR_NICS + 1); return 0; }
        else ok = mgr_copy(vm->nic[vm->nnic++], sizeof vm->nic[0], val);
    }
    else if (!strcmp(key, "format")) {
        char *end; long v = strtol(val, &end, 10);
        if (!isdigit((unsigned char)val[0]) || *end || v < 1) ok = 0;
        else if (v > CFG_FORMAT_MAX) { snprintf(err, errn, "line %d: this VM is in format %ld, written by a newer vslop; this manager reads formats 1-%d", line, v, CFG_FORMAT_MAX); return 0; }
    }
    else if (!strcmp(key, "disk") || !strcmp(key, "drive")) {
        if (vm->ndisk >= MGR_DISKS) { snprintf(err, errn, "line %d: more than %d disk lines", line, MGR_DISKS); return 0; }
        if (!mgr_disk_parse(val, &vm->disk[vm->ndisk])) { snprintf(err, errn, "line %d: disk = FILE[,bus=ide|ahci|virtio][,media=disk|cdrom][,ro]", line); return 0; }
        vm->ndisk++;
    }
    else if (!strcmp(key, "usb-device") || !strcmp(key, "usbdev")) {
        if (vm->nusb >= MGR_USB) { snprintf(err, errn, "line %d: more than %d USB devices", line, MGR_USB); return 0; }
        if (!mgr_usb_parse(key, val, &vm->usbd[vm->nusb])) {
            snprintf(err, errn, key[3] == '-' ? "line %d: usb-device = VID:PID[,serial=S][,server=127.0.0.1[:PORT]] (VID and PID 4 hex digits each)"
                                              : "line %d: usbdev = [usbip:HOST[:PORT],busid=]ID", line);
            return 0;
        }
        vm->nusb++;
    }
    else if (!strcmp(key, "vnc")) ok = mgr_copy(vm->vnc, sizeof vm->vnc, val);
    else if (!strcmp(key, "note")) ok = mgr_copy(vm->desc, sizeof vm->desc, val);
    else if (!strcmp(key, "icon")) ok = mgr_copy(vm->icon, sizeof vm->icon, val);
    else if (!strcmp(key, "usb")) ok = mgr_switch(val, &vm->usb);
    else if (!strcmp(key, "nested")) ok = mgr_switch(val, &vm->nested);
    else if (!strcmp(key, "tpm")) ok = mgr_copy(vm->tpm, sizeof vm->tpm, val);
    else if (!strcmp(key, "kbd")) ok = mgr_copy(vm->kbd, sizeof vm->kbd, val);
    else if (!strcmp(key, "control") && mgr_parse_control(val, &vm->control_port, vm->control_token)) ;
    else if (!strcmp(key, "share")) {
        if (vm->nshare >= MGR_SHARES) { snprintf(err, errn, "line %d: more than %d shared folders", line, MGR_SHARES); return 0; }
        ok = mgr_copy(vm->share[vm->nshare++], MGR_PATH, val);
    } else {                                    /* kept as it is */
        if (vm->nother >= MGR_OTHER) { snprintf(err, errn, "line %d: too many options", line); return 0; }
        MgrOther *x = &vm->other[vm->nother];
        snprintf(x->key, sizeof x->key, "%s", key);
        x->has_val = val != NULL;
        ok = !strcmp(key, "bios-vars-from") && val ? mgr_fw_in(x->val, sizeof x->val, val)
                                                 : mgr_copy(x->val, sizeof x->val, val ? val : "");
        if (ok) vm->nother++;
    }
    if (!ok) { snprintf(err, errn, "line %d: bad or too long value for '%s'", line, key); return 0; }
    return 1;
}

/* the comment lines the manager writes at the top of every vm.cfg */
#define MGR_HEAD1 "# vslop VM settings. Written by vslop-manager; one option per line, as on"
#define MGR_HEAD2 "# vslop's command line (see README.md). vslop -config vm.cfg starts it."
/* the comment lines before the first option, but for those */
static void mgr_take_note(const char *buf, size_t n, char *note, size_t noten)
{
    size_t o = 0;
    const char *p = buf, *end = buf + n;
    if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    note[0] = 0;
    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        if (!e) e = end;
        const char *q = p;
        while (q < e && (*q == ' ' || *q == '\t')) q++;
        if (q < e && *q != '#' && *q != '\r') break;
        size_t l = (size_t)(e - p);
        if (l && p[l - 1] == '\r') l--;
        int ours = (l == strlen(MGR_HEAD1) && !memcmp(p, MGR_HEAD1, l)) || (l == strlen(MGR_HEAD2) && !memcmp(p, MGR_HEAD2, l));
        if (q < e && *q == '#' && !ours && o + l + 2 < noten) {
            memcpy(note + o, p, l); o += l; note[o++] = '\n'; note[o] = 0;
        }
        p = e + 1;
    }
}

/* The debug line from the Settings window: the ticked ones of its N names
 * (bit k of ON: names[k]), then the words of WAS that have no box there
 * (written by hand, "vgpu"), kept as they are. A word that no longer fits
 * is left out whole. */
static void mgr_debug_set(char *out, size_t outn, const char *was, const char *const *names, int n, unsigned on)
{
    char b[256];
    size_t o = 0;
    for (int i = 0; i < n; i++)
        if (on >> i & 1) {
            size_t k = strlen(names[i]);
            if (o + k + 2 > sizeof b || o + k + 2 > outn) continue;
            if (o) b[o++] = ',';
            memcpy(b + o, names[i], k); o += k;
        }
    for (const char *p = was; *p; ) {
        size_t k = strcspn(p, ",");
        int known = !k;
        for (int i = 0; i < n; i++) if (strlen(names[i]) == k && !strncmp(p, names[i], k)) known = 1;
        if (!known && o + k + 2 <= sizeof b && o + k + 2 <= outn) {
            if (o) b[o++] = ',';
            memcpy(b + o, p, k); o += k;
        }
        p += k + (p[k] == ',');
    }
    b[o] = 0;
    snprintf(out, outn, "%s", b);
}
/* vm.cfg's n bytes (buf[n] writable) into vm. 1 = ok, else err. */
static int mgr_vm_parse(char *buf, size_t n, MgrVm *vm, char *err, size_t errn)
{
    char debug[sizeof vm->debug], extra[sizeof vm->extra];
    memcpy(debug, vm->debug, sizeof debug);    /* manager.cfg's, read separately */
    memcpy(extra, vm->extra, sizeof extra);
    memset(vm, 0, sizeof *vm);                  /* no nested line: off, vslop's default */
    memcpy(vm->debug, debug, sizeof debug);
    memcpy(vm->extra, extra, sizeof extra);
    if (n > CFG_MAX_FILE) { snprintf(err, errn, "larger than %d KB", CFG_MAX_FILE / 1024); return 0; }
    mgr_take_note(buf, n, vm->note, sizeof vm->note);
    return cfg_lex(buf, n, mgr_vm_item, vm, err, errn);
}

/* one "key = value" line; quoted when the lexer would otherwise change it */
static int mgr_put(char *out, size_t outn, size_t *o, const char *key, const char *val)
{
    int w;
    if (!val) w = snprintf(out + *o, outn - *o, "%s\n", key);
    else {
        if (!mgr_value_ok(val) || !*val) return 0;
        size_t l = strlen(val);
        int q = val[0] == ' ' || val[0] == '\t' || val[0] == '"' || val[l - 1] == ' ' || val[l - 1] == '\t';
        w = snprintf(out + *o, outn - *o, q ? "%s = \"%s\"\n" : "%s = %s\n", key, val);
    }
    if (w < 0 || (size_t)w >= outn - *o) return 0;
    *o += (size_t)w;
    return 1;
}

/* vm as vm.cfg text. 1 = ok; 0: a value cannot be written (control
 * characters, too long) or out is too small - err says which. */
static int mgr_vm_write(const MgrVm *vm, char *out, size_t outn, char *err, size_t errn)
{
    size_t o = 0;
    char num[MGR_TOKEN + 32];
    int ok = 1;
#define PUT(k, v) do { if (ok && !mgr_put(out, outn, &o, k, v)) { ok = 0; snprintf(err, errn, "cannot write '%s': a value with control characters, or too long", k); } } while (0)
    int w = snprintf(out, outn, MGR_HEAD1 "\n" MGR_HEAD2 "\n%s", vm->note);
    if (w < 0 || (size_t)w >= outn) { snprintf(err, errn, "too long"); return 0; }
    o = (size_t)w;
    PUT("format", "2");                         /* docs/VM_FORMAT.md */
    if (vm->name[0]) PUT("name", vm->name);
    if (vm->os[0]) PUT("os", vm->os);
    if (vm->icon[0]) PUT("icon", vm->icon);
    if (vm->desc[0]) PUT("note", vm->desc);
    if (vm->ram_mb) { snprintf(num, sizeof num, "%u", vm->ram_mb); PUT("m", num); }
    if (vm->cpus) { snprintf(num, sizeof num, "%d", vm->cpus); PUT("smp", num); }
    char fwv[MGR_PATH];
    if (vm->bios[0]) { if (!mgr_fw_out(vm->bios, fwv, sizeof fwv)) { ok = 0; snprintf(err, errn, "the firmware path is too long"); } PUT("bios", fwv); }
    if (vm->hda[0]) PUT("hda", vm->hda);
    if (vm->cdrom[0]) PUT("cdrom", vm->cdrom);
    for (int i = 0; i < vm->ndisk; i++) {
        char dl[MGR_DISK_LINE];
        if (!mgr_disk_format(&vm->disk[i], dl, sizeof dl)) { ok = 0; snprintf(err, errn, "a disk's file name is too long"); }
        PUT("disk", dl);
    }
    if (vm->boot[0]) PUT("boot", vm->boot);
    if (vm->net[0]) PUT("net", vm->net);
    for (int i = 0; i < vm->nnic; i++) {
        if (!vm->net[0]) { ok = 0; snprintf(err, errn, "more network cards without a first one"); }
        PUT("net", vm->nic[i]);
    }
    if (vm->vnc[0]) PUT("vnc", vm->vnc);
    if (vm->usb) PUT("usb", NULL);
    for (int i = 0; i < vm->nusb; i++) {
        const char *k = "usbdev";
        char ul[160] = "";
        if (!mgr_usb_format(&vm->usbd[i], &k, ul, sizeof ul)) { ok = 0; snprintf(err, errn, "a USB device cannot be written"); }
        PUT(k, ul);
    }
    if (vm->nested) PUT("nested", "on");        /* off is vslop's default */
    if (vm->tpm[0]) PUT("tpm", vm->tpm);
    if (vm->kbd[0]) PUT("kbd", vm->kbd);
    if (vm->control_port) {
        if (vm->control_token[0]) snprintf(num, sizeof num, "%d,token=%s", vm->control_port, vm->control_token);
        else snprintf(num, sizeof num, "%d", vm->control_port);
        PUT("control", num);
    }
    for (int i = 0; i < vm->nshare; i++) PUT("share", vm->share[i]);
    for (int i = 0; i < vm->nother; i++) {
        if (vm->other[i].has_val && !strcmp(vm->other[i].key, "bios-vars-from")) {
            if (!mgr_fw_out(vm->other[i].val, fwv, sizeof fwv)) { ok = 0; snprintf(err, errn, "the firmware path is too long"); }
            PUT("bios-vars-from", fwv);
        } else PUT(vm->other[i].key, vm->other[i].has_val ? vm->other[i].val : NULL);
    }
#undef PUT
    return ok;
}

/* manager.cfg (per VM) and the manager's settings: small key = value files */
typedef struct { MgrVm *vm; MgrSettings *s; } MgrSideCtx;
static int mgr_side_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrSideCtx *c = (MgrSideCtx *)ctx;
    int ok = 1;
    if (c->vm && !strcmp(key, "debug")) ok = mgr_copy(c->vm->debug, sizeof c->vm->debug, val ? val : "");
    else if (c->vm && !strcmp(key, "extra")) ok = mgr_copy(c->vm->extra, sizeof c->vm->extra, val ? val : "");
    else if (c->s && !strcmp(key, "library")) ok = mgr_copy(c->s->library, sizeof c->s->library, val ? val : "");
    else if (c->s && !strcmp(key, "ovmf")) ok = mgr_copy(c->s->ovmf, sizeof c->s->ovmf, val ? val : "");
    else if (c->s && !strcmp(key, "hcs-rights-note")) c->s->hcs_rights_note_off = val && !strcmp(val, "off");
    else { snprintf(err, errn, "line %d: unknown setting '%s'", line, key); return 0; }
    if (!ok) { snprintf(err, errn, "line %d: value too long", line); return 0; }
    return 1;
}
static int mgr_vmside_parse(char *buf, size_t n, MgrVm *vm, char *err, size_t errn)
{
    MgrSideCtx c = { vm, NULL };
    vm->debug[0] = vm->extra[0] = 0;
    return cfg_lex(buf, n, mgr_side_item, &c, err, errn);
}
static int mgr_vmside_write(const MgrVm *vm, char *out, size_t outn)
{
    size_t o = 0;
    int w = snprintf(out, outn, "# vslop-manager's own settings for this VM (not vslop options)\n");
    if (w < 0 || (size_t)w >= outn) return 0;
    o = (size_t)w;
    if (vm->debug[0] && !mgr_put(out, outn, &o, "debug", vm->debug)) return 0;
    if (vm->extra[0] && !mgr_put(out, outn, &o, "extra", vm->extra)) return 0;
    return 1;
}
static int mgr_settings_parse(char *buf, size_t n, MgrSettings *s, char *err, size_t errn)
{
    MgrSideCtx c = { NULL, s };
    return cfg_lex(buf, n, mgr_side_item, &c, err, errn);
}
static int mgr_settings_write(const MgrSettings *s, char *out, size_t outn)
{
    size_t o = 0;
    int w = snprintf(out, outn, "# vslop-manager settings\n");
    if (w < 0 || (size_t)w >= outn) return 0;
    o = (size_t)w;
    if (s->library[0] && !mgr_put(out, outn, &o, "library", s->library)) return 0;
    if (s->ovmf[0] && !mgr_put(out, outn, &o, "ovmf", s->ovmf)) return 0;
    if (s->hcs_rights_note_off && !mgr_put(out, outn, &o, "hcs-rights-note", "off")) return 0;
    return 1;
}

/* OS presets for a new VM */
enum { MGR_OS_WIN11, MGR_OS_LINUX, MGR_OS_OTHER, MGR_OS_SECURE, MGR_OS_N };
static const char *const mgr_os_ids[] = { "windows11", "linux", "other", "linux-secure" };
static const char *const mgr_os_names[] = { "Windows 11", "Linux (UEFI)", "Other (BIOS)", "Linux, secure profile (virtio only)" };
static int mgr_os_index(const char *id)
{
    for (int i = 0; i < MGR_OS_N; i++) if (!strcmp(id, mgr_os_ids[i])) return i;
    return MGR_OS_OTHER;
}
/* Set or remove (val NULL) an option the struct has no field for, such as
 * "rtc": the options vslop gains are kept in other[], so presets can set
 * them without a field or a control of their own. 1 = done. */
static int mgr_other_set(MgrVm *vm, const char *key, const char *val)
{
    int i;
    for (i = 0; i < vm->nother && strcmp(vm->other[i].key, key); i++) {}
    if (!val) {
        if (i < vm->nother) { memmove(&vm->other[i], &vm->other[i + 1], (size_t)(vm->nother - i - 1) * sizeof vm->other[0]); vm->nother--;
                                memset(&vm->other[vm->nother], 0, sizeof vm->other[0]); }   /* the freed slot as a fresh read leaves it */
        return 1;
    }
    if (i == vm->nother) {
        if (vm->nother >= MGR_OTHER) return 0;
        vm->nother++;
    }
    snprintf(vm->other[i].key, sizeof vm->other[i].key, "%s", key);
    snprintf(vm->other[i].val, sizeof vm->other[i].val, "%s", val);
    vm->other[i].has_val = 1;
    return 1;
}

/* vm.cfg's "hyperv" for the Settings tick box: unticked, no line (vslop's
 * default, off); ticked, the list the file had (a feature list chosen by
 * hand is kept) or else "on". */
static const char *mgr_hyperv_value(const char *had, int ticked)
{
    if (!ticked) return NULL;
    return had && *had && strcmp(had, "off") ? had : "on";
}

/* vm.cfg's "agent-files" for the Shared folders tick box (drag and drop):
 * unticked, no line (vslop's default since 0.7.0, off); ticked, the
 * direction the file had (to-guest or from-guest, chosen by hand) or else
 * "both". */
static int mgr_agent_files_on(const char *had) { return had && *had && strcmp(had, "off") != 0; }
static const char *mgr_agent_files_value(const char *had, int ticked)
{
    if (!ticked) return NULL;
    return had && (!strcmp(had, "to-guest") || !strcmp(had, "from-guest")) ? had : "both";
}

/* an option without a value (vm.cfg: a key alone, e.g. virtio-input): on or off */
static int mgr_other_flag(MgrVm *vm, const char *key, int on)
{
    if (!on) return mgr_other_set(vm, key, NULL);
    if (!mgr_other_set(vm, key, "")) return 0;
    for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, key)) vm->other[i].has_val = 0;
    return 1;
}

static void mgr_preset(MgrVm *vm, int os, const char *ovmf)
{
    snprintf(vm->os, sizeof vm->os, "%s", mgr_os_ids[os]);
    vm->bios[0] = vm->tpm[0] = vm->net[0] = 0;
    vm->usb = 0;
    vm->nested = 0;                               /* vslop's default: asked for in the settings */
    mgr_other_set(vm, "rtc", NULL);               /* vslop's default: UTC */
    mgr_other_set(vm, "profile", NULL);
    if (os == MGR_OS_WIN11) {
        vm->ram_mb = 8192; vm->cpus = 2; vm->usb = 1;
        /* e1000e: Windows setup has its driver, not virtio-net's (NetKVM is on the guest tools disc) */
        snprintf(vm->net, sizeof vm->net, "user,model=e1000e");
        snprintf(vm->tpm, sizeof vm->tpm, "tpm.state");
        snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
        mgr_other_set(vm, "rtc", "local");        /* Windows keeps the hardware clock in local time */
    } else if (os == MGR_OS_LINUX) {
        vm->ram_mb = 4096; vm->cpus = 2; vm->usb = 1;
        snprintf(vm->net, sizeof vm->net, "user");
        snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
        mgr_other_set(vm, "rtc", "utc");          /* Linux keeps the hardware clock in UTC */
    } else if (os == MGR_OS_SECURE) {             /* -profile secure (src/core/profile.h): virtio devices only */
        vm->ram_mb = 4096; vm->cpus = 2;
        snprintf(vm->net, sizeof vm->net, "user,restrict=internet");
        snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
        mgr_other_set(vm, "rtc", "utc");
        mgr_other_set(vm, "profile", "secure");
    } else {
        vm->ram_mb = 512; vm->cpus = 1;
    }
}

/* ------------------------------------------------------------ names */
/* A VM's name is its folder's name. 1 = ok, else why. */
static int mgr_name_ok(const char *name, char *why, size_t whyn)
{
    size_t n = strlen(name);
    if (!n) { snprintf(why, whyn, "The name is empty."); return 0; }
    if (n >= MGR_NAME - 1) { snprintf(why, whyn, "The name is too long (at most %d bytes).", MGR_NAME - 2); return 0; }
    if (!mgr_value_ok(name)) { snprintf(why, whyn, "The name has control characters."); return 0; }
    for (const char *p = name; *p; p++)
        if (strchr("\\/:*?\"<>|\t", *p)) { snprintf(why, whyn, "A name cannot contain \\ / : * ? \" < > |"); return 0; }
    if (name[n - 1] == '.' || name[n - 1] == ' ') { snprintf(why, whyn, "A name cannot end with a dot or a space."); return 0; }
    if (name[0] == ' ') { snprintf(why, whyn, "A name cannot start with a space."); return 0; }
    if (!strcmp(name, ".") || !strcmp(name, "..")) { snprintf(why, whyn, "Not a usable name."); return 0; }
    /* CON, PRN, AUX, NUL, COM1-9, LPT1-9, also with an extension ("nul.txt") */
    static const char *const res[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
    size_t base = strcspn(name, ".");
    while (base && name[base - 1] == ' ') base--;
    char up[16];
    if (base < sizeof up) {
        for (size_t i = 0; i < base; i++) up[i] = (char)toupper((unsigned char)name[i]);
        up[base] = 0;
        int bad = 0;
        for (size_t i = 0; i < sizeof res / sizeof res[0]; i++) if (!strcmp(up, res[i])) bad = 1;
        if (base == 4 && (!strncmp(up, "COM", 3) || !strncmp(up, "LPT", 3)) && up[3] >= '0' && up[3] <= '9') bad = 1;
        /* COM¹ COM² COM³ (superscript digits, UTF-8 C2 B9/B2/B3) are reserved too */
        if (base == 5 && (!strncmp(up, "COM", 3) || !strncmp(up, "LPT", 3)) && (unsigned char)up[3] == 0xC2 &&
            ((unsigned char)up[4] == 0xB9 || (unsigned char)up[4] == 0xB2 || (unsigned char)up[4] == 0xB3)) bad = 1;
        if (bad) { snprintf(why, whyn, "\"%s\" is a reserved device name in Windows.", up); return 0; }
    }
    return 1;
}

/* ------------------------------------------------------- command line */
/* One argument quoted for a Windows command line, so that both
 * CommandLineToArgvW and the C runtime give it back unchanged: 2n
 * backslashes before a quote mean n backslashes, 2n+1 mean n and a
 * literal quote; backslashes elsewhere are literal. 1 = ok. */
static int mgr_quote_arg_q(const char *in, char *out, size_t outn, int force);
static int mgr_quote_arg(const char *in, char *out, size_t outn) { return mgr_quote_arg_q(in, out, outn, 0); }
/* the same, in quotes also without a space when force (manager_cmdline.h:
 * cmd.exe's special characters are plain text inside quotes) */
static int mgr_quote_arg_q(const char *in, char *out, size_t outn, int force)
{
    size_t o = 0;
#define QOUT(c) do { if (o + 1 >= outn) return 0; out[o++] = (c); } while (0)
    if (*in && !force && !strpbrk(in, " \t\n\v\"")) {
        for (const char *p = in; *p; p++) QOUT(*p);
        out[o] = 0;
        return 1;
    }
    QOUT('"');
    for (const char *p = in; ; p++) {
        size_t bs = 0;
        while (*p == '\\') { bs++; p++; }
        if (!*p) { for (size_t i = 0; i < bs * 2; i++) QOUT('\\'); break; }
        if (*p == '"') { for (size_t i = 0; i < bs * 2 + 1; i++) QOUT('\\'); QOUT('"'); }
        else { for (size_t i = 0; i < bs; i++) QOUT('\\'); QOUT(*p); }
    }
    QOUT('"');
#undef QOUT
    out[o] = 0;
    return 1;
}
/* exe and args as one command line. 1 = ok. */
static int mgr_cmdline(const char *const *args, int n, char *out, size_t outn)
{
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        if (i) { if (o + 2 >= outn) return 0; out[o++] = ' '; out[o] = 0; }
        if (!mgr_quote_arg(args[i], out + o, outn - o)) return 0;
        o += strlen(out + o);
    }
    return 1;
}
/* A command line split the way CommandLineToArgvW does for arguments after
 * the first (and the C runtime since 2008). Used for the "extra options"
 * text: up to max pieces of at most each bytes into out[]. Count or -1. */
static int mgr_split_args(const char *s, char out[][MGR_PATH], int max)
{
    int n = 0;
    for (;;) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) return n;
        if (n >= max) return -1;
        size_t o = 0;
        int inq = 0;
        char *d = out[n];
        while (*s && (inq || (*s != ' ' && *s != '\t'))) {
            size_t bs = 0;
            while (*s == '\\') { bs++; s++; }
            if (*s == '"') {
                for (size_t i = 0; i < bs / 2; i++) { if (o + 1 >= MGR_PATH) return -1; d[o++] = '\\'; }
                if (bs & 1) { if (o + 1 >= MGR_PATH) return -1; d[o++] = '"'; s++; }
                else if (inq && s[1] == '"') { if (o + 1 >= MGR_PATH) return -1; d[o++] = '"'; s += 2; }
                else { inq = !inq; s++; }
            } else {
                for (size_t i = 0; i < bs; i++) { if (o + 1 >= MGR_PATH) return -1; d[o++] = '\\'; }
                if (*s && (inq || (*s != ' ' && *s != '\t'))) { if (o + 1 >= MGR_PATH) return -1; d[o++] = *s++; }
            }
        }
        d[o] = 0;
        n++;
    }
}
/* The "extra options" text: it must split cleanly and not load another
 * config file or make a disk. 1 = ok, else why. */
static int mgr_extra_ok(const char *extra, char *why, size_t whyn)
{
    static char a[64][MGR_PATH];
    if (!mgr_value_ok(extra)) { snprintf(why, whyn, "Extra options: control characters, or too long."); return 0; }
    int n = mgr_split_args(extra, a, 64);
    if (n < 0) { snprintf(why, whyn, "Extra options: too many, or one is too long."); return 0; }
    for (int i = 0; i < n; i++) {
        const char *s = a[i];
        if (s[0] == '-' && s[1] == '-') s++;
        if (!strcmp(s, "-config") || !strcmp(s, "-create")) {
            snprintf(why, whyn, "Extra options cannot contain %s.", a[i]);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------ paths */
static int mgr_path_abs(const char *p) { return cfg_is_abs(p); }
/* rel against dir (no separator needed at its end); absolute paths as they are */
static int mgr_join(const char *dir, const char *rel, char *out, size_t outn)
{
    if (mgr_path_abs(rel) || !dir[0]) return mgr_copy(out, outn, rel);
    size_t dl = strlen(dir);
    int sep = dir[dl - 1] == '/' || (cfg_win_paths && dir[dl - 1] == '\\');
    int w = snprintf(out, outn, "%s%s%s", dir, sep ? "" : cfg_win_paths ? "\\" : "/", rel);
    return w >= 0 && (size_t)w < outn;
}
/* the folder part of a file's path, without the final separator */
static void mgr_dirname(const char *path, char *out, size_t outn)
{
    size_t cut = 0;
    for (size_t i = 0; path[i]; i++)
        if (path[i] == '/' || (cfg_win_paths && path[i] == '\\')) cut = i;
    if (cut >= outn) cut = outn - 1;
    memcpy(out, path, cut);
    out[cut] = 0;
}
/* Same file? For paths already made absolute: Windows compares without case
 * (ASCII letters; the manager normalises with GetFullPathName first) and
 * takes / and \ as one. */
static int mgr_same_path(const char *a, const char *b)
{
    for (;; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (cfg_win_paths) {
            if (ca == '/') ca = '\\';
            if (cb == '/') cb = '\\';
            ca = tolower(ca); cb = tolower(cb);
        }
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
}
/* vm.cfg's value -> the path the manager works with: bundled:NAME is the
 * file in mgr_fw_dir (when set); anything else as it is. */
static int mgr_fw_in(char *dst, size_t n, const char *val)
{
    const char *nm = fw_bundled_of(val);
    if (!nm || !fw_bundled_name(nm) || !mgr_fw_dir[0]) return mgr_copy(dst, n, val);
    return mgr_join(mgr_fw_dir, nm, dst, n);
}
/* The path the manager works with -> vm.cfg's value: a firmware file vslop
 * ships, in mgr_fw_dir, becomes bundled:NAME; anything else as it is. */
static int mgr_fw_out(const char *path, char *out, size_t n)
{
    char d[MGR_PATH];
    if (mgr_fw_dir[0] && mgr_path_abs(path)) {
        mgr_dirname(path, d, sizeof d);
        const char *base = path + strlen(d) + (path[strlen(d)] ? 1 : 0);
        if (fw_bundled_name(base) && mgr_same_path(d, mgr_fw_dir)) {
            int w = snprintf(out, n, FW_BUNDLED_PREFIX "%s", base);
            return w > 0 && (size_t)w < n;
        }
    }
    return mgr_copy(out, n, path);
}
/* An older manager wrote the bundled firmware's full path, inside the
 * folder that vslop version was unpacked to; after an upgrade that folder
 * may be gone. The caller found path missing: 1 (and path changed to the
 * file in mgr_fw_dir) when it names one of the shipped files outside
 * mgr_fw_dir. The caller saves vm.cfg, which then says bundled:NAME. */
static int mgr_fw_migrate(char *path, size_t n)
{
    char d[MGR_PATH], nw[MGR_PATH];
    if (!mgr_fw_dir[0] || !mgr_path_abs(path)) return 0;
    mgr_dirname(path, d, sizeof d);
    const char *base = path + strlen(d) + (path[strlen(d)] ? 1 : 0);
    if (!fw_bundled_name(base) || mgr_same_path(d, mgr_fw_dir)) return 0;
    if (!mgr_join(mgr_fw_dir, base, nw, sizeof nw)) return 0;
    return mgr_copy(path, n, nw);
}

/* ------------------------------------------ paths relative to the VM's folder
 * vm.cfg's relative paths are relative to its folder (vslop_config.c), so
 * a VM whose files are named that way can be moved or copied whole, to
 * another drive too. The manager writes every path inside the VM's folder
 * that way (mgr_vm_relative(), before each save), and repairs a VM whose
 * absolute paths still name its old place (mgr_vm_repair(), at start). */
static int mgr_is_sep(char c) { return c == '/' || (cfg_win_paths && c == '\\'); }
/* t (n bytes) names something below a folder without leaving it: plain
 * parts only (none empty, "." or ".."), no ':' (a drive or an NTFS
 * stream), no separator at either end */
static int mgr_tail_ok(const char *t, size_t n)
{
    if (!n || memchr(t, ':', n) || mgr_is_sep(t[0]) || mgr_is_sep(t[n - 1])) return 0;
    for (size_t i = 0; i < n; ) {
        size_t k = i;
        while (k < n && !mgr_is_sep(t[k])) k++;
        size_t l = k - i;
        if (!l || (l == 1 && t[i] == '.') || (l == 2 && t[i] == '.' && t[i + 1] == '.')) return 0;
        i = k + 1;
    }
    return 1;
}
/* t (n bytes) as vm.cfg's relative form: '/' between the parts, which
 * vslop reads on both systems. 1 = it fits. */
static int mgr_tail_put(const char *t, size_t n, char *out, size_t outn)
{
    if (n >= outn) return 0;
    for (size_t i = 0; i < n; i++) out[i] = mgr_is_sep(t[i]) ? '/' : t[i];
    out[n] = 0;
    return 1;
}
/* the length of dir without separators at its end; 0 for a root ("/",
 * "C:\\", "\\\\"), which is no VM's folder */
static size_t mgr_dir_len(const char *dir)
{
    size_t dl = strlen(dir);
    while (dl && mgr_is_sep(dir[dl - 1])) dl--;
    if (!dl || (cfg_win_paths && dl == 2 && dir[1] == ':')) return 0;
    return dl;
}
/* path, if it is an absolute path inside the folder vmdir (absolute; the
 * Windows rules of mgr_same_path()), as the relative path vm.cfg can hold:
 * 1 and out set. 0: leave it as it is (outside, a root, or a part that
 * would not read back as the same file). */
static int mgr_path_rel(const char *vmdir, const char *path, char *out, size_t outn)
{
    size_t dl = mgr_dir_len(vmdir);
    if (!dl || !mgr_path_abs(vmdir) || !mgr_path_abs(path) || strlen(path) <= dl + 1) return 0;
    char head[MGR_PATH], dir[MGR_PATH];
    if (dl >= sizeof head) return 0;
    memcpy(head, path, dl); head[dl] = 0;
    memcpy(dir, vmdir, dl); dir[dl] = 0;
    if (!mgr_same_path(head, dir) || !mgr_is_sep(path[dl])) return 0;
    const char *t = path + dl + 1;
    return mgr_tail_ok(t, strlen(t)) && mgr_tail_put(t, strlen(t), out, outn);
}
/* one path field: made relative in place when it is inside vmdir. 1 = changed */
static int mgr_rel_field(const char *vmdir, char *f, size_t n)
{
    char r[MGR_PATH];
    if (!f[0] || fw_bundled_of(f) || !mgr_path_rel(vmdir, f, r, sizeof r) || !strcmp(r, "none")) return 0;   /* "tpm = none" is a word */
    return mgr_copy(f, n, r);
}
/* the share line's folder, made relative when inside vmdir. 1 = changed */
static int mgr_rel_share(const char *vmdir, char *line, size_t n)
{
    MgrShare sh;
    char out[MGR_PATH];
    if (!mgr_share_parse(line, &sh) || !mgr_rel_field(vmdir, sh.dir, sizeof sh.dir)) return 0;
    return mgr_share_format(&sh, out, sizeof out) && mgr_copy(line, n, out);
}
/* A path option kept in other[] that names a file or folder: vslop
 * resolves it against vm.cfg's folder (CFG_PATH). */
static int mgr_other_is_path(const MgrOther *x)
{
    const CfgOpt *o = cfg_find_opt(x->key);
    return o && o->kind == CFG_PATH && x->has_val && x->val[0];
}
/* Every path vm.cfg names that is inside the VM's folder vmdir (absolute)
 * made relative to it, in place: the firmware (unless it is the bundled
 * one, written as bundled:NAME), the disks and CDs, the TPM state, the
 * shared folders and the path options kept in other[] (bios-vars, fda,
 * kernel, snapdir...). Paths outside the folder stay as they are; the net
 * line's capture= and dns- files and audio = wav: are relative already
 * (vslop takes nothing else). The number of paths changed. */
static int mgr_vm_relative(MgrVm *vm, const char *vmdir)
{
    int n = 0;
    char fw[MGR_PATH];
    if (vm->bios[0] && mgr_fw_out(vm->bios, fw, sizeof fw) && !fw_bundled_of(fw)) n += mgr_rel_field(vmdir, vm->bios, sizeof vm->bios);
    n += mgr_rel_field(vmdir, vm->hda, sizeof vm->hda);
    n += mgr_rel_field(vmdir, vm->cdrom, sizeof vm->cdrom);
    if (strcmp(vm->tpm, "none")) n += mgr_rel_field(vmdir, vm->tpm, sizeof vm->tpm);
    for (int i = 0; i < vm->ndisk; i++) n += mgr_rel_field(vmdir, vm->disk[i].file, sizeof vm->disk[i].file);
    for (int i = 0; i < vm->nshare; i++) n += mgr_rel_share(vmdir, vm->share[i], MGR_PATH);
    for (int i = 0; i < vm->nother; i++)
        if (mgr_other_is_path(&vm->other[i]) && !(!strcmp(vm->other[i].key, "bios-vars-from") && mgr_fw_out(vm->other[i].val, fw, sizeof fw) && fw_bundled_of(fw)))
            n += mgr_rel_field(vmdir, vm->other[i].val, sizeof vm->other[i].val);
    return n;
}

/* Repairing a VM whose folder was moved or copied: an absolute path that
 * no longer exists, whose tail does exist inside the VM's folder now.
 * exists(ctx, full, dir): 1 when full (absolute, inside vmdir, built here)
 * is there as a file (dir 0) or folder (dir 1) and no part of it below
 * vmdir is a link, junction or other reparse point; the caller's host
 * check. Every candidate is vmdir + a tail that passed mgr_tail_ok(), so
 * the search never leaves the folder. */
typedef int (*mgr_exists_fn)(void *ctx, const char *full, int dir);
/* The tail of the missing absolute path old that names a file in vmdir:
 * first the tails after a folder called as the VM's folder is now (a moved
 * folder), then every tail (a renamed one); longest first both times, the
 * most specific match. A path with a "." or ".." part is not followed at
 * all. 1 and rel set (vm.cfg's relative form) when one exists. At most one
 * exists() call per part of old (it is at most MGR_PATH bytes). */
static int mgr_path_find(const char *vmdir, const char *old, int dir, mgr_exists_fn exists, void *ctx, char *rel, size_t reln)
{
    size_t dl = mgr_dir_len(vmdir), ol = strlen(old);
    if (!dl || dl >= MGR_PATH || !mgr_path_abs(old) || !ol || ol >= MGR_PATH || mgr_is_sep(old[ol - 1])) return 0;
    for (size_t i = 0; i < ol; ) {   /* no "." or ".." part anywhere */
        size_t k = i;
        while (k < ol && !mgr_is_sep(old[k])) k++;
        if ((k - i == 1 && old[i] == '.') || (k - i == 2 && old[i] == '.' && old[i + 1] == '.')) return 0;
        i = k + 1;
    }
    size_t nb = dl;   /* the VM folder's own name: vmdir[nb..dl) */
    while (nb && !mgr_is_sep(vmdir[nb - 1])) nb--;
    char name[MGR_PATH], part[MGR_PATH], dir8[MGR_PATH], tr[MGR_PATH], full[MGR_PATH];
    memcpy(name, vmdir + nb, dl - nb); name[dl - nb] = 0;
    memcpy(dir8, vmdir, dl); dir8[dl] = 0;
    for (int pass = 0; pass < 2; pass++)
        for (size_t i = 0; i < ol; i++) {
            if (!mgr_is_sep(old[i]) || i + 1 >= ol || mgr_is_sep(old[i + 1])) continue;
            if (pass == 0) {   /* the part ending at old[i] is called as the VM's folder */
                size_t b = i;
                while (b && !mgr_is_sep(old[b - 1])) b--;
                if (i - b != dl - nb) continue;
                memcpy(part, old + b, i - b); part[i - b] = 0;
                if (!mgr_same_path(part, name)) continue;
            }
            const char *t = old + i + 1;
            size_t tl = ol - i - 1;
            if (!mgr_tail_ok(t, tl) || !mgr_tail_put(t, tl, tr, sizeof tr) || !mgr_join(dir8, tr, full, sizeof full)) continue;
            if (exists(ctx, full, dir)) return mgr_copy(rel, reln, tr);
        }
    return 0;
}
/* one field: absolute, missing, and found again in vmdir: rel in place. 1 = changed */
static int mgr_fix_field(const char *vmdir, char *f, size_t n, int dir, mgr_exists_fn exists, void *ctx, char *note, size_t noten)
{
    char rel[MGR_PATH];
    if (!f[0] || fw_bundled_of(f) || !mgr_path_abs(f) || exists(ctx, f, dir)) return 0;
    if (!mgr_path_find(vmdir, f, dir, exists, ctx, rel, sizeof rel) || !strcmp(rel, "none")) return 0;   /* "tpm = none" is a word */
    size_t o = strlen(note);
    if (o < noten) snprintf(note + o, noten - o, "%s%s -> %s", o ? "; " : "", f, rel);
    return mgr_copy(f, n, rel);
}
/* A VM moved or copied to another place (another drive): every absolute
 * path vm.cfg names that is missing now but whose file is in the VM's
 * folder vmdir (mgr_path_find()) becomes relative to it, and a missing
 * firmware file of an older vslop's folder becomes the bundled one
 * (mgr_fw_migrate(), when that is there). Paths that exist, or are not
 * found inside the folder, are left alone. note gets "OLD -> NEW" for
 * each. The number changed: the caller saves vm.cfg (mgr_vm_relative()
 * then changes nothing more). */
static int mgr_vm_repair(MgrVm *vm, const char *vmdir, mgr_exists_fn exists, void *ctx, char *note, size_t noten)
{
    int n = 0;
    if (noten) note[0] = 0;
    char *fw[1 + MGR_OTHER];
    size_t fwn[1 + MGR_OTHER];
    int nfw = 0;
    fw[nfw] = vm->bios; fwn[nfw++] = sizeof vm->bios;
    for (int i = 0; i < vm->nother; i++)
        if (vm->other[i].has_val && !strcmp(vm->other[i].key, "bios-vars-from")) { fw[nfw] = vm->other[i].val; fwn[nfw++] = sizeof vm->other[i].val; }
    for (int i = 0; i < nfw; i++) {
        char was[MGR_PATH];
        if (!fw[i][0] || !mgr_path_abs(fw[i]) || exists(ctx, fw[i], 0) || !mgr_copy(was, sizeof was, fw[i])) continue;
        if (mgr_fw_migrate(fw[i], fwn[i])) {
            if (exists(ctx, fw[i], 0)) {
                size_t o = strlen(note);
                char d[MGR_PATH];
                mgr_dirname(fw[i], d, sizeof d);
                if (o < noten) snprintf(note + o, noten - o, "%s%s -> " FW_BUNDLED_PREFIX "%s", o ? "; " : "", was, fw[i] + strlen(d) + 1);
                n++;
            } else mgr_copy(fw[i], fwn[i], was);
        }
    }
    n += mgr_fix_field(vmdir, vm->bios, sizeof vm->bios, 0, exists, ctx, note, noten);
    n += mgr_fix_field(vmdir, vm->hda, sizeof vm->hda, 0, exists, ctx, note, noten);
    n += mgr_fix_field(vmdir, vm->cdrom, sizeof vm->cdrom, 0, exists, ctx, note, noten);
    if (strcmp(vm->tpm, "none")) n += mgr_fix_field(vmdir, vm->tpm, sizeof vm->tpm, 0, exists, ctx, note, noten);
    for (int i = 0; i < vm->ndisk; i++) n += mgr_fix_field(vmdir, vm->disk[i].file, sizeof vm->disk[i].file, 0, exists, ctx, note, noten);
    for (int i = 0; i < vm->nshare; i++) {
        MgrShare sh;
        char out[MGR_PATH];
        if (mgr_share_parse(vm->share[i], &sh) && mgr_fix_field(vmdir, sh.dir, sizeof sh.dir, 1, exists, ctx, note, noten) &&
            mgr_share_format(&sh, out, sizeof out) && mgr_copy(vm->share[i], MGR_PATH, out)) n++;
    }
    for (int i = 0; i < vm->nother; i++) {
        MgrOther *x = &vm->other[i];
        if (!mgr_other_is_path(x)) continue;
        int isdir = !strcmp(x->key, "snapdir") || !strcmp(x->key, "capture-dir") || !strcmp(x->key, "agent-dir");
        n += mgr_fix_field(vmdir, x->val, sizeof x->val, isdir, exists, ctx, note, noten);
    }
    return n;
}
/* index in used[] (n absolute paths of running VMs' disks) of the one that is
 * disk too, or -1 */
static int mgr_disk_in_use(const char *disk, const char *const *used, int n)
{
    if (!disk || !*disk) return -1;
    for (int i = 0; i < n; i++) if (used[i] && mgr_same_path(disk, used[i])) return i;
    return -1;
}

/* ------------------------------------------- headless VMs and services
 * A VM's attach name (vslop -attach ID, the viewer's "Open screen") and its
 * Windows service's name ("vslop-" ID) come from its name: letters, digits,
 * - _ . kept, anything else '-'; if that changed the name or it is too long,
 * a hash of the whole name keeps two VMs apart. At most 42 bytes, so that
 * "vslop-" ID fits vslop's 48 (attach.h ATT_NAME_MAX). */
#define MGR_ID_MAX 42
static void mgr_attach_id(const char *name, char *out, size_t outn)
{
    char t[MGR_ID_MAX + 1];
    size_t o = 0, n = strlen(name);
    int changed = n > MGR_ID_MAX || !n;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        h = (h ^ c) * 16777619u;
        int ok = c < 0x80 && (isalnum(c) || c == '-' || c == '_' || (c == '.' && i > 0));
        if (!ok) changed = 1;
        if (!ok && o && t[o - 1] == '-') continue;   /* one '-' for a run of others (a UTF-8 letter is several bytes) */
        if (o < 33) t[o++] = ok ? (char)c : '-';
    }
    t[o] = 0;
    if (changed) {
        if (o > 33) o = 33;
        snprintf(t + o, sizeof t - o, "%s%08x", o ? "-" : "vm-", (unsigned)h);
    }
    snprintf(out, outn, "%s", t);
}
static void mgr_service_name(const char *name, char *out, size_t outn)
{
    char id[MGR_ID_MAX + 1];
    mgr_attach_id(name, id, sizeof id);
    snprintf(out, outn, "vslop-%s", id);
}
/* "S-1-" and digits and dashes: a SID as a string (the owner of a service VM) */
static int mgr_sid_ok(const char *s)
{
    size_t n = strlen(s);
    if (n < 5 || n > 184 || strncmp(s, "S-1-", 4)) return 0;
    for (size_t i = 4; i < n; i++) if (!isdigit((unsigned char)s[i]) && !(s[i] == '-' && s[i - 1] != '-')) return 0;
    return s[n - 1] != '-';
}
/* The value of an option kept in other[] (vga, uuid, display, ...), or NULL */
static const char *mgr_other_get(const MgrVm *vm, const char *key)
{
    for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, key)) return vm->other[i].has_val ? vm->other[i].val : "";
    return NULL;
}

/* x2APIC: on unless vm.cfg says "x2apic = off" (also no/false/0, as
 * vslop's config reader); no line, "x2apic" alone or "= on": on */
static int mgr_x2apic_on(const MgrVm *vm)
{
    const char *x = mgr_other_get(vm, "x2apic");
    return !x || !(!strcmp(x, "off") || !strcmp(x, "no") || !strcmp(x, "false") || !strcmp(x, "0"));
}

/* Monitors (vm.cfg "monitors", -monitors 1-4): the Display page's
 * selection 0-3 for 1-4 monitors; anything else in the file (absent,
 * "0", "5", "2x", "") is 0, one monitor. And back: index 0 writes no
 * line, 1-3 "2".."4". */
static int mgr_monitors_sel(const char *v)
{
    return v && v[0] >= '1' && v[0] <= '4' && !v[1] ? v[0] - '1' : 0;
}
static const char *mgr_monitors_value(int sel)
{
    static const char *const n[4] = { NULL, "2", "3", "4" };
    return sel > 0 && sel < 4 ? n[sel] : NULL;
}

/* the sound card (vm.cfg "audio", alone or with a sink): on keeps a sink
 * the file already names (audio = wav:FILE), off removes the line */
static int mgr_audio_set(MgrVm *vm, int on)
{
    const char *au = mgr_other_get(vm, "audio");
    if (!on) return mgr_other_set(vm, "audio", NULL);
    if (au && *au && strcmp(au, "off")) return 1;
    return mgr_other_flag(vm, "audio", 1);
}
/* the microphone (vm.cfg "mic"): only with the sound card; on keeps a
 * value the file already has (mic = tone), off removes the line */
static int mgr_mic_set(MgrVm *vm, int audio, int on)
{
    const char *m = mgr_other_get(vm, "mic");
    if (!audio || !on) return mgr_other_set(vm, "mic", NULL);
    if (m && *m && strcmp(m, "off")) return 1;
    return mgr_other_set(vm, "mic", "on");
}
/* A UUID from 16 random bytes (version 4, as SMBIOS shows it) */
static void mgr_uuid_from(const uint8_t r[16], char *out, size_t outn)
{
    uint8_t b[16];
    memcpy(b, r, 16);
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    snprintf(out, outn, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}
static int mgr_uuid_ok(const char *s)
{
    if (strlen(s) != 36) return 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; }
        else if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

/* "-usbdev usbip:HOST:PORT,busid=ID" for each usb-device entry whose bus
 * ID was found (u->at, mgr_usb_resolve()); the others are left out (the
 * caller has said why). The strings go into store[*k...]. -1: no room. */
static int mgr_usb_run_args(const MgrVm *vm, const char **args, int *n, char store[][MGR_PATH], int *k, int max)
{
    const char *eng = mgr_other_get(vm, "engine");
    if (eng && !strcmp(eng, "hcs")) return 0;   /* USB devices are vslop's own engine's: kept in vm.cfg, not passed */
    for (int i = 0; i < vm->nusb && i < MGR_USB; i++) {
        if (!vm->usbd[i].vid[0] || !vm->usbd[i].at[0]) continue;
        if (*n + 2 > max || *k + 1 > max) return -1;
        if (!mgr_usb_arg(&vm->usbd[i], store[*k], MGR_PATH)) return -1;
        args[(*n)++] = "-usbdev";
        args[(*n)++] = store[(*k)++];
    }
    return 0;
}

/* The command line the service runs (after vslop.exe itself): store[] holds
 * the strings, args[] points into it. Count, or -1 (extra options that do
 * not split, too many). */
#define MGR_SVC_ARGS 80
static int mgr_service_args(const MgrVm *vm, const char *cfg, const char *sid, unsigned timeout,
                            const char **args, char store[][MGR_PATH], int max)
{
    char id[MGR_ID_MAX + 1], svc[MGR_ID_MAX + 8];
    int n = 0, k = 0;
    if (max < 16) return -1;
    mgr_attach_id(vm->name, id, sizeof id);
    mgr_service_name(vm->name, svc, sizeof svc);
#define SA(s) do { snprintf(store[k], MGR_PATH, "%s", (s)); args[n++] = store[k++]; } while (0)
    SA("-service"); SA(svc);
    SA("-config"); SA(cfg);
    SA("-display"); SA("none");
    SA("-attach"); SA(id);
    { char cp[MGR_ID_MAX + 8]; snprintf(cp, sizeof cp, "pipe:%s", id); SA("-control"); SA(cp); }   /* the manager's own */
    if (sid && *sid) { SA("-attach-owner"); SA(sid); }
    if (timeout) { char t[16]; snprintf(t, sizeof t, "%u", timeout); SA("-service-timeout"); SA(t); }
#undef SA
    if (mgr_usb_run_args(vm, args, &n, store, &k, max) < 0) return -1;
    if (vm->extra[0]) {
        int ne = mgr_split_args(vm->extra, store + k, max - n);   /* n >= k: store + k has room */
        if (ne < 0) return -1;
        for (int i = 0; i < ne; i++) args[n++] = store[k + i];
    }
    return n;
}

/* What the manager runs for a VM (vm_start() in manager_win.c, and the
 * command the import dialog shows): EXE -config CFG -attach ID -control
 * pipe:ID [-usbdev ... for the usb-device entries found] [extra options].
 * fname is the VM's folder name (the attach ID
 * when vm.cfg has no name). args[] points into store[] (and at exe, cfg).
 * Count, or -1 (extra options that do not split, max too small). */
#define MGR_RUN_ARGS 80
static int mgr_run_args(const MgrVm *vm, const char *fname, const char *exe, const char *cfg,
                        const char **args, char store[][MGR_PATH], int max)
{
    int n = 0;
    if (max < 8) return -1;
    args[n++] = exe;
    args[n++] = "-config";
    args[n++] = cfg;
    mgr_attach_id(vm->name[0] ? vm->name : fname, store[0], MGR_PATH);   /* as manager_service_win.h's vm_ids() */
    args[n++] = "-attach";          /* Open screen, and Shut down without a control port */
    args[n++] = store[0];
    snprintf(store[1], MGR_PATH, "pipe:%.*s", MGR_ID_MAX, store[0]);
    args[n++] = "-control";         /* the manager's own: Reset, Shut down (this user only, no token) */
    args[n++] = store[1];
    int k = 2;
    if (mgr_usb_run_args(vm, args, &n, store, &k, max) < 0) return -1;
    if (vm->extra[0]) {
        int ne = mgr_split_args(vm->extra, store + k, max - n);   /* n >= k: store + k has room */
        if (ne < 0) return -1;
        for (int i = 0; i < ne; i++) args[n++] = store[k + i];
    }
    return n;
}

/* The TPM state file vslop uses for this VM: vm->tpm, or - no tpm line,
 * UEFI firmware and a disk, not -profile secure - its default, the disk's
 * name + ".tpm" (tpm_default() in src/dev/dev_tpm.c), in buf. NULL: no TPM
 * ("tpm = none", or no default). */
static const char *mgr_tpm_file(const MgrVm *vm, char *buf, size_t n)
{
    const char *prof = mgr_other_get(vm, "profile");
    if (!strcmp(vm->tpm, "none")) return NULL;
    if (vm->tpm[0]) return vm->tpm;
    if (!vm->bios[0] || !vm->hda[0] || (prof && !strcmp(prof, "secure"))) return NULL;
    int w = snprintf(buf, n, "%s.tpm", vm->hda);
    return w > 0 && (size_t)w < n ? buf : NULL;
}

/* -tpm-protect user (src/dev/tpm_file.h): the TPM's state is encrypted
 * with DPAPI, and the VM's SMBIOS UUID is part of the entropy it is sealed
 * with, so the state opens only with that UUID - a new one (or none) would
 * lock the TPM's keys away (BitLocker's recovery key, lost Windows Hello
 * PINs). `state` is what the caller found in the TPM's state file
 * (mgr_tpm_file()): MGR_TPMS_NONE no file or an empty one, MGR_TPMS_PLAIN,
 * MGR_TPMS_SEALED (it starts with TPMF_MAGIC), MGR_TPMS_UNKNOWN it could not
 * be read. Refused: a sealed state, or one that could not be read while
 * vm.cfg says tpm-protect = user. A plain state is sealed at the next start
 * with whatever UUID vm.cfg names then, so it may change.
 * 1 = old's UUID may become nw's; 0 = why says what to do. */
enum { MGR_TPMS_NONE, MGR_TPMS_PLAIN, MGR_TPMS_SEALED, MGR_TPMS_UNKNOWN };
#define MGR_TPMF_MAGIC "vslopTPM"   /* TPMF_MAGIC: the protected form's first 8 bytes */
MAYBE_UNUSED static int mgr_tpm_state_of(const char *b, size_t n)
{
    if (!b) return MGR_TPMS_UNKNOWN;
    if (!n) return MGR_TPMS_NONE;
    return n >= 8 && !memcmp(b, MGR_TPMF_MAGIC, 8) ? MGR_TPMS_SEALED : MGR_TPMS_PLAIN;
}
MAYBE_UNUSED static int mgr_uuid_change_ok(const MgrVm *old, const MgrVm *nw, int state, char *why, size_t whyn)
{
    const char *a = mgr_other_get(old, "uuid"), *b = mgr_other_get(nw, "uuid"), *tp = mgr_other_get(old, "tpm-protect");
    if (!a) a = "";
    if (!b) b = "";
    size_t i = 0;
    while (a[i] && tolower((unsigned char)a[i]) == tolower((unsigned char)b[i])) i++;
    if (!a[i] && !b[i]) return 1;   /* the same UUID (case aside) */
    int user = tp && !strcmp(tp, "user");
    if (state != MGR_TPMS_SEALED && !(state == MGR_TPMS_UNKNOWN && user)) return 1;
    snprintf(why, whyn, "%s", state == MGR_TPMS_SEALED ?
             "the TPM's state is encrypted for this Windows user (tpm-protect = user), sealed with the VM's UUID: a new UUID would "
             "lock the TPM's keys away (the guest then asks for its BitLocker recovery key). Keep the UUID, or turn tpm-protect off "
             "first (tpm-protect=none) and start the VM once, which decrypts the state; then change the UUID" :
             "tpm-protect = user, and the TPM's state file cannot be read to see whether it is encrypted with the VM's UUID. "
             "Keep the UUID, or turn tpm-protect off first (tpm-protect=none) and start the VM once; then change the UUID");
    return 0;
}

/* What the service's account must be able to open, outside the VM's own
 * folder (which it gets whole, with write access): every file and folder
 * vm.cfg names, vslop.exe and the default guest tools disc. vmdir and exe
 * absolute. */
typedef struct { char path[MGR_PATH]; int write, dir; } MgrGrant;
/* `own`: the file has an access list of its own even inside the VM's
 * folder (vslop makes the -tpm state owner-only, cut from the folder's:
 * host_file_private()), so the folder's grant does not reach it */
static int mgr_grant_add_own(MgrGrant *g, int n, int max, const char *vmdir, const char *p, int write, int dir, int own)
{
    char full[MGR_PATH];
    if (!p || !*p || n >= max || !mgr_join(vmdir, p, full, sizeof full)) return n;
    size_t dl = strlen(vmdir);
    if (!own && dl && strlen(full) > dl && (full[dl] == '\\' || full[dl] == '/') && !strstr(full + dl, "..")) {
        char head[MGR_PATH];
        memcpy(head, full, dl); head[dl] = 0;
        if (mgr_same_path(head, vmdir)) return n;   /* inside the VM's folder: it has that already */
    }
    for (int i = 0; i < n; i++) if (mgr_same_path(g[i].path, full)) { g[i].write |= write; return n; }
    snprintf(g[n].path, MGR_PATH, "%s", full);
    g[n].write = write; g[n].dir = dir;
    return n + 1;
}
static int mgr_grant_add(MgrGrant *g, int n, int max, const char *vmdir, const char *p, int write, int dir)
{
    return mgr_grant_add_own(g, n, max, vmdir, p, write, dir, 0);
}
static int mgr_service_grants(const MgrVm *vm, const char *vmdir, const char *exe, const char *tools_iso, MgrGrant *g, int max)
{
    int n = 0;
    if (max < 1) return 0;
    snprintf(g[0].path, MGR_PATH, "%s", vmdir);
    g[0].write = 1; g[0].dir = 1;
    n = 1;
    n = mgr_grant_add(g, n, max, vmdir, exe, 0, 0);
    n = mgr_grant_add(g, n, max, vmdir, vm->bios, 0, 0);
    n = mgr_grant_add(g, n, max, vmdir, vm->hda, 1, 0);
    n = mgr_grant_add(g, n, max, vmdir, vm->cdrom, 0, 0);
    char tpmd[MGR_PATH];
    n = mgr_grant_add_own(g, n, max, vmdir, mgr_tpm_file(vm, tpmd, sizeof tpmd), 1, 0, 1);
    for (int i = 0; i < vm->ndisk; i++) n = mgr_grant_add(g, n, max, vmdir, vm->disk[i].file, !vm->disk[i].ro && !vm->disk[i].cdrom, 0);
    for (int i = 0; i < vm->nshare; i++) {
        MgrShare sh;
        if (!mgr_share_parse(vm->share[i], &sh)) continue;
        n = mgr_grant_add(g, n, max, vmdir, sh.dir, !sh.ro, 1);
    }
    {   /* the VNC password file */
        MgrVnc x;
        if (vm->vnc[0] && mgr_vnc_parse(vm->vnc, &x) && x.password[0]) n = mgr_grant_add(g, n, max, vmdir, x.password, 0, 0);
    }
    for (int i = 0; i < vm->nother; i++) {
        const CfgOpt *o = cfg_find_opt(vm->other[i].key);
        if (!o || o->kind != CFG_PATH || !vm->other[i].has_val) continue;
        int w = !strcmp(vm->other[i].key, "fda");
        n = mgr_grant_add(g, n, max, vmdir, vm->other[i].val, w, 0);
    }
    if (tools_iso && mgr_other_get(vm, "guest-tools")) n = mgr_grant_add(g, n, max, vmdir, tools_iso, 0, 0);
    return n;
}

/* service.grants (manager_service_win.h): what installing the service
 * granted, one "<W|R><D|F> PATH" line each, so that removing it takes
 * exactly those back. Read strictly (audit AUD-20): every line complete
 * (ends in a newline), a known kind, an absolute path with no control
 * characters, at most max lines. The count, or -1 with why in err (the
 * remover then takes back what the VM's settings grant instead). */
static int mgr_grants_parse(const char *b, size_t n, MgrGrant *g, int max, char *err, size_t errn)
{
    int k = 0, line = 0;
    size_t i = 0;
    while (i < n) {
        line++;
        const char *l = b + i, *e = (const char *)memchr(l, '\n', n - i);
        if (!e) { snprintf(err, errn, "line %d does not end", line); return -1; }
        size_t len = (size_t)(e - l);
        i += len + 1;
        if (len < 4 || (l[0] != 'W' && l[0] != 'R') || (l[1] != 'D' && l[1] != 'F') || l[2] != ' ') {
            snprintf(err, errn, "line %d is not \"W|R D|F PATH\"", line);
            return -1;
        }
        if (len - 3 >= MGR_PATH) { snprintf(err, errn, "line %d: the path is too long", line); return -1; }
        for (size_t j = 3; j < len; j++)
            if ((unsigned char)l[j] < 0x20 || l[j] == 0x7f) { snprintf(err, errn, "line %d: a control character in the path", line); return -1; }
        if (k >= max) { snprintf(err, errn, "more than %d lines", max); return -1; }
        memcpy(g[k].path, l + 3, len - 3);
        g[k].path[len - 3] = 0;
        if (!mgr_path_abs(g[k].path)) { snprintf(err, errn, "line %d: not an absolute path", line); return -1; }
        g[k].write = l[0] == 'W';
        g[k].dir = l[1] == 'D';
        k++;
    }
    return k;
}

/* ------------------------------------------------------- vslop set
 * "vslop set NAME KEY=VALUE..." (src/ctl/vmlib.c) changes vm.cfg's keys
 * one by one through the checks the Settings dialog applies (the same
 * limits: MGR_RAM_MIN..., mgr_boot_ok(), mgr_vnc_ok(), mgr_uuid_ok(),
 * the disk, share and USB parsers). vslop then checks each value with its
 * own option table as well (opts_check_words()). An empty VALUE removes
 * the key (back to vslop's default). The keys that may repeat (disk, net,
 * share, usb-device, usbdev): the first KEY=VALUE of a command replaces
 * every line of that key, each further one in the same command adds one,
 * so "net=user net=user,model=e1000e" gives two cards. */
/* A UEFI VM's own variable store in its folder (vm.cfg bios-vars), and what
 * the details pane says of a UEFI VM without one (0.6.5) */
#define MGR_VARS_FILE "OVMF_VARS.fd"
#define MGR_VARS_OFF_NOTE "not kept between starts (Settings > Security)"
#define MGR_RAM_MIN  16        /* MB: the Settings dialog's limits */
#define MGR_RAM_MAX  1048576
#define MGR_CPUS_MAX 64
#define MGR_TOKEN_MIN 8        /* a control token the manager accepts */
static const char *const mgr_icon_ids[] = { "windows", "linux", "dos", "other" };
/* "dc", "a"...: the letters a, c and d only */
static int mgr_boot_ok(const char *b)
{
    if (!*b || strlen(b) >= sizeof ((MgrVm *)0)->boot) return 0;
    for (; *b; b++) if (!strchr("acd", *b)) return 0;
    return 1;
}
/* key is one of the lines that may repeat (its canonical name in *canon) */
MAYBE_UNUSED static int mgr_set_is_list(const char *key)
{
    return !strcmp(key, "disk") || !strcmp(key, "net") || !strcmp(key, "share") || !strcmp(key, "usb-device") || !strcmp(key, "usbdev");
}
/* "drive" is "disk", "nic" a further "net" (vm.cfg reads both) */
MAYBE_UNUSED static const char *mgr_set_canon(const char *key)
{
    if (!strcmp(key, "drive")) return "disk";
    if (!strcmp(key, "nic")) return "net";
    return key;
}
/* a number from min to max, digits only */
MAYBE_UNUSED static int mgr_num(const char *s, long min, long max, long *out)
{
    char *e;
    if (!isdigit((unsigned char)s[0]) || strlen(s) > 12) return 0;
    long v = strtol(s, &e, 10);
    if (*e || v < min || v > max) return 0;
    *out = v;
    return 1;
}
/* drop the usb entries of one kind (usb-device: vid set; usbdev: not) */
MAYBE_UNUSED static void mgr_usb_drop_kind(MgrVm *vm, int dev)
{
    int k = 0;
    for (int i = 0; i < vm->nusb; i++) if ((vm->usbd[i].vid[0] != 0) != dev) vm->usbd[k++] = vm->usbd[i];
    for (int i = k; i < vm->nusb; i++) memset(&vm->usbd[i], 0, sizeof vm->usbd[i]);
    vm->nusb = k;
}

/* One KEY=VALUE onto vm. first: the first time this command names a key
 * that may repeat. 1 = done; 0 = refused, vm unchanged in that key, why
 * says what the key takes. */
MAYBE_UNUSED static int mgr_set_key(MgrVm *vm, const char *key, const char *val, int first, char *why, size_t whyn)
{
#define SET_NO(...) do { snprintf(why, whyn, __VA_ARGS__); return 0; } while (0)
    const CfgOpt *o = cfg_find_opt(key);
    int clear = !*val;
    long n;
    if (!o || o->kind == CFG_GONE || o->kind == CFG_FORMAT) SET_NO("not a vm.cfg key (vslop set NAME --list shows them)");
    if (!mgr_value_ok(val)) SET_NO("one line of text: no control characters, valid UTF-8, at most %d bytes", CFG_MAX_LINE - 40);
    key = mgr_set_canon(key);
    if (!strcmp(key, "name")) { if (!mgr_copy(vm->name, sizeof vm->name, val)) SET_NO("at most %d bytes", (int)sizeof vm->name - 1); return 1; }
    if (!strcmp(key, "note")) { if (!mgr_copy(vm->desc, sizeof vm->desc, val)) SET_NO("one line of at most %d bytes", MGR_NOTE - 1); return 1; }
    if (!strcmp(key, "os")) {
        int ok = clear;
        for (int i = 0; i < MGR_OS_N; i++) ok |= !strcmp(val, mgr_os_ids[i]);
        if (!ok) SET_NO("windows11, linux, linux-secure or other");
        snprintf(vm->os, sizeof vm->os, "%s", val);
        return 1;
    }
    if (!strcmp(key, "icon")) {
        int ok = clear;
        for (int i = 0; i < 4; i++) ok |= !strcmp(val, mgr_icon_ids[i]);
        if (!ok) SET_NO("windows, linux, dos or other");
        snprintf(vm->icon, sizeof vm->icon, "%s", val);
        return 1;
    }
    if (!strcmp(key, "m")) {
        if (!clear && !mgr_num(val, MGR_RAM_MIN, MGR_RAM_MAX, &n)) SET_NO("memory in MB, %d to %d", MGR_RAM_MIN, MGR_RAM_MAX);
        vm->ram_mb = clear ? 0 : (unsigned)n;
        return 1;
    }
    if (!strcmp(key, "smp")) {
        if (!clear && !mgr_num(val, 1, MGR_CPUS_MAX, &n)) SET_NO("CPUs, 1 to %d", MGR_CPUS_MAX);
        vm->cpus = clear ? 0 : (int)n;
        return 1;
    }
    if (!strcmp(key, "boot")) {
        if (!clear && !mgr_boot_ok(val)) SET_NO("boot order: the letters a (floppy), c (disk) and d (CD) only");
        snprintf(vm->boot, sizeof vm->boot, "%s", val);
        return 1;
    }
    if (!strcmp(key, "bios") || !strcmp(key, "hda") || !strcmp(key, "cdrom") || !strcmp(key, "tpm")) {
        char *f = key[0] == 'b' ? vm->bios : key[0] == 'h' ? vm->hda : key[0] == 'c' ? vm->cdrom : vm->tpm;
        if (!mgr_copy(f, MGR_PATH, val)) SET_NO("a path of at most %d bytes", MGR_PATH - 1);
        return 1;
    }
    if (!strcmp(key, "kbd")) {
        if (!clear && strcmp(val, "us") && strcmp(val, "fi")) SET_NO("us or fi (Finnish/Swedish)");
        snprintf(vm->kbd, sizeof vm->kbd, "%s", val);
        return 1;
    }
    if (!strcmp(key, "usb") || !strcmp(key, "nested")) {
        int on = 0;
        if (!clear && !mgr_switch(val, &on)) SET_NO("on or off");
        *(key[0] == 'u' ? &vm->usb : &vm->nested) = on;
        return 1;
    }
    if (!strcmp(key, "control")) {
        int port = 0;
        char tok[MGR_TOKEN + 1] = "";
        if (clear) { vm->control_port = 0; vm->control_token[0] = 0; return 1; }
        if (!mgr_parse_control(val, &port, tok) || strlen(tok) < MGR_TOKEN_MIN)
            SET_NO("PORT,token=SECRET: a port 1 to 65535 on 127.0.0.1, and a token of %d to %d letters, digits or -_.~+/=", MGR_TOKEN_MIN, MGR_TOKEN);
        vm->control_port = port;
        memcpy(vm->control_token, tok, sizeof tok);
        return 1;
    }
    if (!strcmp(key, "vnc")) {
        MgrVnc x;
        if (!clear && !mgr_vnc_parse(val, &x)) SET_NO("[ADDR:]PORT[,password=FILE], a port 1 to 65535");
        if (!clear && !mgr_vnc_ok(&x)) SET_NO("another address than 127.0.0.1 needs a password file (,password=FILE): other computers may connect only with one");
        snprintf(vm->vnc, sizeof vm->vnc, "%s", val);
        return 1;
    }
    if (!strcmp(key, "uuid")) {
        if (!clear && !mgr_uuid_ok(val)) SET_NO("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits)");
        if (!mgr_other_set(vm, key, clear ? NULL : val)) SET_NO("too many options in vm.cfg");
        return 1;
    }
    if (mgr_set_is_list(key)) {
        if (first) {
            if (!strcmp(key, "disk")) vm->ndisk = 0;
            else if (!strcmp(key, "share")) vm->nshare = 0;
            else if (!strcmp(key, "net")) { vm->net[0] = 0; vm->nnic = 0; }
            else mgr_usb_drop_kind(vm, key[3] == '-');
        }
        if (clear) return 1;
        if (!strcmp(key, "disk")) {
            if (vm->ndisk >= MGR_DISKS) SET_NO("at most %d disk lines", MGR_DISKS);
            if (!mgr_disk_parse(val, &vm->disk[vm->ndisk])) SET_NO("FILE[,bus=ide|ahci|virtio][,media=disk|cdrom][,ro] (a CD not on virtio)");
            vm->ndisk++;
        } else if (!strcmp(key, "share")) {
            MgrShare s;
            if (vm->nshare >= MGR_SHARES) SET_NO("at most %d shared folders", MGR_SHARES);
            if (!mgr_share_parse(val, &s)) SET_NO("TAG=FOLDER[,ro][,uid=N][,gid=N][,reserve=MB]");
            snprintf(vm->share[vm->nshare++], MGR_PATH, "%s", val);
        } else if (!strcmp(key, "net")) {
            if (!strcmp(val, "none")) {
                if (vm->net[0]) SET_NO("none: no network card at all, so not with another net value");
                return 1;
            }
            if (!vm->net[0]) { if (!mgr_copy(vm->net, sizeof vm->net, val)) SET_NO("at most %d bytes", (int)sizeof vm->net - 1); }
            else if (vm->nnic >= MGR_NICS) SET_NO("at most %d network cards", MGR_NICS + 1);
            else if (!mgr_copy(vm->nic[vm->nnic++], sizeof vm->nic[0], val)) { vm->nnic--; SET_NO("at most %d bytes", (int)sizeof vm->nic[0] - 1); }
        } else {
            if (vm->nusb >= MGR_USB) SET_NO("at most %d USB devices (usb-device and usbdev lines together)", MGR_USB);
            if (!mgr_usb_parse(key, val, &vm->usbd[vm->nusb]))
                SET_NO(key[3] == '-' ? "VID:PID[,serial=S][,server=127.0.0.1[:PORT]] (VID and PID 4 hex digits each)" : "[usbip:HOST[:PORT],busid=]ID");
            vm->nusb++;
        }
        return 1;
    }
    /* every other option: kept in other[] as vslop's own option */
    if (o->kind == CFG_FLAG) {
        int on = 0;
        if (!clear && !mgr_switch(val, &on)) SET_NO("on or off");
        if (!mgr_other_flag(vm, key, on)) SET_NO("too many options in vm.cfg");
        return 1;
    }
    if (o->kind == CFG_ONOFF || o->kind == CFG_AUDIO) {
        int on = 0;
        if (!clear && mgr_switch(val, &on)) val = on ? "on" : "off";
        else if (!clear && o->kind == CFG_ONOFF) SET_NO("on or off");
        if (o->kind == CFG_AUDIO && !strcmp(val, "off")) clear = 1;
    }
    if (!mgr_other_set(vm, key, clear ? NULL : val)) SET_NO("too many options in vm.cfg");
    return 1;
#undef SET_NO
}
/* The VM as a whole after vslop set's changes: what no single key can
 * check. 1 = ok, else why. */
MAYBE_UNUSED static int mgr_set_finish(const MgrVm *vm, char *why, size_t whyn)
{
    MgrVnc x;
    if (vm->vnc[0] && mgr_vnc_parse(vm->vnc, &x) && vm->control_port == x.port) {
        snprintf(why, whyn, "vnc and control need different ports");
        return 0;
    }
    return 1;
}
/* What vslop's option check gets for key=val: the option and its value
 * (NULL: none to check). CFG_PATH values are made absolute against dir,
 * as -config would. 1 = there is something to check. */
MAYBE_UNUSED static int mgr_set_check_args(const char *dir, const char *key, const char *val, char *opt, size_t optn, char *arg, size_t argn)
{
    const CfgOpt *o = cfg_find_opt(key);
    key = mgr_set_canon(key);
    if (!o || !*val || o->kind == CFG_INFO || o->kind == CFG_FLAG || o->kind == CFG_ONOFF || o->kind == CFG_DRIVE || o->kind == CFG_SHARE) return 0;
    if (!strcmp(key, "tpm") && !strcmp(val, "none")) return 0;
    if (o->kind == CFG_AUDIO && (!strcmp(val, "on") || !strcmp(val, "off"))) return 0;
    if (!strcmp(key, "net") && !strcmp(val, "none")) return 0;
    snprintf(opt, optn, "-%s", key);
    if (o->kind == CFG_PATH) return mgr_join(dir, val, arg, argn);
    return mgr_copy(arg, argn, val);
}

/* ------------------------------------------------------- save state (0.4) */
/* A VM is "saved" when its snapshots.cfg's current snapshot is the one
 * "savestate" took (disk/disk_snap.h DSNAP_SAVED) with a running state:
 * its next start resumes it. snapshots.cfg is a file (untrusted): read
 * with vm.cfg's lexer, bounded; only looked at. */
#define MGR_SAVED_NAME "Saved state"
typedef struct { long current; int cur_named, cur_state, in_cur; } MgrSavedScan;
static int mgr_saved_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrSavedScan *sc = (MgrSavedScan *)ctx;
    (void)line; (void)err; (void)errn;
    if (!val) return 1;
    if (!strcmp(key, "current")) sc->current = atol(val);
    else if (!strcmp(key, "snapshot")) sc->in_cur = sc->current > 0 && atol(val) == sc->current;
    else if (sc->in_cur && !strcmp(key, "name")) sc->cur_named = !strcmp(val, MGR_SAVED_NAME);
    else if (sc->in_cur && !strcmp(key, "state")) sc->cur_state = 1;
    return 1;
}
MAYBE_UNUSED static int mgr_snap_saved(char *buf, size_t n)
{
    MgrSavedScan sc;
    char e[200];
    memset(&sc, 0, sizeof sc);
    if (!cfg_lex_lim(buf, n, 512 * 1024, 8192, mgr_saved_item, &sc, e, sizeof e)) return 0;
    return sc.cur_named && sc.cur_state;
}

/* The disks a VM's snapshots.cfg holds ("disk =" lines, as vm.cfg named
 * them), for Settings > Storage's Remove (detach-disk, 0.7): at most max
 * into out. The file is untrusted: bounded, only looked at; vslop checks
 * it in full when it runs. -1 = it does not read. */
typedef struct { char (*out)[MGR_PATH]; int n, max; const char *key; } MgrSnapDisks;
static int mgr_snap_disk_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    MgrSnapDisks *sc = (MgrSnapDisks *)ctx;
    (void)line; (void)err; (void)errn;
    if (val && !strcmp(key, sc->key) && sc->n < sc->max && strlen(val) < MGR_PATH) snprintf(sc->out[sc->n++], MGR_PATH, "%s", val);
    return 1;
}
/* the same for another key: "aside", the disks set aside (detach-disk
 * keep), which Combine merges into their files too (0.7) */
MAYBE_UNUSED static int mgr_snap_disks_key(char *buf, size_t n, const char *key, char (*out)[MGR_PATH], int max)
{
    MgrSnapDisks sc = { out, 0, max, key };
    char e[200];
    if (!cfg_lex_lim(buf, n, 512 * 1024, 8192, mgr_snap_disk_item, &sc, e, sizeof e)) return -1;
    return sc.n;
}
MAYBE_UNUSED static int mgr_snap_disks(char *buf, size_t n, char (*out)[MGR_PATH], int max)
{
    return mgr_snap_disks_key(buf, n, "disk", out, max);
}
/* The disks vm writes (the boot disk unless it is a .vbox, and the
 * read-write disk lines): the ones snapshots hold */
MAYBE_UNUSED static int mgr_rw_disks(const MgrVm *vm, const char **out, int max)
{
    int n = 0;
    size_t hl = strlen(vm->hda);
    int vbox = hl > 5 && vm->hda[hl - 5] == '.';
    for (int k = 0; vbox && k < 4; k++) vbox = tolower((unsigned char)vm->hda[hl - 4 + k]) == "vbox"[k];
    if (vm->hda[0] && !vbox && n < max) out[n++] = vm->hda;
    for (int i = 0; i < vm->ndisk && n < max; i++) if (!vm->disk[i].ro && !vm->disk[i].cdrom) out[n++] = vm->disk[i].file;
    return n;
}

/* ------------------------------------------------------- VirtualBox */
#define VBOX_MAX_FILE  (4u << 20)
#define VBOX_MAX_ATTR  4096
#define VBOX_MAX_ATTRS 48
#define VBOX_MAX_DEPTH 64
#define VBOX_MAX_MEDIA 256

#define VBOX_NICS 8
typedef struct {
    char name[MGR_NAME];
    unsigned ram_mb;
    int cpus, efi, tpm, usb, nic, audio;
    char hda[MGR_PATH], cdrom[MGR_PATH];   /* absolute */
    char hd_bus[8];                        /* the first disk's controller: ide, ahci, virtio; "" unknown */
    MgrDisk disk[MGR_DISKS];               /* the other disks and CDs, in place */
    int ndisk;
    char nic_model[MGR_NICS + 1][8];       /* per enabled adapter: virtio or e1000e */
    MgrShare share[MGR_SHARES];
    int nshare;
    MgrUsb usb_dev[MGR_USB];               /* active USB device filters with one exact VID:PID */
    int nusb_dev;
    char warn[2048];                       /* things not imported, or imported differently */
    int use_vbox;                          /* the disk is a snapshot chain or registered globally:
                                              hda must be the .vbox itself (vslop opens the chain) */
    /* SECURITY.md AUD-15: files the .vbox names outside its own folder (an
     * absolute or UNC location, or one with ".."): legitimate for a disk on
     * another drive, but a .vbox from elsewhere could name any file. The
     * import shows them and asks before it uses such a hard disk in place. */
    int hda_outside, cdrom_outside, disk_outside[MGR_DISKS];
    int noutside;                          /* hard disks among them (used read-write) */
} MgrVbox;

typedef struct { char uuid[48]; char loc[MGR_PATH]; int dvd, diff, children, outside; } VboxMedium;
typedef struct {
    MgrVbox *out;
    const char *dir;
    VboxMedium media[VBOX_MAX_MEDIA]; int nmedia;
    char attached_hd[VBOX_MAX_MEDIA][48]; int nhd;
    char attached_dvd[VBOX_MAX_MEDIA][48]; int ndvd;
    char hd_bus[VBOX_MAX_MEDIA][8], dvd_bus[VBOX_MAX_MEDIA][8];   /* their controllers' buses */
    char cur_attach[16];                   /* type of the AttachedDevice we are in */
    char cur_bus[8];                       /* the StorageController we are in, as a vslop bus */
    int cur_adapter;                       /* the enabled Adapter we are in, its index; -1 */
    char stack[VBOX_MAX_DEPTH][32]; int depth;
    int medium_stack[VBOX_MAX_DEPTH];      /* media index of open HardDisk elements, -1 */
    int machines;
    int last_medium;                       /* media index the last element added, -1 */
} VboxCtx;

/* A location (as the .vbox writes it) outside the .vbox's folder dir:
 * absolute (a drive, UNC, or /) and not under dir, or with a ".." part */
static int vbox_outside(const char *dir, const char *loc)
{
    for (const char *q = loc; *q; ) {
        size_t n = strcspn(q, "/\\");
        if (n == 2 && q[0] == '.' && q[1] == '.') return 1;
        q += n;
        if (*q) q++;
    }
    if (!mgr_path_abs(loc) && loc[0] != '\\' && loc[0] != '/') return 0;
    size_t dl = strlen(dir);
    while (dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\')) dl--;
    if (!dl) return 1;
    for (size_t i = 0; i < dl; i++) {
        char a = loc[i], b = dir[i];
        if (!a) return 1;
        if (a == '\\') a = '/';
        if (b == '\\') b = '/';
        if (cfg_win_paths && a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (cfg_win_paths && b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 1;
    }
    return loc[dl] != '/' && loc[dl] != '\\';
}
/* the sentence about a hard disk outside the folder */
static void vbox_warn_outside(MgrVbox *o, const char *what, const char *path)
{
    snprintf(o->warn + strlen(o->warn), sizeof o->warn - strlen(o->warn),
             "%s %.300s is outside the VM's folder: it is used read-write where it is (the import asks first). ", what, path);
}

/* "&amp;" and friends and &#N; / &#xN; in [s, e) into out (UTF-8). 1 = ok. */
static int vbox_unescape(const char *s, const char *e, char *out, size_t outn)
{
    size_t o = 0;
    while (s < e) {
        unsigned long c;
        if (*s == '&') {
            const char *semi = memchr(s, ';', (size_t)(e - s));
            if (!semi || semi - s > 12) return 0;
            size_t l = (size_t)(semi - s - 1);
            const char *nm = s + 1;
            if (l == 3 && !memcmp(nm, "amp", 3)) c = '&';
            else if (l == 2 && !memcmp(nm, "lt", 2)) c = '<';
            else if (l == 2 && !memcmp(nm, "gt", 2)) c = '>';
            else if (l == 4 && !memcmp(nm, "quot", 4)) c = '"';
            else if (l == 4 && !memcmp(nm, "apos", 4)) c = '\'';
            else if (l >= 2 && nm[0] == '#') {
                char num[12]; char *end;
                memcpy(num, nm + 1, l - 1); num[l - 1] = 0;
                int hex = num[0] == 'x';
                if (!num[hex]) return 0;
                for (const char *q = num + hex; *q; q++) if (hex ? !isxdigit((unsigned char)*q) : !isdigit((unsigned char)*q)) return 0;
                c = strtoul(num + hex, &end, hex ? 16 : 10);
                if (!c || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return 0;
            } else return 0;                 /* no other entities: none can be defined */
            s = semi + 1;
        } else {
            size_t l = cfg_utf8_len((const unsigned char *)s, (size_t)(e - s));
            if (!l) return 0;
            if (o + l >= outn) return 0;
            memcpy(out + o, s, l); o += l; s += l;
            continue;
        }
        if (c < 0x20 && c != '\t') return 0;   /* no control characters in what we keep */
        char u[4]; size_t ul;
        if (c < 0x80) { u[0] = (char)c; ul = 1; }
        else if (c < 0x800) { u[0] = (char)(0xC0 | c >> 6); u[1] = (char)(0x80 | (c & 63)); ul = 2; }
        else if (c < 0x10000) { u[0] = (char)(0xE0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 63)); u[2] = (char)(0x80 | (c & 63)); ul = 3; }
        else { u[0] = (char)(0xF0 | c >> 18); u[1] = (char)(0x80 | (c >> 12 & 63)); u[2] = (char)(0x80 | (c >> 6 & 63)); u[3] = (char)(0x80 | (c & 63)); ul = 4; }
        if (o + ul >= outn) return 0;
        memcpy(out + o, u, ul); o += ul;
    }
    out[o] = 0;
    return 1;
}

typedef struct { char name[32]; char val[VBOX_MAX_ATTR + 1]; } VboxAttr;
static const char *vbox_attr(const VboxAttr *a, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(a[i].name, name)) return a[i].val;
    return NULL;
}
static int vbox_uuid_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return !*a && !*b;
}

#define VBOX_WARN(...) snprintf(o->warn + strlen(o->warn), sizeof o->warn - strlen(o->warn), __VA_ARGS__)
static int vbox_element(VboxCtx *c, const char *el, const VboxAttr *a, int na, char *err, size_t errn)
{
    const char *parent = c->depth ? c->stack[c->depth - 1] : "";
    const char *v;
    MgrVbox *o = c->out;
    for (int i = 0; i < c->depth; i++)      /* a snapshot's saved hardware is not the VM's */
        if (!strcmp(c->stack[i], "Snapshot")) return 1;
    if (!strcmp(el, "Machine")) {
        if (++c->machines > 1) { snprintf(err, errn, "more than one Machine element"); return 0; }
        if ((v = vbox_attr(a, na, "name"))) snprintf(o->name, sizeof o->name, "%.*s", (int)sizeof o->name - 1, v);
    } else if (!strcmp(el, "Memory") && (v = vbox_attr(a, na, "RAMSize"))) {
        unsigned long m = strtoul(v, NULL, 10);
        o->ram_mb = m >= 1 && m <= (1u << 22) ? (unsigned)m : 0;
    } else if (!strcmp(el, "CPU")) {
        long n = (v = vbox_attr(a, na, "count")) ? strtol(v, NULL, 10) : 1;
        o->cpus = n >= 1 && n <= 64 ? (int)n : 1;
    } else if (!strcmp(el, "Firmware") && (v = vbox_attr(a, na, "type"))) {
        o->efi = !strncmp(v, "EFI", 3);
    } else if (!strcmp(el, "TrustedPlatformModule") && (v = vbox_attr(a, na, "type"))) {
        o->tpm = !strcmp(v, "v2_0");
        if (o->tpm) snprintf(o->warn + strlen(o->warn), sizeof o->warn - strlen(o->warn), "The TPM starts empty: BitLocker or Windows Hello keys from VirtualBox's TPM are not carried over. ");
        if (!strcmp(v, "v1_2")) snprintf(o->warn + strlen(o->warn), sizeof o->warn - strlen(o->warn), "TPM 1.2 not imported (vslop has TPM 2.0). ");
    } else if (!strcmp(el, "Controller") && !strcmp(parent, "Controllers")) {
        o->usb = 1;
    } else if (!strcmp(el, "DeviceFilter") && (v = vbox_attr(a, na, "active")) && !strcmp(v, "true")) {
        /* one exact VID:PID (and serial) becomes a usb-device entry; ranges, wildcards and other criteria do not */
        const char *vid = vbox_attr(a, na, "vendorId"), *pid = vbox_attr(a, na, "productId"), *ser = vbox_attr(a, na, "serialNumber");
        const char *nm = (v = vbox_attr(a, na, "name")) ? v : "";
        MgrUsb u;
        memset(&u, 0, sizeof u);
        if (o->nusb_dev < MGR_USB && vid && pid && mgr_usb_hex4(vid, strlen(vid), u.vid) && mgr_usb_hex4(pid, strlen(pid), u.pid) &&
            (!ser || !*ser || (strlen(ser) <= MGR_USB_SERIAL && mgr_usb_serial_ok(ser) && mgr_copy(u.serial, sizeof u.serial, ser)))) {
            o->usb_dev[o->nusb_dev++] = u;
            VBOX_WARN("USB device filter \"%.60s\" imported as the device %s:%s%s%s (usbipd-win shares it: Settings > USB devices). ", nm, u.vid, u.pid,
                      u.serial[0] ? ", serial " : "", u.serial);
        } else VBOX_WARN("USB device filter \"%.60s\" not imported (only a filter naming one vendor and product ID becomes a USB device). ", nm);
    } else if (!strcmp(el, "Adapter")) {
        c->cur_adapter = -1;
        if (!(v = vbox_attr(a, na, "enabled")) || strcmp(v, "true")) return 1;
        if (o->nic >= MGR_NICS + 1) { VBOX_WARN("More than %d network cards: the rest not imported. ", MGR_NICS + 1); return 1; }
        const char *t = vbox_attr(a, na, "type");
        c->cur_adapter = o->nic++;
        if (t && !strcmp(t, "virtio")) snprintf(o->nic_model[c->cur_adapter], 8, "virtio");
        else {
            snprintf(o->nic_model[c->cur_adapter], 8, "e1000e");   /* Windows has its driver built in */
            if (t && strncmp(t, "8254", 4)) VBOX_WARN("Network card %d (%.20s) becomes an Intel e1000e. ", c->cur_adapter + 1, t);
        }
    } else if (!strcmp(parent, "Adapter") && c->cur_adapter >= 0 &&
               (!strcmp(el, "BridgedInterface") || !strcmp(el, "HostOnlyInterface") || !strcmp(el, "InternalNetwork") ||
                !strcmp(el, "GenericInterface") || !strcmp(el, "NATNetwork") || !strcmp(el, "HostOnlyNetwork"))) {
        VBOX_WARN("Network card %d was attached to %s: vslop has NAT only (the guest gets 10.0.%d.15 and reaches the network through this computer). ",
                  c->cur_adapter + 1, el, 2 + c->cur_adapter);
    } else if (!strcmp(el, "Forwarding")) {
        const char *hp = vbox_attr(a, na, "hostport"), *gp = vbox_attr(a, na, "guestport"), *nm = vbox_attr(a, na, "name");
        VBOX_WARN("Port forward \"%.40s\" (host %.6s -> guest %.6s) not imported: vslop's NAT has no port forwarding. ",
                  nm ? nm : "", hp ? hp : "?", gp ? gp : "?");
    } else if (!strcmp(el, "SharedFolder") && !strcmp(parent, "SharedFolders")) {
        const char *nm = vbox_attr(a, na, "name"), *hp = vbox_attr(a, na, "hostPath"), *wr = vbox_attr(a, na, "writable");
        if (!nm || !hp) return 1;
        if (o->nshare >= MGR_SHARES) { VBOX_WARN("Shared folder %.40s not imported (at most %d). ", nm, MGR_SHARES); return 1; }
        MgrShare *sh = &o->share[o->nshare];
        memset(sh, 0, sizeof *sh);
        sh->uid = sh->gid = -1;
        int okn = 1;
        for (const char *q = nm; *q; q++) if (*q == ',' || *q == '=' || (unsigned char)*q < 0x20) okn = 0;
        if (!okn || !mgr_copy(sh->tag, sizeof sh->tag, nm) || !mgr_copy(sh->dir, sizeof sh->dir, hp)) { VBOX_WARN("Shared folder %.40s not imported (its name or path). ", nm); return 1; }
        sh->ro = !wr || strcmp(wr, "true");
        o->nshare++;
    } else if (!strcmp(el, "AudioAdapter") && (v = vbox_attr(a, na, "enabled")) && !strcmp(v, "true")) {
        o->audio = 1;
    } else if (!strcmp(el, "Port") && !strcmp(parent, "UART") && (v = vbox_attr(a, na, "enabled")) && !strcmp(v, "true")) {
        VBOX_WARN("Serial port %s not imported (vslop: -serial tcp: or pipe: in Settings' extra options). ", (v = vbox_attr(a, na, "slot")) ? v : "?");
    } else if (!strcmp(el, "RemoteDisplay") && (v = vbox_attr(a, na, "enabled")) && !strcmp(v, "true")) {
        VBOX_WARN("VirtualBox remote display not imported: use Settings, Remote display (VNC). ");
    } else if (!strcmp(el, "NVRAM") && vbox_attr(a, na, "path")) {
        VBOX_WARN("UEFI variables (boot entries, Secure Boot keys) are not carried over: the VM starts with OVMF's own. ");
    } else if (!strcmp(el, "StorageController")) {
        const char *t = vbox_attr(a, na, "type");
        c->cur_bus[0] = 0;
        if (!t) return 1;
        if (!strcmp(t, "AHCI")) snprintf(c->cur_bus, sizeof c->cur_bus, "ahci");
        else if (!strncmp(t, "PIIX", 4) || !strcmp(t, "ICH6")) snprintf(c->cur_bus, sizeof c->cur_bus, "ide");
        else if (!strcmp(t, "VirtioSCSI")) { snprintf(c->cur_bus, sizeof c->cur_bus, "virtio"); VBOX_WARN("virtio-SCSI disks become virtio-blk (Windows: the viostor driver). "); }
        else VBOX_WARN("Disks on the %.20s controller go on SATA (AHCI). ", t);
    } else if ((!strcmp(el, "HardDisk") && (!strcmp(parent, "HardDisks") || !strcmp(parent, "HardDisk"))) ||
               (!strcmp(el, "Image") && !strcmp(parent, "DVDImages"))) {
        const char *u = vbox_attr(a, na, "uuid"), *l = vbox_attr(a, na, "location");
        if (!u || !l) return 1;
        if (c->nmedia >= VBOX_MAX_MEDIA) { snprintf(err, errn, "too many media"); return 0; }
        VboxMedium *m = &c->media[c->nmedia];
        if (!mgr_copy(m->uuid, sizeof m->uuid, u) || !mgr_join(c->dir, l, m->loc, sizeof m->loc)) { snprintf(err, errn, "a medium's uuid or location is too long"); return 0; }
        m->dvd = el[0] == 'I';
        m->outside = vbox_outside(c->dir, l);
        m->diff = !strcmp(parent, "HardDisk");
        if (m->diff && c->depth && c->medium_stack[c->depth - 1] >= 0) c->media[c->medium_stack[c->depth - 1]].children++;
        c->last_medium = c->nmedia++;
    } else if (!strcmp(el, "AttachedDevice")) {
        snprintf(c->cur_attach, sizeof c->cur_attach, "%.15s", (v = vbox_attr(a, na, "type")) ? v : "");
    } else if (!strcmp(el, "Image") && !strcmp(parent, "AttachedDevice") && (v = vbox_attr(a, na, "uuid"))) {
        if (!strcmp(c->cur_attach, "HardDisk") && c->nhd < VBOX_MAX_MEDIA) {
            snprintf(c->hd_bus[c->nhd], 8, "%s", c->cur_bus);
            snprintf(c->attached_hd[c->nhd++], 48, "%.47s", v);
        }
        if (!strcmp(c->cur_attach, "DVD") && c->ndvd < VBOX_MAX_MEDIA) {
            snprintf(c->dvd_bus[c->ndvd], 8, "%s", c->cur_bus);
            snprintf(c->attached_dvd[c->ndvd++], 48, "%.47s", v);
        }
    }
    return 1;
}

/* A .vbox file (n bytes) from folder dir into out. 1 = ok, else err. */
static int mgr_vbox_parse(const char *buf, size_t n, const char *dir, MgrVbox *out, char *err, size_t errn)
{
    static VboxCtx cx;   /* large; the manager is single-threaded here */
    static VboxAttr attrs[VBOX_MAX_ATTRS];
    VboxCtx *c = &cx;
    memset(c, 0, sizeof *c);
    memset(out, 0, sizeof *out);
    out->cpus = 1;
    c->out = out;
    c->dir = dir;
    c->cur_adapter = -1;
    if (n > VBOX_MAX_FILE) { snprintf(err, errn, "larger than %u MB", VBOX_MAX_FILE >> 20); return 0; }
    const char *p = buf, *end = buf + n;
    if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3;
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) break;
        p = lt + 1;
        if (p < end && *p == '?') {
            const char *q = p;
            while (q + 1 < end && !(q[0] == '?' && q[1] == '>')) q++;
            if (q + 1 >= end) { snprintf(err, errn, "unterminated <?"); return 0; }
            p = q + 2; continue;
        }
        if (end - p >= 3 && !memcmp(p, "!--", 3)) {
            const char *q = p + 3;
            while (q + 2 < end && memcmp(q, "-->", 3)) q++;
            if (q + 2 >= end) { snprintf(err, errn, "unterminated comment"); return 0; }
            p = q + 3; continue;
        }
        if (end - p >= 8 && !memcmp(p, "![CDATA[", 8)) {
            const char *q = p + 8;
            while (q + 2 < end && memcmp(q, "]]>", 3)) q++;
            if (q + 2 >= end) { snprintf(err, errn, "unterminated CDATA"); return 0; }
            p = q + 3; continue;
        }
        if (p < end && *p == '!') { snprintf(err, errn, "DOCTYPE and entity declarations are not accepted"); return 0; }
        int closing = p < end && *p == '/';
        if (closing) p++;
        char el[32]; size_t k = 0;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == ':' || *p == '-' || *p == '.')) {
            if (k + 1 >= sizeof el) { snprintf(err, errn, "element name too long"); return 0; }
            el[k++] = *p++;
        }
        el[k] = 0;
        if (!k) { snprintf(err, errn, "not XML: '<' without a name"); return 0; }
        if (closing) {
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end || *p != '>') { snprintf(err, errn, "bad end tag </%s", el); return 0; }
            p++;
            if (!c->depth || strcmp(c->stack[c->depth - 1], el)) { snprintf(err, errn, "</%s> does not match", el); return 0; }
            c->depth--;
            if (!strcmp(el, "AttachedDevice")) c->cur_attach[0] = 0;
            if (!strcmp(el, "StorageController")) c->cur_bus[0] = 0;
            if (!strcmp(el, "Adapter")) c->cur_adapter = -1;
            continue;
        }
        int na = 0, selfclose = 0;
        for (;;) {
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end) { snprintf(err, errn, "unterminated <%s", el); return 0; }
            if (*p == '>') { p++; break; }
            if (*p == '/' && p + 1 < end && p[1] == '>') { p += 2; selfclose = 1; break; }
            char an[32]; size_t al = 0;
            while (p < end && (isalnum((unsigned char)*p) || *p == '_' || *p == ':' || *p == '-' || *p == '.')) {
                if (al + 1 >= sizeof an) { snprintf(err, errn, "attribute name too long in <%s>", el); return 0; }
                an[al++] = *p++;
            }
            an[al] = 0;
            while (p < end && isspace((unsigned char)*p)) p++;
            if (!al || p >= end || *p != '=') { snprintf(err, errn, "bad attribute in <%s>", el); return 0; }
            p++;
            while (p < end && isspace((unsigned char)*p)) p++;
            if (p >= end || (*p != '"' && *p != '\'')) { snprintf(err, errn, "unquoted attribute in <%s>", el); return 0; }
            char qc = *p++;
            const char *vs = p, *ve = memchr(p, qc, (size_t)(end - p));
            if (!ve) { snprintf(err, errn, "unterminated attribute in <%s>", el); return 0; }
            if (ve - vs > VBOX_MAX_ATTR || memchr(vs, '<', (size_t)(ve - vs))) { snprintf(err, errn, "attribute %s of <%s> too long or holds '<'", an, el); return 0; }
            if (na >= VBOX_MAX_ATTRS) { snprintf(err, errn, "too many attributes in <%s>", el); return 0; }
            memcpy(attrs[na].name, an, al + 1);
            if (!vbox_unescape(vs, ve, attrs[na].val, sizeof attrs[na].val)) { snprintf(err, errn, "attribute %s of <%s>: bad character or entity", an, el); return 0; }
            na++;
            p = ve + 1;
        }
        c->last_medium = -1;
        if (!vbox_element(c, el, attrs, na, err, errn)) return 0;
        if (!selfclose) {
            if (c->depth >= VBOX_MAX_DEPTH) { snprintf(err, errn, "nested too deeply"); return 0; }
            memcpy(c->stack[c->depth], el, k + 1);
            c->medium_stack[c->depth] = !strcmp(el, "HardDisk") ? c->last_medium : -1;
            c->depth++;
        }
    }
    if (c->depth) { snprintf(err, errn, "<%s> is not closed", c->stack[c->depth - 1]); return 0; }
    if (!c->machines) { snprintf(err, errn, "not a VirtualBox machine file (no <Machine>)"); return 0; }
    /* the first hard disk attached, the first DVD with an image */
    if (c->nhd) {
        int found = 0;
        for (int i = 0; i < c->nmedia; i++) {
            VboxMedium *m = &c->media[i];
            if (m->dvd || !vbox_uuid_eq(m->uuid, c->attached_hd[0])) continue;
            found = 1;
            if (m->diff || m->children) out->use_vbox = 1;   /* snapshots: vslop follows the chain */
            else snprintf(out->hda, sizeof out->hda, "%s", m->loc);
            if (m->outside && out->use_vbox)   /* vslop itself refuses it from the .vbox (disk_vdi.c, AUD-03) */
                snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn),
                         "The VM's current disk %.300s is outside its folder: vslop will not start it from the .vbox file. ", m->loc);
            else if (m->outside) { out->hda_outside = 1; out->noutside++; vbox_warn_outside(out, "The boot disk", m->loc); }
            break;
        }
        if (!found) out->use_vbox = 1;   /* in VirtualBox's global registry (linked clones, older VMs): vslop reads it */
        if (out->use_vbox)
            snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn),
                     "The disk has snapshots or is registered in VirtualBox's own list: the VM uses its .vbox file, and vslop "
                     "runs its current state, writing only into the newest snapshot file. ");
        snprintf(out->hd_bus, sizeof out->hd_bus, "%.7s", c->hd_bus[0]);
        /* the other disks: in place too, unless they have snapshots (only the first follows its chain) */
        for (int j = 1; j < c->nhd; j++) {
            int found = 0;
            for (int i = 0; i < c->nmedia; i++) {
                VboxMedium *m = &c->media[i];
                if (m->dvd || !vbox_uuid_eq(m->uuid, c->attached_hd[j])) continue;
                found = 1;
                if (m->diff || m->children)
                    snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn), "Disk %d has snapshots: not imported (only the first disk can follow a snapshot chain). ", j + 1);
                else if (out->ndisk >= MGR_DISKS)
                    snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn), "Disk %d not imported (at most %d more disks). ", j + 1, MGR_DISKS);
                else {
                    if (m->outside) { out->disk_outside[out->ndisk] = 1; out->noutside++; vbox_warn_outside(out, "The disk", m->loc); }
                    MgrDisk *d = &out->disk[out->ndisk++];
                    memset(d, 0, sizeof *d);
                    snprintf(d->file, sizeof d->file, "%.*s", (int)sizeof d->file - 1, m->loc);
                    snprintf(d->bus, sizeof d->bus, "%.7s", c->hd_bus[j][0] ? c->hd_bus[j] : "ahci");
                }
                break;
            }
            if (!found) snprintf(out->warn + strlen(out->warn), sizeof out->warn - strlen(out->warn), "Disk %d is in VirtualBox's global list: not imported. ", j + 1);
        }
    }
    for (int j = 0; j < c->ndvd; j++)
        for (int i = 0; i < c->nmedia; i++) {
            if (!c->media[i].dvd || !vbox_uuid_eq(c->media[i].uuid, c->attached_dvd[j])) continue;
            if (!out->cdrom[0]) { snprintf(out->cdrom, sizeof out->cdrom, "%s", c->media[i].loc); out->cdrom_outside = c->media[i].outside; }
            else if (out->ndisk < MGR_DISKS) {
                out->disk_outside[out->ndisk] = c->media[i].outside;   /* a CD: read only, shown, not asked */
                MgrDisk *d = &out->disk[out->ndisk++];
                memset(d, 0, sizeof *d);
                snprintf(d->file, sizeof d->file, "%.*s", (int)sizeof d->file - 1, c->media[i].loc);
                snprintf(d->bus, sizeof d->bus, "%s", !strcmp(c->dvd_bus[j], "ide") ? "ide" : "ahci");
                d->cdrom = 1;
            }
            break;
        }
    return 1;
}

/* An imported VirtualBox machine as a VM: its disks in place. */
static void mgr_vbox_to_vm(const MgrVbox *b, const char *ovmf, MgrVm *vm)
{
    memset(vm, 0, sizeof *vm);
    snprintf(vm->name, sizeof vm->name, "%s", b->name);
    snprintf(vm->os, sizeof vm->os, "%s", b->tpm ? "windows11" : b->efi ? "linux" : "other");
    vm->ram_mb = b->ram_mb;
    vm->cpus = b->cpus;
    if (b->efi) snprintf(vm->bios, sizeof vm->bios, "%s", ovmf ? ovmf : "");
    snprintf(vm->hda, sizeof vm->hda, "%s", b->hda);
    snprintf(vm->cdrom, sizeof vm->cdrom, "%s", b->cdrom);
    for (int i = 0; i < b->nic && i <= MGR_NICS; i++) {
        char *n = i ? vm->nic[vm->nnic++] : vm->net;
        snprintf(n, MGR_NET, "user%s%s", strcmp(b->nic_model[i], "e1000e") ? "" : ",model=e1000e", "");
    }
    for (int i = 0; i < b->ndisk; i++) vm->disk[vm->ndisk++] = b->disk[i];
    for (int i = 0; i < b->nshare && vm->nshare < MGR_SHARES; i++)
        if (!mgr_share_format(&b->share[i], vm->share[vm->nshare], MGR_PATH)) vm->share[vm->nshare][0] = 0; else vm->nshare++;
    /* the first disk's controller, when it is not vslop's default (AHCI with UEFI, else IDE) */
    if (b->hd_bus[0] && strcmp(b->hd_bus, b->efi ? "ahci" : "ide")) mgr_other_set(vm, "hd-bus", b->hd_bus);
    if (b->audio) mgr_other_flag(vm, "audio", 1);
    vm->usb = b->usb;
    for (int i = 0; i < b->nusb_dev && vm->nusb < MGR_USB; i++) vm->usbd[vm->nusb++] = b->usb_dev[i];
    if (b->tpm) snprintf(vm->tpm, sizeof vm->tpm, "tpm.state");
    if (b->tpm) mgr_other_set(vm, "rtc", "local");   /* Windows: the hardware clock in local time */
    snprintf(vm->note, sizeof vm->note,
             "# Imported from VirtualBox. Its disk is used in place: never run this VM\n"
             "# in VirtualBox and in vslop at the same time.\n");
}

/* The guest's addresses from the control port's "agent ip" answer (the
 * text after "OK": "ip NAME MAC ADDR/P ...; NAME - ADDR/P"), for the
 * details pane and `vslop show`: the addresses without their prefix,
 * IPv4 first, IPv6 link-local (fe80::/10) left out, ", " between them.
 * The answer carries the guest's text: only tokens of hex digits, '.' and
 * ':' with a "/prefix" are taken, so nothing else reaches the screen.
 * Returns how many; out "" for none. */
static int mgr_agent_ips(const char *reply, char *out, size_t outn)
{
    int count = 0;
    if (!outn) return 0;
    out[0] = 0;
    if (strncmp(reply, "ip ", 3)) return 0;
    for (int pass = 4; pass <= 6; pass += 2) {
        const char *p = reply + 3;
        while (*p) {
            /* one interface: NAME MAC ADDR... up to "; " */
            const char *e = strstr(p, "; ");
            size_t il = e ? (size_t)(e - p) : strlen(p);
            int word = 0;
            for (size_t i = 0; i < il;) {
                while (i < il && p[i] == ' ') i++;
                size_t st = i;
                while (i < il && p[i] != ' ') i++;
                size_t wl = i - st;
                if (!wl || word++ < 2) continue;       /* the name and the MAC */
                const char *w = p + st;
                size_t al = 0, ok = 1, colons = 0, dots = 0;
                while (al < wl && w[al] != '/') {
                    char ch = w[al];
                    if (ch == ':') colons++; else if (ch == '.') dots++;
                    else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))) ok = 0;
                    al++;
                }
                size_t pl = wl - al - 1;                 /* the prefix: 1-3 digits */
                for (size_t k = al + 1; k < wl; k++) if (w[k] < '0' || w[k] > '9') ok = 0;
                if (!ok || al == wl || al == 0 || al > 45 || pl < 1 || pl > 3) continue;
                int fam = colons ? 6 : dots == 3 ? 4 : 0;
                if (fam != pass) continue;
                if (fam == 6 && al >= 4 && (w[0] == 'f' || w[0] == 'F') && (w[1] == 'e' || w[1] == 'E') &&
                    strchr("89abAB", w[2])) continue;   /* fe80::/10 */
                size_t o = strlen(out);
                if (o + (o ? 2 : 0) + al + 1 > outn) return count;
                if (o) { memcpy(out + o, ", ", 2); o += 2; }
                memcpy(out + o, w, al);
                out[o + al] = 0;
                count++;
            }
            if (!e) break;
            p = e + 2;
        }
    }
    return count;
}

/* The control port's `agent` text (vslop's own words): its "guest
 * clock: not set: REASON" line, as "not set: REASON" for the details
 * pane; out "" when the clock was set or never tried. Printable ASCII
 * only, cut to OUTN. Returns 1 when there is one. */
static int mgr_agent_clock(const char *status, char *out, size_t outn)
{
    static const char key[] = "guest clock: ";
    if (!outn) return 0;
    out[0] = 0;
    for (const char *p = status; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (strncmp(p, key, sizeof key - 1) || strncmp(p + sizeof key - 1, "not set", 7)) continue;
        size_t o = 0;
        for (const char *q = p + sizeof key - 1; *q && *q != '\n' && o + 1 < outn; q++)
            if (*q >= 0x20 && *q < 0x7F) out[o++] = *q;
        out[o] = 0;
        return 1;
    }
    return 0;
}

/* The guest agent's state from `agent`'s first line (ctl/agent.c
 * agent_status()), for the details pane: 1 with a short text in out, 0 =
 * no status (an older vslop, no answer). Only fixed phrases are looked
 * for; nothing from the line is copied. */
#define MGR_AGENT_MISSING "not connected - update the guest tools: in the guest, run install.cmd (Windows) or " \
    "install.sh (Linux) from the guest tools disc"
static int mgr_agent_state(const char *status, char *out, size_t outn)
{
    if (!outn) return 0;
    out[0] = 0;
    if (!status) return 0;
    if (!strncmp(status, "agent off", 9)) snprintf(out, outn, "off (-agent off)");
    else if (!strncmp(status, "guest agent connected:", 22))
        snprintf(out, outn, "%s", strstr(status, "update the guest tools") ? "connected (an older agent: update the guest tools)" : "connected");
    else if (!strncmp(status, "guest agent not connected", 25)) snprintf(out, outn, "%s", MGR_AGENT_MISSING);
    else return 0;
    return 1;
}

#endif /* MANAGER_CORE_H */
