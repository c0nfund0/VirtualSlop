/* SPDX-License-Identifier: GPL-3.0-or-later */
/* drives.c - see drives.h. */
#include "disk/drives.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DriveCfg g_drives[DRIVE_MAX];
int g_ndrives;
static Disk drive_disk[DRIVE_MAX];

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
