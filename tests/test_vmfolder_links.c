/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmfolder_links.c - SEC-015: the files a vm.cfg names for vslop to
 * write or read (capture=, dns-log=, dns-hosts=, audio = wav:) stay in the
 * VM's folder when a folder in it is a link (a symlink; on Windows also a
 * junction). The real config reader, options, openers (src/host/) and
 * files; no hypervisor.
 *
 *   test_vmfolder_links DIR
 *
 * DIR is empty, or already holds the links below (tests/
 * test_vmfolder_links.sh makes them for Wine, which has no mklink). On
 * Windows they are made with "mklink /J" (no rights needed) and, for the
 * link to a file, "mklink" (needs developer mode; else that case is left
 * out and said).
 *   vm/ vm/in/ vm-other/ out/ out/victim out/hosts
 *   vm/lead -> out   vm/side -> vm-other   vm/leadin -> vm/in
 *   vm/flink -> out/hosts   vmlink -> vm
 */
#define _GNU_SOURCE
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <direct.h>
static CRITICAL_SECTION g_cs;
#define STUB_OWN_LOCK
void plat_lock(void) { EnterCriticalSection(&g_cs); }
void plat_unlock(void) { LeaveCriticalSection(&g_cs); }
static void lock_init(void) { InitializeCriticalSection(&g_cs); }
#else
#include <pthread.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
static void lock_init(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
}
#endif
#define STUB_REAL_SOCKETS
#define STUB_REAL_TIME
#define STUB_OWN_FILES
#include "control_stub.h"
#include "core/vslop_config.h"
#include "net/net_pcap.h"
#include "net/net_dnsctl.h"
#include "net/net_dnslog.h"
#include <sys/stat.h>
#include <fcntl.h>
#ifndef _WIN32
#include <unistd.h>
#define O_BINARY 0
#define SEP "/"
#else
#include <io.h>
#define SEP "\\"
#define mkdir(p, m) _mkdir(p)
#define chdir _chdir
#endif

/* ---- real files */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    if (ro) *ro = 0;
#ifdef _WIN32
    HANDLE h = CreateFileA(path, rw ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
#else
    int h = open(path, rw ? O_RDWR : O_RDONLY);
    if (h < 0) return 0;
#endif
    *f = h;
    return 1;
}
uint64_t host_size(HostFile f)
{
#ifdef _WIN32
    return GetFileSize(f, NULL);
#else
    struct stat st;
    return fstat(f, &st) ? 0 : (uint64_t)st.st_size;
#endif
}
static int file_io(HostFile f, uint64_t off, void *buf, uint32_t n, int wr)
{
#ifdef _WIN32
    OVERLAPPED o;
    DWORD got = 0;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off;
    return (wr ? WriteFile(f, buf, n, &got, &o) : ReadFile(f, buf, n, &got, &o)) && got == n;
#else
    return (wr ? pwrite(f, buf, n, (off_t)off) : pread(f, buf, n, (off_t)off)) == (ssize_t)n;
#endif
}
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return file_io(f, off, buf, n, 0); }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return file_io(f, off, (void *)(uintptr_t)buf, n, 1); }
#ifdef _WIN32
void host_close(HostFile f) { CloseHandle(f); }
#else
void host_close(HostFile f) { close(f); }
#endif
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

static int fails, checks;
static int wine_long;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0600);   /* as vslop's own files */
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    if (!f || fputs(text, f) < 0 || fclose(f)) { printf("FAIL: cannot write %s\n", path); exit(1); }
}
static long size_of(const char *path)   /* -1: not there */
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}
static int there(const char *path) { struct stat st; return stat(path, &st) == 0; }
static int mklink(const char *what, const char *link, const char *target)
{
    if (there(link)) return 1;   /* made by the script */
#ifdef _WIN32
    char c[1200];
    snprintf(c, sizeof c, "mklink %s \"%s\" \"%s\" >NUL 2>&1", what, link, target);
    return system(c) == 0 && there(link);
#else
    (void)what;
    return symlink(target, link) == 0;
#endif
}

/* The options of DIR/vm.cfg with one line, as vslop reads them: the value
 * after opt. NULL: refused by the reader (err). */
static char err[2000];
static char *cfg_value(const char *folder, const char *line, const char *opt)
{
    char p[600];
    snprintf(p, sizeof p, "%s%svm.cfg", folder, *folder ? SEP : "");
    put(p, line);
    char *a[4] = { (char *)"vslop", (char *)"-config", strdup(p), NULL }, **av = a;
    int ac = 3;
    err[0] = 0;
    if (!cfg_expand_argv(&ac, &av, err, sizeof err)) return NULL;
    for (int i = 1; i + 1 < ac; i++) if (!strcmp(av[i], opt)) return av[i + 1];
    snprintf(err, sizeof err, "no %s", opt);
    return NULL;
}
/* capture=, dns-log= and dns-hosts= as the platforms start them: 1 = started */
static int net_line(const char *folder, const char *rest)
{
    char l[800], msg[1400];
    snprintf(l, sizeof l, "net = user,%s\n", rest);
    char *v = cfg_value(folder, l, "-net");
    NetCard c;
    if (!v || !net_parse_card(v, 0, &c, err, sizeof err)) return 0;
    int ok = net_cap_start(err, sizeof err) && ndc_start(err, sizeof err);
    ncap_stop(0, msg, sizeof msg);
    for (int i = 0; i < 300; i++) {   /* its writer is done with the file */
        ncap_stat(msg, sizeof msg);
        if (!strstr(msg, "capturing")) break;
        host_sleep_ms(10);
    }
    host_sleep_ms(50);
    return ok;
}
static int wav_line(const char *folder, const char *name)
{
    char l[800];
    snprintf(l, sizeof l, "audio = wav:%s\n", name);
    char *v = cfg_value(folder, l, "-audio");
    if (!v || !host_audio_start(v, err, sizeof err)) return 0;
    host_audio_stop();
    return 1;
}
#define REFUSED(call, what) CHECK(!(call) && strstr(err, what), "%s: must be refused with \"%s\", got \"%s\"", #call, what, err)
#define WORKS(call, file) CHECK((call) && size_of(file) > 0, "%s: %s (%s: %ld bytes)", #call, err, file, size_of(file))
#define KEPT(file) CHECK(size_of(file) == 4, "%s is untouched (%ld bytes)", file, size_of(file))

int main(int argc, char **argv)
{
    lock_init();
    if (argc != 2 || chdir(argv[1])) { fprintf(stderr, "usage: test_vmfolder_links DIR\n"); return 2; }
    char top[600];
#ifdef _WIN32
    if (!GetCurrentDirectoryA(sizeof top, top)) return 2;
#else
    if (!getcwd(top, sizeof top)) return 2;
#endif
    mkdir("vm", 0700); mkdir("vm" SEP "in", 0700); mkdir("vm-other", 0700); mkdir("out", 0700);
    put("out" SEP "victim", "keep");
    put("out" SEP "hosts", "192.0.2.7 outside.example\n");
    char t1[700], t2[700], t3[800], t4[800], vm[700], vml[700];
    snprintf(t1, sizeof t1, "%s%sout", top, SEP); snprintf(t2, sizeof t2, "%s%svm-other", top, SEP);
    snprintf(vm, sizeof vm, "%s%svm", top, SEP); snprintf(t3, sizeof t3, "%s%sin", vm, SEP);
    snprintf(t4, sizeof t4, "%s%shosts", t1, SEP); snprintf(vml, sizeof vml, "%s%svmlink", top, SEP);
    if (!mklink("/J", "vm" SEP "lead", t1) || !mklink("/J", "vm" SEP "side", t2) || !mklink("/J", "vm" SEP "leadin", t3) || !mklink("/J", "vmlink", vm)) {
        printf("FAIL: cannot make the links\n");
        return 1;
    }
    int flink = mklink("", "vm" SEP "flink", t4);
    g_net = 1;
    g_audio = 1;
    net_cap_create = host_capture_create;
#ifndef TEST_OLD   /* (built against the code before the fix, to see this fail) */
    ndc_confined_read = host_confined_read;
#endif

    /* a folder link that leads out: refused, and nothing there touched or made */
    REFUSED(net_line(vm, "capture=lead/victim"), "leads out");
    KEPT("out" SEP "victim");
    REFUSED(net_line(vm, "capture=lead/new.pcap"), "leads out");
    REFUSED(net_line(vm, "capture=./in/../in/x.pcap"), "inside the VM's folder");
    REFUSED(net_line(vm, "capture=side/new.pcap"), "leads out");   /* "vm-other" starts with "vm" */
    CHECK(!there("out" SEP "new.pcap") && !there("vm-other" SEP "new.pcap"), "no file made outside");
    REFUSED(net_line(vm, "dns-log=lead/victim"), "leads out");
    KEPT("out" SEP "victim");
    REFUSED(wav_line(vm, "lead/victim"), "leads out");
    KEPT("out" SEP "victim");
    REFUSED(net_line(vm, "dns-hosts=lead/hosts"), "leads out");
    if (flink) {
        REFUSED(net_line(vm, "dns-hosts=flink"), "link");
        REFUSED(net_line(vm, "capture=flink"), "");
        REFUSED(wav_line(vm, "flink"), "");
        CHECK(size_of("out" SEP "hosts") == 26, "out/hosts untouched");
    } else printf("note: the link to a file is left out (mklink refused)\n");
    REFUSED(net_line(vm, "capture=nowhere/x.pcap"), "folder");

    /* what has to go on working */
    WORKS(net_line(vm, "capture=a.pcap"), "vm" SEP "a.pcap");
    WORKS(net_line(vm, "capture=a.pcap"), "vm" SEP "a.pcap");                 /* its own file again */
    WORKS(net_line(vm, "capture=in/b.pcap"), "vm" SEP "in" SEP "b.pcap");
    WORKS(net_line(vm, "capture=leadin/c.pcap"), "vm" SEP "in" SEP "c.pcap"); /* a link that stays inside */
    WORKS(net_line(vml, "capture=in/d.pcap"), "vm" SEP "in" SEP "d.pcap");    /* the VM's folder reached through a link */
    WORKS(net_line("vmlink", "capture=e.pcap"), "vm" SEP "e.pcap");           /* ... and by a relative path */
    put("vm" SEP "in" SEP "hosts", "192.0.2.8 inside.example\n");
    CHECK(net_line(vml, "dns-hosts=in/hosts"), "a hosts file inside: %s", err);
    WORKS(net_line(vm, "dns-log=in/dns.log"), "vm" SEP "in" SEP "dns.log");
    WORKS(wav_line(vm, "in/s.wav"), "vm" SEP "in" SEP "s.wav");
    if (!chdir("vm")) {
        WORKS(net_line("", "capture=in/f.pcap"), "in" SEP "f.pcap");          /* -config vm.cfg in the VM's folder */
        WORKS(net_line("", "capture=-g.pcap"), "-g.pcap");
        REFUSED(net_line("", "capture=lead/victim"), "leads out");
        if (chdir(top)) return 2;
    }
    KEPT("out" SEP "victim");
    mkdir("k\xc3\xa4n \xe6\x97\xa5", 0700); mkdir("k\xc3\xa4n \xe6\x97\xa5" SEP "l\xc3\xb6k", 0700);
    WORKS(net_line("k\xc3\xa4n \xe6\x97\xa5", "capture=l\xc3\xb6k/\xc3\xa5.pcap"), "k\xc3\xa4n \xe6\x97\xa5" SEP "l\xc3\xb6k" SEP "\xc3\xa5.pcap");

    /* a folder path that would be cut at its comma, inside -net's value */
    mkdir("out" SEP "victim,x", 0700);
    REFUSED(net_line("out" SEP "victim,x", "capture=y.pcap"), "comma");
    KEPT("out" SEP "victim");

    /* a path the user gives on the command line is the user's */
    HostFile h;
    uint64_t t;
    CHECK(host_capture_create("vm" SEP "lead" SEP "cli.pcap", 0, &h, &t, err, sizeof err), "a path not from vm.cfg: %s", err);
    host_close(h);

#ifdef _WIN32
    /* longer than MAX_PATH, and names Win32 would read as something else */
    char part[101], rel[400];
    static WCHAR w[1200];
    memset(part, 'p', 100); part[100] = 0;
    snprintf(rel, sizeof rel, "\\\\?\\%s\\%s", vm, part);
    if (MultiByteToWideChar(CP_ACP, 0, rel, -1, w, 1200)) {
        static WCHAR one[102];   /* "\\ppp..." */
        wcscpy(one, w + wcslen(w) - 101);
        for (int i = 0; i < 3; i++) { if (i) wcscat(w, one); CreateDirectoryW(w, NULL); }
        snprintf(rel, sizeof rel, "capture=%s/%s/%s/long.pcap", part, part, part);
        int ok = net_line(vm, rel);
        wcscat(w, L"\\long.pcap");
        if (!ok && GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
            wine_long = 1;   /* Wine's GetFinalPathNameByHandleW() ends near MAX_PATH: refused, as it must be */
        else CHECK(ok && GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES, "a path of %d characters: %s", (int)wcslen(w), err);
    }
    REFUSED(net_line(vm, "capture=in/NUL"), "not a file name");
    REFUSED(net_line(vm, "capture=in/x.pcap."), "not a file name");
    REFUSED(net_line(vm, "capture=in/.../x.pcap"), "not a file name");
#endif

    if (fails) { printf("%d of %d checks FAILED\n", fails, checks); return 1; }
    printf("%d checks%s%s\n", checks, flink ? "" : " (no link to a file)", wine_long ? " (a path over MAX_PATH not checked: Wine cannot tell where it is)" : "");
    return 0;
}
