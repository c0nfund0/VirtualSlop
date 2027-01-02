/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Unit test of src/core/vslop_config.c (-config FILE): good files to the argv
 * they must give, malformed and hostile ones to the error they must give,
 * relative paths under POSIX and Windows rules, and cfg_expand_argv() on real
 * files whose names hold spaces and non-ASCII characters. Built for Linux
 * with ASan + UBSan by tests/test_config.sh, and with MinGW to run under
 * Wine (or Windows).
 *
 *   test_config DIR     DIR: a scratch folder for the file tests
 */
#include "core/vslop_config.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Parse text as a config at path; return the options joined by '|', or
 * "ERR " + the message. */
static const char *run(const char *path, const char *text)
{
    static char out[CFG_MAX_FILE * 2];
    size_t n = strlen(text);
    char *buf = (char *)malloc(n + 1);
    memcpy(buf, text, n);
    char err[300];
    int cnt = 0;
    char **v = cfg_parse(path, buf, n, &cnt, err, sizeof err);
    free(buf);
    if (!v) { snprintf(out, sizeof out, "ERR %s", err); return out; }
    out[0] = 0;
    size_t o = 0;
    for (int i = 0; i < cnt; i++) {
        o += (size_t)snprintf(out + o, sizeof out - o, "%s%s", i ? "|" : "", v[i]);
        free(v[i]);
    }
    CHECK(v[cnt] == NULL, "argv not NULL-terminated");
    free(v);
    return out;
}
#define EXPECT(path, text, want) do { const char *got_ = run(path, text); \
    CHECK(!strcmp(got_, want), "config %s\n  got  [%s]\n  want [%s]", #text, got_, want); } while (0)
#define EXPECT_ERR(text, part) do { const char *got_ = run("vm.cfg", text); \
    CHECK(!strncmp(got_, "ERR ", 4) && strstr(got_, part), "config %s\n  got  [%s]\n  want an error with [%s]", #text, got_, part); } while (0)

static void good_files(void)
{
    cfg_win_paths = 0;
    EXPECT("/vms/w/vm.cfg",
           "# Windows 11\n"
           "name = Win 11\nos = windows11\n"
           "m = 8192\n  smp=2  \n\tbios = /fw/OVMF.fd\nbios-vars = nvram/win11.vars\nbios-vars-from = /fw/OVMF_VARS.ms.fd\n"
           "hda = win11.img\ncdrom = /iso/Win11 23H2 #1.iso\n"
           "usb\n-nested\n--ahci\nnet = user\ntpm = state/win11.tpm\n"
           "kbd = fi\ncontrol = 5555,token=abcdefgh12\n",
           "-m|8192|-smp|2|-bios|/fw/OVMF.fd|-bios-vars|/vms/w/nvram/win11.vars|-bios-vars-from|/fw/OVMF_VARS.ms.fd|-hda|/vms/w/win11.img|-cdrom|/iso/Win11 23H2 #1.iso|"
           "-usb|-nested|-ahci|-net|user|-tpm|/vms/w/state/win11.tpm|-kbd|fi|-control|5555,token=abcdefgh12");
    /* "key value" without '=', CRLF, BOM, quoted value keeps spaces, upper-case key */
    EXPECT("vm.cfg", "\xEF\xBB\xBFM 512\r\nappend = \" console=ttyS0 \"\r\nUSB\r\n",
           "-m|512|-append| console=ttyS0 |-usb");
    /* no folder in the config's name: paths stay as they are */
    EXPECT("vm.cfg", "hda = disk.img\n", "-hda|disk.img");
    /* -guest-tools: a switch for vslop's own disc; an older file's path is "on", and never reaches vslop */
    EXPECT("/vms/w/vm.cfg", "guest-tools = on\n", "-guest-tools");
    EXPECT("/vms/w/vm.cfg", "guest-tools\n", "-guest-tools");
    EXPECT("/vms/w/vm.cfg", "guest-tools = off\nm = 64\n", "-m|64");
    EXPECT("/vms/w/vm.cfg", "guest-tools = tools/vslop-tools.iso\n", "-guest-tools");
    EXPECT("./vm.cfg", "hda = disk.img\n", "-hda|./disk.img");
    /* a path that would read as an option: never passed bare */
    EXPECT("vm.cfg", "guest-tools = -m\nhda = -x.img\n", "-guest-tools|-hda|./-x.img");
    EXPECT("vm.cfg", "share = t=-d\n", "-share|t=./-d");
    /* switches with on/off */
    EXPECT("vm.cfg", "usb = on\nnoapic = yes\nide = 0\n", "-usb|-noapic");
    /* on/off switches (nested: off by default, agent: on): = off is "-key off" */
    EXPECT("vm.cfg", "nested = off\nagent = no\n", "-nested|off|-agent|off");
    EXPECT("vm.cfg", "x2apic = off\nx2apic\ngpu3d = on\n", "-x2apic|off|-x2apic|-gpu3d");
    EXPECT("vm.cfg", "nested\nagent = on\nnested = 1\n", "-nested|-agent|-nested");
    /* hyperv: a value (on, off, a list; vslop checks the names); alone it is on */
    EXPECT("vm.cfg", "hyperv = relaxed,vpindex,time\nhyperv\nhyperv = off\n", "-hyperv|relaxed,vpindex,time|-hyperv|on|-hyperv|off");
    /* tpm = none: the word, not a file in the config's folder */
    EXPECT("/v/vm.cfg", "tpm = none\n", "-tpm|none");
    EXPECT("/v/vm.cfg", "tpm = none.tpm\n", "-tpm|/v/none.tpm");
    /* bundled:NAME: the firmware next to vslop, a word (options.c resolves it) */
    EXPECT("/v/vm.cfg", "bios = bundled:OVMF_CODE.fd\nbios-vars-from = bundled:OVMF_VARS.fd\n", "-bios|bundled:OVMF_CODE.fd|-bios-vars-from|bundled:OVMF_VARS.fd");
    EXPECT("/v/vm.cfg", "bios = bundled.fd\nbios-vars = bundled:x.fd\n", "-bios|/v/bundled.fd|-bios-vars|/v/bundled:x.fd");
    /* share: the folder part is a path */
    EXPECT("/v/vm.cfg", "share = home=shared,ro\nshare = t=/abs\n", "-share|home=/v/shared,ro|-share|t=/abs");
    EXPECT("/v/vm.cfg", "share = h=sh,a,reserve=64,ro\n", "-share|h=/v/sh,a,reserve=64,ro");
    /* audio: a switch with an optional sink; wav:FILE is a path */
    EXPECT("/v/vm.cfg", "audio\n", "-audio");
    /* sandbox: gone (always on); an old file's line is ignored (a note on stderr), never an error */
    EXPECT("/v/vm.cfg", "sandbox = off\nm = 64\n", "-m|64");
    EXPECT("/v/vm.cfg", "sandbox = on\n", "");
    EXPECT("/v/vm.cfg", "sandbox = maybe\nsandbox\n", "");
    EXPECT("/v/vm.cfg", "audio = on\n", "-audio");
    EXPECT("/v/vm.cfg", "audio = off\n", "");
    EXPECT("/v/vm.cfg", "audio = none\n", "-audio|none");
    EXPECT("/v/vm.cfg", "audio = wav:out.wav\n", "-audio|wav:/v/out.wav");
    /* a file vslop writes (and empties) stays inside the VM's folder (security rules 1 and 4) */
    EXPECT("/v/vm.cfg", "audio = wav:sub/o.wav\n", "-audio|wav:/v/sub/o.wav");
    EXPECT_ERR("audio = wav:/abs/o.wav\n", "inside the VM's folder");
    EXPECT_ERR("audio = wav:../o.wav\n", "inside the VM's folder");
    EXPECT_ERR("audio = wav:a/../../o.wav\n", "inside the VM's folder");
    EXPECT_ERR("audio = wav:a\\..\\..\\o.wav\n", "inside the VM's folder");
    EXPECT_ERR("audio = wav:C:\\o.wav\n", "inside the VM's folder");
    EXPECT_ERR("audio = wav:\\\\srv\\s\\o.wav\n", "inside the VM's folder");
    /* net: capture=FILE relative to the VM's folder; the rest as written (0.4) */
    EXPECT("/v/vm.cfg", "net = user,restrict=isolated,capture=n.pcap,capture-max=5\n", "-net|user,restrict=isolated,capture=/v/n.pcap,capture-max=5");
    EXPECT("/v/vm.cfg", "net = user,capture=c/n.pcap\nnet = user,restrict=hostonly\n", "-net|user,capture=/v/c/n.pcap|-nic|user,restrict=hostonly");
    EXPECT("/v/vm.cfg", "net = user,capture=a.pcap,model=virtio,capture=b.pcap\n", "-net|user,capture=/v/a.pcap,model=virtio,capture=/v/b.pcap");
    EXPECT("vm.cfg", "net = user,capture=-x.pcap\n", "-net|user,capture=./-x.pcap");
    /* ... and like wav:, only inside the VM's folder (SEC-014); every capture= of the line checked */
    EXPECT_ERR("net = user,capture=/abs/n.pcap\n", "inside the VM's folder");
    EXPECT_ERR("net = user,capture=../n.pcap\n", "inside the VM's folder");
    EXPECT_ERR("net = user,capture=ok.pcap,capture=/etc/x\n", "inside the VM's folder");
    EXPECT_ERR("net = user\nnet = user,capture=C:\\x.pcap\n", "inside the VM's folder");
    /* dns-hosts=FILE and dns-log=FILE: the same rule; dns-log alone and the other DNS parts as written */
    EXPECT("/v/vm.cfg", "net = user,dns-hosts=hosts.txt,dns=sinkhole:10.1.2.3,redirect=10.1.2.3:80-8080\n",
           "-net|user,dns-hosts=/v/hosts.txt,dns=sinkhole:10.1.2.3,redirect=10.1.2.3:80-8080");
    EXPECT("/v/vm.cfg", "net = user,dns-log,dns-hosts=d/h\n", "-net|user,dns-log,dns-hosts=/v/d/h");
    EXPECT_ERR("net = user,dns-hosts=/etc/hosts\n", "dns-hosts=FILE: FILE must be inside the VM's folder");
    EXPECT_ERR("net = user,dns-hosts=../hosts\n", "inside the VM's folder");
    EXPECT_ERR("net = user,dns-hosts=ok,dns-hosts=C:\\Windows\\System32\\drivers\\etc\\hosts\n", "inside the VM's folder");
    EXPECT("/v/vm.cfg", "share = h=sh,uid=1000,ro,gid=100\n", "-share|h=/v/sh,uid=1000,ro,gid=100");
    /* UTF-8 values pass unchanged */
    EXPECT("/v/vm.cfg", "hda = J\xC3\xA4rjestelm\xC3\xA4 \xF0\x9F\x92\xBE.img\n", "-hda|/v/J\xC3\xA4rjestelm\xC3\xA4 \xF0\x9F\x92\xBE.img");
    /* empty, comments only, a final line without '\n' */
    EXPECT("vm.cfg", "", "");
    EXPECT("vm.cfg", "# only\n\n   \n#x = y\n", "");
    EXPECT("vm.cfg", "smp = 4", "-smp|4");
    /* every key the table has is accepted */
    for (size_t i = 0; i < sizeof cfg_opts / sizeof cfg_opts[0]; i++) {
        char t[64];
        snprintf(t, sizeof t, "%s%s\n", cfg_opts[i].key, (cfg_opts[i].kind == CFG_FLAG || cfg_opts[i].kind == CFG_ONOFF) ? "" : cfg_opts[i].kind == CFG_SHARE ? " = a=b" : cfg_opts[i].kind == CFG_FORMAT ? " = 2" : " = x");
        const char *got = run("vm.cfg", t);
        CHECK(strncmp(got, "ERR", 3), "key %s refused: %s", cfg_opts[i].key, got);
    }

    /* Windows path rules */
    cfg_win_paths = 1;
    EXPECT("C:\\Users\\me\\vslop VMs\\W 11\\vm.cfg",
           "hda = win11.img\nbios = C:\\vslop\\OVMF.fd\ncdrom = \\\\server\\iso\\w.iso\ntpm = sub\\w.tpm\nfda = d:/f.img\nkernel = /x\n",
           "-hda|C:\\Users\\me\\vslop VMs\\W 11\\win11.img|-bios|C:\\vslop\\OVMF.fd|-cdrom|\\\\server\\iso\\w.iso|"
           "-tpm|C:\\Users\\me\\vslop VMs\\W 11\\sub\\w.tpm|-fda|d:/f.img|-kernel|/x");
    EXPECT("D:vm.cfg", "hda = a.img\n", "-hda|D:a.img");
    EXPECT("D:/vms/vm.cfg", "hda = a.img\n", "-hda|D:/vms/a.img");
    cfg_win_paths = 0;
    EXPECT("C:\\vms\\vm.cfg", "hda = a.img\n", "-hda|a.img");   /* no '\\' folders on POSIX */
}

/* Format 2 (docs/VM_FORMAT.md): format, note/icon, disk lines, net lines */
static void format2_files(void)
{
    cfg_win_paths = 0;
    EXPECT("/vms/a/vm.cfg",
           "format = 2\nname = A\nuuid = 01234567-89ab-cdef-0123-456789abcdef\nicon = linux\nnote = first line\nnote = second, with = and #\n"
           "disk = a.vdi,bus=virtio\ndisk = file=/iso/x.iso,media=cdrom\ndisk = bus=ahci,ro,file=b,ro.img\n"
           "drive = c d.img,ro,bus=ide\ndisk = e.img,bus=ahci,odd\n"
           "net = user,model=virtio\nnet = user,host\nnic = user\nsnapdir = snaps\n",
           "-uuid|01234567-89ab-cdef-0123-456789abcdef|"
           "-drive|bus=virtio,file=/vms/a/a.vdi|-drive|media=cdrom,file=/iso/x.iso|-drive|bus=ahci,ro,file=/vms/a/b,ro.img|"
           "-drive|bus=ide,ro,file=/vms/a/c d.img|-drive|file=/vms/a/e.img,bus=ahci,odd|"
           "-net|user,model=virtio|-nic|user,host|-nic|user|-snapdir|/vms/a/snaps");
    /* format 1 files (no format line) and format = 1 read as before */
    EXPECT("vm.cfg", "format = 1\nhda = x.img\nnet = user\n", "-hda|x.img|-net|user");
    EXPECT("vm.cfg", "net = none\n", "-net|none");
    /* Windows paths: relative to the folder with its backslash; drive letters stay */
    cfg_win_paths = 1;
    EXPECT("C:\\VMs\\W\\vm.cfg", "disk = w.vdi,bus=ahci\ndisk = D:\\iso\\w,1.iso,media=cdrom\n",
           "-drive|bus=ahci,file=C:\\VMs\\W\\w.vdi|-drive|media=cdrom,file=D:\\iso\\w,1.iso");
    cfg_win_paths = 0;
    EXPECT_ERR("format = 3\n", "newer vslop");
    EXPECT_ERR("format = 0\n", "format");
    EXPECT_ERR("format = two\n", "format");
    EXPECT_ERR("format\n", "format");
    EXPECT_ERR("disk = bus=ahci\n", "no file");
    EXPECT_ERR("disk = ,ro\n", "no file");
    EXPECT_ERR("disk\n", "needs a value");
    EXPECT_ERR("net = user\nnet = none\n", "after a network card");
}

static void bad_files(void)
{
    cfg_win_paths = 0;
    EXPECT_ERR("m = 1\nfoo = 2\n", "line 2: unknown option 'foo'");
    EXPECT_ERR("config = other.cfg\n", "line 1: a config file cannot load another one");
    EXPECT_ERR("-config other.cfg\n", "cannot load another one");
    EXPECT_ERR("create = x.img\n", "unknown option 'create'");
    EXPECT_ERR("keys = abc\n", "unknown option 'keys'");
    EXPECT_ERR("hda =\n", "line 1: 'hda =' needs a value");
    EXPECT_ERR("hda\n", "'hda' needs a value");
    EXPECT_ERR("hda = \"\"\n", "needs a value");
    EXPECT_ERR("hda = \"x.img\n", "unmatched");
    EXPECT_ERR("hda = \"\n", "unmatched");
    EXPECT_ERR("usb = maybe\n", "'usb' is a switch");
    EXPECT_ERR("share = nodir\n", "share: expected TAG=DIR");
    EXPECT_ERR("share = =x\n", "share: expected");
    EXPECT_ERR("share = t=\n", "share: expected");
    EXPECT_ERR("= 5\n", "expected an option name");
    EXPECT_ERR("m$ = 5\n", "expected an option name");
    EXPECT_ERR("-\n", "expected an option name");
    EXPECT_ERR("abcdefghijabcdefghijabcdefghijabc = 1\n", "expected an option name");
    EXPECT_ERR("m = 1\n\nhda = a\x01" "b\n", "line 3: control character");
    EXPECT_ERR("hda = a\x7f\n", "control character");
    EXPECT_ERR("hda = \xC3\n", "not valid UTF-8");
    EXPECT_ERR("hda = \xC0\xAF.img\n", "not valid UTF-8");          /* overlong '/' */
    EXPECT_ERR("hda = \xED\xA0\x80\n", "not valid UTF-8");          /* surrogate */
    EXPECT_ERR("hda = \xF4\x90\x80\x80\n", "not valid UTF-8");      /* above U+10FFFF */
    EXPECT_ERR("hda = \xFF\n", "not valid UTF-8");
    /* a NUL inside the file: control character */
    {
        char b[] = "m = 1\nhda = a\0b\n";
        char err[200]; int cnt;
        char **v = cfg_parse("vm.cfg", b, sizeof b - 1, &cnt, err, sizeof err);
        CHECK(!v && strstr(err, "line 2: control character"), "NUL: %s", v ? "accepted" : err);
    }
    /* limits */
    {
        static char big[CFG_MAX_FILE + 64];
        memset(big, '#', sizeof big - 1); big[sizeof big - 1] = 0;
        for (size_t i = 100; i < sizeof big - 1; i += 100) big[i] = '\n';
        EXPECT_ERR(big, "larger than 64 KB");
        char line[CFG_MAX_LINE + 20];
        memset(line, 'a', sizeof line - 1); line[sizeof line - 1] = 0;
        memcpy(line, "hda = ", 6);
        EXPECT_ERR(line, "line 1: longer than 4096 bytes");
        line[CFG_MAX_LINE] = 0;                       /* exactly the limit: fine */
        const char *g = run("vm.cfg", line);
        CHECK(!strncmp(g, "-hda|aaa", 8), "line at the limit refused: %.60s", g);
        /* the limit through cfg_resolve()'s folder-joining branch too (the
         * allocation there is dirlen + n + 1: n at its maximum must pass
         * the bound check, a longer line must never reach it) */
        g = run("sub/vm.cfg", line);
        CHECK(!strncmp(g, "-hda|sub/aaa", 12), "line at the limit refused with a folder: %.60s", g);
        char *many = (char *)malloc(CFG_MAX_ITEMS * 4 + 10);
        many[0] = 0;
        for (int i = 0; i <= CFG_MAX_ITEMS; i++) strcat(many, "usb\n");
        EXPECT_ERR(many, "more than 256 options");
        many[CFG_MAX_ITEMS * 4] = 0;
        g = run("vm.cfg", many);
        CHECK(strncmp(g, "ERR", 3), "256 options refused");
        free(many);
    }
}

#ifdef _WIN32
#include <windows.h>
#define SEP "\\"
static int mkdir_u8(const char *p) { wchar_t w[600]; MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 600); return CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS; }
#else
#include <sys/stat.h>
#include <errno.h>
#define SEP "/"
static int mkdir_u8(const char *p) { return !mkdir(p, 0755) || errno == EEXIST; }
#endif

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL, "cannot write %s", path);
    if (f) { fputs(text, f); fclose(f); }
}

/* cfg_expand_argv on a file at dir/sub/vm.cfg */
static void file_tests(const char *dir, const char *sub)
{
    char folder[600], cfg[700], err[400];
    snprintf(folder, sizeof folder, "%s" SEP "%s", dir, sub);
    snprintf(cfg, sizeof cfg, "%s" SEP "vm.cfg", folder);
    if (!mkdir_u8(folder)) { CHECK(0, "mkdir %s", folder); return; }
    write_file(cfg, "m = 2048\nhda = my disk.img\nusb\n");
    char *av[] = { "vslop", "-m", "64", "-config", cfg, "-m", "4096", "-net", "user", NULL };
    int ac = 9;
    char **v = av;
    int ok = cfg_expand_argv(&ac, &v, err, sizeof err);
    CHECK(ok, "expand %s: %s", cfg, err);
    if (ok) {
        char want[2000], got[2000] = "";
        snprintf(want, sizeof want, "vslop -m 64 -m 2048 -hda %s" SEP "my disk.img -usb -m 4096 -net user", folder);
        for (int i = 0; i < ac; i++) { strcat(got, i ? " " : ""); strcat(got, v[i]); }
        CHECK(!strcmp(got, want), "expanded\n  got  [%s]\n  want [%s]", got, want);
        CHECK(v[ac] == NULL, "expanded argv not NULL-terminated");
    }
    /* errors name the file and the line */
    write_file(cfg, "m = 1\n\nbogus\n");
    char *av2[] = { "vslop", "-config", cfg, NULL };
    ac = 3; v = av2;
    CHECK(!cfg_expand_argv(&ac, &v, err, sizeof err) && strstr(err, cfg) && strstr(err, "line 3: unknown option 'bogus'"), "error: %s", err);
    /* too big */
    {
        FILE *f = fopen(cfg, "wb");
        if (f) { for (int i = 0; i < CFG_MAX_FILE + 1; i++) fputc('#', f); fclose(f); }
        ac = 3; v = av2;
        CHECK(!cfg_expand_argv(&ac, &v, err, sizeof err) && strstr(err, "larger than 64 KB"), "big file: %s", err);
    }
}

static void argv_tests(const char *dir)
{
    char err[400];
    char *a1[] = { "vslop", "-fda", "x.img", NULL };
    int ac = 3; char **v = a1;
    CHECK(cfg_expand_argv(&ac, &v, err, sizeof err) && v == a1 && ac == 3, "no -config: unchanged");
    char *a2[] = { "vslop", "-config", NULL };
    ac = 2; v = a2;
    CHECK(!cfg_expand_argv(&ac, &v, err, sizeof err) && strstr(err, "needs a file"), "missing file name: %s", err);
    char *a3[] = { "vslop", "-config", "a", "--config", "b", NULL };
    ac = 5; v = a3;
    CHECK(!cfg_expand_argv(&ac, &v, err, sizeof err) && strstr(err, "only one"), "two configs: %s", err);
    char missing[700];
    snprintf(missing, sizeof missing, "%s" SEP "no such.cfg", dir);
    char *a4[] = { "vslop", "-config", missing, NULL };
    ac = 3; v = a4;
    CHECK(!cfg_expand_argv(&ac, &v, err, sizeof err) && strstr(err, "cannot open"), "missing file: %s", err);
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: test_config SCRATCH_DIR\n"); return 2; }
    good_files();
    format2_files();
    bad_files();
    cfg_win_paths =
#ifdef _WIN32
        1;
#else
        0;
#endif
    argv_tests(argv[1]);
    file_tests(argv[1], "plain");
    file_tests(argv[1], "with space");
#ifdef _WIN32
    /* a non-ASCII folder name needs the UTF-8 process code page (vslop.exe's
     * manifest); Wine 6 ignores that, so only where it is in effect */
    if (GetACP() == CP_UTF8) file_tests(argv[1], "J\xC3\xA4rjestelm\xC3\xA4");
    else printf("note: process code page %u, not UTF-8: non-ASCII file names not tested\n", GetACP());
#else
    file_tests(argv[1], "J\xC3\xA4rjestelm\xC3\xA4 \xF0\x9F\x92\xBE");
#endif
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
