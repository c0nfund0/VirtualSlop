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
static int usb_mode, share_calls; static char share_id[64];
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
static int stub_usb_share(const char *busid, char *err, size_t errn)
{
    (void)err; (void)errn;
    share_calls++;
    snprintf(share_id, sizeof share_id, "%s", busid);
    return 1;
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
    if (ctl_ret > 0 && !strncmp(cmd, "usb ", 4)) snprintf(reply, replyn, "%s \x1b[31mok", cmd + 4);   /* a VM's answer with a control sequence */
    else if (ctl_ret > 0) snprintf(reply, replyn, "took snapshot");
    else if (!ctl_ret) snprintf(err, errn, "snapshot take: refused here");
    return ctl_ret;
}
/* run a command, its stdout into out */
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
    int save = dup(1);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    dup2(f, 1); close(f);
    int rc = vmlib_main(argc, argv, h);
    fflush(stdout);
    dup2(save, 1); close(save);
    size_t got = 0;
    char *b = vlp_read_file(tmp, 1 << 20, &got);
    snprintf(out, n, "%s", b ? b : "");
    free(b);
    return rc;
}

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
    vl_find(&c, "Ünicode \"q\"", &one, err, sizeof err);
    CHECK(vl_disk_busy(&c, &one, err, sizeof err) && strstr(err, "is in use by the running VM"), "disk busy: %s", err);
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", "x", NULL);
    CHECK(rc == 1 && snap_calls == 1, "snapshot take while running, no control pipe: refused");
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
    ctl_ret = 0;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", "z", NULL);
    CHECK(rc == 1 && ctl_calls == 3, "the VM's refusal: exit 1");
    char longn[1200];
    memset(longn, ' ', sizeof longn - 1); longn[sizeof longn - 1] = 0;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "take", longn, NULL);
    CHECK(rc == 1 && ctl_calls == 3, "a name too long to encode: refused before the pipe");
    /* vslop usb: the list, attach (by bus ID or VID:PID; --share first for an unshared one), detach, the refusals */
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
    CHECK(rc == 1 && ctl_calls == 3 && strstr(out, "winget install"), "attach without usbipd-win: %s", out);
    usb_mode = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-4", NULL);
    CHECK(rc == 0 && ctl_calls == 4 && !strcmp(ctl_cmd, "usb attach 1-4") && !strcmp(ctl_id, "Alpha") && strstr(out, "attach 1-4 ?[31mok") &&
          !strchr(out, 0x1b), "attach 1-4 (the answer cleaned): %s / %s", ctl_cmd, out);
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "0781:5581", NULL);
    CHECK(rc == 0 && ctl_calls == 5 && !strcmp(ctl_cmd, "usb attach 1-4"), "attach by VID:PID: %s", ctl_cmd);
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-7", NULL);
    CHECK(rc == 1 && ctl_calls == 5 && share_calls == 0, "attach of an unshared device without --share: refused");
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "1-7", "--share", NULL);
    CHECK(rc == 1 && ctl_calls == 5 && share_calls == 0, "--share where vslop cannot share (Linux): refused");
    h.usb_share = stub_usb_share;
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "10C4:EA60", "--share", NULL);
    CHECK(rc == 0 && share_calls == 1 && !strcmp(share_id, "1-7") && ctl_calls == 6 && !strcmp(ctl_cmd, "usb attach 1-7") && strstr(out, "Sharing 1-7"),
          "attach --share: shared, then attached: %s / %s", ctl_cmd, out);
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "2-1", NULL);
    CHECK(rc == 1 && ctl_calls == 6, "a device another client has: refused");
    rc = run(&h, out, sizeof out, "usb", "alpha", "attach", "9-9", NULL);
    CHECK(rc == 1 && ctl_calls == 6, "a device not plugged in: refused");
    usb_calls = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "detach", "1-4", NULL);
    CHECK(rc == 0 && usb_calls == 0 && ctl_calls == 7 && !strcmp(ctl_cmd, "usb detach 1-4"), "detach by bus ID, no list needed: %s", ctl_cmd);
    rc = run(&h, out, sizeof out, "usb", "alpha", "detach", "1-4;x", NULL);
    CHECK(rc == 1 && ctl_calls == 7, "a bus ID with other characters: refused");
    rc = run(&h, out, sizeof out, "usb", "alpha", "list", "--share", NULL);
    CHECK(rc == 1, "--share with list: usage");
    rc = run(&h, out, sizeof out, "usb", "beta", "attach", "1-4", NULL);
    CHECK(rc == 1 && ctl_calls == 7, "attach to a VM that is not running: refused");
    ctl_ret = 0;
    rc = run(&h, out, sizeof out, "usb", "alpha", "detach", "1-4", NULL);
    CHECK(rc == 1 && ctl_calls == 8, "the VM's refusal: exit 1");
    ctl_ret = 1;
    rc = run(&h, out, sizeof out, "help", NULL);
    CHECK(strstr(out, "vslop usb NAME attach|detach BUSID|VID:PID [--share]"), "help names vslop usb");
    h.usb_list = NULL; h.usb_share = NULL;
    h.ctl = vlp_ctl;
    rc = run(&h, out, sizeof out, "snapshot", "alpha", "list", NULL);
    CHECK(rc == 7 && snap_calls == 2, "snapshot list while running");
    put("lib/Alpha/running.pid", "1 12345\n");   /* a stale file: PID 1 started at another time */
    rc = run(&h, out, sizeof out, "list", NULL);
    CHECK(!strstr(out, "  running"), "stale running.pid:\n%s", out);

    char rm[PATH_MAX + 16];
    snprintf(rm, sizeof rm, "rm -rf '%s'", root);
    if (system(rm)) {}
    printf("%s: %d checks%s\n", fails ? "FAIL" : "PASS", checks, fails ? "" : ": library, names, start's command line = the manager's, list, show, usb, errors");
    return fails ? 1 : 0;
}
