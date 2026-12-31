/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ctl_disk.c - see ctl_disk.h. */
#include "ctl/ctl_disk.h"
#include "ctl/control.h"
#include "core/vm_crash.h"
#include "dev/dev_nvme.h"
#include "dev/dev_virtio_blk.h"
#include "disk/disk_grow.h"
#include "disk/disk_guard.h"
#include "disk/disk_resize.h"

typedef struct { Disk *d; int bus, unit; const char *file; } CdDisk;   /* bus HD_BUS_*; file: when the Disk has no path */

static const char *const cd_bus_names[] = { [HD_BUS_IDE] = "ide", [HD_BUS_AHCI] = "ahci", [HD_BUS_VIRTIO] = "virtio", [HD_BUS_NVME] = "nvme" };

/* The k-th hard disk (lock held): hd, then -drive's extras and the
 * attached ones. 0 = no more. */
static int cd_at(int k, CdDisk *c)
{
    if (hd.present && !k--) { *c = (CdDisk){ &hd, hd_bus(), 0, NULL }; return 1; }
    for (int i = 0; i < g_ndrives; i++) {
        const DriveCfg *g = &g_drives[i];
        if (!g->extra || g->cdrom || !g->disk || !g->disk->present || k--) continue;
        /* an extra virtio disk's unit counts from 0; virtio0 is hd's place */
        *c = (CdDisk){ g->disk, g->bus, g->unit + (g->bus == HD_BUS_VIRTIO), g->file };
        return 1;
    }
    return 0;
}

static void cd_place(const CdDisk *c, char *out, size_t n) { snprintf(out, n, "%s%d", cd_bus_names[c->bus], c->unit); }

static void cd_name(const CdDisk *c, char *out, size_t n)
{
    const char *p = c->d->path ? c->d->path : c->file ? c->file : "?", *b = p;
    for (const char *s = p; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    snprintf(out, n, "%s", b);
    for (char *s = out; *s; s++) if ((unsigned char)*s < 0x20 || *s == 0x7F) *s = '?';
}

/* Why this disk never grows while the machine runs, or NULL */
static const char *cd_fixed(const CdDisk *c)
{
    if (c->d->ro) return "it is read-only";
    if (c->bus == HD_BUS_NVME || c->bus == HD_BUS_VIRTIO) return NULL;
    if (c->d == &hd) return "a SATA or IDE disk cannot tell the guest a new size while it is in use: power the VM off and change the size then, "
                            "or put the disk on NVMe or virtio-blk";
    return "a SATA or IDE disk cannot tell the guest a new size while it is in use: power the VM off and change the size then";
}

int ctl_disks(CtlDiskInfo *out, int max)
{
    int n = 0;
    CdDisk c;
    LOCK();
    for (; n < max && cd_at(n, &c); n++) {
        CtlDiskInfo *o = &out[n];
        if (c.d == &hd) snprintf(o->id, sizeof o->id, "hd");
        else cd_place(&c, o->id, sizeof o->id);
        snprintf(o->bus, sizeof o->bus, "%s", cd_bus_names[c.bus]);
        o->bytes = c.d->nsec * 512;
        o->why = cd_fixed(&c);
        o->brief = !o->why ? NULL : c.d->ro ? "read-only" : "SATA or IDE: only while the VM is off";
        cd_name(&c, o->name, sizeof o->name);
    }
    UNLOCK();
    return n;
}

/* The disk named id (lock held); 0 = none */
static int cd_find(const char *id, CdDisk *c)
{
    char p[12];
    for (int k = 0; cd_at(k, c); k++) {
        cd_place(c, p, sizeof p);
        if (!strcmp(id, p) || (c->d == &hd && !strcmp(id, "hd"))) return 1;
    }
    return 0;
}

#define CD_EXTEND "then extend the partition in the guest (Windows: Disk Management; Linux: growpart, then resize2fs or the file system's own tool)"

/* Lock held. */
static int cd_grow(const char *id, uint64_t bytes, char *msg, size_t msgn)
{
    CdDisk c;
    char name[256], why[700];
    if (ctl_snapshot_busy()) return snprintf(msg, msgn, "a snapshot is being taken or loaded; try again"), 0;
    if (vm_crashed) return snprintf(msg, msgn, "the machine crashed: reset it first"), 0;
    if (!cd_find(id, &c)) return snprintf(msg, msgn, "no such disk (disk list names them)"), 0;
    cd_name(&c, name, sizeof name);
    const char *fixed = cd_fixed(&c);
    if (fixed) return snprintf(msg, msgn, "%s: %s", name, fixed), 0;
    uint64_t was = c.d->nsec * 512;
    if (bytes == was) return snprintf(msg, msgn, "%s %s is %llu MB already", id, name, (unsigned long long)(was >> 20)), 1;
    if (bytes < was) return snprintf(msg, msgn, "%s is %llu MB: disks are made larger, never smaller", name, (unsigned long long)(was >> 20)), 0;
    if (disk_hold) return snprintf(msg, msgn, "the machine is held for a disk (stat says why): resume it first"), 0;
    if (c.d->unlocked_io) return snprintf(msg, msgn, "%s is being flushed; try again", name), 0;
    why[0] = 0;
    if (!disk_grow_live(c.d, bytes, why, sizeof why)) return snprintf(msg, msgn, "%s: %s", name, why), 0;
    disk_note_ids(c.d);   /* disk_reopen() knows a raw image by its size too */
    /* the INT 13h geometry (hd_geom()) stays until the next start: a guest
     * using it must not see it change */
    int told = c.bus == HD_BUS_NVME ? nvme_disk_grown() : vblk_disk_grown(c.d);
    snprintf(msg, msgn, "%s %s is %llu MB (was %llu MB); %s", id, name, (unsigned long long)(bytes >> 20), (unsigned long long)(was >> 20),
             told ? "the guest is told: " CD_EXTEND
                  : "the guest runs no driver that listens for it: it sees the new size after a rescan or its next start, " CD_EXTEND);
    return 1;
}

int ctl_disk_grow(const char *id, const char *size, char *msg, size_t msgn)
{
    uint64_t bytes;
    char m[1100];
    if (!disk_resize_parse(size, &bytes))
        return snprintf(msg, msgn, "disk grow: SIZE is a number of MB, or with M, G or T (40G), at most 16T"), 0;
    LOCK();
    int ok = cd_grow(id, bytes, m, sizeof m);
    UNLOCK();
    snprintf(msg, msgn, "%s%s", ok ? "disk: " : "disk grow: ", m);
    return ok;
}
