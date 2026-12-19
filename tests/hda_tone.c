// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * hda_tone.c - plays a sine tone through ALSA's kernel interface
 * (/dev/snd/pcmC0D0p), with no alsa-lib, for tests/test_hda_linux.sh's
 * initramfs. First every "Playback Switch" on and "Playback Volume" at its
 * maximum (ALSA drivers start muted; a distribution's alsactl does this),
 * then hw_params (S16_LE, 2 channels, RATE, 1024-frame periods, 4 of
 * them), prepare, write the frames, drain. Built static.
 *
 *     hda_tone [RATE [HZ [SECONDS [AMPLITUDE]]]]   default 48000 440 2 8000
 *
 * Prints "TONE-OK frames" at the end, or "TONE-FAIL step: errno".
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

static void fail(const char *what)
{
    printf("TONE-FAIL %s: %s\n", what, strerror(errno));
    exit(1);
}
static struct snd_mask *mask(struct snd_pcm_hw_params *p, int n) { return &p->masks[n - SNDRV_PCM_HW_PARAM_FIRST_MASK]; }
static struct snd_interval *ival(struct snd_pcm_hw_params *p, int n) { return &p->intervals[n - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL]; }
static void set_mask(struct snd_pcm_hw_params *p, int n, unsigned bit)
{
    struct snd_mask *m = mask(p, n);
    memset(m, 0, sizeof *m);
    m->bits[bit / 32] = 1u << (bit % 32);
}
static void set_int(struct snd_pcm_hw_params *p, int n, unsigned v)
{
    struct snd_interval *i = ival(p, n);
    i->min = i->max = v;
    i->openmin = i->openmax = 0;
    i->integer = 1;
}

/* The mixer: playback switches on, playback volumes at the top. */
static void unmute(void)
{
    int fd = open("/dev/snd/controlC0", O_RDWR);
    if (fd < 0) fail("open /dev/snd/controlC0");
    struct snd_ctl_elem_list l;
    memset(&l, 0, sizeof l);
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l) < 0) fail("ELEM_LIST");
    struct snd_ctl_elem_id *ids = calloc(l.count ? l.count : 1, sizeof *ids);
    l.space = l.count; l.pids = ids;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l) < 0) fail("ELEM_LIST");
    int set = 0;
    for (unsigned i = 0; i < l.used; i++) {
        struct snd_ctl_elem_info in;
        memset(&in, 0, sizeof in);
        in.id = ids[i];
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &in) < 0) continue;
        const char *n = (const char *)in.id.name;
        int sw = in.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN && strstr(n, "Playback Switch");
        int vol = in.type == SNDRV_CTL_ELEM_TYPE_INTEGER && strstr(n, "Playback Volume");
        if (!sw && !vol) continue;
        struct snd_ctl_elem_value v;
        memset(&v, 0, sizeof v);
        v.id = in.id;
        for (unsigned c = 0; c < in.count && c < 128; c++) v.value.integer.value[c] = sw ? 1 : in.value.integer.max;
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) < 0) fail("ELEM_WRITE");
        printf("MIXER %s = %s\n", n, sw ? "on" : "max");
        set++;
    }
    if (!set) { errno = ENOENT; fail("no playback controls"); }
    close(fd);
    free(ids);
}

int main(int argc, char **argv)
{
    unsigned rate = argc > 1 ? (unsigned)atoi(argv[1]) : 48000;
    double hz = argc > 2 ? atof(argv[2]) : 440.0;
    double secs = argc > 3 ? atof(argv[3]) : 2.0;
    double amp = argc > 4 ? atof(argv[4]) : 8000.0;
    unmute();
    int fd = open("/dev/snd/pcmC0D0p", O_RDWR);
    if (fd < 0) fail("open /dev/snd/pcmC0D0p");

    struct snd_pcm_hw_params p;
    memset(&p, 0, sizeof p);
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_MASK; n <= SNDRV_PCM_HW_PARAM_LAST_MASK; n++) memset(mask(&p, n), 0xFF, sizeof(struct snd_mask));
    for (int n = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; n <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; n++) {
        struct snd_interval *i = ival(&p, n);
        i->min = 0; i->max = UINT_MAX;
    }
    p.rmask = ~0u;
    p.info = ~0u;
    set_mask(&p, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    set_mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    set_mask(&p, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    set_int(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    set_int(&p, SNDRV_PCM_HW_PARAM_RATE, rate);
    set_int(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 1024);
    set_int(&p, SNDRV_PCM_HW_PARAM_PERIODS, 4);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) fail("HW_PARAMS");
    if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) fail("PREPARE");

    unsigned long total = (unsigned long)(secs * rate), done = 0;
    static short buf[2 * 1024];
    while (done < total) {
        unsigned n = total - done < 1024 ? (unsigned)(total - done) : 1024;
        for (unsigned k = 0; k < n; k++) {
            short s = (short)lrint(amp * sin(2 * M_PI * hz * (double)(done + k) / rate));
            buf[2 * k] = s;
            buf[2 * k + 1] = s;
        }
        struct snd_xferi x = { 0, buf, n };
        if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
            if (errno == EPIPE) { printf("TONE-XRUN at %lu\n", done); if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) fail("PREPARE after xrun"); continue; }
            fail("WRITEI");
        }
        done += (unsigned long)x.result;
    }
    if (ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) < 0) fail("DRAIN");
    close(fd);
    printf("TONE-OK %lu\n", done);
    return 0;
}
