/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Unit test of src/ctl/vmlib.c ("vslop list|show|start|stop|snapshot") on
 * the Linux host (src/vmlib_posix.h) against a scratch library: where the
 * library comes from, name matching, the command line start builds (the
 * manager's mgr_run_args(), compared argument by argument), list's text and
 * JSON, show hiding tokens, and the commands' errors. tests/test_vmlib.sh
 * runs it, then the commands for real (KVM, Wine).
 */
#define _GNU_SOURCE
#define VMLIB_NO_USBIP   /* usb_list is the stub below, not the network */
#include "ctl/vmlib.c"
#include "vmlib_posix.h"
#include <assert.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static char root[PATH_MAX];
/* usb_list: the stick 0781:5581 serial AB1 on 1-4 at port 3240; no server on other ports */
static int usb_calls;
static int stub_usb_list(int port, struct MgrUsbHost *out, int max, char *err, size_t errn)
{
    usb_calls++;
    if (port != 3240) { snprintf(err, errn, "no server"); return -1; }
    if (max < 1) return 0;
    memset(out, 0, sizeof *out);
    snprintf(out->busid, sizeof out->busid, "1-4"); snprintf(out->vid, 5, "0781"); snprintf(out->pid, 5, "5581");
    snprintf(out->serial, sizeof out->serial, "AB1");
    out->shared = 1;
    return 1;
}
/* "vslop usb": four devices as usbipd-win lists them (one not shared, one in
 * use, one unplugged), or usbipd-win missing (usb_mode 1) */
static int usb_mode;
static int stub_usb_four(int port, struct MgrUsbHost *out, int max, char *err, size_t errn)
{
    static const struct { const char *b, *v, *p, *d; int sh, at; } t[] = {
        { "1-4", "0781", "5581", "USB Mass Storage Device", 1, 0 }, { "1-7", "10c4", "ea60", "CP210x (COM3)?[2J", 0, 0 },
        { "2-1", "046d", "c52b", "USB Input Device", 1, 1 }, { "", "090c", "1000", "Old stick", 1, 0 } };
    (void)port;
    usb_calls++;
    if (usb_mode == 1) { snprintf(err, errn, "usbipd-win is not installed"); return -2; }
    int n = 0;
    for (int i = 0; i < 4 && n < max; i++, n++) {
        memset(&out[n], 0, sizeof out[n]);
        snprintf(out[n].busid, sizeof out[n].busid, "%s", t[i].b); snprintf(out[n].vid, 5, "%s", t[i].v); snprintf(out[n].pid, 5, "%s", t[i].p);
        snprintf(out[n].desc, sizeof out[n].desc, "%s", t[i].d);
        out[n].shared = t[i].sh; out[n].attached = t[i].at;
    }
    return n;
}
static void put(const char *rel, const char *text)
{
    char p[PATH_MAX * 2], d[PATH_MAX * 2];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    snprintf(d, sizeof d, "%s", p);
    for (char *s = d + strlen(root) + 1; (s = strchr(s, '/')); s++) { *s = 0; mkdir(d, 0700); *s = '/'; }
    FILE *f = fopen(p, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}
static int snap_calls; static char snap_args[512];
static int fake_snapshot(int argc, char **argv)
{
    snap_calls++;
    snap_args[0] = 0;
    for (int i = 0; i < argc; i++) { strcat(snap_args, i ? "|" : ""); strncat(snap_args, argv[i], 100); }
    return 7;
}
/* the control pipe of a running VM, as the live snapshot commands use it */
static int ctl_calls, ctl_ret = 1; static char ctl_cmd[4200], ctl_id[200];
static int fake_ctl(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn)
{
    ctl_calls++;
    snprintf(ctl_id, sizeof ctl_id, "%s", id);
    snprintf(ctl_cmd, sizeof ctl_cmd, "%s", cmd);
    if (ctl_ret > 0 && !strcmp(cmd, "agent ip"))   /* the guest's text, hostile */
        snprintf(reply, replyn, "ip eth0 52:54:00:12:34:56 10.0.2.15/24 \x1b]0;pwn\x07/1 fe80::1/64; x - fd00::7/64");
    else if (ctl_ret > 0 && !strncmp(cmd, "shutdown ", 9)) snprintf(reply, replyn, "the guest agent is shutting the guest down; switching off in 120 s");
    else if (ctl_ret > 0 && !strncmp(cmd, "usb ", 4)) snprintf(reply, replyn, "%s \x1b[31mok", cmd + 4);   /* a VM's answer with a control sequence */
    else if (ctl_ret > 0) snprintf(reply, replyn, "took snapshot");
    else if (!ctl_ret) snprintf(err, errn, "snapshot take: refused here");
    return ctl_ret;
}
/* vslop set's host side: vslop's option check (here: -rtc refused unless
 * utc/local, as vslop's own message), and the write (counted) */
static int stub_check_opt(int argc, char **argv, char *why, size_t whyn)
{
    if (argc == 3 && !strcmp(argv[1], "-rtc") && strcmp(argv[2], "utc") && strcmp(argv[2], "local")) {
        snprintf(why, whyn, "-rtc: utc or local, not %s", argv[2]);
        return 0;
    }
    return 1;
}
static int saves;
static int stub_save_file(const char *path, const void *p, size_t n)
{
    int f = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (f < 0) return 0;
    int ok = write(f, p, n) == (ssize_t)n;
    close(f);
    saves += ok;
    return ok;
}
/* vslop clone's host side: the plan kept, the new folder made with vm.cfg
 * (the files themselves: dcopy_clone(), on KVM and under Wine) */
static DcPlan cplan; static DcJob cjob[DC_JOBS_MAX]; static char cjobs[DC_JOBS_MAX][2][PATH_MAX], ccfg[CFG_MAX_FILE + 1], cdst[PATH_MAX], ctmp[PATH_MAX];
static int clones, clone_ret = 1;
static int stub_clone(const DcPlan *p, char *err, size_t errn)
{
    clones++;
    cplan = *p;
    for (int i = 0; i < p->njob && i < DC_JOBS_MAX; i++) {
        snprintf(cjobs[i][0], PATH_MAX, "%s", p->job[i].src);
        snprintf(cjobs[i][1], PATH_MAX, "%s", p->job[i].dst);
        cjob[i] = p->job[i];
    }
    snprintf(ccfg, sizeof ccfg, "%.*s", (int)p->ncfg, p->cfg);
    snprintf(cdst, sizeof cdst, "%s", p->dst_dir);
    snprintf(ctmp, sizeof ctmp, "%s", p->tmp_dir);
    if (!clone_ret) { snprintf(err, errn, "the copy needs up to 9 MB"); return 0; }
    char c[PATH_MAX + 16];
    snprintf(c, sizeof c, "%s/vm.cfg", p->dst_dir);
    int ok = mkdir(p->dst_dir, 0700) == 0 && stub_save_file(c, p->cfg, p->ncfg);
    saves -= ok;   /* counted are set's writes */
    return ok;
}
static int stub_random(void *p, size_t n) { memset(p, 0xA5, n); return 1; }
/* --linked: the snapshot "snap1" has each disk's image as SRC/Snapshots/{disk's name} */
static int stub_linked_image(const char *src_dir, const char *snap, const char *disk, char *out, size_t n, char *err, size_t errn)
{
    if (strcmp(snap, "snap1")) { snprintf(err, errn, "the VM has no snapshot named \"%s\"", snap); return 0; }
    const char *b = strrchr(disk, '/');
    snprintf(out, n, "%s/Snapshots/%s", src_dir, b ? b + 1 : disk);
    return 1;
}
static char *slurp(const char *rel)
{
    char p[PATH_MAX * 2];
    size_t n;
    snprintf(p, sizeof p, "%s/%s", root, rel);
    char *b = vlp_read_file(p, 1 << 20, &n);
    return b ? b : strdup("");
}
/* run a command, its stdout into out */
/* frozen_in for vmlib_disk_owner(): Gamma Dir's snapshots froze .../outside.img */
static int frozen_calls; static char frozen_path[PATH_MAX + 64];
static int fake_frozen_in(const char *folder, const char *path)
{
    frozen_calls++;
    snprintf(frozen_path, sizeof frozen_path, "%s", path);
    size_t n = strlen(folder);
    return n >= 10 && !strcmp(folder + n - 10, "/Gamma Dir") && strstr(path, "/outside.img") != NULL;
}
static int run_err;   /* 1: run() takes stderr into out too */
static int run(VmlibHost *h, char *out, size_t n, ...)
{
    char *argv[16] = { "vslop" };
    int argc = 1;
    va_list a;
    va_start(a, n);
    for (char *s; argc < 15 && (s = va_arg(a, char *)); ) argv[argc++] = s;
    va_end(a);
    fflush(stdout);
    char tmp[PATH_MAX + 16];
    snprintf(tmp, sizeof tmp, "%s/out.txt", root);
    int save = dup(1), save2 = run_err ? dup(2) : -1;
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(f, 1);
    if (run_err) dup2(f, 2);
    close(f);
    int rc = vmlib_main(argc, argv, h);
    fflush(stdout); fflush(stderr);
    dup2(save, 1); close(save);
    if (save2 >= 0) { dup2(save2, 2); close(save2); }
    size_t got = 0;
    char *b = vlp_read_file(tmp, 1 << 20, &got);
    snprintf(out, n, "%s", b ? b : "");
    free(b);
    return rc;
}

static char ed0[PATH_MAX + 64];
int main(void)
{
    snprintf(root, sizeof root, "/tmp/vslop-vmlib-test-%d", (int)getpid());
    mkdir(root, 0700);
    char lib[PATH_MAX + 8], cfgdir[PATH_MAX + 8], out[16384];
    snprintf(lib, sizeof lib, "%s/lib", root);
    snprintf(cfgdir, sizeof cfgdir, "%s/config", root);
    put("lib/Alpha/vm.cfg", "format = 2\nname = Alpha\nos = linux\nm = 512\nsmp = 2\nhda = disk.img\nserial = tcp:7000,token=s3cret\n");
    put("lib/Alpha/manager.cfg", "debug = stat\nextra = -nofast \"-append\" \"a b\"\n");
    put("lib/beta/vm.cfg", "os = other\nfda = f.img\n");                       /* no name: the folder's */
    put("lib/Gamma Dir/vm.cfg", "name = Ünicode \"q\"\nhda = ../Alpha/disk.img\n");
    put("lib/bad/vm.cfg", "nonsense-key\n");
    put("lib/noconfig/readme.txt", "not a VM\n");
    put("lib/.hidden/vm.cfg", "name = hidden\n");
    put("lib/Twin1/vm.cfg", "name = Twin\n");
    put("lib/Twin2/vm.cfg", "name = twin\n");
    put("lib/Twin3/vm.cfg", "name = TWIN\n");
    put("config/vslop/manager.cfg", "# vslop-manager settings\nlibrary = /nonexistent/elsewhere\n");
    setenv("XDG_CONFIG_HOME", cfgdir, 1);
    setenv("HOME", root, 1);
    unsetenv("VSLOP_LIBRARY");
    VmlibHost h = vlp_host("/usr/bin/vslop-test", fake_snapshot);

    /* the library: --library, VSLOP_LIBRARY, the manager's settings, ~/vslop VMs */
    VlCtx c;
    char err[2000];
    memset(&c, 0, sizeof c); c.h = &h;
    CHECK(vl_library(&c, err, sizeof err) && !strcmp(c.lib, "/nonexistent/elsewhere"), "settings' library: %s", c.lib);
    put("config/vslop/manager.cfg", "ovmf = /x/OVMF.fd\n");
    CHECK(vl_library(&c, err, sizeof err) && strstr(c.lib, "/vslop VMs") && !strncmp(c.lib, root, strlen(root)), "default: %s", c.lib);
    put("config/vslop/manager.cfg", "library = \x01" "bad\n");   /* damaged: the default, with a note */
    CHECK(vl_library(&c, err, sizeof err) && strstr(c.lib, "/vslop VMs"), "damaged settings: %s", c.lib);
    setenv("VSLOP_LIBRARY", lib, 1);
    CHECK(vl_library(&c, err, sizeof err) && !strcmp(c.lib, lib), "VSLOP_LIBRARY: %s", c.lib);
    c.lib_arg = root;
    CHECK(vl_library(&c, err, sizeof err) && !strcmp(c.lib, root), "--library wins: %s", c.lib);
    c.lib_arg = NULL;

    /* the scan: folders with a vm.cfg, by folder name; .hidden and noconfig left out */
    VlVm *v;
    int n = vl_scan(&h, lib, &v);
    CHECK(n == 7, "scan found %d", n);
    CHECK(n == 7 && !strcmp(v[0].folder, "Alpha") && !strcmp(v[1].folder, "bad") && !strcmp(v[2].folder, "beta") &&
          !strcmp(v[3].folder, "Gamma Dir"), "order %s %s %s %s", v[0].folder, v[1].folder, v[2].folder, v[3].folder);
    CHECK(n == 7 && v[0].ok && !v[1].ok && strstr(v[1].err, "nonsense-key"), "ok flags; bad: %s", n == 7 ? v[1].err : "");
    free(v);

    /* vmlib_disk_owner(): which library VM froze a disk; the path made full */
    char owner[64] = "";
    CHECK(vmlib_disk_owner(&h, "outside.img", fake_frozen_in, owner, sizeof owner) && !strcmp(owner, "Ünicode \"q\"") &&
          frozen_path[0] == '/', "disk owner: \"%s\", asked about %s", owner, frozen_path);
    frozen_calls = 0;
    CHECK(!vmlib_disk_owner(&h, "/elsewhere/other.img", fake_frozen_in, owner, sizeof owner) && frozen_calls == 7,
          "a disk no VM froze: every VM asked (%d), none found", frozen_calls);
    setenv("VSLOP_LIBRARY", "/nonexistent/lib", 1);
    frozen_calls = 0;
    CHECK(!vmlib_disk_owner(&h, "outside.img", fake_frozen_in, owner, sizeof owner) && !frozen_calls, "no library: no owner");
    setenv("VSLOP_LIBRARY", lib, 1);

    /* name matching */
    VlVm one;
    vl_library(&c, err, sizeof err);
    CHECK(vl_find(&c, "alpha", &one, err, sizeof err) && !strcmp(one.folder, "Alpha"), "alpha: %s", err);
    CHECK(vl_find(&c, "BETA", &one, err, sizeof err) && !strcmp(one.folder, "beta"), "BETA: %s", err);
    CHECK(vl_find(&c, "ünicode \"q\"", &one, err, sizeof err) == 0, "non-ASCII letters compare exactly");
    CHECK(vl_find(&c, "Ünicode \"Q\"", &one, err, sizeof err) && !strcmp(one.folder, "Gamma Dir"), "Ünicode: %s", err);
    CHECK(vl_find(&c, "gamma dir", &one, err, sizeof err) && !strcmp(one.folder, "Gamma Dir"), "by folder name: %s", err);
    CHECK(vl_find(&c, "Twin", &one, err, sizeof err) && !strcmp(one.folder, "Twin1"), "exact case wins: %s", err);
    CHECK(!vl_find(&c, "tWIN", &one, err, sizeof err) && strstr(err, "names 3 VMs") && strstr(err, "Twin2"), "ambiguous: %s", err);
    CHECK(!vl_find(&c, "nothere", &one, err, sizeof err) && strstr(err, "no VM named"), "missing: %s", err);
    CHECK(!vl_find(&c, "hidden", &one, err, sizeof err), ".hidden is no library VM");
    char p[PATH_MAX * 2];
    snprintf(p, sizeof p, "%s/Gamma Dir/", lib);
    CHECK(vl_find(&c, p, &one, err, sizeof err) && !strcmp(one.folder, "Gamma Dir") && one.ok, "folder path: %s", err);
    snprintf(p, sizeof p, "%s/beta/vm.cfg", lib);
    CHECK(vl_find(&c, p, &one, err, sizeof err) && !strcmp(one.folder, "beta"), "vm.cfg path: %s", err);
    snprintf(p, sizeof p, "%s/noconfig", lib);
    CHECK(!vl_find(&c, p, &one, err, sizeof err) && strstr(err, "not a VM folder"), "no vm.cfg: %s", err);
    snprintf(p, sizeof p, "%s/.hidden", lib);
    CHECK(vl_find(&c, p, &one, err, sizeof err) && !strcmp(vl_name(&one), "hidden"), "a path outside the list: %s", err);

    /* start's command line is the manager's: mgr_run_args() */
    vl_find(&c, "alpha", &one, err, sizeof err);
    static char st1[MGR_RUN_ARGS][MGR_PATH], st2[MGR_RUN_ARGS][MGR_PATH];
    const char *a1[VL_ARGS_MAX], *a2[VL_ARGS_MAX];
    char cfg[PATH_MAX + 32];
    snprintf(cfg, sizeof cfg, "%s/Alpha/vm.cfg", lib);
    int n2 = mgr_run_args(&one.vm, "Alpha", "/x/vslop.exe", cfg, a2, st2, MGR_RUN_ARGS);
    VmlibHost hw = h;
    hw.has_attach = 1;
    int n1 = vl_start_args(&hw, "/x/vslop.exe", &one, 0, NULL, 0, a1, st1, err, sizeof err);
    CHECK(n1 == n2 && n1 == 10, "counts %d %d", n1, n2);
    for (int i = 0; i < n1 && n1 == n2; i++) CHECK(!strcmp(a1[i], a2[i]), "arg %d: %s / %s", i, a1[i], a2[i]);
    CHECK(n1 == 10 && !strcmp(a1[3], "-attach") && !strcmp(a1[5], "-control") && !strncmp(a1[6], "pipe:", 5) &&
          !strcmp(a1[6] + 5, a1[4]) && !strcmp(a1[9], "a b"), "shape");
    char *extra[] = { "-m", "1024", "--usb" };
    n1 = vl_start_args(&h, "/x/vslop", &one, 1, extra, 3, a1, st1, err, sizeof err);   /* Linux: no -attach */
    CHECK(n1 == 13 && !strcmp(a1[3], "-control") && !strcmp(a1[8], "-display") && !strcmp(a1[9], "none") &&
          !strcmp(a1[10], "-m") && !strcmp(a1[12], "--usb"), "linux headless + extras: n=%d", n1);
    char *bad[] = { "--config", "x" };
    CHECK(vl_start_args(&h, "/x/vslop", &one, 0, bad, 2, a1, st1, err, sizeof err) < 0 && strstr(err, "--config"), "-config refused: %s", err);
    snprintf(one.vm.extra, sizeof one.vm.extra, "-create x 1");
    CHECK(vl_start_args(&h, "/x/vslop", &one, 0, NULL, 0, a1, st1, err, sizeof err) < 0 && strstr(err, "manager.cfg"), "manager.cfg -create: %s", err);

    /* usb-device lines: one usb_list per server port, bus IDs found, the rest with a note, -usbdev in start's line */
    {
        VlVm u = one;
        u.vm.extra[0] = 0;
        u.vm.nusb = 4;
        CHECK(mgr_usb_parse("usb-device", "0781:5581,serial=ab1", &u.vm.usbd[0]) && mgr_usb_parse("usb-device", "dead:beef", &u.vm.usbd[1]) &&
              mgr_usb_parse("usb-device", "10c4:ea60,server=127.0.0.1:3241", &u.vm.usbd[2]) && mgr_usb_parse("usbdev", "1-9", &u.vm.usbd[3]), "usb lines");
        char notes[1024] = "";
        vl_usb_resolve(&h, &u.vm, notes, sizeof notes);   /* no usb_list here (VMLIB_NO_USBIP): left out, said once per port */
        CHECK(!u.vm.usbd[0].at[0] && strstr(notes, "port 3240) left out: not supported") && strstr(notes, "port 3241)"), "no usb_list: %s", notes);
        VmlibHost hu = h;
        hu.usb_list = stub_usb_list;
        notes[0] = 0;
        usb_calls = 0;
        vl_usb_resolve(&hu, &u.vm, notes, sizeof notes);
        CHECK(usb_calls == 2 && !strcmp(u.vm.usbd[0].at, "1-4") && !u.vm.usbd[1].at[0] && !u.vm.usbd[2].at[0] &&
              strstr(notes, "dead:beef is not plugged in") && strstr(notes, "port 3241) left out: no server"), "found: %s", notes);
        n1 = vl_start_args(&h, "/x/vslop", &u, 0, NULL, 0, a1, st1, err, sizeof err);
        CHECK(n1 == 7 && !strcmp(a1[5], "-usbdev") && !strcmp(a1[6], "usbip:127.0.0.1:3240,busid=1-4"), "start's -usbdev: n=%d", n1);
    }

    /* the commands */
    int rc = run(&h, out, sizeof out, "list", NULL);
    CHECK(rc == 0 && strstr(out, "NAME") && strstr(out, "Alpha ") && strstr(out, "Linux (UEFI)") && strstr(out, "512 MB") &&
          strstr(out, "error in vm.cfg") && !strstr(out, "hidden"), "list:\n%s", out);
    rc = run(&h, out, sizeof out, "list", "--json", NULL);
    CHECK(rc == 0 && out[0] == '[' && strstr(out, "{\"name\": \"Alpha\", \"folder\": ") && strstr(out, "\"memory_mb\": 512, \"cpus\": 2, \"pid\": null}") &&
          strstr(out, "\"name\": \"Ünicode \\\"q\\\"\"") && strstr(out, "\"state\": \"error\"") && strstr(out, "\"memory_mb\": null"), "json:\n%s", out);
    rc = run(&h, out, sizeof out, "show", "ALPHA", NULL);
    CHECK(rc == 0 && strstr(out, "Name:           Alpha") && strstr(out, "Memory:         512 MB") && strstr(out, "serial = tcp:7000,token=...") &&
          !strstr(out, "s3cret") && strstr(out, "Start command:  /usr/bin/vslop-test -config ") && strstr(out, "'a b'") &&
          strstr(out, "Debug:          stat"), "show:\n%s", out);
    {   /* 0.6: a token in manager.cfg's extra options is not shown, labels.cfg's group and tags are */
        put("lib/Alpha/manager.cfg", "debug = stat\nextra = -nofast -control 5599,token=XTOKEN9 \"-append\" \"a b\"\n");
        put("lib/Alpha/labels.cfg", "format = 1\ngroup = Lab \xC3\xA4\ntag = linux\ntag = ci\n");
        rc = run(&h, out, sizeof out, "show", "ALPHA", NULL);
        CHECK(rc == 0 && !strstr(out, "XTOKEN9") && strstr(out, "Extra options:  -nofast -control 5599,token=<hidden> ") &&
              strstr(out, "'5599,token=<hidden>'") && strstr(out, "Group:          Lab \xC3\xA4\n") && strstr(out, "Tags:           linux, ci\n"),
              "show hides the extra options' token, shows the labels:\n%s", out);
        rc = run(&h, out, sizeof out, "list", "--json", NULL);
        CHECK(rc == 0 && strstr(out, "\"group\": \"Lab \xC3\xA4\", \"tags\": [\"linux\", \"ci\"], \"state\"") && strstr(out, "\"group\": null, \"tags\": [], \"state\""),
              "json: group and tags:\n%s", out);
        put("lib/Alpha/labels.cfg", "group = bad\xE2\x80\xAEname\n");
        rc = run(&h, out, sizeof out, "show", "ALPHA", NULL);
        CHECK(rc == 0 && !strstr(out, "Group:") && strstr(out, "labels.cfg:") && !strstr(out, "\xE2\x80\xAE"), "a bad labels.cfg: said, not shown:\n%s", out);
        put("lib/Alpha/manager.cfg", "debug = stat\nextra = -nofast \"-append\" \"a b\"\n");
        char lp[PATH_MAX * 2];
        snprintf(lp, sizeof lp, "%s/Alpha/labels.cfg", lib);
        unlink(lp);
    }
    rc = run(&h, out, sizeof out, "show", NULL);
    CHECK(rc == 1, "show without NAME");
    rc = run(&h, out, sizeof out, "frobnicate", NULL);
    CHECK(rc == 1 && !out[0], "unknown command");
    rc = run(&h, out, sizeof out, "list", "--bogus", NULL);
    CHECK(rc == 1, "unknown option");
    rc = run(&h, out, sizeof out, "stop", "alpha", NULL);
    CHECK(rc == 0 && strstr(out, "is not running"), "stop a stopped VM: %s", out);
    rc = run(&h, out, sizeof out, "stop", "alpha", "--timeout", "x", NULL);
    CHECK(rc == 1, "bad --timeout");
    rc = run(&h, out, sizeof out, "open", "alpha", NULL);
    CHECK(rc == 1, "open on Linux");
    rc = run(&h, out, sizeof out, "start", "bad", NULL);
    CHECK(rc == 1, "start a VM with a broken vm.cfg");
    rc = run(&h, out, sizeof out, "start", "twin", NULL);
    CHECK(rc == 1, "start: no disk to boot");
    rc = run(&h, out, sizeof out, "help", NULL);
    CHECK(rc == 0 && strstr(out, "vslop start NAME"), "help");
    snap_calls = 0;
    rc = run(&h, out, sizeof out, "snapshot", "beta", "take", "s1", "-note", "hi", NULL);
    snprintf(p, sizeof p, "%s/beta|take|s1|-note|hi", lib);
    CHECK(rc == 7 && snap_calls == 1 && !strcmp(snap_args, p), "snapshot passes on: %s", snap_args);
    rc = run(&h, out, sizeof out, "snapshot", "--library", root, "beta", "list", NULL);
    CHECK(rc == 1 && snap_calls == 1, "snapshot --library elsewhere: no such VM");

    /* vslop set: the manager's checks and vslop's, a round trip through vm.cfg */
    h.check_opt = stub_check_opt;
    h.save_file = stub_save_file;
    h.clone = stub_clone;
    h.random = stub_random;
    put("lib/Delta/vm.cfg", "# my own comment\nformat = 2\nname = Delta\nm = 512\nhda = d.img\nserial = tcp:7001,token=k3y\nrtc = utc\n");
    rc = run(&h, out, sizeof out, "set", "delta", "--list", NULL);
    CHECK(rc == 0 && strstr(out, "  m                512") && strstr(out, "  rtc              utc") && strstr(out, "  smp              -") &&
          strstr(out, "(memory in MB, 16 to 1048576)") && strstr(out, "(as vslop's -werror)") && !strstr(out, "  format ") && !strstr(out, "  sandbox "),
          "set --list:\n%s", out);
    rc = run(&h, out, sizeof out, "set", "delta", "m=2048", "smp=4", "net=user", "net=user,model=e1000e", "note=Two cards", "usb=on",
             "--rtc=local", "virtio-input=on", "share=docs=/srv/docs,ro", NULL);
    char *tx = slurp("lib/Delta/vm.cfg");
    CHECK(rc == 0 && saves == 1 && strstr(out, "Changed \"Delta\": m=2048") && strstr(tx, "# my own comment\n") && strstr(tx, "\nm = 2048\n") &&
          strstr(tx, "\nsmp = 4\n") && strstr(tx, "\nnet = user\nnet = user,model=e1000e\n") && strstr(tx, "\nnote = Two cards\n") &&
          strstr(tx, "\nusb\n") && strstr(tx, "\nrtc = local\n") && strstr(tx, "\nvirtio-input\n") && strstr(tx, "\nshare = docs=/srv/docs,ro\n") &&
          strstr(tx, "serial = tcp:7001,token=k3y"), "set round trip (%d):\n%s", rc, tx);
    free(tx);
    VlVm dv;
    CHECK(vl_find(&c, "delta", &dv, err, sizeof err) && dv.ok && dv.vm.ram_mb == 2048 && dv.vm.cpus == 4 && dv.vm.nnic == 1 && dv.vm.usb,
          "set: read back by the manager's parser");
    rc = run(&h, out, sizeof out, "set", "delta", "net=user,model=virtio", "smp=", "usb=off", "virtio-input=", "rtc=", NULL);   /* first net replaces both */
    tx = slurp("lib/Delta/vm.cfg");
    CHECK(rc == 0 && strstr(tx, "\nnet = user,model=virtio\n") && !strstr(tx, "e1000e") && !strstr(tx, "smp") && !strstr(tx, "\nusb\n") &&
          !strstr(tx, "virtio-input") && !strstr(tx, "rtc"), "set: replace and remove:\n%s", tx);
    free(tx);
    /* refusals: the reason, and vm.cfg untouched */
    static const struct { const char *arg, *why; } sbad[] = {
        { "m=8", "16 to 1048576" }, { "m=lots", "16 to 1048576" }, { "smp=65", "1 to 64" }, { "boot=cx", "a (floppy), c (disk) and d (CD)" },
        { "uuid=12345", "hex digits" }, { "vnc=0.0.0.0:5901", "needs a password file" }, { "control=5555", "token of 8" },
        { "control=5555,token=short", "token of 8" }, { "nonsense=1", "not a vm.cfg key" }, { "format=3", "not a vm.cfg key" },
        { "sandbox=on", "not a vm.cfg key" }, { "rtc=bogus", "-rtc: utc or local, not bogus" }, { "os=beos", "windows11, linux" },
        { "kbd=de", "us or fi" }, { "usb=maybe", "on or off" }, { "disk=bus=sata,file=x.img", "bus=ide|ahci|virtio" },
        { "share=nodir", "TAG=FOLDER" }, { "usb-device=12:34", "4 hex digits" }, { "note=a\x01b", "no control characters" },
        { "m", "KEY=VALUE" }, { "=5", "KEY=VALUE" }, { "vnc=5901,password=nope.txt", "password file nope.txt does not exist" },
    };
    char *before = slurp("lib/Delta/vm.cfg");
    int saves0 = saves;
    for (size_t i = 0; i < sizeof sbad / sizeof sbad[0]; i++) {
        char eo[4096] = "";
        fflush(stderr);
        int se = dup(2), pf[2];
        if (pipe(pf)) break;
        dup2(pf[1], 2); close(pf[1]);
        rc = run(&h, out, sizeof out, "set", "delta", "m=1024", sbad[i].arg, NULL);
        fflush(stderr);
        dup2(se, 2); close(se);
        ssize_t got = read(pf[0], eo, sizeof eo - 1);
        close(pf[0]);
        eo[got > 0 ? got : 0] = 0;
        CHECK(rc == 1 && strstr(eo, sbad[i].why), "set %s: rc %d, said: %s", sbad[i].arg, rc, eo);
    }
    rc = run(&h, out, sizeof out, "set", "delta", "net=user", "net=none", NULL);
    CHECK(rc == 1, "net=none after a card refused");
    rc = run(&h, out, sizeof out, "set", "delta", "vnc=5901", "control=5901,token=abcdefgh", NULL);
    CHECK(rc == 1, "vnc and control on one port refused");
    tx = slurp("lib/Delta/vm.cfg");
    CHECK(saves == saves0 && !strcmp(tx, before), "refused sets wrote nothing");
    free(tx); free(before);
    rc = run(&h, out, sizeof out, "set", "bad", "m=512", NULL);
    CHECK(rc == 1 && saves == saves0, "set on a broken vm.cfg refused");
    rc = run(&h, out, sizeof out, "set", "delta", NULL);
    CHECK(rc == 1, "set without KEY=VALUE: usage");

    /* -tpm-protect user: the TPM's state is sealed with the VM's UUID - a
     * new UUID (or none) is refused while the state file is encrypted */
    put("lib/Uni/vm.cfg", "format = 2\nname = Uni\nm = 512\nhda = d.img\ntpm = tpm.state\n"
        "uuid = 11111111-2222-4333-8444-555555555555\ntpm-protect = user\n");
    put("lib/Uni/tpm.state", "vslopTPM\x01");   /* tpm_file.h's protected form starts with the magic */
    run_err = 1;
    saves0 = saves;
    rc = run(&h, out, sizeof out, "set", "uni", "uuid=22222222-2222-4333-8444-555555555555", NULL);
    CHECK(rc == 1 && saves == saves0 && strstr(out, "sealed with the VM's UUID") && strstr(out, "tpm-protect=none") &&
          strstr(out, "Keep the UUID"), "set uuid= on a sealed TPM state refused, saying what to do: %s", out);
    rc = run(&h, out, sizeof out, "set", "uni", "uuid=", NULL);
    CHECK(rc == 1 && saves == saves0, "removing the UUID of a sealed TPM state refused: %s", out);
    rc = run(&h, out, sizeof out, "set", "uni", "tpm-protect=none", "uuid=22222222-2222-4333-8444-555555555555", NULL);
    CHECK(rc == 1 && saves == saves0, "tpm-protect=none with a new UUID at once refused (the state is still sealed): %s", out);
    rc = run(&h, out, sizeof out, "set", "uni", "uuid=11111111-2222-4333-8444-555555555555", "m=1024", NULL);
    CHECK(rc == 0 && saves == saves0 + 1, "the same UUID again is fine: %s", out);
    put("lib/Uni/tpm.state", "\x01plain");   /* tpm-protect=none started once: plain again */
    rc = run(&h, out, sizeof out, "set", "uni", "uuid=33333333-2222-4333-8444-555555555555", NULL);
    CHECK(rc == 0 && saves == saves0 + 2, "a plain TPM state: the UUID may change (sealed at the next start with it): %s", out);
    put("lib/Uni/tpm.state", "vslopTPM\x01");
    put("lib/Uni/vm.cfg", "format = 2\nname = Uni\nm = 512\nhda = d.img\ntpm = tpm.state\nuuid = 11111111-2222-4333-8444-555555555555\n");
    rc = run(&h, out, sizeof out, "set", "uni", "uuid=44444444-2222-4333-8444-555555555555", NULL);
    CHECK(rc == 1 && saves == saves0 + 2, "tpm-protect off in vm.cfg but the file still sealed (not started since): refused: %s", out);
    char tsp[PATH_MAX + 32];
    snprintf(tsp, sizeof tsp, "%s/Uni/tpm.state", lib);
    unlink(tsp);
    put("lib/Uni/vm.cfg", "format = 2\nname = Uni\nm = 512\nhda = d.img\ntpm = tpm.state\nuuid = 11111111-2222-4333-8444-555555555555\ntpm-protect = user\n");
    rc = run(&h, out, sizeof out, "set", "uni", "uuid=55555555-2222-4333-8444-555555555555", NULL);
    CHECK(rc == 0 && saves == saves0 + 3, "no TPM state yet: the UUID may change: %s", out);
    put("lib/Uni/tpm.state", "vslopTPM\x01");
    clones = 0;
    rc = run(&h, out, sizeof out, "clone", "uni", "Unicopy", NULL);
    CHECK(rc == 0 && clones == 1 && strstr(out, "the TPM's state is not copied (it is encrypted for this Windows user and bound to the source's UUID)") &&
          strstr(out, "recovery key"), "clone of a sealed TPM: says the state is not copied: %s", out);
    for (int i = 0; i < cplan.njob; i++) CHECK(!strstr(cjobs[i][0], "tpm.state"), "clone copies no TPM state: %s", cjobs[i][0]);
    put("lib/Uni/tpm.state", "\x01plain");
    rc = run(&h, out, sizeof out, "clone", "uni", "Unicopy2", NULL);
    CHECK(rc == 0 && strstr(out, "the TPM's state is not copied: the clone starts with a new, empty TPM"), "clone of a plain TPM: the note too: %s", out);
    rc = run(&h, out, sizeof out, "clone", "delta", "Deltacopy", NULL);
    CHECK(rc == 0 && !strstr(out, "TPM"), "clone without a TPM: no note: %s", out);
    clones = 0;
    run_err = 0;

    /* a saved VM (snapshots.cfg: the current snapshot is "Saved state" with a state) */
    put("lib/Delta/snapshots.cfg", "format = 1\ndisk = d.img\ncurrent = 2\ntop = 3\n\nsnapshot = 1\nparent = 0\nname = Saved state\nimages = 1\n"
        "\nsnapshot = 2\nparent = 1\nname = Saved state\nstate = Snapshots/{11111111-2222-4333-8444-555555555555}.state\nimages = 2\n");
    rc = run(&h, out, sizeof out, "list", NULL);
    CHECK(strstr(out, "Delta ") && strstr(out, " saved "), "list shows saved:\n%s", out);
    saves0 = saves;
    rc = run(&h, out, sizeof out, "set", "delta", "m=1024", NULL);
    CHECK(rc == 1 && saves == saves0, "set on a saved VM refused");
    put("lib/Delta/snapshots.cfg", "format = 1\ndisk = d.img\ncurrent = 1\ntop = 3\n\nsnapshot = 1\nparent = 0\nname = Saved state\nimages = 1\n"
        "\nsnapshot = 2\nparent = 1\nname = Saved state\nstate = Snapshots/{11111111-2222-4333-8444-555555555555}.state\nimages = 2\n");
    rc = run(&h, out, sizeof out, "list", NULL);
    CHECK(!strstr(out, " saved "), "not saved: the current snapshot has no state:\n%s", out);
    unlink(strcat(strcpy(ed0, lib), "/Delta/snapshots.cfg"));

    /* vslop clone: the plan (what is copied, what is named by its full
     * path), the new vm.cfg, the refusals */
    put("lib/Echo/vm.cfg", "# comment\nformat = 2\nname = Echo\nm = 512\nbios = OVMF.fd\nhda = sys.vbox\ncdrom = inst.iso\n"
        "disk = data.img\ndisk = sub/data.img,bus=ide\ndisk = tools.iso,media=cdrom\ndisk = /abs/ro.img,ro\n"
        "tpm = /elsewhere/vm.tpm\nbios-vars = vars.fd\nfda = boot.img\nkernel = vmlinuz\nsnapdir = snaps\n"
        "share = h=hostdir,ro\nvnc = 5905,password=pw.txt\nuuid = 11111111-2222-4333-8444-555555555555\n"
        "net = user,host,mac=02:00:00:00:00:01\nnet = user,model=e1000e\nnet = internal=lab,model=virtio\n");
    put("lib/Echo/vars.fd", "v");
    put("lib/Echo/manager.cfg", "debug = stat\n");
    put("lib/Echo/labels.cfg", "group = G\n");
    rc = run(&h, out, sizeof out, "clone", "echo", "Foxtrot", NULL);
    char ed[PATH_MAX + 16];
    snprintf(ed, sizeof ed, "%s/Echo/", lib);
#define CJ(i, s_, d_, k_) (cplan.njob > (i) && !strcmp(cjobs[i][0], s_) && !strcmp(cjobs[i][1], d_) && cjob[i].kind == (k_))
    {
        char s0[PATH_MAX + 32], s1[PATH_MAX + 32], s2[PATH_MAX + 32], s3[PATH_MAX + 32], s4[PATH_MAX + 32], s5[PATH_MAX + 32];
        snprintf(s0, sizeof s0, "%ssys.vbox", ed); snprintf(s1, sizeof s1, "%sdata.img", ed); snprintf(s2, sizeof s2, "%ssub/data.img", ed);
        char s6[PATH_MAX + 32];
        snprintf(s3, sizeof s3, "%sboot.img", ed); snprintf(s4, sizeof s4, "%svars.fd", ed); snprintf(s5, sizeof s5, "%smanager.cfg", ed);
        snprintf(s6, sizeof s6, "%slabels.cfg", ed);
        CHECK(rc == 0 && clones == 1 && cplan.njob == 7 && CJ(0, s0, "sys.vdi", DC_DISK) && CJ(1, s1, "data.img", DC_DISK) &&
              CJ(2, s2, "data-2.img", DC_DISK) && CJ(3, s4, "vars.fd", DC_FILE) && CJ(4, s3, "boot.img", DC_FILE) && CJ(5, s5, "manager.cfg", DC_FILE) &&
              CJ(6, s6, "labels.cfg", DC_FILE),
              "clone's copies: %d jobs: %s>%s %s>%s %s>%s", cplan.njob, cjobs[0][0], cjobs[0][1], cjobs[1][0], cjobs[1][1], cjobs[2][0], cjobs[2][1]);
    }
    CHECK(strstr(cdst, "/lib/Foxtrot") && strstr(ctmp, "/lib/.Foxtrot.clone") && strstr(out, "Cloned \"Echo\" as \"Foxtrot\""), "clone's folders: %s %s; %s", cdst, ctmp, out);
    {
        char want[64][PATH_MAX + 64];
        int nw = 0;
        snprintf(want[nw++], sizeof want[0], "\nname = Foxtrot\n");
        snprintf(want[nw++], sizeof want[0], "\nhda = sys.vdi\n");
        snprintf(want[nw++], sizeof want[0], "\nbios = %sOVMF.fd\n", ed);
        snprintf(want[nw++], sizeof want[0], "\ncdrom = %sinst.iso\n", ed);
        snprintf(want[nw++], sizeof want[0], "\ndisk = file=data.img\n");
        snprintf(want[nw++], sizeof want[0], "\ndisk = bus=ide,file=data-2.img\n");
        snprintf(want[nw++], sizeof want[0], "\ndisk = media=cdrom,file=%stools.iso\n", ed);
        snprintf(want[nw++], sizeof want[0], "\ndisk = ro,file=/abs/ro.img\n");
        snprintf(want[nw++], sizeof want[0], "\ntpm = vm.tpm\n");
        snprintf(want[nw++], sizeof want[0], "\nbios-vars = vars.fd\n");
        snprintf(want[nw++], sizeof want[0], "\nfda = boot.img\n");
        snprintf(want[nw++], sizeof want[0], "\nkernel = %svmlinuz\n", ed);
        snprintf(want[nw++], sizeof want[0], "\nsnapdir = snaps\n");
        snprintf(want[nw++], sizeof want[0], "\nshare = h=%shostdir,ro\n", ed);
        snprintf(want[nw++], sizeof want[0], "\nvnc = 5905,password=%spw.txt\n", ed);
        snprintf(want[nw++], sizeof want[0], "\nuuid = a5a5a5a5-a5a5-45a5-a5a5-a5a5a5a5a5a5\n");
        snprintf(want[nw++], sizeof want[0], "# comment\n");
        snprintf(want[nw++], sizeof want[0], "\nnet = user,host,mac=52:54:00:a5:a5:a5\n");   /* new MACs */
        snprintf(want[nw++], sizeof want[0], "\nnet = user,model=e1000e,mac=52:54:00:a5:a5:a5\n");
        snprintf(want[nw++], sizeof want[0], "\nnet = internal=lab,model=virtio,mac=52:54:00:a5:a5:a5\n");   /* an internal card too */
        for (int i = 0; i < nw; i++) CHECK(strstr(ccfg, want[i]), "clone's vm.cfg has %s:\n%s", want[i], ccfg);
    }
    rc = run(&h, out, sizeof out, "clone", "echo", "foxtrot", NULL);
    CHECK(rc == 1 && clones == 1, "clone onto a VM that exists refused");
    rc = run(&h, out, sizeof out, "clone", "echo", "Kilo", "--keep-mac", NULL);
    CHECK(rc == 0 && clones == 2 && strstr(ccfg, "\nnet = user,host,mac=02:00:00:00:00:01\n") && strstr(ccfg, "\nnet = user,model=e1000e\n") &&
          strstr(ccfg, "\nnet = internal=lab,model=virtio\n"),
          "clone --keep-mac keeps them:\n%s", ccfg);
    clones--;
    /* --linked: no copies of the disks it writes, each named by the
     * snapshot's image; the plan says which snapshot and the new folder */
    rc = run(&h, out, sizeof out, "clone", "echo", "Lima", "--linked", "snap1", NULL);
    CHECK(rc == 1 && clones == 1, "--linked without the host's lookup refused");
    h.linked_image = stub_linked_image;
    rc = run(&h, out, sizeof out, "clone", "echo", "Lima", "--linked", "snap1", NULL);
    {
        char s0[PATH_MAX + 32], w0[PATH_MAX + 64], w1[PATH_MAX + 64], w2[PATH_MAX + 64];
        snprintf(s0, sizeof s0, "%ssys.vbox", ed);
        snprintf(w0, sizeof w0, "\nhda = %sSnapshots/sys.vbox\n", ed);
        snprintf(w1, sizeof w1, "\ndisk = file=%sSnapshots/data.img\n", ed);
        snprintf(w2, sizeof w2, "\ndisk = bus=ide,file=%sSnapshots/data.img\n", ed);
        CHECK(rc == 0 && clones == 2 && cplan.linked && !strcmp(cplan.linked, "snap1") && cplan.dst_name && !strcmp(cplan.dst_name, "Lima") &&
              cplan.njob == 7 && cjob[0].kind == DC_LINK && !strcmp(cjobs[0][0], s0) && cjob[1].kind == DC_LINK && cjob[2].kind == DC_LINK &&
              cjob[3].kind == DC_FILE && strstr(out, "(linked to snapshot \"snap1\")"),
              "clone --linked's plan: %d jobs, %s; %s", cplan.njob, cjobs[0][0], out);
        CHECK(strstr(ccfg, w0) && strstr(ccfg, w1) && strstr(ccfg, w2) && strstr(ccfg, "mac=52:54:00:a5:a5:a5"), "clone --linked's vm.cfg:\n%s", ccfg);
    }
    rc = run(&h, out, sizeof out, "clone", "echo", "Mike", "--linked", "nope", NULL);
    CHECK(rc == 1 && clones == 2, "--linked to no such snapshot refused");
    rc = run(&h, out, sizeof out, "clone", "echo", "Mike", "--linked", NULL);
    CHECK(rc == 1 && clones == 2, "--linked without SNAPSHOT: usage");
    clones--;
    rc = run(&h, out, sizeof out, "clone", "echo", "Fox/trot", NULL);
    CHECK(rc == 1 && clones == 1, "clone to a bad name refused");
    rc = run(&h, out, sizeof out, "clone", "echo", NULL);
    CHECK(rc == 1 && clones == 1, "clone without NEWNAME: usage");
    rc = run(&h, out, sizeof out, "clone", "bad", "Golf", NULL);
    CHECK(rc == 1 && clones == 1, "clone of a broken vm.cfg refused");
    clone_ret = 0;
    rc = run(&h, out, sizeof out, "clone", "echo", "Golf", NULL);
    CHECK(rc == 1 && clones == 2, "a failed copy is the command's failure");
    clone_ret = 1;

    /* a running VM (running.pid naming this process): its disk is busy for another */
    char pidl[64];
    unsigned long long t;
    int z;
    vlp_proc_start((long)getpid(), &t, &z);
    snprintf(pidl, sizeof pidl, "%ld %llu\n", (long)getpid(), t);
    put("lib/Alpha/running.pid", pidl);
    put("lib/Alpha/disk.img", "x");
    rc = run(&h, out, sizeof out, "list", NULL);
    CHECK(strstr(out, "running"), "running.pid seen:\n%s", out);
    rc = run(&h, out, sizeof out, "set", "alpha", "m=1024", NULL);
    CHECK(rc == 1 && saves == saves0, "set on a running VM refused");
    rc = run(&h, out, sizeof out, "clone", "alpha", "Hotel", NULL);
    CHECK(rc == 1 && clones == 2, "clone of a running VM refused");
    vl_find(&c, "Ünicode \"q\"", &one, err, sizeof err);
    CHECK(vl_disk_busy(&c, &one, err, sizeof err) && strstr(err, "is in use by the running VM"), "disk busy: %s", err);
    run_err = 1;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", "x", NULL);
    CHECK(rc == 1 && snap_calls == 1 && strstr(out, "started by an older vslop: power it off and start it again from the manager to take live snapshots") &&
          strstr(out, "vslop start \"Alpha\""), "snapshot take while running, no control pipe: refused, saying why: %s", out);
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "restore", "x", NULL);
    CHECK(rc == 1 && snap_calls == 1 && strstr(out, "to restore live snapshots"), "and restore: %s", out);
    run_err = 0;
    /* live snapshots: take and restore through the control pipe; the rest refused */
    h.ctl = fake_ctl;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", "my snap", "-note", "50% done\\nok", NULL);
    CHECK(rc == 0 && ctl_calls == 1 && snap_calls == 1 && !strcmp(ctl_id, "Alpha") &&
          !strcmp(ctl_cmd, "snapshot take my%20snap 50%25%20done\\nok") && strstr(out, "took snapshot"), "live take: %s / %s", ctl_cmd, out);
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "restore", "my snap", "-keep", "before\tit", NULL);
    CHECK(rc == 0 && ctl_calls == 2 && !strcmp(ctl_cmd, "snapshot restore my%20snap before%09it"), "live restore -keep: %s", ctl_cmd);
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "delete", "my snap", NULL);
    CHECK(rc == 1 && ctl_calls == 2 && snap_calls == 1, "delete while running: refused");
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", "a", "-keep", "b", NULL);
    CHECK(rc == 1 && ctl_calls == 2, "take -keep: usage");
    rc = run(&h, out, sizeof out, "show", "alpha", NULL);
    CHECK(rc == 0 && strstr(out, "Guest IP:       10.0.2.15, fd00::7\n") && !strchr(out, 0x1b), "show: the guest's addresses only:\n%s", out);
    rc = run(&h, out, sizeof out, "stop", "alpha", "--timeout", "0", NULL);
    CHECK(rc == 0 && !strcmp(ctl_cmd, "shutdown 120") && strstr(out, "Asked the guest agent"), "stop through the agent: %s", out);
    ctl_calls -= 2;
    ctl_ret = 0;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", "z", NULL);
    CHECK(rc == 1 && ctl_calls == 3, "the VM's refusal: exit 1");
    char longn[1200];
    memset(longn, ' ', sizeof longn - 1); longn[sizeof longn - 1] = 0;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", longn, NULL);
    CHECK(rc == 1 && ctl_calls == 3, "a name too long to encode: refused before the pipe");
    /* stop --save: "savestate" on the pipe; its refusal is the command's */
    rc = run(&h, out, sizeof out, "stop", "alpha", "--save", "--timeout", "0", NULL);
    CHECK(rc == 1 && ctl_calls == 4 && !strcmp(ctl_cmd, "savestate"), "stop --save refused by the VM: %s", ctl_cmd);
    ctl_ret = 1;
    rc = run(&h, out, sizeof out, "stop", "alpha", "--save", "--timeout", "0", NULL);
    CHECK(rc == 0 && ctl_calls == 5 && strstr(out, "Saved the state of \"Alpha\""), "stop --save: %s", out);
    rc = run(&h, out, sizeof out, "stop", "alpha", "--save", "--force", NULL);
    CHECK(rc == 1 && ctl_calls == 5, "stop --save --force refused");
    CHECK(VMLIB_CTL_WAIT_MS("savestate") > 60000 && VMLIB_CTL_WAIT_MS("poweroff") == 5000, "savestate's answer may take long");
    /* vslop usb: the list, attach (by bus ID or VID:PID; an unshared one is refused with the manual
     * share steps - option B: vslop never binds, only vslop-manager does), detach, the refusals */
    ctl_ret = 1;
    rc = run(&h, out, sizeof out, "usb", "alpha", NULL);
    CHECK(rc == 1 && !out[0], "usb without usb_list (VMLIB_NO_USBIP): refused");
    h.usb_list = stub_usb_four;
    usb_calls = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", NULL);
    CHECK(rc == 0 && usb_calls == 1 && strstr(out, "1-4      0781:5581  shared") && strstr(out, "1-7      10c4:ea60  not shared") &&
          strstr(out, "2-1      046d:c52b  in use") && !strstr(out, "Old stick") && strstr(out, "attach BUSID|VID:PID") && !strstr(out, "--share"),
          "usb list:\n%s", out);
    usb_mode = 1;
    rc = run(&h, out, sizeof out, "usb", "alpha", "list", NULL);
    CHECK(rc == 1 && strstr(out, "usbipd-win is not installed") && strstr(out, "winget install --exact --id dorssel.usbipd-win") &&
          strstr(out, "https://github.com/dorssel/usbipd-win/releases") && strstr(out, ".msi"), "usbipd-win missing:\n%s", out);
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-4", NULL);
    CHECK(rc == 1 && ctl_calls == 5 && strstr(out, "winget install"), "attach without usbipd-win: %s", out);
    usb_mode = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-4", NULL);
    CHECK(rc == 0 && ctl_calls == 6 && !strcmp(ctl_cmd, "usb attach 1-4") && !strcmp(ctl_id, "Alpha") && strstr(out, "attach 1-4 ?[31mok") &&
          !strchr(out, 0x1b), "attach 1-4 (the answer cleaned): %s / %s", ctl_cmd, out);
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "0781:5581", NULL);
    CHECK(rc == 0 && ctl_calls == 7 && !strcmp(ctl_cmd, "usb attach 1-4"), "attach by VID:PID: %s", ctl_cmd);
    run_err = 1;   /* the refusals below print to stderr: take it into out too */
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-7", NULL);
    CHECK(rc == 1 && ctl_calls == 7 && strstr(out, "usbipd bind --busid 1-7") && strstr(out, "vslop-manager"),
          "attach of an unshared device: refused with the manual share steps (option B): %s", out);
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-7", "--share", NULL);
    CHECK(rc == 1 && ctl_calls == 7 && strstr(out, "--share is gone") && strstr(out, "usbipd bind -b BUSID"),
          "--share is refused with the pointer to the manager (vslop never binds): %s", out);
    run_err = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "2-1", NULL);
    CHECK(rc == 1 && ctl_calls == 7, "a device another client has: refused");
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "9-9", NULL);
    CHECK(rc == 1 && ctl_calls == 7, "a device not plugged in: refused");
    usb_calls = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "detach", "1-4", NULL);
    CHECK(rc == 0 && usb_calls == 0 && ctl_calls == 8 && !strcmp(ctl_cmd, "usb detach 1-4"), "detach by bus ID, no list needed: %s", ctl_cmd);
    rc = run(&h, out, sizeof out, "usb", "alpha", "detach", "1-4;x", NULL);
    CHECK(rc == 1 && ctl_calls == 8, "a bus ID with other characters: refused");
    run_err = 1;
    rc = run(&h, out, sizeof out, "usb", "alpha", "list", "--share", NULL);
    CHECK(rc == 1 && strstr(out, "--share is gone"), "--share with list: refused with the pointer");
    run_err = 0;
    rc = run(&h, out, sizeof out, "usb", "beta", "attach", "1-4", NULL);
    CHECK(rc == 1 && ctl_calls == 8, "attach to a VM that is not running: refused");
    ctl_ret = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "detach", "1-4", NULL);
    CHECK(rc == 1 && ctl_calls == 9, "the VM's refusal: exit 1");
    ctl_ret = 1;
    rc = run(&h, out, sizeof out, "help", NULL);
    CHECK(strstr(out, "vslop usb NAME attach|detach BUSID|VID:PID") && strstr(out, "usbipd bind -b BUSID"), "help names vslop usb and the share steps");
    h.usb_list = NULL;
    h.ctl = vlp_ctl;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "list", NULL);
    CHECK(rc == 7 && snap_calls == 2, "snapshot list while running");
    put("lib/Alpha/running.pid", "1 12345\n");   /* a stale file: PID 1 started at another time */
    rc = run(&h, out, sizeof out, "list", NULL);
    CHECK(!strstr(out, "  running"), "stale running.pid:\n%s", out);

    char rm[PATH_MAX + 16];
    snprintf(rm, sizeof rm, "rm -rf '%s'", root);
    if (system(rm)) {}
    printf("%s: %d checks%s\n", fails ? "FAIL" : "PASS", checks, fails ? "" : ": library, names, start's command line = the manager's, list, show, errors, a frozen disk's VM");
    printf("%s: %d checks%s\n", fails ? "FAIL" : "PASS", checks, fails ? "" : ": library, names, start's command line = the manager's, list, show, usb, errors");
    return fails ? 1 : 0;
}
