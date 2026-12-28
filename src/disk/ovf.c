/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ovf.c - see ovf.h. */
#include "disk/ovf.h"
#include "disk/xml_lite.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OVF_RAM_MB_MAX (1ull << 24)   /* RAM_MB_MAX (core/base.h) */
#define OVF_ID 64

typedef struct { char id[OVF_ID]; char href[OVF_HREF]; uint64_t size, chunk; int gzip; } OvfFileRef;
typedef struct { char id[OVF_ID]; char file[OVF_ID]; uint64_t capacity; int fmt, stream, cap_unknown; } OvfDiskRef;
/* one hardware Item (Item, StorageItem, EthernetPortItem): its fields' text */
typedef struct {
    int type;
    char sub[64], inst[OVF_ID], parent[OVF_ID], host[OVF_HREF], name[96], units[64], qty[32], conn[64], addr[16];
} OvfItem;

typedef struct {
    OvfVm *vm;
    OvfFileRef file[OVF_FILES]; int nfile;
    OvfDiskRef dref[OVF_DISKS]; int ndref;
    OvfItem item[OVF_ITEMS]; int nitem;
    OvfItem cur; int in_item, item_depth;
    int envelope;
    int vs_depth;          /* depth of the VirtualSystem being read; -1 none */
    int vs_done;           /* the first one has been read */
    int machine_depth;     /* depth of vbox:Machine; -1 */
    int snapshot_depth;    /* a VirtualBox snapshot's own hardware: skipped; -1 */
    int os_depth;          /* OperatingSystemSection; -1 */
    int cim_os;
    char vbox_os[64], vmw_os[64], os_desc[64];
    int unknown_items;
} OvfCtx;

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 2, 3)))
#elif defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void ovf_note(OvfVm *vm, const char *fmt, ...);
static void ovf_note(OvfVm *vm, const char *fmt, ...)
{
    size_t o = strlen(vm->notes);
    if (o + 2 >= sizeof vm->notes) return;
    va_list a;
    va_start(a, fmt);
    vsnprintf(vm->notes + o, sizeof vm->notes - o - 1, fmt, a);
    va_end(a);
    o = strlen(vm->notes);
    if (o + 1 < sizeof vm->notes) { vm->notes[o] = '\n'; vm->notes[o + 1] = 0; }
}

int ovf_plain_name(const char *s)
{
    size_t n = strlen(s);
    if (!n || n >= OVF_HREF || !strcmp(s, ".") || !strcmp(s, "..")) return 0;
    for (const char *p = s; *p; p++) if (*p == '/' || *p == '\\' || *p == ':' || (unsigned char)*p < 0x20 || *p == 0x7F) return 0;
    return 1;
}

static int ovf_ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return !*a && !*b;
}
static int ovf_icontains(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t k = 0;
        while (k < n && hay[k] && tolower((unsigned char)hay[k]) == tolower((unsigned char)needle[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}
/* a decimal number with nothing after it but space; 0 = not one */
static int ovf_num(const char *s, uint64_t max, uint64_t *out)
{
    while (*s == ' ') s++;
    if (*s < '0' || *s > '9') return 0;
    uint64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        if (v > (max - (uint64_t)(*s - '0')) / 10) return 0;
        v = v * 10 + (uint64_t)(*s - '0');
    }
    while (*s == ' ') s++;
    if (*s) return 0;
    *out = v;
    return 1;
}

uint64_t ovf_units(const char *s)
{
    static const struct { const char *w; uint64_t m; } named[] = {
        { "byte", 1 }, { "bytes", 1 }, { "B", 1 },
        { "KB", 1ull << 10 }, { "KiB", 1ull << 10 }, { "KiloBytes", 1ull << 10 }, { "KiloByte", 1ull << 10 },
        { "MB", 1ull << 20 }, { "MiB", 1ull << 20 }, { "MegaBytes", 1ull << 20 }, { "MegaByte", 1ull << 20 },
        { "GB", 1ull << 30 }, { "GiB", 1ull << 30 }, { "GigaBytes", 1ull << 30 }, { "GigaByte", 1ull << 30 },
        { "TB", 1ull << 40 }, { "TiB", 1ull << 40 }, { "TeraBytes", 1ull << 40 },
    };
    while (*s == ' ') s++;
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++) if (ovf_ieq(s, named[i].w)) return named[i].m;
    /* DSP0004's programmatic units: byte [* N | * B^E]... */
    if (strncmp(s, "byte", 4)) return 0;
    s += 4;
    uint64_t m = 1;
    for (;;) {
        while (*s == ' ') s++;
        if (!*s) return m;
        if (*s++ != '*') return 0;
        while (*s == ' ') s++;
        uint64_t b = 0, e = 1;
        if (*s < '0' || *s > '9') return 0;
        while (*s >= '0' && *s <= '9') { b = b * 10 + (uint64_t)(*s++ - '0'); if (b > (1ull << 40)) return 0; }
        while (*s == ' ') s++;
        if (*s == '^') {
            s++;
            while (*s == ' ') s++;
            if (*s < '0' || *s > '9') return 0;
            e = 0;
            while (*s >= '0' && *s <= '9') { e = e * 10 + (uint64_t)(*s++ - '0'); if (e > 64) return 0; }
        }
        for (uint64_t i = 0; i < e; i++) {
            if (b && m > OVF_CAP_MAX / b) return 0;
            m *= b;
        }
        if (!m) return 0;
    }
}

/* ------------------------------------------------------------ the operating system */
/* DMTF CIM_OperatingSystem.OsType values (the ones VirtualBox and VMware write) */
static int ovf_cim_family(int id)
{
    if (id == 58 || (id >= 67 && id <= 77) || id == 103 || id == 105 || (id >= 111 && id <= 124)) return OVF_OS_WINDOWS;
    if (id == 36 || id == 79 || id == 80 || (id >= 82 && id <= 85) || (id >= 88 && id <= 101) || (id >= 106 && id <= 109)) return OVF_OS_LINUX;
    return OVF_OS_OTHER;
}
static int ovf_text_family(const char *t)
{
    static const char *const lin[] = { "linux", "ubuntu", "debian", "fedora", "centos", "rhel", "redhat", "suse", "sles", "alpine",
                                       "arch", "gentoo", "mandriva", "oracle", "rocky", "alma", "mint", "turbolinux", "xandros" };
    if (!*t) return -1;
    if (ovf_icontains(t, "win") && !ovf_icontains(t, "darwin")) return OVF_OS_WINDOWS;
    for (size_t i = 0; i < sizeof lin / sizeof lin[0]; i++) if (ovf_icontains(t, lin[i])) return OVF_OS_LINUX;
    return OVF_OS_OTHER;
}
static void ovf_os(OvfCtx *c)
{
    OvfVm *vm = c->vm;
    const char *t = c->vbox_os[0] ? c->vbox_os : c->vmw_os[0] ? c->vmw_os : c->os_desc;
    snprintf(vm->os_text, sizeof vm->os_text, "%s", t);
    int f = ovf_text_family(t);
    vm->os = f >= 0 && f != OVF_OS_OTHER ? f : ovf_cim_family(c->cim_os);
    if (vm->os == OVF_OS_WINDOWS && (ovf_icontains(t, "windows11") || ovf_icontains(t, "windows 11") || ovf_icontains(t, "win11") ||
                                     ovf_icontains(t, "2022") || ovf_icontains(t, "2025")))
        vm->win11 = 1;
}

/* ------------------------------------------------------------ elements */
static int ovf_is_item(const char *local) { return !strcmp(local, "Item") || !strcmp(local, "StorageItem") || !strcmp(local, "EthernetPortItem"); }
static int ovf_format(const char *f, int *stream)
{
    *stream = 0;
    if (!f || !*f) return OVF_FMT_NONE;
    if (ovf_icontains(f, "vmdk")) { *stream = ovf_icontains(f, "streamOptimized"); return OVF_FMT_VMDK; }
    if (ovf_icontains(f, "vhd") || ovf_icontains(f, "bb676673")) return OVF_FMT_VHD;   /* Microsoft's VHD specification page */
    if (ovf_icontains(f, "vdi") || ovf_icontains(f, "virtualbox")) return OVF_FMT_VDI;
    if (ovf_icontains(f, "raw") || ovf_icontains(f, "iso")) return OVF_FMT_RAW;
    return OVF_FMT_OTHER;
}
static int ovf_start(void *ctx, const char *name, const XmlAttr *a, int na, int depth, char *err, size_t errn)
{
    OvfCtx *c = (OvfCtx *)ctx;
    OvfVm *vm = c->vm;
    const char *l = xml_local(name), *v;
    if (depth == 0) {
        if (strcmp(l, "Envelope")) { snprintf(err, errn, "not an OVF descriptor (its root is <%.40s>, not <Envelope>)", name); return 0; }
        c->envelope = 1;
        return 1;
    }
    if (c->in_item) return 1;   /* an Item's fields: in ovf_end */
    if (c->snapshot_depth >= 0) return 1;
    if (!strcmp(l, "File")) {
        const char *href = xml_attr(a, na, "href"), *id = xml_attr(a, na, "id");
        if (!href || !id) return 1;
        if (c->nfile >= OVF_FILES) { snprintf(err, errn, "more than %d files in References", OVF_FILES); return 0; }
        if (!ovf_plain_name(href)) {
            snprintf(err, errn, "the descriptor names the file \"%.80s\", which is not a plain name in the package (a folder, \"..\" or a URL): refused", href);
            return 0;
        }
        OvfFileRef *f = &c->file[c->nfile++];
        memset(f, 0, sizeof *f);
        snprintf(f->id, sizeof f->id, "%.*s", OVF_ID - 1, id);
        snprintf(f->href, sizeof f->href, "%s", href);
        uint64_t x;
        if ((v = xml_attr(a, na, "size")) && ovf_num(v, ~0ull, &x)) f->size = x;
        if ((v = xml_attr(a, na, "compression")) && *v && strcmp(v, "identity")) {
            if (strcmp(v, "gzip")) { snprintf(err, errn, "the file %.80s is compressed with \"%.20s\": only gzip is read", href, v); return 0; }
            f->gzip = 1;
        }
        if ((v = xml_attr(a, na, "chunkSize")) && !(ovf_num(v, ~0ull, &f->chunk) && f->chunk >= 512)) {
            snprintf(err, errn, "the file %.80s has a bad chunkSize", href);
            return 0;
        }
        return 1;
    }
    if (!strcmp(l, "Disk") && c->vs_depth < 0 && c->machine_depth < 0) {
        const char *id = xml_attr(a, na, "diskId");
        if (!id) return 1;
        if (c->ndref >= OVF_DISKS) { snprintf(err, errn, "more than %d disks in DiskSection", OVF_DISKS); return 0; }
        OvfDiskRef *d = &c->dref[c->ndref++];
        memset(d, 0, sizeof *d);
        snprintf(d->id, sizeof d->id, "%.*s", OVF_ID - 1, id);
        if ((v = xml_attr(a, na, "fileRef"))) snprintf(d->file, sizeof d->file, "%.*s", OVF_ID - 1, v);
        d->fmt = ovf_format(xml_attr(a, na, "format"), &d->stream);
        const char *cap = xml_attr(a, na, "capacity"), *u = xml_attr(a, na, "capacityAllocationUnits");
        uint64_t n, m = u ? ovf_units(u) : 1;
        if (cap && ovf_num(cap, ~0ull, &n) && m) {
            if (n > OVF_CAP_MAX / m) {
                snprintf(err, errn, "the disk \"%.60s\" is larger than %llu TB, the largest disk vslop makes: refused", d->id, OVF_CAP_MAX >> 40);
                return 0;
            }
            d->capacity = n * m;
        } else d->cap_unknown = 1;
        return 1;
    }
    if (!strcmp(l, "VirtualSystem")) {
        vm->nsystems++;
        if (c->vs_done || c->vs_depth >= 0) return 1;
        c->vs_depth = depth;
        if ((v = xml_attr(a, na, "id"))) snprintf(vm->name, sizeof vm->name, "%.*s", (int)sizeof vm->name - 1, v);
        return 1;
    }
    if (c->vs_depth < 0) return 1;   /* the rest: inside the first VirtualSystem only */
    if (!strcmp(l, "OperatingSystemSection")) {
        c->os_depth = depth;
        uint64_t x;
        if ((v = xml_attr(a, na, "id")) && ovf_num(v, 100000, &x)) c->cim_os = (int)x;
        if ((v = xml_attr(a, na, "osType"))) snprintf(c->vmw_os, sizeof c->vmw_os, "%.*s", (int)sizeof c->vmw_os - 1, v);
        return 1;
    }
    if (!strcmp(l, "Machine") && c->machine_depth < 0) { c->machine_depth = depth; return 1; }
    if (c->machine_depth >= 0) {   /* VirtualBox's own settings */
        if (!strcmp(l, "Snapshot")) { c->snapshot_depth = depth; return 1; }
        if (!strcmp(l, "Firmware") && (v = xml_attr(a, na, "type"))) vm->efi = !strncmp(v, "EFI", 3);
        if (!strcmp(l, "TrustedPlatformModule") && (v = xml_attr(a, na, "type")) && strcmp(v, "None")) {
            if (!strcmp(v, "v2_0")) vm->tpm = 1;
            else ovf_note(vm, "A TPM of type %.20s is not imported (vslop has TPM 2.0).", v);
        }
        if (!strcmp(l, "Name") && depth == c->machine_depth + 1) return 1;
        return 1;
    }
    if (!strcmp(l, "Config") || !strcmp(l, "ExtraConfig")) {   /* VMware: vmw:Config vmw:key=... vmw:value=... */
        const char *k = xml_attr(a, na, "key"), *val = xml_attr(a, na, "value");
        if (!k || !val) return 1;
        if (!strcmp(k, "firmware")) vm->efi = ovf_ieq(val, "efi");
        else if (!strcmp(k, "uefi.secureBoot.enabled")) vm->secure_boot = ovf_ieq(val, "true");
        return 1;
    }
    if (ovf_is_item(l)) {
        memset(&c->cur, 0, sizeof c->cur);
        c->cur.type = -1;
        c->in_item = 1;
        c->item_depth = depth;
        return 1;
    }
    return 1;
}

static void ovf_field(char *dst, size_t n, const char *text) { snprintf(dst, n, "%.*s", (int)n - 1, text); }
static int ovf_end(void *ctx, const char *name, const char *text, int cut, int depth, char *err, size_t errn)
{
    OvfCtx *c = (OvfCtx *)ctx;
    OvfVm *vm = c->vm;
    const char *l = xml_local(name);
    (void)cut;
    if (c->snapshot_depth >= 0) { if (depth == c->snapshot_depth) c->snapshot_depth = -1; return 1; }
    if (c->in_item) {
        if (depth == c->item_depth) {
            c->in_item = 0;
            if (c->nitem >= OVF_ITEMS) { snprintf(err, errn, "more than %d hardware items", OVF_ITEMS); return 0; }
            c->item[c->nitem++] = c->cur;
            return 1;
        }
        if (depth != c->item_depth + 1) return 1;
        OvfItem *it = &c->cur;
        uint64_t x;
        if (!strcmp(l, "ResourceType")) it->type = ovf_num(text, 100000, &x) ? (int)x : -1;
        else if (!strcmp(l, "ResourceSubType")) ovf_field(it->sub, sizeof it->sub, text);
        else if (!strcmp(l, "InstanceID")) ovf_field(it->inst, sizeof it->inst, text);
        else if (!strcmp(l, "Parent")) ovf_field(it->parent, sizeof it->parent, text);
        else if (!strcmp(l, "HostResource")) ovf_field(it->host, sizeof it->host, text);
        else if (!strcmp(l, "ElementName")) ovf_field(it->name, sizeof it->name, text);
        else if (!strcmp(l, "AllocationUnits")) ovf_field(it->units, sizeof it->units, text);
        else if (!strcmp(l, "VirtualQuantity")) ovf_field(it->qty, sizeof it->qty, text);
        else if (!strcmp(l, "Connection")) ovf_field(it->conn, sizeof it->conn, text);
        else if (!strcmp(l, "AddressOnParent")) ovf_field(it->addr, sizeof it->addr, text);
        return 1;
    }
    if (c->vs_depth >= 0 && depth == c->vs_depth) { c->vs_depth = -1; c->vs_done = 1; return 1; }
    if (c->vs_depth < 0) return 1;
    if (c->machine_depth >= 0) {
        if (depth == c->machine_depth) c->machine_depth = -1;
        return 1;
    }
    if (c->os_depth >= 0) {
        if (depth == c->os_depth) c->os_depth = -1;
        else if (!strcmp(l, "OSType")) ovf_field(c->vbox_os, sizeof c->vbox_os, text);
        else if (!strcmp(l, "Description") && depth == c->os_depth + 1) ovf_field(c->os_desc, sizeof c->os_desc, text);
        return 1;
    }
    if ((!strcmp(l, "Name") || !strcmp(l, "VirtualSystemIdentifier")) && *text && !vm->name[0]) ovf_field(vm->name, sizeof vm->name, text);
    return 1;
}

/* ------------------------------------------------------------ the hardware */
static const OvfItem *ovf_find_item(const OvfCtx *c, const char *inst)
{
    for (int i = 0; i < c->nitem; i++) if (c->item[i].inst[0] && !strcmp(c->item[i].inst, inst)) return &c->item[i];
    return NULL;
}
/* the vslop bus of a controller item; "" not a controller */
static const char *ovf_bus(OvfVm *vm, const OvfItem *it, int note)
{
    if (it->type == 5) return "ide";
    if (it->type == 6) {
        if (note) ovf_note(vm, "SCSI controller \"%.60s\" (%.30s): vslop has no SCSI; its disks go on SATA (AHCI). A Windows guest may need its AHCI driver turned on first.", it->name, it->sub);
        return "ahci";
    }
    if (it->type == 20) {
        if (ovf_icontains(it->sub, "nvme")) return "nvme";
        if (ovf_icontains(it->sub, "virtio")) return "virtio";
        if (!ovf_icontains(it->sub, "ahci") && !ovf_icontains(it->sub, "sata") && note)
            ovf_note(vm, "Storage controller \"%.60s\" (%.30s): its disks go on SATA (AHCI).", it->name, it->sub);
        return "ahci";
    }
    return "";
}
static const OvfFileRef *ovf_file(const OvfCtx *c, const char *id)
{
    for (int i = 0; i < c->nfile; i++) if (!strcmp(c->file[i].id, id)) return &c->file[i];
    return NULL;
}
/* "ovf:/disk/ID" (or "/disk/ID"): the ID after prefix kind ("disk", "file"); NULL otherwise */
static const char *ovf_ref(const char *host, const char *kind)
{
    const char *p = host;
    if (!strncmp(p, "ovf:", 4)) p += 4;
    size_t k = strlen(kind);
    if (p[0] != '/' || strncmp(p + 1, kind, k) || p[1 + k] != '/') return NULL;
    return p + 2 + k;
}
static int ovf_add_disk(OvfCtx *c, const OvfItem *it, int cdrom, char *err, size_t errn)
{
    OvfVm *vm = c->vm;
    const OvfItem *ctl = it->parent[0] ? ovf_find_item(c, it->parent) : NULL;
    const char *bus = ctl ? ovf_bus(vm, ctl, 0) : "";
    if (vm->ndisk >= OVF_DISKS) { ovf_note(vm, "%s \"%.60s\" is not imported (at most %d drives).", cdrom ? "CD drive" : "Disk", it->name, OVF_DISKS); return 1; }
    OvfDisk *d = &vm->disk[vm->ndisk];
    memset(d, 0, sizeof *d);
    d->cdrom = cdrom;
    snprintf(d->bus, sizeof d->bus, "%s", bus[0] ? bus : cdrom ? "ide" : "ahci");
    const char *id;
    if (!cdrom) {
        if (!(id = ovf_ref(it->host, "disk"))) { ovf_note(vm, "Disk \"%.60s\" names no disk of the package (%.60s): not imported.", it->name, it->host); return 1; }
        const OvfDiskRef *r = NULL;
        for (int i = 0; i < c->ndref; i++) if (!strcmp(c->dref[i].id, id)) r = &c->dref[i];
        if (!r) { snprintf(err, errn, "the disk \"%.60s\" is not in the descriptor's DiskSection", id); return 0; }
        d->capacity = r->capacity;
        d->fmt = r->fmt;
        d->stream = r->stream;
        if (r->cap_unknown) ovf_note(vm, "Disk %.60s: its capacity is not a number (a property?): the image's own size is used.", id);
        if (r->file[0]) {
            const OvfFileRef *f = ovf_file(c, r->file);
            if (!f) { snprintf(err, errn, "the disk \"%.60s\" names the file \"%.60s\", which is not in References", id, r->file); return 0; }
            snprintf(d->href, sizeof d->href, "%s", f->href);
            d->gzip = f->gzip; d->chunk = f->chunk; d->file_size = f->size;
        } else if (!d->capacity) {
            snprintf(err, errn, "the disk \"%.60s\" has neither a file nor a capacity", id);
            return 0;
        }
        if (d->fmt == OVF_FMT_OTHER) { snprintf(err, errn, "the disk \"%.60s\" is in a format vslop does not read (only VMDK, VHD, VDI and raw images)", id); return 0; }
    } else if ((id = ovf_ref(it->host, "file"))) {
        const OvfFileRef *f = ovf_file(c, id);
        if (!f) { snprintf(err, errn, "the CD drive names the file \"%.60s\", which is not in References", id); return 0; }
        snprintf(d->href, sizeof d->href, "%s", f->href);
        d->gzip = f->gzip; d->chunk = f->chunk; d->file_size = f->size;
        d->fmt = OVF_FMT_RAW;
    }
    vm->ndisk++;
    return 1;
}
static void ovf_add_nic(OvfVm *vm, const OvfItem *it)
{
    if (vm->nnic >= OVF_NICS) { ovf_note(vm, "Network card \"%.60s\" is not imported (at most %d).", it->name, OVF_NICS); return; }
    char *m = vm->nic_model[vm->nnic++];
    const char *s = it->sub;
    if (ovf_icontains(s, "virtio")) snprintf(m, 8, "virtio");
    else if (ovf_icontains(s, "e1000") || vm->os == OVF_OS_WINDOWS || vm->os == OVF_OS_OTHER) {
        snprintf(m, 8, "e1000e");
        if (*s && !ovf_icontains(s, "e1000")) ovf_note(vm, "Network card %d (%.30s) becomes an Intel e1000e.", vm->nnic, s);
    } else {
        snprintf(m, 8, "virtio");
        if (*s) ovf_note(vm, "Network card %d (%.30s) becomes virtio-net.", vm->nnic, s);
    }
    if (it->conn[0] && !ovf_ieq(it->conn, "NAT"))
        ovf_note(vm, "Network card %d was connected to \"%.60s\": it uses NAT now (Settings changes it).", vm->nnic, it->conn);
}
static int ovf_hardware(OvfCtx *c, char *err, size_t errn)
{
    OvfVm *vm = c->vm;
    uint64_t x;
    for (int pass = 0; pass < 2; pass++)   /* hard disks first (the first boots), then CD drives */
        for (int i = 0; i < c->nitem; i++) {
            const OvfItem *it = &c->item[i];
            if (pass == 0 && it->type == 17 && !ovf_add_disk(c, it, 0, err, errn)) return 0;
            if (pass == 1 && (it->type == 15 || it->type == 16) && !ovf_add_disk(c, it, 1, err, errn)) return 0;
        }
    for (int i = 0; i < c->nitem; i++) {
        const OvfItem *it = &c->item[i];
        switch (it->type) {
        case 3:
            if (ovf_num(it->qty, 1u << 20, &x) && x >= 1) {
                if (x > OVF_CPUS_MAX) { ovf_note(vm, "%llu CPUs: vslop gives at most %d.", (unsigned long long)x, OVF_CPUS_MAX); x = OVF_CPUS_MAX; }
                vm->cpus = (int)x;
            }
            break;
        case 4: {
            uint64_t m = it->units[0] ? ovf_units(it->units) : 1ull << 20;
            if (!m || !ovf_num(it->qty, OVF_CAP_MAX, &x)) { ovf_note(vm, "Memory \"%.30s %.30s\" is not understood: vslop's default is used.", it->qty, it->units); break; }
            uint64_t mb = x > (OVF_RAM_MB_MAX << 20) / m ? OVF_RAM_MB_MAX + 1 : x * m >> 20;
            if (mb < 4 || mb > OVF_RAM_MB_MAX) { ovf_note(vm, "Memory of %llu MB is out of range: vslop's default is used.", (unsigned long long)mb); break; }
            vm->ram_mb = mb;
            break;
        }
        case 5: case 6: case 20: ovf_bus(vm, it, 1); break;
        case 10: ovf_add_nic(vm, it); break;
        case 15: case 16: case 17: break;
        case 23: vm->usb = 1; break;
        case 35: vm->audio = 1; break;
        case 14: ovf_note(vm, "Floppy drive \"%.60s\" is not imported.", it->name); break;
        case 21: ovf_note(vm, "Serial port \"%.60s\" is not imported (vslop: -serial tcp: or pipe: in Settings' extra options).", it->name); break;
        case 22: ovf_note(vm, "Parallel port \"%.60s\" is not imported.", it->name); break;
        case 24: break;   /* the graphics card: vslop's own */
        default:
            if (ovf_icontains(it->name, "tpm") || ovf_icontains(it->sub, "tpm")) { vm->tpm = 1; break; }
            if (it->type == 1 && (ovf_icontains(it->sub, "vmci") || ovf_icontains(it->name, "vmci"))) break;   /* VMware's host channel */
            ovf_note(vm, "Hardware item \"%.60s\" (type %d%s%.30s) is not imported.", it->name, it->type, it->sub[0] ? ", " : "", it->sub);
        }
    }
    return 1;
}

int ovf_parse(const char *buf, size_t n, OvfVm *vm, char *err, size_t errn)
{
    if (n > OVF_MAX_FILE) { snprintf(err, errn, "the descriptor is larger than %u MB", OVF_MAX_FILE >> 20); return 0; }
    OvfCtx *c = (OvfCtx *)calloc(1, sizeof *c);
    if (!c) { snprintf(err, errn, "out of memory"); return 0; }
    memset(vm, 0, sizeof *vm);
    c->vm = vm;
    c->vs_depth = c->machine_depth = c->snapshot_depth = c->os_depth = -1;
    XmlCb cb = { ovf_start, ovf_end, c };
    char xe[400] = "";
    int ok = xml_parse(buf, n, &cb, xe, sizeof xe);
    if (!ok) snprintf(err, errn, "the descriptor: %s", xe);
    if (ok && !vm->nsystems) ok = (snprintf(err, errn, "the descriptor has no VirtualSystem"), 0);
    if (ok) {
        ovf_os(c);
        if (vm->nsystems > 1) ovf_note(vm, "The appliance holds %d virtual machines: only the first is imported.", vm->nsystems);
        ok = ovf_hardware(c, err, errn);
    }
    if (ok) {
        int hd = 0;
        for (int i = 0; i < vm->ndisk; i++) hd += !vm->disk[i].cdrom;
        if (!hd) ovf_note(vm, "The appliance has no hard disk.");
        if (vm->secure_boot && !vm->efi) { vm->secure_boot = 0; ovf_note(vm, "Secure Boot without UEFI firmware is ignored."); }
    }
    free(c);
    return ok;
}
