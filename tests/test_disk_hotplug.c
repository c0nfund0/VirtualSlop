// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_disk_hotplug.c - disks attached to and detached from a running
 * machine (0.6): the control port's `disk attach|detach` (src/ctl/control.c),
 * the drive list (src/disk/drives.c) and the AHCI hot-plug
 * (src/dev/dev_ahci.c ahci_hotplug()), seen as a guest driver sees them
 * through the AHCI registers (MMIO), no hypervisor:
 *
 *   - an empty port: no device (SSTS 0); after attach the link is up, the
 *     signature a disk's, PxIS.PCS/PRCS and PxSERR.DIAG.X/N set (cleared
 *     through PxSERR, not PxIS), the interrupt raised; IDENTIFY gives the
 *     image's size; a DMA write lands in the image file
 *   - vm.cfg gets a "disk = NAME,bus=ahci" line, which -config resolves to
 *     that same file; detach takes it out again
 *   - refused: paths, other extensions, a missing, empty, VDI or already
 *     open file, a port with commands in flight, a held machine, detaching
 *     -hda or an empty port
 *   - `disk list` names every hard disk; `disk grow` refuses SATA's, saying
 *     why, and leaves the image as it was
 *   - a machine reset keeps the hot-added disk; a machine snapshot taken
 *     with other drives refuses to load
 *
 *   test_disk_hotplug DIR    (tests/test_disk_hotplug.sh, ASan+UBSan)
 */
#define STUB_OWN_FILES
#define STUB_OWN_SAVE
#include "control_stub.h"
#include <fcntl.h>
#include <sys/stat.h>

static int pw_fail;   /* the host drive refuses writes ("full") */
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
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (pw_fail) { stub_ioerr = HOST_IO_FULL; return 0; }
    return pwrite(f, buf, n, (off_t)off) == (ssize_t)n;
}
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

/* ------------------------------------------------------------ files */
#define DSZ  (8u << 20)
#define XSZ  (4u << 20)
static char g_dir[400], g_cfg[512];
static void mkfile(const char *name, uint64_t size, const void *head, size_t hn)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", g_dir, name);
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)size) || (hn && pwrite(fd, head, hn, 0) != (ssize_t)hn)) die("create %s", p);
    close(fd);
}
static char *slurp(const char *path, size_t *n)
{
    static char b[8192];
    int fd = open(path, O_RDONLY);
    ssize_t k = fd >= 0 ? read(fd, b, sizeof b - 1) : -1;
    if (fd >= 0) close(fd);
    b[k > 0 ? k : 0] = 0;
    if (n) *n = k > 0 ? (size_t)k : 0;
    return b;
}

/* ------------------------------------------------------------ registers */
#define CLB  0x20000u
#define FB   0x21000u
#define CTB  0x30000u
#define DATA 0x80000u
static uint64_t abar(void) { return pci_bar_addr(ahci.pci, 5); }
static uint32_t greg(uint32_t off) { LOCK(); uint32_t v = (uint32_t)mmio_read(abar() + off, 4); UNLOCK(); return v; }
static uint32_t preg(int port, uint32_t off) { return greg(0x100 + 0x80u * (uint32_t)port + off); }
static void pwreg(int port, uint32_t off, uint32_t v)
{
    LOCK();
    mmio_write(abar() + 0x100 + 0x80u * (uint32_t)port + off, 4, v);
    UNLOCK();
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void port_start(int port)
{
    pwreg(port, 0x18, 0);
    pwreg(port, 0x00, CLB + 0x400u * (uint32_t)port); pwreg(port, 0x04, 0);
    pwreg(port, 0x08, FB + 0x100u * (uint32_t)port); pwreg(port, 0x0C, 0);
    pwreg(port, 0x30, 0xFFFFFFFFu);
    pwreg(port, 0x10, 0xFFFFFFFFu);
    pwreg(port, 0x14, 0xFFFFFFFFu);
    pwreg(port, 0x18, 0x10); pwreg(port, 0x18, 0x11);
}
/* one non-NCQ command in slot 0 of port, data at DATA (bytes) */
static void command(int port, uint8_t c, uint64_t lba, uint32_t cnt, int wr, uint32_t bytes)
{
    LOCK();
    uint32_t tb = CTB + 0x1000u * (uint32_t)port;
    uint8_t *h = gpa_ptr(CLB + 0x400u * (uint32_t)port, 32), *t = gpa_ptr(tb, 0x90);
    memset(h, 0, 32); memset(t, 0, 0x90);
    put32(h, 5u | (wr ? 1u << 6 : 0) | 1u << 16);
    put32(h + 8, tb);
    t[0] = 0x27; t[1] = 0x80; t[2] = c;
    t[4] = (uint8_t)lba; t[5] = (uint8_t)(lba >> 8); t[6] = (uint8_t)(lba >> 16); t[7] = 0x40;
    t[12] = (uint8_t)cnt; t[13] = (uint8_t)(cnt >> 8);
    put32(t + 0x80, DATA); put32(t + 0x8C, bytes - 1);
    mmio_write(abar() + 0x100 + 0x80u * (uint32_t)port + 0x38, 4, 1);
    UNLOCK();
}

#define PCS   0x40u
#define PRCS  0x00400000u
#define DIAGX 0x04000000u
#define DIAGN 0x00010000u

static void machine_up(void)
{
    ram_size = 2u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 1;
    g_disk_reserve = 0;
    char p[600];
    snprintf(p, sizeof p, "%s/disk.raw", g_dir);
    mkfile("disk.raw", DSZ, NULL, 0);
    if (!disk_open(&hd, p, 1, 512)) die("open disk");
    hd_geom(&hd);
    cd.drive = 1;   /* an empty CD drive on port 1: not a free port */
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
    const char *r = cmd(ctl_cfg.token);
    CHECK(starts(r, "OK vslop control"), "login: %s", r);
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: test_disk_hotplug DIR\n"); return 2; }
    snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    snprintf(g_cfg, sizeof g_cfg, "%s/vm.cfg", g_dir);
    {
        int fd = open(g_cfg, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const char *t = "format = 2\nm = 64\nhda = disk.raw\n";
        if (fd < 0 || write(fd, t, strlen(t)) != (ssize_t)strlen(t)) die("vm.cfg");
        close(fd);
    }
    cfg_file = g_cfg;
    machine_up();
    const char *r;

    /* the empty port the disk will go to (0 hd, 1 the empty CD drive) */
    const int P = 2;
    port_start(P);
    CHECK(preg(P, 0x28) == 0 && preg(P, 0x24) == 0xFFFFFFFFu, "port %d empty before: SSTS %x SIG %x", P, preg(P, 0x28), preg(P, 0x24));
    CHECK(preg(P, 0x18) & 0x40000u, "an empty port is hot-plug capable (PxCMD.HPCP)");
    CHECK(!(preg(0, 0x18) & 0x40000u), "hd's port is not hot-plug capable");
    r = cmd("disk");
    CHECK(starts(r, "OK ahci 0 disk.raw (hd); 1 (empty) (CD)"), "disk lists the ports: %s", r);

    /* refusals before anything is attached */
    uint8_t vdi[0x44] = { 0 };
    vdi[0x40] = 0x7F; vdi[0x41] = 0x10; vdi[0x42] = 0xDA; vdi[0x43] = 0xBE;
    mkfile("vbox.img", XSZ, vdi, sizeof vdi);
    mkfile("empty.img", 0, NULL, 0);
    mkfile("data.img", XSZ, NULL, 0);
    static const char *const refused[] = {
        "disk attach ../data.img", "disk attach /etc/passwd", "disk attach vm.cfg", "disk attach disk.raw/x.img",
        "disk attach data.iso", "disk attach .img", "disk attach sub/data.img", "disk attach ..\\data.img",
        "disk attach", "disk attach data.img bus=ide", "disk attach data.img bus=ahci more", "disk attach CON.img",
        "disk attach missing.img", "disk attach empty.img", "disk attach vbox.img", "disk detach", "disk detach 6",
        "disk detach x", "disk detach 0", "disk detach 1", "disk detach 2", "disk eject",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        r = cmd(refused[i]);
        CHECK(starts(r, "ERR"), "refused: %s -> %s", refused[i], r);
    }
    CHECK(strstr(cmd("disk attach vbox.img"), "VirtualBox"), "a VDI is named as such: %s", stub_out);
    CHECK(strstr(cmd("disk attach empty.img"), "smaller than"), "an empty file: %s", stub_out);
    CHECK(strstr(cmd("disk detach 0"), "no disk that can be detached"), "-hda cannot be detached: %s", stub_out);
    CHECK(!drives_hot_changed() && preg(P, 0x28) == 0 && !(preg(P, 0x10) & PCS), "refusals changed nothing");

    SnapBuf before = { 0 };
    snap_save_drives(&before);

    /* attach: a hot-plug the guest's driver sees */
    pwreg(P, 0x10, 0xFFFFFFFFu);
    r = cmd("disk attach data.img bus=ahci");
    CHECK(starts(r, "OK disk: data.img on AHCI port 2 (4 MB); kept in vm.cfg"), "attach: %s", r);
    CHECK(drives_hot_changed(), "the machine's disks changed");
    CHECK(preg(P, 0x28) == 0x133 && preg(P, 0x24) == 0x101, "link up, a disk's signature: SSTS %x SIG %x", preg(P, 0x28), preg(P, 0x24));
    uint32_t is = preg(P, 0x10);
    CHECK((is & (PCS | PRCS)) == (PCS | PRCS) && (is & 1), "PxIS: PCS, PRCS and the first D2H FIS (%x)", is);
    CHECK((preg(P, 0x30) & (DIAGX | DIAGN)) == (DIAGX | DIAGN), "PxSERR.DIAG.X and N");
    CHECK(greg(0x08) & (1u << P), "the controller's IS names the port");
    pwreg(P, 0x10, 0xFFFFFFFFu);
    CHECK((preg(P, 0x10) & (PCS | PRCS)) == (PCS | PRCS), "writing PxIS does not clear PCS/PRCS");
    pwreg(P, 0x30, DIAGX | DIAGN);
    CHECK(!(preg(P, 0x10) & (PCS | PRCS)) && !(greg(0x08) & (1u << P)), "clearing PxSERR clears them, the interrupt goes");
    r = cmd("disk");
    CHECK(strstr(r, "; 2 data.img"), "listed: %s", r);
    CHECK(starts(cmd("disk attach data.img"), "ERR") && strstr((const char *)stub_out, "open already"), "the same file twice: %s", stub_out);

    /* disk list, disk grow: a SATA disk cannot be told */
    r = cmd("disk list");
    CHECK(starts(r, "DATA ") && strstr(r, " text\nhd ahci 8 fixed disk.raw\nwhy hd a SATA or IDE disk") && strstr(r, "\nahci2 ahci 4 fixed data.img\nwhy ahci2 ") &&
          !strstr(r, "ahci1"), "disk list: %s", r);
    static const char *const nogrow[] = { "disk grow hd 64", "disk grow ahci0 64", "disk grow ahci2 64" };
    for (size_t i = 0; i < 3; i++)
        CHECK(starts(r = cmd(nogrow[i]), "ERR disk grow: ") && strstr(r, "cannot tell the guest a new size"), "%s: %s", nogrow[i], r);
    CHECK(starts(r = cmd("disk grow ahci1 64"), "ERR disk grow: no such disk"), "the CD drive is no disk: %s", r);
    CHECK(starts(r = cmd("disk grow ahci3 64"), "ERR disk grow: no such disk"), "an empty port: %s", r);
    CHECK(hd.nsec == DSZ / 512 && host_size(hd.h) == DSZ, "nothing changed");

    /* vm.cfg: the line, found again as -config resolves it */
    size_t n;
    char *t = slurp(g_cfg, &n);
    CHECK(strstr(t, "hda = disk.raw\ndisk = data.img,bus=ahci\n") != NULL, "vm.cfg: %s", t);
    char dp[600];
    snprintf(dp, sizeof dp, "%s/data.img", g_dir);
    CHECK(cfg_disk_line(g_cfg, t, n, dp) == 4, "cfg_disk_line finds line 4");

    /* the guest uses the disk: IDENTIFY, then a DMA write */
    command(P, 0xEC, 0, 1, 0, 512);
    uint8_t id[512];
    LOCK(); memcpy(id, gpa_ptr(DATA, 512), 512); UNLOCK();
    uint64_t sec = (uint64_t)(id[200] | id[201] << 8) | (uint64_t)(id[202] | id[203] << 8) << 16;
    CHECK(!preg(P, 0x38) && sec == XSZ / 512, "IDENTIFY: %llu sectors", (unsigned long long)sec);
    LOCK(); memset(gpa_ptr(DATA, 4096), 0x5A, 4096); UNLOCK();
    command(P, 0x35, 16, 8, 1, 4096);
    CHECK(!preg(P, 0x38) && !(preg(P, 0x10) & 0x40000000u), "a DMA write completes");

    /* a machine snapshot taken before refuses to load now */
    SnapRd rd = { before.p, before.n, 0, 0 };
    snap_err[0] = 0;
    CHECK(!snap_load_drives(&rd, 0) && strstr(snap_err, "extra drive"), "a snapshot with other drives: %s", snap_err);
    free(before.p);

    /* a machine reset keeps it */
    LOCK(); machine_reset(); UNLOCK();
    LOCK();
    for (int k = 0; k < pci_nfns; k++) {
        pci_fns[k].cfg[0x04] |= 7;
        if (pci_fns[k].cfg_written) pci_fns[k].cfg_written(&pci_fns[k]);
    }
    UNLOCK();
    CHECK(preg(P, 0x28) == 0x133 && preg(P, 0x24) == 0x101, "after a machine reset the disk is still on port 2");
    port_start(P);

    /* detach: refused while busy or held */
    LOCK(); ahci.p[P].ci = 1; UNLOCK();
    r = cmd("disk detach 2");
    CHECK(starts(r, "ERR") && strstr(r, "in flight"), "commands in flight: %s", r);
    LOCK(); ahci.p[P].ci = 0; disk_hold = DG_FULL; UNLOCK();
    r = cmd("disk detach 2");
    CHECK(starts(r, "ERR") && strstr(r, "held"), "a held machine: %s", r);
    LOCK(); disk_hold = DG_RUN; UNLOCK();

    pwreg(P, 0x10, 0xFFFFFFFFu);
    r = cmd("disk detach 2");
    CHECK(starts(r, "OK disk: data.img off AHCI port 2; removed from vm.cfg"), "detach: %s", r);
    CHECK(preg(P, 0x28) == 0 && preg(P, 0x24) == 0xFFFFFFFFu, "no device after: SSTS %x", preg(P, 0x28));
    CHECK((preg(P, 0x10) & (PCS | PRCS)) == (PCS | PRCS), "PxIS: PCS, PRCS at the removal");
    t = slurp(g_cfg, &n);
    CHECK(!strcmp(t, "format = 2\nm = 64\nhda = disk.raw\n"), "vm.cfg as before: %s", t);
    {
        uint8_t b[4096];
        int fd = open(dp, O_RDONLY);
        int ok = fd >= 0 && pread(fd, b, sizeof b, 16 * 512) == (ssize_t)sizeof b;
        for (size_t i = 0; i < sizeof b && ok; i++) ok = b[i] == 0x5A;
        if (fd >= 0) close(fd);
        CHECK(ok, "the guest's write is in data.img on the host");
    }
    CHECK(starts(cmd("disk detach 2"), "ERR"), "detach twice: %s", stub_out);
    command(P, 0xEC, 0, 1, 0, 512);
    CHECK(!preg(P, 0x38), "a command to the empty port completes (no device)");

    /* again, into the slot the detached one left; then vm.cfg cannot be written */
    r = cmd("disk attach data.img");
    CHECK(starts(r, "OK disk: data.img on AHCI port 2"), "attach again: %s", r);
    CHECK(strstr(cmd("disk detach 2"), "removed from vm.cfg"), "and off: %s", stub_out);

    /* what refuses every save (-hyperv) is said before the machine pauses
     * (owner, 2026-12-25: a guest sat paused a long while first) */
    {
        uint32_t hv = vm_opts.hyperv;
        vm_opts.hyperv = 1;
        ctl_paused = 0;
        r = cmd("snapshot take s1");
        CHECK(starts(r, "ERR snapshot take: Hyper-V enlightenments are on") && !ctl_paused, "take with -hyperv: refused unpaused: %s", r);
        r = cmd("savestate");
        CHECK(starts(r, "ERR savestate: Hyper-V enlightenments are on") && !ctl_paused, "savestate with -hyperv: refused unpaused: %s", r);
        vm_opts.hyperv = hv;
    }
    cfg_file = NULL;
    const char *sd = g_snapdir;
    g_snapdir = g_dir;
    r = cmd("disk attach data.img");
    CHECK(starts(r, "OK disk: data.img on AHCI port 2 (4 MB)") && !strstr(r, "vm.cfg"), "without -config: -snapdir, no vm.cfg: %s", r);
    g_snapdir = sd;
    mkfile("more.img", XSZ, NULL, 0);
    snprintf(dp, sizeof dp, "%s/more.img", g_dir);
    r = cmd("disk attach more.img");
    CHECK(starts(r, "ERR"), "the snapdir is its folder: %s", r);

    /* cfg_disk_edit's limits */
    char out[64];
    CHECK(cfg_disk_edit("a = 1\nb = 2", 11, 0, "x.img", out, sizeof out) == 25 && !memcmp(out, "a = 1\nb = 2\ndisk = x.img\n", 25),
          "a line added after a last line without a newline");
    CHECK(cfg_disk_edit("a = 1\nb = 2\n", 12, 1, NULL, out, sizeof out) == 6 && !memcmp(out, "b = 2\n", 6), "a line dropped");
    CHECK(cfg_disk_edit("a = 1\n", 6, 0, "x.img", out, 10) == 0, "does not fit: 0");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
