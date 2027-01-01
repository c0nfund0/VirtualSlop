/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hcs_doc.c - see hcs_doc.h. */
#include "core/hcs_doc.h"
#include "core/engine.h"
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------ options */
enum { HO_USE, HO_IGNORE, HO_REFUSE };
typedef struct {
    const char *name;
    int what;
    const char *why;                /* HO_REFUSE: the reason; HO_IGNORE: NULL */
} HcsOpt;

/* Every option vslop.exe knows (core/options.c, ctl/ctl_options.c and
 * vslop.c's own). Left out: what Hyper-V's own machine replaces (firmware,
 * controllers, the CPU features, the input devices) or what the first
 * increment does not offer yet (network, TPM, CD drives: a note, so a
 * vm.cfg written for vslop's engine still starts). Refused: what the
 * owner asked for by hand and would silently lose (shared folders, USB
 * devices, another boot path, the serial and VNC ports). */
static const HcsOpt hcs_opts[] = {
    { "-m", HO_USE, NULL }, { "-smp", HO_USE, NULL }, { "-hda", HO_USE, NULL }, { "-drive", HO_USE, NULL },
    { "-engine", HO_USE, NULL }, { "-gpu", HO_USE, NULL }, { "-control", HO_USE, NULL },
    { "-display", HO_USE, NULL }, { "-guest-os", HO_USE, NULL }, { "-secure-boot", HO_USE, NULL }, { "-guest-state", HO_USE, NULL },
    /* the guest agent, on its Hyper-V socket (host/agent_hvsock_win.c) */
    { "-agent", HO_USE, NULL }, { "-noagent", HO_USE, NULL }, { "-agent-dir", HO_USE, NULL },
    { "-agent-clip", HO_USE, NULL }, { "-agent-files", HO_USE, NULL },
    /* Hyper-V's machine has its own of these, or the first increment none */
    { "-net", HO_USE, NULL }, { "-nic", HO_USE, NULL }, { "-hcs-mac", HO_USE, NULL },   /* hcs_net_plan() */
    { "-tpm", HO_USE, NULL },
    { "-tpm-protect", HO_IGNORE, NULL }, { "-bios", HO_IGNORE, NULL }, { "-bios-vars", HO_IGNORE, NULL },
    { "-bios-vars-from", HO_IGNORE, NULL }, { "-cdrom", HO_USE, NULL }, { "-guest-tools", HO_USE, NULL },   /* read-only ISOs on SCSI */
    { "-boot", HO_IGNORE, NULL }, { "-nofast", HO_IGNORE, NULL }, { "-noapic", HO_IGNORE, NULL },
    { "-x2apic", HO_IGNORE, NULL }, { "-nested", HO_IGNORE, NULL }, { "-hyperv", HO_IGNORE, NULL },
    { "-priority", HO_IGNORE, NULL }, { "-cpu-limit", HO_IGNORE, NULL }, { "-max-cpus", HO_IGNORE, NULL }, { "-mem-pages", HO_IGNORE, NULL },
    { "-mem-max", HO_IGNORE, NULL }, { "-mem-now", HO_IGNORE, NULL },   /* hcs_doc_memory(): not yet */
    { "-ahci", HO_IGNORE, NULL }, { "-ide", HO_IGNORE, NULL }, { "-hd-bus", HO_IGNORE, NULL },
    { "-usb", HO_IGNORE, NULL }, { "-kbd", HO_IGNORE, NULL }, { "-rtc", HO_IGNORE, NULL },
    { "-vga", HO_IGNORE, NULL }, { "-uuid", HO_IGNORE, NULL }, { "-rng", HO_IGNORE, NULL },
    { "-snapdir", HO_IGNORE, NULL }, { "-cd-drive", HO_IGNORE, NULL },   /* no discs go in while it runs (ECAP_CDROM) */
    { "-capture-dir", HO_IGNORE, NULL }, { "-on-crash", HO_IGNORE, NULL }, { "-werror", HO_IGNORE, NULL },
    { "-disk-reserve", HO_IGNORE, NULL }, { "-profile", HO_IGNORE, NULL }, { "-accel", HO_IGNORE, NULL },
    { "-close", HO_IGNORE, NULL }, { "-menu", HO_IGNORE, NULL }, { "-host-key", HO_IGNORE, NULL },
    { "-gditext", HO_IGNORE, NULL }, { "-attach", HO_IGNORE, NULL }, { "-attach-owner", HO_IGNORE, NULL },
    /* asked for by hand, and lost without a word if left out */
    { "-share", HO_REFUSE, "shared folders are vslop's own device" },
    { "-usbdev", HO_REFUSE, "host USB devices are vslop's own USB controller" },
    { "-audio", HO_USE, NULL }, { "-mic", HO_USE, NULL },   /* a Windows guest's, through the guest tools (host/hcs_audio_win.c) */
    { "-monitors", HO_REFUSE, "the guest has one monitor in this mode" },
    { "-gpu3d", HO_REFUSE, "-gpu3d is vslop's virtio-gpu; the GPU partition is -gpu partition" },
    { "-virtio-input", HO_REFUSE, "virtio input is vslop's own device" },
    { "-virtio-blk-empty", HO_REFUSE, "virtio-blk is vslop's own device" },
    { "-kernel", HO_REFUSE, "this mode boots Windows from its disk" },
    { "-initrd", HO_REFUSE, "this mode boots Windows from its disk" },
    { "-append", HO_REFUSE, "this mode boots Windows from its disk" },
    { "-fda", HO_REFUSE, "Hyper-V's machine has no floppy drive" },
    { "-vbox-snapshot", HO_REFUSE, "snapshots are not this mode's yet" },
    { "-serial", HO_REFUSE, "COM1 is vslop's own device" },
    { "-vnc", HO_REFUSE, "the VNC server shows vslop's own display" },
    { "-record", HO_REFUSE, "recording takes vslop's own display" },
    { "-service", HO_REFUSE, "running as a service is a later step" },
    { "-service-timeout", HO_REFUSE, "running as a service is a later step" },
};

static const HcsOpt *hcs_opt_find(const char *a)
{
    if (a[0] == '-' && a[1] == '-') a++;        /* "--opt" is "-opt" */
    for (size_t i = 0; i < sizeof hcs_opts / sizeof hcs_opts[0]; i++)
        if (!strcmp(hcs_opts[i].name, a)) return &hcs_opts[i];
    return NULL;
}

static void hcs_note_add(char *notes, size_t n, const char *name)
{
    if (!n) return;
    size_t at = strlen(notes), l = strlen(name);
    for (const char *p = notes; (p = strstr(p, name)) != NULL; p += l)   /* each name once, whole words */
        if ((p == notes || p[-1] == ' ') && (p[l] == 0 || p[l] == ' ')) return;
    snprintf(notes + at, n - at, "%s%s", at ? " " : "", name);   /* truncated when full: notes only */
}

/* "-drive FILE,...": a CD (media=cdrom among its options)? */
static int hcs_drive_is_cd(const char *v)
{
    const char *c = strchr(v, ',');
    while (c) {
        if (!strncmp(c + 1, "media=cdrom", 11) && (c[12] == 0 || c[12] == ',')) return 1;
        c = strchr(c + 1, ',');
    }
    return 0;
}

/* was option a given on the command line itself (hand_argv), not only by
 * -config's vm.cfg? */
static int hcs_by_hand(const char *a, int hand_argc, char **hand_argv)
{
    if (!hand_argv) return 1;
    if (a[0] == '-' && a[1] == '-') a++;
    for (int i = 1; i < hand_argc; i++) {
        const char *h = hand_argv[i];
        if (h[0] == '-' && h[1] == '-') h++;
        if (!strcmp(h, a)) return 1;
    }
    return 0;
}

int hcs_args_check(int argc, char **argv, char *err, size_t errn, char *notes, size_t notesn)
{
    return hcs_args_check_src(argc, argv, 0, NULL, err, errn, notes, notesn, NULL, 0);
}

int hcs_args_check_src(int argc, char **argv, int hand_argc, char **hand_argv, char *err, size_t errn, char *notes, size_t notesn,
                       char *ignored, size_t ignoredn)
{
    int disks = 0;
    if (notesn) notes[0] = 0;
    if (ignoredn) ignored[0] = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') continue;              /* a value (paths and numbers do not start with '-') */
        const HcsOpt *o = hcs_opt_find(a);
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        int hand = hcs_by_hand(a, hand_argc, hand_argv);
        if (!o) {
            if (!hand && ignoredn) { hcs_note_add(ignored, ignoredn, a); continue; }   /* vm.cfg's, for the native engine */
            snprintf(err, errn, "%s is not supported with -engine hcs (docs/HCS_ENGINE.md lists what is): remove it", a);
            return 0;
        }
        if (o->what == HO_REFUSE) {
            if (!strcmp(o->name, "-gpu3d") && !strcmp(v, "off")) continue;   /* -gpu3d off: nothing asked */
            if (!strcmp(o->name, "-virtio-input") && !strcmp(v, "off")) continue;
            /* a native-engine setting in vm.cfg (one VM for both engines): kept there, a note here */
            if (!hand && ignoredn) { hcs_note_add(ignored, ignoredn, o->name); continue; }
            snprintf(err, errn, "%s cannot be used with -engine hcs (%s): remove it", a, o->why);
            return 0;
        }
        if (o->what == HO_IGNORE) {
            hcs_note_add(notes, notesn, o->name);
            continue;
        }
        if (!strcmp(o->name, "-hda")) disks++;
        else if (!strcmp(o->name, "-drive")) {
            if (hcs_drive_is_cd(v)) hcs_note_add(notes, notesn, "-drive(CD)");
            else disks++;
        }
    }
    if (disks != 1) {
        snprintf(err, errn, "-engine hcs needs exactly one hard disk (hda or one disk line), not %d", disks);
        return 0;
    }
    return 1;
}

/* --------------------------------------------------------------- disk */
static int hcs_ext_is(const char *ext, const char *want)   /* case-blind, ASCII */
{
    for (; *ext && *want; ext++, want++) {
        char c = *ext;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *want) return 0;
    }
    return !*ext && !*want;
}

int hcs_disk_plan(const char *disk, const char *folder, char *out, size_t outn, char *err, size_t errn)
{
    if (!disk || !*disk) { snprintf(err, errn, "no disk"); return 0; }
    size_t len = strlen(disk), b = len;
    while (b && disk[b - 1] != '/' && disk[b - 1] != '\\' && !(b == 2 && disk[1] == ':')) b--;
    const char *base = disk + b;
    const char *dot = strrchr(base, '.');
    const char *ext = dot ? dot + 1 : "";
    if (hcs_ext_is(ext, "vhd") || hcs_ext_is(ext, "vhdx")) {
        if (len >= outn) { snprintf(err, errn, "the disk's path is too long"); return 0; }
        memcpy(out, disk, len + 1);
        return HCS_DISK_USE;
    }
    if (hcs_ext_is(ext, "vbox")) {
        snprintf(err, errn, "%s is a VirtualBox machine file: -engine hcs needs the disk image itself "
                 "(and no snapshots); import the VM first (vslop import, or the manager)", base);
        return 0;
    }
    size_t stem = dot && dot > base ? (size_t)(dot - base) : strlen(base);
    if (!stem) { snprintf(err, errn, "the disk's file name is empty"); return 0; }
    const char *dir = folder ? folder : disk;
    size_t dl = folder ? strlen(folder) : b;     /* the image's folder: its path up to the name */
    int sep = dl && dir[dl - 1] != '/' && dir[dl - 1] != '\\';
    char sepc = '\\';
    for (size_t i = 0; i < dl; i++) if (dir[i] == '/') { sepc = '/'; break; }
    int n = snprintf(out, outn, "%.*s%s%.*s.vhd", (int)dl, dir, sep ? (sepc == '/' ? "/" : "\\") : "", (int)stem, base);
    if (n < 0 || (size_t)n >= outn) { snprintf(err, errn, "the VHD's path is too long"); return 0; }
    return HCS_DISK_CONVERT;
}

static uint32_t hcs_le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int hcs_disk_header_ok(const uint8_t *p, size_t n, char *err, size_t errn)
{
    /* VDI: signature BEDA107Fh at 40h, the image type at 4Ch (disk/disk_vdi.h) */
    if (n >= 0x50 && hcs_le32(p + 0x40) == 0xBEDA107Fu && hcs_le32(p + 0x4C) == 4) {
        snprintf(err, errn, "the disk is a differencing VDI (a VirtualBox snapshot or a linked clone): "
                 "-engine hcs takes a disk without snapshots yet");
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------- documents */
static int hcs_sid_ok(const char *s)            /* S-1-<digits>(-<digits>)*, short */
{
    if (!s || strncmp(s, "S-1-", 4) || strlen(s) > 184) return 0;
    int digits = 0;
    for (const char *p = s + 4; *p; p++) {
        if (*p >= '0' && *p <= '9') digits++;
        else if (*p == '-' && digits) digits = 0;
        else return 0;
    }
    return digits > 0;
}

static int hcs_pipe_ok(const char *s)           /* \\.\pipe\NAME, NAME printable ASCII without '\' */
{
    static const char pre[] = "\\\\.\\pipe\\";
    size_t pl = sizeof pre - 1;
    if (!s || strncmp(s, pre, pl) || !s[pl] || strlen(s) > 200) return 0;
    for (const char *p = s + pl; *p; p++)
        if (*p <= 0x20 || *p >= 0x7f || *p == '\\' || *p == '/' || *p == '"') return 0;
    return 1;
}

int hcs_view_pipe_name(const char *id, char *out, size_t outn)
{
    int n = snprintf(out, outn, "\\\\.\\pipe\\vslop-hcs-%s.BasicSession", id ? id : "");
    return id && *id && n > 0 && (size_t)n < outn && hcs_pipe_ok(out);
}

static int hcs_state_path(const char *vhd, const char *ext, char *out, size_t outn)
{
    if (!vhd || !*vhd) return 0;
    size_t len = strlen(vhd), b = len;
    while (b && vhd[b - 1] != '/' && vhd[b - 1] != '\\' && vhd[b - 1] != ':') b--;
    const char *dot = strrchr(vhd + b, '.');
    size_t stem = dot && dot > vhd + b ? (size_t)(dot - vhd) : len;
    int n = snprintf(out, outn, "%.*s%s", (int)stem, vhd, ext);
    return n > 0 && (size_t)n < outn;
}
int hcs_guest_state_path(const char *vhd, char *out, size_t outn) { return hcs_state_path(vhd, ".vmgs", out, outn); }
int hcs_runtime_state_path(const char *vhd, char *out, size_t outn) { return hcs_state_path(vhd, ".vmrs", out, outn); }
int hcs_tpm_wanted(int given, int none, int guest_os)
{
    if (none) return 0;
    return given || guest_os == GUEST_OS_WINDOWS;
}

int hcs_guest_os_parse(const char *v)
{
    if (!v) return -1;
    if (!strcmp(v, "windows") || !strcmp(v, "windows11")) return GUEST_OS_WINDOWS;
    if (!strcmp(v, "linux") || !strcmp(v, "linux-secure")) return GUEST_OS_LINUX;
    return -1;
}

/* The default bind/connect rule for HvSocket: SYSTEM and Administrators */
#define HCS_SD_ADMINS "D:P(A;;FA;;;SY)(A;;FA;;;BA)"

int hcs_doc_create(const HcsVmDoc *d, JsonW *w, char *err, size_t errn)
{
    if (!d->vhd || !*d->vhd) { snprintf(err, errn, "no disk"); return 0; }
    if (d->memory_mb < HCS_MEM_MIN_MB || d->memory_mb > HCS_MEM_MAX_MB) {
        snprintf(err, errn, "-m %u: -engine hcs takes %u to %u MB", d->memory_mb, HCS_MEM_MIN_MB, HCS_MEM_MAX_MB);
        return 0;
    }
    if (d->cpus < 1 || d->cpus > HCS_CPUS_MAX) { snprintf(err, errn, "-smp %d: 1 to %d", d->cpus, HCS_CPUS_MAX); return 0; }
    if (d->width < 640 || d->width > 7680 || d->height < 480 || d->height > 4320) {
        snprintf(err, errn, "screen %dx%d: 640x480 to 7680x4320", d->width, d->height);
        return 0;
    }
    if (d->view_pipe && (!hcs_pipe_ok(d->view_pipe) || !hcs_sid_ok(d->user_sid))) {
        snprintf(err, errn, "the basic-session pipe or the user's SID is malformed");
        return 0;
    }
    if (d->guest_os != GUEST_OS_WINDOWS && d->guest_os != GUEST_OS_LINUX) {
        snprintf(err, errn, "unknown guest OS %d", d->guest_os);
        return 0;
    }
    if (d->guest_state && !*d->guest_state) { snprintf(err, errn, "the guest state file's path is empty"); return 0; }
    if (d->runtime_state && !*d->runtime_state) { snprintf(err, errn, "the runtime state file's path is empty"); return 0; }
    if (d->tpm && (!d->guest_state || !d->runtime_state)) {
        snprintf(err, errn, "a virtual TPM needs the guest state and runtime state files");
        return 0;
    }
    jw_obj(w);
    jw_key(w, "Owner"); jw_str(w, HCS_OWNER);
    jw_key(w, "SchemaVersion"); jw_obj(w);
    jw_key(w, "Major"); jw_int(w, 2);
    jw_key(w, "Minor"); jw_int(w, HCS_SCHEMA_MINOR);
    jw_end(w);
    jw_key(w, "ShouldTerminateOnLastHandleClosed"); jw_bool(w, 1);
    jw_key(w, "VirtualMachine"); jw_obj(w);
    jw_key(w, "StopOnReset"); jw_bool(w, 0);    /* Windows restarts (updates, new hardware) */
    jw_key(w, "Chipset"); jw_obj(w);
    jw_key(w, "Uefi"); jw_obj(w);
    jw_key(w, "Console"); jw_str(w, "Default");
    if (d->secure_boot) {
        jw_key(w, "ApplySecureBootTemplate"); jw_str(w, "Apply");
        jw_key(w, "SecureBootTemplateId"); jw_str(w, d->guest_os == GUEST_OS_LINUX ? HCS_SB_UEFI_CA : HCS_SB_WINDOWS);
    } else {
        jw_key(w, "ApplySecureBootTemplate"); jw_str(w, "Skip");
    }
    jw_end(w);
    jw_end(w);
    jw_key(w, "ComputeTopology"); jw_obj(w);
    jw_key(w, "Memory"); jw_obj(w);
    jw_key(w, "SizeInMB"); jw_int(w, d->memory_mb);
    jw_key(w, "AllowOvercommit"); jw_bool(w, 1);
    jw_end(w);
    jw_key(w, "Processor"); jw_obj(w);
    jw_key(w, "Count"); jw_int(w, d->cpus);
    jw_end(w);
    jw_end(w);
    /* the integration services HcsShutDownComputeSystem needs (without
     * them it answers ERROR_NOT_SUPPORTED: docs/GPUP_PLAN.md 5.9) */
    jw_key(w, "Services"); jw_obj(w);
    jw_key(w, "Shutdown"); jw_obj(w); jw_end(w);
    jw_key(w, "Heartbeat"); jw_obj(w); jw_end(w);
    jw_end(w);
    jw_key(w, "Devices"); jw_obj(w);
    jw_key(w, "Scsi"); jw_obj(w);
    jw_key(w, "Primary"); jw_obj(w);
    jw_key(w, "Attachments"); jw_obj(w);
    jw_key(w, "0"); jw_obj(w);
    jw_key(w, "Type"); jw_str(w, "VirtualDisk");
    jw_key(w, "Path"); jw_str(w, d->vhd);
    jw_end(w);
    /* the guest tools disc (LUN 1) and -cdrom (LUN 2): Attachment Type "Iso",
     * read-only (Microsoft's HCS schema 2.0, Scsi.Attachments by LUN) */
    const char *iso[2] = { d->tools_iso, d->cdrom };
    for (int k = 0; k < 2; k++) {
        if (!iso[k] || !*iso[k]) continue;
        jw_key(w, k ? "2" : "1"); jw_obj(w);
        jw_key(w, "Type"); jw_str(w, "Iso");
        jw_key(w, "Path"); jw_str(w, iso[k]);
        jw_key(w, "ReadOnly"); jw_bool(w, 1);
        jw_end(w);
    }
    jw_end(w);
    jw_end(w);
    jw_end(w);
    /* always there: the VM worker fails for a Windows guest without it */
    jw_key(w, "VideoMonitor"); jw_obj(w);
    jw_key(w, "HorizontalResolution"); jw_int(w, d->width);
    jw_key(w, "VerticalResolution"); jw_int(w, d->height);
    if (d->view_pipe) {
        jw_key(w, "ConnectionOptions"); jw_obj(w);
        jw_key(w, "NamedPipe"); jw_str(w, d->view_pipe);
        jw_key(w, "AccessSids"); jw_arr(w); jw_str(w, d->user_sid); jw_end(w);
        jw_end(w);
    }
    jw_end(w);
    jw_key(w, "Keyboard"); jw_obj(w); jw_end(w);
    jw_key(w, "Mouse"); jw_obj(w); jw_end(w);
    jw_key(w, "HvSocket"); jw_obj(w);
    jw_key(w, "HvSocketConfig"); jw_obj(w);
    jw_key(w, "DefaultBindSecurityDescriptor"); jw_str(w, HCS_SD_ADMINS);
    jw_key(w, "DefaultConnectSecurityDescriptor"); jw_str(w, HCS_SD_ADMINS);
    if (d->guest_ports) {   /* the guest tools' services; vslop (an administrator) binds them for this VM */
        static const unsigned ports[] = { HCS_PORT_AGENT, HCS_PORT_FAST, HCS_PORT_SIGN, HCS_PORT_SOUND };
        jw_key(w, "ServiceTable"); jw_obj(w);
        for (unsigned i = 0; i < sizeof ports / sizeof ports[0]; i++) {
            char id[40];
            snprintf(id, sizeof id, "%08x-facb-11e6-bd58-64006a7986d3", ports[i]);
            jw_key(w, id); jw_obj(w);
            jw_key(w, "BindSecurityDescriptor"); jw_str(w, HCS_SD_ADMINS);
            jw_key(w, "ConnectSecurityDescriptor"); jw_str(w, HCS_SD_ADMINS);
            jw_key(w, "AllowWildcardBinds"); jw_bool(w, 1);
            jw_end(w);
        }
        jw_end(w);
    }
    jw_end(w);
    jw_end(w);
    if (d->nic_endpoint) {   /* the synthetic NIC on the endpoint (host/hcn_win.c) */
        jw_key(w, "NetworkAdapters"); jw_obj(w);
        jw_key(w, "nic0"); jw_obj(w);
        jw_key(w, "EndpointId"); jw_str(w, d->nic_endpoint);
        jw_key(w, "MacAddress"); jw_str(w, d->nic_mac ? d->nic_mac : "");
        jw_end(w);
        jw_end(w);
    }
    jw_end(w);                                  /* Devices */
    if (d->guest_state) {
        jw_key(w, "GuestState"); jw_obj(w);
        jw_key(w, "GuestStateFilePath"); jw_str(w, d->guest_state);
        if (d->runtime_state) { jw_key(w, "RuntimeStateFilePath"); jw_str(w, d->runtime_state); }
        jw_end(w);
    }
    if (d->tpm) {   /* the vTPM's state in the guest state file (research/hcs-tpm, run on the owner's host) */
        jw_key(w, "SecuritySettings"); jw_obj(w);
        jw_key(w, "EnableTpm"); jw_bool(w, 1);
        jw_key(w, "Isolation"); jw_obj(w);
        jw_key(w, "IsolationType"); jw_str(w, "GuestStateOnly");
        jw_end(w);
        jw_end(w);
    }
    jw_end(w);                                  /* VirtualMachine */
    jw_end(w);
    if (!jw_text(w)) { snprintf(err, errn, "the create document could not be written (a path that is not UTF-8?)"); return 0; }
    return 1;
}

int hcs_doc_memory(JsonW *w, uint64_t mb)
{
    if (!mb || mb % 2 || mb > HCS_MEM_MB_MAX) return 0;
    jw_obj(w);
    jw_key(w, "ResourcePath"); jw_str(w, "VirtualMachine/ComputeTopology/Memory/SizeInMB");
    jw_key(w, "RequestType"); jw_str(w, "Update");
    jw_key(w, "Settings"); jw_int(w, (int64_t)mb);
    jw_end(w);
    return jw_text(w) != NULL;
}
int hcs_doc_gpu(JsonW *w)
{
    jw_obj(w);
    jw_key(w, "ResourcePath"); jw_str(w, "VirtualMachine/ComputeTopology/Gpu");
    jw_key(w, "RequestType"); jw_str(w, "Update");
    jw_key(w, "Settings"); jw_obj(w);
    jw_key(w, "AssignmentMode"); jw_str(w, "Mirror");
    jw_key(w, "AllowVendorExtension"); jw_bool(w, 1);
    jw_end(w);
    jw_end(w);
    return jw_text(w) != NULL;
}

int hcs_doc_cpu_limit(JsonW *w, int milli, int cpus)
{
    if (milli < 0 || cpus < 1 || cpus > HCS_CPUS_MAX) return 0;
    int64_t lim = milli ? (int64_t)milli * 100 / cpus : HCS_LIMIT_FULL;
    if (lim < 1) lim = 1;
    if (lim > HCS_LIMIT_FULL) lim = HCS_LIMIT_FULL;
    jw_obj(w);
    jw_key(w, "ResourcePath"); jw_str(w, "VirtualMachine/ComputeTopology/Processor/Limits");
    jw_key(w, "RequestType"); jw_str(w, "Update");
    jw_key(w, "Settings"); jw_obj(w);
    jw_key(w, "Limit"); jw_int(w, (int)lim);
    jw_end(w);
    jw_end(w);
    return jw_text(w) != NULL;
}

int hcs_doc_shutdown(JsonW *w)
{
    jw_obj(w);
    jw_key(w, "Mechanism"); jw_str(w, "IntegrationService");
    jw_key(w, "Type"); jw_str(w, "Shutdown");
    jw_end(w);
    return jw_text(w) != NULL;
}

/* ------------------------------------------------------------ network */
static uint64_t hcs_fnv(const char *s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if (c == '/') c = '\\';
        h = (h ^ c) * 0x100000001b3ull;
    }
    return h;
}
static int hcs_hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
int hcs_mac_parse(const char *s, size_t len, char out[18])
{
    uint8_t b[6];
    if (len != 17) return 0;
    for (int i = 0; i < 6; i++) {
        int h = hcs_hex(s[i * 3]), l = hcs_hex(s[i * 3 + 1]);
        if (h < 0 || l < 0 || (i < 5 && s[i * 3 + 2] != ':' && s[i * 3 + 2] != '-')) return 0;
        b[i] = (uint8_t)(h << 4 | l);
    }
    if ((b[0] & 1) || !(b[0] | b[1] | b[2] | b[3] | b[4] | b[5])) return 0;
    snprintf(out, 18, "%02X-%02X-%02X-%02X-%02X-%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
    return 1;
}
void hcs_mac_bytes(const uint8_t b[3], char out[18])
{
    snprintf(out, 18, "00-15-5D-%02X-%02X-%02X", b[0], b[1], b[2]);
}
void hcs_mac_derive(const char *seed, char out[18])
{
    uint64_t h = hcs_fnv(seed ? seed : "");
    uint8_t b[3] = { (uint8_t)(h >> 40), (uint8_t)(h >> 24), (uint8_t)(h >> 8) };
    hcs_mac_bytes(b, out);
}
void hcs_endpoint_name(const char *seed, char *out, size_t outn)
{
    snprintf(out, outn, HCS_EP_PREFIX "%016llx", (unsigned long long)hcs_fnv(seed ? seed : ""));
}
int hcs_doc_endpoint(JsonW *w, const char *network_id, const char *name, const char *mac)
{
    jw_obj(w);
    jw_key(w, "SchemaVersion"); jw_obj(w);
    jw_key(w, "Major"); jw_int(w, 2);
    jw_key(w, "Minor"); jw_int(w, 0);
    jw_end(w);
    jw_key(w, "Name"); jw_str(w, name);
    jw_key(w, "HostComputeNetwork"); jw_str(w, network_id);
    jw_key(w, "MacAddress"); jw_str(w, mac);
    jw_end(w);
    return jw_text(w) != NULL;
}

int hcs_doc_own_network(JsonW *w, int v1)
{
    jw_obj(w);
    if (!v1) {
        jw_key(w, "SchemaVersion"); jw_obj(w);
        jw_key(w, "Major"); jw_int(w, 2);
        jw_key(w, "Minor"); jw_int(w, 0);
        jw_end(w);
        jw_key(w, "Owner"); jw_str(w, HCS_OWN_NET_NAME);
    }
    jw_key(w, "Name"); jw_str(w, HCS_OWN_NET_NAME);
    jw_key(w, "Type"); jw_str(w, "ICS");
    if (v1) { jw_key(w, "IsolateSwitch"); jw_bool(w, 1); }
    jw_key(w, "Flags"); jw_int(w, HCS_OWN_NET_FLAGS);   /* EnableDnsProxy (v1: EnableDns), EnableDhcpServer, EnableNonPersistent */
    jw_end(w);
    return jw_text(w) != NULL;
}

int hcs_prefix4_parse(const char *s, size_t n, uint32_t *addr, int *len)
{
    uint32_t a = 0;
    int part = 0, val = -1, plen = -1;
    for (size_t i = 0; i <= n; i++) {
        char c = i < n ? s[i] : 0;
        if (c >= '0' && c <= '9') {
            val = (val < 0 ? 0 : val) * 10 + (c - '0');
            if (val > 255 || (part == 4 && val > 32)) return 0;
        } else if ((c == '.' && part < 3) || (c == '/' && part == 3) || (c == 0 && part == 4)) {
            if (val < 0) return 0;
            if (part < 4) a = a << 8 | (uint32_t)val; else plen = val;
            part++;
            val = -1;
        } else return 0;
    }
    if (part != 5 || plen < 0) return 0;
    *addr = a;
    *len = plen;
    return 1;
}
int hcs_json_prefix4(const char *j, uint32_t *addr, int *len)
{
    static const char *const keys[] = { "\"IpAddressPrefix\"", "\"AddressPrefix\"" };
    for (const char *p = j; p && *p; p++) {
        for (int k = 0; k < 2; k++) {
            size_t kl = strlen(keys[k]);
            if (strncmp(p, keys[k], kl)) continue;
            const char *v = p + kl;
            while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
            if (*v++ != ':') break;
            while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') v++;
            if (*v++ != '"') break;
            const char *e = v;
            while (*e && *e != '"' && e - v < 20) e++;
            if (*e == '"' && hcs_prefix4_parse(v, (size_t)(e - v), addr, len)) return 1;
        }
    }
    return 0;
}
int hcs_prefix4_overlap(uint32_t a, int alen, uint32_t b, int blen)
{
    int l = alen < blen ? alen : blen;
    uint32_t m = l <= 0 ? 0 : l >= 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> l);
    return (a & m) == (b & m);
}

static void hcs_part_note(char *notes, size_t n, const char *what)
{
    if (!n || strstr(notes, what)) return;
    size_t at = strlen(notes);
    snprintf(notes + at, n - at, "%s%s", at ? "; " : "", what);
}
/* the first card's settings that contain a guest, which the Default
 * Switch cannot enforce: a word for the reason, or NULL */
static const char *hcs_net_contained(const char *v, size_t pl)
{
    if (pl >= 9 && !strncmp(v, "internal=", 9)) return "it is on an internal network (VMs on this computer only)";
    if (pl != 4 || strncmp(v, "user", 4)) return "its mode (bridged) is vslop's own network's";
    for (const char *p = v + pl; *p == ','; p += 1 + strcspn(p + 1, ",")) {
        const char *q = p + 1;
        size_t ql = strcspn(q, ",");
        if (ql > 9 && !strncmp(q, "restrict=", 9)) return "it is restricted (restrict=: internet only, this computer only or isolated)";
        if (ql == 6 && !strncmp(q, "nohost", 6)) return "it may not reach this computer (nohost)";
        if (ql > 4 && !strncmp(q, "dns=", 4)) return "its DNS is controlled (dns=sinkhole)";
        if (ql > 10 && !strncmp(q, "dns-hosts=", 10)) return "its DNS is controlled (dns-hosts=)";
        if (ql == 8 && !strncmp(q, "link=off", 8)) return "its cable is out (link=off)";
    }
    return NULL;
}

int hcs_net_plan(int argc, char **argv, const char *hcs_mac, const char *seed, int profile_secure, HcsNet *n, char *notes,
                 size_t notesn, char *err, size_t errn)
{
    memset(n, 0, sizeof *n);
    for (int i = 1; i + 1 < argc; i++) {   /* -profile secure: every card internet only, no host (core/profile.c) */
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == '-') a++;
        if (!strcmp(a, "-profile")) profile_secure = !strcmp(argv[++i], "secure");
    }
    if (notesn) notes[0] = 0;
    const char *mac = NULL;
    size_t macl = 0;
    int cards = 0;
    for (int i = 1; i + 1 < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == '-') a++;
        int net = !strcmp(a, "-net"), nic = !strcmp(a, "-nic");
        if (!net && !nic) continue;
        const char *v = argv[++i];
        if (!strcmp(v, "none")) continue;
        if (cards++) { hcs_part_note(notes, notesn, "further network cards (one adapter)"); continue; }
        n->on = 1;
        size_t pl = strcspn(v, ",");
        const char *why = profile_secure ? "-profile secure keeps every card to the internet only, without this computer" : hcs_net_contained(v, pl);
        if (why) {   /* fail closed: the Default Switch would give it the internet, the LAN and this computer */
            n->on = 0;
            snprintf(n->blocked, sizeof n->blocked, "%s, and Hyper-V's Default Switch cannot keep to that (it gives the "
                     "internet, the LAN and this computer)", why);
            continue;
        }
        for (const char *p = v + pl; *p == ','; p += 1 + strcspn(p + 1, ",")) {
            const char *q = p + 1;
            size_t ql = strcspn(q, ",");
            if (ql > 4 && !strncmp(q, "mac=", 4)) { mac = q + 4; macl = ql - 4; }
            else if (ql > 6 && !strncmp(q, "model=", 6)) {}   /* Hyper-V's NIC is its own synthetic one */
            else if (ql > 9 && !strncmp(q, "redirect=", 9)) hcs_part_note(notes, notesn, "port forwards (redirect=)");
            else if (ql == 7 && !strncmp(q, "link=on", 7)) {}   /* the cable in: as it is */
            else if (ql == 4 && !strncmp(q, "host", 4)) {}   /* the Default Switch reaches this computer anyway */
            else hcs_part_note(notes, notesn, "DNS logging, capture, rate and IPv6 settings");
        }
    }
    if (!n->on) return 1;
    if (mac) {
        if (!hcs_mac_parse(mac, macl, n->mac)) {
            snprintf(err, errn, "-net ...,mac=%.*s: not a unicast MAC address (XX:XX:XX:XX:XX:XX)", (int)(macl < 40 ? macl : 40), mac);
            return 0;
        }
        n->mac_from = HCS_MAC_NET;
    } else if (hcs_mac && *hcs_mac) {
        if (!hcs_mac_parse(hcs_mac, strlen(hcs_mac), n->mac)) {
            snprintf(err, errn, "-hcs-mac %.40s: not a unicast MAC address (XX:XX:XX:XX:XX:XX)", hcs_mac);
            return 0;
        }
        n->mac_from = HCS_MAC_OPT;
    } else {
        hcs_mac_derive(seed, n->mac);
        n->mac_from = HCS_MAC_DERIVED;
    }
    return 1;
}

/* ------------------------------------------------------- reading JSON */
/* past the JSON string at p (p at its '"'); NULL at a bad one. esc: it has escapes */
static const char *hcs_js_skip(const char *p, int *esc)
{
    for (p++; *p && *p != '"'; p++) {
        if ((unsigned char)*p < 0x20) return NULL;
        if (*p == '\\') { if (esc) *esc = 1; if (!*++p) return NULL; }
    }
    return *p ? p + 1 : NULL;
}
static const char *hcs_js_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}
int hcs_json_str(const char *j, const char *key, char *out, size_t outn)
{
    int depth = 0;
    size_t kl = strlen(key);
    for (const char *p = j; p && *p; ) {
        if (*p == '"') {
            int esc = 0;
            const char *e = hcs_js_skip(p, &esc);
            if (!e) return 0;
            const char *c = hcs_js_ws(e);
            if (depth == 1 && *c == ':' && !esc && (size_t)(e - p - 2) == kl && !memcmp(p + 1, key, kl)) {
                const char *v = hcs_js_ws(c + 1);
                if (*v != '"') return 0;
                int vesc = 0;
                const char *ve = hcs_js_skip(v, &vesc);
                size_t vl = ve ? (size_t)(ve - v - 2) : 0;
                if (!ve || vesc || vl + 1 > outn) return 0;
                memcpy(out, v + 1, vl);
                out[vl] = 0;
                return 1;
            }
            p = e;
            continue;
        }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        p++;
    }
    return 0;
}
static int hcs_is_guid(const char *s, size_t n)
{
    if (n != 36) return 0;
    for (size_t i = 0; i < n; i++)
        if (i == 8 || i == 13 || i == 18 || i == 23 ? s[i] != '-' : hcs_hex(s[i]) < 0) return 0;
    return 1;
}
int hcs_json_ids(const char *j, char ids[][40], int max)
{
    int k = 0, depth = 0;
    for (const char *p = j; p && *p && k < max; ) {
        if (*p == '"') {
            const char *e = hcs_js_skip(p, NULL);
            if (!e) break;
            if (depth == 1 && hcs_is_guid(p + 1, (size_t)(e - p - 2))) {
                memcpy(ids[k], p + 1, 36);
                ids[k++][36] = 0;
            }
            p = e;
            continue;
        }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') depth--;
        p++;
    }
    return k;
}

/* the first value of key at any depth: a string, a number, or an array's
 * first string or number; kept only when every byte is one an address,
 * a prefix or a number has (digits, hex letters, '.', ':', '/'), so a
 * name, a path or a SID never comes out of it */
void hcs_json_keys(const char *j, char *out, size_t outn)
{
    size_t o = 0;
    if (!outn) return;
    out[0] = 0;
#define HJK_PUT(str, len)                                                   \
    do {                                                                    \
        size_t l_ = (len);                                                  \
        if (o + l_ + 4 >= outn) { if (o + 4 <= outn) memcpy(out + o, "...", 4); return; } \
        memcpy(out + o, (str), l_);                                         \
        o += l_;                                                            \
        out[o] = 0;                                                         \
    } while (0)
    int need_sp = 0;
    for (const char *p = j; p && *p; ) {
        char c = *p;
        if (c == '{' || c == '[') { HJK_PUT(p, 1); need_sp = 0; p++; continue; }
        if (c == '}' || c == ']') { HJK_PUT(p, 1); need_sp = 1; p++; continue; }
        if (c != '"') { p++; continue; }
        const char *e = hcs_js_skip(p, NULL);
        if (!e) { HJK_PUT("?", 1); return; }
        const char *k = hcs_js_ws(e);
        if (*k == ':') {   /* a key */
            size_t kl = (size_t)(e - p - 2);
            int plain = kl > 0 && kl <= 40;
            for (size_t q = 0; plain && q < kl; q++) {
                char ch = p[1 + q];
                plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
            }
            if (need_sp) HJK_PUT(" ", 1);
            if (plain) HJK_PUT(p + 1, kl);
            else HJK_PUT("?", 1);
            need_sp = 1;
        }
        p = e;   /* a string value: skipped */
    }
#undef HJK_PUT
}

int hcs_json_addr(const char *j, const char *key, char *out, size_t outn)
{
    size_t kl = strlen(key);
    for (const char *p = j; p && *p; ) {
        if (*p != '"') { p++; continue; }
        const char *e = hcs_js_skip(p, NULL);
        if (!e) return 0;
        const char *c = hcs_js_ws(e);
        if (*c != ':' || (size_t)(e - p - 2) != kl || memcmp(p + 1, key, kl)) { p = e; continue; }
        const char *v = hcs_js_ws(c + 1);
        if (*v == '[') v = hcs_js_ws(v + 1);
        const char *b = v, *end;
        if (*v == '"') {
            int esc = 0;
            end = hcs_js_skip(v, &esc);
            if (!end || esc) return 0;
            b = v + 1;
            end--;
        } else {
            end = v;
            while ((*end >= '0' && *end <= '9') || *end == '-') end++;
        }
        size_t n = (size_t)(end - b);
        if (!n || n + 1 > outn) return 0;
        for (size_t i = 0; i < n; i++) {
            char ch = b[i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F') || ch == '.' || ch == ':' || ch == '/' || ch == ','))
                return 0;
        }
        memcpy(out, b, n);
        out[n] = 0;
        return 1;
    }
    return 0;
}

int hcs_tools_disc(HcsRd rd, void *a, uint64_t asize, HcsRd rdb, void *b, uint64_t bsize)
{
    uint8_t pvd[2048];
    /* the primary volume descriptor at sector 16: type 1, "CD001", version 1; the volume id at 40, 32 bytes, space-padded */
    if (asize < 17 * 2048 || !rd(a, 16 * 2048, pvd, sizeof pvd) || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) || pvd[6] != 1)
        return HCS_TOOLS_NOT;
    static const char id[] = "VSLOP_TOOLS";
    if (memcmp(pvd + 40, id, sizeof id - 1)) return HCS_TOOLS_NOT;
    for (size_t i = 40 + sizeof id - 1; i < 72; i++)
        if (pvd[i] != ' ' && pvd[i] != 0) return HCS_TOOLS_NOT;
    if (!bsize || !rdb || bsize != asize) return HCS_TOOLS_OTHER;
    static uint8_t x[65536], y[65536];
    for (uint64_t off = 0; off < asize; off += sizeof x) {
        size_t n = asize - off < sizeof x ? (size_t)(asize - off) : sizeof x;
        if (!rd(a, off, x, n) || !rdb(b, off, y, n)) return HCS_TOOLS_OTHER;   /* not readable to the end: not shown to be the same */
        if (memcmp(x, y, n)) return HCS_TOOLS_OTHER;
    }
    return HCS_TOOLS_SAME;
}
