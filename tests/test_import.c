/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_import.c - vslop-manager's "Import command line" (src/manager_import.h)
 * against vslop's real option table (tests/test_import_chk.c links it):
 *  - the cmd.exe-style splitter: quoting, backslashes, ^ escapes and line
 *    continuations, .bat files (cd, set, %~dp0, start), redirections,
 *    unicode, limits, random input (with ASan/UBSan) and random argument
 *    vectors quoted the Windows way and split back;
 *  - every option in the table: a command line -> vm.cfg -> what the
 *    manager runs (vm.cfg read back by vslop's -config reader, plus the
 *    extra options) gives the same options, order aside; one-run options
 *    are left out;
 *  - the owner's own command (tools/vslop_mgr.py folders images:/disks:),
 *    bad options and conflicts, relative paths, defaults that changed;
 *  - the disk plans: in place, moved (same drive only), copied; TPM state
 *    and UEFI variables follow the disk.
 */
#include "manager_import.h"

int chk_run(int argc, const char *const *words, char *out, size_t outn);   /* test_import_chk.c */
int chk_names(const char **names, int *run, int max);

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static ImpCmd cmd;
static ImpCheck chk;
static ImpResult res;
static char chk_out[1 << 16];

static const char *fake_env(void *ctx, const char *name)
{
    (void)ctx;
    if (!strcmp(name, "USERPROFILE")) return "C:\\Users\\me";
    if (!strcmp(name, "ISO")) return "D:\\iso";
    return NULL;
}
static int msgs_have(const ImpMsgs *l, int sev, const char *text)
{
    for (int i = 0; i < l->n; i++) if ((sev < 0 || l->m[i].sev == sev) && strstr(l->m[i].text, text)) return 1;
    return 0;
}
static void msgs_dump(const ImpMsgs *l)
{
    static char t[1 << 16];
    imp_msgs_text(l, "\n", t, sizeof t);
    printf("%s", t);
}

/* ------------------------------------------------------------ splitting */
static int split(const char *text, const char *batdir)
{
    return imp_split(text, batdir, fake_env, NULL, &cmd);
}
static int args_are(const char *const *want, int n)
{
    if (cmd.argc != n) return 0;
    for (int i = 0; i < n; i++) if (strcmp(cmd.argv[i], want[i])) return 0;
    return 1;
}
#define ARGS(...) args_are((const char *const[]){ __VA_ARGS__ }, (int)(sizeof (const char *const[]){ __VA_ARGS__ } / sizeof(const char *)))

static void split_tests(void)
{
    cfg_win_paths = 1;
    CHECK(split("vslop.exe -bios images:OVMF_CODE_4M.fd -hda disks:win11.img -m 4096", "") && !strcmp(cmd.prog, "vslop.exe") &&
          ARGS("-bios", "images:OVMF_CODE_4M.fd", "-hda", "disks:win11.img", "-m", "4096"), "plain");
    CHECK(split("\"C:\\Program Files\\vslop\\vslop.exe\" -hda \"D:\\my disks\\a b.img\" -m 4096", "") &&
          !strcmp(cmd.prog, "C:\\Program Files\\vslop\\vslop.exe") && ARGS("-hda", "D:\\my disks\\a b.img", "-m", "4096"), "quoted program and path");
    CHECK(split("build\\vslop -hda x.img", "") && ARGS("-hda", "x.img"), "build\\vslop");
    CHECK(split("build/vslop -hda x.img", "") && ARGS("-hda", "x.img"), "build/vslop");
    CHECK(split("  VSLOP.EXE   -m\t64  ", "") && ARGS("-m", "64"), "case, tabs, spaces");
    CHECK(split("-hda x.img -m 1", "") && !cmd.prog[0] && ARGS("-hda", "x.img", "-m", "1"), "options alone");
    /* the C runtime's rules: 2n backslashes + quote, "" inside quotes */
    CHECK(split("vslop -share \"x=C:\\dir\\\\\" -m 1", "") && ARGS("-share", "x=C:\\dir\\", "-m", "1"), "backslash before a closing quote: %s|%s", cmd.argv[0], cmd.argv[1]);
    CHECK(split("vslop -append \"a \\\"b\\\" c\"", "") && ARGS("-append", "a \"b\" c"), "escaped quotes");
    CHECK(split("vslop -append \"a\"\"b\"", "") && ARGS("-append", "a\"b"), "\"\" inside quotes");
    CHECK(split("vslop -hda C:\\a\\b\\c.img", "") && ARGS("-hda", "C:\\a\\b\\c.img"), "backslashes elsewhere are literal");
    /* cmd.exe: ^ escapes, & | < > end the command */
    CHECK(split("vslop -append a^&b -m 1", "") && ARGS("-append", "a&b", "-m", "1"), "^& is a plain &");
    CHECK(split("vslop -append \"a^&b\"", "") && ARGS("-append", "a^&b"), "^ inside quotes stays");
    CHECK(split("vslop -m 1 > log.txt 2>&1", "") && ARGS("-m", "1") && msgs_have(&cmd.msgs, IMP_NOTE, "> log.txt"), "redirection cut");
    CHECK(split("vslop -m 1 2>err.txt", "") && ARGS("-m", "1"), "2> loses its digit");
    CHECK(split("vslop -m 1 && echo done", "") && ARGS("-m", "1"), "&& cut");
    CHECK(split("vslop -m 1 | more", "") && ARGS("-m", "1"), "| cut");
    /* continuations: cmd ^, PowerShell `, sh \ */
    CHECK(split("vslop.exe -bios OVMF.fd ^\r\n  -hda win.img ^\r\n  -m 4096\r\n", "") && ARGS("-bios", "OVMF.fd", "-hda", "win.img", "-m", "4096"), "^ continuation");
    CHECK(split("vslop.exe -bios OVMF.fd `\n  -m 4096", "") && ARGS("-bios", "OVMF.fd", "-m", "4096"), "` continuation");
    CHECK(split("build/vslop -bios OVMF.fd \\\n  -m 4096", "") && ARGS("-bios", "OVMF.fd", "-m", "4096"), "\\ continuation");
    CHECK(split("vslop -share x=C:\\\n", "") && ARGS("-share", "x=C:\\"), "a path's last \\ is no continuation");
    /* a .bat file: @echo off, rem, cd /d %~dp0, set VSLOP_DEBUG, start, pause */
    CHECK(split("@echo off\r\nrem my VM\r\n:: comment\r\nsetlocal\r\ncd /d %~dp0\r\nset VSLOP_DEBUG=stat,net\r\n"
                "\"%~dp0vslop.exe\" -bios .\\OVMF.fd -hda disk.img -m %%RAM%% > console.txt\r\npause\r\n", "D:\\vms\\w11") &&
          ARGS("-bios", ".\\OVMF.fd", "-hda", "disk.img", "-m", "%RAM%") && !strcmp(cmd.cwd, "D:\\vms\\w11\\") &&
          !strcmp(cmd.debug, "stat,net") && !strcmp(cmd.prog, "D:\\vms\\w11\\vslop.exe"), ".bat: cwd %s, debug %s, prog %s", cmd.cwd, cmd.debug, cmd.prog);
    CHECK(split("cd \"D:\\vslop-bench\\stable\"\nvslop.exe -m 1", "") && !strcmp(cmd.cwd, "D:\\vslop-bench\\stable"), "cd: %s", cmd.cwd);
    CHECK(split("pushd subdir\nvslop.exe -m 1", "C:\\b") && !strcmp(cmd.cwd, "C:\\b\\subdir"), "pushd relative: %s", cmd.cwd);
    CHECK(split("start \"\" /b /d D:\\x vslop.exe -m 1", "") && ARGS("-m", "1") && !strcmp(cmd.cwd, "D:\\x"), "start /d: %s", cmd.cwd);
    CHECK(split("start \"my vm\" /min \"C:\\v\\vslop.exe\" -m 2", "") && ARGS("-m", "2"), "start title /min");
    CHECK(split("set ISO=E:\\images\nvslop -cdrom %ISO%\\x.iso", "") && ARGS("-cdrom", "E:\\images\\x.iso"), "set then %%ISO%%: %s", cmd.argv[1]);
    CHECK(split("vslop -cdrom %ISO%\\x.iso -hda %USERPROFILE%\\d.img", "") && ARGS("-cdrom", "D:\\iso\\x.iso", "-hda", "C:\\Users\\me\\d.img"), "environment");
    CHECK(split("vslop -hda %NOPE%\\d.img", "") && msgs_have(&cmd.msgs, IMP_ERROR, "%NOPE%"), "unknown variable");
    CHECK(split("vslop -append 100%", "") && ARGS("-append", "100%"), "a lone %%");
    CHECK(split("\"%~dp0vslop.exe\" -m 1", "") && msgs_have(&cmd.msgs, IMP_ERROR, "%~dp0"), "%%~dp0 in pasted text");
    CHECK(split("python3 tools/vslop_mgrctl.py deploy build/vslop.exe w11 -- -hda disks:win11.img -m 1", "") && ARGS("-hda", "disks:win11.img", "-m", "1"), "after --");
    CHECK(split("vslop -m 1\nvslop -m 2", "") && ARGS("-m", "1") && msgs_have(&cmd.msgs, IMP_WARN, "another vslop command"), "two commands");
    /* a pasted command that the copy wrapped (owner, 2026-12-19): one command */
    CHECK(split("vslop.exe -bios C:\\fw\\OVMF.fd -m 4096\n-smp 4 -usb", "") && ARGS("-bios", "C:\\fw\\OVMF.fd", "-m", "4096", "-smp", "4", "-usb") &&
          msgs_have(&cmd.msgs, IMP_NOTE, "line breaks"), "wrapped before an option");
    CHECK(split("vslop.exe -hda D:\\vslop-bench\\dis\nks\\win11.img -m 4096", "") && ARGS("-hda", "D:\\vslop-bench\\disks\\win11.img", "-m", "4096"),
          "wrapped inside a word");
    CHECK(split("vslop.exe -m 4096 \r\n-smp 2\r\n", "") && ARGS("-m", "4096", "-smp", "2"), "wrapped after a space, CRLF");
    CHECK(split("cd /d D:\\vm\nvslop.exe -m 4096\n-smp 2", "") && ARGS("-m", "4096"), "a script keeps its lines");
    CHECK(split("notepad x.txt\nvslop -m 3", "") && ARGS("-m", "3") && msgs_have(&cmd.msgs, IMP_NOTE, "not a vslop command"), "other programs");
    CHECK(!split("echo hello\n", "") && msgs_have(&cmd.msgs, IMP_ERROR, "no vslop command"), "nothing");
    CHECK(!split("", ""), "empty");
    CHECK(split("vslop", "") && cmd.argc == 0 && msgs_have(&cmd.msgs, IMP_ERROR, "no options"), "no options");
    /* unicode */
    CHECK(split("vslop -hda \"D:\\levyt\\ty\xC3\xB6 \xF0\x9F\x92\xBE.img\" -m 1", "") && ARGS("-hda", "D:\\levyt\\ty\xC3\xB6 \xF0\x9F\x92\xBE.img", "-m", "1"), "UTF-8");
    CHECK(split("\xEF\xBB\xBFvslop -m 1", "") && ARGS("-m", "1"), "BOM");
    CHECK(!split("vslop -hda \xC3(", "") && msgs_have(&cmd.msgs, IMP_ERROR, "UTF-8"), "bad UTF-8");
    CHECK(!split("vslop -hda a\x01", "") && msgs_have(&cmd.msgs, IMP_ERROR, "control character"), "control character");
    /* limits */
    {
        static char big[IMP_TEXT + 100];
        size_t o = (size_t)snprintf(big, sizeof big, "vslop");
        for (int i = 0; i < IMP_ARGS + 5; i++) o += (size_t)snprintf(big + o, sizeof big - o, " -usb");
        CHECK(!split(big, "") && msgs_have(&cmd.msgs, IMP_ERROR, "more than"), "too many words");
        o = (size_t)snprintf(big, sizeof big, "vslop -hda ");
        memset(big + o, 'a', 3000); big[o + 3000] = 0;
        CHECK(!split(big, "") && msgs_have(&cmd.msgs, IMP_ERROR, "longer than"), "a word too long");
        memset(big, ' ', IMP_TEXT + 10); big[IMP_TEXT + 10] = 0;
        CHECK(!split(big, "") && msgs_have(&cmd.msgs, IMP_ERROR, "KB"), "text too long");
    }
    /* random text: no crash, bounded (ASan, UBSan watch) */
    {
        static const char pool[] = "  \t\"\"\\\\^^&|<>%%`\n\r-abvslop.exe:~dp0\xC3\xA4";
        uint32_t s = 12345;
        static char t[2048];
        for (int round = 0; round < 20000; round++) {
            int n = (int)(s % 300);
            for (int i = 0; i < n; i++) { s = s * 1103515245u + 12345u; t[i] = pool[(s >> 16) % (sizeof pool - 1)]; }
            t[n] = 0;
            if (round & 1) memcpy(t, "vslop ", n >= 6 ? 6 : (size_t)n);
            imp_split(t, round % 3 ? "" : "C:\\b", fake_env, NULL, &cmd);
            CHECK(cmd.argc >= 0 && cmd.argc <= IMP_ARGS, "bounded");
        }
    }
    /* random argument vectors, quoted as Windows wants (mgr_quote_arg), split back */
    {
        static const char *const atoms[] = { "a", "b", " ", "\\", "\\\\", "\"", "\t", "x y", "\xC3\xA4", "\xF0\x9F\x92\xBE", "-", "=", ",", ".", ":", "C:\\" };
        uint32_t s = 777;
        for (int round = 0; round < 5000; round++) {
            static char words[8][256];
            const char *wp[9];
            int nw = 1 + (int)(s % 7);
            for (int w = 0; w < nw; w++) {
                size_t o = 0;
                int na = (int)((s >> 8) % 6) + (w == 0);
                for (int k = 0; k < na; k++) {
                    s = s * 1103515245u + 12345u;
                    const char *a = atoms[(s >> 16) % (sizeof atoms / sizeof atoms[0])];
                    o += (size_t)snprintf(words[w] + o, sizeof words[w] - o, "%s", a);
                }
                words[w][o] = 0;
                wp[w] = words[w];
                s = s * 1103515245u + 12345u;
            }
            static char line[4096];
            int o = snprintf(line, sizeof line, "vslop.exe ");
            CHECK(mgr_cmdline(wp, nw, line + o, sizeof line - (size_t)o), "quote");
            imp_split(line, "", NULL, NULL, &cmd);
            int same = cmd.argc == nw;
            for (int w = 0; same && w < nw; w++) same = !strcmp(cmd.argv[w], wp[w]);
            if (!same) { CHECK(0, "round trip of a quoted argv: %s", line); break; }
        }
    }
    cfg_win_paths = 0;
}

/* ------------------------------------------------- the whole way through */
static int ex_all(void *ctx, const char *p) { (void)ctx; (void)p; return 1; }
static int ex_dirs(void *ctx, const char *p)
{
    (void)ctx;
    if (strstr(p, "missing")) return 0;
    size_t l = strlen(p);
    return (l > 4 && strchr(p + l - 4, '.')) ? 1 : 2;   /* a name with an extension is a file */
}
static ImpEnv env0;
static int import_text(const char *text, const ImpEnv *env)
{
    if (!imp_split(text, "", NULL, NULL, &cmd)) { memset(&chk, 0, sizeof chk); return imp_build(&cmd, &chk, env, &res); }
    const char *w[IMP_ARGS];
    for (int i = 0; i < cmd.argc; i++) w[i] = cmd.argv[i];
    CHECK(chk_run(cmd.argc, w, chk_out, sizeof chk_out), "check ran");
    imp_check_parse(chk_out, cmd.argc, &chk);
    return imp_build(&cmd, &chk, env, &res);
}

/* "-name value" pairs as vslop reads words (one per option, by its check),
 * canonical, sorted, one string; run-only options left out */
static void canon(int argc, const char *const *w, char *out, size_t outn)
{
    static char o[1 << 16];
    static char items[IMP_ARGS][MGR_PATH * 2];
    static ImpCheck k;
    CHECK(chk_run(argc, w, o, sizeof o), "check ran");
    imp_check_parse(o, argc, &k);
    int n = 0;
    for (int t = 0; t < k.nit; t++) {
        const ImpItem *it = &k.it[t];
        if (it->st != 'o' || !strcmp(it->cls, "run")) continue;
        char v[MGR_PATH] = "";
        if (it->n == 2) snprintf(v, sizeof v, "%s", w[it->i]);
        if ((!strcmp(it->name, "-nested") || !strcmp(it->name, "-agent") || !strcmp(it->name, "-audio") || !strcmp(it->name, "-gpu3d") || !strcmp(it->name, "-x2apic")) && !strcmp(v, "on")) v[0] = 0;
        if (!strcmp(it->name, "-drive")) { MgrDisk d; if (mgr_disk_parse(v, &d)) mgr_disk_format(&d, v, sizeof v); }
        if (!strcmp(it->name, "-share")) { MgrShare s; if (mgr_share_parse(v, &s)) mgr_share_format(&s, v, sizeof v); }
        if (!strcmp(it->name, "-vnc")) { MgrVnc x; if (mgr_vnc_parse(v, &x)) mgr_vnc_format(&x, v, sizeof v); }
        snprintf(items[n++], sizeof items[0], "%s=%s", it->name, v);
    }
    for (int i = 1; i < n; i++)   /* sort */
        for (int j = i; j > 0 && strcmp(items[j - 1], items[j]) > 0; j--) {
            char t[MGR_PATH * 2];
            memcpy(t, items[j], sizeof t); memcpy(items[j], items[j - 1], sizeof t); memcpy(items[j - 1], t, sizeof t);
        }
    size_t q = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) q += (size_t)snprintf(out + q, outn - q, "%s%s", i ? " | " : "", items[i]);
}
/* the options the manager's command line gives vslop: vm.cfg's (read by
 * vslop's -config reader) and the extra ones */
static int manager_words(const MgrVm *vm, const char **w, int max)
{
    static char text[CFG_MAX_FILE + 1], err[300];
    static char store[MGR_RUN_ARGS][MGR_PATH];
    const char *args[MGR_RUN_ARGS];
    CHECK(mgr_vm_write(vm, text, sizeof text - 1, err, sizeof err), "write: %s", err);
    int cnt = 0;
    char **opts = cfg_parse("/lib/VM/vm.cfg", text, strlen(text), &cnt, err, sizeof err);
    CHECK(opts != NULL, "vm.cfg read back: %s\n%s", err, text);
    if (!opts) return 0;
    int na = mgr_run_args(vm, "VM", "/x/vslop", "/lib/VM/vm.cfg", args, store, MGR_RUN_ARGS);
    CHECK(na >= 7 && !strcmp(args[1], "-config") && !strcmp(args[3], "-attach") && !strcmp(args[5], "-control"), "run args");
    int n = 0;
    for (int i = 0; i < cnt && n < max; i++) w[n++] = opts[i];   /* (leaked: a test) */
    for (int i = 7; i < na && n < max; i++) w[n++] = args[i];
    return n;
}

static void sample_for(const char *name, const char **w, int *n)
{
    static const struct { const char *name; const char *w[6]; } s[] = {
        { "-m", { "-m", "4096" } }, { "-hda", { "-hda", "/d/disk.img" } }, { "-fda", { "-fda", "/d/floppy.img" } },
        { "-cdrom", { "-cdrom", "/iso/x y.iso" } }, { "-initrd", { "-kernel", "/k/vmlinuz", "-initrd", "/k/initrd.gz" } },
        { "-append", { "-kernel", "/k/vmlinuz", "-append", "console=ttyS0 quiet" } }, { "-kernel", { "-kernel", "/k/vmlinuz" } },
        { "-boot", { "-boot", "dc" } }, { "-nofast", { "-nofast" } }, { "-noapic", { "-noapic" } }, { "-x2apic", { "-x2apic", "off" } }, { "-smp", { "-smp", "4" } },
        { "-mem-max", { "-mem-max", "8192" } }, { "-mem-now", { "-mem-now", "6144" } },
        { "-max-cpus", { "-max-cpus", "8" } },
        { "-mem-pages", { "-mem-pages", "auto" } }, { "-nested", { "-nested", "on" } }, { "-hyperv", { "-hyperv", "relaxed,vpindex,time" } }, { "-priority", { "-priority", "mmcss" } }, { "-cpu-limit", { "-cpu-limit", "40" } }, { "-bios", { "-bios", "/fw/OVMF.fd" } },
        { "-bios-vars", { "-bios", "/fw/OVMF_CODE.fd", "-bios-vars", "/d/vars.fd" } },
        { "-bios-vars-from", { "-bios", "/fw/OVMF_CODE.fd", "-bios-vars", "/d/vars.fd", "-bios-vars-from", "/fw/OVMF_VARS.ms.fd" } },
        { "-mic", { "-mic", "on" } },
        { "-monitors", { "-vga", "virtio", "-monitors", "2" } },
        { "-ahci", { "-ahci" } }, { "-ide", { "-ide" } }, { "-hd-bus", { "-hd-bus", "virtio" } }, { "-virtio-blk-empty", { "-virtio-blk-empty" } },
        { "-drive", { "-drive", "/d/data,1.img,bus=virtio,ro", "-drive", "media=cdrom,file=/iso/b.iso" } },
        { "-vbox-snapshot", { "-hda", "/v/My VM.vbox", "-vbox-snapshot", "Before update" } },
        { "-guest-tools", { "-guest-tools", "/t/vslop-tools.iso", "-guest-tools" } },
        { "-net", { "-net", "user,host,model=e1000e,capture=/d/n.pcap,dns-log=/d/q.log,dns-hosts=/d/h.txt,dns=sinkhole:192.0.2.1,redirect=192.0.2.80:80-8080" } }, { "-nic", { "-net", "user", "-nic", "user,model=e1000e", "-nic", "user,restrict=internet" } },
        { "-usb", { "-usb" } }, { "-audio", { "-audio", "wav:/d/out.wav" } }, { "-virtio-input", { "-virtio-input" } },
        { "-profile", { "-bios", "/fw/OVMF.fd", "-profile", "secure" } }, { "-kbd", { "-kbd", "us" } }, { "-rtc", { "-rtc", "local" } }, { "-tpm-protect", { "-tpm-protect", "none" } },
        { "-vga", { "-vga", "std" } }, { "-gpu3d", { "-gpu3d", "on" } }, { "-engine", { "-engine", "native" } }, { "-gpu", { "-gpu", "none" } }, { "-guest-os", { "-guest-os", "linux" } }, { "-secure-boot", { "-secure-boot", "off" } }, { "-guest-state", { "-guest-state", "/d/g.vmgs" } }, { "-hcs-mac", { "-hcs-mac", "00:15:5d:01:02:03" } }, { "-uuid", { "-uuid", "6f1c2a90-4be3-4a5e-9d0c-1b2c3d4e5f60" } }, { "-tpm", { "-tpm", "/d/t.tpm" } },
        { "-agent", { "-agent", "off" } }, { "-rng", { "-rng", "off" } }, { "-cd-drive", { "-cd-drive", "off" } }, { "-noagent", { "-noagent" } }, { "-agent-dir", { "-agent-dir", "/d/recv" } },
        { "-agent-clip", { "-agent-clip", "to-guest" } }, { "-agent-files", { "-agent-files", "from-guest" } },
        { "-share", { "-share", "docs=/home/me/My Docs,ro,uid=1000", "-share", "b=/srv/b,reserve=512" } },
        { "-snapdir", { "-snapdir", "/d/snaps" } }, { "-record", { "-record", "/d/run.mp4" } }, { "-capture-dir", { "-capture-dir", "/d/shots" } },
        { "-on-crash", { "-on-crash", "exit" } }, { "-werror", { "-werror", "report" } }, { "-disk-reserve", { "-disk-reserve", "4096" } },
        { "-control", { "-control", "5555,token=abc" } }, { "-vnc", { "-vnc", "5901" } }, { "-usbdev", { "-usbdev", "1-4" } }, { "-serial", { "-serial", "tcp:4555" } },
        /* platform options with vm.cfg keys (the stub platform knows them) */
        { "-accel", { "-accel", "whp" } }, { "-display", { "-display", "none" } }, { "-close", { "-close", "poweroff" } }, { "-gditext", { "-gditext" } },
        { "-menu", { "-menu", "always" } },
        { "-host-key", { "-host-key", "ralt" } },
    };
    *n = 0;
    for (size_t i = 0; i < sizeof s / sizeof s[0]; i++)
        if (!strcmp(s[i].name, name)) for (int k = 0; k < 6 && s[i].w[k]; k++) w[(*n)++] = s[i].w[k];
}

/* a written file goes into the VM's folder: the command's wav:/d/out.wav
 * is the VM's wav:out.wav, which reads back as /lib/VM/out.wav */
static void imp_wav_rel(char *a)
{
    static const char *const fr[3][2] = {   /* the same for a capture file, a DNS log, a hosts file */
        { "capture=/d/n.pcap", "capture=/lib/VM/n.pcap" }, { "dns-log=/d/q.log", "dns-log=/lib/VM/q.log" }, { "dns-hosts=/d/h.txt", "dns-hosts=/lib/VM/h.txt" } };
    for (int i = 0; i < 3; i++) {
        char *c = strstr(a, fr[i][0]);
        if (!c) continue;
        size_t f = strlen(fr[i][0]), k2 = strlen(fr[i][1]), n2 = strlen(c + f);
        memmove(c + k2, c + f, n2 + 1);
        memcpy(c, fr[i][1], k2);
    }
    char *p = strstr(a, "wav:/d/out.wav");
    if (!p) return;
    static const char to[] = "wav:/lib/VM/out.wav";
    size_t n = strlen(p + 14), k = sizeof to - 1;
    memmove(p + k, p + 14, n + 1);
    memcpy(p, to, k);
}
static void roundtrip_tests(void)
{
    const char *names[200];
    int run[200];
    int nn = chk_names(names, run, 200);
    CHECK(nn > 40 && nn < 200, "names: %d", nn);
    static const char *const plat_keys[] = { "-accel", "-display", "-close", "-gditext", "-menu", "-host-key" };
    const int npk = (int)(sizeof plat_keys / sizeof plat_keys[0]);
    for (size_t c = 0; c < sizeof cfg_opts / sizeof cfg_opts[0]; c++) {   /* every vm.cfg key is covered below */
        int kd = cfg_opts[c].kind, found = !strcmp(cfg_opts[c].key, "disk");
        if (kd == CFG_INFO || kd == CFG_FORMAT || kd == CFG_GONE) continue;
        for (int i = 0; i < nn + npk && !found; i++) found = !strcmp((i < nn ? names[i] : plat_keys[i - nn]) + 1, cfg_opts[c].key);
        CHECK(found, "vm.cfg key %s is in no option table and no platform sample", cfg_opts[c].key);
    }
    for (int i = 0; i < nn + npk; i++) {
        const char *name = i < nn ? names[i] : plat_keys[i - nn];
        const char *w[24];
        int n;
        sample_for(name, w, &n);
        CHECK(n > 0, "no round-trip sample for %s: add one to sample_for()", name);
        if (!n) continue;
        int boot = 0;
        for (int k = 0; k < n; k++) if (!strcmp(w[k], "-hda") || !strcmp(w[k], "-kernel") || !strcmp(w[k], "-bios") || !strcmp(w[k], "-cdrom") || !strcmp(w[k], "-fda") || !strcmp(w[k], "-drive")) boot = 1;
        if (!boot) { w[n++] = "-fda"; w[n++] = "/d/boot.img"; }
        static char line[8192];
        CHECK(mgr_cmdline(w, n, line, sizeof line), "cmdline");
        char text[8300];
        snprintf(text, sizeof text, "vslop %s", line);
        memset(&env0, 0, sizeof env0);
        int ok = import_text(text, &env0);
        CHECK(ok, "%s: import refused: %s", name, text);
        if (!ok) { msgs_dump(&res.msgs); continue; }
        if (i < nn && run[i]) CHECK(msgs_have(&res.msgs, IMP_DROP, name), "%s: a run option, not said to be left out", name);
        const char *mw[200];
        int mn = manager_words(&res.vm, mw, 200);
        static char a[1 << 15], b[1 << 15];
        canon(n, w, a, sizeof a);
        canon(mn, mw, b, sizeof b);
        imp_wav_rel(a);
        CHECK(!strcmp(a, b), "%s: round trip differs:\n  command: %s\n  manager: %s", name, a, b);
        if (i < nn && run[i]) CHECK(!strstr(b, name), "%s: a run option reached the VM", name);
    }
    /* everything at once (but -profile secure, which refuses some) */
    {
        const char *w[260];
        int n = 0;
        for (int i = 0; i < nn + npk; i++) {
            const char *name = i < nn ? names[i] : plat_keys[i - nn];
            if (!strcmp(name, "-profile") || !strcmp(name, "-noapic") || !strcmp(name, "-noagent") || !strcmp(name, "-kernel") ||
                !strcmp(name, "-initrd") || !strcmp(name, "-append") || !strcmp(name, "-ide") || !strcmp(name, "-vbox-snapshot") ||
                !strcmp(name, "-bios-vars") || !strcmp(name, "-bios-vars-from") || !strcmp(name, "-net")) continue;   /* each other's opposite, need another -bios, or a second -net (the last wins) */
            const char *sw[24];
            int sn;
            sample_for(name, sw, &sn);
            for (int k = 0; k < sn && n < 250; k++) w[n++] = sw[k];
        }
        static char line[16384], text[16400];
        CHECK(mgr_cmdline(w, n, line, sizeof line), "cmdline");
        snprintf(text, sizeof text, "vslop.exe %s", line);
        int ok = import_text(text, &env0);
        CHECK(ok, "all options: refused");
        if (!ok) msgs_dump(&res.msgs);
        const char *mw[260];
        int mn = manager_words(&res.vm, mw, 260);
        static char a[1 << 15], b[1 << 15];
        canon(n, w, a, sizeof a);
        canon(mn, mw, b, sizeof b);
        imp_wav_rel(a);
        CHECK(!strcmp(a, b), "all options: round trip differs:\n  command: %s\n  manager: %s", a, b);
    }
}

static const char owner_cmd[] =
    "vslop.exe -bios images:OVMF_CODE_4M.fd -bios-vars disks:win11-sb.vars -hda disks:win11.img -tpm disks:win11.tpm "
    "-m 4096 -smp 4 -usb -net user,model=e1000e -kbd fi -control auto -serial tcp:auto";

static void owner_tests(void)
{
    static char cfg[CFG_MAX_FILE], err[300];
    /* without the folders: images: and disks: are errors */
    memset(&env0, 0, sizeof env0);
    env0.exists = ex_all;
    CHECK(!import_text(owner_cmd, &env0), "images: without a folder accepted");
    CHECK(msgs_have(&res.msgs, IMP_ERROR, "images:OVMF_CODE_4M.fd") && msgs_have(&res.msgs, IMP_ERROR, "disks:win11.img") &&
          msgs_have(&res.msgs, IMP_ERROR, "vslop_mgr.py") && res.need_images && res.need_disks, "images:/disks: errors");
    CHECK(msgs_have(&res.msgs, IMP_DROP, "-control auto") && msgs_have(&res.msgs, IMP_DROP, "-serial tcp:auto"), "control and serial left out");
    /* with them */
    snprintf(env0.images, sizeof env0.images, "/bench/iso");
    snprintf(env0.disks, sizeof env0.disks, "/bench/disks/");
    int ok = import_text(owner_cmd, &env0);
    CHECK(ok, "owner's command refused");
    if (!ok) msgs_dump(&res.msgs);
    MgrVm *v = &res.vm;
    CHECK(!strcmp(v->bios, "/bench/iso/OVMF_CODE_4M.fd") && !strcmp(v->hda, "/bench/disks/win11.img") && !strcmp(v->tpm, "/bench/disks/win11.tpm") &&
          !strcmp(mgr_other_get(v, "bios-vars"), "/bench/disks/win11-sb.vars") && v->ram_mb == 4096 && v->cpus == 4 && v->usb &&
          !strcmp(v->net, "user,model=e1000e") && !strcmp(v->kbd, "fi") && !v->control_port, "owner's VM: bios %s hda %s", v->bios, v->hda);
    CHECK(!strcmp(res.name, "win11") && res.windows && !strcmp(v->os, "windows11"), "name %s, Windows", res.name);
    CHECK(msgs_have(&res.msgs, IMP_WARN, "UTC is") || msgs_have(&res.msgs, IMP_WARN, "UTC"), "rtc warning for a Windows guest");
    CHECK(msgs_have(&res.msgs, IMP_NOTE, "nested virtualization is off"), "nested note");
    env0.rtc_local = 1;
    CHECK(import_text(owner_cmd, &env0) && !strcmp(mgr_other_get(&res.vm, "rtc"), "local"), "rtc = local box");
    CHECK(mgr_vm_write(&res.vm, cfg, sizeof cfg, err, sizeof err) && strstr(cfg, "\nrtc = local\n") && strstr(cfg, "\nhda = /bench/disks/win11.img\n") &&
          !strstr(cfg, "control") && !strstr(cfg, "serial"), "vm.cfg:\n%s", cfg);
    /* the command the manager runs */
    {
        static char store[MGR_RUN_ARGS][MGR_PATH], line[8192];
        const char *args[MGR_RUN_ARGS];
        int na = mgr_run_args(&res.vm, "win11", "C:\\vslop\\vslop.exe", "C:\\Users\\me\\vslop VMs\\win11\\vm.cfg", args, store, MGR_RUN_ARGS);
        CHECK(na == 7 && mgr_cmdline(args, na, line, sizeof line) &&
              !strcmp(line, "C:\\vslop\\vslop.exe -config \"C:\\Users\\me\\vslop VMs\\win11\\vm.cfg\" -attach win11 -control pipe:win11"), "command: %s", line);
    }
    /* a file that does not exist: a warning; a missing TPM file: vslop makes it */
    env0.exists = ex_dirs;
    CHECK(import_text("vslop -hda /d/missing.img -tpm /d/missing.tpm -m 1", &env0), "missing files refused");
    CHECK(msgs_have(&res.msgs, IMP_WARN, "/d/missing.img does not exist") && !msgs_have(&res.msgs, IMP_WARN, "missing.tpm"), "missing file warnings");
    CHECK(import_text("vslop -hda /d/x.img -share s=/d/a.txt", &env0) && msgs_have(&res.msgs, IMP_WARN, "file, not a folder"), "share of a file");
    env0.exists = ex_all;
    /* bad options: listed, import refused */
    CHECK(!import_text("vslop -hda /d/x.img -smp 99 -frobnicate -kbd de -m", &env0), "bad options accepted");
    CHECK(msgs_have(&res.msgs, IMP_ERROR, "-smp 99: -smp must be between 1 and 64") && msgs_have(&res.msgs, IMP_ERROR, "-frobnicate: not a vslop option") &&
          msgs_have(&res.msgs, IMP_ERROR, "-kbd de") && msgs_have(&res.msgs, IMP_ERROR, "-m needs a value"), "the reasons");
    CHECK(!import_text("vslop -hda /d/x.img stray", &env0) && msgs_have(&res.msgs, IMP_ERROR, "\"stray\""), "a stray word");
    CHECK(!import_text("vslop -m 64", &env0) && msgs_have(&res.msgs, IMP_ERROR, "nothing to start from"), "nothing to boot");
    CHECK(!import_text("vslop -bios /f/OVMF.fd -profile secure -usb", &env0) && msgs_have(&res.msgs, IMP_ERROR, "-usb"), "-profile secure conflict");
    CHECK(!import_text("vslop -hda /d/x.img -nested -noapic", &env0) && msgs_have(&res.msgs, IMP_ERROR, "-nested and -noapic"), "nested + noapic");
    CHECK(!import_text("vslop -config /x/vm.cfg", &env0) && msgs_have(&res.msgs, IMP_ERROR, "-config"), "-config refused");
    CHECK(!import_text("vslop -hda /d/x.img -sandbox", &env0) && msgs_have(&res.msgs, IMP_ERROR, "-sandbox"), "-sandbox refused");
    CHECK(!import_text("vslop -hda /d/x.img -net user,bogus", &env0) && msgs_have(&res.msgs, IMP_ERROR, "-net user,bogus"), "-net value");
    /* one run's: left out with why, import fine */
    CHECK(import_text("vslop -hda /d/x.img -keys hi -attach w -create a.img 10 -version --record /d/r.avi", &env0), "run options refused");
    CHECK(msgs_have(&res.msgs, IMP_DROP, "-keys hi") && msgs_have(&res.msgs, IMP_DROP, "-attach w") && msgs_have(&res.msgs, IMP_DROP, "-create a.img 10") &&
          msgs_have(&res.msgs, IMP_DROP, "-record /d/r.avi"), "run options listed");
    /* -- forms, -nested off, -agent off, -tpm none, -net none */
    CHECK(import_text("vslop --hda /d/x.img --nested off -agent off -tpm none -net none", &env0), "-- forms");
    CHECK(!strcmp(res.vm.hda, "/d/x.img") && !res.vm.nested && !strcmp(mgr_other_get(&res.vm, "agent"), "off") && !strcmp(res.vm.tpm, "none"), "values");
    CHECK(mgr_vm_write(&res.vm, cfg, sizeof cfg, err, sizeof err) && strstr(cfg, "agent = off") && strstr(cfg, "tpm = none") && !strstr(cfg, "net"), "vm.cfg: %s", cfg);
    /* x2APIC: on by default (no line), -x2apic off kept as "x2apic = off" */
    CHECK(import_text("vslop -hda /d/x.img", &env0) && mgr_x2apic_on(&res.vm) && !mgr_other_get(&res.vm, "x2apic"), "x2apic default on");
    CHECK(import_text("vslop -hda /d/x.img -x2apic off", &env0) && !mgr_x2apic_on(&res.vm), "-x2apic off");
    CHECK(import_text("vslop -hda /d/x.img -x2apic on", &env0) && mgr_x2apic_on(&res.vm), "-x2apic on");
    CHECK(import_text("vslop -hda /d/x.img -x2apic", &env0) && mgr_x2apic_on(&res.vm), "-x2apic alone");
    CHECK(import_text("vslop -hda /d/x.img -x2apic on -noapic", &env0), "-x2apic on -noapic: a note, not an error");
    /* relative paths: from the folder given */
    CHECK(!import_text("vslop -bios ./OVMF.fd -hda disk.img", &env0) && msgs_have(&res.msgs, IMP_ERROR, "relative path") && res.need_cwd, "relative without a folder");
    snprintf(env0.cwd, sizeof env0.cwd, "/srv/vm");
    CHECK(import_text("vslop -bios ./OVMF.fd -hda ../disks/disk.img -drive sub/d2.img,bus=virtio -share s=.", &env0) &&
          !strcmp(res.vm.bios, "/srv/vm/OVMF.fd") && !strcmp(res.vm.hda, "/srv/disks/disk.img") && !strcmp(res.vm.disk[0].file, "/srv/vm/sub/d2.img") &&
          !strcmp(res.vm.share[0], "s=/srv/vm"), "relative: %s %s %s %s", res.vm.bios, res.vm.hda, res.vm.disk[0].file, res.vm.share[0]);
    env0.cwd[0] = 0;
    /* the name: given, or the disk's */
    snprintf(env0.name, sizeof env0.name, "bad:name");
    CHECK(!import_text("vslop -hda /d/x.img", &env0) && msgs_have(&res.msgs, IMP_ERROR, "Name:"), "bad name");
    snprintf(env0.name, sizeof env0.name, "Ty\xC3\xB6kone");
    CHECK(import_text("vslop -hda /d/x.img", &env0) && !strcmp(res.vm.name, "Ty\xC3\xB6kone"), "given name");
    env0.name[0] = 0;
    CHECK(import_text("vslop -cdrom /iso/ubuntu-24.04.iso -m 4096", &env0) && !strcmp(res.name, "ubuntu-24.04") && !res.windows, "name from the CD: %s", res.name);
    /* an extra option: -vbox-snapshot, and -guest-tools with a file; without one it is vm.cfg's tick */
    CHECK(import_text("vslop -hda /v/a.vbox -vbox-snapshot \"Before x\" -guest-tools", &env0) &&
          !strcmp(res.vm.extra, "-vbox-snapshot \"Before x\"") && mgr_other_get(&res.vm, "guest-tools") &&
          !strcmp(mgr_other_get(&res.vm, "guest-tools"), "on"), "extra: %s, guest-tools %s", res.vm.extra, mgr_other_get(&res.vm, "guest-tools"));
    CHECK(import_text("vslop -hda /d/x.img -guest-tools off", &env0) && !res.vm.extra[0] && !mgr_other_get(&res.vm, "guest-tools"), "-guest-tools off: no tick");
    CHECK(import_text("vslop -hda /d/x.img -guest-tools /t/other.iso", &env0) && !strcmp(res.vm.extra, "-guest-tools /t/other.iso"), "another disc: %s", res.vm.extra);
    /* set VSLOP_DEBUG in a .bat */
    CHECK(import_text("set VSLOP_DEBUG=stat\nvslop -hda /d/x.img", &env0) && !strcmp(res.vm.debug, "stat"), "debug");
    /* an answer that is not vslop's */
    imp_split("vslop -hda /d/x.img", "", NULL, NULL, &cmd);
    imp_check_parse("vslop: unknown option -check-args\nusage...\n", cmd.argc, &chk);
    CHECK(!imp_build(&cmd, &chk, &env0, &res) && msgs_have(&res.msgs, IMP_ERROR, "older than this manager"), "old vslop.exe");
    imp_check_parse("vslop-check 1 x\nok\t1\t2\tvm\t-hda\nok\t5\t2\tvm\t-m\nend\n", cmd.argc, &chk);   /* out of range: ignored */
    CHECK(chk.nit == 1, "out-of-range item ignored");
}

static int ex_plan(void *ctx, const char *p) { (void)ctx; return strstr(p, "new") ? 0 : 1; }
static void plan_tests(void)
{
    cfg_win_paths = 1;
    static MgrVm in, out;
    static ImpPlan p;
    char why[400];
    memset(&in, 0, sizeof in);
    snprintf(in.hda, sizeof in.hda, "D:\\vslop-bench\\disks\\win11.img");
    snprintf(in.tpm, sizeof in.tpm, "D:\\vslop-bench\\disks\\win11.tpm");
    snprintf(in.bios, sizeof in.bios, "D:\\vslop-bench\\iso\\OVMF_CODE_4M.fd");
    snprintf(in.cdrom, sizeof in.cdrom, "D:\\iso\\win.iso");
    mgr_other_set(&in, "bios-vars", "D:\\vslop-bench\\disks\\win11-sb.vars");
    in.ndisk = 2;
    snprintf(in.disk[0].file, MGR_PATH, "E:\\data\\disk.img");
    snprintf(in.disk[1].file, MGR_PATH, "D:\\iso\\tools.iso"); in.disk[1].cdrom = 1;
    CHECK(imp_plan(&in, IMP_INPLACE, "D:\\vslop VMs", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && p.n == 0 && !strcmp(out.hda, in.hda), "in place");
    CHECK(!imp_plan(&in, IMP_MOVE, "D:\\vslop VMs", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && strstr(why, "E:\\data\\disk.img"), "move across drives: %s", why);
    in.ndisk = 1;
    snprintf(in.disk[0].file, MGR_PATH, "D:\\iso\\tools.iso"); in.disk[0].cdrom = 1;
    CHECK(imp_plan(&in, IMP_MOVE, "d:\\vslop VMs", ex_plan, NULL, NULL, &out, &p, why, sizeof why), "move: %s", why);
    CHECK(p.n == 3 && !strcmp(out.hda, "win11.img") && !strcmp(out.tpm, "win11.tpm") && !strcmp(mgr_other_get(&out, "bios-vars"), "win11-sb.vars") &&
          !strcmp(out.cdrom, in.cdrom) && !strcmp(out.disk[0].file, in.disk[0].file) && !strcmp(out.bios, in.bios), "moved: %d %s %s", p.n, out.hda, out.tpm);
    CHECK(!imp_plan(&in, IMP_MOVE, "C:\\Users\\me\\vslop VMs", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && strstr(why, "another drive"), "move to C:");
    CHECK(imp_plan(&in, IMP_COPY, "C:\\Users\\me\\vslop VMs", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && p.n == 3, "copy to C:");
    /* the default TPM file follows its disk; a TPM file not made yet is only pointed into the folder */
    in.tpm[0] = 0;
    CHECK(imp_plan(&in, IMP_COPY, "C:\\l", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && p.n == 3 && !strcmp(p.f[1].rel, "win11.img.tpm") &&
          !strcmp(p.f[1].src, "D:\\vslop-bench\\disks\\win11.img.tpm"), "default TPM: %d %s", p.n, p.f[1].rel);
    snprintf(in.tpm, sizeof in.tpm, "D:\\x\\new.tpm");
    CHECK(imp_plan(&in, IMP_MOVE, "D:\\l", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && !strcmp(out.tpm, "new.tpm") && !p.f[1].exists, "a TPM file not there yet");
    /* names that clash, or are the manager's own */
    in.ndisk = 2;
    snprintf(in.hda, sizeof in.hda, "D:\\a\\disk.img");
    snprintf(in.disk[0].file, MGR_PATH, "D:\\b\\DISK.img"); in.disk[0].cdrom = 0;
    snprintf(in.disk[1].file, MGR_PATH, "D:\\c\\vm.cfg"); in.disk[1].cdrom = 0;
    CHECK(imp_plan(&in, IMP_MOVE, "D:\\l", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && !strcmp(out.hda, "disk.img") &&
          !strcmp(out.disk[0].file, "2-DISK.img") && !strcmp(out.disk[1].file, "2-vm.cfg"), "clashes: %s %s", out.disk[0].file, out.disk[1].file);
    /* the extra reserved names are caller-scoped: without them (Import) a
     * writer-temporary name is NOT renamed; with the New VM list it is */
    {
        static const char *const nv_extra[] = { "vm.cfg.new", NULL };
        snprintf(in.hda, sizeof in.hda, "D:\\a\\vm.cfg.new");
        CHECK(imp_plan(&in, IMP_MOVE, "D:\\l", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && !strcmp(out.hda, "vm.cfg.new"), "no extra list: vm.cfg.new kept: %s", out.hda);
        CHECK(imp_plan(&in, IMP_MOVE, "D:\\l", ex_plan, NULL, nv_extra, &out, &p, why, sizeof why) && !strcmp(out.hda, "2-vm.cfg.new"), "extra list reserves it: %s", out.hda);
        in.ndisk = 0;
    }
    /* a .vbox stays; nothing writable: nothing to move */
    snprintf(in.hda, sizeof in.hda, "D:\\VirtualVM\\DEV\\DEV.vbox");
    CHECK(!imp_plan(&in, IMP_MOVE, "D:\\l", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && strstr(why, ".vbox"), ".vbox");
    in.hda[0] = 0; in.ndisk = 0;
    CHECK(!imp_plan(&in, IMP_COPY, "D:\\l", ex_plan, NULL, NULL, &out, &p, why, sizeof why) && strstr(why, "no writable disk"), "nothing to copy");
    /* drives */
    CHECK(imp_same_drive("\\\\srv\\share\\a.img", "\\\\SRV\\Share\\lib") && !imp_same_drive("\\\\srv\\share\\a", "\\\\srv\\other\\b") &&
          !imp_same_drive("C:\\a", "D:\\a") && imp_same_drive("c:/a", "C:\\b"), "drives");
    /* normalising */
    struct { const char *in, *out; } nt[] = {
        { "D:\\a\\.\\b\\..\\c.img", "D:\\a\\c.img" }, { "D:\\a\\..\\..\\c", "D:\\c" }, { "\\\\s\\h\\a\\..\\b", "\\\\s\\h\\b" },
        { "C:/x/./y", "C:\\x\\y" }, { "..\\a", "..\\a" }, { "a\\..\\..\\b", "..\\b" },
    };
    for (size_t i = 0; i < sizeof nt / sizeof nt[0]; i++) {
        char b[MGR_PATH];
        snprintf(b, sizeof b, "%s", nt[i].in);
        imp_norm(b);
        CHECK(!strcmp(b, nt[i].out), "norm %s -> %s (want %s)", nt[i].in, b, nt[i].out);
    }
    cfg_win_paths = 0;
    char b[MGR_PATH] = "/srv/./vm/../disks//x.img";
    imp_norm(b);
    CHECK(!strcmp(b, "/srv/disks/x.img"), "POSIX norm: %s", b);
}

/* host USB devices: usb-device entries (VID:PID) found at start and usbdev
 * lines reach vslop as -usbdev options its own check accepts */
static void usb_tests(void)
{
    static MgrVm vm;
    memset(&vm, 0, sizeof vm);
    snprintf(vm.hda, sizeof vm.hda, "/d/disk.img");
    vm.nusb = 3;
    CHECK(mgr_usb_parse("usb-device", "0781:5581,serial=ABC123", &vm.usbd[0]) && mgr_usb_parse("usb-device", "10c4:ea60,server=127.0.0.1:3241", &vm.usbd[1]) &&
          mgr_usb_parse("usbdev", "usbip:192.168.1.5:3240,busid=2-1", &vm.usbd[2]), "usb entries");
    snprintf(vm.usbd[0].at, sizeof vm.usbd[0].at, "1-4");
    snprintf(vm.usbd[1].at, sizeof vm.usbd[1].at, "1-7");
    const char *w[200];
    int n = manager_words(&vm, w, 200);
    static char o[1 << 16];
    static ImpCheck k;
    CHECK(chk_run(n, w, o, sizeof o), "check ran");
    imp_check_parse(o, n, &k);
    int usb = 0, bad = k.nerr;
    for (int t = 0; t < k.nit; t++) {
        if (k.it[t].st != 'o') bad++;
        if (!strcmp(k.it[t].name, "-usbdev") && k.it[t].st == 'o') usb++;
    }
    CHECK(!bad && usb == 3, "-check-args on the manager's -usbdev options: %d bad, %d -usbdev\n%s", bad, usb, o);
}

int main(void)
{
    usb_tests();
    split_tests();
    roundtrip_tests();
    owner_tests();
    plan_tests();
    if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
    printf("PASS: command-line import: %d checks (splitter, every option's round trip through vm.cfg, the owner's command, disk plans)\n", checks);
    return 0;
}
