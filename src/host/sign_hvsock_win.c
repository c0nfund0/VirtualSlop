/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
/*
 * sign_hvsock_win.c - the HCS engine's module signing service (ctl/
 * sign_svc.h) on a Hyper-V socket: vslop listens on service port
 * HCS_PORT_SIGN, bound to the one VM's id (only that VM can connect), for
 * a Linux guest with Secure Boot. The guest's vslop-sign-file (DKMS's
 * sign_file) sends a module's SHA-256 digest; the VM's module signing key
 * (core/sign_key.h: in the host's TPM, or the "file" key) signs it and the
 * answer carries the PKCS#7 the module's signature trailer needs; the
 * guest also fetches the key's certificate (the one in its MokList).
 *
 * The guest is untrusted: sgn_serve() bounds every request (sign_svc.h);
 * one connection at a time, a receive timeout of SH_RECV_MS, at most one
 * new connection every SH_RECONNECT_MS. The key is used on this thread
 * only, never under the device lock (a TPM signature takes tens of ms).
 *
 * Threads: the accept thread here; start and stop on hcs_run()'s thread.
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include "host/hcs_win.h"
#include "core/base.h"
#include "core/hcs_doc.h"
#include "core/sign_key.h"
#include "ctl/sign_svc.h"

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")
#endif

#define SH_AF_HYPERV 34
#define SH_HV_PROTOCOL_RAW 1
typedef struct {
    ADDRESS_FAMILY Family;
    USHORT Reserved;
    GUID VmId;
    GUID ServiceId;
} ShSockaddrHv;
#define SH_RECONNECT_MS 250u
#define SH_RECV_MS      10000u
typedef char sh_port_is_the_guests[HCS_PORT_SIGN == SGN_PORT ? 1 : -1];

static struct {
    SOCKET ls;
    HANDLE thread;
    volatile atom_t stop;
    SignKey *key;
    unsigned signed_n;
} sh = { INVALID_SOCKET, NULL, 0, NULL, 0 };

static int sh_cert(void *ctx, const uint8_t **der, size_t *n)
{
    char err[300];
    SignKey *k = (SignKey *)ctx;
    return k->ops->cert(k, der, n, err, sizeof err);
}
static int sh_sign(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t cap, size_t *n)
{
    char err[300];
    SignKey *k = (SignKey *)ctx;
    if (!k->ops->sign_sha256(k, digest, sig, cap, n, err, sizeof err)) {
        vlog(LOG_WARN, "-engine hcs: signing a module for the guest: %s", err);
        return 0;
    }
    sh.signed_n++;
    return 1;
}
static int sh_read(void *io, void *p, size_t n)
{
    SOCKET s = *(SOCKET *)io;
    char *b = (char *)p;
    while (n) {
        int k = recv(s, b, n > 65536 ? 65536 : (int)n, 0);
        if (k <= 0) return 0;
        b += k;
        n -= (size_t)k;
    }
    return 1;
}
static int sh_write(void *io, const void *p, size_t n)
{
    SOCKET s = *(SOCKET *)io;
    const char *b = (const char *)p;
    while (n) {
        int k = send(s, b, n > 65536 ? 65536 : (int)n, 0);
        if (k <= 0) return 0;
        b += k;
        n -= (size_t)k;
    }
    return 1;
}

static DWORD WINAPI sh_thread(void *arg)
{
    (void)arg;
    SgnSigner sg = { sh_cert, sh_sign, sh.key };
    while (!ATOM_LOAD(&sh.stop)) {
        SOCKET c = accept(sh.ls, NULL, NULL);
        if (c == INVALID_SOCKET) {
            if (ATOM_LOAD(&sh.stop)) break;   /* sign_hvsock_stop() closed the listener */
            Sleep(SH_RECONNECT_MS);
            continue;
        }
        DWORD to = SH_RECV_MS;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof to);
        SgnIo io = { sh_read, sh_write, &c };
        unsigned before = sh.signed_n;
        int n = sgn_serve(&io, &sg);
        log_debug("hcs", "hcs: the guest's signing request(s): %d answered, %u signed", n, sh.signed_n - before);
        closesocket(c);
        Sleep(SH_RECONNECT_MS);
    }
    return 0;
}

int sign_hvsock_start(const wchar_t *vm_id, SignKey *key)
{
    wchar_t braced[48];
    GUID vm;
    if (!key || sh.thread) return 0;
    _snwprintf(braced, 47, L"{%ls}", vm_id);
    braced[47] = 0;
    if (FAILED(CLSIDFromString(braced, &vm))) return 0;
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) return 0;
    SOCKET s = socket(SH_AF_HYPERV, SOCK_STREAM, SH_HV_PROTOCOL_RAW);
    ShSockaddrHv a;
    memset(&a, 0, sizeof a);
    a.Family = SH_AF_HYPERV;
    a.VmId = vm;   /* only this VM can connect */
    a.ServiceId.Data1 = HCS_PORT_SIGN;
    a.ServiceId.Data2 = 0xfacb;
    a.ServiceId.Data3 = 0x11e6;
    static const uint8_t d4[8] = { 0xbd, 0x58, 0x64, 0x00, 0x6a, 0x79, 0x86, 0xd3 };
    memcpy(a.ServiceId.Data4, d4, 8);
    if (s == INVALID_SOCKET || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1)) {
        vlog(LOG_WARN, "-engine hcs: the module signing service cannot listen on its Hyper-V socket (error %d): the "
                       "guest's DKMS cannot sign modules through the host", WSAGetLastError());
        if (s != INVALID_SOCKET) closesocket(s);
        WSACleanup();
        return 0;
    }
    sh.ls = s;
    sh.key = key;
    ATOM_XCHG(&sh.stop, 0);
    sh.thread = CreateThread(NULL, 0, sh_thread, NULL, 0, NULL);
    if (!sh.thread) {
        closesocket(s);
        sh.ls = INVALID_SOCKET;
        sh.key = NULL;
        WSACleanup();
        return 0;
    }
    return 1;
}

void sign_hvsock_stop(void)
{
    if (!sh.thread) return;
    ATOM_XCHG(&sh.stop, 1);
    closesocket(sh.ls);   /* accept() returns; a connection being served ends at its receive timeout at the latest */
    sh.ls = INVALID_SOCKET;
    if (WaitForSingleObject(sh.thread, SH_RECV_MS + 2000) == WAIT_OBJECT_0) {
        CloseHandle(sh.thread);
        sh.thread = NULL;
        sh.key = NULL;   /* the caller closes it */
        WSACleanup();    /* not while the thread may still use its socket */
    }
    if (sh.signed_n) vlog(LOG_NOTE, "-engine hcs: %u module(s) signed for the guest", sh.signed_n);
}

int sign_hvsock_running(void) { return sh.thread != NULL; }
