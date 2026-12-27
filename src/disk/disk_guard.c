/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_guard.c - see disk_guard.h. */
#include "disk/disk_guard.h"
#include "disk/drives.h"
#include "disk/disk_vdi.h"

#define DG_CHECK_NS     2000000000ull   /* -disk-reserve: look at most every 2 s ... */
#define DG_CHECK_BYTES  (64ull << 20)   /* ... or every 64 MB written */
#define DG_RETRY_NS     5000000000ull   /* a held write is tried again every 5 s */
#define DG_SPACE_NS     2000000000ull   /* held below the reserve: free space looked at every 2 s */
#define DG_RETELL_NS    60000000000ull  /* the message again on the console once a minute */
#define DG_MAX_RETRY    8

int g_werror_stop = 1;
uint64_t g_disk_reserve = 2048ull << 20;
volatile int disk_hold;
volatile unsigned disk_hold_gen;

static void (*dg_retry[DG_MAX_RETRY])(void);
static int dg_nretry;
static char dg_msg[768];
static char dg_path[512];        /* the image the hold is about (free space looked at there) */
static uint64_t dg_next_retry, dg_next_look, dg_told_at;
static int dg_retry_now;         /* resume asked: retry at the next look */
static int dg_floor_off;         /* resumed below the reserve: no reserve pause until it is met again */
static int dg_retrying;          /* inside the retry functions */
static Disk *dg_gone[8];         /* disks whose drive went away: opened again before the retries */
static int dg_ngone;

/* writes to an in-memory overlay (disk_vdi.c) never reach the host drive */
static int dg_in_memory(const Disk *d) { return d->vdi && d->vdi->mem; }

int disk_guard_option(int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (!strcmp(a, "-werror") && *i + 1 < argc) {
        const char *v = argv[++*i];
        if (!strcmp(v, "stop")) g_werror_stop = 1;
        else if (!strcmp(v, "report")) g_werror_stop = 0;
        else die("-werror takes stop or report, not %s", v);
        return 1;
    }
    if (!strcmp(a, "-disk-reserve") && *i + 1 < argc) {
        const char *v = argv[++*i];
        char *end;
        unsigned long long mb = strtoull(v, &end, 10);
        if (!*v || *end || mb > (1ull << 30)) die("-disk-reserve takes a size in MB (0 = off), not %s", v);
        g_disk_reserve = mb << 20;
        return 1;
    }
    return 0;
}

static void dg_mb(char *out, size_t n, uint64_t b)
{
    if (b == UINT64_MAX) snprintf(out, n, "unknown");
    else if (b >= (10ull << 30)) snprintf(out, n, "%.1f GB", (double)b / (1024.0 * 1024 * 1024));
    else snprintf(out, n, "%llu MB", (unsigned long long)(b >> 20));
}

void disk_guard_start(void)
{
    for (int k = 0; ; k++) {   /* every writable disk: -hda and -drive's (disk/drives.h) */
    Disk *d = drive_writable(k);
    if (!d) return;
    if (!d->path || !g_disk_reserve || dg_in_memory(d)) continue;
    char vol[512], f[32], r[32];
    uint64_t fr = host_free_space(d->path, vol, sizeof vol);
    if (fr == UINT64_MAX || fr >= g_disk_reserve) continue;
    dg_mb(f, sizeof f, fr); dg_mb(r, sizeof r, g_disk_reserve);
    fprintf(stderr, "vslop: note: %s has %s free, less than the %s kept free for the host (-disk-reserve);\n"
            "  the machine pauses at its first disk write until there is. Free space there, or lower -disk-reserve.\n",
            vol, f, r);
    }
}

int disk_guard_msg(char *out, size_t n)
{
    if (!disk_hold) return 0;
    snprintf(out, n, "%s", dg_msg);
    return 1;
}

void disk_hold_register(void (*retry)(void))
{
    for (int i = 0; i < dg_nretry; i++) if (dg_retry[i] == retry) return;
    if (dg_nretry < DG_MAX_RETRY) dg_retry[dg_nretry++] = retry;
}

/* Start a hold (lock held). */
static void dg_hold(int why, const Disk *d, const char *text)
{
    snprintf(dg_path, sizeof dg_path, "%s", d->path ? d->path : "");
    snprintf(dg_msg, sizeof dg_msg, "%s", text);
    uint64_t now = host_ns();
    dg_next_retry = now + DG_RETRY_NS;
    dg_next_look = now + DG_SPACE_NS;
    disk_hold_gen++;
    if (!dg_retrying || now - dg_told_at >= DG_RETELL_NS) {
        fprintf(stderr, "vslop: PAUSED: %s\n", dg_msg);
        dg_told_at = now;
    }
    disk_hold = why;
    kick();   /* CPU 0 to its stopping point; it stops the others (control.c) */
}

int disk_guard_may_write(Disk *d, uint64_t bytes)
{
    if (disk_hold && !dg_retrying) return 0;   /* the machine is held: so is every other write */
    if (!g_disk_reserve || !d->path || dg_in_memory(d)) return 1;
    uint64_t now = host_ns();
    d->fs_bytes += bytes;
    if (d->fs_at && now - d->fs_at < DG_CHECK_NS && d->fs_bytes < DG_CHECK_BYTES) return 1;
    d->fs_at = now ? now : 1;
    d->fs_bytes = 0;
    char vol[512], f[32], r[32], t[768];
    uint64_t fr = host_free_space(d->path, vol, sizeof vol);
    if (fr == UINT64_MAX || fr >= g_disk_reserve) { dg_floor_off = 0; return 1; }
    if (dg_floor_off) return 1;
    dg_mb(f, sizeof f, fr); dg_mb(r, sizeof r, g_disk_reserve);
    snprintf(t, sizeof t, "host drive %s has %s free, less than the %s kept free (-disk-reserve), writing %s: "
             "free space there and the machine resumes by itself (or `resume` on the control port to go on anyway)",
             vol, f, r, d->path);
    dg_hold(DG_SPACE, d, t);
    return 0;
}

int disk_guard_may_read(void) { return disk_hold != DG_GONE || dg_retrying; }

int disk_guard_failed(Disk *d, int k, int can_hold)
{
    if (k == HOST_IO_GONE && g_werror_stop && can_hold) {
        char t[768];
        int i;
        for (i = 0; i < dg_ngone && dg_gone[i] != d; i++) {}
        if (i == dg_ngone && dg_ngone < (int)(sizeof dg_gone / sizeof dg_gone[0])) dg_gone[dg_ngone++] = d;
        snprintf(t, sizeof t, "the drive holding %s is not answering (removed or disconnected?): plug it back in "
                 "(the same drive letter) and the machine resumes by itself within seconds; the guest sees no error",
                 d->path ? d->path : "the disk image");
        dg_hold(DG_GONE, d, t);
        return 1;
    }
    char vol[512], t[768];
    const char *p = d->path ? d->path : "the disk image";
    host_free_space(p, vol, sizeof vol);
    if (!g_werror_stop || !can_hold) {
        /* -werror report, or a write that cannot wait (INT 13h, an ATA flush): the
         * guest's error; said on the console, the machine runs on */
        static unsigned told;
        if (++told <= 10 || !(told % 1000))
            fprintf(stderr, "vslop: %s writing %s: the guest gets a disk error (%s) [%u so far]%s\n",
                    k == HOST_IO_FULL ? "host disk full" : "host write error", p,
                    !g_werror_stop ? "-werror report" : "this request cannot wait", told,
                    k == HOST_IO_FULL ? "; free space on the host" : "");
        return 0;
    }
    if (k == HOST_IO_FULL)
        snprintf(t, sizeof t, "host disk full writing %s: free space on %s, then the machine resumes by itself "
                 "within seconds (or `resume` on the control port)", p, vol);
    else
        snprintf(t, sizeof t, "host write error writing %s (on %s): vslop retries it every few seconds "
                 "(or `resume` on the control port); the guest sees no error", p, vol);
    dg_hold(k == HOST_IO_FULL ? DG_FULL : DG_ERROR, d, t);
    return 1;
}

/* Disks whose drive went away: open their files again (disk_reopen()).
 * 1 = all answer; 0 = not yet (held on; a file that is not the same one
 * says so). */
static int dg_reopen_all(void)
{
    while (dg_ngone) {
        char why[768] = "";
        int r = disk_reopen(dg_gone[0], why, sizeof why);
        if (r <= 0) {
            uint64_t now = host_ns();
            if (why[0] && strcmp(why, dg_msg)) {   /* back but not ready, or a different file: say so, stay held */
                snprintf(dg_msg, sizeof dg_msg, "%s", why);
                disk_hold_gen++;
                fprintf(stderr, "vslop: PAUSED: %s\n", dg_msg);
                dg_told_at = now;
            }
            dg_next_retry = now + DG_RETRY_NS;
            return 0;
        }
        memmove(dg_gone, dg_gone + 1, (size_t)--dg_ngone * sizeof dg_gone[0]);
    }
    return 1;
}

/* Every held command again; the hold ends unless one of them fails anew. */
static void dg_retry_all(void)
{
    if (disk_hold == DG_GONE && !dg_reopen_all()) return;
    int was = disk_hold;
    disk_hold = DG_RUN;
    dg_retrying = 1;
    for (int i = 0; i < dg_nretry; i++) {
        dg_retry[i]();
        if (disk_hold) break;
    }
    dg_retrying = 0;
    if (disk_hold) return;   /* failed again: dg_hold() set the next try */
    disk_hold_gen++;
    fprintf(stderr, "vslop: resumed: %s\n", was == DG_GONE ? "the drive is back; the held disk commands went through"
                                           : was == DG_SPACE ? "the held disk write went through (below the reserve)"
                                           : "the held disk write went through");
}

void disk_guard_park(void)
{
    if (!disk_hold) return;
    uint64_t now = host_ns();
    if (dg_retry_now) { dg_retry_now = 0; dg_retry_all(); return; }
    if (disk_hold == DG_SPACE) {
        if (now < dg_next_look) return;
        dg_next_look = now + DG_SPACE_NS;
        uint64_t fr = host_free_space(dg_path, NULL, 0);
        if (fr == UINT64_MAX || fr >= g_disk_reserve) dg_retry_all();
        return;
    }
    if (now >= dg_next_retry) dg_retry_all();
}

void disk_guard_resume(void)
{
    if (!disk_hold) return;
    if (disk_hold == DG_SPACE) {
        dg_floor_off = 1;
        fprintf(stderr, "vslop: resumed below the disk reserve: no reserve pause until there is %llu MB free again\n",
                (unsigned long long)(g_disk_reserve >> 20));
    }
    dg_retry_now = 1;
    kick();
}

/* vslop -compact IMAGE (the VM stopped): a VDI is rewritten in place
 * without its unused and all-zero blocks (vdi_compact()); a raw image gets
 * every all-zero, 4 KB-aligned run punched out (made sparse), which gives
 * the space back without changing what it reads. Prints the sizes before
 * and after. 1 = done. */
int disk_compact(const char *path)
{
    if (vdi_compact(path)) return 1;
    HostFile f;
    int ro = 0;
    if (!host_open(&f, path, 1, &ro)) die("cannot open %s%s", path, host_open_why(ro));
    if (ro) die("%s: cannot open it for writing", path);
    uint64_t size = host_size(f), before = host_alloc_size(f), run0 = 0, runs = 0, freed = 0;
    int inrun = 0;
    const uint32_t chunk = 1u << 20, page = 4096;
    uint8_t *b = (uint8_t *)malloc(chunk);
    if (!b) die("out of memory");
    int last_percent = -1;
    for (uint64_t off = 0; off < size; off += chunk) {
        int percent = (int)(100.0 * off / size);
        if (percent != last_percent) {
            fprintf(stderr, "\rScanning raw disk %d%%", percent);
            last_percent = percent;
        }
        uint32_t n = size - off < chunk ? (uint32_t)(size - off) : chunk;
        if (!host_pread(f, off, b, n)) die("%s: cannot read at %llu", path, (unsigned long long)off);
        for (uint32_t p = 0; p < n; p += page) {
            uint32_t k = n - p < page ? n - p : page, i = 0;
            while (i < k && !b[p + i]) i++;
            int zero = i == k && k == page;
            if (zero && !inrun) { inrun = 1; run0 = off + p; }
            if (!zero && inrun) {
                inrun = 0;
                if (host_punch(f, run0, off + p - run0)) { runs++; freed += off + p - run0; }
                else { int e = host_io_error(); if (!runs) die("%s: the file system cannot punch holes (%s)", path, e == HOST_IO_FULL ? "drive full" : "not supported"); }
            }
        }
    }
    fprintf(stderr, "\rScanning raw disk 100%%\n");
    if (inrun && host_punch(f, run0, size / page * page - run0)) { runs++; freed += size / page * page - run0; }
    host_io_error();
    host_flush(f);
    uint64_t after = host_alloc_size(f);
    printf("vslop: %s: %llu runs of zeros (%llu MB) made sparse; on the drive %llu -> %llu bytes (file size %llu, unchanged)\n",
           path, (unsigned long long)runs, (unsigned long long)(freed >> 20), (unsigned long long)before,
           (unsigned long long)after, (unsigned long long)size);
    free(b);
    host_close(f);
    return 1;
}
