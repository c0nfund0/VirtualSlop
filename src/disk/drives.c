/* SPDX-License-Identifier: GPL-3.0-or-later */
/* drives.c - see drives.h. */
#include "disk/drives.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx_host.h"
#include "dev/dev_pci.h"   /* g_ide: the IDE ports exist */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DriveCfg g_drives[DRIVE_MAX];
int g_ndrives;
static Disk drive_disk[DRIVE_MAX];
static int drive_hot_n;   /* attaches and detaches since start */

static int drive_bus_name(const char *s, size_t n)
{
    if (n == 3 && !memcmp(s, "ide", 3)) return HD_BUS_IDE;
    if ((n == 4 && !memcmp(s, "ahci", 4)) || (n == 4 && !memcmp(s, "sata", 4))) return HD_BUS_AHCI;
    if (n == 6 && !memcmp(s, "virtio", 6)) return HD_BUS_VIRTIO;
    if (n == 4 && !memcmp(s, "nvme", 4)) return HD_BUS_NVME;
    return -2;
}

/* one option (n bytes at s) into d: 1 = known and good, 0 = not an option,
 * -1 = an option with a bad value (err set) */
static int drive_opt(DriveCfg *d, const char *s, size_t n, char *err, size_t errn)
{
    if (n == 2 && !memcmp(s, "ro", 2)) { d->ro = 1; return 1; }
    if (n > 4 && !memcmp(s, "bus=", 4)) {
        int b = drive_bus_name(s + 4, n - 4);
        if (b < 0) { snprintf(err, errn, "-drive: bus=ide, ahci, virtio or nvme"); return -1; }
        d->bus = b;
        return 1;
    }
    if (n > 6 && !memcmp(s, "media=", 6)) {
        if (n - 6 == 4 && !memcmp(s + 6, "disk", 4)) d->cdrom = 0;
        else if (n - 6 == 5 && !memcmp(s + 6, "cdrom", 5)) d->cdrom = 1;
        else { snprintf(err, errn, "-drive: media=disk or cdrom"); return -1; }
        return 1;
    }
    return 0;
}

/* FILE[,opt...] or opt,...,file=FILE (QEMU's order: file= takes the rest).
 * A file name may hold commas: only known options are taken off its end. */
int drive_parse(const char *v, char *err, size_t errn)
{
    if (g_ndrives >= DRIVE_MAX) { snprintf(err, errn, "-drive: at most %d drives", DRIVE_MAX); return 0; }
    DriveCfg d;
    memset(&d, 0, sizeof d);
    d.bus = -1;
    const char *file = NULL;
    size_t fl = 0;
    const char *p = v;
    /* leading options, up to file= */
    for (;;) {
        if (!strncmp(p, "file=", 5)) { file = p + 5; fl = strlen(file); break; }
        const char *c = strchr(p, ',');
        size_t n = c ? (size_t)(c - p) : strlen(p);
        int r = drive_opt(&d, p, n, err, errn);
        if (r < 0) return 0;
        if (!r) break;                      /* not an option: FILE comes first */
        if (!c) { snprintf(err, errn, "-drive: no file (FILE or file=FILE)"); return 0; }
        p = c + 1;
    }
    if (!file) { file = p; fl = strlen(p); }
    /* trailing options */
    for (;;) {
        const char *c = NULL;
        for (size_t k = fl; k-- > 0; ) if (file[k] == ',') { c = file + k; break; }
        if (!c) break;
        int r = drive_opt(&d, c + 1, fl - (size_t)(c - file) - 1, err, errn);
        if (r < 0) return 0;
        if (!r) break;
        fl = (size_t)(c - file);
    }
    if (!fl) { snprintf(err, errn, "-drive: no file (FILE or file=FILE)"); return 0; }
    if (d.cdrom && d.bus == HD_BUS_VIRTIO) { snprintf(err, errn, "-drive: a CD goes on ide or ahci (virtio-blk is for disks)"); return 0; }
    if (d.cdrom && d.bus == HD_BUS_NVME) { snprintf(err, errn, "-drive: a CD goes on ide or ahci (NVMe is for disks)"); return 0; }
    char *f = (char *)malloc(fl + 1);
    if (!f) { snprintf(err, errn, "out of memory"); return 0; }
    memcpy(f, file, fl); f[fl] = 0;
    d.file = f;
    g_drives[g_ndrives++] = d;
    return 1;
}

int drive_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-drive")) return 0;
    if (*i + 1 >= argc) die("-drive needs a value: FILE[,bus=ide|ahci|virtio|nvme][,media=disk|cdrom][,ro]");
    char err[200];
    if (!drive_parse(argv[++*i], err, sizeof err)) die("%s", err);
    return 1;
}

/* ------------------------------------------------------------ placing */
static int cd_bus(void) { return ahci_has_disks() ? HD_BUS_AHCI : HD_BUS_IDE; }

/* Is AHCI port / IDE unit u taken by hd, cd or the tools CD? */
static int classic_at(int bus, int u)
{
    if (bus == HD_BUS_AHCI) {
        if (u == 0) return hd.present && hd_bus() == HD_BUS_AHCI;
        if (u == 1) return cd.present && ahci_has_disks();
        if (u == 2) return tools_cd.present && ahci_has_disks();
        return 0;
    }
    if (u == 0) return hd.present && hd_bus() == HD_BUS_IDE;
    if (u == 2) return cd.present && !ahci_has_disks();
    if (u == 3) return tools_cd.present && !ahci_has_disks();
    return 0;
}

void drives_open(void)
{
    static const char *const bus_nm[] = { "IDE", "AHCI", "virtio", "NVMe" };
    /* hd and cd first: their bus decides where the others may go */
    for (int i = 0; i < g_ndrives; i++) {
        DriveCfg *d = &g_drives[i];
        if (!d->cdrom && !hd.present) {
            if (!disk_open(&hd, d->file, !d->ro, 512)) die("cannot open %s", d->file);
            if (d->ro) hd.ro = 1;
            hd_geom(&hd);
            if (d->bus >= 0) g_hd_bus = d->bus;
            d->disk = &hd;
        } else if (d->cdrom && !cd.present && (d->bus < 0 || d->bus == cd_bus())) {
            if (!disk_open(&cd, d->file, 0, 2048)) die("cannot open %s", d->file);
            d->disk = &cd;
        }
    }
    int nvirt = 0, serial = 2;
    for (int i = 0; i < g_ndrives; i++) {
        DriveCfg *d = &g_drives[i];
        if (d->disk) continue;
        int bus = d->bus >= 0 ? d->bus : d->cdrom ? cd_bus() : hd_bus();
        /* the NVMe controller has one namespace, -hda's: another disk goes on AHCI */
        if (bus == HD_BUS_NVME && d->bus >= 0) die("-drive %s: bus=nvme is for the first disk only (-hda); this one can go on ahci, ide or virtio", d->file);
        if (bus == HD_BUS_NVME) bus = HD_BUS_AHCI;
        Disk *k = &drive_disk[i];
        if (!disk_open(k, d->file, !d->cdrom && !d->ro, d->cdrom ? 2048 : 512)) die("cannot open %s", d->file);
        if (d->ro) k->ro = 1;
        if (!d->cdrom) hd_geom(k);
        k->serial = serial++;
        d->disk = k; d->extra = 1; d->bus = bus; d->unit = -1;
        if (bus == HD_BUS_VIRTIO) {
            if (nvirt < DRIVE_VIRTIO_MAX) d->unit = nvirt++;
        } else {
            int n = bus == HD_BUS_AHCI ? 6 : 4;
            for (int u = 0; u < n && d->unit < 0; u++) {
                if (classic_at(bus, u)) continue;
                int taken = 0;
                for (int j = 0; j < i; j++)
                    if (g_drives[j].extra && g_drives[j].bus == bus && g_drives[j].unit == u) taken = 1;
                if (!taken) d->unit = u;
            }
        }
        if (d->unit < 0) die("-drive %s: no free place left on %s", d->file, bus_nm[bus]);
    }
}

int g_cd_drive = 1;
int cd_drive_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-cd-drive")) return 0;
    const char *v = *i + 1 < argc ? argv[*i + 1] : "";
    if (!strcmp(v, "off")) { g_cd_drive = 0; ++*i; }
    else { g_cd_drive = 1; if (!strcmp(v, "on")) ++*i; }
    return 1;
}

/* After drives_open(): extras keep the places they had before 0.7 (a
 * machine snapshot holds them), so the drive goes where none is and where
 * none will be put at the next start either - on AHCI the highest free
 * port (extras and hot-plugged disks fill from the lowest), on IDE the
 * secondary master, else its slave. */
void drives_cd_auto(void)
{
    cd_auto_unit = -1;
    if (!g_cd_drive || cd.drive || tools_cd.drive) return;
    int a, unit = -1;
    if (ahci_has_disks()) {
        for (int u = 5; u >= 1 && unit < 0; u--)
            if (!classic_at(HD_BUS_AHCI, u) && !drive_at(HD_BUS_AHCI, u, &a)) unit = u;
    } else if (g_ide) {
        for (int u = 2; u <= 3 && unit < 0; u++)
            if (!classic_at(HD_BUS_IDE, u) && !drive_at(HD_BUS_IDE, u, &a)) unit = u;
    } else return;   /* -profile secure without a CD: no controller for one */
    if (unit < 0) {
        fprintf(stderr, "vslop: no empty CD drive: every %s place holds a drive (give a disc with -cdrom)\n",
                ahci_has_disks() ? "AHCI" : "IDE");
        return;
    }
    cd.drive = 1;
    cd_auto_unit = unit;
}

Disk *drive_at(int bus, int unit, int *atapi)
{
    for (int i = 0; i < g_ndrives; i++) {
        const DriveCfg *d = &g_drives[i];
        if (d->extra && d->bus == bus && d->unit == unit) { *atapi = d->cdrom; return d->disk; }
    }
    return NULL;
}

Disk *drive_virtio(int k)
{
    for (int i = 0; i < g_ndrives; i++)
        if (g_drives[i].extra && g_drives[i].bus == HD_BUS_VIRTIO && g_drives[i].unit == k) return g_drives[i].disk;
    return NULL;
}

int drives_extra(void)
{
    int n = 0;
    for (int i = 0; i < g_ndrives; i++) n += g_drives[i].extra;
    return n;
}

Disk *drive_writable(int k)
{
    if (hd.present && !hd.ro && !k--) return &hd;
    for (int i = 0; i < g_ndrives; i++) {
        const DriveCfg *d = &g_drives[i];
        if (d->extra && !d->cdrom && !d->disk->ro && !k--) return d->disk;
    }
    return NULL;
}

/* ---------------------------------------------------------- snapshot
 * u8 count, then per extra drive in -drive order: u8 bus, u8 unit,
 * u8 cdrom, u64 sectors, u32 sector size. A load refuses a machine whose
 * extra drives differ in any of them (the contents are the images'). */
void snap_save_drives(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)drives_extra());
    for (int i = 0; i < g_ndrives; i++) {
        const DriveCfg *d = &g_drives[i];
        if (!d->extra) continue;
        snap_pu8(&b, (uint8_t)d->bus); snap_pu8(&b, (uint8_t)d->unit); snap_pu8(&b, (uint8_t)d->cdrom);
        snap_pu64(&b, d->disk->present ? d->disk->nsec : 0);
        snap_pu32(&b, d->disk->present ? d->disk->ssz : 0);
    }
    snap_section(out, SNAP_T_DRV, &b);
}
int snap_load_drives(SnapRd *r, int apply)
{
    (void)apply;   /* nothing to set: a check only */
    uint8_t n;
    if (!snap_gu8(r, &n)) return 0;
    if (n != drives_extra())
        return snap_fail("the snapshot was taken with %u extra drive(s) (-drive); this machine has %d", n, drives_extra());
    for (int i = 0, k = 0; i < g_ndrives; i++) {
        const DriveCfg *d = &g_drives[i];
        if (!d->extra) continue;
        uint8_t bus, unit, cdrom; uint64_t nsec; uint32_t ssz;
        if (!snap_gu8(r, &bus) || !snap_gu8(r, &unit) || !snap_gu8(r, &cdrom) || !snap_gu64(r, &nsec) || !snap_gu32(r, &ssz))
            return 0;
        k++;
        if (bus != d->bus || unit != d->unit || cdrom != d->cdrom)
            return snap_fail("extra drive %d (-drive %s) is not where the snapshot had it", k, d->file);
        if (nsec != (d->disk->present ? d->disk->nsec : 0) || ssz != (d->disk->present ? d->disk->ssz : 0))
            return snap_fail("extra drive %d (-drive %s) is not the disk the snapshot was taken with (%llu sectors there, "
                             "%llu here)", k, d->file, (unsigned long long)nsec, (unsigned long long)d->disk->nsec);
    }
    return 1;
}
const char *snap_drives_needed(void)
{
    return drives_extra() ? "the snapshot was made by vslop 0.2, which did not save -drive's extra drives; this machine "
                            "has them: take a new snapshot" : NULL;
}

/* ---------------------------------------------------------- hot-plug */
#define VDI_SIG_OFF 0x40
#define VDI_SIG     0xBEDA107Fu
/* Is the file f the file of an open disk of this machine? */
static int drive_in_use(const uint64_t id[2])
{
    const Disk *const fixed[] = { &hd, &cd, &tools_cd, &fd_user };
    for (size_t i = 0; i < sizeof fixed / sizeof *fixed; i++)
        if (fixed[i]->present && !fixed[i]->vdi && fixed[i]->fid_ok && !memcmp(fixed[i]->fid, id, 16)) return 1;
    for (int i = 0; i < g_ndrives; i++) {
        const Disk *k = g_drives[i].disk;
        if (g_drives[i].extra && k && k->present && !k->vdi && k->fid_ok && !memcmp(k->fid, id, 16)) return 1;
    }
    return 0;
}
int drive_hot_open(Disk *nd, const char *path, char *why, size_t n)
{
    memset(nd, 0, sizeof *nd);
    int ro = 0;
    if (!host_open(&nd->h, path, 1, &ro)) return snprintf(why, n, "cannot open it%s", host_open_why(ro)), 0;
    uint8_t sig[4];
    uint64_t size = host_size(nd->h);
    const char *bad = NULL;
    if (ro) bad = "it can only be read (a read-only file, or a frozen disk snapshot image)";
    else if (size < 512) bad = "it is smaller than one 512-byte sector";
    else if (host_pread(nd->h, VDI_SIG_OFF, sig, 4) && (sig[0] | sig[1] << 8 | sig[2] << 16 | (uint32_t)sig[3] << 24) == VDI_SIG)
        bad = "it is a VirtualBox image (VDI); only raw, VHD and VHDX images are attached while the machine runs";
    host_io_error();
    char vwhy[300];
    if (!bad) {   /* a VHD's or VHDX's disk is its contents (disk_vhd.h, disk_vhdx_host.h), as at a start */
        nd->ssz = 512;
        int k = vhdx_attach(nd, path, vwhy, sizeof vwhy);
        if (!k) k = vhd_attach(nd, path, vwhy, sizeof vwhy);
        if (k < 0) bad = vwhy;
    }
    if (!bad && !(nd->fid_ok = host_file_id(nd->h, nd->fid))) bad = "its file id cannot be read";
    LOCK();
    if (!bad && drive_in_use(nd->fid)) bad = "this machine has it open already";
    UNLOCK();
    size_t k = strlen(path) + 1;
    if (!bad && !(nd->path = (char *)malloc(k))) bad = "out of memory";
    if (bad) { snprintf(why, n, "%s", bad); vhd_detach(nd); vhdx_detach(nd); host_close(nd->h); memset(nd, 0, sizeof *nd); return 0; }
    memcpy(nd->path, path, k);
    nd->ssz = 512; nd->fsize = size; nd->present = 1;
    if (!nd->vhd && !nd->vhdx) nd->nsec = size / 512;
    hd_geom(nd);
    return 1;
}
int drive_hot_add(const Disk *nd, const char *file, char *why, size_t n)
{
    if (!ahci_has_disks() && hd_bus() != HD_BUS_AHCI) {
        int any = 0;
        for (int i = 0; i < g_ndrives; i++) any |= g_drives[i].extra && g_drives[i].bus == HD_BUS_AHCI;
        if (!any) return snprintf(why, n, "this machine has no AHCI controller (start it with -ahci or -bios)"), -1;
    }
    int slot = -1, port = -1;
    for (int i = 0; i < g_ndrives && slot < 0; i++) if (!g_drives[i].disk) slot = i;   /* one detached before */
    if (slot < 0 && g_ndrives < DRIVE_MAX) slot = g_ndrives;
    if (slot < 0) return snprintf(why, n, "this machine has %d drives already (the most)", DRIVE_MAX), -1;
    for (int u = 0; u < 6 && port < 0; u++) {
        if (classic_at(HD_BUS_AHCI, u)) continue;
        if (ahci_has_disks() && ((u == cd_unit(1) && cd.drive) || (u == 2 && tools_cd.drive))) continue;   /* an empty CD drive */
        int a, taken = drive_at(HD_BUS_AHCI, u, &a) != NULL;
        if (!taken) port = u;
    }
    if (port < 0) return snprintf(why, n, "no free AHCI port left"), -1;
    size_t k = strlen(file) + 1;
    char *f = (char *)malloc(k);
    if (!f) return snprintf(why, n, "out of memory"), -1;
    memcpy(f, file, k);
    drive_disk[slot] = *nd;
    drive_disk[slot].serial = 2 + slot;
    DriveCfg *d = &g_drives[slot];
    free((void *)d->file);   /* a detached drive's name */
    memset(d, 0, sizeof *d);
    d->file = f; d->bus = HD_BUS_AHCI; d->disk = &drive_disk[slot]; d->extra = 1; d->unit = port;
    if (slot == g_ndrives) g_ndrives++;
    drive_hot_n++;
    return port;
}
int drive_hot_remove(int port, Disk *old)
{
    memset(old, 0, sizeof *old);
    for (int i = 0; i < g_ndrives; i++) {
        DriveCfg *d = &g_drives[i];
        if (!d->extra || d->bus != HD_BUS_AHCI || d->unit != port || d->cdrom) continue;
        *old = *d->disk;
        memset(d->disk, 0, sizeof *d->disk);
        d->disk = NULL; d->extra = 0; d->unit = -1;
        drive_hot_n++;
        return 1;
    }
    return 0;
}
void drive_hot_close(Disk *old)
{
    if (!old->present) return;
    if (old->vdi) return;   /* a -drive VDI from the start: its reader cannot be closed; it stays open, unused */
    vhd_detach(old);
    vhdx_detach(old);
    host_close(old->h);
    free(old->path);
    memset(old, 0, sizeof *old);
}
int drives_hot_changed(void) { return drive_hot_n != 0; }
const char *drive_file_at(int bus, int unit)
{
    for (int i = 0; i < g_ndrives; i++)
        if (g_drives[i].extra && g_drives[i].bus == bus && g_drives[i].unit == unit) return g_drives[i].file;
    return NULL;
}
