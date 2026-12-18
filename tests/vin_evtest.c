// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * vin_evtest.c - a tiny evtest for tests/test_virtio_input_linux.sh, built
 * static and run inside the guest's initramfs: prints every input device
 * (/dev/input/event0-9) by name, then each event from all of them as
 * "EVT <device name> <type> <code> <value>", until Esc is released or
 * SECONDS pass. "EVT-READY" says the devices are open.
 */
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 30;
    struct pollfd pf[10];
    char name[10][64];
    int n = 0;
    for (int i = 0; i < 10; i++) {
        char p[32];
        snprintf(p, sizeof p, "/dev/input/event%d", i);
        int f = open(p, O_RDONLY | O_NONBLOCK);
        if (f < 0) continue;
        memset(name[n], 0, sizeof name[n]);
        ioctl(f, EVIOCGNAME(sizeof name[n] - 1), name[n]);
        for (char *c = name[n]; *c; c++) if (*c == ' ') *c = '_';
        printf("EVDEV %s %s\n", p, name[n]);
        pf[n].fd = f; pf[n].events = POLLIN;
        n++;
    }
    printf("EVT-READY %d\n", n);
    fflush(stdout);
    time_t end = time(NULL) + secs;
    int done = 0;
    while (time(NULL) < end) {
        if (poll(pf, (nfds_t)n, 500) <= 0) continue;
        for (int i = 0; i < n; i++) {   /* every device read out, also in the round Esc comes */
            struct input_event ev;
            while (read(pf[i].fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                printf("EVT %s %u %u %d\n", name[i], ev.type, ev.code, ev.value);
                if (ev.type == EV_KEY && ev.code == KEY_ESC && ev.value == 0) done = 1;
            }
        }
        fflush(stdout);
        if (done) { printf("EVT-DONE\n"); return 0; }
    }
    printf("EVT-TIMEOUT\n");
    return 1;
}
