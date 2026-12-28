/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk.c - vslbench64's disk tests, through the benchmark OS's own drivers
 * (blk.c: AHCI, NVMe, virtio-blk), so every VM is measured through the
 * same guest driver and the difference is the VM's own disk path.
 *
 *   disk_rd4k_qd1   us    a 4 KB read at a random place, queue depth 1
 *   disk_rd4k_iops  IOPS  the same run as reads per second
 *   disk_wr4k_flush us    a 4 KB write at a random place, then a flush
 *   disk_seq_rd     MB/s  sequential reads of 1 MB (or the largest the
 *                         controller takes)
 *   disk_seq_wr     MB/s  sequential writes of the same size, the flush at
 *                         the end included
 *   disk_doorbell   ns    one doorbell write with no new request (one exit
 *                         to the controller's emulation)
 *
 * Safety: the tests run only on a disk whose first sector carries the
 * marker `vslbench-host -make-disk` wrote (diskmark.h); every other disk
 * is left alone after its first sector was read, and the reason is in the
 * disk_skipped env line. On the marked disk only the test area and the
 * fill record are written (dio() refuses anything else); its first 4 KB,
 * with the marker, never. Reads stay on the marked disk too.
 *
 * The test area (at most AREA_MAX of it) is written through once before
 * measuring: a growing image (.vdi, .vmdk, a sparse file) is slower on its
 * first write to a block. The fill record then remembers it, so a later
 * run of the same disk does not write it again.
 */
#include "kernel.h"
#include "blk.h"
#include "diskmark.h"

#define AREA_MAX (1ULL << 30)       /* the part of the test area the tests use */

static struct blk_info bi;
static struct dm_marker mk;
static int disk_ok;
static char disk_why[64] = "no test disk";
static char skipped[480];
static uint64_t region;             /* bytes of the test area in use, from area_off */
static uint32_t seq_bytes;
static uint64_t fill_bytes;
static double fill_s = -1;
static int fill_was_done;
static double rd4k_us = B_NAV;
static uint64_t rng;

static double na(const char *why) { b_snprintf(b_note, sizeof b_note, "%s", why); return B_NAV; }
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static int pick(const struct blk_info *b, const uint8_t *first, char *why, unsigned whyn)
{
    const char *w;
    struct dm_marker m;
    if (b->sector != 512 && b->sector != 4096) { b_snprintf(why, whyn, "sector size"); return 0; }
    uint64_t dev_bytes = b->sectors >> 52 ? ~0ULL : b->sectors * b->sector;   /* no wrap on a wild size */
    if (dm_parse(first, dev_bytes, &m, &w)) { b_snprintf(why, whyn, "%s", w); return 0; }
    if (m.area_off % b->sector || m.area_len % b->sector) { b_snprintf(why, whyn, "marker: area not sector aligned"); return 0; }
    mk = m;
    return 1;
}

/* bytes at byte offset off, to or from blk_buf(): the only way this file
 * reaches the disk. A write outside the test area and the fill record is
 * refused, whatever the caller asked. */
static int dio(int write, uint64_t off, uint32_t bytes)
{
    if (!disk_ok || !bytes || off % bi.sector || bytes % bi.sector || bytes > bi.max_xfer) return -1;
    int in_area = off >= mk.area_off && off - mk.area_off < mk.area_len && bytes <= mk.area_len - (off - mk.area_off);
    int is_fill = off == DM_FILL_OFF && bytes == 4096;
    if (write ? !(in_area || is_fill) : !(in_area || is_fill || (off == 0 && bytes == bi.sector))) return -1;
    return blk_io(write, off / bi.sector, bytes / bi.sector);
}

static void pattern(uint8_t *p, uint32_t n)
{
    uint64_t x = mk.id | 1;
    for (uint32_t i = 0; i + 8 <= n; i += 8) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        memcpy(p + i, &x, 8);
    }
}

/* the test area written through once (bp_try runs it, a fault or a hang ends it) */
static void fill(void *arg)
{
    (void)arg;
    uint8_t *b = blk_buf();
    if (dio(0, DM_FILL_OFF, 4096)) { b_snprintf(disk_why, sizeof disk_why, "reading the fill record failed"); disk_ok = 0; return; }
    uint64_t done = dm_fill_parse(b, &mk);
    if (done >= region) { fill_was_done = 1; return; }
    kprintf("disk: writing the test area through once (%llu MB)...\n", (unsigned long long)((region - done) >> 20));
    pattern(b, seq_bytes);
    uint64_t t0 = rdtsc(), start = done;
    for (uint64_t off = done; off < region; off += seq_bytes) {
        uint32_t n = region - off < seq_bytes ? (uint32_t)(region - off) : seq_bytes;
        if (dio(1, mk.area_off + off, n)) { b_snprintf(disk_why, sizeof disk_why, "write failed while filling"); disk_ok = 0; return; }
    }
    if (blk_flush()) { b_snprintf(disk_why, sizeof disk_why, "flush failed while filling"); disk_ok = 0; return; }
    fill_s = (double)(rdtsc() - t0) / tsc_hz;
    fill_bytes = region - start;
    kmemset(b, 0, 4096);
    dm_fill_make(b, mk.id, region);
    if (dio(1, DM_FILL_OFF, 4096) || blk_flush()) { b_snprintf(disk_why, sizeof disk_why, "writing the fill record failed"); disk_ok = 0; }
}

static void disk_up(void *arg)
{
    (void)arg;
    int r = blk_find(&bi, pick, skipped, sizeof skipped);
    size_t k = 0;
    while (k < sizeof skipped && skipped[k]) k++;
    if (k >= 2 && skipped[k - 2] == ';') skipped[k - 2] = 0;    /* the last entry's "; " */
    if (r) {
        b_snprintf(disk_why, sizeof disk_why, "%s", bi.ven ? "no marked test disk" : "no disk controller");
        if (!skipped[0]) b_snprintf(skipped, sizeof skipped, "no disks");
        return;
    }
    disk_ok = 1;
    region = mk.area_len < AREA_MAX ? mk.area_len : AREA_MAX;
    seq_bytes = bi.max_xfer;
    rng = rdtsc() | 1;
}

/* a random 4 KB-aligned offset in the region */
static uint64_t rnd_off(void) { return mk.area_off + (rnd() % (region / 4096)) * 4096; }

static double t_rd4k(const btest *t)
{
    (void)t;
    if (!disk_ok) return na(disk_why);
    uint64_t n = 0, end = rdtsc() + (uint64_t)(tsc_hz * b_seconds), t0 = rdtsc();
    while (rdtsc() < end || n < 16) {
        if (dio(0, rnd_off(), 4096)) return na("read failed");
        n++;
    }
    rd4k_us = (double)(rdtsc() - t0) / tsc_hz * 1e6 / (double)n;
    return rd4k_us;
}
static double t_iops(const btest *t)
{
    (void)t;
    if (!disk_ok) return na(disk_why);
    return rd4k_us > 0 ? 1e6 / rd4k_us : na("the read test failed");
}

static double t_wr4k(const btest *t)
{
    (void)t;
    if (!disk_ok) return na(disk_why);
    uint8_t *b = blk_buf();
    pattern(b, 4096);
    uint64_t n = 0, end = rdtsc() + (uint64_t)(tsc_hz * b_seconds), t0 = rdtsc();
    while (rdtsc() < end || n < 8) {
        memcpy(b, &n, 8);                                        /* never the same block twice */
        if (dio(1, rnd_off(), 4096)) return na("write failed");
        if (blk_flush()) return na("flush failed");
        n++;
    }
    return (double)(rdtsc() - t0) / tsc_hz * 1e6 / (double)n;
}

static double seq(int write)
{
    if (!disk_ok) return na(disk_why);
    uint8_t *b = blk_buf();
    if (write) pattern(b, seq_bytes);
    uint64_t bytes = 0, off = 0, end = rdtsc() + (uint64_t)(tsc_hz * b_seconds), t0 = rdtsc();
    while (rdtsc() < end || bytes < 4 * (uint64_t)seq_bytes) {
        if (off + seq_bytes > region) off = 0;
        if (dio(write, mk.area_off + off, seq_bytes)) return na(write ? "write failed" : "read failed");
        if (write) b[0]++;
        off += seq_bytes;
        bytes += seq_bytes;
    }
    if (write && blk_flush()) return na("flush failed");
    return (double)bytes / ((double)(rdtsc() - t0) / tsc_hz) / 1e6;
}
static double t_seq_rd(const btest *t) { (void)t; return seq(0); }
static double t_seq_wr(const btest *t) { (void)t; return seq(1); }

static uint64_t f_door(void *c, uint64_t n) { (void)c; blk_doorbell(n); return 0; }
static double t_door(const btest *t)
{
    (void)t;
    if (!disk_ok) return na(disk_why);
    double r = b_rate(f_door, 0, b_seconds);
    return r > 0 ? 1e9 / r : B_NAV;
}

void run_disk_tests(void)
{
    static const btest list[] = {
        { "disk_rd4k_qd1",   "us",   t_rd4k, 0, 0 },
        { "disk_rd4k_iops",  "IOPS", t_iops, 0, 0 },
        { "disk_wr4k_flush", "us",   t_wr4k, 0, 0 },
        { "disk_seq_rd",     "MB/s", t_seq_rd, 0, 0 },
        { "disk_seq_wr",     "MB/s", t_seq_wr, 0, 0 },
        { "disk_doorbell",   "ns",   t_door, 0, 0 },
    };
    char why[64];
    if (bp_try(disk_up, 0, 120, why, sizeof why)) { b_snprintf(disk_why, sizeof disk_why, "disk setup: %s", why); disk_ok = 0; }
    if (disk_ok && bp_try(fill, 0, 900, why, sizeof why)) { b_snprintf(disk_why, sizeof disk_why, "filling: %s", why); disk_ok = 0; }
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_run(&list[i]);
    if (disk_ok) {
        b_env("disk_ctrl", "%s %04x:%04x at %s driver %s", bi.ctrl, bi.ven, bi.dev, bi.where, bi.driver);
        b_env("disk_model", "%s", bi.model);
        b_env("disk_capacity", "%llu MB, %u-byte sectors", (unsigned long long)(bi.sectors * bi.sector >> 20), bi.sector);
        b_env("disk_area", "%llu MB used of %llu MB at %llu MB, id %016llx", (unsigned long long)(region >> 20),
              (unsigned long long)(mk.area_len >> 20), (unsigned long long)(mk.area_off >> 20), (unsigned long long)mk.id);
        b_env("disk_req", "sequential %u KB, random 4 KB, queue depth 1, polled, %s flush; register accesses per request %s",
              seq_bytes >> 10, bi.flush ? "with" : "no", bi.regs_per_req ? (bi.regs_per_req == 1 ? "1" : "2") : "polled");
        if (fill_was_done) b_env("disk_fill", "done by an earlier run");
        else if (fill_s >= 0) b_env("disk_fill", "%llu MB in %.2f s", (unsigned long long)(fill_bytes >> 20), fill_s);
    } else
        b_env("disk_ctrl", "none (%s)", disk_why);
    if (skipped[0]) {
        b_env("disk_skipped", "%s", skipped);                    /* cut at 127 characters there; in full here: */
        kprintf("disk: skipped: %s\n", skipped);
    }
}
