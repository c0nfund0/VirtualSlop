// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * rtc_probe.c - the guest's /dev/rtc0 interrupts, as hwclock and an RTC
 * wake alarm use them, for tests/test_rtc_linux.sh's initramfs. Built
 * static. Linux runs RTC_UIE_ON on the RTC's alarm (set to the next
 * second), so "uie" checks what `hwclock --hctosys` waits for, "alarm" an
 * RTC_WKALM_SET 3 s ahead, "pie" the periodic interrupt at 64 Hz. Prints
 * one line each, "uie=N/3", "alarm=ok|timeout MS", "pie=N/16", then
 * "RTC-PROBE-DONE".
 *
 *     rtc_probe as UID PROGRAM [ARGS...]   run PROGRAM as UID (and GID UID):
 *                                          the clock service's requests
 *                                          from an unprivileged user
 */
#include <grp.h>
#include <stdlib.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

static int wait_irq(int fd, int ms)
{
    fd_set s;
    FD_ZERO(&s); FD_SET(fd, &s);
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    if (select(fd + 1, &s, NULL, NULL, &tv) != 1) return 0;
    unsigned long d;
    return read(fd, &d, sizeof d) == (ssize_t)sizeof d;
}
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "as")) {
        gid_t g = (gid_t)atoi(argv[2]);
        if (setgroups(1, &g) || setgid(g) || setuid((uid_t)atoi(argv[2]))) { perror("rtc_probe as"); return 125; }
        execv(argv[3], argv + 3);
        perror("rtc_probe as: exec");
        return 126;
    }
    int fd = open("/dev/rtc0", O_RDONLY);
    if (fd < 0) { perror("rtc-probe: /dev/rtc0"); printf("RTC-PROBE-DONE\n"); return 1; }
    int n = 0;
    if (ioctl(fd, RTC_UIE_ON, 0) == 0) {
        for (int i = 0; i < 3; i++) n += wait_irq(fd, 5000);
        ioctl(fd, RTC_UIE_OFF, 0);
    } else perror("rtc-probe: RTC_UIE_ON");
    printf("uie=%d/3\n", n);
    fflush(stdout);

    struct rtc_wkalrm w;
    memset(&w, 0, sizeof w);
    if (ioctl(fd, RTC_RD_TIME, &w.time) == 0) {
        struct tm tm = { .tm_sec = w.time.tm_sec, .tm_min = w.time.tm_min, .tm_hour = w.time.tm_hour,
                         .tm_mday = w.time.tm_mday, .tm_mon = w.time.tm_mon, .tm_year = w.time.tm_year };
        time_t t = timegm(&tm) + 3;
        gmtime_r(&t, &tm);
        w.time.tm_sec = tm.tm_sec; w.time.tm_min = tm.tm_min; w.time.tm_hour = tm.tm_hour;
        w.time.tm_mday = tm.tm_mday; w.time.tm_mon = tm.tm_mon; w.time.tm_year = tm.tm_year;
        w.enabled = 1;
        long t0 = now_ms();
        if (ioctl(fd, RTC_WKALM_SET, &w) == 0) {
            int ok = wait_irq(fd, 8000);
            printf("alarm=%s %ld\n", ok ? "ok" : "timeout", now_ms() - t0);
            w.enabled = 0;
            ioctl(fd, RTC_WKALM_SET, &w);
        } else perror("rtc-probe: RTC_WKALM_SET");
    } else perror("rtc-probe: RTC_RD_TIME");
    fflush(stdout);

    n = 0;
    if (ioctl(fd, RTC_IRQP_SET, 64) == 0 && ioctl(fd, RTC_PIE_ON, 0) == 0) {
        for (int i = 0; i < 16; i++) n += wait_irq(fd, 2000);
        ioctl(fd, RTC_PIE_OFF, 0);
    } else perror("rtc-probe: periodic");
    printf("pie=%d/16\n", n);
    printf("RTC-PROBE-DONE\n");
    return 0;
}
