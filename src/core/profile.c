/* SPDX-License-Identifier: GPL-3.0-or-later */
/* profile.c - see profile.h. */
#include "core/profile.h"
#include "net/net_user.h"
#include "core/kbd_layout.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "dev/dev_e1000e.h"
#include "dev/dev_virtio_gpu.h"
#include "dev/dev_virtio_input.h"
#include "dev/dev_virtio_rng.h"
#include "net/net_nohost.h"
#include "ctl/agent.h"

/* PROFILE_DEFAULT=1: a test build that runs with -profile secure unless
 * told -profile default (for hosts whose instance manager does not know
 * the option yet) */
#ifndef PROFILE_DEFAULT
#define PROFILE_DEFAULT 0
#endif
int g_profile_secure = PROFILE_DEFAULT;

/* The hard disk (-hda) goes on virtio-blk (-hd-bus virtio, set in
 * profile_finish()); any other -hd-bus is refused. */
#define PROFILE_HD_VIRTIO 1

int profile_option(int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (a[0] == '-' && a[1] == '-') a++;
    if (!strcmp(a, "-virtio-input")) { g_vinput = 1; return 1; }
    if (!strcmp(a, "-profile") && *i + 1 < argc) {
        const char *p = argv[++*i];
        if (!strcmp(p, "secure")) g_profile_secure = 1;
        else if (!strcmp(p, "default") || !strcmp(p, "none")) g_profile_secure = 0;
        else die("-profile: secure (or default)");
        return 1;
    }
    return 0;
}

/* Options with one value (so a value is never read as an option). */
static int takes_value(const char *a)
{
    static const char *const one[] = {
        "-m", "-kernel", "-bios", "-bios-vars", "-bios-vars-from", "-initrd", "-append", "-hda", "-vbox-snapshot",
        "-fda", "-cdrom", "-boot", "-keys", "-expect", "-waitfor", "-failon", "-timeout", "-settle", "-screenshot",
        "-display", "-close", "-menu", "-host-key", "-kbd", "-vga", "-uuid", "-rtc", "-tpm", "-snapdir", "-share", "-control", "-serial",
        "-smp", "-accel", "-attach", "-attach-owner", "-service", "-service-timeout", "-net", "-werror",
        "-disk-reserve", "-agent-dir", "-agent-clip", "-agent-files", "-profile", "-compact", "-hd-bus", "-on-crash",
        "-drive", "-nic", "-vnc", "-mem-max", "-mem-now", "-record", "-capture-dir", "-usbdev",
    };
    for (size_t k = 0; k < sizeof one / sizeof one[0]; k++)
        if (!strcmp(a, one[k])) return 1;
    return 0;
}
/* [ADDR:]PORT on a loopback address (no ADDR: 127.0.0.1). */
static int loopback_addr(const char *s)
{
    const char *c = strrchr(s, ':');
    return !c || (c - s >= 4 && !strncmp(s, "127.", 4));
}
/* ",word," inside ",list," */
static int has_word(const char *list, const char *w)
{
    size_t n = strlen(w);
    for (const char *p = list; *p; ) {
        size_t k = strcspn(p, ",");
        if (k == n && !strncmp(p, w, n)) return 1;
        p += k;
        if (*p) p++;
    }
    return 0;
}

#define REFUSE(...) do { snprintf(err, errn, "-profile secure: " __VA_ARGS__); return 0; } while (0)
int profile_check(int argc, char **argv, char *err, size_t errn)
{
    int bios = 0;
    if (!g_profile_secure) return 1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == '-') a++;
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "-bios")) bios = 1;
        else if (!strcmp(a, "-usb")) REFUSE("-usb: no USB controller (the keyboard and tablet are virtio-input)");
        else if (!strcmp(a, "-usbdev")) REFUSE("-usbdev %s: no USB controller, so no host USB devices (docs/USB_PASSTHROUGH.md)", v);
        else if (!strcmp(a, "-ide")) REFUSE("-ide: no IDE controller (CD-ROMs are on AHCI)");
        else if (!strcmp(a, "-fda")) REFUSE("-fda: no floppy (the profile boots UEFI firmware)");
        else if (!strcmp(a, "-nested") && strcmp(v, "off"))   /* -nested off: harmless, it is off anyway */
            REFUSE("-nested: nested virtualization is not part of the profile");
        else if (!strcmp(a, "-noapic")) REFUSE("-noapic: virtio devices need the APIC's interrupts");
        else if (!strcmp(a, "-gpu3d") && !(i + 1 < argc && !strcmp(v, "off")))
            REFUSE("-gpu3d: 3D runs the guest's command stream through the host's GPU driver, and the "
                   "sandbox cannot hold that driver (SECURITY.md \"3D GPU\")");
        else if (!strcmp(a, "-audio") && !(i + 1 < argc && !strcmp(v, "off")))
            REFUSE("-audio: the HD Audio controller is an emulated DMA device, not paravirtual");
#ifndef PROFILE_HD_VIRTIO
        else if (!strcmp(a, "-hda") || !strcmp(a, "-vbox-snapshot"))
            REFUSE("%s: the hard disk goes on virtio-blk, which this build does not have yet (boot from -cdrom or -kernel)", a);
#else
        else if (!strcmp(a, "-hd-bus") && strcmp(v, "virtio"))
            REFUSE("-hd-bus %s: the hard disk is on virtio-blk (-hd-bus virtio)", v);
#endif
        else if (!strcmp(a, "-drive") && (strstr(v, "bus=ide") || (!strstr(v, "media=cdrom") && strstr(v, "bus=ahci"))))
            REFUSE("-drive %s: disks are on virtio-blk, CD-ROMs on AHCI", v);
        else if (!strcmp(a, "-vga") && strcmp(v, "virtio")) REFUSE("-vga %s: the display is virtio-gpu (-vga virtio)", v);
        else if ((!strcmp(a, "-net") || !strcmp(a, "-nic")) && strcmp(v, "none")) {
            const char *o = strchr(v, ',');
            if (o && has_word(o + 1, "host")) REFUSE("-net %s: no host access from the guest (leave out ,host)", v);
            if (o && has_word(o + 1, "model=e1000e")) REFUSE("-net %s: the network card is virtio-net (leave out model=e1000e)", v);
        }
        else if (!strcmp(a, "-control")) {
            char addr[64];
            snprintf(addr, sizeof addr, "%.*s", (int)strcspn(v, ","), v);
            if (!loopback_addr(addr)) REFUSE("-control %s: listens on 127.0.0.1 only", addr);
        }
        else if (!strcmp(a, "-vnc")) {
            char addr[64];
            snprintf(addr, sizeof addr, "%.*s", (int)strcspn(v, ","), v);
            if (!loopback_addr(addr)) REFUSE("-vnc %s: listens on 127.0.0.1 only", addr);
        }
        else if (!strcmp(a, "-serial") && !loopback_addr(!strncmp(v, "tcp:", 4) ? v + 4 : v))
            REFUSE("-serial %s: listens on 127.0.0.1 only", v);
        else if (!strcmp(a, "-share")) {
            size_t n = strlen(v);
            if (n < 3 || strcmp(v + n - 3, ",ro")) REFUSE("-share %s: read-only shares only (add ,ro)", v);
        }
        if (!strcmp(a, "-guest-tools")) { if (i + 1 < argc && argv[i + 1][0] != '-') i++; }
        else if (!strcmp(a, "-create")) i += 2;
        else if (takes_value(a)) i++;
    }
    if (!bios) REFUSE("needs -bios (UEFI firmware, e.g. OVMF.fd)");
    return 1;
}

void profile_finish(int argc, char **argv)
{
    char err[300];
    if (!g_profile_secure) return;
    if (!profile_check(argc, argv, err, sizeof err)) die("%s", err);
    int cd = 0, ctl = 0, ser = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == '-') a++;
        if (!strcmp(a, "-cdrom") || (!strcmp(a, "-guest-tools") && !(i + 1 < argc && !strcmp(argv[i + 1], "off")))) cd = 1;
        if (!strcmp(a, "-drive") && i + 1 < argc && strstr(argv[i + 1], "media=cdrom")) cd = 1;
        if (!strcmp(a, "-control")) ctl = 1;
        if (!strcmp(a, "-serial")) ser = 1;
        if (!strcmp(a, "-guest-tools")) { if (i + 1 < argc && argv[i + 1][0] != '-') i++; }
        else if (!strcmp(a, "-create")) i += 2;
        else if (takes_value(a)) i++;
    }
    g_vga_virtio = 1;
    g_vinput = 1;
    g_usb = 0;
    g_ide = 0;
    g_ahci = cd;                   /* AHCI for the CD-ROMs only; none without one */
    g_hd_bus = HD_BUS_VIRTIO;      /* -hda on virtio-blk */
    /* internet only and no host, unless the owner asked for less already (hostonly, isolated) */
    if (g_net) { g_net_virtio = 1; g_net_nohost = 1; if (!g_net_restrict) g_net_restrict = NET_RESTRICT_INTERNET; }
    for (int k = 1; k <= net_nextra && k < NET_CARDS; k++) {
        net_cards[k].virtio = 1; net_cards[k].nohost = 1;
        if (!net_cards[k].restrict_) net_cards[k].restrict_ = NET_RESTRICT_INTERNET;
    }
    /* virtio-rng stays as -rng says (on by default): it is paravirtual, it
     * reads nothing from the guest's buffers and is rate-limited, and a
     * guest that is not trusted is better off with a good entropy pool
     * (its own keys) than without one. -rng off removes it here too. */
    int files_off = agent_profile_secure();
    fprintf(stderr, "vslop: -profile secure: virtio-gpu, virtio-input%s%s%s; not on the bus: IDE, e1000e, xHCI/USB, std-VGA alone%s\n",
            g_rng ? ", virtio-rng" : "",
            g_net ? ", virtio-net (internet only: no host, no private or link-local addresses; a LAN with public addresses is not told apart)" : " (no network: -net user to add one)",
            cd ? ", AHCI for the CD-ROMs" : "", cd ? "" : ", AHCI");
    if (files_off) fprintf(stderr, "vslop: -profile secure: guest agent without file transfer (-agent-files both to allow it)\n");
    if (ctl || ser) fprintf(stderr, "vslop: -profile secure: warning: %s%s%s listen%s on 127.0.0.1 (any local program can connect)\n",
                            ctl ? "-control" : "", ctl && ser ? " and " : "", ser ? "-serial tcp:" : "", ctl && ser ? "" : "s");
}
