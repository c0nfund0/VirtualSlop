/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hvlog - for the gpup_hcs_probe Linux guest: copies stdin to stdout and
 * to the host over an HvSocket (AF_VSOCK, CID 2, the port given; Hyper-V's
 * hv_sock transport), so the guest's output reaches the host even when
 * COM1 does not. Socket errors are ignored; stdout always gets everything.
 *     gcc -static -O2 -Wall -o hvlog tools/gpup-hcs/hvlog.c
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/vm_sockets.h>

int main(int argc, char **argv)
{
    unsigned port = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 50123u;
    int s = -1;
    /* At most 5 tries of 2 s (non-blocking connect), so COM1 output is
     * never held up for long by a missing listener. */
    for (int i = 0; i < 5 && s < 0; i++) {
        struct sockaddr_vm a;
        memset(&a, 0, sizeof a);
        a.svm_family = AF_VSOCK;
        a.svm_cid = VMADDR_CID_HOST;
        a.svm_port = port;
        s = socket(AF_VSOCK, SOCK_STREAM, 0);
        if (s < 0)
            break;
        int fl = fcntl(s, F_GETFL);
        fcntl(s, F_SETFL, fl | O_NONBLOCK);
        int ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0;
        if (!ok && errno == EINPROGRESS) {
            struct pollfd p = {s, POLLOUT, 0};
            int err = 0;
            socklen_t el = sizeof err;
            ok = poll(&p, 1, 2000) == 1 && !getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) &&
                 !err;
        }
        if (ok) {
            fcntl(s, F_SETFL, fl);
        } else {
            close(s);
            s = -1;
            usleep(200000);
        }
    }
    fprintf(stderr, "hvlog: %s port %u\n", s < 0 ? "no host connection on" : "connected to host,", port);
    char buf[4096];
    ssize_t n;
    while ((n = read(0, buf, sizeof buf)) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(1, buf + off, (size_t)(n - off));
            if (w <= 0)
                break;
            off += w;
        }
        for (off = 0; s >= 0 && off < n;) {
            ssize_t w = send(s, buf + off, (size_t)(n - off), MSG_NOSIGNAL);
            if (w <= 0) {
                close(s);
                s = -1;
                break;
            }
            off += w;
        }
    }
    if (s >= 0) {
        shutdown(s, SHUT_WR);
        sleep(1);
        close(s);
    }
    return 0;
}
