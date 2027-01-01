// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_cd_drive.c - the empty CD drive every machine without one gets
 * (0.7, -cd-drive on: src/disk/drives.c drives_cd_auto()), no hypervisor:
 *
 *   - where it goes: AHCI the highest free port, IDE the secondary master
 *     (else its slave), past -drive's extras, which keep their places;
 *     none with -cd-drive off, with -cdrom or -guest-tools, without a
 *     controller (-profile secure), or with every place taken
 *   - the guest sees an ATAPI drive there; the control port's `cdrom`
 *     says empty, `cdrom insert tools` and a bare .iso name put a disc in
 *     (a path is still refused), `cdrom eject` takes it out; a disk
 *     attached while the machine runs does not take its port (AHCI)
 *   - machine snapshots (sections DSK0, ATA0, AHC0): one taken with the
 *     drive loads with it; one taken without it - an older vslop's, or
 *     -cd-drive off - loads and the drive goes (its disc closed); a disc
 *     in it or not when the snapshot was taken does not refuse the load
 *     and the guest is told of a change; a -cdrom drive is held to the
 *     snapshot as before
 *
 *   test_cd_drive DIR ide|ahci    (tests/test_cd_drive.sh, ASan+UBSan)
 */
#define STUB_OWN_FILES
#define STUB_OWN_SAVE
#include "control_stub.h"
#include <fcntl.h>
#include <sys/stat.h>

int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0 && rw) { fd = open(path, O_RDONLY | O_CLOEXEC); *ro = 1; }
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    int ok = 1;
    for (int i = 0; i < nv && ok; i++) ok = write(fd, v[i].p, v[i].n) == (ssize_t)v[i].n;
    return close(fd) == 0 && ok;
}

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static CtlConn conn;
static const char *cmd(const char *line)
{
    char b[CTL_LINE_MAX + 8];
    snprintf(b, sizeof b, "%s\n", line);
    stub_out_n = 0;
    if (stub_out) stub_out[0] = 0;
    ctl_feed(&conn, (const uint8_t *)b, strlen(b));
    return stub_out ? (const char *)stub_out : "";
}
static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static char g_dir[400], g_cfg[512];
static void mkfile(const char *name, uint64_t size, uint8_t fill)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
    uint8_t b[2048];
    memset(b, fill, sizeof b);
    if (fd < 0 || ftruncate(fd, (off_t)size) || (size && pwrite(fd, b, sizeof b, 0) != (ssize_t)sizeof b)) die("create %s", p);
    close(fd);
}

static int g_isahci;
static AtaDev *cd_dev(int unit)   /* the device at AHCI port / IDE unit */
{
    return g_isahci ? &ahci.p[unit].ch.d[0] : &ata_ch[unit >> 1].d[unit & 1];
}

/* ---- where the drive goes: drives_cd_auto() on its own */
static void place_reset(void)
{
    memset(g_drives, 0, sizeof g_drives);
    g_ndrives = 0;
    cd.drive = 0; tools_cd.drive = 0; cd_auto_unit = -1;
    g_cd_drive = 1;
}
static void extra_at(int bus, int unit)
{
    static Disk x[DRIVE_MAX];
    int i = g_ndrives++;
    x[i].present = 1; x[i].nsec = 2048; x[i].ssz = 512;
    g_drives[i].file = "x.img"; g_drives[i].bus = bus; g_drives[i].unit = unit; g_drives[i].extra = 1; g_drives[i].disk = &x[i];
}
static void test_placement(void)
{
    char a[8];
    int bus = g_isahci ? HD_BUS_AHCI : HD_BUS_IDE, want = g_isahci ? 5 : 2;
    place_reset();
    drives_cd_auto();
    CHECK(cd.drive && cd_auto_unit == want, "%s: the drive at %d (%d)", g_isahci ? "AHCI" : "IDE", want, cd_auto_unit);
    CHECK(cd_unit(g_isahci) == want, "cd_unit() says so");
    place_reset();
    g_cd_drive = 0;
    drives_cd_auto();
    CHECK(!cd.drive && cd_auto_unit < 0, "-cd-drive off: none");
    place_reset();
    cd.drive = 1;   /* -cdrom */
    drives_cd_auto();
    CHECK(cd_auto_unit < 0 && cd_unit(g_isahci) == (g_isahci ? 1 : 2), "-cdrom: its usual place, no other");
    place_reset();
    tools_cd.drive = 1;
    drives_cd_auto();
    CHECK(!cd.drive && cd_auto_unit < 0, "-guest-tools: that drive is the CD drive");
    /* -drive's extras keep their places; the drive goes past them */
    place_reset();
    extra_at(bus, want);
    drives_cd_auto();
    CHECK(cd.drive && cd_auto_unit == (g_isahci ? 4 : 3), "an extra drive at %d: the next place (%d)", want, cd_auto_unit);
    CHECK(drive_at(bus, want, (int *)a) != NULL, "the extra drive stays where it was");
    place_reset();
    if (g_isahci) for (int u = 1; u <= 5; u++) extra_at(bus, u);
    else { extra_at(bus, 2); extra_at(bus, 3); }
    drives_cd_auto();
    CHECK(!cd.drive && cd_auto_unit < 0, "every place taken: none (a note)");
    if (!g_isahci) {   /* -profile secure without a CD: no IDE, no AHCI */
        place_reset();
        g_ide = 0;
        drives_cd_auto();
        CHECK(!cd.drive && cd_auto_unit < 0, "no controller: none");
        g_ide = 1;
    }
    /* the option */
    char *v1[] = { "vslop", "-cd-drive", "off" }, *v2[] = { "vslop", "-cd-drive", "on" }, *v3[] = { "vslop", "-cd-drive", "-m" };
    int i = 1;
    CHECK(cd_drive_option(3, v1, &i) && i == 2 && !g_cd_drive, "-cd-drive off");
    i = 1;
    CHECK(cd_drive_option(3, v2, &i) && i == 2 && g_cd_drive, "-cd-drive on");
    i = 1; g_cd_drive = 0;
    CHECK(cd_drive_option(3, v3, &i) && i == 1 && g_cd_drive, "-cd-drive alone: on, the next option left alone");
    i = 1;
    CHECK(!cd_drive_option(3, (char *[]){ "vslop", "-cdrom", "x.iso" }, &i), "not another option");
    place_reset();
}

/* ---- the machine */
static void machine_up(void)
{
    ram_size = 2u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = g_isahci;
    g_disk_reserve = 0;
    char p[600];
    snprintf(p, sizeof p, "%s/disk.raw", g_dir);
    mkfile("disk.raw", 8u << 20, 0);
    if (!disk_open(&hd, p, 1, 512)) die("open disk");
    hd_geom(&hd);
    place_reset();
    drives_cd_auto();   /* as machine_open_disks() does */
    LOCK();
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    for (int n = 0; n < pci_nfns; n++) {
        pci_fns[n].cfg[0x04] |= 7;
        if (pci_fns[n].cfg_written) pci_fns[n].cfg_written(&pci_fns[n]);
    }
    UNLOCK();
    char err[200];
    if (!ctl_parse_opt("5555,token=abcdefgh", err, sizeof err)) die("-control: %s", err);
    ctl_cfg.on = 1;
    ctl_conn_init(&conn, stub_send, 0);
    CHECK(starts(cmd(ctl_cfg.token), "OK vslop control"), "login: %s", stub_out);
}
static void reset_machine(void)
{
    LOCK(); machine_reset(); UNLOCK();
}

/* one device section of this machine: its body (the tag and length skipped) */
typedef void (*SaveFn)(SnapBuf *);
static SnapBuf sect(SaveFn f)
{
    SnapBuf b = { 0 };
    f(&b);
    return b;
}
static int load(const SnapBuf *b, int (*f)(SnapRd *, int), int apply)
{
    SnapRd r = { b->p + 12, b->n - 12, 0, 0 };
    snap_err[0] = 0;
    return f(&r, apply);
}
/* the machine's snapshot sections for its CD drive: DSK0 and its controller's */
typedef struct { SnapBuf disks, ctl; } CdSnap;
static CdSnap cd_save(void)
{
    CdSnap s;
    s.disks = sect(snap_save_disks);
    s.ctl = sect(g_isahci ? snap_save_ahci : snap_save_ata);
    return s;
}
static int cd_load(const CdSnap *s, int apply)
{
    return load(&s->disks, snap_load_disks, apply) && load(&s->ctl, g_isahci ? snap_load_ahci : snap_load_ata, apply);
}
static void cd_free(CdSnap *s) { free(s->disks.p); free(s->ctl.p); }

static void test_machine(void)
{
    machine_up();
    const int U = g_isahci ? 5 : 2;
    CHECK(cd.drive && cd_auto_unit == U, "the machine has the drive at %d", U);
    CHECK(cd_dev(U)->disk == &cd && cd_dev(U)->atapi, "an ATAPI device there");
    CHECK(!cd_dev(g_isahci ? 1 : 3)->disk, "nothing at the -cdrom drive's place");
    /* the control port */
    mkfile("disc.iso", 64 * 2048, 0xD5);
    mkfile("tools.iso", 32 * 2048, 0x77);
    char t[600];
    snprintf(t, sizeof t, "%s/tools.iso", g_dir);
    vm_opts.tools_default = t;
    CHECK(starts(cmd("cdrom"), "OK cdrom empty"), "cdrom: %s", stub_out);
    CHECK(starts(cmd("cdrom insert tools"), "OK cdrom: tools.iso in the CD drive"), "insert tools: %s", stub_out);
    CHECK(cd.present && cd.nsec == 32 && cd_dev(U)->disk == &cd, "the disc is in the drive");
    CHECK(starts(cmd("cdrom"), "OK cdrom tools.iso"), "cdrom: %s", stub_out);
    static const char *const refused[] = { "cdrom insert ../disc.iso", "cdrom insert /etc/passwd.iso", "cdrom insert sub/disc.iso",
                                           "cdrom insert disc.img", "cdrom insert missing.iso" };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        CHECK(starts(cmd(refused[i]), "ERR"), "refused: %s -> %s", refused[i], stub_out);
    CHECK(cd.nsec == 32, "the refusals left the disc in");
    CHECK(starts(cmd("cdrom insert disc.iso"), "OK cdrom: disc.iso"), "a bare name from the VM's folder: %s", stub_out);
    CHECK(starts(cmd("cdrom eject"), "OK") && !cd.present && cd.drive, "eject: the drive stays, empty: %s", stub_out);
    if (g_isahci) {   /* a disk attached while running does not take the drive's port */
        mkfile("data.img", 4u << 20, 0);
        CHECK(starts(cmd("disk attach data.img"), "OK disk: data.img on AHCI port 1"), "attach: %s", stub_out);
        CHECK(strstr(cmd("disk"), "; 5 (empty) (CD)") != NULL, "disk lists the drive: %s", stub_out);
        CHECK(strstr(cmd("disk detach 1"), "OK") != NULL, "detach: %s", stub_out);
    }
    reset_machine();
    CHECK(cd_dev(U)->disk == &cd, "a machine reset keeps the drive");

    /* a snapshot of this machine loads back as it was */
    CdSnap with = cd_save();
    CHECK(cd_load(&with, 0) && cd_load(&with, 1), "a snapshot with the drive loads: %s", snap_err);
    CHECK(cd.drive && cd_auto_unit == U && cd_dev(U)->disk == &cd, "the drive is still there");
    /* a disc then, none now (or the other way): loads, the guest told of a change */
    CHECK(starts(cmd("cdrom insert disc.iso"), "OK"), "insert: %s", stub_out);
    CdSnap disc = cd_save();
    CHECK(starts(cmd("cdrom eject"), "OK"), "eject: %s", stub_out);
    unsigned g0 = cd.media_gen;
    CHECK(cd_load(&disc, 0) && cd_load(&disc, 1), "taken with a disc in the drive, loaded without: %s", snap_err);
    CHECK(cd.media_gen == g0 + 1 && !cd.present && cd.drive, "loaded empty, the guest told of a change");
    CHECK(starts(cmd("cdrom insert tools"), "OK"), "insert: %s", stub_out);
    g0 = cd.media_gen;
    CHECK(cd_load(&with, 0) && cd_load(&with, 1), "taken empty, loaded with a disc: %s", snap_err);
    CHECK(cd.media_gen == g0 + 1 && cd.present, "the disc stays, the guest told of a change");
    cd_free(&disc);

    /* a snapshot of the machine without the drive (an older vslop, -cd-drive off) */
    CHECK(starts(cmd("cdrom eject"), "OK"), "eject: %s", stub_out);
    LOCK();
    cd.drive = 0; cd_auto_unit = -1;
    machine_reset();
    UNLOCK();
    CHECK(!cd_dev(U)->disk, "the machine without the drive");
    CdSnap without = cd_save();
    LOCK();
    cd.drive = 1; cd_auto_unit = U;
    machine_reset();
    UNLOCK();
    CHECK(starts(cmd("cdrom insert tools"), "OK"), "insert: %s", stub_out);
    CHECK(cd_dev(U)->disk == &cd && cd.present, "the drive back, a disc in it");
    CHECK(cd_load(&without, 0), "a snapshot without the drive is not refused: %s", snap_err);
    CHECK(cd.drive && cd_dev(U)->disk == &cd && cd.present, "the check changed nothing");
    CHECK(cd_load(&without, 1), "and loads: %s", snap_err);
    CHECK(!cd.drive && cd_auto_unit < 0 && !cd_dev(U)->disk && !cd.present && !cd.path, "the drive is gone, its disc closed");
    CHECK(starts(cmd("cdrom"), "ERR") && strstr((char *)stub_out, "no CD drive"), "cdrom: %s", stub_out);
    CHECK(starts(cmd("cdrom insert tools"), "ERR") && strstr((char *)stub_out, "-cd-drive"), "insert says why: %s", stub_out);
    reset_machine();
    CHECK(!cd_dev(U)->disk, "a reset after it: still none");
    CHECK(!cd_load(&with, 0) && strstr(snap_err, "differ"), "now a snapshot with the drive is refused: %s", snap_err);

    /* a -cdrom drive is held to the snapshot as before */
    LOCK();
    cd.drive = 1; cd_auto_unit = -1;
    machine_reset();
    UNLOCK();
    CHECK(cd_dev(g_isahci ? 1 : 2)->disk == &cd, "a -cdrom drive at its place");
    CdSnap nocd;
    LOCK(); cd.drive = 0; machine_reset(); UNLOCK();
    nocd = cd_save();
    LOCK(); cd.drive = 1; machine_reset(); UNLOCK();
    CHECK(!cd_load(&nocd, 0) && strstr(snap_err, "differ"), "-cdrom: a snapshot without a CD drive is refused: %s", snap_err);
    cd_free(&nocd); cd_free(&with); cd_free(&without);
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[2], "ide") && strcmp(argv[2], "ahci"))) { fprintf(stderr, "usage: test_cd_drive DIR ide|ahci\n"); return 2; }
    snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    g_isahci = !strcmp(argv[2], "ahci");
    snprintf(g_cfg, sizeof g_cfg, "%s/vm.cfg", g_dir);
    {
        int fd = open(g_cfg, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const char *t = "format = 2\nm = 64\nhda = disk.raw\n";
        if (fd < 0 || write(fd, t, strlen(t)) != (ssize_t)strlen(t)) die("vm.cfg");
        close(fd);
    }
    cfg_file = g_cfg;
    g_ahci = g_isahci;
    test_placement();
    test_machine();
    printf("%s: %d checks, %d failed\n", argv[2], checks, fails);
    return fails ? 1 : 0;
}
