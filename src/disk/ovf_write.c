/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ovf_write.c - see ovf_write.h. */
#include "disk/ovf_write.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "core/vslop_config.h"

static int ox_sep(char c) { return c == '/' || (cfg_win_paths && c == '\\'); }
static int ox_ends(const char *s, const char *e)
{
    size_t n = strlen(s), m = strlen(e);
    if (n <= m) return 0;
    for (size_t i = 0; i < m; i++) if ((s[n - m + i] | 0x20) != (e[i] | 0x20)) return 0;
    return 1;
}

/* ------------------------------------------------------------ text */
void ovx_stem(const char *out_path, char *stem, size_t n)
{
    const char *b = out_path;
    for (const char *p = out_path; *p; p++) if (ox_sep(*p)) b = p + 1;
    size_t l = strlen(b), o = 0;
    if (ox_ends(b, ".ova")) l -= 4;
    while (l && *b == '.') { b++; l--; }   /* no hidden files in the package */
    for (size_t i = 0; i < l && o < OVX_STEM && o + 1 < n; i++) {
        unsigned char c = (unsigned char)b[i];
        stem[o++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ? (char)c : '_';
    }
    while (o && stem[o - 1] == '.') o--;
    if (n) stem[o] = 0;
    if (!o && n > 2) snprintf(stem, n, "vm");
}

/* the length of the well-formed UTF-8 character at s (no overlong form,
 * no surrogate, at most U+10FFFF), 0 = not one */
static size_t ox_utf8(const unsigned char *s)
{
    if (s[0] < 0x80) return 1;
    if (s[0] < 0xC2) return 0;
    if (s[0] < 0xE0) return (s[1] & 0xC0) == 0x80 ? 2 : 0;
    if (s[0] < 0xF0) {
        if ((s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] >= 0xA0)) return 0;   /* overlong; surrogates */
        return 3;
    }
    if (s[0] > 0xF4 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return 0;
    if ((s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] >= 0x90)) return 0;
    return 4;
}
/* a well-formed character XML 1.0 does not allow, or a C1 control: one '?' */
static int ox_unwanted(const unsigned char *s, size_t k)
{
    return (k == 2 && s[0] == 0xC2 && s[1] < 0xA0) || (k == 3 && s[0] == 0xEF && s[1] == 0xBF && s[2] >= 0xBE);
}
int ovx_xml_text(const char *s, char *out, size_t n)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        const char *rep = NULL;
        size_t k = 1;
        char one[2] = { '?', 0 };
        switch (*p) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&apos;"; break;
        default:
            if (*p < 0x20 || *p == 0x7F) { rep = one; break; }
            k = ox_utf8(p);
            if (!k) { rep = one; k = 1; }          /* a byte that is not UTF-8: each one '?' */
            else if (ox_unwanted(p, k)) rep = one;
        }
        size_t m = rep ? strlen(rep) : k;
        if (o + m >= n) return 0;
        memcpy(out + o, rep ? rep : (const char *)p, m);
        o += m;
        p += k;
    }
    if (o >= n) return 0;
    out[o] = 0;
    return 1;
}

/* ------------------------------------------------------------ the descriptor */
typedef struct { char *o; size_t n, at; int over; } OxBuf;
#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 2, 3)))
#elif defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void ob_put(OxBuf *b, const char *fmt, ...);
static void ob_put(OxBuf *b, const char *fmt, ...)
{
    if (b->over) return;
    va_list a;
    va_start(a, fmt);
    int w = vsnprintf(b->o + b->at, b->n - b->at, fmt, a);
    va_end(a);
    if (w < 0 || (size_t)w >= b->n - b->at) { b->over = 1; return; }
    b->at += (size_t)w;
}
static void ob_text(OxBuf *b, const char *s)   /* s escaped */
{
    if (b->over) return;
    if (!ovx_xml_text(s, b->o + b->at, b->n - b->at)) { b->over = 1; return; }
    b->at += strlen(b->o + b->at);
}

enum { OX_IDE, OX_SATA, OX_NVME, OX_KINDS };
static int ox_kind(const OvfDisk *d)
{
    if (!strcmp(d->bus, "ide")) return OX_IDE;
    if (!strcmp(d->bus, "nvme") && !d->cdrom) return OX_NVME;
    return OX_SATA;   /* ahci; virtio-blk (neither VirtualBox nor VMware has it) */
}
/* CIM_OperatingSystem.OsType and VMware's guest id for the OS family */
static void ox_os(const OvfVm *vm, int *cim, const char **vmw)
{
    if (vm->os == OVF_OS_WINDOWS) { *cim = 103; *vmw = vm->win11 ? "windows11_64Guest" : "windows9_64Guest"; }
    else if (vm->os == OVF_OS_LINUX) { *cim = 101; *vmw = "otherLinux64Guest"; }
    else { *cim = 1; *vmw = "otherGuest"; }
}
static void ox_item_head(OxBuf *b) { ob_put(b, "      <Item>\n"); }
static void ox_rasd(OxBuf *b, const char *k, const char *v) { ob_put(b, "        <rasd:%s>", k); ob_text(b, v); ob_put(b, "</rasd:%s>\n", k); }
static void ox_rasd_n(OxBuf *b, const char *k, unsigned long long v) { ob_put(b, "        <rasd:%s>%llu</rasd:%s>\n", k, v, k); }

size_t ovx_descriptor(const OvfVm *vm, char *out, size_t n)
{
    OxBuf b = { out, n, 0, 0 };
    if (!n) return 0;
    int cim;
    const char *vmw;
    ox_os(vm, &cim, &vmw);
    ob_put(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<Envelope ovf:version=\"1.0\" xml:lang=\"en-US\" xmlns=\"http://schemas.dmtf.org/ovf/envelope/1\" "
               "xmlns:ovf=\"http://schemas.dmtf.org/ovf/envelope/1\" "
               "xmlns:rasd=\"http://schemas.dmtf.org/wbem/wscim/1/cim-schema/2/CIM_ResourceAllocationSettingData\" "
               "xmlns:vssd=\"http://schemas.dmtf.org/wbem/wscim/1/cim-schema/2/CIM_VirtualSystemSettingData\" "
               "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xmlns:vbox=\"http://www.virtualbox.org/ovf/machine\" "
               "xmlns:vmw=\"http://www.vmware.com/schema/ovf\">\n"
               "  <References>\n");
    for (int i = 0; i < vm->ndisk; i++) {
        if (vm->disk[i].cdrom || !vm->disk[i].href[0]) continue;
        ob_put(&b, "    <File ovf:id=\"file%d\" ovf:href=\"", i + 1);
        ob_text(&b, vm->disk[i].href);
        ob_put(&b, "\"/>\n");
    }
    ob_put(&b, "  </References>\n  <DiskSection>\n    <Info>List of the virtual disks used in the package</Info>\n");
    for (int i = 0; i < vm->ndisk; i++) {
        if (vm->disk[i].cdrom || !vm->disk[i].href[0]) continue;
        ob_put(&b, "    <Disk ovf:capacity=\"%llu\" ovf:diskId=\"vmdisk%d\" ovf:fileRef=\"file%d\" "
                   "ovf:format=\"http://www.vmware.com/interfaces/specifications/vmdk.html#streamOptimized\"/>\n",
               (unsigned long long)vm->disk[i].capacity, i + 1, i + 1);
    }
    ob_put(&b, "  </DiskSection>\n");
    if (vm->nnic)
        ob_put(&b, "  <NetworkSection>\n    <Info>Logical networks used in the package</Info>\n    <Network ovf:name=\"NAT\">\n"
                   "      <Description>Logical network used by this appliance.</Description>\n    </Network>\n  </NetworkSection>\n");
    ob_put(&b, "  <VirtualSystem ovf:id=\"");
    ob_text(&b, vm->name);
    ob_put(&b, "\">\n    <Info>A virtual machine</Info>\n    <Name>");
    ob_text(&b, vm->name);
    ob_put(&b, "</Name>\n    <OperatingSystemSection ovf:id=\"%d\" vmw:osType=\"%s\">\n"
               "      <Info>The kind of installed guest operating system</Info>\n      <Description>", cim, vmw);
    ob_text(&b, vm->os_text);
    ob_put(&b, "</Description>\n      <vbox:OSType ovf:required=\"false\">");
    ob_text(&b, vm->os_text);
    ob_put(&b, "</vbox:OSType>\n    </OperatingSystemSection>\n"
               "    <VirtualHardwareSection>\n      <Info>Virtual hardware requirements for a virtual machine</Info>\n"
               "      <System>\n        <vssd:ElementName>Virtual Hardware Family</vssd:ElementName>\n"
               "        <vssd:InstanceID>0</vssd:InstanceID>\n        <vssd:VirtualSystemIdentifier>");
    ob_text(&b, vm->name);
    ob_put(&b, "</vssd:VirtualSystemIdentifier>\n        <vssd:VirtualSystemType>vmx-14</vssd:VirtualSystemType>\n      </System>\n");
    /* the rasd elements in the schema's (alphabetical) order */
    int id = 1;
    char t[64];
    int cpus = vm->cpus > 0 ? vm->cpus : 1;
    snprintf(t, sizeof t, "%d virtual CPU%s", cpus, cpus == 1 ? "" : "s");
    ox_item_head(&b);
    ox_rasd(&b, "Caption", t);
    ox_rasd(&b, "Description", "Number of virtual CPUs");
    ox_rasd(&b, "ElementName", t);
    ox_rasd_n(&b, "InstanceID", (unsigned)id++);
    ox_rasd_n(&b, "ResourceType", 3);
    ox_rasd_n(&b, "VirtualQuantity", (unsigned)cpus);
    ob_put(&b, "      </Item>\n");
    snprintf(t, sizeof t, "%llu MB of memory", (unsigned long long)vm->ram_mb);
    ox_item_head(&b);
    ox_rasd(&b, "AllocationUnits", "byte * 2^20");
    ox_rasd(&b, "Caption", t);
    ox_rasd(&b, "Description", "Memory Size");
    ox_rasd(&b, "ElementName", t);
    ox_rasd_n(&b, "InstanceID", (unsigned)id++);
    ox_rasd_n(&b, "ResourceType", 4);
    ox_rasd_n(&b, "VirtualQuantity", vm->ram_mb);
    ob_put(&b, "      </Item>\n");
    /* the controllers the drives sit on: one of each kind */
    static const char *const kname[OX_KINDS] = { "ideController0", "sataController0", "nvmeController0" };
    static const char *const kdesc[OX_KINDS] = { "IDE Controller", "SATA Controller", "NVMe Controller" };
    static const char *const ksub[OX_KINDS] = { "PIIX4", "vmware.sata.ahci", "vmware.nvme.controller" };
    static const int ktype[OX_KINDS] = { 5, 20, 20 };
    int kid[OX_KINDS] = { 0 }, kat[OX_KINDS] = { 0 };
    for (int i = 0; i < vm->ndisk; i++) {
        int k = ox_kind(&vm->disk[i]);
        if (kid[k]) continue;
        kid[k] = id;
        ox_item_head(&b);
        ox_rasd_n(&b, "Address", 0);
        ox_rasd(&b, "Caption", kname[k]);
        ox_rasd(&b, "Description", kdesc[k]);
        ox_rasd(&b, "ElementName", kname[k]);
        ox_rasd_n(&b, "InstanceID", (unsigned)id++);
        ox_rasd(&b, "ResourceSubType", ksub[k]);
        ox_rasd_n(&b, "ResourceType", (unsigned)ktype[k]);
        ob_put(&b, "      </Item>\n");
    }
    for (int i = 0, nd = 0, nc = 0; i < vm->ndisk; i++) {
        const OvfDisk *d = &vm->disk[i];
        int k = ox_kind(d);
        snprintf(t, sizeof t, d->cdrom ? "cdrom%d" : "disk%d", d->cdrom ? ++nc : ++nd);
        ox_item_head(&b);
        ox_rasd_n(&b, "AddressOnParent", (unsigned)kat[k]++);
        if (d->cdrom) ox_rasd(&b, "AutomaticAllocation", "false");
        ox_rasd(&b, "Caption", t);
        ox_rasd(&b, "Description", d->cdrom ? "CD-ROM Drive" : "Disk Image");
        ox_rasd(&b, "ElementName", t);
        if (!d->cdrom) ob_put(&b, "        <rasd:HostResource>ovf:/disk/vmdisk%d</rasd:HostResource>\n", i + 1);
        ox_rasd_n(&b, "InstanceID", (unsigned)id++);
        ox_rasd_n(&b, "Parent", (unsigned)kid[k]);
        ox_rasd_n(&b, "ResourceType", d->cdrom ? 15 : 17);
        ob_put(&b, "      </Item>\n");
    }
    for (int i = 0; i < vm->nnic; i++) {
        ox_item_head(&b);
        ox_rasd(&b, "AutomaticAllocation", "true");
        ox_rasd(&b, "Caption", "Ethernet adapter on 'NAT'");
        ox_rasd(&b, "Connection", "NAT");
        ox_rasd(&b, "ElementName", "Ethernet adapter on 'NAT'");
        ox_rasd_n(&b, "InstanceID", (unsigned)id++);
        ox_rasd(&b, "ResourceSubType", "E1000");   /* the card both VirtualBox and VMware have */
        ox_rasd_n(&b, "ResourceType", 10);
        ob_put(&b, "      </Item>\n");
    }
    if (vm->usb) {
        ox_item_head(&b);
        ox_rasd_n(&b, "Address", 0);
        ox_rasd(&b, "Caption", "usb");
        ox_rasd(&b, "Description", "USB Controller");
        ox_rasd(&b, "ElementName", "usb");
        ox_rasd_n(&b, "InstanceID", (unsigned)id++);
        ox_rasd_n(&b, "ResourceType", 23);
        ob_put(&b, "      </Item>\n");
    }
    if (vm->audio) {
        ox_item_head(&b);
        ox_rasd(&b, "AutomaticAllocation", "false");
        ox_rasd(&b, "Caption", "sound");
        ox_rasd(&b, "Description", "Sound Card");
        ox_rasd(&b, "ElementName", "sound");
        ox_rasd_n(&b, "InstanceID", (unsigned)id++);
        ox_rasd(&b, "ResourceSubType", "ensoniq1371");
        ox_rasd_n(&b, "ResourceType", 35);
        ob_put(&b, "      </Item>\n");
    }
    if (vm->efi) ob_put(&b, "      <vmw:Config ovf:required=\"false\" vmw:key=\"firmware\" vmw:value=\"efi\"/>\n");
    if (vm->efi && vm->secure_boot) ob_put(&b, "      <vmw:Config ovf:required=\"false\" vmw:key=\"uefi.secureBoot.enabled\" vmw:value=\"true\"/>\n");
    ob_put(&b, "    </VirtualHardwareSection>\n  </VirtualSystem>\n</Envelope>\n");
    return b.over ? 0 : b.at;
}

