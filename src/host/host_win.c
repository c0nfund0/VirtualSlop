/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include "core/vslop_core.h"
/*
 * host_win.c - control.h's host contract on Windows: blocking listening
 * sockets (Winsock), a thread, secure random bytes (BCryptGenRandom). For
 * the control port and COM1 over TCP (serial_tcp.h), the host-address
 * test of -net user,nohost (net_nohost.h), and a thread and an event for the NAT's sender thread (net_user.h). Included by vslop.c,
 * and by tests/test_control_net.c's Windows build (run under Wine by
 * tests/test_control_net.sh) so the same code is tested without WHP.
 * Needs <winsock2.h>, <windows.h> and <bcrypt.h> included first; link
 * ws2_32 and bcrypt.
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
