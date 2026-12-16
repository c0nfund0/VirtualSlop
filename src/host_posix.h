/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * host_posix.h - control.h's host contract on Linux (and other POSIX
 * systems): blocking listening sockets, a thread, secure random bytes. For
 * the control port and COM1 over TCP (serial_tcp.h), and the host-address
 * test of -net user,nohost (net_nohost.h). Included by
 * vslop_kvm.c, and by tests/test_control_net.c so the same code is tested
 * without a hypervisor.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

static intptr_t host_listen(uint32_t ip, uint16_t port)
{
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    if (s < 0) return -1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 1) < 0) { close(s); return -1; }
    return s;
}
static intptr_t host_accept(intptr_t ls)
{
    int s, one = 1;
    do s = accept4((int)ls, NULL, NULL, SOCK_CLOEXEC); while (s < 0 && errno == EINTR);
    if (s >= 0) setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}
static int host_recv_wait(intptr_t s, void *p, int n, int ms)
{
    struct pollfd pf = { (int)s, POLLIN, 0 };
    int r = poll(&pf, 1, ms);
    if (r < 0 && errno == EINTR) return -1;
    if (r == 0) return -1;
    if (r < 0) return 0;
    ssize_t k;
    do k = recv((int)s, p, (size_t)n, 0); while (k < 0 && errno == EINTR);
    return k > 0 ? (int)k : 0;
}
static int host_send_all(intptr_t s, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n) {
        ssize_t k = send((int)s, b, n, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}
typedef struct { void (*fn)(void *); void *arg; } HostThread;
static void *host_thread_main(void *p)
{
    HostThread t = *(HostThread *)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}
static int host_thread(void (*fn)(void *), void *arg)
{
    HostThread *t = malloc(sizeof *t);
    if (!t) return 0;
    t->fn = fn; t->arg = arg;
    sigset_t ss, old;   /* the new thread must not take CPU 0's timer or the CPUs' stop signal */
    sigemptyset(&ss); sigaddset(&ss, SIGALRM); sigaddset(&ss, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &ss, &old);
    pthread_t th;
    int ok = pthread_create(&th, NULL, host_thread_main, t) == 0;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (!ok) { free(t); return 0; }
    pthread_detach(th);
    return 1;
}
static int host_random(void *p, size_t n)
{
    int f = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    int ok = read(f, p, n) == (ssize_t)n;
    close(f);
    return ok;
}
/* -net user,nohost (net_nohost.h): is ip one of this host's own addresses?
 * The kernel answers: binding a socket to an address works only if the
 * address is local. 1 = local, 0 = not, -1 = cannot tell (no socket).
 * With the sysctl net.ipv4.ip_nonlocal_bind=1 every address binds, so
 * every address counts as local and nohost blocks everything. */
static int host_addr_is_local(uint32_t ip)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = 0;
    int r = bind(s, (struct sockaddr *)&a, sizeof a) == 0 ? 1 : errno == EADDRNOTAVAIL ? 0 : -1;
    close(s);
    return r;
}
