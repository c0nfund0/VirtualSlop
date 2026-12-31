// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_inet_win.c - the Windows side of internal networks
 * (src/host/host_win.c's host_inet, net/net_inet.h), built with MinGW and
 * run under Wine by tests/test_net_inet.sh (INET_WINE=1 or when wine and
 * MinGW are there): the network's folder under %LOCALAPPDATA% (made,
 * a file where a folder should be refused, an invalid name never asked
 * for), the loopback socket (its own port, exclusive: a second bind of the
 * port refused - how a stale member file is told; frames between two
 * sockets; a send to a port nobody holds does not break the next
 * receive, SIO_UDP_CONNRESET), and removing a file.
 *
 *   test_net_inet_win.exe SCRATCH-AS-WINDOWS-PATH
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "net/net_inet.h"   /* -Isrc; linked with src/host/host_win.c */

/* host_win.c's openers of the files a vm.cfg names, not used here */
int cfg_confined(const char *path, size_t *dirlen) { (void)path; (void)dirlen; return 0; }
int hfs_name_ok_host(const char *s, size_t n) { (void)s; (void)n; return 0; }

int ctl_pipe_name_ok(const char *s) { (void)s; return 1; }   /* host_win.c's pipe code needs it; not used here */

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static struct sockaddr_in lo(uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7F000001u); a.sin_port = htons(port);
    return a;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: test_net_inet_win SCRATCH\n"); return 2; }
    SetEnvironmentVariableA("LOCALAPPDATA", argv[1]);
    char dir[1024], err[300];
    err[0] = 0;
    int ok = host_inet.dir("lab", dir, sizeof dir, err, sizeof err);
    CHECK(ok, "the folder: %s", err);
    char want[1100];
    snprintf(want, sizeof want, "%s\\vslop\\net\\lab", argv[1]);
    DWORD a = GetFileAttributesA(want);
    CHECK(ok && !strcmp(dir, want) && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY), "made at %s (%s)", want, dir);
    CHECK(host_inet.dir("lab", dir, sizeof dir, err, sizeof err), "again: the same folder (%s)", err);
    /* a file where the network's folder should be */
    char f[1100];
    snprintf(f, sizeof f, "%s\\vslop\\net\\afile", argv[1]);
    HANDLE h = CreateFileA(f, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(h != INVALID_HANDLE_VALUE, "make a file");
    CloseHandle(h);
    err[0] = 0;
    CHECK(!host_inet.dir("afile", dir, sizeof dir, err, sizeof err) && strstr(err, "not a plain folder"), "a file is refused: %s", err);
    CHECK(!host_inet.dir("lab", dir, 20, err, sizeof err) && strstr(err, "too long"), "no room: refused (%s)", err);
    /* sockets */
    uint16_t p1 = 0, p2 = 0, px = 0;
    intptr_t s1 = host_inet.bind_lo(0, &p1), s2 = host_inet.bind_lo(0, &p2);
    CHECK(s1 != -1 && s2 != -1 && p1 && p2 && p1 != p2, "two sockets on their own ports (%u, %u)", p1, p2);
    CHECK(host_inet.bind_lo(p1, &px) == -1, "the port again: refused (exclusive)");
    SOCKET r = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL one = TRUE;
    setsockopt(r, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in a1 = lo(p1), a2 = lo(p2), from;
    CHECK(bind(r, (struct sockaddr *)&a1, sizeof a1) != 0, "the port with SO_REUSEADDR: refused too");
    closesocket(r);
    /* a send to a port nobody holds (its "unreachable" must not end the next receive) */
    SOCKET g = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in ag = lo(0);
    int al = sizeof ag;
    bind(g, (struct sockaddr *)&ag, sizeof ag); getsockname(g, (struct sockaddr *)&ag, &al);
    uint16_t gone = ntohs(ag.sin_port);
    closesocket(g);
    sendto((SOCKET)s1, "x", 1, 0, (struct sockaddr *)&ag, sizeof ag);
    Sleep(50);
    char buf[64];
    int n = sendto((SOCKET)s2, "hello", 5, 0, (struct sockaddr *)&a1, sizeof a1);
    CHECK(n == 5, "send");
    Sleep(50);
    al = sizeof from;
    n = recvfrom((SOCKET)s1, buf, sizeof buf, 0, (struct sockaddr *)&from, &al);
    CHECK(n == 5 && !memcmp(buf, "hello", 5) && ntohs(from.sin_port) == p2 && ntohl(from.sin_addr.s_addr) == 0x7F000001u,
          "received from the other socket after a send to a gone port %u (n %d, error %d)", gone, n, n < 0 ? WSAGetLastError() : 0);
    al = sizeof from;
    n = recvfrom((SOCKET)s1, buf, sizeof buf, 0, (struct sockaddr *)&from, &al);
    CHECK(n < 0 && WSAGetLastError() == WSAEWOULDBLOCK, "non-blocking: nothing more (n %d)", n);
    (void)a2;
    closesocket((SOCKET)s1);
    uint16_t again = 0;
    intptr_t s3 = host_inet.bind_lo(p1, &again);
    CHECK(s3 != -1 && again == p1, "closed: its port binds again (a stale member)");
    if (s3 != -1) closesocket((SOCKET)s3);
    closesocket((SOCKET)s2);
    /* remove */
    CHECK(host_inet.remove(f) && GetFileAttributesA(f) == INVALID_FILE_ATTRIBUTES, "remove");
    CHECK(host_inet.remove(f), "remove a file that is gone: done");
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
