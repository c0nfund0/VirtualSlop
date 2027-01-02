/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Unit test of src/manager_core.h, the VM manager's logic: vm.cfg round
 * trips of every setting, the manager's side files, VM name rules, Windows
 * command-line quoting against a split that follows CommandLineToArgvW's
 * rules, the one-disk-one-VM check, and .vbox import with good, snapshot and
 * hostile files (plus random corruptions of a good one). Built with ASan and
 * UBSan by tests/test_manager.sh.
 */
#include <fcntl.h>
#include <unistd.h>   /* rmdir: the engine-switch test's folder */
#include "manager_usb.h"   /* and manager_core.h */
#include "manager_capt.h"
#include "manager_cmdline.h"   /* Show command line (0.6) */
#include "manager_disk.h"
#include "manager_cpu.h"
#include "manager_engine.h"   /* the engines (0.7.0): -engine hcs from the manager */
#include "manager_mem.h"
#include "net/net_inet_proto.h"   /* inet_name_ok(): the manager's copy of its rules checked against it */

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int parse_text(const char *text, MgrVm *vm, char *err, size_t errn)
{
    size_t n = strlen(text);
    char *b = (char *)malloc(n + 1);
    memcpy(b, text, n);
    memset(vm->debug, 0, sizeof vm->debug);   /* kept by mgr_vm_parse: manager.cfg's */
    memset(vm->extra, 0, sizeof vm->extra);
    int ok = mgr_vm_parse(b, n, vm, err, errn);
    free(b);
    return ok;
}

static void fill(MgrVm *vm)
{
    memset(vm, 0, sizeof *vm);
    snprintf(vm->name, sizeof vm->name, "Työ kone #1");
    snprintf(vm->os, sizeof vm->os, "windows11");
    vm->ram_mb = 8192; vm->cpus = 4;
    snprintf(vm->bios, sizeof vm->bios, "C:\\vslop tools\\OVMF.fd");
    snprintf(vm->hda, sizeof vm->hda, " disk with spaces at both ends.img ");
    snprintf(vm->cdrom, sizeof vm->cdrom, "\"quoted\" name.iso");
    snprintf(vm->boot, sizeof vm->boot, "dc");
    snprintf(vm->net, sizeof vm->net, "user,nohost");
    vm->usb = 1; vm->nested = 1;
    snprintf(vm->tpm, sizeof vm->tpm, "tpm.state");
    snprintf(vm->kbd, sizeof vm->kbd, "fi");
    vm->control_port = 5555;
    snprintf(vm->control_token, sizeof vm->control_token, "0123456789abcdef");
    vm->nshare = 2;
    snprintf(vm->share[0], MGR_PATH, "home=C:\\Users\\me,ro");
    snprintf(vm->share[1], MGR_PATH, "data=D:\\ä ö 💾");
    vm->nother = 3;
    snprintf(vm->other[0].key, 32, "fda"); snprintf(vm->other[0].val, MGR_PATH, "floppy.img"); vm->other[0].has_val = 1;
    snprintf(vm->other[1].key, 32, "ahci"); vm->other[1].has_val = 0;
    snprintf(vm->other[2].key, 32, "append"); snprintf(vm->other[2].val, MGR_PATH, "console=ttyS0 quiet"); vm->other[2].has_val = 1;
    snprintf(vm->note, sizeof vm->note, "# my note\n#second line\n");
}

static void vm_cfg_tests(void)
{
    MgrVm a, b;
    char out[CFG_MAX_FILE], err[300];
    fill(&a);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err), "write: %s", err);
    memset(&b, 0x55, sizeof b);
    b.debug[0] = b.extra[0] = 0;
    CHECK(parse_text(out, &b, err, sizeof err), "read back: %s\n%s", err, out);
    CHECK(!memcmp(&a, &b, sizeof a), "round trip differs:\n%s", out);
    if (memcmp(&a, &b, sizeof a)) {
        printf(" name [%s] [%s]\n hda [%s] [%s]\n cdrom [%s] [%s]\n note [%s] [%s]\n", a.name, b.name, a.hda, b.hda, a.cdrom, b.cdrom, a.note, b.note);
    }
    /* the written file is what vslop itself accepts */
    {
        size_t n = strlen(out);
        char *cp = (char *)malloc(n + 1);
        memcpy(cp, out, n);
        int cnt = 0;
        char **v = cfg_parse("/vm/vm.cfg", cp, n, &cnt, err, sizeof err);
        CHECK(v != NULL, "vslop refuses the manager's file: %s", err);
        if (v) {
            int seen_hda = 0;
            for (int i = 0; i < cnt; i++) {
                if (!strcmp(v[i], "-hda") && i + 1 < cnt) seen_hda = !strcmp(v[i + 1], "/vm/ disk with spaces at both ends.img ");
                free(v[i]);
            }
            CHECK(seen_hda, "hda through vslop's parser");
            free(v);
        }
        free(cp);
    }
    /* a second write of what was read gives the same text */
    char out2[CFG_MAX_FILE];
    CHECK(mgr_vm_write(&b, out2, sizeof out2, err, sizeof err) && !strcmp(out, out2), "second write differs");

    /* empty VM */
    memset(&a, 0, sizeof a);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err), "empty write");
    CHECK(parse_text(out, &b, err, sizeof err) && !memcmp(&a, &b, sizeof a), "empty round trip");

    /* every preset round trips */
    for (int os = 0; os < MGR_OS_N; os++) {
        memset(&a, 0, sizeof a);
        snprintf(a.name, sizeof a.name, "p%d", os);
        mgr_preset(&a, os, "C:\\fw\\OVMF.fd");
        CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && parse_text(out, &b, err, sizeof err) && !memcmp(&a, &b, sizeof a), "preset %d", os);
    }

    /* the hardware clock: UTC for Linux, local time for Windows, vslop's
     * default (UTC, no line) otherwise; a change of preset replaces it */
    memset(&a, 0, sizeof a);
    mgr_preset(&a, MGR_OS_LINUX, NULL);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(out, "rtc = utc\n"), "Linux preset: rtc = utc");
    mgr_preset(&a, MGR_OS_WIN11, NULL);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(out, "rtc = local\n") && !strstr(out, "rtc = utc") && a.nother == 1,
          "Windows preset: rtc = local");
    mgr_preset(&a, MGR_OS_OTHER, NULL);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && !strstr(out, "rtc") && !a.nother, "Other preset: no rtc line");
    mgr_preset(&a, MGR_OS_LINUX, NULL);
    mgr_preset(&a, MGR_OS_LINUX, NULL);
    CHECK(a.nother == 1, "rtc set once, not twice (%d)", a.nother);
    mgr_preset(&a, MGR_OS_SECURE, "C:\\fw\\OVMF.fd");
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(out, "profile = secure\n") && strstr(out, "net = user,restrict=internet\n") &&
          !a.usb && strstr(out, "bios = "), "secure preset: profile = secure, internet only, UEFI, no USB");
    mgr_preset(&a, MGR_OS_LINUX, NULL);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && !strstr(out, "profile"), "another preset takes the profile away");
    CHECK(mgr_os_index("linux-secure") == MGR_OS_SECURE, "os id linux-secure");
    CHECK(parse_text("rtc = utc\n", &b, err, sizeof err) && b.nother == 1 && !strcmp(b.other[0].key, "rtc"), "rtc kept from vm.cfg: %s", err);

    /* the defaults (2026-12-19): nested off unless "nested = on" (and only that
     * written; "nested = off" from 6a17d97's files reads as off), the Windows
     * preset writes rtc = local, Linux utc; no preset turns nested on */
    CHECK(parse_text("m = 512\n", &b, err, sizeof err) && b.nested == 0 && !b.kbd[0] && !b.tpm[0], "defaults: nested off: %s", err);
    CHECK(mgr_vm_write(&b, out, sizeof out, err, sizeof err) && !strstr(out, "nested"), "nested off: not written");
    b.nested = 1;
    CHECK(mgr_vm_write(&b, out, sizeof out, err, sizeof err) && strstr(out, "\nnested = on\n"), "nested on: nested = on");
    CHECK(parse_text(out, &b, err, sizeof err) && b.nested == 1, "nested = on read back: %s", err);
    CHECK(parse_text("nested\n", &b, err, sizeof err) && b.nested == 1, "old 'nested' line: on");
    CHECK(parse_text("nested = off\n", &b, err, sizeof err) && b.nested == 0, "'nested = off' line: off");
    CHECK(parse_text("tpm = none\nkbd = us\n", &b, err, sizeof err) && !strcmp(b.tpm, "none") && !strcmp(b.kbd, "us"), "tpm = none, kbd = us kept");
    CHECK(mgr_vm_write(&b, out, sizeof out, err, sizeof err) && strstr(out, "\ntpm = none\n") && strstr(out, "\nkbd = us\n"), "and written");
    memset(&a, 0, sizeof a);
    mgr_preset(&a, MGR_OS_WIN11, "C:\\fw\\OVMF.fd");
    CHECK(!a.nested && mgr_other_get(&a, "rtc") && !strcmp(mgr_other_get(&a, "rtc"), "local"), "Windows preset: rtc = local, nested off");
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(out, "\nrtc = local\n") && !strstr(out, "nested"), "Windows preset written");
    CHECK(strstr(out, "\nnet = user,model=e1000e\n") != NULL, "Windows preset: e1000e (Windows setup has its driver)");
    mgr_preset(&a, MGR_OS_LINUX, NULL);
    CHECK(!a.nested && !strcmp(mgr_other_get(&a, "rtc"), "utc"), "Linux preset: rtc = utc");
    mgr_preset(&a, MGR_OS_SECURE, "C:\\fw\\OVMF.fd");
    CHECK(!a.nested && mgr_vm_write(&a, out, sizeof out, err, sizeof err) && !strstr(out, "nested"), "secure preset: no nested line");
    mgr_preset(&a, MGR_OS_OTHER, NULL);
    CHECK(!a.nested && !mgr_other_get(&a, "rtc"), "other preset: vslop's defaults");

    /* switches off, net none, control forms */
    CHECK(parse_text("usb = off\nnested = no\nnet = none\ncontrol = 6000\n", &b, err, sizeof err) &&
          !b.usb && !b.nested && !b.net[0] && b.control_port == 6000 && !b.control_token[0], "switch forms: %s", err);
    CHECK(parse_text("control = 0.0.0.0:6000,token=abcdefgh\n", &b, err, sizeof err) && !b.control_port && b.nother == 1 &&
          !strcmp(b.other[0].key, "control"), "an unusual control value is kept as it is");
    /* errors */
    CHECK(!parse_text("m = lots\n", &b, err, sizeof err) && strstr(err, "line 1") && strstr(err, "'m'"), "bad m: %s", err);
    CHECK(!parse_text("m = 0\n", &b, err, sizeof err), "m 0");
    CHECK(!parse_text("smp = 65\n", &b, err, sizeof err), "smp 65");
    CHECK(!parse_text("smp = -1\n", &b, err, sizeof err), "smp -1");
    CHECK(!parse_text("\nwhatever = 1\n", &b, err, sizeof err) && strstr(err, "line 2: unknown option 'whatever'"), "unknown: %s", err);
    CHECK(!parse_text("usb = sometimes\n", &b, err, sizeof err), "bad switch");
    CHECK(!parse_text("share = a=1\nshare = a=2\nshare = a=3\nshare = a=4\nshare = a=5\nshare = a=6\nshare = a=7\nshare = a=8\nshare = a=9\n",
                      &b, err, sizeof err) && strstr(err, "more than 8"), "too many shares: %s", err);
    {
        char big[MGR_PATH + 40];
        memset(big, 'x', sizeof big); memcpy(big, "hda = ", 6); big[sizeof big - 2] = '\n'; big[sizeof big - 1] = 0;
        CHECK(!parse_text(big, &b, err, sizeof err) && strstr(err, "too long"), "long hda: %s", err);
    }
    /* values the manager refuses to write */
    fill(&a);
    snprintf(a.hda, sizeof a.hda, "bad\nline");
    CHECK(!mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(err, "'hda'"), "newline in a value");
    fill(&a);
    snprintf(a.hda, sizeof a.hda, "bad\xC3");
    CHECK(!mgr_vm_write(&a, out, sizeof out, err, sizeof err), "broken UTF-8 in a value");
    CHECK(!mgr_vm_write(&b, out, 100, err, sizeof err) || 1, "small buffer does not overflow");
    fill(&a);
    CHECK(!mgr_vm_write(&a, out, 300, err, sizeof err), "too small a buffer fails");

    /* side files */
    memset(&a, 0, sizeof a);
    {   /* Settings' debug boxes: words without a box are kept */
        static const char *const nm[] = { "stat", "net", "keys" };
        char o[128], s[12];
        mgr_debug_set(o, sizeof o, "net,vgpu,stat,snap", nm, 3, 5);
        CHECK(!strcmp(o, "stat,keys,vgpu,snap"), "debug: boxes, then the others kept: %s", o);
        mgr_debug_set(o, sizeof o, "stat,net", nm, 3, 0);
        CHECK(!o[0], "debug: all unticked: %s", o);
        mgr_debug_set(o, sizeof o, ",,networks,", nm, 3, 2);
        CHECK(!strcmp(o, "net,networks"), "debug: a longer word is another: %s", o);
        mgr_debug_set(s, sizeof s, "gpuflushes,a", nm, 3, 1);
        CHECK(!strcmp(s, "stat,a"), "debug: what does not fit is left out whole: %s", s);
    }
    snprintf(a.debug, sizeof a.debug, "stat,net");
    snprintf(a.extra, sizeof a.extra, "-gditext -serial tcp:5556");
    CHECK(mgr_vmside_write(&a, out, sizeof out), "side write");
    memset(&b, 0, sizeof b);
    { size_t n = strlen(out); char *cp = malloc(n + 1); memcpy(cp, out, n);
      CHECK(mgr_vmside_parse(cp, n, &b, err, sizeof err) && !strcmp(b.debug, a.debug) && !strcmp(b.extra, a.extra), "side round trip: %s", err); free(cp); }
    MgrSettings s1, s2;
    memset(&s1, 0, sizeof s1); memset(&s2, 0, sizeof s2);
    snprintf(s1.library, sizeof s1.library, "C:\\Users\\Jörg\\vslop VMs");
    snprintf(s1.ovmf, sizeof s1.ovmf, "C:\\vslop\\OVMF.fd");
    s1.hcs_rights_note_off = 1;   /* "don't show again" for the HCS start's prompt */
    CHECK(mgr_settings_write(&s1, out, sizeof out) && strstr(out, "\nhcs-rights-note = off\n"), "settings write");
    { size_t n = strlen(out); char *cp = malloc(n + 1); memcpy(cp, out, n);
      CHECK(mgr_settings_parse(cp, n, &s2, err, sizeof err) && !memcmp(&s1, &s2, sizeof s1), "settings round trip: %s", err); free(cp); }
    { char t[] = "library = x\nbogus = 1\n";
      CHECK(!mgr_settings_parse(t, strlen(t), &s2, err, sizeof err) && strstr(err, "line 2"), "settings unknown key"); }
}

static void name_tests(void)
{
    static const char *const good[] = { "Windows 11", "Ubuntu 24.04", "Työ", "a", "con1", "COM10", "CONSOLE", "my.vm", "💾 disk", "LPT", NULL };
    static const char *const bad[] = { "", "a/b", "a\\b", "c:", "x*", "q?", "\"q\"", "<", ">", "a|b", "dot.", "space ", " lead",
                                       ".", "..", "CON", "con", "nul.txt", "Com1", "LPT9", "aux .x", "COM\xC2\xB9", "tab\tname", "ctl\x01", "bad\xC3", NULL };
    char why[200];
    for (int i = 0; good[i]; i++) CHECK(mgr_name_ok(good[i], why, sizeof why), "good name [%s]: %s", good[i], why);
    for (int i = 0; bad[i]; i++) CHECK(!mgr_name_ok(bad[i], why, sizeof why), "bad name [%s] accepted", bad[i]);
    char longn[200];
    memset(longn, 'a', sizeof longn); longn[sizeof longn - 1] = 0;
    CHECK(!mgr_name_ok(longn, why, sizeof why), "long name");
}

static void quote_tests(void)
{
    static const char *const args[] = {
        "plain", "", "with space", "C:\\Program Files\\vslop\\vslop.exe", "trailing\\", "trailing space\\",
        "a\"b", "\"", "\\\"", "a\\\\\"b", "end\\\\", "\\\\server\\share\\x y", "tab\there", "ä ö 💾", "\\", "\\\\",
        "\"\"", "a b\\\\", "-config", "x\\\"y z", NULL };
    char line[8192];
    static char back[64][MGR_PATH];
    const char *list[32];
    int n = 0;
    for (int i = 0; args[i]; i++) list[n++] = args[i];
    CHECK(mgr_cmdline(list, n, line, sizeof line), "cmdline");
    int m = mgr_split_args(line, back, 64);
    CHECK(m == n, "split gives %d of %d: %s", m, n, line);
    for (int i = 0; i < n && i < m; i++) CHECK(!strcmp(back[i], list[i]), "arg %d [%s] came back as [%s] from %s", i, list[i], back[i], line);
    /* simple ones stay unquoted */
    char q[100];
    CHECK(mgr_quote_arg("-m", q, sizeof q) && !strcmp(q, "-m"), "-m");
    CHECK(mgr_quote_arg("a b", q, sizeof q) && !strcmp(q, "\"a b\""), "a b -> %s", q);
    CHECK(mgr_quote_arg("C:\\x y\\", q, sizeof q) && !strcmp(q, "\"C:\\x y\\\\\""), "trailing backslash -> %s", q);
    CHECK(mgr_quote_arg("", q, sizeof q) && !strcmp(q, "\"\""), "empty -> %s", q);
    CHECK(!mgr_quote_arg("a long argument", q, 8), "small buffer");
    CHECK(!mgr_cmdline(list, n, line, 20), "small buffer cmdline");
    /* reference cases from Microsoft's documentation of the rules */
    struct { const char *in; int n; const char *a[4]; } ref[] = {
        { "\"abc\" d e", 3, { "abc", "d", "e" } },
        { "a\\\\b d\"e f\"g h", 3, { "a\\\\b", "de fg", "h" } },
        { "a\\\\\\\"b c d", 3, { "a\\\"b", "c", "d" } },
        { "a\\\\\\\\\"b c\" d e", 3, { "a\\\\b c", "d", "e" } },
        { "a\"b\"\" c d", 1, { "ab\" c d" } },
    };
    for (size_t i = 0; i < sizeof ref / sizeof ref[0]; i++) {
        int k = mgr_split_args(ref[i].in, back, 64);
        int ok = k == ref[i].n;
        for (int j = 0; ok && j < k; j++) ok = !strcmp(back[j], ref[i].a[j]);
        CHECK(ok, "split of [%s]: %d pieces, first [%s]", ref[i].in, k, k > 0 ? back[0] : "");
    }
    char why[200];
    CHECK(mgr_extra_ok("-gditext -serial tcp:5556", why, sizeof why), "extra ok");
    CHECK(mgr_extra_ok("", why, sizeof why), "extra empty");
    CHECK(!mgr_extra_ok("-m 4 -config x.cfg", why, sizeof why) && strstr(why, "-config"), "extra -config");
    CHECK(!mgr_extra_ok("--config x.cfg", why, sizeof why), "extra --config");
    CHECK(!mgr_extra_ok("\"-config\" x", why, sizeof why), "extra quoted -config");
    CHECK(!mgr_extra_ok("-create a 1", why, sizeof why), "extra -create");
    CHECK(!mgr_extra_ok("a\nb", why, sizeof why), "extra newline");
}

static void path_tests(void)
{
    char out[MGR_PATH];
    cfg_win_paths = 1;
    CHECK(mgr_join("C:\\vms\\a", "disk.img", out, sizeof out) && !strcmp(out, "C:\\vms\\a\\disk.img"), "join %s", out);
    CHECK(mgr_join("C:\\vms\\a\\", "disk.img", out, sizeof out) && !strcmp(out, "C:\\vms\\a\\disk.img"), "join sep %s", out);
    CHECK(mgr_join("C:\\vms", "D:\\x.img", out, sizeof out) && !strcmp(out, "D:\\x.img"), "join abs");
    mgr_dirname("C:\\vms\\a\\vm.vbox", out, sizeof out);
    CHECK(!strcmp(out, "C:\\vms\\a"), "dirname %s", out);
    const char *used[] = { "C:\\VMs\\Win\\disk.img", NULL, "D:/x/y.vdi" };
    CHECK(mgr_disk_in_use("c:/vms/win/DISK.IMG", used, 3) == 0, "same disk, other case and slashes");
    CHECK(mgr_disk_in_use("D:\\X\\y.vdi", used, 3) == 2, "same vdi");
    CHECK(mgr_disk_in_use("C:\\VMs\\Win\\disk2.img", used, 3) == -1, "other disk");
    CHECK(mgr_disk_in_use("", used, 3) == -1, "no disk");
    cfg_win_paths = 0;
    CHECK(mgr_disk_in_use("/vms/Win/disk.img", (const char *[]){ "/vms/win/disk.img" }, 1) == -1, "POSIX is case-sensitive");
    CHECK(mgr_join("/v", "d.img", out, sizeof out) && !strcmp(out, "/v/d.img"), "posix join");
    char tiny[8];
    CHECK(!mgr_join("/a/long/dir", "file.img", tiny, sizeof tiny), "join overflow refused");
}

/* ------------------------------------------- relative paths, moved VMs */
/* mgr_vm_repair()'s host check against a fixed list of files and folders */
typedef struct { const char *const *files, *const *dirs; int calls; } FakeFs;
static int fake_there(void *ctx, const char *full, int dir)
{
    FakeFs *f = (FakeFs *)ctx;
    f->calls++;
    for (const char *const *p = dir ? f->dirs : f->files; p && *p; p++) if (mgr_same_path(*p, full)) return 1;
    return 0;
}
static void relpath_tests(void)
{
    char out[MGR_PATH];
    cfg_win_paths = 1;
    /* mgr_path_rel: inside the folder -> '/' between the parts */
    CHECK(mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV\\DEV.vbox", out, sizeof out) && !strcmp(out, "DEV.vbox"), "rel: %s", out);
    CHECK(mgr_path_rel("G:\\VSlopVM\\DEV\\", "G:\\VSlopVM\\DEV\\Snapshots\\{1}.vdi", out, sizeof out) && !strcmp(out, "Snapshots/{1}.vdi"), "rel sep at end: %s", out);
    CHECK(mgr_path_rel("g:\\vslopvm\\dev", "G:/VSlopVM/DEV/disks/a.img", out, sizeof out) && !strcmp(out, "disks/a.img"), "rel: case and slashes (Windows): %s", out);
    CHECK(mgr_path_rel("\\\\nas\\vms\\Win", "\\\\NAS\\VMs\\Win\\disk.img", out, sizeof out) && !strcmp(out, "disk.img"), "rel: UNC: %s", out);
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV2\\x.img", out, sizeof out), "rel: a sibling folder with the same start is outside");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV", out, sizeof out), "rel: the folder itself");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV\\", out, sizeof out), "rel: the folder with a separator");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV\\..\\other\\x.img", out, sizeof out), "rel: .. refused");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV\\.\\x.img", out, sizeof out), "rel: . refused");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV\\\\x.img", out, sizeof out), "rel: an empty part refused");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "G:\\VSlopVM\\DEV\\x.img:ads", out, sizeof out), "rel: a stream refused");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "D:\\iso\\x.iso", out, sizeof out), "rel: another drive stays absolute");
    CHECK(!mgr_path_rel("G:\\VSlopVM\\DEV", "x.img", out, sizeof out), "rel: relative already");
    CHECK(!mgr_path_rel("G:\\", "G:\\x.img", out, sizeof out) && !mgr_path_rel("G:", "G:\\x.img", out, sizeof out), "rel: a drive's root is no VM folder");
    CHECK(!mgr_path_rel("VMs\\DEV", "VMs\\DEV\\x.img", out, sizeof out), "rel: a relative folder");
    char tiny[4];
    CHECK(!mgr_path_rel("G:\\D", "G:\\D\\long.img", tiny, sizeof tiny), "rel: no room");
    cfg_win_paths = 0;
    CHECK(mgr_path_rel("/vms/dev", "/vms/dev/sub/d.img", out, sizeof out) && !strcmp(out, "sub/d.img"), "rel posix: %s", out);
    CHECK(!mgr_path_rel("/vms/dev", "/vms/DEV/d.img", out, sizeof out), "rel posix: case-sensitive");
    CHECK(!mgr_path_rel("/", "/d.img", out, sizeof out), "rel posix: / is no VM folder");
    CHECK(mgr_path_rel("/vms/dev", "/vms/dev/a\\b.img", out, sizeof out) && !strcmp(out, "a\\b.img"), "rel posix: a backslash is a name's: %s", out);

    /* mgr_vm_relative: every field, before a save */
    cfg_win_paths = 1;
    MgrVm vm, back;
    char text[CFG_MAX_FILE], err[300];
    memset(&vm, 0, sizeof vm);
    snprintf(vm.bios, sizeof vm.bios, "D:\\vslop-0.6\\OVMF.fd");
    snprintf(vm.hda, sizeof vm.hda, "G:\\VMs\\Win\\Win.vbox");
    snprintf(vm.cdrom, sizeof vm.cdrom, "D:\\iso\\win11.iso");
    snprintf(vm.tpm, sizeof vm.tpm, "G:\\VMs\\Win\\tpm.state");
    vm.ndisk = 2;
    snprintf(vm.disk[0].file, MGR_PATH, "G:\\VMs\\Win\\data\\d2.vdi");
    snprintf(vm.disk[0].bus, sizeof vm.disk[0].bus, "ahci");
    snprintf(vm.disk[1].file, MGR_PATH, "E:\\shared.img");
    vm.nshare = 2;
    snprintf(vm.share[0], MGR_PATH, "x=G:\\VMs\\Win\\exchange,ro");
    snprintf(vm.share[1], MGR_PATH, "h=C:\\Users\\me");
    mgr_other_set(&vm, "bios-vars", "G:\\VMs\\Win\\efivars.fd");
    mgr_other_set(&vm, "snapdir", "G:\\VMs\\Win\\snaps");
    mgr_other_set(&vm, "append", "root=G:\\VMs\\Win\\x");   /* not a path option */
    mgr_other_set(&vm, "fda", "G:\\VMs\\Win\\..\\boot.img");
    CHECK(mgr_vm_relative(&vm, "g:\\vms\\win") == 6, "relative: six paths");
    CHECK(!strcmp(vm.bios, "D:\\vslop-0.6\\OVMF.fd") && !strcmp(vm.cdrom, "D:\\iso\\win11.iso") && !strcmp(vm.disk[1].file, "E:\\shared.img") &&
          !strcmp(vm.share[1], "h=C:\\Users\\me"), "relative: outside the folder stays absolute");
    CHECK(!strcmp(vm.hda, "Win.vbox") && !strcmp(vm.tpm, "tpm.state") && !strcmp(vm.disk[0].file, "data/d2.vdi") && !strcmp(vm.disk[0].bus, "ahci"),
          "relative: %s %s %s", vm.hda, vm.tpm, vm.disk[0].file);
    CHECK(!strcmp(vm.share[0], "x=exchange,ro") && !strcmp(mgr_other_get(&vm, "bios-vars"), "efivars.fd") && !strcmp(mgr_other_get(&vm, "snapdir"), "snaps") &&
          !strcmp(mgr_other_get(&vm, "append"), "root=G:\\VMs\\Win\\x") && !strcmp(mgr_other_get(&vm, "fda"), "G:\\VMs\\Win\\..\\boot.img"),
          "relative: shares and options: %s", vm.share[0]);
    CHECK(mgr_vm_relative(&vm, "g:\\vms\\win") == 0, "relative: a second time changes nothing");
    snprintf(vm.tpm, sizeof vm.tpm, "none");
    CHECK(mgr_vm_relative(&vm, "G:\\VMs\\Win") == 0 && !strcmp(vm.tpm, "none"), "relative: tpm = none is a word");
    snprintf(vm.tpm, sizeof vm.tpm, "G:\\VMs\\Win\\none");
    CHECK(mgr_vm_relative(&vm, "G:\\VMs\\Win") == 0 && !strcmp(vm.tpm, "G:\\VMs\\Win\\none"), "relative: a TPM file called none stays absolute");
    snprintf(vm.tpm, sizeof vm.tpm, "none");
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nhda = Win.vbox\n") && strstr(text, "file=data/d2.vdi\n"), "written: %s", text);
    CHECK(parse_text(text, &back, err, sizeof err) && !strcmp(back.disk[0].file, "data/d2.vdi"), "reads back: %s", err);
    {   /* what vslop makes of it, from the folder's new place */
        char *b = strdup(text);
        int n = 0;
        char **v = cfg_parse("H:\\moved\\Win\\vm.cfg", b, strlen(b), &n, err, sizeof err);
        int hda = 0, drive = 0;
        for (int i = 0; v && i + 1 < n; i++) {
            if (!strcmp(v[i], "-hda") && !strcmp(v[i + 1], "H:\\moved\\Win\\Win.vbox")) hda = 1;
            if (!strcmp(v[i], "-drive") && !strcmp(v[i + 1], "bus=ahci,file=H:\\moved\\Win\\data/d2.vdi")) drive = 1;
        }
        CHECK(v && hda && drive, "vslop reads the relative paths from vm.cfg's new folder: %s", err);
        for (int i = 0; v && i < n; i++) free(v[i]);
        free(v);
        free(b);
    }

    /* mgr_vm_repair: a VM folder moved from G:\VSlopVM\DEV to D:\VMs\DEV */
    static const char *const files[] = { "D:\\VMs\\DEV\\DEV.vbox", "D:\\VMs\\DEV\\Snapshots\\{x}.vdi", "D:\\VMs\\DEV\\tpm.state",
                                         "D:\\VMs\\DEV\\fw\\efivars.fd", "D:\\VMs\\DEV\\DEV\\inner.img", "D:\\VMs\\DEV\\inner.img",
                                         "D:\\vslop-0.7\\OVMF_CODE.fd", "D:\\iso\\here.iso", NULL };
    static const char *const dirs[] = { "D:\\VMs\\DEV\\exchange", NULL };
    FakeFs fs = { files, dirs, 0 };
    char note[2000];
    memset(&vm, 0, sizeof vm);
    snprintf(mgr_fw_dir, sizeof mgr_fw_dir, "D:\\vslop-0.7");
    snprintf(vm.bios, sizeof vm.bios, "C:\\Users\\me\\Downloads\\vslop-0.5\\OVMF_CODE.fd");
    snprintf(vm.hda, sizeof vm.hda, "G:\\VSlopVM\\DEV\\DEV.vbox");
    snprintf(vm.cdrom, sizeof vm.cdrom, "G:\\iso\\gone.iso");        /* outside, not found: left as it is */
    snprintf(vm.tpm, sizeof vm.tpm, "G:\\VSlopVM\\DEV\\tpm.state");
    vm.ndisk = 3;
    snprintf(vm.disk[0].file, MGR_PATH, "G:\\VSlopVM\\DEV\\Snapshots\\{x}.vdi");
    snprintf(vm.disk[1].file, MGR_PATH, "D:\\iso\\here.iso");          /* there: left alone */
    snprintf(vm.disk[2].file, MGR_PATH, "G:\\VSlopVM\\DEV\\DEV\\inner.img");   /* a sub-folder called like the VM's */
    vm.nshare = 1;
    snprintf(vm.share[0], MGR_PATH, "x=G:\\VSlopVM\\DEV\\exchange,ro");
    mgr_other_set(&vm, "bios-vars", "G:\\VSlopVM\\DEV\\fw\\efivars.fd");
    mgr_other_set(&vm, "fda", "G:\\VSlopVM\\DEV\\..\\DEV\\tpm.state");   /* never through .. */
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV", fake_there, &fs, note, sizeof note) == 7, "repair: seven paths: %s", note);
    CHECK(!strcmp(vm.hda, "DEV.vbox") && !strcmp(vm.tpm, "tpm.state") && !strcmp(vm.disk[0].file, "Snapshots/{x}.vdi") &&
          !strcmp(vm.disk[2].file, "DEV/inner.img") && !strcmp(vm.share[0], "x=exchange,ro") && !strcmp(mgr_other_get(&vm, "bios-vars"), "fw/efivars.fd"),
          "repair: %s %s %s %s %s", vm.hda, vm.tpm, vm.disk[0].file, vm.disk[2].file, vm.share[0]);
    CHECK(!strcmp(vm.cdrom, "G:\\iso\\gone.iso") && !strcmp(vm.disk[1].file, "D:\\iso\\here.iso") && !strcmp(mgr_other_get(&vm, "fda"), "G:\\VSlopVM\\DEV\\..\\DEV\\tpm.state"),
          "repair: the rest left alone");
    CHECK(!strcmp(vm.bios, "D:\\vslop-0.7\\OVMF_CODE.fd") && strstr(note, "-> bundled:OVMF_CODE.fd") && strstr(note, "G:\\VSlopVM\\DEV\\DEV.vbox -> DEV.vbox"),
          "repair: the old vslop's firmware -> the bundled one: %s | %s", vm.bios, note);
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nbios = bundled:OVMF_CODE.fd\n"), "repair written: %s", text);
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV", fake_there, &fs, note, sizeof note) == 0 && !note[0], "repair: a second time nothing");
    /* the folder renamed too (D:\VMs\DEV-copy): every tail, longest first */
    static const char *const files2[] = { "D:\\VMs\\DEV-copy\\DEV.vbox", "D:\\VMs\\DEV-copy\\Snapshots\\{x}.vdi", NULL };
    FakeFs fs2 = { files2, NULL, 0 };
    memset(&vm, 0, sizeof vm);
    snprintf(vm.hda, sizeof vm.hda, "G:\\VSlopVM\\DEV\\DEV.vbox");
    vm.ndisk = 1;
    snprintf(vm.disk[0].file, MGR_PATH, "G:/VSlopVM/DEV/Snapshots/{x}.vdi");
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV-copy\\", fake_there, &fs2, note, sizeof note) == 2 && !strcmp(vm.hda, "DEV.vbox") &&
          !strcmp(vm.disk[0].file, "Snapshots/{x}.vdi"), "repair, renamed folder: %s", note);
    /* the firmware: no bundled file there -> unchanged */
    memset(&vm, 0, sizeof vm);
    snprintf(vm.bios, sizeof vm.bios, "C:\\old\\OVMF.fd");
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV", fake_there, &fs, note, sizeof note) == 0 && !strcmp(vm.bios, "C:\\old\\OVMF.fd"), "repair: no bundled OVMF.fd: kept");
    snprintf(vm.bios, sizeof vm.bios, "C:\\old\\my-ovmf.fd");
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV", fake_there, &fs, note, sizeof note) == 0, "repair: a firmware vslop does not ship: kept");
    /* a hostile vm.cfg: '..', streams and long paths never leave the folder */
    static const char *const files3[] = { "D:\\VMs\\DEV\\x", "D:\\VMs\\secret.img", NULL };
    FakeFs fs3 = { files3, NULL, 0 };
    memset(&vm, 0, sizeof vm);
    snprintf(vm.hda, sizeof vm.hda, "G:\\a\\..\\secret.img");
    snprintf(vm.cdrom, sizeof vm.cdrom, "G:\\DEV\\x:stream");
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV", fake_there, &fs3, note, sizeof note) == 0, "repair: '..' and streams refused: %s", note);
    char lp[MGR_PATH];
    memset(lp, 0, sizeof lp);
    lp[0] = 'G'; lp[1] = ':';
    for (size_t i = 2; i + 2 < sizeof lp; i += 2) { lp[i] = '\\'; lp[i + 1] = 'x'; }
    snprintf(vm.hda, sizeof vm.hda, "%s", lp);
    CHECK(mgr_vm_repair(&vm, "D:\\VMs\\DEV", fake_there, &fs3, note, sizeof note) == 1 && !strcmp(vm.hda, "x"), "repair: 500 parts, bounded: %s", vm.hda);
    mgr_fw_dir[0] = 0;
    cfg_win_paths = 0;
    /* POSIX: case matters */
    static const char *const files4[] = { "/new/dev/disk.img", NULL };
    FakeFs fs4 = { files4, NULL, 0 };
    memset(&vm, 0, sizeof vm);
    snprintf(vm.hda, sizeof vm.hda, "/old/DEV/disk.img");
    CHECK(mgr_vm_repair(&vm, "/new/dev", fake_there, &fs4, note, sizeof note) == 1 && !strcmp(vm.hda, "disk.img"), "repair posix: %s", vm.hda);
}

/* bios = bundled:NAME (core/fw_bundled.h) in the manager */
static void bundled_tests(void)
{
    MgrVm vm;
    char text[CFG_MAX_FILE], err[300];
    CHECK(fw_bundled_name("OVMF.fd") && fw_bundled_name("OVMF_VARS_4M.ms.fd") && !fw_bundled_name("ovmf.fd") && !fw_bundled_name("../OVMF.fd") &&
          !fw_bundled_name(""), "the shipped names only");
    CHECK(fw_bundled_of("bundled:OVMF.fd") && !strcmp(fw_bundled_of("bundled:OVMF.fd"), "OVMF.fd") && !fw_bundled_of("C:\\bundled:x") && !fw_bundled_of(NULL), "bundled:");
    /* without the manager's folder (vslop start, tests): a word kept as it is */
    mgr_fw_dir[0] = 0;
    CHECK(parse_text("bios = bundled:OVMF_CODE.fd\nbios-vars-from = bundled:OVMF_VARS.fd\n", &vm, err, sizeof err) && !strcmp(vm.bios, "bundled:OVMF_CODE.fd"), "kept: %s", vm.bios);
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nbios = bundled:OVMF_CODE.fd\n") && strstr(text, "\nbios-vars-from = bundled:OVMF_VARS.fd\n"), "written back: %s", text);
    /* the manager: the file next to it, written back as bundled:NAME */
    cfg_win_paths = 1;
    snprintf(mgr_fw_dir, sizeof mgr_fw_dir, "C:\\Program Files\\vslop");
    CHECK(parse_text("bios = bundled:OVMF_CODE.fd\nbios-vars-from = bundled:OVMF_VARS.fd\n", &vm, err, sizeof err) &&
          !strcmp(vm.bios, "C:\\Program Files\\vslop\\OVMF_CODE.fd") && !strcmp(mgr_other_get(&vm, "bios-vars-from"), "C:\\Program Files\\vslop\\OVMF_VARS.fd"), "resolved: %s", vm.bios);
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nbios = bundled:OVMF_CODE.fd\n") && strstr(text, "\nbios-vars-from = bundled:OVMF_VARS.fd\n"), "round trip: %s", text);
    /* Settings: the bundled file chosen by its path (any case of the folder) */
    snprintf(vm.bios, sizeof vm.bios, "c:/program files/VSLOP/OVMF.fd");
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nbios = bundled:OVMF.fd\n"), "chosen by path: %s", text);
    CHECK(!mgr_vm_relative(&vm, "C:\\Program Files\\vslop") && !strcmp(vm.bios, "c:/program files/VSLOP/OVMF.fd"), "the bundled firmware is not made relative");
    snprintf(vm.bios, sizeof vm.bios, "C:\\Program Files\\vslop\\my.fd");
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nbios = C:\\Program Files\\vslop\\my.fd\n"), "another file: its path");
    snprintf(vm.bios, sizeof vm.bios, "C:\\Program Files\\vslop\\sub\\OVMF.fd");
    CHECK(mgr_vm_write(&vm, text, sizeof text, err, sizeof err) && strstr(text, "\nbios = C:\\Program Files\\vslop\\sub\\OVMF.fd\n"), "a shipped name elsewhere: its path");
    /* an unknown name or a path after bundled: is kept as a word, which vslop refuses */
    CHECK(parse_text("bios = bundled:..\\evil.fd\n", &vm, err, sizeof err) && !strcmp(vm.bios, "bundled:..\\evil.fd"), "unknown name kept as written");
    mgr_fw_dir[0] = 0;
    cfg_win_paths = 0;
}

/* ------------------------------------------------------------ .vbox */
static const char vbox_good[] =
    "<?xml version=\"1.0\"?>\n"
    "<!-- DO NOT EDIT THIS FILE. -->\n"
    "<VirtualBox xmlns=\"http://www.virtualbox.org/\" version=\"1.19-windows\">\n"
    "  <Machine uuid=\"{11111111-2222-3333-4444-555555555555}\" name=\"Win &amp; 11 &#xE4;\" OSType=\"Windows11_64\" snapshotFolder=\"Snapshots\">\n"
    "    <MediaRegistry>\n"
    "      <HardDisks>\n"
    "        <HardDisk uuid=\"{AAAAAAAA-0000-0000-0000-000000000001}\" location=\"Win 11.vdi\" format=\"VDI\" type=\"Normal\"/>\n"
    "        <HardDisk uuid=\"{aaaaaaaa-0000-0000-0000-000000000002}\" location=\"D:\\data.vdi\" format=\"VDI\" type=\"Normal\"/>\n"
    "      </HardDisks>\n"
    "      <DVDImages>\n"
    "        <Image uuid=\"{bbbbbbbb-0000-0000-0000-000000000001}\" location=\"C:\\iso\\Win11_23H2.iso\"/>\n"
    "      </DVDImages>\n"
    "    </MediaRegistry>\n"
    "    <ExtraData><ExtraDataItem name=\"GUI/x\" value=\"a&lt;b&gt;c&quot;&apos;\"/></ExtraData>\n"
    "    <Hardware>\n"
    "      <CPU count=\"4\"><PAE enabled=\"false\"/></CPU>\n"
    "      <Memory RAMSize=\"8192\"/>\n"
    "      <Firmware type=\"EFI\"/>\n"
    "      <TrustedPlatformModule type=\"v2_0\"/>\n"
    "      <USB><Controllers><Controller name=\"xHCI\" type=\"XHCI\"/></Controllers></USB>\n"
    "      <Network><Adapter slot=\"0\" enabled=\"true\" type=\"82540EM\"><NAT/></Adapter>"
    "<Adapter slot=\"1\" type=\"Am79C973\"/></Network>\n"
    "      <StorageControllers>\n"
    "        <StorageController name=\"SATA\" type=\"AHCI\" PortCount=\"3\">\n"
    "          <AttachedDevice passthrough=\"false\" type=\"DVD\" port=\"1\" device=\"0\"><Image uuid=\"{BBBBBBBB-0000-0000-0000-000000000001}\"/></AttachedDevice>\n"
    "          <AttachedDevice type=\"HardDisk\" hotpluggable=\"false\" port=\"0\" device=\"0\"><Image uuid=\"{aaaaaaaa-0000-0000-0000-000000000001}\"/></AttachedDevice>\n"
    "          <AttachedDevice type=\"HardDisk\" port=\"2\" device=\"0\"><Image uuid=\"{aaaaaaaa-0000-0000-0000-000000000002}\"/></AttachedDevice>\n"
    "        </StorageController>\n"
    "      </StorageControllers>\n"
    "    </Hardware>\n"
    "  </Machine>\n"
    "</VirtualBox>\n";

static int vbox(const char *text, MgrVbox *b, char *err, size_t errn)
{
    return mgr_vbox_parse(text, strlen(text), "C:\\Users\\me\\VirtualBox VMs\\Win 11", b, err, errn);
}

static void vbox_tests(void)
{
    MgrVbox b;
    char err[400];
    cfg_win_paths = 1;
    CHECK(vbox(vbox_good, &b, err, sizeof err), "good .vbox: %s", err);
    CHECK(!strcmp(b.name, "Win & 11 \xC3\xA4"), "name [%s]", b.name);
    CHECK(b.ram_mb == 8192 && b.cpus == 4 && b.efi && b.tpm && b.usb && b.nic, "hardware %u %d %d %d %d %d", b.ram_mb, b.cpus, b.efi, b.tpm, b.usb, b.nic);
    CHECK(!strcmp(b.hda, "C:\\Users\\me\\VirtualBox VMs\\Win 11\\Win 11.vdi"), "hda [%s]", b.hda);
    CHECK(!strcmp(b.cdrom, "C:\\iso\\Win11_23H2.iso"), "cdrom [%s]", b.cdrom);
    CHECK(b.ndisk == 1 && !strcmp(b.disk[0].file, "D:\\data.vdi") && !strcmp(b.disk[0].bus, "ahci") && !b.disk[0].cdrom, "second disk [%s] %d", b.disk[0].file, b.ndisk);
    CHECK(b.nic == 1 && !strcmp(b.nic_model[0], "e1000e") && !strcmp(b.hd_bus, "ahci"), "nic %d %s, bus %s", b.nic, b.nic_model[0], b.hd_bus);
    /* AUD-15: files outside the .vbox's folder are marked, hard disks counted (the import asks) */
    CHECK(!b.hda_outside && b.cdrom_outside && b.disk_outside[0] && b.noutside == 1 && strstr(b.warn, "D:\\data.vdi is outside the VM's folder"),
          "outside: hda %d cd %d disk %d n %d [%s]", b.hda_outside, b.cdrom_outside, b.disk_outside[0], b.noutside, b.warn);
    {
        const char *dir = "C:\\Users\\me\\VirtualBox VMs\\Win 11";
        static const struct { const char *loc; int out; } oc[] = {
            { "Win 11.vdi", 0 }, { "Snapshots\\{a}.vdi", 0 }, { "Snapshots/{a}.vdi", 0 },
            { "C:\\Users\\me\\VirtualBox VMs\\Win 11\\Win 11.vdi", 0 }, { "c:/users/ME/virtualbox vms/win 11/x.vdi", 0 },
            { "..\\Other\\x.vdi", 1 }, { "Snapshots\\..\\..\\x.vdi", 1 }, { "D:\\data.vdi", 1 },
            { "\\\\server\\share\\x.vdi", 1 }, { "C:\\Users\\me\\VirtualBox VMs\\Win 11x\\a.vdi", 1 },
            { "C:\\Users\\me\\VirtualBox VMs\\Win 11", 1 }, { "/etc/passwd", 1 },
        };
        for (size_t i = 0; i < sizeof oc / sizeof oc[0]; i++)
            CHECK(vbox_outside(dir, oc[i].loc) == oc[i].out, "vbox_outside(%s) != %d", oc[i].loc, oc[i].out);
    }
    MgrVm vm;
    char out[CFG_MAX_FILE];
    mgr_vbox_to_vm(&b, "C:\\vslop\\OVMF.fd", &vm);
    CHECK(mgr_vm_write(&vm, out, sizeof out, err, sizeof err) && strstr(out, "never run this VM") &&
          strstr(out, "bios = C:\\vslop\\OVMF.fd") && strstr(out, "tpm = tpm.state") && strstr(out, "usb\n") && strstr(out, "net = user,model=e1000e\n") &&
          strstr(out, "disk = bus=ahci,file=D:\\data.vdi\n") && strstr(out, "format = 2\n") && !strstr(out, "hd-bus"), "import as vm.cfg:\n%s", out);
    { MgrVm back; CHECK(parse_text(out, &back, err, sizeof err) && strstr(back.note, "never run"), "imported vm.cfg reads back: %s", err); }

    /* everything else a VirtualBox VM may have: what maps and what is listed as not mapped */
    static const char rich[] =
        "<VirtualBox><Machine name='R'><MediaRegistry><HardDisks>"
        "<HardDisk uuid='{h1}' location='a.vdi'/><HardDisk uuid='{h2}' location='b.vdi'/>"
        "<HardDisk uuid='{h3}' location='c.vdi'><HardDisk uuid='{h3d}' location='Snapshots/c2.vdi'/></HardDisk>"
        "</HardDisks><DVDImages><Image uuid='{d1}' location='one.iso'/><Image uuid='{d2}' location='two.iso'/></DVDImages></MediaRegistry>"
        "<Hardware><Firmware type='BIOS'/><NVRAM path='R.nvram'/>"
        "<Network><Adapter slot='0' enabled='true' type='virtio'><NAT><Forwarding name='ssh' proto='1' hostport='2222' guestport='22'/></NAT></Adapter>"
        "<Adapter slot='1' enabled='true' type='Am79C973'><BridgedInterface name='eth0'/></Adapter>"
        "<Adapter slot='2' enabled='false' type='virtio'/></Network>"
        "<UART><Port slot='0' enabled='true' IOBase='0x3f8'/></UART>"
        "<AudioAdapter driver='DirectSound' enabled='true'/>"
        "<RemoteDisplay enabled='true'/>"
        "<USB><Controllers><Controller name='OHCI' type='OHCI'/></Controllers><DeviceFilters><DeviceFilter name='stick' active='true'/><DeviceFilter name='key' active='true' vendorId='0781' productId='558A' serialNumber='AB12'/>"
        "<DeviceFilter name='off' active='false' vendorId='1111' productId='2222'/><DeviceFilter name='range' active='true' vendorId='07*' productId='5581'/>"
        "<DeviceFilter name='bad serial' active='true' vendorId='0001' productId='0002' serialNumber='a b'/></DeviceFilters></USB>"
        "<SharedFolders><SharedFolder name='proj' hostPath='C:\\src' writable='true' autoMount='true'/>"
        "<SharedFolder name='ro, bad' hostPath='C:\\x'/><SharedFolder name='docs' hostPath='D:\\Docs, old' writable='false'/></SharedFolders>"
        "</Hardware><StorageControllers>"
        "<StorageController name='IDE' type='PIIX4'><AttachedDevice type='HardDisk'><Image uuid='{h1}'/></AttachedDevice>"
        "<AttachedDevice type='DVD'><Image uuid='{d1}'/></AttachedDevice><AttachedDevice type='DVD'><Image uuid='{d2}'/></AttachedDevice></StorageController>"
        "<StorageController name='V' type='VirtioSCSI'><AttachedDevice type='HardDisk'><Image uuid='{h2}'/></AttachedDevice></StorageController>"
        "<StorageController name='S' type='LsiLogic'><AttachedDevice type='HardDisk'><Image uuid='{h3d}'/></AttachedDevice></StorageController>"
        "</StorageControllers></Machine></VirtualBox>";
    CHECK(vbox(rich, &b, err, sizeof err), "rich .vbox: %s", err);
    CHECK(!strcmp(b.hd_bus, "ide") && b.hda[0] && strstr(b.cdrom, "one.iso"), "first disk on IDE [%s] cd [%s]", b.hd_bus, b.cdrom);
    CHECK(b.ndisk == 2 && !strcmp(b.disk[0].bus, "virtio") && strstr(b.disk[0].file, "b.vdi") &&
          b.disk[1].cdrom && !strcmp(b.disk[1].bus, "ide") && strstr(b.disk[1].file, "two.iso"), "disks %d [%s %s] [%s %s]", b.ndisk,
          b.disk[0].bus, b.disk[0].file, b.disk[1].bus, b.disk[1].file);
    CHECK(b.nic == 2 && !strcmp(b.nic_model[0], "virtio") && !strcmp(b.nic_model[1], "e1000e"), "nics %d", b.nic);
    CHECK(b.nshare == 2 && !strcmp(b.share[0].tag, "proj") && !b.share[0].ro && !strcmp(b.share[1].dir, "D:\\Docs, old") && b.share[1].ro, "shares %d", b.nshare);
    CHECK(b.audio && b.usb, "audio, usb");
    static const char *const want_warn[] = { "Port forward \"ssh\" (host 2222 -> guest 22)", "BridgedInterface", "Am79C973", "Serial port 0",
                                             "remote display", "UEFI variables", "USB device filter \"stick\"", "virtio-SCSI", "LsiLogic",
                                             "Disk 3 has snapshots", "Shared folder ro, bad", "\"key\" imported as the device 0781:558a, serial AB12",
                                             "\"range\" not imported", "\"bad serial\" not imported", NULL };
    for (int i = 0; want_warn[i]; i++) CHECK(strstr(b.warn, want_warn[i]), "warning '%s' missing: %s", want_warn[i], b.warn);
    mgr_vbox_to_vm(&b, NULL, &vm);
    CHECK(vm.nnic == 1 && !strcmp(vm.net, "user") && !strcmp(vm.nic[0], "user,model=e1000e") && vm.ndisk == 2 && vm.nshare == 2 &&
          mgr_other_get(&vm, "audio") && !mgr_other_get(&vm, "hd-bus"), "rich as a VM");
    CHECK(b.nusb_dev == 1 && !strstr(b.warn, "\"off\"") && vm.nusb == 1 && !strcmp(vm.usbd[0].pid, "558a"), "USB filters: %d", b.nusb_dev);
    CHECK(mgr_vm_write(&vm, out, sizeof out, err, sizeof err) && strstr(out, "\nusb-device = 0781:558a,serial=AB12\n") && strstr(out, "share = docs=D:\\Docs, old,ro\n") &&
          strstr(out, "disk = bus=ide,media=cdrom,file=") && strstr(out, "net = user\nnet = user,model=e1000e\n"), "rich vm.cfg:\n%s", out);
    { MgrVm back; CHECK(parse_text(out, &back, err, sizeof err) && back.ndisk == 2 && back.nnic == 1 && back.disk[1].cdrom, "rich reads back: %s", err); }

    /* a minimal BIOS machine: defaults */
    CHECK(vbox("<VirtualBox><Machine name='Old'><Hardware><Memory RAMSize='512'/></Hardware></Machine></VirtualBox>", &b, err, sizeof err) &&
          b.cpus == 1 && !b.efi && !b.tpm && !b.usb && !b.nic && !b.hda[0], "minimal: %s", err);

    /* the current state on a snapshot (differencing image): refused */
    static const char snap[] =
        "<VirtualBox><Machine name='S' currentSnapshot='{s1}'><MediaRegistry><HardDisks>"
        "<HardDisk uuid='{base}' location='base.vdi'><HardDisk uuid='{diff}' location='Snapshots/{diff}.vdi'/></HardDisk>"
        "</HardDisks></MediaRegistry>"
        "<Snapshot uuid='{s1}' name='before'><Hardware><Memory RAMSize='64'/><CPU count='9'/></Hardware>"
        "<StorageControllers><StorageController name='S'><AttachedDevice type='HardDisk'><Image uuid='{base}'/></AttachedDevice></StorageController></StorageControllers></Snapshot>"
        "<Hardware><Memory RAMSize='2048'/></Hardware>"
        "<StorageControllers><StorageController name='S'><AttachedDevice type='HardDisk'><Image uuid='{diff}'/></AttachedDevice></StorageController></StorageControllers>"
        "</Machine></VirtualBox>";
    CHECK(vbox(snap, &b, err, sizeof err) && b.use_vbox && !b.hda[0] && strstr(b.warn, "snapshots") && b.ram_mb == 2048,
          "snapshot disk: the .vbox is used (%s)", err);
    /* the base attached while it has a child: refused too */
    static const char snap2[] =
        "<VirtualBox><Machine name='S'><MediaRegistry><HardDisks>"
        "<HardDisk uuid='{base}' location='base.vdi'><HardDisk uuid='{diff}' location='d.vdi'/></HardDisk>"
        "</HardDisks></MediaRegistry><Hardware/>"
        "<StorageControllers><StorageController name='S'><AttachedDevice type='HardDisk'><Image uuid='{base}'/></AttachedDevice></StorageController></StorageControllers>"
        "</Machine></VirtualBox>";
    CHECK(vbox(snap2, &b, err, sizeof err) && b.use_vbox && !b.hda[0], "base with children: the .vbox is used (%s)", err);
    /* a disk registered only in VirtualBox's global registry (linked clones): the .vbox too */
    static const char glob[] =
        "<VirtualBox><Machine name='G'><MediaRegistry><HardDisks/></MediaRegistry><Hardware/>"
        "<StorageControllers><StorageController name='S'><AttachedDevice type='HardDisk'><Image uuid='{elsewhere}'/></AttachedDevice></StorageController></StorageControllers>"
        "</Machine></VirtualBox>";
    CHECK(vbox(glob, &b, err, sizeof err) && b.use_vbox && !b.hda[0], "globally registered disk: the .vbox is used (%s)", err);
    /* snapshot hardware ignored */
    static const char snap3[] =
        "<VirtualBox><Machine name='S'><Snapshot name='x'><Hardware><Memory RAMSize='64'/><CPU count='9'/></Hardware></Snapshot>"
        "<Hardware><Memory RAMSize='2048'/></Hardware></Machine></VirtualBox>";
    CHECK(vbox(snap3, &b, err, sizeof err) && b.ram_mb == 2048 && b.cpus == 1, "snapshot hardware leaked: %u %d", b.ram_mb, b.cpus);
    CHECK(vbox("<VirtualBox><Machine name='S'><StorageControllers><StorageController><AttachedDevice type='HardDisk'><Image uuid='{x}'/></AttachedDevice></StorageController></StorageControllers></Machine></VirtualBox>",
                &b, err, sizeof err) && b.use_vbox, "unregistered disk: the .vbox is used, vslop looks it up (%s)", err);

    /* hostile or broken files */
    static const char *const bad[] = {
        "<?xml version='1.0'?><!DOCTYPE lolz [<!ENTITY lol 'lol'><!ENTITY lol2 '&lol;&lol;&lol;'>]><VirtualBox><Machine name='&lol2;'/></VirtualBox>",
        "<!DOCTYPE x SYSTEM 'file:///etc/passwd'><VirtualBox/>",
        "<VirtualBox><Machine name='&xxe;'/></VirtualBox>",
        "<VirtualBox><Machine name='&#0;'/></VirtualBox>",
        "<VirtualBox><Machine name='&#x110000;'/></VirtualBox>",
        "<VirtualBox><Machine name='&#xD800;'/></VirtualBox>",
        "<VirtualBox><Machine name='&#1;'/></VirtualBox>",
        "<VirtualBox><Machine name='&#;'/></VirtualBox>",
        "<VirtualBox><Machine name='&#x;'/></VirtualBox>",
        "<VirtualBox><Machine name='&amp'/></VirtualBox>",
        "<VirtualBox><Machine name='\xC3'/></VirtualBox>",
        "<VirtualBox><Machine name='a<b'/></VirtualBox>",
        "<VirtualBox><Machine name=noquote/></VirtualBox>",
        "<VirtualBox><Machine name='unterminated/></VirtualBox>",
        "<VirtualBox><Machine name='x'></VirtualBox>",
        "<VirtualBox><Machine name='x'/></Machine></VirtualBox>",
        "<VirtualBox><Machine name='x'/>",
        "<VirtualBox><Machine name='a'/><Machine name='b'/></VirtualBox>",
        "<VirtualBox/>",
        "",
        "not xml at all",
        "< VirtualBox/>",
        "<VirtualBox><!-- unterminated </VirtualBox>",
        "<VirtualBox><![CDATA[ x </VirtualBox>",
        "<?xml unterminated",
        "<VirtualBox><Machine =\"x\"/></VirtualBox>",
        NULL };
    for (int i = 0; bad[i]; i++) CHECK(!vbox(bad[i], &b, err, sizeof err), "bad .vbox %d accepted: %s", i, bad[i]);
    CHECK(!vbox("<!DOCTYPE x><VirtualBox/>", &b, err, sizeof err) && strstr(err, "DOCTYPE"), "DOCTYPE message: %s", err);
    /* attribute value just over the limit; element and attribute names; depth; counts */
    {
        size_t n = VBOX_MAX_ATTR + 200;
        char *t = (char *)malloc(n);
        int k = snprintf(t, n, "<VirtualBox><Machine name='");
        memset(t + k, 'a', VBOX_MAX_ATTR + 1);
        snprintf(t + k + VBOX_MAX_ATTR + 1, n - k - VBOX_MAX_ATTR - 1, "'/></VirtualBox>");
        CHECK(!vbox(t, &b, err, sizeof err) && strstr(err, "too long"), "long attribute: %s", err);
        free(t);
        char deep[VBOX_MAX_DEPTH * 8 + 100] = "";
        for (int i = 0; i <= VBOX_MAX_DEPTH; i++) strcat(deep, "<a>");
        CHECK(!vbox(deep, &b, err, sizeof err) && strstr(err, "deeply"), "deep: %s", err);
        char many[VBOX_MAX_ATTRS * 12 + 100];
        int o = snprintf(many, sizeof many, "<VirtualBox><Machine");
        for (int i = 0; i <= VBOX_MAX_ATTRS; i++) o += snprintf(many + o, sizeof many - o, " a%d='1'", i);
        snprintf(many + o, sizeof many - o, "/></VirtualBox>");
        CHECK(!vbox(many, &b, err, sizeof err) && strstr(err, "too many attributes"), "many attributes: %s", err);
        char *media = (char *)malloc(80 * (VBOX_MAX_MEDIA + 2) + 200);
        o = sprintf(media, "<VirtualBox><Machine name='m'><MediaRegistry><HardDisks>");
        for (int i = 0; i <= VBOX_MAX_MEDIA; i++) o += sprintf(media + o, "<HardDisk uuid='{%d}' location='d%d.vdi'/>", i, i);
        sprintf(media + o, "</HardDisks></MediaRegistry></Machine></VirtualBox>");
        CHECK(!vbox(media, &b, err, sizeof err) && strstr(err, "too many media"), "many media: %s", err);
        free(media);
        CHECK(mgr_vbox_parse("<a/>", VBOX_MAX_FILE + 1, "", &b, err, sizeof err) == 0 && strstr(err, "larger"), "big file");
    }
    /* random corruption of the good file: must never crash or overrun */
    {
        size_t n = sizeof vbox_good - 1;
        char *t = (char *)malloc(n);
        unsigned seed = 12345;
        int accepted = 0;
        for (int it = 0; it < 20000; it++) {
            memcpy(t, vbox_good, n);
            int flips = 1 + it % 8;
            for (int f = 0; f < flips; f++) {
                seed = seed * 1103515245u + 12345u;
                size_t pos = (seed >> 8) % n;
                seed = seed * 1103515245u + 12345u;
                static const char pick[] = "<>/'\"&#;=!?- a\xC3\xFF";
                t[pos] = (seed >> 16) & 1 ? (char)(seed >> 8) : pick[(seed >> 9) % (sizeof pick - 1)];
            }
            seed = seed * 1103515245u + 12345u;
            size_t len = it % 3 ? n : (seed >> 8) % n;   /* sometimes cut short */
            accepted += mgr_vbox_parse(t, len, "C:\\x", &b, err, sizeof err);
            CHECK(strlen(b.hda) < sizeof b.hda && strlen(b.name) < sizeof b.name, "lengths");
        }
        free(t);
        printf("random corruptions: %d of 20000 still parsed\n", accepted);
    }
    cfg_win_paths = 0;
}

static int att_like(const char *s);
/* headless VMs and services: attach names, the service's command line and
 * the paths its account gets */
static void service_tests(void)
{
    char id[64], sv[64];
    {   /* the guest's addresses from "agent ip" (guest text: only address tokens taken) */
        char ips[200];
        CHECK(mgr_agent_ips("ip eth0 52:54:00:12:34:56 10.0.2.15/24 fe80::1/64 fec0::5054:ff:fe12:3456/64; lo - 10.9.8.7/8", ips, sizeof ips) == 3 &&
              !strcmp(ips, "10.0.2.15, 10.9.8.7, fec0::5054:ff:fe12:3456"), "agent ip -> %s", ips);
        CHECK(mgr_agent_ips("ip 1.2.3.4/5 66:66:66:66:66:66 \x1b[2J/1 9.9.9.9 ab:cd/x", ips, sizeof ips) == 0 && !ips[0],
              "a name shaped like an address, escapes, no prefix: nothing (%s)", ips);
        CHECK(mgr_agent_ips("ip none", ips, sizeof ips) == 0 && mgr_agent_ips("bogus 1.2.3.4/8", ips, sizeof ips) == 0, "none");
        CHECK(mgr_agent_ips("ip a - 10.0.0.1/8 10.0.0.2/8", ips, 12) == 1 && !strcmp(ips, "10.0.0.1"), "cut to the buffer: %s", ips);
    }
    {   /* "the guest's clock could not be set", from `agent` */
        char ck[40];
        CHECK(mgr_agent_clock("guest agent connected: \"x\" protocol 2 caps 63\nguest clock: not set: no answer\x1b[2J from it\nclipboard both\n",
                              ck, sizeof ck) == 1 && !strcmp(ck, "not set: no answer[2J from it"), "agent -> %s", ck);
        CHECK(mgr_agent_clock("guest agent connected\nclipboard both\n", ck, sizeof ck) == 0 && !ck[0], "set: nothing");
        char as[200];
        CHECK(mgr_agent_state("guest agent not connected (hvsock: waiting for the guest)\nclipboard both\n", as, sizeof as) &&
              strstr(as, "not connected") && strstr(as, "install.cmd") && strstr(as, "guest tools disc"), "agent state: not connected, how: %s", as);
        CHECK(mgr_agent_state("guest agent connected: \"x\" protocol 2 caps 63\n", as, sizeof as) && !strcmp(as, "connected"), "connected: %s", as);
        CHECK(mgr_hcs_stop_state("paused 0, engine hcs\nengine: hcs\nstate: off, cleaning up\ndisk: x\n") == MGR_STOP_CLEANING &&
              mgr_hcs_stop_state("paused 0, engine hcs\nstate: running, switching off failed\n") == MGR_STOP_FAILED &&
              mgr_hcs_stop_state("paused 0, engine hcs\nstate: running, switching off failed: trying again\n") == MGR_STOP_FAILED &&
              mgr_hcs_stop_state("paused 0, engine hcs\nstate: running\ndisk: switching off failed\n") == MGR_STOP_RUNNING &&
              mgr_hcs_stop_state("state: off, cleaning up") == MGR_STOP_RUNNING && mgr_hcs_stop_state(NULL) == MGR_STOP_RUNNING &&
              mgr_hcs_stop_state("x\nstate: off") == MGR_STOP_RUNNING, "an HCS VM asked to stop: its stat read");
        CHECK(mgr_agent_state("guest agent connected: \"x\" protocol 1 caps 1\nthis guest agent cannot set the clock: update the guest tools in the guest\n",
                              as, sizeof as) && strstr(as, "older agent"), "an older agent: %s", as);
        CHECK(mgr_agent_state("agent off\n", as, sizeof as) && strstr(as, "off"), "off: %s", as);
        CHECK(!mgr_agent_state("\x1b[2Jguest agent connected", as, sizeof as) && !as[0] && !mgr_agent_state(NULL, as, sizeof as),
              "no status: nothing");
        CHECK(mgr_agent_clock("  guest clock: not set: a guest's file name\n", ck, sizeof ck) == 0, "only at a line's start");
        CHECK(mgr_agent_clock("guest clock: not set: the guest agent is not allowed to do this", ck, 12) == 1 && !strcmp(ck, "not set: th"),
              "cut to the buffer: %s", ck);
    }
    mgr_attach_id("win11-test", id, sizeof id);
    CHECK(!strcmp(id, "win11-test"), "plain name kept: %s", id);
    mgr_attach_id("Test VM \xC3\xA4", id, sizeof id);
    CHECK(!strncmp(id, "Test-VM-", 8) && strlen(id) == 8 + 9 && att_like(id), "spaces and UTF-8 mapped, hash added: %s", id);
    char id2[64];
    mgr_attach_id("Test VM \xC3\xB6", id2, sizeof id2);
    CHECK(strcmp(id, id2), "two names that map alike stay apart: %s %s", id, id2);
    mgr_attach_id(".hidden", id, sizeof id);
    CHECK(id[0] == '-' && att_like(id), "no leading dot: %s", id);
    mgr_attach_id("", id, sizeof id);
    CHECK(!strncmp(id, "vm-", 3) && att_like(id), "empty name: %s", id);
    char longn[300];
    memset(longn, 'a', 299); longn[299] = 0;
    mgr_attach_id(longn, id, sizeof id);
    CHECK(strlen(id) <= MGR_ID_MAX && att_like(id), "long name: %s (%zu)", id, strlen(id));
    mgr_service_name(longn, sv, sizeof sv);
    CHECK(!strncmp(sv, "vslop-", 6) && strlen(sv) <= 48 && att_like(sv), "service name: %s", sv);
    mgr_attach_id("..\\..\\Global\\x", id, sizeof id);
    CHECK(att_like(id) && !strchr(id, '\\'), "path-like name: %s", id);

    CHECK(mgr_sid_ok("S-1-5-21-3623811015-3361044348-30300820-1013") && mgr_sid_ok("S-1-5-18"), "good SIDs");
    CHECK(!mgr_sid_ok("S-1-") && !mgr_sid_ok("S-1-5-") && !mgr_sid_ok("S-1-5--1") && !mgr_sid_ok("S-1-5-x") &&
          !mgr_sid_ok("s-1-5-18") && !mgr_sid_ok("S-1-5-18)(A;;GA;;;WD"), "bad SIDs");

    uint8_t r[16];
    for (int i = 0; i < 16; i++) r[i] = (uint8_t)(i * 37 + 1);
    char u[40];
    mgr_uuid_from(r, u, sizeof u);
    CHECK(mgr_uuid_ok(u) && u[14] == '4' && strchr("89ab", u[19]), "uuid v4: %s", u);
    CHECK(!mgr_uuid_ok("0123") && !mgr_uuid_ok("0123abcd-4567-89ab-cdef-0011223344fg"), "bad uuid");

    cfg_win_paths = 1;
    MgrVm vm;
    memset(&vm, 0, sizeof vm);
    snprintf(vm.name, sizeof vm.name, "My VM");
    snprintf(vm.hda, sizeof vm.hda, "disk.img");
    snprintf(vm.tpm, sizeof vm.tpm, "D:\\tpm\\x.tpm");
    snprintf(vm.bios, sizeof vm.bios, "C:\\fw\\OVMF.fd");
    snprintf(vm.cdrom, sizeof vm.cdrom, "c:\\LIB\\My VM\\inside.iso");
    vm.nshare = 2;
    snprintf(vm.share[0], MGR_PATH, "a=E:\\share");
    snprintf(vm.share[1], MGR_PATH, "b=..\\up,ro");
    mgr_other_set(&vm, "guest-tools", "on");
    mgr_other_set(&vm, "vga", "virtio");
    snprintf(vm.extra, sizeof vm.extra, "-smp 4 \"-x y\"");
    CHECK(!strcmp(mgr_other_get(&vm, "vga"), "virtio") && !mgr_other_get(&vm, "uuid"), "other get");
    MgrGrant g[16];
    int n = mgr_service_grants(&vm, "C:\\lib\\My VM", "C:\\vslop\\vslop.exe", "C:\\vslop\\vslop-tools.iso", g, 16);
    int seen = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(g[i].path, "C:\\lib\\My VM") && g[i].write && g[i].dir) seen |= 1;
        if (!strcmp(g[i].path, "C:\\vslop\\vslop.exe") && !g[i].write) seen |= 2;
        if (!strcmp(g[i].path, "C:\\fw\\OVMF.fd") && !g[i].write) seen |= 4;
        if (!strcmp(g[i].path, "D:\\tpm\\x.tpm") && g[i].write) seen |= 8;
        if (!strcmp(g[i].path, "E:\\share") && g[i].write && g[i].dir) seen |= 16;
        if (!strcmp(g[i].path, "C:\\lib\\My VM\\..\\up") && !g[i].write && g[i].dir) seen |= 32;
        if (!strcmp(g[i].path, "C:\\vslop\\vslop-tools.iso") && !g[i].write) seen |= 64;
        if (strstr(g[i].path, "disk.img") || strstr(g[i].path, "inside.iso")) seen |= 128;
    }
    CHECK(seen == 127 && n == 7, "grants: %d entries, seen %x", n, seen);
    const char *args[MGR_SVC_ARGS];
    static char store[MGR_SVC_ARGS][MGR_PATH];
    int na = mgr_service_args(&vm, "C:\\lib\\My VM\\vm.cfg", "S-1-5-21-1-2-3-1001", 90, args, store, MGR_SVC_ARGS);
    CHECK(na == 17 && !strcmp(args[0], "-service") && !strncmp(args[1], "vslop-My-VM-", 12) && !strcmp(args[3], "C:\\lib\\My VM\\vm.cfg") &&
          !strcmp(args[5], "none") && !strcmp(args[7], args[1] + 6) && !strcmp(args[8], "-control") &&
          !strncmp(args[9], "pipe:", 5) && !strcmp(args[9] + 5, args[7]) && !strcmp(args[11], "S-1-5-21-1-2-3-1001") &&
          !strcmp(args[13], "90") && !strcmp(args[15], "4") && !strcmp(args[16], "-x y"),
          "service args (%d): %s %s ... %s", na, na > 1 ? args[1] : "", na > 7 ? args[7] : "", na > 16 ? args[16] : "");
    {   /* Settings' on-crash (a value) and virtio-input (a key alone) round trip */
        MgrVm f, back;
        static char out[CFG_MAX_FILE];
        char e[200];
        memset(&f, 0, sizeof f);
        CHECK(mgr_other_set(&f, "on-crash", "stop") && mgr_other_flag(&f, "virtio-input", 1), "set on-crash, virtio-input");
        CHECK(mgr_vm_write(&f, out, sizeof out, e, sizeof e) && strstr(out, "\non-crash = stop\n") && strstr(out, "\nvirtio-input\n"),
              "written: %s", out);
        memset(&back, 0, sizeof back);
        CHECK(parse_text(out, &back, e, sizeof e) && mgr_other_get(&back, "on-crash") && !strcmp(mgr_other_get(&back, "on-crash"), "stop") &&
              mgr_other_get(&back, "virtio-input") && !*mgr_other_get(&back, "virtio-input"), "read back: %s", e);
        CHECK(mgr_other_flag(&back, "virtio-input", 0) && !mgr_other_get(&back, "virtio-input"), "virtio-input off");
        /* hyperv: the tick box's value; a hand-written list is kept, off is no line */
        CHECK(!mgr_agent_files_on(NULL) && !mgr_agent_files_on("off") && !mgr_agent_files_on("") && mgr_agent_files_on("both") &&
              mgr_agent_files_on("to-guest"), "agent-files: ticked unless absent or off (the default since 0.7.0)");
        CHECK(!mgr_agent_files_value(NULL, 0) && !mgr_agent_files_value("both", 0) && !strcmp(mgr_agent_files_value(NULL, 1), "both") &&
              !strcmp(mgr_agent_files_value("off", 1), "both") && !strcmp(mgr_agent_files_value("from-guest", 1), "from-guest") &&
              !strcmp(mgr_agent_files_value("junk", 1), "both"), "agent-files: unticked no line, ticked both or the file's direction");
        CHECK(!mgr_hyperv_value(NULL, 0) && !mgr_hyperv_value("on", 0) && !mgr_hyperv_value("relaxed,time", 0), "hyperv unticked: no line");
        CHECK(!strcmp(mgr_hyperv_value(NULL, 1), "on") && !strcmp(mgr_hyperv_value("off", 1), "on") && !strcmp(mgr_hyperv_value("", 1), "on"),
              "hyperv ticked: on");
        CHECK(!strcmp(mgr_hyperv_value("relaxed,vpindex,time", 1), "relaxed,vpindex,time"), "hyperv ticked: the file's list kept");
        CHECK(mgr_monitors_sel(NULL) == 0 && mgr_monitors_sel("1") == 0 && mgr_monitors_sel("2") == 1 && mgr_monitors_sel("4") == 3,
              "monitors: 1-4 selected as they are");
        CHECK(mgr_monitors_sel("0") == 0 && mgr_monitors_sel("5") == 0 && mgr_monitors_sel("22") == 0 && mgr_monitors_sel("") == 0 &&
              mgr_monitors_sel("-1") == 0 && mgr_monitors_sel("3\xff") == 0, "monitors: a hostile value is one monitor");
        CHECK(!mgr_monitors_value(0) && !strcmp(mgr_monitors_value(1), "2") && !strcmp(mgr_monitors_value(3), "4") &&
              !mgr_monitors_value(-1) && !mgr_monitors_value(4), "monitors: one writes no line, 2-4 their number");
        CHECK(mgr_other_set(&back, "hyperv", mgr_hyperv_value("relaxed,vpindex,time", 1)) &&
              mgr_vm_write(&back, out, sizeof out, e, sizeof e) && strstr(out, "\nhyperv = relaxed,vpindex,time\n"), "hyperv written: %s", out);
        /* mic: only with the sound card; ticked writes on (a file's tone is kept), unticked no line */
        CHECK(mgr_mic_set(&back, 1, 1) && mgr_other_get(&back, "mic") && !strcmp(mgr_other_get(&back, "mic"), "on"), "mic ticked: on");
        CHECK(mgr_other_set(&back, "mic", "tone") && mgr_mic_set(&back, 1, 1) && !strcmp(mgr_other_get(&back, "mic"), "tone"), "mic ticked: tone kept");
        CHECK(mgr_mic_set(&back, 0, 1) && !mgr_other_get(&back, "mic"), "no sound card: no mic line");
        CHECK(mgr_other_set(&back, "mic", "off") && mgr_mic_set(&back, 1, 1) && !strcmp(mgr_other_get(&back, "mic"), "on"), "mic off ticked: on");
        CHECK(mgr_mic_set(&back, 1, 0) && !mgr_other_get(&back, "mic") && mgr_vm_write(&back, out, sizeof out, e, sizeof e) &&
              !strstr(out, "mic"), "mic unticked: no line: %s", out);
    }
    /* review D24: the TPM state inside the VM's folder is granted on its
     * own (vslop cuts its access list from the folder's) */
    snprintf(vm.tpm, sizeof vm.tpm, "tpm.state");
    n = mgr_service_grants(&vm, "C:\\lib\\My VM", "C:\\vslop\\vslop.exe", "C:\\vslop\\vslop-tools.iso", g, 16);
    seen = 0;
    for (int i = 0; i < n; i++) if (!strcmp(g[i].path, "C:\\lib\\My VM\\tpm.state") && g[i].write && !g[i].dir) seen = 1;
    CHECK(seen && n == 7, "grants: the TPM state inside the folder (%d entries)", n);
    /* the default TPM (no tpm line, UEFI, a disk): DISK.tpm, granted on its own too;
     * "tpm = none": none */
    vm.tpm[0] = 0;
    char tb[MGR_PATH];
    CHECK(mgr_tpm_file(&vm, tb, sizeof tb) && !strcmp(tb, "disk.img.tpm"), "default TPM file: disk.img.tpm");
    n = mgr_service_grants(&vm, "C:\\lib\\My VM", "C:\\vslop\\vslop.exe", "C:\\vslop\\vslop-tools.iso", g, 16);
    seen = 0;
    for (int i = 0; i < n; i++) if (!strcmp(g[i].path, "C:\\lib\\My VM\\disk.img.tpm") && g[i].write && !g[i].dir) seen = 1;
    CHECK(seen && n == 7, "grants: the default TPM state (%d entries)", n);
    snprintf(vm.tpm, sizeof vm.tpm, "none");
    CHECK(!mgr_tpm_file(&vm, tb, sizeof tb), "tpm = none: no TPM file");
    n = mgr_service_grants(&vm, "C:\\lib\\My VM", "C:\\vslop\\vslop.exe", "C:\\vslop\\vslop-tools.iso", g, 16);
    CHECK(n == 6, "grants: no TPM with tpm = none (%d entries)", n);
    vm.tpm[0] = 0; vm.bios[0] = 0;
    CHECK(!mgr_tpm_file(&vm, tb, sizeof tb), "built-in BIOS: no default TPM");
    snprintf(vm.bios, sizeof vm.bios, "C:\\fw\\OVMF.fd");
    mgr_other_set(&vm, "profile", "secure");
    CHECK(!mgr_tpm_file(&vm, tb, sizeof tb), "-profile secure: no default TPM");
    {   /* AUD-20: service.grants is read strictly */
        static const char good[] = "WD C:\\lib\\My VM\nRF C:\\fw\\OVMF.fd\nWF \\\\srv\\s\\d.img\n";
        char e[200];
        n = mgr_grants_parse(good, sizeof good - 1, g, 16, e, sizeof e);
        CHECK(n == 3 && g[0].write && g[0].dir && !strcmp(g[0].path, "C:\\lib\\My VM") && !g[1].write && !g[1].dir &&
              !strcmp(g[2].path, "\\\\srv\\s\\d.img") && g[2].write, "grants file read: %d", n);
        CHECK(mgr_grants_parse("", 0, g, 16, e, sizeof e) == 0, "an empty grants file");
        static const char *const bad[] = {
            "WD C:\\x\nbogus line\n", "WD C:\\x",  "XD C:\\x\n", "WQ C:\\x\n", "WDC:\\x\n", "WD relative\\x\n",
            "WD C:\\x\r\n", "WD C:\\a\tb\n", "WD \n", "\n",
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
            CHECK(mgr_grants_parse(bad[i], strlen(bad[i]), g, 16, e, sizeof e) < 0, "grants file refused: [%s]", bad[i]);
        static const char nul[] = "WD C:\\a\0b\n";
        CHECK(mgr_grants_parse(nul, sizeof nul - 1, g, 16, e, sizeof e) < 0, "a NUL in a grants path");
        static char many[40 * 8];
        size_t o = 0;
        for (int i = 0; i < 17; i++) o += (size_t)snprintf(many + o, sizeof many - o, "RF C:\\%d\n", i);
        CHECK(mgr_grants_parse(many, o, g, 16, e, sizeof e) < 0 && strstr(e, "more than 16"), "too many grant lines: %s", e);
        static char lng[MGR_PATH + 16];
        memset(lng, 'a', sizeof lng);
        memcpy(lng, "RF C:\\", 6);
        lng[sizeof lng - 1] = '\n';
        CHECK(mgr_grants_parse(lng, sizeof lng, g, 16, e, sizeof e) < 0 && strstr(e, "too long"), "a too long grant path: %s", e);
    }
    cfg_win_paths = 0;
}

static int att_like(const char *s)   /* what vslop's att_name_ok() takes */
{
    size_t n = strlen(s);
    if (!n || n > 48 || s[0] == '.') return 0;
    for (size_t i = 0; i < n; i++) if (!isalnum((unsigned char)s[i]) && !strchr("-_.", s[i])) return 0;
    return 1;
}
/* the Settings checkboxes "Guest can reach this computer" and "Block the
 * local network": ,host and ,restrict=internet in the net value */
/* format 2: disk, net, vnc, note, icon lines; the field parsers */
static void format2_tests(void)
{
    MgrVm a, b;
    char out[CFG_MAX_FILE], err[300];
    MgrDisk d;
    CHECK(mgr_disk_parse("x.img", &d) && !strcmp(d.file, "x.img") && !d.bus[0] && !d.ro && !d.cdrom, "plain disk");
    CHECK(mgr_disk_parse("a,b.img,bus=virtio,ro", &d) && !strcmp(d.file, "a,b.img") && !strcmp(d.bus, "virtio") && d.ro, "trailing options [%s]", d.file);
    CHECK(mgr_disk_parse("bus=ahci,media=cdrom,ro,file=c,ro.iso", &d) && !strcmp(d.file, "c,ro.iso") && d.cdrom && d.ro, "file= form [%s]", d.file);
    CHECK(mgr_disk_parse("media=cdrom,ro,file=weird,name.iso", &d) && !strcmp(d.file, "weird,name.iso"), "file= keeps commas without a known option [%s]", d.file);
    CHECK(!mgr_disk_parse("bus=scsi,file=x", &d) && !mgr_disk_parse("media=cdrom,bus=virtio,file=x", &d) && !mgr_disk_parse("bus=ahci", &d) &&
          !mgr_disk_parse("media=tape,file=x", &d) && !mgr_disk_parse("", &d), "bad disks refused");
    char line[MGR_DISK_LINE];
    MgrDisk e = { "dir\\odd,name", "ahci", 0, 1 };
    CHECK(mgr_disk_format(&e, line, sizeof line) && mgr_disk_parse(line, &d) && !strcmp(d.file, e.file) && d.ro && !strcmp(d.bus, "ahci"), "disk round trip [%s]", line);
    snprintf(e.file, sizeof e.file, "ends in,ro");   /* would read back as "ends in" + ro: not written */
    CHECK(!mgr_disk_format(&e, line, sizeof line), "a file name ending in an option refused");
    {   /* a file name just under MGR_PATH: written as "...,file=NAME", it must read back
         * (fuzz_config found "disk NAME" of 1019 bytes read, then its write refused) */
        char v[MGR_DISK_LINE + 8], cfg[MGR_DISK_LINE + 32];
        memset(v, 'q', MGR_PATH - 1); v[MGR_PATH - 1] = 0;
        memcpy(v + MGR_PATH - 1, ",bus=virtio,ro", 15);
        CHECK(mgr_disk_parse(v, &d) && strlen(d.file) == MGR_PATH - 1 && d.ro, "longest disk file name with options");
        CHECK(mgr_disk_format(&d, line, sizeof line) && mgr_disk_parse(line, &d) && strlen(d.file) == MGR_PATH - 1, "longest disk round trip");
        v[MGR_PATH] = 0; v[MGR_PATH - 1] = 'q';   /* MGR_PATH bytes: too long for the manager */
        CHECK(!mgr_disk_parse(v, &d), "disk file name of MGR_PATH bytes refused");
        memset(v, 'q', MGR_PATH - 10); memcpy(v + MGR_PATH - 10, ",a=b ", 6);
        snprintf(cfg, sizeof cfg, "disk %s= x\n", v);   /* "disk VALUE", MGR_PATH - 2 bytes: the line's " = " is in the value */
        CHECK(parse_text(cfg, &a, err, sizeof err) && a.ndisk == 1, "disk VALUE line: %s", err);
        CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && parse_text(out, &b, err, sizeof err) && b.ndisk == 1 &&
              !strcmp(a.disk[0].file, b.disk[0].file), "disk VALUE line round trip: %s", err);
    }
    MgrShare sh;
    CHECK(mgr_share_parse("home=C:\\Users\\me,ro,uid=1000,gid=100", &sh) && !strcmp(sh.dir, "C:\\Users\\me") && sh.ro && sh.uid == 1000 && sh.gid == 100, "share");
    CHECK(mgr_share_parse("t=/a,b", &sh) && !strcmp(sh.dir, "/a,b") && sh.uid == -1 && !sh.ro, "share with a comma");
    CHECK(!mgr_share_parse("=x", &sh) && !mgr_share_parse("tag", &sh) && !mgr_share_parse("t=", &sh), "bad shares");
    CHECK(mgr_share_parse("t=/a,b", &sh), "again");
    sh.reserve = 64;
    CHECK(mgr_share_format(&sh, line, sizeof line) && !strcmp(line, "t=/a,b,reserve=64"), "share format [%s]", line);
    MgrVnc v;
    CHECK(mgr_vnc_parse("5901", &v) && v.port == 5901 && !v.addr[0] && mgr_vnc_ok(&v), "vnc port");
    CHECK(mgr_vnc_parse("0.0.0.0:5902,password=pw.txt", &v) && !strcmp(v.addr, "0.0.0.0") && !strcmp(v.password, "pw.txt") && mgr_vnc_ok(&v), "vnc with a password");
    CHECK(mgr_vnc_parse("10.0.0.1:5900", &v) && !mgr_vnc_ok(&v), "a LAN address needs a password");
    CHECK(!mgr_vnc_parse("70000", &v) && !mgr_vnc_parse("host:5900", &v) && !mgr_vnc_parse("5900,pass=x", &v) && !mgr_vnc_parse("", &v), "bad vnc");
    CHECK(mgr_vnc_parse("10.0.0.1:5900", &v), "again");
    CHECK(mgr_vnc_format(&v, line, sizeof line) && !strcmp(line, "10.0.0.1:5900"), "vnc format [%s]", line);

    memset(&a, 0, sizeof a);
    a.nested = 1;
    snprintf(a.name, sizeof a.name, "F2");
    snprintf(a.hda, sizeof a.hda, "boot.vdi");
    a.ndisk = 2;
    a.disk[0] = (MgrDisk){ "data disk.img", "virtio", 0, 0 };
    a.disk[1] = (MgrDisk){ "tools.iso", "ahci", 1, 1 };
    snprintf(a.net, sizeof a.net, "user,host");
    a.nnic = 2;
    snprintf(a.nic[0], 64, "user,model=e1000e");
    snprintf(a.nic[1], 64, "user,restrict=internet");
    snprintf(a.vnc, sizeof a.vnc, "5901,password=vnc.txt");
    snprintf(a.desc, sizeof a.desc, "Build server - do not delete");
    snprintf(a.icon, sizeof a.icon, "linux");
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err), "write: %s", err);
    CHECK(strstr(out, "format = 2\n") && strstr(out, "disk = bus=virtio,file=data disk.img\n") && strstr(out, "disk = bus=ahci,media=cdrom,ro,file=tools.iso\n") &&
          strstr(out, "net = user,host\nnet = user,model=e1000e\nnet = user,restrict=internet\n") && strstr(out, "vnc = 5901,password=vnc.txt\n") &&
          strstr(out, "note = Build server") && strstr(out, "icon = linux"), "format 2 text:\n%s", out);
    CHECK(parse_text(out, &b, err, sizeof err), "reads back: %s", err);
    CHECK(b.ndisk == 2 && !memcmp(&b.disk[0], &a.disk[0], sizeof a.disk[0]) && !memcmp(&b.disk[1], &a.disk[1], sizeof a.disk[1]) &&
          b.nnic == 2 && !strcmp(b.nic[1], a.nic[1]) && !strcmp(b.vnc, a.vnc) && !strcmp(b.desc, a.desc) && !strcmp(b.icon, a.icon) && !b.nother,
          "format 2 round trip (other %d)", b.nother);
    /* format 1 files (no format line) still read; a newer format is refused */
    CHECK(parse_text("name = old\nhda = x.img\nnet = user\n", &b, err, sizeof err) && !b.ndisk && !b.nnic, "format 1: %s", err);
    CHECK(!parse_text("format = 3\nname = new\n", &b, err, sizeof err) && strstr(err, "newer vslop"), "format 3 refused: %s", err);
    CHECK(!parse_text("format = two\n", &b, err, sizeof err), "bad format value");
    CHECK(parse_text("nic = user\nnet = user,host\n", &b, err, sizeof err) && !strcmp(b.nic[0], "user") && !b.net[0] == 0, "nic key: %s", err);
    CHECK(!parse_text("net = user\nnet = none\n", &b, err, sizeof err), "net = none after a card refused");
    CHECK(!parse_text("net = user\nnet = user\nnet = user\nnet = user\nnet = user\n", &b, err, sizeof err) && strstr(err, "network cards"), "5 cards: %s", err);
    {
        char many[2048] = "";
        for (int i = 0; i <= MGR_DISKS; i++) strcat(many, "disk = d.img\n");
        CHECK(!parse_text(many, &b, err, sizeof err) && strstr(err, "disk lines"), "9 disks: %s", err);
    }
    /* what the format 2 file gives vslop itself */
    {
        static char argv_buf[8192];
        (void)argv_buf;
    }
    /* the service account gets the extra disks (write unless ro/CD) and the VNC password file */
    MgrGrant g[32];
    int ng = mgr_service_grants(&a, "/vms/F2", "/bin/vslop", NULL, g, 32);
    int dd = 0, tools_ro = 0, pw = 0;
    for (int i = 0; i < ng; i++) {
        if (strstr(g[i].path, "data disk.img") && g[i].write) dd = 1;
        if (strstr(g[i].path, "tools.iso") && !g[i].write) tools_ro = 1;
        if (strstr(g[i].path, "vnc.txt")) pw = 1;
    }
    (void)dd; (void)tools_ro; (void)pw;   /* all inside /vms/F2: the folder's own grant covers them */
    snprintf(a.disk[0].file, MGR_PATH, "/elsewhere/data.img");
    snprintf(a.vnc, sizeof a.vnc, "5901,password=/secrets/vnc.txt");
    ng = mgr_service_grants(&a, "/vms/F2", "/bin/vslop", NULL, g, 32);
    dd = pw = 0;
    for (int i = 0; i < ng; i++) {
        if (!strcmp(g[i].path, "/elsewhere/data.img") && g[i].write) dd = 1;
        if (!strcmp(g[i].path, "/secrets/vnc.txt") && !g[i].write) pw = 1;
    }
    CHECK(dd && pw, "grants for an extra disk and the VNC password");
}

static void net_tests(void)
{
    char n[64];
    snprintf(n, sizeof n, "user");
    CHECK(!mgr_net_has(n, "host") && !mgr_net_has(n, "restrict=internet"), "plain user: neither");
    CHECK(mgr_net_set(n, sizeof n, "host", 1) && !strcmp(n, "user,host"), "host on: %s", n);
    CHECK(mgr_net_set(n, sizeof n, "host", 1) && !strcmp(n, "user,host"), "host on twice: %s", n);
    CHECK(mgr_net_set(n, sizeof n, "restrict=internet", 1) && !strcmp(n, "user,host,restrict=internet"), "restrict on: %s", n);
    CHECK(mgr_net_has(n, "host") && mgr_net_has(n, "restrict=internet") && !mgr_net_has(n, "restrict"), "has: %s", n);
    CHECK(mgr_net_set(n, sizeof n, "host", 0) && !strcmp(n, "user,restrict=internet"), "host off: %s", n);
    snprintf(n, sizeof n, "user,nohost,model=e1000e");
    CHECK(!mgr_net_has(n, "host") && mgr_net_has(n, "nohost"), "nohost is not host");
    CHECK(mgr_net_set(n, sizeof n, "host", 1) && !strcmp(n, "user,model=e1000e,host"), "host on drops the old nohost: %s", n);
    CHECK(mgr_net_set(n, sizeof n, "restrict=internet", 0) && !strcmp(n, "user,model=e1000e,host"), "off when absent: %s", n);
    snprintf(n, sizeof n, "user,model=virtio,model=virtio,model=virtio,model=virtio");
    CHECK(!mgr_net_set(n, sizeof n, "restrict=internet", 1), "too long refused");
    /* the network modes (0.4): one restrict= at a time, host only drops nohost, capture= kept */
    char m[MGR_NET];
    snprintf(m, sizeof m, "user,nohost,capture=C:\\x y\\a.pcap,capture-max=5");
    CHECK(mgr_net_mode(m) == 0 && !strcmp(mgr_net_mode_text(m), "internet and LAN") && mgr_net_has_prefix(m, "capture="), "mode 0: %s", m);
    CHECK(mgr_net_set_mode(m, sizeof m, 1) && mgr_net_mode(m) == 1 && !strcmp(m, "user,nohost,capture=C:\\x y\\a.pcap,capture-max=5,restrict=internet"), "internet only: %s", m);
    CHECK(mgr_net_set_mode(m, sizeof m, 2) && mgr_net_mode(m) == 2 && !strcmp(m, "user,capture=C:\\x y\\a.pcap,capture-max=5,restrict=hostonly"), "host only: %s", m);
    CHECK(mgr_net_set_mode(m, sizeof m, 3) && mgr_net_mode(m) == 3 && !mgr_net_has(m, "restrict=hostonly") && !strcmp(mgr_net_mode_text(m), "isolated"), "isolated: %s", m);
    CHECK(mgr_net_set_mode(m, sizeof m, 0) && mgr_net_mode(m) == 0 && !strcmp(m, "user,capture=C:\\x y\\a.pcap,capture-max=5"), "back to 0: %s", m);
    CHECK(!mgr_net_has_prefix("user,host", "capture="), "no capture");
    /* internal networks (0.4): the name's rules as vslop's, the card moved there and back */
    {
        static const char *const names[] = { "lab", "a", "Lab-2_x.y", "12345678901234567890123456789012", "123456789012345678901234567890123",
                                             "", ".lab", "lab.", "a b", "a,b", "a/b", "a\\b", "con", "CON", "nul.txt", "com1", "COM9.x", "lpt0",
                                             "com", "comx", "console", "lpt", "aux1", "prn.", "\xc3\xa4", "a=b", "con.d.e", "cOm7" };
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
            CHECK(mgr_inet_name_ok(names[i]) == inet_name_ok(names[i], strlen(names[i])), "name rules agree with vslop's: \"%s\"", names[i]);
        char x[MGR_NET] = "user,host,restrict=isolated,model=e1000e,capture=C:\\c\\a.pcap,capture-max=9,dns-log", nm[40];
        CHECK(!mgr_net_internal(x, nm, sizeof nm), "a NAT card is not internal");
        CHECK(mgr_net_to_internal(x, sizeof x, "lab") && !strcmp(x, "internal=lab,model=e1000e,capture=C:\\c\\a.pcap,capture-max=9"), "to internal: %s", x);
        CHECK(mgr_net_internal(x, nm, sizeof nm) && !strcmp(nm, "lab") && mgr_net_has(x, "model=e1000e"), "internal: %s", nm);
        CHECK(!mgr_net_to_internal(x, sizeof x, "con") && !mgr_net_to_internal(x, sizeof x, "a,b") && !strcmp(x, "internal=lab,model=e1000e,capture=C:\\c\\a.pcap,capture-max=9"),
              "an invalid name refused, the card kept: %s", x);
        CHECK(mgr_net_to_internal(x, sizeof x, "other") && !strcmp(x, "internal=other,model=e1000e,capture=C:\\c\\a.pcap,capture-max=9"), "renamed: %s", x);
        CHECK(mgr_net_set(x, sizeof x, "model=e1000e", 0) && !strcmp(x, "internal=other,capture=C:\\c\\a.pcap,capture-max=9"), "the model set on an internal card: %s", x);
        CHECK(mgr_net_to_internal(x, sizeof x, NULL) && !strcmp(x, "user,capture=C:\\c\\a.pcap,capture-max=9") && mgr_net_mode(x) == 0, "back to the NAT: %s", x);
        CHECK(mgr_net_internal("internal=x", nm, 1) && !nm[0], "the name cut to its room");
        {   /* the cable (link=, 0.7.0) goes with the card to every backend */
            char lk[MGR_NET] = "user,host,link=off,model=e1000e";
            CHECK(mgr_net_to_internal(lk, sizeof lk, "lab") && !strcmp(lk, "internal=lab,link=off,model=e1000e"), "link= kept to internal: %s", lk);
            CHECK(mgr_net_to_bridge(lk, sizeof lk, "tap0") && !strcmp(lk, "bridge,ifname=tap0,link=off,model=e1000e"), "link= kept to a bridge: %s", lk);
        }
        /* bridged cards and speed limits (0.6): the rules as net_bridge.c's and net_rate.c's (tests/test_net_bridge.c and
         * test_net_rate.c hold vslop's side of the same lists) */
        static const struct { const char *n; int ok; } bn[] = { { "vslop0", 1 }, { "Ethernet 3", 1 }, { "{4D36E972-E325-11CE-BFC1-08002BE10318}", 1 },
            { "a.b_c-d:e", 1 }, { "012345678901234567890123456789012345678901234567890123456789012", 1 },
            { "0123456789012345678901234567890123456789012345678901234567890123", 0 }, { "", 0 }, { " lead", 0 }, { "trail ", 0 },
            { "a/b", 0 }, { "a\\b", 0 }, { "a,b", 0 }, { "a=b", 0 }, { "\xc3\xa4", 0 }, { "a\x1b", 0 } };
        for (unsigned i = 0; i < sizeof bn / sizeof bn[0]; i++) CHECK(mgr_bridge_name_ok(bn[i].n) == bn[i].ok, "bridge name \"%s\"", bn[i].n);
        static const struct { const char *r; int ok; } rr[] = { { "10M", 1 }, { "64k", 1 }, { "64000", 1 }, { "100G", 1 }, { "1g", 1 }, { "500K", 1 },
            { "63999", 0 }, { "63k", 0 }, { "101G", 0 }, { "100000000001", 0 }, { "", 0 }, { "M", 0 }, { "10X", 0 }, { "1M5", 0 }, { "-1M", 0 },
            { "99999999999999999999999", 0 }, { "10MM", 0 }, { " 1M", 0 } };
        for (unsigned i = 0; i < sizeof rr / sizeof rr[0]; i++) CHECK(mgr_rate_ok(rr[i].r) == rr[i].ok, "rate \"%s\"", rr[i].r);
        char y[MGR_NET] = "user,host,model=e1000e,mac=52:54:00:aa:bb:cc,capture=a.pcap,dns-log,restrict=internet", bn2[64], ri[32], ro[32], why[200];
        CHECK(!mgr_net_bridge(y, bn2, sizeof bn2), "a NAT card is not bridged");
        CHECK(mgr_net_set_rate(y, sizeof y, "10M", "10M", why, sizeof why) && mgr_net_has(y, "rate=10M") && !mgr_net_has_prefix(y, "rate-"), "one rate=: %s", y);
        CHECK(mgr_net_set_rate(y, sizeof y, "2M", "500k", why, sizeof why) && mgr_net_has(y, "rate-in=2M") && mgr_net_has(y, "rate-out=500k") && !mgr_net_has_prefix(y, "rate="),
              "rate-in= and rate-out=: %s", y);
        mgr_net_rates(y, ri, ro, sizeof ri);
        CHECK(!strcmp(ri, "2M") && !strcmp(ro, "500k"), "read back: %s %s", ri, ro);
        CHECK(!mgr_net_set_rate(y, sizeof y, "7", "", why, sizeof why) && strstr(why, "64k to 100G") && mgr_net_has(y, "rate-in=2M"), "a bad rate refused, the card kept: %s", y);
        CHECK(mgr_net_to_bridge(y, sizeof y, "Ethernet 3") && !strcmp(y, "bridge,ifname=Ethernet 3,model=e1000e,mac=52:54:00:aa:bb:cc,capture=a.pcap,rate-in=2M,rate-out=500k"),
              "to a bridge: %s", y);
        CHECK(mgr_net_bridge(y, bn2, sizeof bn2) && !strcmp(bn2, "Ethernet 3") && mgr_net_mode(y) == 0 && !mgr_net_has(y, "host"), "bridged: %s", bn2);
        CHECK(!mgr_net_to_bridge(y, sizeof y, "a,b") && !mgr_net_to_bridge(y, sizeof y, "") && mgr_net_bridge(y, bn2, sizeof bn2) && !strcmp(bn2, "Ethernet 3"), "a bad adapter refused");
        CHECK(mgr_net_to_bridge(y, sizeof y, "vslop0") && !strcmp(y, "bridge,ifname=vslop0,model=e1000e,mac=52:54:00:aa:bb:cc,capture=a.pcap,rate-in=2M,rate-out=500k"), "renamed: %s", y);
        CHECK(mgr_net_set_rate(y, sizeof y, "", "", why, sizeof why) && !mgr_net_has_prefix(y, "rate"), "limits off: %s", y);
        mgr_net_rates(y, ri, ro, sizeof ri);
        CHECK(!ri[0] && !ro[0], "none read back");
        CHECK(mgr_net_to_internal(y, sizeof y, "lab") && !strcmp(y, "internal=lab,model=e1000e,mac=52:54:00:aa:bb:cc,capture=a.pcap"), "bridge to internal: %s", y);
        CHECK(mgr_net_to_bridge(y, sizeof y, "vslop0") && mgr_net_to_internal(y, sizeof y, NULL) && !strcmp(y, "user,model=e1000e,mac=52:54:00:aa:bb:cc,capture=a.pcap"), "bridge back to the NAT: %s", y);
        CHECK(mgr_net_bridge("bridge", bn2, sizeof bn2) && !bn2[0] && !mgr_net_bridge("bridgex,ifname=a", bn2, sizeof bn2), "bridge without ifname=, bridgex");
        snprintf(x, sizeof x, "user,mac=52:54:00:aa:bb:cc,dns-log");
        CHECK(mgr_net_to_internal(x, sizeof x, "lab") && !strcmp(x, "internal=lab,mac=52:54:00:aa:bb:cc"), "mac= kept: %s", x);
        CHECK(mgr_net_mac(x, sizeof x, "52:54:00:01:02:03") && !strcmp(x, "internal=lab,mac=52:54:00:01:02:03"), "a new mac= on an internal card (clone): %s", x);
        static MgrVm iv;
        char ie[200], icfg[] = "format = 2\nname = I\nnet = internal=lab,model=e1000e\nnet = internal=other\n";
        CHECK(mgr_vm_parse(icfg, strlen(icfg), &iv, ie, sizeof ie) && !strcmp(iv.net, "internal=lab,model=e1000e") && iv.nnic == 1 && !strcmp(iv.nic[0], "internal=other"),
              "vm.cfg with internal cards read: %s", ie);
    }
    /* the card's DNS part (Network card dialog) */
    {
        char d[MGR_NET] = "user,restrict=isolated,capture=a.pcap", g[64], e[200];
        CHECK(mgr_net_set_dns(d, sizeof d, 1, "dns-hosts.txt", "192.0.2.1", e, sizeof e)
              && !strcmp(d, "user,restrict=isolated,capture=a.pcap,dns-hosts=dns-hosts.txt,dns=sinkhole:192.0.2.1,dns-log"), "DNS set: %s", d);
        CHECK(mgr_net_get(d, "dns-hosts=", g, sizeof g) && !strcmp(g, "dns-hosts.txt"), "hosts read back: %s", g);
        CHECK(mgr_net_get(d, "dns=sinkhole:", g, sizeof g) && !strcmp(g, "192.0.2.1"), "sinkhole read back: %s", g);
        CHECK(!mgr_net_get(d, "dns-log=", g, sizeof g), "no log file named");
        CHECK(mgr_net_set_dns(d, sizeof d, 1, "other.txt", "10.0.0.9", e, sizeof e)
              && !strcmp(d, "user,restrict=isolated,capture=a.pcap,dns-log,dns-hosts=other.txt,dns=sinkhole:10.0.0.9"), "DNS changed: %s", d);
        snprintf(d, sizeof d, "user,dns-log=q.log,dns-log-max=5,dns-hosts=h");
        CHECK(mgr_net_set_dns(d, sizeof d, 1, "h", "", e, sizeof e) && !strcmp(d, "user,dns-log=q.log,dns-log-max=5,dns-hosts=h"), "a log file set by hand kept: %s", d);
        CHECK(mgr_net_set_dns(d, sizeof d, 0, "", "", e, sizeof e) && !strcmp(d, "user"), "all off: %s", d);
        snprintf(d, sizeof d, "user,host");
        static const char *const badh[] = { "a,b", "..\\x", "C:\\h", "d/h", "..", "." };
        for (size_t i = 0; i < sizeof badh / sizeof *badh; i++)
            CHECK(!mgr_net_set_dns(d, sizeof d, 0, badh[i], "", e, sizeof e) && strstr(e, "VM's folder") && !strcmp(d, "user,host"), "hosts %s refused", badh[i]);
        static const char *const bads[] = { "1.2.3", "1.2.3.4.5", "256.1.1.1", "1.2.3.4 ", "a.b.c.d", "1..2.3", "0001.2.3.4", "-1.2.3.4" };
        for (size_t i = 0; i < sizeof bads / sizeof *bads; i++)
            CHECK(!mgr_net_set_dns(d, sizeof d, 0, "", bads[i], e, sizeof e) && strstr(e, "IPv4") && !strcmp(d, "user,host"), "sinkhole %s refused", bads[i]);
        char big[MGR_NET];
        memset(big, 'h', sizeof big - 20); big[sizeof big - 20] = 0;
        CHECK(!mgr_net_set_dns(d, sizeof d, 1, big, "", e, sizeof e) && strstr(e, "too long") && !strcmp(d, "user,host"), "too long refused, nothing changed");
    }
    /* a long net line (a capture path) survives the VM file's round trip */
    MgrVm v;
    char err[300];
    static char cfg[CFG_MAX_FILE];
    char line[MGR_NET + 16], val[MGR_NET - 40];
    memset(val, 'p', sizeof val - 1); val[sizeof val - 1] = 0;
    snprintf(line, sizeof line, "net = user,restrict=isolated,capture=%s\n", val);
    snprintf(cfg, sizeof cfg, "format = 2\nname = n\n%s", line);
    CHECK(mgr_vm_parse(cfg, strlen(cfg), &v, err, sizeof err) && strstr(v.net, val) && mgr_net_mode(v.net) == 3, "a long net line read: %s", err);
}

/* host USB devices: usb-device (VID:PID, found at start) and usbdev (a bus ID) lines */
static void usb_tests(void)
{
    MgrVm a, b;
    static char out[CFG_MAX_FILE];
    char err[300];
    memset(&a, 0, sizeof a);
    a.nusb = 4;
    snprintf(a.usbd[0].vid, 5, "0781"); snprintf(a.usbd[0].pid, 5, "5581"); snprintf(a.usbd[0].serial, 64, "4C530001234");
    snprintf(a.usbd[1].vid, 5, "10c4"); snprintf(a.usbd[1].pid, 5, "ea60"); snprintf(a.usbd[1].host, 16, "127.0.0.1"); a.usbd[1].port = 3241;
    snprintf(a.usbd[2].busid, 32, "1-4");
    snprintf(a.usbd[3].busid, 32, "2-1.3"); snprintf(a.usbd[3].host, 16, "192.168.1.20"); a.usbd[3].port = 3240;
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err), "usb write: %s", err);
    CHECK(strstr(out, "\nusb-device = 0781:5581,serial=4C530001234\n") && strstr(out, "\nusb-device = 10c4:ea60,server=127.0.0.1:3241\n") &&
          strstr(out, "\nusbdev = 1-4\n") && strstr(out, "\nusbdev = usbip:192.168.1.20:3240,busid=2-1.3\n"), "usb lines:\n%s", out);
    memset(&b, 0x55, sizeof b);
    CHECK(parse_text(out, &b, err, sizeof err), "usb read back: %s", err);
    CHECK(!memcmp(&a, &b, sizeof a), "usb round trip differs:\n%s", out);
    {   /* vslop's own reader: usbdev lines are -usbdev, usb-device lines are the manager's */
        size_t n = strlen(out);
        char *cp = (char *)malloc(n + 1);
        memcpy(cp, out, n);
        int cnt = 0, seen = 0;
        char **v = cfg_parse("/vm/vm.cfg", cp, n, &cnt, err, sizeof err);
        CHECK(v != NULL, "vslop refuses the usb lines: %s", err);
        for (int i = 0; v && i < cnt; i++) {
            if (!strcmp(v[i], "-usbdev")) seen++;
            CHECK(!strstr(v[i], "0781"), "usb-device reached vslop's command line: %s", v[i]);
            free(v[i]);
        }
        free(v); free(cp);
        CHECK(seen == 2, "-usbdev from vm.cfg: %d", seen);
    }
    /* forms that read; upper-case hex is kept lower-case */
    static const struct { const char *line, *key, *vid, *busid, *host; int port; } good[] = {
        { "usb-device = ABCD:00Ef", "usb-device", "abcd", "", "", 0 },
        { "usb-device = 0001:0002,server=localhost", "usb-device", "0001", "", "localhost", 0 },
        { "usb-device = 0001:0002,server=127.1.2.3:65535,serial=A-b.C_9", "usb-device", "0001", "", "127.1.2.3", 65535 },
        { "usbdev = busid=3-2", "usbdev", "", "3-2", "", 0 },
        { "usbdev = usbip:,busid=1-1", "usbdev", "", "1-1", "", 0 },
        { "usbdev = usbip::4000,busid=1-1", "usbdev", "", "1-1", "", 4000 },
        { "usbdev = usbip:10.0.0.1,busid=1-1", "usbdev", "", "1-1", "10.0.0.1", 0 },
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        CHECK(parse_text(good[i].line, &b, err, sizeof err) && b.nusb == 1 && !strcmp(b.usbd[0].vid, good[i].vid) &&
              !strcmp(b.usbd[0].busid, good[i].busid) && !strcmp(b.usbd[0].host, good[i].host) && b.usbd[0].port == good[i].port,
              "good usb line %s: %s", good[i].line, err);
    }
    /* bounds and charset: every one refused, with the line number */
    static const char *const bad[] = {
        "usb-device = 781:5581", "usb-device = 07811:5581", "usb-device = 0781:558g", "usb-device = 0781-5581", "usb-device = 0781:",
        "usb-device = :5581", "usb-device = 0781:5581,", "usb-device = 0781:5581,serial=", "usb-device = 0781:5581,serial=a b",
        "usb-device = 0781:5581,serial=a&b", "usb-device = 0781:5581,serial=a\"b", "usb-device = 0781:5581,serial=x=y",
        "usb-device = 0781:5581,serial=\xc3\xa4", "usb-device = 0781:5581,serial=a,serial=b",
        "usb-device = 0781:5581,serial=0123456789012345678901234567890123456789012345678901234567890123",
        "usb-device = 0781:5581,server=192.168.1.2", "usb-device = 0781:5581,server=10.0.0.1:3240",
        "usb-device = 0781:5581,server=127.0.0.1:0", "usb-device = 0781:5581,server=127.0.0.1:65536",
        "usb-device = 0781:5581,server=127.0.0.1:99999999999999999999", "usb-device = 0781:5581,server=127.0.0.256",
        "usb-device = 0781:5581,server=127.0.0", "usb-device = 0781:5581,server=127.0.0.1.1", "usb-device = 0781:5581,server=127.0.0.0001",
        "usb-device = 0781:5581,server=example.com", "usb-device = 0781:5581,server=127.0.0.1,server=127.0.0.2",
        "usb-device = 0781:5581,port=1", "usb-device = 0781:5581,server=127.0.0.1:+80", "usb-device = 0781:5581,server=127.0.0.1:-1",
        "usbdev = 1 4", "usbdev = 1-4;x", "usbdev = usbip:1.2.3.4", "usbdev = usbip:1.2.3.4,1-4", "usbdev = usbip:host.lan,busid=1-4",
        "usbdev = 01234567890123456789012345678901", "usbdev = busid=", "usb-device", "usbdev",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char t[300];
        snprintf(t, sizeof t, "m = 64\n%s\n", bad[i]);
        err[0] = 0;
        CHECK(!parse_text(t, &b, err, sizeof err) && strstr(err, "line 2"), "bad usb line read: %s (%s)", bad[i], err);
    }
    CHECK(!parse_text("usbdev = 1-1\nusbdev = 1-2\nusbdev = 1-3\nusbdev = 1-4\nusb-device = 0001:0002\n", &b, err, sizeof err) &&
          strstr(err, "more than 4"), "a fifth USB device: %s", err);
    /* the command line: only usb-device entries with a bus ID found, after -control, before the extra options */
    {
        const char *args[MGR_RUN_ARGS];
        static char store[MGR_RUN_ARGS][MGR_PATH];
        snprintf(a.extra, sizeof a.extra, "-m 512");
        int na = mgr_run_args(&a, "VM", "vslop.exe", "vm.cfg", args, store, MGR_RUN_ARGS);
        CHECK(na == 9 && !strcmp(args[7], "-m"), "nothing found: no -usbdev (%d)", na);
        snprintf(a.usbd[0].at, 32, "1-4");
        snprintf(a.usbd[1].at, 32, "1-7");
        snprintf(a.usbd[2].at, 32, "9-9");   /* a usbdev line: vslop reads it from vm.cfg itself */
        na = mgr_run_args(&a, "VM", "vslop.exe", "vm.cfg", args, store, MGR_RUN_ARGS);
        CHECK(na == 13 && !strcmp(args[7], "-usbdev") && !strcmp(args[8], "usbip:127.0.0.1:3240,busid=1-4") &&
              !strcmp(args[9], "-usbdev") && !strcmp(args[10], "usbip:127.0.0.1:3241,busid=1-7") && !strcmp(args[11], "-m"),
              "-usbdev args (%d): %s %s", na, na > 8 ? args[8] : "", na > 10 ? args[10] : "");
        snprintf(a.usbd[1].at, 32, "1 7");   /* not a bus ID: refused, never passed on */
        CHECK(mgr_run_args(&a, "VM", "vslop.exe", "vm.cfg", args, store, MGR_RUN_ARGS) < 0, "bad found bus ID");
        /* the HCS engine: the USB devices stay in vm.cfg, not passed (vslop would refuse -usbdev by hand) */
        CHECK(mgr_other_set(&a, "engine", "hcs"), "engine line");
        na = mgr_run_args(&a, "VM", "vslop.exe", "vm.cfg", args, store, MGR_RUN_ARGS);
        CHECK(na == 9 && !strcmp(args[7], "-m"), "HCS engine: -usbdev passed (%d)", na);
        CHECK(mgr_other_set(&a, "engine", NULL), "engine line removed");
        a.usbd[1].at[0] = 0;
        CHECK(mgr_run_args(&a, "VM", "vslop.exe", "vm.cfg", args, store, 9) < 0, "no room for -usbdev");
        static char sstore[MGR_SVC_ARGS][MGR_PATH];
        const char *sargs[MGR_SVC_ARGS];
        na = mgr_service_args(&a, "vm.cfg", NULL, 0, sargs, sstore, MGR_SVC_ARGS);
        CHECK(na == 14 && !strcmp(sargs[10], "-usbdev") && !strcmp(sargs[11], "usbip:127.0.0.1:3240,busid=1-4") && !strcmp(sargs[12], "-m"),
              "service -usbdev (%d)", na);
    }
}

/* "usbipd state" (manager_usb.h): real-looking output, hostile output, finding bus IDs */
static const char usbipd_state[] =
    "\xEF\xBB\xBF{\r\n  \"Devices\": [\r\n"
    "    {\r\n      \"BusId\": \"1-4\",\r\n      \"ClientIPAddress\": null,\r\n      \"Description\": \"USB Mass Storage Device\",\r\n"
    "      \"InstanceId\": \"USB\\\\VID_0781&PID_5581\\\\4C530001234\",\r\n      \"IsForced\": false,\r\n"
    "      \"PersistedGuid\": \"6f1c2a90-4be3-4a5e-9d0c-1b2c3d4e5f60\",\r\n      \"StubInstanceId\": null\r\n    },\r\n"
    "    {\"BusId\": \"1-7\", \"ClientIPAddress\": null, \"Description\": \"Silicon Labs CP210x \\u00e4 \\ud83d\\udcbe\\u001b[2J\\u202e\\u0085\",\r\n"
    "     \"InstanceId\": \"USB\\\\VID_10C4&PID_EA60\\\\0001\", \"IsForced\": false, \"PersistedGuid\": null, \"StubInstanceId\": null},\r\n"
    "    {\"BusId\": \"2-1\", \"ClientIPAddress\": \"172.20.0.5\", \"Description\": \"Keyboard\", \"InstanceId\": \"USB\\\\VID_046D&PID_C52B\\\\5&2B6F1C4&0&4\","
    "     \"IsForced\": true, \"PersistedGuid\": \"x\", \"StubInstanceId\": \"USB\\\\Vid_80EE&Pid_CAFE\\\\x\", \"Future\": {\"a\": [1, -2.5e3, true, {}]}},\r\n"
    "    {\"BusId\": null, \"ClientIPAddress\": null, \"Description\": \"Gone stick\", \"InstanceId\": \"USB\\\\VID_0781&PID_5581\\\\OTHER\","
    "     \"IsForced\": false, \"PersistedGuid\": \"y\", \"StubInstanceId\": null},\r\n"
    "    {\"BusId\": \"3-1 \", \"InstanceId\": \"USB\\\\VID_1111&PID_2222\\\\A\", \"PersistedGuid\": \"z\"},\r\n"
    "    {\"BusId\": \"3-2\", \"InstanceId\": \"HID\\\\VID_1111&PID_2222\\\\A\", \"PersistedGuid\": \"z\"}\r\n"
    "  ]\r\n}\r\n";

static int state(const char *text, size_t n, MgrUsbHost *h, int max)
{
    char err[200];
    char *b = (char *)malloc(n ? n : 1);   /* exactly n bytes: ASan sees a read past the end */
    memcpy(b, text, n);
    int r = mgr_usbipd_state_parse(b, n, h, max, err, sizeof err);
    free(b);
    return r;
}
static int state_s(const char *text) { static MgrUsbHost h[MGR_USBIPD_DEVS]; return state(text, strlen(text), h, MGR_USBIPD_DEVS); }

static void usbipd_tests(void)
{
    static MgrUsbHost h[MGR_USBIPD_DEVS];
    int n = state(usbipd_state, sizeof usbipd_state - 1, h, MGR_USBIPD_DEVS);
    CHECK(n == 4, "devices: %d", n);
    if (n == 4) {
        CHECK(!strcmp(h[0].busid, "1-4") && !strcmp(h[0].vid, "0781") && !strcmp(h[0].pid, "5581") && !strcmp(h[0].serial, "4C530001234") &&
              h[0].shared && !h[0].attached && !strcmp(h[0].desc, "USB Mass Storage Device"), "stick: %s %s:%s %s", h[0].busid, h[0].vid, h[0].pid, h[0].serial);
        CHECK(!strcmp(h[1].vid, "10c4") && !strcmp(h[1].pid, "ea60") && !h[1].shared && !strcmp(h[1].serial, "0001") &&
              !strcmp(h[1].desc, "Silicon Labs CP210x \xc3\xa4 \xf0\x9f\x92\xbe?[2J??"), "serial adapter, cleaned description [%s]", h[1].desc);
        CHECK(!h[2].serial[0] && h[2].attached && h[2].shared, "keyboard: Windows' own ID, attached");
        CHECK(!h[3].busid[0] && h[3].shared && !strcmp(h[3].serial, "OTHER"), "a shared device not plugged in");
    }
    /* hostile and malformed output: refused as a whole, never half read */
    static const char *const bad[] = {
        "", "null", "[]", "{}", "{\"Devices\": {}}", "{\"Devices\": [] ", "{\"Devices\": []} x", "{\"Devices\": [], \"Devices\": []}",
        "{\"Devices\": [{\"BusId\": \"1-1\"},]}", "{\"Devices\": [{\"BusId\" \"1-1\"}]}", "{\"Devices\": [{\"BusId\": \"1-1\x01\"}]}",
        "{\"Devices\": [{\"BusId\": \"\\x\"}]}", "{\"Devices\": [{\"BusId\": \"\\u12\"}]}", "{\"Devices\": [{\"BusId\": \"\\ud800\"}]}",
        "{\"Devices\": [{\"BusId\": \"\\udc00x\"}]}", "{\"Devices\": [{\"BusId\": \"\\ud800\\u0041\"}]}", "{\"Devices\": [{\"BusId\": \"\xff\"}]}",
        "{\"Devices\": [{\"BusId\": \"1-1", "{\"Devices\": [{\"BusId\": tru}]}", "{\"Devices\": [{\"BusId\": 12}]}", "{\"Devices\": [1]}",
        "{\"Devices\": [{\"BusId\": \"\\", "{\"Devices\"", "{\"Devices\":", "{\"Devices\": [{\"Description\": [}]}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(state_s(bad[i]) < 0, "bad state %zu read: %s", i, bad[i]);
    {   /* nesting deeper than the limit, in an unknown field */
        static char deep[4096];
        size_t o = (size_t)snprintf(deep, sizeof deep, "{\"Devices\": [], \"x\": ");
        for (int i = 0; i < 2000; i++) deep[o++] = '[';
        for (int i = 0; i < 2000; i++) deep[o++] = ']';
        deep[o++] = '}'; deep[o] = 0;
        CHECK(state_s(deep) < 0, "2000 levels deep");
        o = (size_t)snprintf(deep, sizeof deep, "{\"Devices\": [], \"x\": ");
        for (int i = 0; i < 10; i++) deep[o++] = '[';
        for (int i = 0; i < 10; i++) deep[o++] = ']';
        deep[o++] = '}'; deep[o] = 0;
        CHECK(state_s(deep) == 0, "10 levels deep");
    }
    {   /* too long; many devices; a huge description */
        size_t big = MGR_USBIPD_MAX + 1;
        char *b = (char *)malloc(big);
        memset(b, ' ', big);
        memcpy(b, "{\"Devices\": []}", 15);
        CHECK(state(b, big, h, MGR_USBIPD_DEVS) < 0 && state(b, big - 1, h, MGR_USBIPD_DEVS) == 0, "size limit");
        size_t o = (size_t)snprintf(b, big, "{\"Devices\": [");
        for (int i = 0; i < 1000; i++)
            o += (size_t)snprintf(b + o, big - o, "%s{\"BusId\": \"1-%d\", \"InstanceId\": \"USB\\\\VID_0001&PID_0002\\\\S%d\", \"PersistedGuid\": \"g\"}", i ? "," : "", i, i);
        o += (size_t)snprintf(b + o, big - o, "]}");
        CHECK(state(b, o, h, MGR_USBIPD_DEVS) == MGR_USBIPD_DEVS && !strcmp(h[63].busid, "1-63"), "1000 devices: the first 64 kept");
        CHECK(state(b, o, h, 3) == 3, "max 3");
        o = (size_t)snprintf(b, big, "{\"Devices\": [{\"BusId\": \"1-1\", \"InstanceId\": \"USB\\\\VID_0001&PID_0002\\\\S\", \"Description\": \"");
        for (int i = 0; i < 100000; i++) o += (size_t)snprintf(b + o, big - o, i % 3 ? "x" : "\xc3\xa4");
        o += (size_t)snprintf(b + o, big - o, "\"}]}");
        CHECK(state(b, o, h, MGR_USBIPD_DEVS) == 1 && strlen(h[0].desc) < MGR_USB_DESC && cfg_utf8_len((const unsigned char *)h[0].desc, strlen(h[0].desc)),
              "a long description cut at a character");
        free(b);
    }
    {   /* random damage to the real output: ASan/UBSan, and whatever reads is well formed */
        unsigned seed = 12345;
        char t[sizeof usbipd_state];
        for (int r = 0; r < 20000; r++) {
            memcpy(t, usbipd_state, sizeof t);
            size_t len = sizeof usbipd_state - 1;
            for (int k = 0; k < 1 + r % 4; k++) {
                seed = seed * 1103515245u + 12345u;
                if (!len) break;
                size_t at = (seed >> 8) % len;
                if (seed & 1) t[at] = (char)(seed >> 16);
                else len = at;
            }
            int m = state(t, len, h, MGR_USBIPD_DEVS);
            for (int i = 0; i < m; i++)
                for (const char *q = h[i].desc; *q; q++) if ((unsigned char)*q < 0x20 || *q == 0x7f) { CHECK(0, "control character in a description"); break; }
            for (int i = 0; i < m; i++) CHECK(!h[i].busid[0] || mgr_usb_busid_ok(h[i].busid), "bus ID");
        }
    }
    /* finding the bus ID of each usb-device entry */
    n = state(usbipd_state, sizeof usbipd_state - 1, h, MGR_USBIPD_DEVS);
    MgrVm vm;
    char notes[2048];
    memset(&vm, 0, sizeof vm);
    vm.nusb = 4;
    mgr_usb_parse("usb-device", "0781:5581", &vm.usbd[0]);
    mgr_usb_parse("usb-device", "10c4:ea60", &vm.usbd[1]);              /* not shared */
    mgr_usb_parse("usb-device", "046d:c52b", &vm.usbd[2]);              /* in use */
    mgr_usb_parse("usb-device", "dead:beef", &vm.usbd[3]);              /* not there */
    notes[0] = 0;
    CHECK(mgr_usb_resolve(&vm, h, n, -1, notes, sizeof notes) == 1 && !strcmp(vm.usbd[0].at, "1-4") && !vm.usbd[1].at[0] && !vm.usbd[2].at[0] && !vm.usbd[3].at[0] &&
          strstr(notes, "usbipd bind --busid 1-7") && strstr(notes, "in use by another") && strstr(notes, "dead:beef is not plugged in"), "found: %s", notes);
    mgr_usb_parse("usb-device", "0781:5581,serial=other", &vm.usbd[1]);  /* a serial that is not plugged in (case aside) */
    mgr_usb_parse("usb-device", "0781:5581,serial=4c530001234", &vm.usbd[2]);   /* the same stick as entry 0 */
    mgr_usb_parse("usbdev", "1-4", &vm.usbd[3]);
    notes[0] = 0;
    CHECK(mgr_usb_resolve(&vm, h, n, -1, notes, sizeof notes) == 0 && strstr(notes, "already in this VM's list"), "duplicates: %s", notes);
    vm.nusb = 3;
    notes[0] = 0;
    CHECK(mgr_usb_resolve(&vm, h, n, -1, notes, sizeof notes) == 1 && vm.usbd[0].at[0] && !vm.usbd[2].at[0] && strstr(notes, "serial other is not plugged in"), "serial: %s", notes);
    {   /* two identical devices: only a serial tells them apart */
        MgrUsbHost two[2];
        memset(two, 0, sizeof two);
        for (int i = 0; i < 2; i++) { snprintf(two[i].busid, 32, "1-%d", i + 1); snprintf(two[i].vid, 5, "10c4"); snprintf(two[i].pid, 5, "ea60"); two[i].shared = 1; }
        snprintf(two[1].serial, 64, "B2");
        memset(&vm, 0, sizeof vm);
        vm.nusb = 1;
        mgr_usb_parse("usb-device", "10c4:ea60", &vm.usbd[0]);
        notes[0] = 0;
        CHECK(mgr_usb_resolve(&vm, two, 2, -1, notes, sizeof notes) == 0 && strstr(notes, "2 plugged-in USB devices"), "ambiguous: %s", notes);
        memset(notes, 'x', sizeof notes);
        notes[0] = 0;
        CHECK(mgr_usb_resolve(&vm, two, 2, -1, notes, 10) == 0 && strlen(notes) == 9 && notes[10] == 'x', "notes bounded: %zu", strlen(notes));
        mgr_usb_parse("usb-device", "10c4:ea60,serial=b2", &vm.usbd[0]);
        notes[0] = 0;
        CHECK(mgr_usb_resolve(&vm, two, 2, -1, notes, sizeof notes) == 1 && !strcmp(vm.usbd[0].at, "1-2") && !notes[0], "serial picks");
    }
    char cl[] = "a\x1b[31mb\xc2\x9b" "c\xe2\x80\xae" "d\xe2\x81\xa6" "e\x7f\xff" "f\xc3\xa4";
    mgr_usb_clean(cl);
    CHECK(!strcmp(cl, "a?[31mb?c?d?e??f\xc3\xa4"), "clean: [%s]", cl);
}

/* the Captures window's logic (src/manager_capt.h): which names from the
 * capture folder are listed (hostile ones too), Rename's check, the
 * folder, sorting */
static void capt_tests(void)
{
    static const char *const good[] = { "vslop-20261219-101500.png", "Shot.PNG", "a.jpg", "b.JPEG", "rec.mp4", "old.avi",
                                        "työ kuva 💾.png", "v1.2.png", "con1.png", "comx.png", "nul_.png", ".x.png" };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) CHECK(capt_name_ok(good[i]), "listed: %s", good[i]);
    static const char *const bad[] = { "", ".png", "x.txt", "x.png.exe", "x", "a/b.png", "a\\b.png", "c:x.png", "..png", "a..b.png",
                                       "../x.png", "x.png.", "x.png ", " x.png", "x\ty.png", "x\033[2Jy.png", "x\x7fy.png",
                                       "x\xc2\x9b" "2Jy.png", "x\xe2\x80\xaegnp.exe.png", "x\xe2\x81\xa6y.png", "x\xef\xbb\xbfy.png",
                                       "x\xff.png", "x\xc0\xaf.png", "x\xed\xa0\x80.png", "CON.png", "con.tar.png", "nul .png", "Aux.jpg",
                                       "COM1.png", "lpt9.mp4", "com\xc2\xb9.png", "CONIN$.png", "conout$.avi", "a?b.png", "a*b.png",
                                       "a<b.png", "a|b.png", "a\"b.png" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!capt_name_ok(bad[i]), "refused: [%s]", bad[i]);
    char longn[CAPT_NAME_MAX + 8];
    memset(longn, 'a', sizeof longn);
    memcpy(longn + CAPT_NAME_MAX - 4, ".png", 5);
    CHECK(capt_name_ok(longn), "a name of %d bytes listed", CAPT_NAME_MAX);
    memset(longn, 'a', sizeof longn);
    memcpy(longn + CAPT_NAME_MAX - 3, ".png", 5);
    CHECK(!capt_name_ok(longn), "a name of %d bytes refused", CAPT_NAME_MAX + 1);
    CHECK(capt_kind("A.Jpeg") == CAPT_JPG && capt_kind("x.MP4") == CAPT_MP4 && capt_kind("x.avi") == CAPT_AVI && capt_kind("x.gif") < 0, "kinds");
    CHECK(capt_is_picture(CAPT_PNG) && capt_is_picture(CAPT_JPG) && !capt_is_picture(CAPT_MP4), "pictures");

    char out[CAPT_NAME_MAX + 1], why[200];
    CHECK(capt_rename_check("a.png", "  holiday  ", out, sizeof out, why, sizeof why) && !strcmp(out, "holiday.png"), "extension added: %s", out);
    CHECK(capt_rename_check("a.png", "v1.2", out, sizeof out, why, sizeof why) && !strcmp(out, "v1.2.png"), "a dot, no capture extension: %s", out);
    CHECK(capt_rename_check("a.png", "Holiday.PNG", out, sizeof out, why, sizeof why) && !strcmp(out, "Holiday.PNG"), "same extension typed: %s", out);
    CHECK(capt_rename_check("a.jpg", "b.jpeg", out, sizeof out, why, sizeof why), "jpg and jpeg are one kind");
    CHECK(!capt_rename_check("a.png", "b.mp4", out, sizeof out, why, sizeof why) && strstr(why, ".png"), "another kind refused: %s", why);
    CHECK(!capt_rename_check("a.png", "   ", out, sizeof out, why, sizeof why), "empty refused");
    static const char *const rbad[] = { "../x", "..\\x", "a/b", "a\\b", "C:x", "x..y", "..", ".", "con", "COM1", "lpt1.png", "x.", "a\x01", "a?",
                                        "a\xe2\x80\xae" "gnp", "a\xff" };
    for (size_t i = 0; i < sizeof rbad / sizeof rbad[0]; i++) {
        int ok = capt_rename_check("a.png", rbad[i], out, sizeof out, why, sizeof why);
        CHECK(!ok, "rename to [%s] refused (got %s)", rbad[i], ok ? out : "");
    }
    memset(longn, 'b', sizeof longn);
    longn[CAPT_NAME_MAX - 4] = 0;
    CHECK(capt_rename_check("a.png", longn, out, sizeof out, why, sizeof why) && strlen(out) == CAPT_NAME_MAX, "longest name with its extension");
    longn[CAPT_NAME_MAX - 4] = 'b'; longn[CAPT_NAME_MAX - 3] = 0;
    CHECK(!capt_rename_check("a.png", longn, out, sizeof out, why, sizeof why), "one byte longer refused");
    char small[8];
    CHECK(!capt_rename_check("a.png", "longer", small, sizeof small, why, sizeof why), "out too small refused");

    MgrVm vm;
    memset(&vm, 0, sizeof vm);
    char d[MGR_PATH];
    cfg_win_paths = 1;
    CHECK(capt_dir(&vm, "C:\\VMs\\A", d, sizeof d) && !strcmp(d, "C:\\VMs\\A\\screenshots"), "default folder: %s", d);
    mgr_other_set(&vm, "capture-dir", "caps");
    CHECK(capt_dir(&vm, "C:\\VMs\\A", d, sizeof d) && !strcmp(d, "C:\\VMs\\A\\caps"), "vm.cfg's, relative: %s", d);
    mgr_other_set(&vm, "capture-dir", "D:\\pics");
    CHECK(capt_dir(&vm, "C:\\VMs\\A", d, sizeof d) && !strcmp(d, "D:\\pics"), "vm.cfg's, absolute: %s", d);
    snprintf(vm.extra, sizeof vm.extra, "-m 512 -capture-dir \"E:\\my caps\"");
    CHECK(capt_dir(&vm, "C:\\VMs\\A", d, sizeof d) && !strcmp(d, "E:\\my caps"), "the extra options win: %s", d);
    cfg_win_paths = 0;

    CaptFile f[4];
    memset(f, 0, sizeof f);
    snprintf(f[0].name, sizeof f[0].name, "b.png"); f[0].mtime = 300; f[0].size = 10; f[0].kind = CAPT_PNG;
    snprintf(f[1].name, sizeof f[1].name, "A.mp4"); f[1].mtime = 100; f[1].size = 99; f[1].kind = CAPT_MP4;
    snprintf(f[2].name, sizeof f[2].name, "c.jpg"); f[2].mtime = 300; f[2].size = 5; f[2].kind = CAPT_JPG;
    snprintf(f[3].name, sizeof f[3].name, "a.avi"); f[3].mtime = 200; f[3].size = 50; f[3].kind = CAPT_AVI;
    capt_sort(f, 4, CAPT_BY_DATE, 1);
    CHECK(!strcmp(f[0].name, "b.png") && !strcmp(f[1].name, "c.jpg") && !strcmp(f[2].name, "a.avi") && !strcmp(f[3].name, "A.mp4"),
          "newest first, ties by name: %s %s %s %s", f[0].name, f[1].name, f[2].name, f[3].name);
    capt_sort(f, 4, CAPT_BY_NAME, 0);
    CHECK(!strcmp(f[0].name, "a.avi") && !strcmp(f[1].name, "A.mp4") && !strcmp(f[3].name, "c.jpg"), "by name, case ignored: %s %s", f[0].name, f[1].name);
    capt_sort(f, 4, CAPT_BY_SIZE, 1);
    CHECK(f[0].size == 99 && f[3].size == 5, "by size, largest first");
    capt_sort(f, 4, CAPT_BY_KIND, 0);
    CHECK(f[0].kind == CAPT_PNG && f[3].kind == CAPT_AVI, "by kind");
    capt_size_text(512, d, sizeof d); CHECK(!strcmp(d, "512 bytes"), "%s", d);
    capt_size_text(1536, d, sizeof d); CHECK(!strcmp(d, "1.5 KB"), "%s", d);
    capt_size_text(5u << 20, d, sizeof d); CHECK(!strcmp(d, "5.0 MB"), "%s", d);
    capt_size_text(3ull << 30, d, sizeof d); CHECK(!strcmp(d, "3.00 GB"), "%s", d);
}

/* ---- groups and tags (labels.cfg, manager_labels.h) */
static int lbl_parse_text(const char *t, MgrLabels *lb)
{
    size_t n = strlen(t);
    char *b = (char *)malloc(n + 1);
    memcpy(b, t, n);
    int ok = mgr_labels_parse(b, n, lb);
    free(b);
    return ok;
}
static void labels_tests(void)
{
    char c[MGR_PATH], why[160];
    CHECK(mgr_label_clean("  Work \t  stuff  ", MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why) && !strcmp(c, "Work stuff"), "trim and one space: [%s]", c);
    CHECK(mgr_label_clean("Ty\xC3\xB6\xC2\xA0kone \xF0\x9F\x92\xBE", MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why) && !strcmp(c, "Ty\xC3\xB6 kone \xF0\x9F\x92\xBE"), "UTF-8, no-break space a space: [%s]", c);
    CHECK(mgr_label_clean("   ", MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why) && !c[0], "spaces only: empty");
    CHECK(!mgr_label_clean("a,b", MGR_TAG_MAX, 1, c, sizeof c, why, sizeof why) && strstr(why, "comma"), "a comma in a tag: %s", why);
    CHECK(mgr_label_clean("a,b", MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why), "a comma in a group is fine");
    static const char *const bad[] = { "ab\x01", "a\x7F", "x\xE2\x80\xAEgpj.exe", "zero\xE2\x80\x8Bwidth", "bom\xEF\xBB\xBF", "c1\xC2\x85",
                                        "\xC3", "\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "line\xE2\x80\xA8sep", "iso\xE2\x81\xA6x", "nl\n", NULL };
    for (int i = 0; bad[i]; i++) CHECK(!mgr_label_clean(bad[i], MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why), "refused: bad %d", i);
    char longg[MGR_GROUP_MAX + 2];
    memset(longg, 'g', sizeof longg - 1); longg[sizeof longg - 1] = 0;
    CHECK(!mgr_label_clean(longg, MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why) && strstr(why, "longer"), "a group of %d bytes: %s", MGR_GROUP_MAX + 1, why);
    longg[MGR_GROUP_MAX] = 0;
    CHECK(mgr_label_clean(longg, MGR_GROUP_MAX, 0, c, sizeof c, why, sizeof why) && strlen(c) == MGR_GROUP_MAX, "a group of %d bytes", MGR_GROUP_MAX);
    CHECK(!mgr_label_clean("x", MGR_GROUP_MAX, 0, c, 8, why, sizeof why), "no room refused");

    MgrLabels lb, back;
    memset(&lb, 0, sizeof lb);
    CHECK(mgr_tags_parse(" windows , Test,test, ,  build  server ", &lb, why, sizeof why) && lb.ntag == 3 && !strcmp(lb.tag[0], "windows") &&
          !strcmp(lb.tag[1], "Test") && !strcmp(lb.tag[2], "build server"), "tags: %d %s", lb.ntag, why);
    mgr_tags_text(&lb, c, sizeof c);
    CHECK(!strcmp(c, "windows, Test, build server"), "tags text: %s", c);
    CHECK(mgr_labels_has_tag(&lb, "TEST") && !mgr_labels_has_tag(&lb, "tes"), "tag lookup without case");
    {
        char many[400] = "";
        for (int i = 0; i <= MGR_TAGS; i++) snprintf(many + strlen(many), sizeof many - strlen(many), "t%d,", i);
        MgrLabels keep = lb;
        CHECK(!mgr_tags_parse(many, &lb, why, sizeof why) && strstr(why, "more than") && !memcmp(&keep, &lb, sizeof lb), "%d tags refused, nothing changed: %s", MGR_TAGS + 1, why);
        CHECK(!mgr_tags_parse("ok, a\xE2\x80\xAE", &lb, why, sizeof why) && !memcmp(&keep, &lb, sizeof lb), "a bidi override refused: %s", why);
    }
    CHECK(mgr_labels_set_group(&lb, "\"Quoted\" group", why, sizeof why), "group");
    char out[MGR_LABELS_MAX_FILE];
    CHECK(mgr_labels_write(&lb, out, sizeof out), "labels write");
    CHECK(strstr(out, "\nformat = 1\n") && strstr(out, "\ngroup = \"\"Quoted\" group\"\n") && strstr(out, "\ntag = build server\n"), "labels text:\n%s", out);
    CHECK(lbl_parse_text(out, &back) && !back.ro && !strcmp(back.group, lb.group) && back.ntag == 3 && !strcmp(back.tag[2], "build server"), "labels round trip: %s", back.why);
    MgrLabels hand = lb;
    snprintf(hand.tag[0], sizeof hand.tag[0], "a,b");
    CHECK(!mgr_labels_write(&hand, out, sizeof out), "write refuses a tag the reader would refuse");
    hand = lb; hand.ntag = MGR_TAGS + 1;
    CHECK(!mgr_labels_write(&hand, out, sizeof out), "write refuses a bad count");
    CHECK(!mgr_labels_write(&lb, out, 40), "write: small buffer");

    CHECK(lbl_parse_text("format = 1\ngroup = W\ncolor = red\nlater-key\ntag = x\n", &back) && !back.ro && !strcmp(back.group, "W") && back.ntag == 1, "unknown keys ignored");
    CHECK(lbl_parse_text("format = 2\ngroup = W\n", &back) && back.ro && !strcmp(back.group, "W") && strstr(back.why, "newer"), "a newer format: read-only: %s", back.why);
    CHECK(!lbl_parse_text("group = ok\ntag = a,b\n", &back) && back.ro && !strcmp(back.group, "ok") && strstr(back.why, "line 2"), "a bad tag: read-only: %s", back.why);
    CHECK(!lbl_parse_text("group = a\xE2\x80\x8B\n", &back) && back.ro, "a zero-width space in a file: refused");
    CHECK(!lbl_parse_text("format = x\n", &back) && back.ro, "a bad format line");
    CHECK(!lbl_parse_text("group\n", &back) && back.ro, "group without a value");
    {
        char big[MGR_LABELS_MAX_FILE + 64];
        memset(big, '#', sizeof big - 1); big[sizeof big - 1] = 0;
        CHECK(!lbl_parse_text(big, &back) && back.ro, "a file over %d bytes refused", MGR_LABELS_MAX_FILE);
        char tags[4000] = "";
        for (int i = 0; i < 40; i++) snprintf(tags + strlen(tags), sizeof tags - strlen(tags), "tag = t%d\n", i);
        CHECK(!lbl_parse_text(tags, &back) && back.ro && back.ntag <= MGR_TAGS, "40 tag lines: refused, at most %d kept (%d)", MGR_TAGS, back.ntag);
    }
    /* hostile files: never more than the limits, and what reads, writes and reads back the same */
    unsigned seed = 12345;
    for (int r = 0; r < 3000; r++) {
        char f[256];
        size_t n = 0;
        const char *pieces[] = { "group = ", "tag = ", "format = ", "\n", " ", ",", "\"", "\xE2\x80\xAE", "\xC3\xA4", "a", "Z", "#", "=", "\t", "\xFF", "1", "2" };
        while (n < 200) { seed = seed * 1103515245u + 12345u; const char *pc = pieces[(seed >> 16) % (sizeof pieces / sizeof pieces[0])]; size_t l = strlen(pc); memcpy(f + n, pc, l); n += l; }
        f[n] = 0;
        MgrLabels x, y;
        int ok = lbl_parse_text(f, &x);
        CHECK(x.ntag >= 0 && x.ntag <= MGR_TAGS && strlen(x.group) <= MGR_GROUP_MAX, "random %d: bounds", r);
        if (ok && !x.ro) {
            CHECK(mgr_labels_write(&x, out, sizeof out) && lbl_parse_text(out, &y) && !y.ro && !strcmp(x.group, y.group) && x.ntag == y.ntag, "random %d: round trip", r);
            for (int i = 0; i < x.ntag && i < y.ntag; i++) CHECK(!strcmp(x.tag[i], y.tag[i]), "random %d: tag %d", r, i);
        }
    }
    /* vm.cfg and manager.cfg do not change with a group: vslop and older managers read them as before */
    {
        MgrVm a;
        static char o1[CFG_MAX_FILE], o2[CFG_MAX_FILE], m1[4096], m2[4096];
        char err[300];
        fill(&a);
        snprintf(a.extra, sizeof a.extra, "-gditext");
        CHECK(mgr_vm_write(&a, o1, sizeof o1, err, sizeof err) && mgr_vmside_write(&a, m1, sizeof m1), "write without labels");
        a.lbl = lb;
        CHECK(mgr_vm_write(&a, o2, sizeof o2, err, sizeof err) && mgr_vmside_write(&a, m2, sizeof m2), "write with labels");
        CHECK(!strcmp(o1, o2) && !strcmp(m1, m2), "vm.cfg and manager.cfg the same with a group and tags");
    }
}

/* ---- the command line shown (manager_cmdline.h) */
/* a PowerShell line split the way PowerShell reads a native command's
 * arguments of the forms mgr_shell_line() writes: "& " first, then bare
 * words and '...' strings with '' for one quote */
static int ps_split(const char *s, char out[][MGR_PATH], int max)
{
    if (strncmp(s, "& ", 2)) return -1;
    s += 2;
    int n = 0;
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        if (n >= max) return -1;
        size_t o = 0;
        if (*s == '\'') {
            for (s++; ; ) {
                if (!*s) return -1;
                if (*s == '\'' && s[1] == '\'') { out[n][o++] = '\''; s += 2; continue; }
                if (*s == '\'') { s++; break; }
                out[n][o++] = *s++;
            }
        } else while (*s && *s != ' ') out[n][o++] = *s++;
        out[n][o] = 0;
        n++;
    }
    return n;
}
static void cmdline_tests(void)
{
    char h[200];
    CHECK(mgr_secret_hide("5555,token=abc", h, sizeof h) == 1 && !strcmp(h, "5555,token=" MGR_HIDDEN), "token: %s", h);
    CHECK(mgr_secret_hide("pipe:x,TOKEN=abc,ro", h, sizeof h) == 1 && !strcmp(h, "pipe:x,TOKEN=" MGR_HIDDEN ",ro"), "TOKEN in the middle: %s", h);
    CHECK(mgr_secret_hide("5901,password=C:\\pw.txt", h, sizeof h) == 1 && !strcmp(h, "5901,password=" MGR_HIDDEN), "vnc password: %s", h);
    CHECK(mgr_secret_hide("token=x,token=y", h, sizeof h) == 1 && !strcmp(h, "token=" MGR_HIDDEN ",token=" MGR_HIDDEN), "two: %s", h);
    CHECK(mgr_secret_hide("notatoken=abc,x=token=1", h, sizeof h) == 0 && !strcmp(h, "notatoken=abc,x=token=1"), "only whole keys: %s", h);
    CHECK(mgr_secret_hide("-control", h, sizeof h) == 0 && !strcmp(h, "-control"), "plain");
    CHECK(mgr_secret_hide_ex("-control 5555,token=abc -m 4 \"x,password=a b\"", h, sizeof h, 1) == 1 &&
          !strcmp(h, "-control 5555,token=" MGR_HIDDEN " -m 4 \"x,password=" MGR_HIDDEN " b\""), "a whole line: %s", h);
    CHECK(mgr_secret_hide_ex("token=abc", h, sizeof h, 1) == 1 && !strcmp(h, "token=" MGR_HIDDEN), "a line that is a token: %s", h);
    CHECK(mgr_secret_hide("1,token=SECRETVALUE", h, 14) == -1 && !strstr(h, "SECR") && !strstr(h, "1,t"), "no room: never part of it: %s", h);
    CHECK(mgr_secret_hide("1,token=SECRETVALUE", h, 4) == -1 && !h[0], "no room at all");

    /* a VM with a control token, a VNC password file, a token in the
     * extra options and a USB device found at the last start */
    static MgrVm vm;
    static char cfgt[CFG_MAX_FILE], line[32768], err[300];
    memset(&vm, 0, sizeof vm);
    mgr_preset(&vm, MGR_OS_WIN11, "C:\\fw\\OVMF.fd");
    snprintf(vm.name, sizeof vm.name, "Win & 100%% it's");
    snprintf(vm.hda, sizeof vm.hda, "disk.vdi");
    vm.control_port = 5555;
    snprintf(vm.control_token, sizeof vm.control_token, "SECRETTOKEN1");
    snprintf(vm.vnc, sizeof vm.vnc, "0.0.0.0:5901,password=pw.txt");
    snprintf(vm.extra, sizeof vm.extra, "-serial tcp:5556,token=SECRETTOKEN2 -gditext");
    CHECK(mgr_usb_parse("usb-device", "046d:c52b", &vm.usbd[0]), "usb line");
    vm.nusb = 1;
    snprintf(vm.usbd[0].at, sizeof vm.usbd[0].at, "7-3");
    CHECK(mgr_vm_write(&vm, cfgt, sizeof cfgt, err, sizeof err), "vm.cfg: %s", err);
    CHECK(strstr(cfgt, "SECRETTOKEN1") != NULL, "vm.cfg keeps the token (the check below means something)");
    const char *exe = "C:\\Program Files\\vslop\\vslop.exe", *cfg = "C:\\Users\\J\xC3\xB6rg\\vslop VMs\\Win & 100% it's\\vm.cfg";
    const char *fname = "Win & 100% it's";
    int was = cfg_win_paths;
    cfg_win_paths = 1;
    static char store[MGR_RUN_ARGS][MGR_PATH], back[600][MGR_PATH];
    const char *args[MGR_RUN_ARGS];
    MgrVm run = vm;
    run.usbd[0].at[0] = 0;   /* the shown command: no bus ID */
    int na = mgr_run_args(&run, fname, exe, cfg, args, store, MGR_RUN_ARGS);
    CHECK(na == 10, "the manager's own args: %d", na);
    for (int sh = 0; sh < 2; sh++)
        for (int ex = 0; ex < 2; ex++) {
            unsigned fl = 0;
            int ok = mgr_show_cmdline(&vm, fname, exe, cfg, cfgt, strlen(cfgt), sh, ex, line, sizeof line, &fl, err, sizeof err);
            CHECK(ok, "show %d %d: %s", sh, ex, err);
            if (!ok) continue;
            CHECK(!strstr(line, "SECRET") && !strstr(line, "pw.txt"), "shell %d expanded %d: no secret in %s", sh, ex, line);
            CHECK((fl & MGR_SC_HIDDEN) && (fl & MGR_SC_USB) && !!(fl & MGR_SC_EXPANDED) == ex, "flags %x", fl);
            CHECK(!strstr(line, "7-3") && !strstr(line, "-usbdev"), "no bus ID of a past start: %s", line);
            int m = sh == MGR_SH_CMD ? mgr_split_args(line, back, 600) : ps_split(line, back, 600);
            if (sh == MGR_SH_CMD) {
                CHECK(fl & MGR_SC_PERCENT, "cmd: the %% is reported");
                CHECK(!(fl & MGR_SC_META), "cmd: every & is inside quotes: %s", line);
            } else CHECK(line[0] == '&' && !(fl & MGR_SC_PS51), "PowerShell: %s", line);
            if (!ex) {
                CHECK(m == na, "%d args back of %d: %s", m, na, line);
                for (int i = 0; i < m && i < na; i++) {
                    char want[MGR_PATH];
                    mgr_secret_hide(args[i], want, sizeof want);
                    CHECK(!strcmp(back[i], want), "shell %d arg %d [%s] back as [%s]", sh, i, want, back[i]);
                }
                CHECK(m > 2 && !strcmp(back[1], "-config") && !strcmp(back[2], cfg), "-config and the file");
            } else {
                size_t n2 = strlen(cfgt);
                char *b2 = (char *)malloc(n2 + 1);
                memcpy(b2, cfgt, n2);
                int cnt = 0;
                char **o = cfg_parse(cfg, b2, n2, &cnt, err, sizeof err);
                free(b2);
                CHECK(o && m == 1 + cnt + na - 3, "expanded: %d args, want 1 + %d + %d", m, cnt, na - 3);
                for (int i = 0; o && i < cnt && i + 1 < m; i++) {
                    char want[MGR_PATH];
                    mgr_secret_hide(o[i], want, sizeof want);
                    CHECK(!strcmp(back[1 + i], want), "expanded arg %d [%s] back as [%s]", i, want, back[1 + i]);
                }
                int ctl = 0;
                for (int i = 0; i + 1 < m; i++) if (!strcmp(back[i], "-control") && !strcmp(back[i + 1], "5555,token=" MGR_HIDDEN)) ctl = 1;
                CHECK(ctl, "expanded: -control 5555,token=<hidden>: %s", line);
                for (int i = 0; i < m; i++) CHECK(strcmp(back[i], "-config"), "expanded: no -config");
                if (o) { for (int i = 0; i < cnt; i++) free(o[i]); free(o); }
            }
        }
    {   /* PowerShell: a typographic quote is doubled, an empty argument reported */
        const char *a2[] = { "x.exe", "it\xE2\x80\x99s", "", "-a.b", "--" };
        unsigned fl = 0;
        CHECK(mgr_shell_line(MGR_SH_PS, a2, 5, line, sizeof line, &fl) && !strcmp(line, "& x.exe 'it\xE2\x80\x99\xE2\x80\x99s' '' '-a.b' '--'") && (fl & MGR_SC_PS51), "PowerShell quoting: %s", line);
        const char *a3[] = { "x.exe", "a\"b" };
        fl = 0;
        CHECK(mgr_shell_line(MGR_SH_CMD, a3, 2, line, sizeof line, &fl) && !strcmp(line, "x.exe \"a\\\"b\""), "cmd: an inner quote: %s", line);
        const char *a4[] = { "x.exe", "a\" & b" };
        fl = 0;
        CHECK(mgr_shell_line(MGR_SH_CMD, a4, 2, line, sizeof line, &fl) && (fl & MGR_SC_META), "cmd: & after an inner quote is reported: %s", line);
        fl = 0;
        CHECK(!mgr_shell_line(MGR_SH_CMD, a4, 2, line, 6, &fl), "small buffer");
    }
    {   /* refusals: what the manager would not start */
        MgrVm bad = vm;
        unsigned fl;
        snprintf(bad.extra, sizeof bad.extra, "-config other.cfg");
        CHECK(!mgr_show_cmdline(&bad, fname, exe, cfg, cfgt, strlen(cfgt), 0, 0, line, sizeof line, &fl, err, sizeof err) && strstr(err, "-config"), "extra -config refused: %s", err);
        CHECK(!mgr_show_cmdline(&vm, fname, exe, cfg, "bogus-key = 1\n", 14, 0, 1, line, sizeof line, &fl, err, sizeof err) && strstr(err, "vm.cfg"), "a bad vm.cfg: %s", err);
        CHECK(!mgr_show_cmdline(&vm, fname, exe, cfg, cfgt, strlen(cfgt), 0, 0, line, 40, &fl, err, sizeof err), "too long");
    }
    char notes[2000];
    mgr_show_notes(MGR_SC_HIDDEN | MGR_SC_EXPANDED | MGR_SC_PERCENT, notes, sizeof notes);
    CHECK(strstr(notes, MGR_HIDDEN) && strstr(notes, "-config") && strstr(notes, "%%") && strstr(notes, "\r\n"), "notes: %s", notes);
    cfg_win_paths = was;
}

/* Detach disk... (src/manager_disk.h, 0.6): the control port's `disk` answer, from the VM's process */
/* manager_mem.h: mem-max in Settings, and the running VM's `memory` answer */
static void mem_tests(void)
{
    MgrMem m;
    CHECK(mgr_mem_parse("memory start=1024 now=1536 asked=2048 max=4096 step=2 driver=running", &m) && m.start == 1024 && m.now == 1536 &&
          m.asked == 2048 && m.max == 4096 && m.step == 2 && m.driver && !m.why[0], "memory: read");
    CHECK(mgr_mem_parse("memory start=64 now=64 asked=64 max=64 step=0 driver=none fixed: no\x1b max", &m) && !m.driver && !strcmp(m.why, "no? max"), "memory: fixed, with why");
    CHECK(mgr_mem_parse("memory start=64 now=64 asked=64 max=128 step=2 driver=running note: the host", &m) && !m.why[0], "a note is no refusal");
    static const char *const junk[] = { "", "memory", "memory start=", "memory start=1", "memory start=x now=1 asked=1 max=1 step=1 driver=none",
        "memory start=1 now=1 asked=1 max=1 step=1 driver=maybe", "memory start=1 now=1 asked=1 max=1 step=1", "memory start=2 now=1 asked=2 max=4 step=1 driver=none",
        "memory start=1 now=5 asked=1 max=4 step=1 driver=none", "memory start=1 now=1 asked=5 max=4 step=1 driver=none", "memory start=0 now=0 asked=0 max=0 step=0 driver=none",
        "memory start=1234567890 now=1 asked=1 max=1 step=1 driver=none", "memory start=1 now=1 asked=1 max=1 step=1 driver=none fixed: ", "memory: 3 MB" };
    for (size_t i = 0; i < sizeof junk / sizeof junk[0]; i++) CHECK(!mgr_mem_parse(junk[i], &m), "memory: junk %d refused", (int)i);
    char lng[700] = "memory start=1 now=1 asked=1 max=1 step=1 driver=none fixed: ";
    size_t l = strlen(lng);
    memset(lng + l, 'w', 600); lng[l + 600] = 0;
    CHECK(mgr_mem_parse(lng, &m) && strlen(m.why) == sizeof m.why - 1, "a long reason is cut");
    static MgrVm v;
    char why[300];
    memset(&v, 0, sizeof v);
    v.ram_mb = 1024;
    CHECK(mgr_mem_max_set(&v, "", why, sizeof why) && !v.nother, "no maximum: no line");
    static const char *const bad[] = { "1024", "1151", "x", "4096x", " 4096", "-1", "16777217", "99999999999" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!mgr_mem_max_set(&v, bad[i], why, sizeof why) && strstr(why, "1152 MB") && !v.nother, "maximum %s refused", bad[i]);
    CHECK(mgr_mem_max_set(&v, "4096", why, sizeof why) && !strcmp(mgr_other_get(&v, "mem-max"), "4096") && !mgr_other_get(&v, "mem-now"), "a maximum");
    mgr_other_set(&v, "mem-now", "2048");
    CHECK(mgr_mem_max_set(&v, "3072", why, sizeof why) && !strcmp(mgr_other_get(&v, "mem-now"), "2048"), "the size now is kept");
    CHECK(mgr_mem_max_set(&v, "1536", why, sizeof why) && !strcmp(mgr_other_get(&v, "mem-now"), "1536"), "and brought under a smaller maximum");
    v.ram_mb = 2048;
    CHECK(mgr_mem_max_set(&v, "4096", why, sizeof why) && !mgr_other_get(&v, "mem-now"), "below the memory it starts with: dropped");
    mgr_other_set(&v, "mem-now", "3000");
    CHECK(mgr_mem_max_set(&v, "", why, sizeof why) && !v.nother, "no maximum again: both lines go");
}

static void disk_tests(void)
{
    MgdDisk d[MGD_MAX];
    int n = mgd_parse("ahci 0 win.img (hd); 1 (empty) (CD); 3 data.img; 5 scratch \x1b[2J.raw", d, MGD_MAX);
    CHECK(n == 2 && d[0].port == 3 && !strcmp(d[0].name, "data.img") && d[1].port == 5 && !strcmp(d[1].name, "scratch ?[2J.raw"),
          "the extra disks, control characters made '?': %d", n);
    CHECK(mgd_parse("ahci none", d, MGD_MAX) == 0 && mgd_parse("ahci (no AHCI controller)", d, MGD_MAX) == 0, "none");
    CHECK(mgd_parse("cdrom x", d, MGD_MAX) == 0 && mgd_parse("ahci 9 x.img; 3; 4 ; x y", d, MGD_MAX) == 0, "malformed entries skipped");
    char big[600] = "ahci 2 ";
    memset(big + 7, 'a', 500); big[507] = 0;
    CHECK(mgd_parse(big, d, MGD_MAX) == 1 && strlen(d[0].name) == MGD_NAME - 1, "a long name is cut");
    CHECK(mgd_parse("ahci 2 a.img; 3 b.img; 4 c.img", d, 2) == 2, "at most max");
    /* Size... on a running VM: `disk list`'s answer */
    MgdGrow g[MGD_GROW_MAX];
    n = mgd_grow_parse("hd nvme 131072 grow my disk.img\nwhy hd not for one that grows\nvirtio1 virtio 64 grow D\x1b.raw\n"
                       "ahci2 ahci 100 fixed sata.img\nwhy ahci2 a SATA\x07 disk\nwhy nobody x\nlater new line\n", g, MGD_GROW_MAX);
    CHECK(n == 3 && !strcmp(g[0].id, "hd") && g[0].mb == 131072 && g[0].grow && !strcmp(g[0].name, "my disk.img") && !g[0].why[0] &&
          !strcmp(g[1].name, "D?.raw") && !g[2].grow && !strcmp(g[2].why, "a SATA? disk"), "disk list: three disks, one fixed: %d", n);
    CHECK(mgd_grow_find(g, n, "C:\\VMs\\W\\My Disk.IMG") == 0 && mgd_grow_find(g, n, "sata.img") == 2 && mgd_grow_find(g, n, "x/sata.im") == -1 &&
          mgd_grow_find(g, n, "") == -1, "found by the image's file name");
    CHECK(mgd_grow_parse("hd nvme 1 grow a.img\nahci1 ahci 1 fixed A.img\n", g, MGD_GROW_MAX) == 2 && mgd_grow_find(g, 2, "a.img") == -2, "two of one name: neither");
    static const char *const junk[] = { "", "\n\n", "hd", "hd ", "hd nvme", "hd nvme ", "hd nvme 12", "hd nvme 12 grow", "hd nvme 12 grow ", "hd nvme x grow a", "hd nvme 1234567890 grow a",
        "HD nvme 1 grow a", "hd;poweroff nvme 1 grow a", "abcdefghijklmno nvme 1 grow a", "hd nvme 1 maybe a", "why ", "why hd", "why hd ", "ahci (no AHCI controller)",
        "hd nvme 1\n grow a", "hd nvme 1 grow \nx" };
    for (size_t i = 0; i < sizeof junk / sizeof junk[0]; i++) CHECK(mgd_grow_parse(junk[i], g, MGD_GROW_MAX) == 0, "junk %d: no disk", (int)i);
    char many[4000] = "";
    for (int i = 0; i < 40; i++) strcat(many, "ahci1 ahci 1 grow a\n");
    CHECK(mgd_grow_parse(many, g, MGD_GROW_MAX) == MGD_GROW_MAX, "at most %d", MGD_GROW_MAX);
    char lng[1200] = "hd nvme 5 fixed ";
    memset(lng + 16, 'n', 500); strcpy(lng + 516, "\nwhy hd "); memset(lng + 524, 'w', 600); lng[1124] = 0;
    CHECK(mgd_grow_parse(lng, g, MGD_GROW_MAX) == 1 && strlen(g[0].name) == sizeof g[0].name - 1 && strlen(g[0].why) == sizeof g[0].why - 1, "long texts cut");
}

/* manager_cpu.h: `cpu`'s answer, from a VM that may say anything */
static void cpu_tests(void)
{
    MgdCpu c;
    CHECK(mgd_cpu_parse("count 2\nasked 3\nmax 4\nadding 0\nchange yes\nlimit 25\nlimit-cpus 1.00\nrefused 1\nhost-cpus 16\nlater x\n", &c) && c.count == 2 && c.asked == 3 &&
          c.refused && c.host == 16 && c.max == 4 && c.change && c.limit == 25, "cpu: an answer");
    CHECK(mgd_cpu_parse("count 1\nasked 1\nmax 1\nchange no fixed\x1b[1m\nlimit off", &c) && !c.change && !strcmp(c.why, "fixed?[1m") && !c.limit, "cpu: fixed, why");
    static const char *const junk[] = { "", "\n", "count 2", "count 0\nasked 1\nmax 1\nchange yes\nlimit off\n", "count 65\nasked 1\nmax 1\nchange yes\nlimit off\n",
        "count 1x\nasked 1\nmax 1\nchange yes\nlimit off\n", "count 1\nasked 1\nmax 1\nchange yes\nlimit 101\n", "count 1\nasked 1\nmax 1\nchange maybe\nlimit off\n",
        "count 1\nasked 99999999999999\nmax 1\nchange yes\nlimit off\n" };
    for (size_t i = 0; i < sizeof junk / sizeof junk[0]; i++) CHECK(!mgd_cpu_parse(junk[i], &c), "cpu junk %d", (int)i);
    char lng[900] = "count 1\nasked 1\nmax 1\nlimit off\nchange no ";
    size_t at = strlen(lng);
    memset(lng + at, 'w', 700); lng[at + 700] = 0;
    CHECK(mgd_cpu_parse(lng, &c) && strlen(c.why) == sizeof c.why - 1, "cpu: a long reason cut");
}

/* manager_engine.h: the engine settings' vm.cfg round trip, the greying
 * from engine_caps(), the elevation decision, the log hints, the disk plan
 * and the VHD conversion */
static int conv_wr(void *ctx, uint64_t off, const void *buf, uint32_t n)
{
    uint8_t *m = (uint8_t *)ctx;
    if (off + n > (16u << 20)) return 0;
    memcpy(m + off, buf, n);
    return 1;
}
static int conv_rd(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    memcpy(buf, (const uint8_t *)ctx + off, n);
    return 1;
}
static void conv_prog(void *ctx, uint64_t done, uint64_t total) { (void)total; *(uint64_t *)ctx = done; }
static void engine_tests(void)
{
    MgrVm a, b;
    char out[CFG_MAX_FILE], err[300];
    MgrEngineSel s;
    EngineCfg c;
    /* defaults: no line is the native engine, no GPU, Secure Boot on, the vTPM by the guest OS */
    CHECK(parse_text("os = windows11\nhda = disk.vdi\n", &a, err, sizeof err), "parse: %s", err);
    mgr_engine_sel(&a, &s);
    CHECK(s.engine == ENGINE_NATIVE && s.gpu == GPU_NONE && s.secure_boot && s.tpm, "defaults (Windows): native, none, Secure Boot and vTPM on");
    CHECK(parse_text("os = linux\n", &a, err, sizeof err), "parse: %s", err);
    mgr_engine_sel(&a, &s);
    CHECK(!s.tpm && mgr_vm_guest_os(&a) == GUEST_OS_LINUX, "Linux: the vTPM off by default");
    CHECK(parse_text("os = other\n", &a, err, sizeof err) && mgr_vm_guest_os(&a) == GUEST_OS_WINDOWS, "os other: Windows, as vslop.exe");
    CHECK(parse_text("os = windows11\nguest-os = linux\n", &a, err, sizeof err) && mgr_vm_guest_os(&a) == GUEST_OS_LINUX, "guest-os wins over os");
    /* the round trip of every engine key, through vslop's own parser too */
    CHECK(parse_text("os = windows11\nhda = disk.vdi\nengine = hcs\ngpu = partition\nsecure-boot = off\ntpm = none\nguest-state = other.vmgs\n",
                     &a, err, sizeof err), "parse engine keys: %s", err);
    mgr_engine_sel(&a, &s);
    CHECK(s.engine == ENGINE_HCS && s.gpu == GPU_PARTITION && !s.secure_boot && !s.tpm, "engine keys read");
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(out, "\nengine = hcs\n") && strstr(out, "\ngpu = partition\n") &&
          strstr(out, "\nsecure-boot = off\n") && strstr(out, "\ntpm = none\n") && strstr(out, "\nguest-state = other.vmgs\n"), "engine keys written:\n%s", out);
    CHECK(parse_text(out, &b, err, sizeof err) && !memcmp(&a, &b, sizeof a), "engine keys round trip");
    {
        size_t n = strlen(out);
        char *buf = (char *)malloc(n + 1);
        memcpy(buf, out, n + 1);
        int cnt = 0, seen = 0;
        char **v = cfg_parse("/vm/vm.cfg", buf, n, &cnt, err, sizeof err);
        CHECK(v != NULL, "vslop's parser takes the engine keys: %s", err);
        for (int i = 0; v && i < cnt; i++) {
            if (i + 1 < cnt && ((!strcmp(v[i], "-engine") && !strcmp(v[i + 1], "hcs")) || (!strcmp(v[i], "-gpu") && !strcmp(v[i + 1], "partition")) ||
                                (!strcmp(v[i], "-secure-boot") && !strcmp(v[i + 1], "off")) || (!strcmp(v[i], "-tpm") && !strcmp(v[i + 1], "none")) ||
                                (!strcmp(v[i], "-guest-state") && !strcmp(v[i + 1], "/vm/other.vmgs")))) seen++;
            free(v[i]);
        }
        free(v);
        CHECK(seen == 5, "vslop reads all five as options: %d", seen);
        free(buf);
    }
    /* apply: HCS, then back to native */
    CHECK(parse_text("os = windows11\nhda = disk.vdi\n", &a, err, sizeof err), "parse: %s", err);
    s.engine = ENGINE_HCS; s.gpu = GPU_PARTITION; s.secure_boot = 1; s.tpm = 1;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err), "apply HCS: %s", err);
    CHECK(mgr_vm_write(&a, out, sizeof out, err, sizeof err) && strstr(out, "\nengine = hcs\n") && strstr(out, "\ngpu = partition\n") &&
          !strstr(out, "secure-boot") && !strstr(out, "tpm"), "HCS on Windows: defaults not written:\n%s", out);
    CHECK(mgr_run_elevated(&a, 0, 1) && !mgr_run_elevated(&a, 1, 0), "a GPU partition starts elevated, unless the manager is already");
    s.secure_boot = 0; s.tpm = 0;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && mgr_vm_write(&a, out, sizeof out, err, sizeof err) &&
          strstr(out, "\nsecure-boot = off\n") && strstr(out, "\ntpm = none\n"), "HCS: Secure Boot and vTPM off written:\n%s", out);
    s.tpm = 1;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && !a.tpm[0], "vTPM on again for Windows: no line");
    s.engine = ENGINE_NATIVE; s.gpu = GPU_NONE;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && mgr_vm_write(&a, out, sizeof out, err, sizeof err) &&
          !strstr(out, "engine") && !strstr(out, "gpu ="), "native: no engine or gpu line:\n%s", out);
    CHECK(!mgr_run_elevated(&a, 0, 1) && !mgr_run_elevated(&a, 0, 0), "the native engine never starts elevated");
    s.gpu = GPU_PARTITION;
    CHECK(!mgr_engine_apply(&a, &s, err, sizeof err) && strstr(err, "-engine hcs"), "a GPU partition without HCS refused: %s", err);
    /* an engine switch never deletes, overwrites or converts either engine's TPM state: the files stay as they were */
    {
        char tdir[300];
        const char *tmp = getenv("TMPDIR");
        snprintf(tdir, sizeof tdir, "%s/vslop-fve-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        if (mkdtemp(tdir)) {
            static const char *const st[] = { "disk.vdi.tpm", "disk.vmgs", "disk.vmrs", "disk.vmgs.vsenc" };
            char pth[4][400];
            for (int i = 0; i < 4; i++) {
                snprintf(pth[i], sizeof pth[i], "%s/%s", tdir, st[i]);
                int fd = open(pth[i], O_WRONLY | O_CREAT | O_TRUNC, 0600);
                FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
                if (f) { fprintf(f, "state %d", i); fclose(f); }
            }
            MgrVm t;
            CHECK(parse_text("os = windows11\nhda = disk.vdi\n", &t, err, sizeof err), "parse: %s", err);
            for (int r = 0; r < 4; r++) {
                MgrEngineSel x = { r & 1 ? ENGINE_NATIVE : ENGINE_HCS, GPU_NONE, 1, 1 };
                CHECK(mgr_engine_apply(&t, &x, err, sizeof err) && mgr_vm_write(&t, out, sizeof out, err, sizeof err), "switch %d: %s", r, err);
            }
            for (int i = 0; i < 4; i++) {
                char b[32] = "", want[32];
                FILE *f = fopen(pth[i], "rb");
                size_t k = f ? fread(b, 1, sizeof b - 1, f) : 0;
                if (f) fclose(f);
                b[k] = 0;
                snprintf(want, sizeof want, "state %d", i);
                CHECK(!strcmp(b, want), "%s kept as it was over four engine switches: \"%s\"", st[i], b);
                remove(pth[i]);
            }
            rmdir(tdir);
        }
    }
    /* Linux: the vTPM opt-in is "tpm = on", off is no line; a TPM file kept */
    CHECK(parse_text("os = linux\nhda = disk.img\n", &a, err, sizeof err), "parse: %s", err);
    s.engine = ENGINE_HCS; s.gpu = GPU_NONE; s.secure_boot = 1; s.tpm = 1;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && !strcmp(a.tpm, "on"), "Linux vTPM on: tpm = on (%s)", a.tpm);
    CHECK(!mgr_run_elevated(&a, 0, 1), "HCS without a GPU partition, in Hyper-V Administrators: not elevated");
    CHECK(mgr_run_elevated(&a, 0, 0) && !mgr_run_elevated(&a, 1, 0), "HCS, not in the group: elevated, unless the manager is already");
    {
        char t[1024];
        mgr_hvadmin_text(0, t, sizeof t);
        CHECK(strstr(t, MGR_HVADMINS_CMD) && strstr(t, "sign out") && strstr(t, "all Hyper-V VMs") && strstr(t, "never changes groups"),
              "the explanation: %s", t);
        mgr_hvadmin_text(1, t, sizeof t);
        CHECK(strstr(t, "already in") && strstr(t, "Sign out") && !strstr(t, "net localgroup"), "pending: %s", t);
    }
    s.tpm = 0;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && !strcmp(a.tpm, "none"), "Linux vTPM off after on: none (%s)", a.tpm);
    CHECK(parse_text("os = linux\nhda = disk.img\n", &a, err, sizeof err) && mgr_engine_apply(&a, &s, err, sizeof err) && !a.tpm[0],
          "Linux vTPM off by default: no line");
    CHECK(parse_text("os = windows11\ntpm = tpm.state\n", &a, err, sizeof err), "parse: %s", err);
    s.tpm = 1;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && !strcmp(a.tpm, "tpm.state"), "a TPM file name kept (on for HCS)");
    /* one VM for both engines: what HCS cannot run is kept in vm.cfg for the native engine, not refused */
    CHECK(parse_text("os = windows11\nshare = home=C:\\x\n", &a, err, sizeof err), "parse: %s", err);
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && a.nshare == 1, "shares kept: %s", err);
    CHECK(!mgr_engine_conflicts(&a, &(EngineCfg){ ENGINE_HCS, GPU_NONE, GUEST_OS_WINDOWS }, err, sizeof err) &&
          strstr(err, "Shared folders: shared folders are vslop's own device"), "shares named: %s", err);
    CHECK(parse_text("os = windows11\naudio\ngpu3d = on\n", &a, err, sizeof err) && mgr_engine_apply(&a, &s, err, sizeof err) &&
          mgr_other_get(&a, "audio") && !strcmp(mgr_other_get(&a, "gpu3d"), "on"), "audio and 3D kept: %s", err);
    s.engine = ENGINE_NATIVE;
    CHECK(mgr_engine_apply(&a, &s, err, sizeof err) && mgr_other_get(&a, "audio") && !strcmp(mgr_other_get(&a, "gpu3d"), "on") &&
          !mgr_other_get(&a, "engine"), "back to native: audio and 3D as they were: %s", err);
    s.engine = ENGINE_HCS;
    CHECK(parse_text("os = windows11\nusb-device = 0781:5581\n", &a, err, sizeof err) && mgr_engine_apply(&a, &s, err, sizeof err) && a.nusb == 1,
          "USB devices kept: %s", err);
    /* greying: from engine_caps() */
    MgrEngineUi u;
    c.engine = ENGINE_NATIVE; c.gpu = GPU_NONE; c.guest_os = GUEST_OS_WINDOWS;
    mgr_engine_ui(&c, &u);
    CHECK(!u.on[MUI_GPU] && u.why[MUI_GPU] && strstr(u.why[MUI_GPU], "-engine hcs"), "native: GPU greyed, why");
    CHECK(u.on[MUI_NATIVE_DEVICES] && !u.why[MUI_NATIVE_DEVICES], "native: its own devices on");
    CHECK(u.on[MUI_SNAPSHOTS] && u.on[MUI_SAVESTATE] && u.on[MUI_RESET] && u.on[MUI_TPM_FILE] && !u.on[MUI_SECURE_BOOT] && u.why[MUI_SECURE_BOOT],
          "native: snapshots, save state, reset, TPM file on; HCS Secure Boot greyed");
    c.engine = ENGINE_HCS;
    mgr_engine_ui(&c, &u);
    EngineCaps ec;
    engine_caps(&c, &ec);
    CHECK(u.on[MUI_GPU] && u.on[MUI_SECURE_BOOT] && !u.on[MUI_TPM_FILE] && u.why[MUI_TPM_FILE], "HCS: GPU and Secure Boot on, TPM file greyed");
    CHECK(!u.on[MUI_SNAPSHOTS] && u.why[MUI_SNAPSHOTS] == ec.why[ECAP_SNAPSHOT] && !u.on[MUI_SAVESTATE] && u.why[MUI_SAVESTATE] == ec.why[ECAP_SAVESTATE] &&
          !u.on[MUI_RESET] && u.why[MUI_RESET] == ec.why[ECAP_RESET] && !u.on[MUI_RECORD], "HCS: snapshots, save state and reset greyed with engine_caps()'s reasons");
    CHECK(!u.on[MUI_NATIVE_DEVICES] && strstr(u.why[MUI_NATIVE_DEVICES], "GPU partition") && strstr(u.why[MUI_NATIVE_DEVICES], "kept in vm.cfg"),
          "HCS: vslop's own devices (3D, shares, USB) greyed, kept in vm.cfg");
    CHECK(u.on[MUI_AUDIO] && !u.why[MUI_AUDIO], "HCS, a Windows guest: sound offered");
    c.guest_os = GUEST_OS_LINUX;
    mgr_engine_ui(&c, &u);
    CHECK(!u.on[MUI_AUDIO] && u.why[MUI_AUDIO] && strstr(u.why[MUI_AUDIO], "Linux"), "HCS, a Linux guest: sound greyed, why");
    c.guest_os = GUEST_OS_WINDOWS;
    mgr_engine_ui(&c, &u);
    CHECK(u.on[MUI_NET] && u.why[MUI_NET] && strstr(u.why[MUI_NET], "Default Switch (NAT; without it, vslop's own") && strstr(u.why[MUI_NET], "Port forwarding") &&
          strstr(u.why[MUI_NET], "restricted") && strstr(u.why[MUI_NET], "gets NO network"),
          "HCS: the network is the Default Switch, said");
    CHECK(u.on[MUI_VIEW] && !u.why[MUI_VIEW] && !u.on[MUI_SHOT] && strstr(u.why[MUI_SHOT], "Machine > Screenshot") &&
          !u.on[MUI_DISK_HOTPLUG] && u.why[MUI_DISK_HOTPLUG] == ec.why[ECAP_DISK_HOTPLUG] &&
          !u.on[MUI_DISK_GROW] && u.why[MUI_DISK_GROW] == ec.why[ECAP_DISK_GROW] &&
          !u.on[MUI_CPU_LIMIT] && u.why[MUI_CPU_LIMIT] && !u.on[MUI_CPU_COUNT] && u.why[MUI_CPU_COUNT] &&
          !u.on[MUI_MEMORY] && u.why[MUI_MEMORY] == ec.why[ECAP_MEMORY],
          "HCS: View on (its own window to the front), Screenshot and Attach disk greyed with why");
    c.engine = ENGINE_NATIVE;
    mgr_engine_ui(&c, &u);
    CHECK(u.on[MUI_VIEW] && u.on[MUI_SHOT] && u.on[MUI_DISK_HOTPLUG] && u.on[MUI_DISK_GROW] && u.on[MUI_CPU_LIMIT] && u.on[MUI_CPU_COUNT] && u.on[MUI_MEMORY], "native: View, Screenshot, Attach disk on");
    c.engine = ENGINE_HCS;
    {
        MgrVm hv;
        uint8_t rnd[3] = { 0xab, 0x01, 0xff };
        CHECK(parse_text("engine = hcs\nhda = disk.vhd\nnet = user\n", &hv, err, sizeof err), "parse: %s", err);
        CHECK(mgr_hcs_mac_ensure(&hv, rnd) && !strcmp(mgr_other_get(&hv, "hcs-mac"), "00:15:5d:ab:01:ff") && !mgr_hcs_mac_ensure(&hv, rnd),
              "HCS: a MAC made once");
        CHECK(mgr_vm_write(&hv, out, sizeof out, err, sizeof err) && strstr(out, "\nhcs-mac = 00:15:5d:ab:01:ff\n"), "and written:\n%s", out);
        CHECK(parse_text(out, &hv, err, sizeof err) && !mgr_hcs_mac_ensure(&hv, rnd), "and read back: %s", err);
        CHECK(parse_text("engine = hcs\nhda = disk.vhd\nnet = user,mac=52:54:00:00:00:01\n", &hv, err, sizeof err) && !mgr_hcs_mac_ensure(&hv, rnd),
              "HCS: the card's own MAC kept");
        CHECK(parse_text("engine = hcs\nhda = disk.vhd\n", &hv, err, sizeof err) && !mgr_hcs_mac_ensure(&hv, rnd), "HCS, no card: no MAC");
        CHECK(parse_text("hda = disk.vhd\nnet = user\n", &hv, err, sizeof err) && !mgr_hcs_mac_ensure(&hv, rnd), "native: no MAC");
    }
    c.gpu = GPU_PARTITION;
    mgr_engine_ui(&c, &u);
    CHECK(!u.on[MUI_SAVESTATE] && strstr(u.why[MUI_SAVESTATE], "GPU partition"), "HCS with a GPU partition: its own reason (%s)", u.why[MUI_SAVESTATE]);
    CHECK(mgr_engine_limits(&c, out, sizeof out) && strstr(out, "snapshots: ") && strstr(out, "reset: ") && !strstr(out, "gpu-partition"),
          "the limits listed: %s", out);
    c.engine = ENGINE_NATIVE; c.gpu = GPU_NONE;
    CHECK(mgr_engine_limits(&c, out, sizeof out) && strstr(out, "gpu-partition: ") && !strstr(out, "snapshots"), "native limits: %s", out);
    CHECK(!mgr_engine_limits(&c, out, 8), "limits: too small refused");
    /* the hints in vslop.exe's log */
    CHECK(mgr_hcs_hint("vslop: -engine hcs: Windows lets only administrators and members of the \"Hyper-V Administrators\" group use its\n"
                       "Host Compute Service. Add yourself once, from an elevated prompt, then sign out and in again:\n"
                       "    net localgroup \"Hyper-V Administrators\" %USERNAME% /add\n") == MGR_HINT_HVADMINS, "hint: the group");
    CHECK(mgr_hcs_hint("vslop: -engine hcs: the VM's window needs the VM worker's TLS certificate, and this computer has none.\n"
                       "Add it once (elevated): vslop -hcs-cert create") == MGR_HINT_CERT, "hint: the certificate");
    CHECK(mgr_hcs_hint("vslop: the guest wrote \"Hyper-V Administrators\" net localgroup") == MGR_HINT_NONE && mgr_hcs_hint(NULL) == MGR_HINT_NONE &&
          mgr_hcs_hint("") == MGR_HINT_NONE, "hint: nothing else");
    /* the disk plan */
    char src[MGR_PATH], vhd[MGR_PATH];
    CHECK(parse_text("hda = disk.vdi\n", &a, err, sizeof err), "parse: %s", err);
    CHECK(mgr_hcs_disk(&a, "/vms/w", src, sizeof src, vhd, sizeof vhd, err, sizeof err) == HCS_DISK_CONVERT &&
          !strcmp(src, "/vms/w/disk.vdi") && !strcmp(vhd, "/vms/w/disk.vhd"), "plan: convert %s -> %s (%s)", src, vhd, err);
    CHECK(parse_text("hda = /d/w.vhdx\n", &a, err, sizeof err) && mgr_hcs_disk(&a, "/vms/w", src, sizeof src, vhd, sizeof vhd, err, sizeof err) == HCS_DISK_USE &&
          !strcmp(vhd, "/d/w.vhdx"), "plan: a VHDX as it is");
    CHECK(parse_text("hda = x.vbox\n", &a, err, sizeof err) && !mgr_hcs_disk(&a, "/vms/w", src, sizeof src, vhd, sizeof vhd, err, sizeof err) &&
          strstr(err, "VirtualBox"), "plan: .vbox refused: %s", err);
    CHECK(parse_text("m = 512\n", &a, err, sizeof err) && !mgr_hcs_disk(&a, "/vms/w", src, sizeof src, vhd, sizeof vhd, err, sizeof err), "plan: no disk");
    /* the conversion: a 5 MB raw image with data in its first and last block */
    {
        uint32_t sz = 5u << 20;
        uint8_t *img = (uint8_t *)calloc(1, sz), *mem = (uint8_t *)calloc(1, 16u << 20);
        for (uint32_t i = 0; i < 4096; i++) { img[i] = (uint8_t)(i * 7 + 1); img[sz - 4096 + i] = (uint8_t)(i ^ 0x5A); }
        ImgSrc is = { conv_rd, img, sz };
        uint8_t id[16] = { 1, 2, 3 };
        uint64_t stored = 0, done = 0;
        CHECK(mgr_hcs_convert(&is, conv_wr, mem, conv_prog, &done, NULL, id, 1, &stored, err, sizeof err), "convert: %s", err);
        CHECK(!memcmp(mem, "conectix", 8) && stored == 2 && done == sz, "converted: a VHD footer, 2 of 3 blocks stored (%llu), progress to the end (%llu)",
              (unsigned long long)stored, (unsigned long long)done);
        volatile int cancel = 1;
        CHECK(!mgr_hcs_convert(&is, conv_wr, mem, NULL, NULL, &cancel, id, 1, NULL, err, sizeof err) && strstr(err, "cancelled"), "cancel: %s", err);
        ImgSrc tiny = { conv_rd, img, 1000 };
        CHECK(!mgr_hcs_convert(&tiny, conv_wr, mem, NULL, NULL, NULL, id, 1, NULL, err, sizeof err), "an image too small refused: %s", err);
        free(img); free(mem);
    }
}

/* ------------------------------------------- BitLocker before an engine switch */
typedef struct { uint8_t *p; size_t n; } MemDisk;
static int md_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    MemDisk *m = (MemDisk *)ctx;
    if (off > m->n || m->n - off < n) return 0;
    memcpy(buf, m->p + off, n);
    return 1;
}
static int md_write(void *ctx, uint64_t off, const void *buf, uint32_t n)
{
    MemDisk *m = (MemDisk *)ctx;
    if (off > m->n || m->n - off < n) return 0;
    memcpy(m->p + off, buf, n);
    return 1;
}
static int md_flush(void *ctx) { (void)ctx; return 1; }
static int md_resize(void *ctx, uint64_t size)
{
    MemDisk *m = (MemDisk *)ctx;
    uint8_t *q = realloc(m->p, (size_t)size);
    if (!q) return 0;
    if (size > m->n) memset(q + m->n, 0, (size_t)size - m->n);
    m->p = q; m->n = (size_t)size;
    return 1;
}
static int md_random(void *p, size_t n) { for (size_t i = 0; i < n; i++) ((uint8_t *)p)[i] = (uint8_t)(i * 37 + 11); return 1; }
static int md_fve(MemDisk *m, char *why, size_t n)
{
    ImgSrc src = { md_read, m, m->n };
    return mgr_fve_image(&src, why, n);
}
static void md_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void md_le64(uint8_t *p, uint64_t v) { md_le32(p, (uint32_t)v); md_le32(p + 4, (uint32_t)(v >> 32)); }
static void md_mbr(uint8_t *d, int slot, uint8_t type, uint32_t lba, uint32_t count)
{
    uint8_t *e = d + 446 + 16 * slot;
    e[0] = 0; e[4] = type;
    md_le32(e + 8, lba); md_le32(e + 12, count);
    d[510] = 0x55; d[511] = 0xAA;
}
static void md_gpt(uint8_t *d, uint32_t ss, uint32_t num, uint32_t esz, uint64_t first)
{
    md_mbr(d, 0, 0xEE, 1, 0xFFFFFFFFu);
    memcpy(d + ss, "EFI PART", 8);
    md_le64(d + ss + 72, 2);
    md_le32(d + ss + 80, num); md_le32(d + ss + 84, esz);
    uint8_t *e = d + 2 * ss;
    memset(e, 0xA2, 16);                      /* a type GUID (basic data) */
    md_le64(e + 32, first); md_le64(e + 40, first + 100);
}
static void fve_tests(void)
{
    const size_t SZ = 4u << 20;
    MemDisk m = { calloc(1, SZ), SZ };
    char why[400];
    if (!m.p) { CHECK(0, "memory"); return; }
    CHECK(md_fve(&m, why, sizeof why) == FVE_NONE, "an empty disk: nothing");
    memcpy(m.p + 3, "-FVE-FS-", 8); m.p[510] = 0x55; m.p[511] = 0xAA;
    CHECK(md_fve(&m, why, sizeof why) == FVE_FOUND, "a BitLocker volume without a table");
    memcpy(m.p + 3, "NTFS    ", 8);
    CHECK(md_fve(&m, why, sizeof why) == FVE_NONE, "an NTFS volume without a table");
    memset(m.p, 0, SZ);
    md_mbr(m.p, 0, 0x07, 2048, 4096);
    memcpy(m.p + 2048 * 512 + 3, "NTFS    ", 8);
    CHECK(md_fve(&m, why, sizeof why) == FVE_NONE, "MBR, NTFS: no BitLocker");
    md_mbr(m.p, 1, 0x07, 6144, 100);
    memcpy(m.p + 6144 * 512 + 3, "-FVE-FS-", 8);
    CHECK(md_fve(&m, why, sizeof why) == FVE_FOUND, "MBR, the second partition uses BitLocker");
    md_mbr(m.p, 2, 0x07, 0x7FFFFFF0u, 10);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN && strstr(why, "past the disk's end"), "MBR: a partition past the end: %s", why);
    md_mbr(m.p, 2, 0, 0, 0);
    m.p[446] = 0x33;
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN && strstr(why, "broken"), "MBR: a bad status byte: %s", why);
    /* an extended partition: a logical one with BitLocker; a chain going back */
    memset(m.p, 0, SZ);
    md_mbr(m.p, 0, 0x0F, 2048, 6000);
    uint8_t *ebr = m.p + 2048 * 512;
    md_mbr(ebr, 0, 0x07, 63, 100);
    md_mbr(ebr, 1, 0x05, 1000, 100);
    md_mbr(m.p + 3048 * 512, 0, 0x07, 63, 100);
    memcpy(m.p + (3048 + 63) * 512 + 3, "-FVE-FS-", 8);
    CHECK(md_fve(&m, why, sizeof why) == FVE_FOUND, "a logical partition uses BitLocker: %s", why);
    md_mbr(m.p + 3048 * 512, 1, 0x05, 500, 100);   /* back to 2548 < 3048 */
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN && strstr(why, "goes back"), "an EBR chain going back: %s", why);
    /* GPT, 512 and 4096-byte sectors; hostile headers */
    memset(m.p, 0, SZ);
    md_gpt(m.p, 512, 128, 128, 4000);
    CHECK(md_fve(&m, why, sizeof why) == FVE_NONE, "GPT: no BitLocker: %s", why);
    memcpy(m.p + 4000 * 512 + 3, "-FVE-FS-", 8);
    CHECK(md_fve(&m, why, sizeof why) == FVE_FOUND, "GPT: BitLocker");
    md_le32(m.p + 512 + 80, 100000);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN, "GPT: too many entries");
    md_le32(m.p + 512 + 80, 128); md_le32(m.p + 512 + 84, 100);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN, "GPT: a bad entry size");
    md_le32(m.p + 512 + 84, 128); md_le64(m.p + 512 + 72, (uint64_t)1 << 60);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN, "GPT: entries past the end");
    md_le64(m.p + 512 + 72, 2); md_le64(m.p + 1024 + 40, (uint64_t)-1);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN && strstr(why, "outside"), "GPT: an entry outside the disk: %s", why);
    memset(m.p + 512, 0, 512);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN && strstr(why, "there is none"), "a protective MBR without a GPT: %s", why);
    memset(m.p, 0, SZ);
    md_gpt(m.p, 4096, 128, 128, 200);
    memcpy(m.p + 200 * 4096 + 3, "-FVE-FS-", 8);
    CHECK(md_fve(&m, why, sizeof why) == FVE_FOUND, "GPT with 4 KB sectors: BitLocker: %s", why);
    /* a disk shorter than its first read, and a differencing VDI: not checked */
    MemDisk tiny = { m.p, 4 };
    CHECK(md_fve(&tiny, why, sizeof why) == FVE_UNKNOWN, "a 4-byte file");
    memset(m.p, 0, 512);
    md_le32(m.p + 0x40, 0xBEDA107Fu); md_le32(m.p + 0x44, 0x00010001u); md_le32(m.p + 0x4C, 4);
    CHECK(md_fve(&m, why, sizeof why) == FVE_UNKNOWN, "a differencing VDI: %s", why);
    free(m.p);
    /* a VHDX: empty, then a GPT with BitLocker written into it */
    uint8_t *vx = NULL;
    size_t vn = 0;
    char e[200];
    CHECK(vhdx_build(8u << 20, 0, md_random, &vx, &vn, e, sizeof e), "vhdx_build: %s", e);
    MemDisk v = { vx, vn };
    CHECK(md_fve(&v, why, sizeof why) == FVE_NONE, "an empty VHDX: %s", why);
    VhdxIo io = { md_read, md_write, md_flush, md_resize, md_random, v.n, &v };
    Vhdx *h = vhdx_open(&io, 1, 0, e, sizeof e);
    CHECK(h != NULL, "VHDX open: %s", e);
    if (h) {
        uint8_t d[3 * 512] = { 0 }, vol[512] = { 0 };
        md_gpt(d, 512, 4, 128, 4096);
        memcpy(vol + 3, "-FVE-FS-", 8);
        CHECK(vhdx_write(h, 0, d, sizeof d) && vhdx_write(h, 4096 * 512, vol, sizeof vol) && vhdx_close(h), "VHDX written");
        CHECK(md_fve(&v, why, sizeof why) == FVE_FOUND, "a VHDX with BitLocker: %s", why);
    }
    free(v.p);
    char t[2000];
    mgr_fve_text(1, "disk.vdi", NULL, "vslop (WHP)", "Hyper-V (HCS)", t, sizeof t);
    CHECK(strstr(t, "uses BitLocker") && strstr(t, "recovery key") && strstr(t, "manage-bde -protectors -get C:") &&
          strstr(t, "Windows Hello") && strstr(t, "No: stay on vslop (WHP)") && strstr(t, "never share a TPM") &&
          strstr(t, "may have none at all") && strstr(t, "at every start") && !strstr(t, "Each engine has"), "the dialog: %s", t);
    mgr_fve_text(0, "disk.vdi", "a differencing VDI", "Hyper-V (HCS)", "vslop (WHP)", t, sizeof t);
    CHECK(strstr(t, "could not be checked (a differencing VDI)") && !strstr(t, "has a Windows volume") && strstr(t, "may have none"),
          "not checked: %s", t);
}

int main(void)
{
    fve_tests();
    disk_tests();
    cpu_tests();
    mem_tests();
    usbipd_tests();
    usb_tests();
    capt_tests();
    format2_tests();
    net_tests();
    service_tests();
    vm_cfg_tests();
    name_tests();
    quote_tests();
    path_tests();
    relpath_tests();
    bundled_tests();
    vbox_tests();
    labels_tests();
    cmdline_tests();
    engine_tests();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
