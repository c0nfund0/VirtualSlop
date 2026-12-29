// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hda_rec.c - records from ALSA's kernel interface (/dev/snd/pcmC0D0c),
 * with no alsa-lib, for tests/test_mic_linux.sh's initramfs. First every
 * "Capture Switch" on and "Capture Volume" at its maximum, then hw_params
 * (S16_LE, CHANNELS, RATE, 1024-frame periods, 4 of them), prepare,
 * start, read the frames. Built static.
 *
 *     hda_rec [RATE [CHANNELS [SECONDS]]]   default 48000 2 1
 *
 * Prints "REC-OK RATE CHANNELS FRAMES peak=P hz=H" (P: the largest
 * sample after the first 0.25 s, H: channel 0's frequency from its zero
 * crossings there), or "REC-FAIL step: errno".
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <sound/asound.h>

static void fail(const char *what)
{
    printf("REC-FAIL %s: %s\n", what, strerror(errno));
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

/* The mixer: capture switches on, capture volumes at the top. */
static void unmute(void)
{
    int fd = open("/dev/snd/controlC0", O_RDWR);
    if (fd < 0) fail("open /dev/snd/controlC0");
    struct snd_ctl_elem_list l;
    memset(&l, 0, sizeof l);
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l) < 0) fail("ELEM_LIST");
    struct snd_ctl_elem_id *ids = calloc(l.count ? l.count : 1, sizeof *ids);
    if (!ids) fail("calloc");
    l.space = l.count; l.pids = ids;
    if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &l) < 0) fail("ELEM_LIST");
    int set = 0;
    for (unsigned i = 0; i < l.used; i++) {
        struct snd_ctl_elem_info in;
        memset(&in, 0, sizeof in);
        in.id = ids[i];
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &in) < 0) continue;
        const char *n = (const char *)in.id.name;
        int sw = in.type == SNDRV_CTL_ELEM_TYPE_BOOLEAN && strstr(n, "Capture Switch");
        int vol = in.type == SNDRV_CTL_ELEM_TYPE_INTEGER && strstr(n, "Capture Volume");
        if (!sw && !vol) continue;
        struct snd_ctl_elem_value v;
        memset(&v, 0, sizeof v);
        v.id = in.id;
        for (unsigned c = 0; c < in.count && c < 128; c++) v.value.integer.value[c] = sw ? 1 : in.value.integer.max;
        if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v) < 0) fail("ELEM_WRITE");
        printf("MIXER %s = %s\n", n, sw ? "on" : "max");
        set++;
    }
    if (!set) { errno = ENOENT; fail("no capture controls"); }
    close(fd);
    free(ids);
}

int main(int argc, char **argv)
{
    unsigned rate = argc > 1 ? (unsigned)atoi(argv[1]) : 48000;
    unsigned ch = argc > 2 ? (unsigned)atoi(argv[2]) : 2;
    double secs = argc > 3 ? atof(argv[3]) : 1.0;
    if (rate < 8000 || rate > 192000 || ch < 1 || ch > 2 || secs <= 0.3 || secs > 10) { errno = EINVAL; fail("arguments"); }
    unmute();
    int fd = open("/dev/snd/pcmC0D0c", O_RDWR);
    if (fd < 0) fail("open /dev/snd/pcmC0D0c");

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
    set_int(&p, SNDRV_PCM_HW_PARAM_CHANNELS, ch);
    set_int(&p, SNDRV_PCM_HW_PARAM_RATE, rate);
    set_int(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 1024);
    set_int(&p, SNDRV_PCM_HW_PARAM_PERIODS, 4);
    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) fail("HW_PARAMS");
    if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) fail("PREPARE");
    if (ioctl(fd, SNDRV_PCM_IOCTL_START) < 0) fail("START");

    unsigned long total = (unsigned long)(secs * rate), done = 0;
    short *all = calloc(total * ch, sizeof *all);
    if (!all) fail("calloc");
    while (done < total) {
        unsigned n = total - done < 1024 ? (unsigned)(total - done) : 1024;
        struct snd_xferi x = { 0, all + done * ch, n };
        if (ioctl(fd, SNDRV_PCM_IOCTL_READI_FRAMES, &x) < 0) {
            if (errno == EPIPE) {
                printf("REC-XRUN at %lu\n", done);
                if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_START) < 0) fail("restart after xrun");
                continue;
            }
            fail("READI");
        }
        done += (unsigned long)x.result;
    }
    close(fd);
    unsigned long from = rate / 4;
    int peak = 0;
    unsigned long zc = 0;
    for (unsigned long k = from; k < total; k++) {
        for (unsigned c = 0; c < ch; c++) { int v = all[k * ch + c]; if (v < 0) v = -v; if (v > peak) peak = v; }
        if (k > from) zc += (all[(k - 1) * ch] < 0) != (all[k * ch] < 0);
    }
    double hz = (double)zc / 2.0 / ((double)(total - from) / rate);
    printf("REC-OK %u %u %lu peak=%d hz=%.0f\n", rate, ch, done, peak, hz);
    free(all);
    return 0;
}
