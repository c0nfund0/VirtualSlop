/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600   /* CancelIoEx (Vista and later) */
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <winternl.h>
#include "core/vslop_core.h"
#include "core/vslop_config.h"   /* cfg_confined() */
#include "dev/dev_virtiofs.h"    /* hfs_name_ok_host() */
#include "net/net_dnsctl.h"
#include "host/win_acl.h"
/*
 * host_win.c - control.h's host contract on Windows: blocking listening
 * sockets (Winsock), named pipes (pipe:NAME), a thread, secure random
 * bytes (BCryptGenRandom). For the control port and COM1 over TCP or a
 * pipe (serial_tcp.h), the host-address
 * test of -net user,nohost (net_nohost.h), and a thread and an event for the NAT's sender thread (net_user.h). Included by vslop.c,
 * and by tests/test_control_net.c's Windows build (run under Wine by
 * tests/test_control_net.sh) so the same code is tested without WHP.
 * Needs <winsock2.h>, <windows.h> and <bcrypt.h> included first; link
 * ws2_32, bcrypt and advapi32.
 */

intptr_t host_listen(uint32_t ip, uint16_t port)
{
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1;   /* counted: fine to call again */
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;
    BOOL one = TRUE;   /* no other program may bind the same port and take the connections */
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 1) != 0) { closesocket(s); return -1; }
    return (intptr_t)s;
}
intptr_t host_accept(intptr_t ls)
{
    SOCKET s = accept((SOCKET)ls, NULL, NULL);
    if (s == INVALID_SOCKET) return -1;
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
    return (intptr_t)s;
}
int host_peer_addr(intptr_t s, uint32_t *ip)   /* control.h's contract */
{
    struct sockaddr_in a;
    int l = sizeof a;
    if (getpeername((SOCKET)s, (struct sockaddr *)&a, &l) != 0 || l < (int)sizeof a || a.sin_family != AF_INET) return 0;
    *ip = ntohl(a.sin_addr.s_addr);
    return 1;
}
int host_recv_wait(intptr_t s, void *p, int n, int ms)
{
    fd_set r;
    FD_ZERO(&r);
    FD_SET((SOCKET)s, &r);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    int k = select(0, &r, NULL, NULL, &tv);
    if (k == 0) return -1;
    if (k < 0) return 0;
    k = recv((SOCKET)s, (char *)p, n, 0);
    return k > 0 ? k : 0;
}
/* net/usbip.h: a blocking TCP connection, made within ms (non-blocking
 * connect() and select(), then back to blocking). */
intptr_t host_tcp_connect_wait(uint32_t ip, uint16_t port, int ms)
{
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1;   /* counted: fine to call again */
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;
    u_long nb = 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    if (ioctlsocket(s, FIONBIO, &nb) != 0) { closesocket(s); return -1; }
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        fd_set wr, ex;
        FD_ZERO(&wr); FD_ZERO(&ex);
        FD_SET(s, &wr); FD_SET(s, &ex);
        struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
        if (WSAGetLastError() != WSAEWOULDBLOCK || select(0, NULL, &wr, &ex, &tv) != 1 || !FD_ISSET(s, &wr)) {
            closesocket(s); return -1;
        }
    }
    nb = 0;
    if (ioctlsocket(s, FIONBIO, &nb) != 0) { closesocket(s); return -1; }
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
    return (intptr_t)s;
}
int host_send_all(intptr_t s, const void *p, size_t n)
{
    const char *b = (const char *)p;
    while (n) {
        int k = send((SOCKET)s, b, n > 0x40000000 ? 0x40000000 : (int)n, 0);
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}
/* ---- pipe:NAME (control.h): \\.\pipe\vslop-NAME, one instance, for one
 * client at a time. Access list as attach_win.h's: SYSTEM, the
 * Administrators and the owner - host_pipe_owner (a SID string, vslop.c
 * sets it from -attach-owner) or the user vslop runs as.
 * FILE_FLAG_FIRST_PIPE_INSTANCE: a name another process already holds is
 * refused, never shared; PIPE_REJECT_REMOTE_CLIENTS: this machine only.
 * Overlapped I/O, so a read can wait with a time limit; a pipe is used by
 * its listener's thread only. */
const char *host_pipe_owner;
typedef struct { HANDLE h, rev, wev; } HostPipe;
static int host_pipe_security(SECURITY_ATTRIBUTES *sa, PSECURITY_DESCRIPTOR *sd, char *err, size_t errn)
{
    wchar_t owner[200];
    if (host_pipe_owner) {
        PSID sid = NULL;
        if (MultiByteToWideChar(CP_UTF8, 0, host_pipe_owner, -1, owner, 200) <= 0 ||
            wcsncmp(owner, L"S-1-", 4) || !ConvertStringSidToSidW(owner, &sid)) {
            snprintf(err, errn, "-attach-owner: not a SID (S-1-...)");
            return 0;
        }
        LocalFree(sid);
    } else {
        HANDLE tok;
        union { TOKEN_USER tu; uint8_t b[256]; } u;
        DWORD n = 0;
        wchar_t *str = NULL;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) { snprintf(err, errn, "cannot read this process's user"); return 0; }
        int ok = GetTokenInformation(tok, TokenUser, &u, sizeof u, &n) && ConvertSidToStringSidW(u.tu.User.Sid, &str);
        CloseHandle(tok);
        if (!ok) { snprintf(err, errn, "cannot read this process's user"); return 0; }
        wcsncpy(owner, str, 199); owner[199] = 0;
        LocalFree(str);
    }
    wchar_t sddl[320];
    _snwprintf(sddl, 319, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;%ls)", owner);
    sddl[319] = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, sd, NULL)) {
        snprintf(err, errn, "cannot build the access list (%lu)", GetLastError());
        return 0;
    }
    sa->nLength = sizeof *sa;
    sa->lpSecurityDescriptor = *sd;
    sa->bInheritHandle = FALSE;
    return 1;
}
intptr_t host_local_listen(const char *name, char *where, size_t wn, char *err, size_t errn)
{
    if (ctl_pipe_name_ok(name) != 1) { snprintf(err, errn, "NAME: 1 to 64 of letters, digits, - _ . (no paths on Windows)"); return -1; }
    SECURITY_ATTRIBUTES sa;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!host_pipe_security(&sa, &sd, err, errn)) return -1;
    wchar_t pn[96];
    _snwprintf(pn, 95, L"\\\\.\\pipe\\vslop-%hs", name);
    pn[95] = 0;
    snprintf(where, wn, "\\\\.\\pipe\\vslop-%s", name);
    HostPipe *p = (HostPipe *)calloc(1, sizeof *p);
    if (!p) { LocalFree(sd); snprintf(err, errn, "out of memory"); return -1; }
    p->h = CreateNamedPipeW(pn, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            1, 65536, 65536, 0, &sa);
    DWORD e = GetLastError();
    LocalFree(sd);
    if (p->h == INVALID_HANDLE_VALUE) {
        snprintf(err, errn, "cannot make %s (%lu%s)", where, e, e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY ? ": in use by another process" : "");
        free(p);
        return -1;
    }
    p->rev = CreateEventA(NULL, TRUE, FALSE, NULL);
    p->wev = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!p->rev || !p->wev) { snprintf(err, errn, "no event"); CloseHandle(p->h); free(p); return -1; }
    return (intptr_t)p;
}
intptr_t host_local_accept(intptr_t ls)
{
    HostPipe *p = (HostPipe *)ls;
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = p->rev;
    ResetEvent(p->rev);
    if (ConnectNamedPipe(p->h, &o)) return ls;
    DWORD e = GetLastError(), n;
    if (e == ERROR_PIPE_CONNECTED) return ls;
    if (e == ERROR_IO_PENDING && GetOverlappedResult(p->h, &o, &n, TRUE)) return ls;
    DisconnectNamedPipe(p->h);   /* e.g. ERROR_NO_DATA: a client came and went */
    return -1;
}
int host_local_recv_wait(intptr_t c, void *buf, int n, int ms)
{
    HostPipe *p = (HostPipe *)c;
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = p->rev;
    ResetEvent(p->rev);
    DWORD got = 0;
    if (ReadFile(p->h, buf, (DWORD)n, &got, &o)) return got ? (int)got : 0;
    if (GetLastError() != ERROR_IO_PENDING) return 0;   /* gone (ERROR_BROKEN_PIPE) */
    if (WaitForSingleObject(p->rev, (DWORD)(ms < 0 ? 0 : ms)) != WAIT_OBJECT_0) {
        CancelIoEx(p->h, &o);
        if (GetOverlappedResult(p->h, &o, &got, TRUE)) return got ? (int)got : 0;   /* came in meanwhile */
        return GetLastError() == ERROR_OPERATION_ABORTED ? -1 : 0;
    }
    if (!GetOverlappedResult(p->h, &o, &got, FALSE)) return 0;
    return got ? (int)got : 0;
}
int host_local_send_all(intptr_t c, const void *buf, size_t n)
{
    HostPipe *p = (HostPipe *)c;
    const char *b = (const char *)buf;
    while (n) {
        OVERLAPPED o;
        memset(&o, 0, sizeof o);
        o.hEvent = p->wev;
        ResetEvent(p->wev);
        DWORD k = 0, want = n > 0x10000 ? 0x10000 : (DWORD)n;
        if (!WriteFile(p->h, b, want, &k, &o)) {
            if (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(p->h, &o, &k, TRUE)) return 0;
        }
        if (!k) return 0;
        b += k; n -= k;
    }
    return 1;
}
/* Before the pipe is cut, give the client up to a second to read what was
 * sent last and close its end (after a disconnect it could read nothing). */
void host_local_close(intptr_t c)
{
    HostPipe *p = (HostPipe *)c;
    char b[512];
    for (int i = 0; i < 10; i++) if (host_local_recv_wait(c, b, (int)sizeof b, 100) == 0) break;
    DisconnectNamedPipe(p->h);
}
typedef struct { void (*fn)(void *); void *arg; } HostThread;
static DWORD WINAPI host_thread_main(LPVOID p)
{
    HostThread t = *(HostThread *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}
int host_thread(void (*fn)(void *), void *arg)
{
    HostThread *t = (HostThread *)malloc(sizeof *t);
    if (!t) return 0;
    t->fn = fn; t->arg = arg;
    HANDLE h = CreateThread(NULL, 0, host_thread_main, t, 0, NULL);
    if (!h) { free(t); return 0; }
    CloseHandle(h);
    return 1;
}
/* An event for the NAT's sender thread (vslop_core.h's contract): an
 * auto-reset event stays set until one wait returns because of it. */
void *host_event_new(void) { return CreateEventA(NULL, FALSE, FALSE, NULL); }
void host_event_set(void *e) { SetEvent((HANDLE)e); }
void host_event_wait(void *e, uint32_t ms) { WaitForSingleObject((HANDLE)e, ms); }
int host_random(void *p, size_t n)
{
    return BCryptGenRandom(NULL, (PUCHAR)p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
}
/* -net user,nohost (net_nohost.h): is ip one of this host's own addresses?
 * Winsock answers: binding a socket to an address works only if the
 * address is local. 1 = local, 0 = not, -1 = cannot tell (no socket). */
int host_addr_is_local(uint32_t ip)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = 0;
    /* WSAEINVAL: what Wine gives for a foreign address (a new socket cannot
     * be "already bound", the other meaning of WSAEINVAL) */
    int r = bind(s, (struct sockaddr *)&a, sizeof a) == 0 ? 1 :
            (WSAGetLastError() == WSAEADDRNOTAVAIL || WSAGetLastError() == WSAEINVAL) ? 0 : -1;
    closesocket(s);
    return r;
}

/* IPv6 (base.h): the routing table's answer through a connected UDP
 * socket (nothing is sent), as host_posix.c asks it. */
int host_addr6_check(const uint8_t ip[16])
{
    SOCKET s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
    struct sockaddr_in6 a, me;
    int ml = sizeof me, r;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6; memcpy(&a.sin6_addr, ip, 16); a.sin6_port = htons(9);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = WSAGetLastError();
        r = e == WSAENETUNREACH || e == WSAEHOSTUNREACH || e == WSAEADDRNOTAVAIL ? NH6_NOROUTE : -1;
    } else if (getsockname(s, (struct sockaddr *)&me, &ml) != 0 || me.sin6_family != AF_INET6) r = -1;
    else if (!memcmp(&me.sin6_addr, ip, 16)) r = NH6_LOCAL;
    else r = !memcmp(&me.sin6_addr, ip, 8) ? NH6_LAN : 0;
    closesocket(s);
    return r;
}

/* The -tpm state file (review D24): SYSTEM, Administrators, this user and
 * -attach-owner only (win_acl.h). 1 = done. */
int host_file_private(const char *path)
{
    wchar_t w[MAX_PATH + 8];
    if (!wacl_wpath(path, w, MAX_PATH + 8)) return 0;
    DWORD e = wacl_make_private(w, host_pipe_owner, 0);
    if (e) SetLastError(e);
    return e == 0;
}

#ifndef FILE_OPEN
#define FILE_OPEN 1
#endif
#ifndef FILE_CREATE
#define FILE_CREATE 2
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_DELETE_ON_CLOSE
#define FILE_DELETE_ON_CLOSE 0x00001000
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef OBJ_CASE_INSENSITIVE
#define OBJ_CASE_INSENSITIVE 0x00000040
#endif

/* Files named in vm.cfg (cfg_confined(), core/vslop_config.h), SEC-015:
 * the file's folder is opened once, links and junctions followed; where
 * that handle really is has to be inside where the VM's folder really is
 * (which may itself be reached through links: the user named it); and the
 * file is opened relative to the same handle (NtCreateFile()), so what was
 * checked is what is used. */
typedef LONG (NTAPI *HcfNtCreateFile)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG,
                                      ULONG, PVOID, ULONG);
typedef ULONG (NTAPI *HcfNtError)(LONG);
/* the bare name in folder d; *e: the Win32 error (INVALID_HANDLE_VALUE) */
static HANDLE hcf_open(HANDLE d, const wchar_t *name, ACCESS_MASK acc, ULONG share, ULONG disp, ULONG opts, DWORD *e)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    HcfNtCreateFile create = nt ? (HcfNtCreateFile)(void (*)(void))GetProcAddress(nt, "NtCreateFile") : NULL;
    HcfNtError why = nt ? (HcfNtError)(void (*)(void))GetProcAddress(nt, "RtlNtStatusToDosError") : NULL;
    if (!create || !why) { *e = ERROR_PROC_NOT_FOUND; return INVALID_HANDLE_VALUE; }
    UNICODE_STRING us;
    us.Length = us.MaximumLength = (USHORT)(wcslen(name) * sizeof(wchar_t));
    us.Buffer = (PWSTR)name;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, d, NULL);
    IO_STATUS_BLOCK io;
    HANDLE h = NULL;
    LONG st = create(&h, acc | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, share, disp,
                     opts | FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    *e = st < 0 ? why(st) : 0;
    return st < 0 ? INVALID_HANDLE_VALUE : h;
}
static wchar_t *hcf_final(HANDLE h, DWORD how)   /* where h really is; NULL = cannot tell */
{
    wchar_t *w = (wchar_t *)malloc(32768 * sizeof *w);
    DWORD n = w ? GetFinalPathNameByHandleW(h, w, 32768, how) : 0;
    if (n > 0 && n < 32768) return w;
    free(w);
    return NULL;
}
/* Is what h has open inside folder base? Both names from the same query,
 * so they are compared as they are. The later queries are for a drive with
 * no DOS name, and a share whose upper folders cannot be read. 1 yes,
 * 0 no, -1 Windows gives no name to tell by. */
static int hcf_inside(HANDLE base, HANDLE h)
{
    static const DWORD how[] = { FILE_NAME_NORMALIZED | VOLUME_NAME_DOS, FILE_NAME_NORMALIZED | VOLUME_NAME_NT, FILE_NAME_OPENED | VOLUME_NAME_NT };
    int in = -1;
    for (int i = 0; i < 3 && in < 0; i++) {
        wchar_t *b = hcf_final(base, how[i]), *p = b ? hcf_final(h, how[i]) : NULL;
        if (p) {
            size_t n = wcslen(b);
            while (n && b[n - 1] == L'\\') n--;   /* a drive's root ends in one */
            in = n && !wcsncmp(p, b, n) && (!p[n] || p[n] == L'\\');
        }
        free(b); free(p);
    }
    return in;
}
static HANDLE hcf_open_dir(const wchar_t *p)
{
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    wchar_t *full = NULL;
    if (wcslen(p) >= MAX_PATH - 12 && wcsncmp(p, L"\\\\?\\", 4)) {   /* longer than Win32 takes as it is: the \\?\ form */
        DWORD n = GetFullPathNameW(p, 0, NULL, NULL);
        full = n ? (wchar_t *)malloc((n + 8) * sizeof *full) : NULL;
        if (full) {
            int unc = p[0] == L'\\' && p[1] == L'\\';
            wcscpy(full, unc ? L"\\\\?\\UNC" : L"\\\\?\\");   /* \\srv\share: its second '\' stays */
            size_t at = wcslen(full);
            DWORD k = GetFullPathNameW(p, n, full + at, NULL);
            if (!k || k >= n) { free(full); full = NULL; }
            else if (unc) memmove(full + at, full + at + 1, k * sizeof *full);
        }
    }
    HANDLE h = CreateFileW(full ? full : p, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(full);
    return h;
}
/* The folder of such a file, its bare name into leaf (256). *vm (may be
 * NULL): the VM's folder, open too. INVALID_HANDLE_VALUE with err. */
static HANDLE hcf_folder(const char *path, wchar_t *leaf, HANDLE *vm, char *err, size_t errn)
{
    size_t dl = 0, len = strlen(path);
    HANDLE base = INVALID_HANDLE_VALUE, d = INVALID_HANDLE_VALUE;
    wchar_t *w = len < 32000 ? (wchar_t *)malloc((len + 8) * sizeof *w) : NULL;
    if (!w || !cfg_confined(path, &dl)) { free(w); snprintf(err, errn, "%s: path too long", path); return d; }
    int n = dl ? MultiByteToWideChar(CP_ACP, 0, path, (int)dl, w, (int)len) : 0, bad = dl && !n, nleaf = 0, sub = 0;
    if (!n || w[n - 1] == L':') w[n++] = L'.';   /* the working folder ("C:": of that drive) */
    w[n] = 0;
    if (!bad) base = hcf_open_dir(w);
    DWORD e = base == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    /* the parts after it, each a name Windows keeps as it is */
    for (const char *p = path + dl; !bad && *p; ) {
        size_t k = strcspn(p, "/\\");
        const char *next = p + k + (p[k] != 0);
        if (k && !(k == 1 && p[0] == '.')) {
            if (nleaf) {   /* the one before was a folder */
                if (w[n - 1] != L'\\') w[n++] = L'\\';
                wcscpy(w + n, leaf);
                n += nleaf;
                sub = 1;
            }
            nleaf = k < 256 && hfs_name_ok_host(p, k) ? MultiByteToWideChar(CP_ACP, 0, p, (int)k, leaf, 255) : 0;
            if (nleaf <= 0) bad = 1; else leaf[nleaf] = 0;
        }
        if (!*next && p[k]) bad = 1;   /* ends in a separator: a folder */
        p = next;
    }
    if (bad || !nleaf) snprintf(err, errn, "%s: not a file name Windows can keep", path);
    else if (base != INVALID_HANDLE_VALUE) {
        d = sub ? hcf_open_dir(w) : base;
        if (d == INVALID_HANDLE_VALUE) e = GetLastError();
        else {
            int in = sub ? hcf_inside(base, d) : 1;
            if (in != 1) {
                CloseHandle(d);
                d = INVALID_HANDLE_VALUE;
                snprintf(err, errn, in ? "%s: cannot tell where its folder really is; not used" :
                         "%s: a link in the VM's folder leads out of it; a VM file names only files in its own folder", path);
                e = 0;
            }
        }
    }
    if (e) snprintf(err, errn, "%s: its folder cannot be opened (error %lu)", path, (unsigned long)e);
    free(w);
    if (d != INVALID_HANDLE_VALUE && vm) *vm = base;
    else if (base != INVALID_HANDLE_VALUE && base != d) CloseHandle(base);
    return d;
}
/* Links are followed here (OneDrive's files are reparse points too), and
 * the file opened has to be in the VM's folder. */
int host_confined_read(const char *path, HostFile *f, char *err, size_t errn)
{
    wchar_t leaf[256];
    HANDLE vm = NULL, d = hcf_folder(path, leaf, &vm, err, errn);
    if (d == INVALID_HANDLE_VALUE) return 0;
    DWORD e;
    HANDLE h = hcf_open(d, leaf, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, 0, &e);
    if (h == INVALID_HANDLE_VALUE) snprintf(err, errn, "%s: cannot open it (error %lu)", path, (unsigned long)e);
    else if (GetFileType(h) != FILE_TYPE_DISK || hcf_inside(vm, h) != 1) {
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        snprintf(err, errn, "%s: is a link that leads out of the VM's folder; not followed", path);
    }
    if (vm != d) CloseHandle(vm);
    CloseHandle(d);
    if (h == INVALID_HANDLE_VALUE) return 0;
    *f = h;
    return 1;
}

/* capture= (net/net_pcap.h net_cap_create): a new file (CREATE_NEW: an
 * existing name, link or not, is never opened that way), this user only;
 * with reuse, an existing one only if it is a plain file with one link
 * (no reparse point: opened as itself, not followed), then emptied. One
 * named in vm.cfg is made in the VM's folder (above). */
int host_capture_create(const char *path, int reuse, HostFile *f, uint64_t *epoch_us, char *err, size_t errn)
{
    const DWORD rw = GENERIC_READ | GENERIC_WRITE;
    wchar_t w[MAX_PATH + 8];   /* the path, or the name in folder d */
    HANDLE d = NULL, h;
    DWORD e = 0;
    if (cfg_confined(path, NULL)) {
        if ((d = hcf_folder(path, w, NULL, err, errn)) == INVALID_HANDLE_VALUE) return 0;
    } else if (!MultiByteToWideChar(CP_ACP, 0, path, -1, w, MAX_PATH + 8)) { snprintf(err, errn, "%s: path too long", path); return 0; }
    if (d) h = hcf_open(d, w, rw | READ_CONTROL | WRITE_DAC, FILE_SHARE_READ, FILE_CREATE, FILE_OPEN_REPARSE_POINT, &e);
    else {
        h = CreateFileW(w, rw, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    }
    int made = h != INVALID_HANDLE_VALUE;
    if (!made && reuse && (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS)) {
        if (d) h = hcf_open(d, w, rw, FILE_SHARE_READ, FILE_OPEN, FILE_OPEN_REPARSE_POINT, &e);
        else h = CreateFileW(w, rw, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        BY_HANDLE_FILE_INFORMATION bi;
        if (h != INVALID_HANDLE_VALUE && (!GetFileInformationByHandle(h, &bi) || bi.nNumberOfLinks != 1 ||
            (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) ||
            GetFileType(h) != FILE_TYPE_DISK || (d && !hcf_inside(d, h)))) {   /* (Wine follows a Linux link) */
            CloseHandle(h);
            if (d) CloseHandle(d);
            snprintf(err, errn, "%s: exists and is not a plain file; not overwritten", path);
            return 0;
        }
        if (h != INVALID_HANDLE_VALUE && !SetEndOfFile(h)) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }   /* at offset 0: empty */
        if (!d || h != INVALID_HANDLE_VALUE) e = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    }
    if (h == INVALID_HANDLE_VALUE) {
        if (d) CloseHandle(d);
        snprintf(err, errn, "%s: %s", path, e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS ? "exists already" :
                 e == ERROR_PATH_NOT_FOUND ? "no such folder" : e == ERROR_ACCESS_DENIED ? "access denied" : "cannot create it");
        return 0;
    }
    if (made && (d ? wacl_make_private_h(h, host_pipe_owner) != 0 : !host_file_private(path))) {   /* fail closed: no capture readable by others */
        CloseHandle(h);
        if (!d) DeleteFileW(w);
        else if ((h = hcf_open(d, w, DELETE, 0, FILE_OPEN, FILE_OPEN_REPARSE_POINT | FILE_DELETE_ON_CLOSE, &e)) != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (d) CloseHandle(d);
        snprintf(err, errn, "%s: cannot make it private to this user", path);
        return 0;
    }
    if (d) CloseHandle(d);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;   /* 100 ns since 1601 */
    *epoch_us = t / 10u - 11644473600000000ull;
    *f = h;
    return 1;
}

/* ------------------------------------- internal networks (net/net_inet.h)
 * The network's folder: %LOCALAPPDATA%\vslop\net\NAME (the user's own
 * profile), each level made if missing and refused if it is not a plain
 * folder (a reparse point is never followed into); vslop\net and NAME get
 * the owner-only access list (win_acl.h; -attach-owner's SID too). */
#include "net/net_inet.h"
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
static int hin_dir1(const char *d, int priv, char *err, size_t errn)
{
    if (!CreateDirectoryA(d, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) { snprintf(err, errn, "cannot make %s", d); return 0; }
    DWORD a = GetFileAttributesA(d);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        snprintf(err, errn, "%s is not a plain folder", d);
        return 0;
    }
    wchar_t w[MAX_PATH + 8];
    DWORD e = 0;
    if (priv && (!wacl_wpath(d, w, MAX_PATH + 8) || (e = wacl_make_private(w, host_pipe_owner, 1)) != 0)) {
        snprintf(err, errn, "%s: cannot make it private to this user (error %lu)", d, (unsigned long)e);
        return 0;
    }
    return 1;
}
static int hin_dir(const char *name, char *out, size_t outn, char *err, size_t errn)
{
    char base[MAX_PATH];
    DWORD k = GetEnvironmentVariableA("LOCALAPPDATA", base, sizeof base);
    if (!k || k >= sizeof base) { snprintf(err, errn, "LOCALAPPDATA is not set"); return 0; }
    static const char *const sub[3] = { "vslop", "vslop\\net", NULL };
    for (int i = 0; i < 3; i++) {
        int n = sub[i] ? snprintf(out, outn, "%s\\%s", base, sub[i]) : snprintf(out, outn, "%s\\vslop\\net\\%s", base, name);
        if (n < 0 || (size_t)n >= outn) { snprintf(err, errn, "the folder's path is too long"); return 0; }
        if (!hin_dir1(out, i > 0, err, errn)) return 0;
    }
    return 1;
}
/* 127.0.0.1:port with SO_EXCLUSIVEADDRUSE: no other socket, of this user
 * or another, can bind it while this one is open (which is also how a
 * stale member file is told: its port binds). No "connection reset" from
 * a peer that is gone (SIO_UDP_CONNRESET off), not inherited, 1 MB
 * buffers. */
static intptr_t hin_bind(uint16_t port, uint16_t *got)
{
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return -1;   /* counted: fine to call again */
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1;
    SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    BOOL one = TRUE, off = FALSE;
    u_long nb = 1;
    DWORD ret = 0;
    struct sockaddr_in a;
    int al = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7F000001u); a.sin_port = htons(port);
    if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one) != 0 ||
        bind(s, (struct sockaddr *)&a, sizeof a) != 0 || getsockname(s, (struct sockaddr *)&a, &al) != 0 ||
        ioctlsocket(s, FIONBIO, &nb) != 0) {
        closesocket(s);
        return -1;
    }
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &ret, NULL, NULL);
    int b = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&b, sizeof b);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&b, sizeof b);
    *got = ntohs(a.sin_port);
    return (intptr_t)s;
}
static int hin_remove(const char *path) { return DeleteFileA(path) || GetLastError() == ERROR_FILE_NOT_FOUND; }
const InetHost host_inet = { hin_dir, hin_bind, hin_remove, host_file_private };

/* ------------------------------------------- bridged networking (net/net_bridge.h)
 * A TAP-Windows adapter (OpenVPN's tap-windows6 driver, NDIS 6), which the
 * owner installed and bridged with the LAN adapter. Its user-mode side, as
 * tap-windows.h defines it: the device \\.\Global\{GUID}.tap (GUID: the
 * adapter's NetCfgInstanceId, GetAdaptersAddresses()' AdapterName),
 * opened for overlapped I/O; TAP_WIN_IOCTL_SET_MEDIA_STATUS = 1 plugs the
 * cable in; then one Ethernet frame per ReadFile()/WriteFile(). One read
 * is kept pending and looked at without waiting; writes go through
 * BR_WSLOTS buffers, a frame with none free is dropped (never a wait).
 * GetAdaptersAddresses() is looked up at run time (iphlpapi.dll from
 * System32), so the programs linking this file need no new library. */
#include "net/net_bridge.h"
#include <iphlpapi.h>
#include <winioctl.h>   /* CTL_CODE */
#define BR_TAP_IOCTL(n) CTL_CODE(FILE_DEVICE_UNKNOWN, (n), METHOD_BUFFERED, FILE_ANY_ACCESS)
#define BR_TAP_SET_MEDIA_STATUS BR_TAP_IOCTL(6)
#define BR_WSLOTS 32
typedef struct {
    HANDLE h;
    OVERLAPPED rov;
    int rpending;
    uint8_t rbuf[BRIDGE_FRAME_MAX + 1];
    struct { OVERLAPPED ov; int busy; uint8_t buf[BRIDGE_FRAME_MAX]; } w[BR_WSLOTS];
} HbrTap;
typedef ULONG (WINAPI *HbrGaa)(ULONG, ULONG, PVOID, PIP_ADAPTER_ADDRESSES, PULONG);
/* NAME (the adapter's name in Network Connections, or {GUID}) to its GUID */
static int hbr_guid(const char *name, char *guid, size_t gn, char *err, size_t errn)
{
    HMODULE m = LoadLibraryExW(L"iphlpapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HbrGaa gaa = m ? (HbrGaa)(void (*)(void))GetProcAddress(m, "GetAdaptersAddresses") : NULL;
    if (!gaa) { snprintf(err, errn, "cannot list the network adapters (iphlpapi.dll)"); return 0; }
    wchar_t wn[BRIDGE_NAME_MAX + 1];
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wn, BRIDGE_NAME_MAX + 1)) { snprintf(err, errn, "a bad adapter name"); return 0; }
    ULONG len = 32768;
    IP_ADAPTER_ADDRESSES *a = NULL;
    ULONG r = ERROR_BUFFER_OVERFLOW;
    for (int tries = 0; tries < 4 && r == ERROR_BUFFER_OVERFLOW; tries++) {
        free(a);
        if (len > (8u << 20) || !(a = (IP_ADAPTER_ADDRESSES *)malloc(len))) { snprintf(err, errn, "out of memory listing the adapters"); return 0; }
        r = gaa(AF_UNSPEC, GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, a, &len);
    }
    int found = 0;
    if (r == NO_ERROR)
        for (IP_ADAPTER_ADDRESSES *p = a; p && !found; p = p->Next) {
            int match = name[0] == '{' ? p->AdapterName && !_stricmp(p->AdapterName, name) : p->FriendlyName && !_wcsicmp(p->FriendlyName, wn);
            if (match && p->AdapterName && strlen(p->AdapterName) < gn) { snprintf(guid, gn, "%s", p->AdapterName); found = 1; }
        }
    free(a);
    if (r != NO_ERROR) { snprintf(err, errn, "cannot list the network adapters (error %lu)", (unsigned long)r); return 0; }
    if (!found) snprintf(err, errn, "no network adapter of that name (Network Connections shows the names; docs/BRIDGED_NET.md)");
    return found;
}
static intptr_t hbr_open(const char *name, char *err, size_t errn)
{
    char guid[64], path[96];
    if (!hbr_guid(name, guid, sizeof guid, err, errn)) return -1;
    snprintf(path, sizeof path, "\\\\.\\Global\\%s.tap", guid);
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_SYSTEM | FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            snprintf(err, errn, "not a TAP-Windows adapter (install OpenVPN's tap-windows6 driver and bridge its adapter; docs/BRIDGED_NET.md)");
        else if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_BUSY)
            snprintf(err, errn, "the TAP adapter is in use by another program (another vslop, or OpenVPN)");
        else snprintf(err, errn, "cannot open the TAP adapter (error %lu)", (unsigned long)e);
        return -1;
    }
    HbrTap *t = (HbrTap *)calloc(1, sizeof *t);
    int ok = t != NULL;
    if (ok) {
        t->h = h;
        ok = (t->rov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)) != NULL;
        for (int i = 0; ok && i < BR_WSLOTS; i++) ok = (t->w[i].ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)) != NULL;
    }
    if (ok) {   /* the cable in: the adapter (and the bridge) see a link */
        ULONG on = 1;
        DWORD got = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.hEvent = t->rov.hEvent;
        ResetEvent(ov.hEvent);
        BOOL r = DeviceIoControl(h, BR_TAP_SET_MEDIA_STATUS, &on, sizeof on, &on, sizeof on, &got, &ov);
        if (!r && GetLastError() == ERROR_IO_PENDING) r = GetOverlappedResult(h, &ov, &got, TRUE);
        if (!r) { snprintf(err, errn, "the TAP adapter refused to connect (error %lu)", (unsigned long)GetLastError()); ok = 0; }
    } else snprintf(err, errn, "out of memory");
    if (!ok) {
        if (t) {
            if (t->rov.hEvent) CloseHandle(t->rov.hEvent);
            for (int i = 0; i < BR_WSLOTS; i++) if (t->w[i].ov.hEvent) CloseHandle(t->w[i].ov.hEvent);
            free(t);
        }
        CloseHandle(h);
        return -1;
    }
    return (intptr_t)t;
}
static int hbr_read(intptr_t hh, uint8_t *buf, uint32_t n)
{
    HbrTap *t = (HbrTap *)hh;
    if (!t->rpending) {
        ResetEvent(t->rov.hEvent);
        if (!ReadFile(t->h, t->rbuf, sizeof t->rbuf, NULL, &t->rov) && GetLastError() != ERROR_IO_PENDING) return -1;
        t->rpending = 1;   /* done at once or later: the result comes from GetOverlappedResult() */
    }
    DWORD got = 0;
    if (!GetOverlappedResult(t->h, &t->rov, &got, FALSE)) {
        DWORD e = GetLastError();
        if (e == ERROR_IO_INCOMPLETE) return 0;
        t->rpending = 0;
        return e == ERROR_MORE_DATA ? (int)n : -1;   /* longer than the buffer: the caller drops it */
    }
    t->rpending = 0;
    if (got > n) got = n;
    memcpy(buf, t->rbuf, got);
    return (int)got;
}
static int hbr_write(intptr_t hh, const uint8_t *f, uint32_t n)
{
    HbrTap *t = (HbrTap *)hh;
    if (n > BRIDGE_FRAME_MAX) return 0;
    for (int i = 0; i < BR_WSLOTS; i++) {
        if (t->w[i].busy) {
            DWORD got;
            if (!GetOverlappedResult(t->h, &t->w[i].ov, &got, FALSE) && GetLastError() == ERROR_IO_INCOMPLETE) continue;
            t->w[i].busy = 0;   /* done (a failed frame is just gone) */
        }
        memcpy(t->w[i].buf, f, n);
        ResetEvent(t->w[i].ov.hEvent);
        if (!WriteFile(t->h, t->w[i].buf, n, NULL, &t->w[i].ov)) {
            DWORD e = GetLastError();
            if (e != ERROR_IO_PENDING) return e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_INVALID_USER_BUFFER ? 0 : -1;
        }
        t->w[i].busy = 1;
        return 1;
    }
    return 0;   /* every buffer still in flight: dropped */
}
static void hbr_close(intptr_t hh)
{
    HbrTap *t = (HbrTap *)hh;
    CancelIo(t->h);
    DWORD got;
    if (t->rpending) GetOverlappedResult(t->h, &t->rov, &got, TRUE);
    for (int i = 0; i < BR_WSLOTS; i++) if (t->w[i].busy) GetOverlappedResult(t->h, &t->w[i].ov, &got, TRUE);
    CloseHandle(t->h);
    CloseHandle(t->rov.hEvent);
    for (int i = 0; i < BR_WSLOTS; i++) CloseHandle(t->w[i].ov.hEvent);
    free(t);
}
const BridgeHost host_bridge = { hbr_open, hbr_read, hbr_write, hbr_close };

/* ------------------------------------------- disk snapshots (disk/disk_snap.h) */
#include "disk/disk_snap.h"
static int hds_mkdir(const char *path) { return CreateDirectoryA(path, NULL) || GetLastError() == ERROR_ALREADY_EXISTS; }
static int hds_set_readonly(const char *path, int ro)
{
    DWORD a = GetFileAttributesA(path);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    DWORD b = ro ? a | FILE_ATTRIBUTE_READONLY : a & ~(DWORD)FILE_ATTRIBUTE_READONLY;
    if (!b) b = FILE_ATTRIBUTE_NORMAL;
    return a == b || SetFileAttributesA(path, b);
}
static int hds_remove(const char *path)
{
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return 1;
    hds_set_readonly(path, 0);   /* Windows refuses to delete a read-only file */
    return DeleteFileA(path) != 0;
}
static int hds_stamp(const char *path, uint64_t *mtime)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &d)) return 0;
    *mtime = ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32 | d.ftLastWriteTime.dwLowDateTime) + 1;   /* never 0 */
    return 1;
}
/* the final path (links and junctions followed) of an existing file or folder */
static int hds_canon(const char *path, char *out, size_t n)
{
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD k = GetFinalPathNameByHandleA(h, out, (DWORD)n, FILE_NAME_NORMALIZED);
    CloseHandle(h);
    return k > 0 && k < n;
}
static int hds_rename_dir(const char *from, const char *to) { return MoveFileExA(from, to, 0) != 0; }   /* no REPLACE_EXISTING */
static int hds_rmdir(const char *path) { return RemoveDirectoryA(path) != 0; }
/* `from` renamed over `to` (a read-only `to` made writable first: Windows
 * refuses to replace it), written through to the drive */
static int hds_replace(const char *from, const char *to)
{
    hds_set_readonly(to, 0);
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
const DsnapHost host_dsnap = { hds_mkdir, hds_remove, hds_set_readonly, hds_stamp, hds_canon, hds_rename_dir, hds_rmdir, hds_replace };
