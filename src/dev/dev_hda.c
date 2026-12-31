/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_hda.c - see dev_hda.h. */
#include "dev/dev_hda.h"
#include "core/bus.h"
#include "core/guest_mem.h"
#include "dev/dev_pci.h"
#include "dev/dev_ioapic.h"  /* g_apic: through the PIC an interrupt waits for CPU 0 */
#include <stdlib.h>
#include <string.h>

#define HDA_BAR     0x4000u
#define HDA_NSD     2                /* stream 0 input, stream 1 output */
#define SD_IN       0
#define SD_OUT      1
#define HDA_MSI_AT  0x60

/* controller register offsets (HDA spec 3.3) */
enum {
    R_GCAP = 0x00, R_VMIN = 0x02, R_VMAJ = 0x03, R_OUTPAY = 0x04, R_INPAY = 0x06, R_GCTL = 0x08,
    R_WAKEEN = 0x0C, R_STATESTS = 0x0E, R_GSTS = 0x10, R_OUTSTRMPAY = 0x18, R_INSTRMPAY = 0x1A,
    R_INTCTL = 0x20, R_INTSTS = 0x24, R_WALCLK = 0x30, R_SSYNC = 0x38,
    R_CORBLBASE = 0x40, R_CORBUBASE = 0x44, R_CORBWP = 0x48, R_CORBRP = 0x4A, R_CORBCTL = 0x4C,
    R_CORBSTS = 0x4D, R_CORBSIZE = 0x4E, R_RIRBLBASE = 0x50, R_RIRBUBASE = 0x54, R_RIRBWP = 0x58,
    R_RINTCNT = 0x5A, R_RIRBCTL = 0x5C, R_RIRBSTS = 0x5D, R_RIRBSIZE = 0x5E,
    R_ICOI = 0x60, R_ICII = 0x64, R_ICIS = 0x68, R_DPLBASE = 0x70, R_DPUBASE = 0x74,
    R_SD0 = 0x80, SD_STRIDE = 0x20, R_ALIAS = 0x2000,
};
/* stream descriptor registers, from the descriptor's base */
enum { S_CTL = 0x00, S_STS = 0x03, S_LPIB = 0x04, S_CBL = 0x08, S_LVI = 0x0C, S_FIFOW = 0x0E,
       S_FIFOS = 0x10, S_FMT = 0x12, S_BDPL = 0x18, S_BDPU = 0x1C };
#define GCTL_CRST     0x1u
#define CTL_SRST      0x1u
#define CTL_RUN       0x2u
#define CTL_IOCE      0x4u
#define CTL_FEIE      0x8u
#define CTL_DEIE      0x10u
#define STS_BCIS      0x04u
#define STS_FIFOE     0x08u
#define STS_DESE      0x10u
#define STS_FIFORDY   0x20u
#define INT_GIE       0x80000000u
#define INT_CIE       0x40000000u
#define RIRB_RINTFL   0x01u
#define RIRB_OIS      0x04u
#define CORB_RUN      0x02u
#define CORB_MEIE     0x01u
#define CORB_MEI      0x01u
#define RIRBCTL_INT   0x01u
#define RIRBCTL_DMA   0x02u
#define RIRBCTL_OIC   0x04u
#define ICIS_ICB      0x1u
#define ICIS_IRV      0x2u

/* codec 0 */
enum { NID_ROOT, NID_AFG, NID_DAC, NID_PIN, NID_ADC, NID_MIC, NID_COUNT };
#define NID_V1_COUNT  4                /* snapshot version 1's codec: root, AFG, DAC, line-out pin */
#define CODEC_VENDOR  0x1AF40021u      /* 1AF4 (Red Hat/QEMU's id for its virtual codecs), "output" */
#define AMP_STEPS     74u              /* 0..74, 1 dB each; 74 = 0 dB */
#define PCM_CAPS      ((1u << 17) | (1u << 5) | (1u << 6))   /* 16-bit; 44.1 and 48 kHz */
#define PIN_CFG_LINEOUT 0x01014110u    /* jack, rear, line out, 1/8", green, no jack detect; assoc 1 seq 0 */
#define PIN_CFG_MIC   0x01A19120u      /* jack, rear, mic in, 1/8", pink, no jack detect; assoc 2 seq 0 */
#define AMP_CAPS      ((1u << 31) | (3u << 16) | (AMP_STEPS << 8) | AMP_STEPS)   /* mute; 1 dB steps; 0 dB at the top */
#define PIN_IN        0x20u            /* pin widget control: input enabled */
#define PIN_OUT       0x40u

typedef struct {
    uint32_t ctl;                    /* SDCTL, 24 bits */
    uint8_t sts;
    uint32_t lpib, cbl;
    uint16_t lvi, fifow, fmt;
    uint32_t bdpl, bdpu;
    /* the DMA engine: where in the descriptor list it is */
    uint32_t bidx;                   /* current entry, 0..255 */
    uint8_t bvalid, bioc, err;       /* entry loaded; its IOC bit; stopped by a descriptor error */
    uint64_t baddr;
    uint32_t blen, boff;
    uint64_t t_last;                 /* host_ns() up to which the stream has run */
    uint64_t acc;                    /* rate * ns not yet a whole frame */
    uint8_t part[64];                /* the start of a frame split across descriptor entries */
    uint32_t npart;
} HdaSd;

/* One direction's timing: how the streams were run, the ring's level, the
 * drift correction (dev_hda.h "Clock drift"). Under the lock. */
#define HDA_TICK_NS   10000000ull    /* the ring's level looked at every 10 ms */
#define HDA_LATE_NS   20000000ull    /* a stream not run for longer than this: a late stretch */
#define HDA_HIST      24             /* gap histogram: bucket b = gaps below 2^b us */
typedef struct {
    /* this stream (from its start) */
    uint64_t t_start, tick_at, looks;
    int64_t ema;                     /* the ring's level, frames * 256, smoothed (1/32 a look) */
    int32_t ppm;                     /* the correction now: + = the ring is above the target */
    /* since vslop started */
    int64_t drift;                   /* the slow loop's share, ppm * 1000: the host device's clock vs host_ns() */
    uint64_t at_limit;               /* level looks with the correction at +-HDA_DRIFT_MAX */
    uint32_t fmin, fmax;             /* the level after each stream's first second (its start filling left out) */
    uint64_t fsum, fn;
    uint64_t late, late_max, cut_ns; /* gaps over HDA_LATE_NS; the longest gap; time over 100 ms not caught up */
    uint64_t gaps;
} HdaTiming;

typedef struct {
    uint16_t dac_fmt;
    uint8_t dac_stream;              /* stream tag << 4 | lowest channel */
    uint8_t dac_amp[2];              /* left, right: bit 7 mute, 6:0 gain */
    uint8_t pwr[NID_COUNT];
    uint8_t pin_ctl, pin_unsol, pin_eapd, chan_cnt;
    uint32_t pin_cfg, subsys;
    /* the input side (snapshot version 2) */
    uint16_t adc_fmt;
    uint8_t adc_stream;              /* stream tag << 4 | lowest channel */
    uint8_t adc_amp[2];              /* left, right: bit 7 mute, 6:0 gain */
    uint8_t mic_ctl, mic_unsol;
    uint32_t mic_cfg;
} HdaCodec;

typedef struct {
    PciFn *pci;
    int mmio;
    uint64_t base;
    uint32_t gctl, intctl, ssync;
    uint16_t wakeen, statests, gsts;
    uint32_t corblbase, corbubase, rirblbase, rirbubase;
    uint16_t corbwp, corbrp, rirbwp, rintcnt, icis;
    uint8_t corbctl, corbsts, rirbctl, rirbsts, corbrp_rst;
    uint32_t rirb_count;
    uint32_t icoi, icii;
    uint32_t dplbase, dpubase;
    HdaSd sd[HDA_NSD];
    HdaCodec c;
    /* the resampler (output stream -> HDA_RATE): previous and current input frame, position between them (32.32) */
    int32_t rs_prev[2], rs_cur[2];
    uint64_t rs_frac;
    /* the microphone (host 48 kHz -> input stream): the frames between which the
     * next one falls, the position between them (32.32), and whether the
     * ring has filled to HDA_MIC_PREFILL since it last ran dry */
    int32_t mic_prev[2], mic_cur[2];
    uint64_t mic_frac;
    uint8_t mic_primed, mic_dry;     /* mic_dry: unprimed because the ring ran dry (its silence is counted) */
    HdaTiming tm[HDA_NSD];
    /* counters for stat */
    uint64_t frames_out, frames_dropped, desc_errors;
    uint64_t mic_frames, mic_underruns, mic_silence, mic_skipped, mic_skips, mic_discarded, mic_cut;
    /* the sound clock thread (hda_service()): the time between two of its
     * runs while a stream runs, and how long it waited for the lock */
    uint32_t clk_hist[HDA_HIST];
    uint64_t clk_runs, clk_last, clk_max, clk_wait_max, clk_wait_late;
} Hda;

int g_audio;
const char *g_audio_sink = "host";
char hda_sink_desc[96];
volatile atom_t hda_sink_underruns, hda_sink_silence, hda_sink_paced;
static Hda hda;
static uint32_t hda_gain_q16[AMP_STEPS + 1];   /* 65536 = 0 dB */

/* The ring to the host sink: frames [ring_r, ring_w) are waiting. ring_w
 * is written only by sd_advance() (any thread, LOCK() held), ring_r
 * only by the sink's thread; each side publishes its index with
 * ATOM_XCHG after touching the frames, so the other sees them complete. */
static int16_t ring[HDA_RING * 2];
static volatile atom_t ring_w, ring_r;
static volatile atom_t out_running;

/* The microphone's ring, the other way: mic_w written only by the host's
 * capture thread (hda_mic_put()), mic_r only by the input stream
 * (sd_advance(), mic_discard(): LOCK() held); published as above.
 * mic_on is the owner's switch; in_running says the guest's input stream
 * runs (written under LOCK()). */
static int16_t mic_ring[HDA_MIC_RING * 2];
static volatile atom_t mic_w, mic_r;
static volatile atom_t mic_on, in_running;
static volatile atom_t mic_dropped;   /* frames hda_mic_put() could not take (ring full); the capture thread only adds */
int g_mic_src = MIC_SRC_HOST;
char hda_mic_desc[96];
volatile atom_t hda_mic_open, hda_mic_opens;

/* ------------------------------------------------------------ option */
int hda_option(int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (a[0] == '-' && a[1] == '-') a++;
    if (strcmp(a, "-audio")) return 0;
    g_audio = 1;
    g_audio_sink = "host";
    if (*i + 1 < argc && argv[*i + 1][0] != '-') {   /* the sink is optional: the next word unless it is an option */
        const char *s = argv[++*i];
        if (!strcmp(s, "off")) g_audio = 0;
        else if (!strcmp(s, "on") || !strcmp(s, "host")) g_audio_sink = "host";
        else if (!strcmp(s, "none")) g_audio_sink = "none";
        else if (!strncmp(s, "wav:", 4) && s[4]) g_audio_sink = s;
        else die("-audio: host, none or wav:FILE, not %s", s);
    }
    return 1;
}

int hda_mic_option(int argc, char **argv, int *i)
{
    const char *a = argv[*i];
    if (a[0] == '-' && a[1] == '-') a++;
    if (strcmp(a, "-mic")) return 0;
    const char *s = *i + 1 < argc ? argv[++*i] : "";
    if (!strcmp(s, "on")) { g_mic_src = MIC_SRC_HOST; hda_mic_set(1); }
    else if (!strcmp(s, "off")) { g_mic_src = MIC_SRC_HOST; hda_mic_set(0); }
    else if (!strcmp(s, "tone")) { g_mic_src = MIC_SRC_TONE; hda_mic_set(1); }
    else die("-mic: on, off or tone, not %s", *s ? s : "nothing");
    return 1;
}

/* ------------------------------------------------------------ interrupts */
static uint32_t hda_intsts(void)
{
    uint32_t v = 0;
    for (int i = 0; i < HDA_NSD; i++) {
        const HdaSd *s = &hda.sd[i];
        if (((s->sts & STS_BCIS) && (s->ctl & CTL_IOCE)) || ((s->sts & STS_FIFOE) && (s->ctl & CTL_FEIE)) ||
            ((s->sts & STS_DESE) && (s->ctl & CTL_DEIE)))
            v |= 1u << i;
    }
    if (((hda.rirbsts & RIRB_RINTFL) && (hda.rirbctl & RIRBCTL_INT)) || ((hda.rirbsts & RIRB_OIS) && (hda.rirbctl & RIRBCTL_OIC)) ||
        ((hda.corbsts & CORB_MEI) && (hda.corbctl & CORB_MEIE)) || (hda.statests & hda.wakeen))
        v |= INT_CIE;
    if (v & hda.intctl & (INT_CIE | ((1u << HDA_NSD) - 1))) v |= INT_GIE;   /* GIS */
    return v;
}
static void hda_irq(void)
{
    if (!hda.pci) return;
    uint32_t s = hda_intsts();
    pci_irq(hda.pci, (s & INT_GIE) && (hda.intctl & INT_GIE));
}

/* ------------------------------------------------------------ codec */
/* The input side at power-on (also for a version 1 snapshot, which has none). */
static void codec_input_defaults(HdaCodec *c)
{
    c->adc_amp[0] = c->adc_amp[1] = (uint8_t)AMP_STEPS;   /* 0 dB, not muted */
    c->adc_fmt = 0x0011;                                   /* 48 kHz, 16-bit, stereo */
    c->adc_stream = 0;
    c->mic_ctl = c->mic_unsol = 0;
    c->mic_cfg = PIN_CFG_MIC;
    c->pwr[NID_ADC] = c->pwr[NID_MIC] = 0;
}
static void codec_reset(void)
{
    HdaCodec *c = &hda.c;
    memset(c, 0, sizeof *c);
    c->dac_amp[0] = c->dac_amp[1] = (uint8_t)AMP_STEPS;   /* 0 dB, not muted */
    c->dac_fmt = 0x0011;                                   /* 48 kHz, 16-bit, stereo */
    c->pin_cfg = PIN_CFG_LINEOUT;
    c->subsys = 0x1AF41100u;
    c->chan_cnt = 1;                                       /* two channels */
    for (int n = 0; n < NID_COUNT; n++) c->pwr[n] = 0;     /* D0 */
    codec_input_defaults(c);
}

static uint32_t codec_param(uint8_t nid, uint8_t p)
{
    switch (nid) {
    case NID_ROOT:
        if (p == 0x00) return CODEC_VENDOR;
        if (p == 0x02) return 0x00100100u;                 /* HDA 1.0, revision 1 */
        if (p == 0x04) return (1u << 16) | 1u;             /* one function group, at 01 */
        return 0;
    case NID_AFG:
        switch (p) {
        case 0x04: return (2u << 16) | (NID_COUNT - 2u);  /* widgets 02-05 */
        case 0x05: return 0x01;                            /* audio function group */
        case 0x08: return 0;                               /* no beep, default delays */
        case 0x0A: return PCM_CAPS;
        case 0x0B: return 1;                               /* PCM */
        case 0x0F: return 0x9;                             /* D0, D3 */
        default: return 0;
        }
    case NID_DAC:
        switch (p) {
        case 0x09: return (0u << 20) | 0x1Du;              /* audio output: stereo, out amp, amp override, format override */
        case 0x0A: return PCM_CAPS;
        case 0x0B: return 1;
        case 0x12: return AMP_CAPS;
        case 0x0F: return 0x9;
        default: return 0;
        }
    case NID_ADC:
        switch (p) {
        case 0x09: return (1u << 20) | (1u << 8) | 0x1Bu;  /* audio input: stereo, in amp, amp override, format override, connection list */
        case 0x0A: return PCM_CAPS;
        case 0x0B: return 1;
        case 0x0D: return AMP_CAPS;
        case 0x0E: return 1;                               /* one connection: the microphone pin */
        case 0x0F: return 0x9;
        default: return 0;
        }
    case NID_MIC:
        switch (p) {
        case 0x09: return (4u << 20) | 1u;                 /* pin complex: stereo, no connection list */
        case 0x0C: return 1u << 5;                         /* input capable (no VRef, no presence detection) */
        case 0x0F: return 0x9;
        default: return 0;
        }
    case NID_PIN:
        switch (p) {
        case 0x09: return (4u << 20) | (1u << 8) | 1u;     /* pin complex: connection list, stereo */
        case 0x0C: return 1u << 4;                         /* output capable */
        case 0x0E: return 1;                               /* one connection */
        case 0x0F: return 0x9;
        default: return 0;
        }
    }
    return 0;
}

/* One command (HDA spec 7.3): 1 = answered (*resp), 0 = no codec there. */
static int codec_verb(uint32_t cmd, uint32_t *resp)
{
    HdaCodec *c = &hda.c;
    uint32_t cad = cmd >> 28, nid = (cmd >> 20) & 0x7F, verb = cmd & 0xFFFFF;
    if (cad != 0) return 0;
    *resp = 0;
    if (nid >= NID_COUNT) return 1;
    uint32_t top = verb >> 16;
    if (top != 0x7 && top != 0xF) {                        /* a 4-bit verb with a 16-bit payload */
        uint32_t pl = verb & 0xFFFF;
        switch (top) {
        case 0x2:
            if (nid == NID_DAC) c->dac_fmt = (uint16_t)(pl & 0x7F7F);
            if (nid == NID_ADC) c->adc_fmt = (uint16_t)(pl & 0x7F7F);
            break;
        case 0xA:
            if (nid == NID_DAC) *resp = c->dac_fmt;
            if (nid == NID_ADC) *resp = c->adc_fmt;
            break;
        case 0x3: {                                        /* set amplifier gain/mute: the DAC's output, the ADC's input 0 */
            uint8_t *amp = nid == NID_DAC && (pl & 0x8000) ? c->dac_amp : nid == NID_ADC && (pl & 0x4000) ? c->adc_amp : NULL;
            if (amp && !(pl >> 8 & 0xF)) {
                uint8_t g = (uint8_t)(pl & 0x7F);
                if (g > AMP_STEPS) g = (uint8_t)AMP_STEPS;
                g = (uint8_t)(g | (pl & 0x80));
                if (pl & 0x2000) amp[0] = g;
                if (pl & 0x1000) amp[1] = g;
            }
            break; }
        case 0xB:                                          /* get amplifier gain/mute */
            if (nid == NID_DAC && (pl & 0x8000) && !(pl & 0xF)) *resp = c->dac_amp[(pl & 0x2000) ? 0 : 1];
            if (nid == NID_ADC && !(pl & 0x8000) && !(pl & 0xF)) *resp = c->adc_amp[(pl & 0x2000) ? 0 : 1];
            break;
        default: break;                                    /* coefficients: read as 0 */
        }
        return 1;
    }
    uint32_t v12 = verb >> 8, pl = verb & 0xFF;
    switch (v12) {
    case 0xF00: *resp = codec_param((uint8_t)nid, (uint8_t)pl); break;
    case 0xF01: break;                                     /* connection select: always entry 0 */
    case 0xF02:
        if (nid == NID_PIN && pl == 0) *resp = NID_DAC;
        if (nid == NID_ADC && pl == 0) *resp = NID_MIC;
        break;
    case 0xF05: *resp = (uint32_t)c->pwr[nid] << 4 | c->pwr[nid]; break;
    case 0x705: c->pwr[nid] = (uint8_t)(pl & 0x3); break;
    case 0xF06: if (nid == NID_DAC) *resp = c->dac_stream; if (nid == NID_ADC) *resp = c->adc_stream; break;
    case 0x706: if (nid == NID_DAC) c->dac_stream = (uint8_t)pl; if (nid == NID_ADC) c->adc_stream = (uint8_t)pl; break;
    case 0xF07: if (nid == NID_PIN) *resp = c->pin_ctl; if (nid == NID_MIC) *resp = c->mic_ctl; break;
    case 0x707: if (nid == NID_PIN) c->pin_ctl = (uint8_t)(pl & 0xE7); if (nid == NID_MIC) c->mic_ctl = (uint8_t)(pl & 0xE7); break;
    case 0xF08: if (nid == NID_PIN) *resp = c->pin_unsol; if (nid == NID_MIC) *resp = c->mic_unsol; break;
    case 0x708: if (nid == NID_PIN) c->pin_unsol = (uint8_t)(pl & 0xBF); if (nid == NID_MIC) c->mic_unsol = (uint8_t)(pl & 0xBF); break;
    case 0xF09: if (nid == NID_PIN || nid == NID_MIC) *resp = 0x80000000u; break;   /* presence: something is plugged in */
    case 0xF0C: if (nid == NID_PIN) *resp = c->pin_eapd; break;
    case 0x70C: if (nid == NID_PIN) c->pin_eapd = (uint8_t)(pl & 0x7); break;
    case 0xF1C: if (nid == NID_PIN) *resp = c->pin_cfg; if (nid == NID_MIC) *resp = c->mic_cfg; break;
    case 0x71C: case 0x71D: case 0x71E: case 0x71F:
        if (nid == NID_PIN || nid == NID_MIC) {
            int sh = 8 * (int)(v12 - 0x71C);
            uint32_t *cfg = nid == NID_PIN ? &c->pin_cfg : &c->mic_cfg;
            *cfg = (*cfg & ~(0xFFu << sh)) | (pl << sh);
        }
        break;
    case 0xF20: if (nid == NID_AFG) *resp = c->subsys; break;
    case 0x720: case 0x721: case 0x722: case 0x723:
        if (nid == NID_AFG) {
            int sh = 8 * (int)(v12 - 0x720);
            c->subsys = (c->subsys & ~(0xFFu << sh)) | (pl << sh);
        }
        break;
    case 0xF2D: if (nid == NID_DAC) *resp = c->chan_cnt; break;
    case 0x72D: if (nid == NID_DAC) c->chan_cnt = (uint8_t)pl; break;
    case 0x7FF: if (nid == NID_AFG) codec_reset(); break;   /* function group reset */
    default: break;
    }
    return 1;
}

/* ------------------------------------------------------------ CORB/RIRB */
static uint64_t corb_base(void) { return (uint64_t)hda.corbubase << 32 | hda.corblbase; }
static uint64_t rirb_base(void) { return (uint64_t)hda.rirbubase << 32 | hda.rirblbase; }

static void rirb_put(uint32_t resp, uint32_t cad)
{
    if (!(hda.rirbctl & RIRBCTL_DMA)) return;              /* responses go nowhere */
    uint16_t wp = (uint16_t)((hda.rirbwp + 1) & 0xFF);
    uint32_t e[2] = { resp, cad & 0xF };
    uint64_t b = rirb_base();
    if (b > UINT64_MAX - 8u * 256u || !gpa_write(b + 8u * wp, e, sizeof e)) {
        log_limit(4, LOG_WARN, "hda: the RIRB at %llX is not guest RAM: response dropped", (unsigned long long)b);
        return;
    }
    hda.rirbwp = wp;
    uint32_t cnt = hda.rintcnt & 0xFF ? hda.rintcnt & 0xFFu : 256u;
    if (++hda.rirb_count >= cnt || hda.corbrp == (hda.corbwp & 0xFF)) {
        hda.rirbsts |= RIRB_RINTFL;
        hda.rirb_count = 0;
    }
}

/* Every command between CORBRP and CORBWP: at most the ring's 256. */
static void corb_run(void)
{
    for (int guard = 0; guard < 256; guard++) {
        if (!(hda.corbctl & CORB_RUN) || hda.corbrp == (hda.corbwp & 0xFF)) break;
        uint16_t rp = (uint16_t)((hda.corbrp + 1) & 0xFF);
        uint32_t cmd, resp;
        uint64_t b = corb_base();
        if (b > UINT64_MAX - 4u * 256u || !gpa_read(b + 4u * rp, &cmd, 4)) {
            hda.corbsts |= CORB_MEI;                       /* memory error: the CORB stops */
            hda.corbctl &= (uint8_t)~CORB_RUN;
            break;
        }
        hda.corbrp = rp;
        if (codec_verb(cmd, &resp)) rirb_put(resp, cmd >> 28);
    }
    hda_irq();
}

/* ------------------------------------------------------------ streams */
static uint32_t fmt_rate(uint16_t fmt)
{
    uint32_t base = (fmt & 0x4000) ? 44100u : 48000u, mult = ((fmt >> 11) & 7u) + 1, div = ((fmt >> 8) & 7u) + 1;
    if (mult > 4) mult = 4;                                /* 5-8 are reserved */
    return base * mult / div;
}
static uint32_t fmt_container(uint16_t fmt)                /* bytes per sample */
{
    uint32_t b = (fmt >> 4) & 7u;
    return b == 0 ? 1 : b == 1 ? 2 : 4;                    /* 8, 16, or 20/24/32 in 32 bits (reserved: 32) */
}
static uint32_t fmt_frame(uint16_t fmt) { return fmt_container(fmt) * ((fmt & 0xFu) + 1); }

static int32_t sample16(const uint8_t *p, uint32_t cs)
{
    if (cs == 1) return ((int32_t)p[0] - 128) * 256;
    if (cs == 2) return (int16_t)(uint16_t)(p[0] | p[1] << 8);
    return (int32_t)((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24) >> 16;
}

static void ring_put(int32_t l, int32_t r, uint32_t rr, uint32_t *w)
{
    if (*w - rr >= HDA_RING) { hda.frames_dropped++; return; }   /* the sink is behind: drop the newest */
    uint32_t i = (*w & (HDA_RING - 1)) * 2;
    ring[i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
    ring[i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    (*w)++;
    hda.frames_out++;
}

/* One whole frame of the output stream: to the DAC, then 48 kHz. */
static void out_frame(const HdaSd *s, const uint8_t *f, uint32_t rate, uint32_t rr, uint32_t *w)
{
    const HdaCodec *c = &hda.c;
    uint32_t cs = fmt_container(s->fmt), ch = (s->fmt & 0xFu) + 1;
    uint32_t tag = (s->ctl >> 20) & 0xF;
    int32_t v[2] = { 0, 0 };
    if (tag && (c->dac_stream >> 4) == tag && (c->pin_ctl & PIN_OUT) && c->pwr[NID_DAC] == 0) {
        uint32_t lo = c->dac_stream & 0xFu;
        if (lo < ch) {
            uint32_t hi = lo + 1 < ch ? lo + 1 : lo;
            v[0] = sample16(f + lo * cs, cs);
            v[1] = sample16(f + hi * cs, cs);
            for (int k = 0; k < 2; k++)
                v[k] = (c->dac_amp[k] & 0x80) ? 0 : (int32_t)(((int64_t)v[k] * hda_gain_q16[c->dac_amp[k] & 0x7F]) / 65536);
        }
    }
    /* linear interpolation to HDA_RATE: emit every output frame that falls
     * between the previous input frame and this one. The step is corrected
     * by the drift correction's ppm (+: the ring is above its target, the
     * sink plays slower than host_ns(): fewer frames). */
    for (int k = 0; k < 2; k++) { hda.rs_prev[k] = hda.rs_cur[k]; hda.rs_cur[k] = v[k]; }
    uint64_t inc = ((uint64_t)rate << 32) / HDA_RATE;      /* rate <= 192000: below 2^35 */
    inc = (uint64_t)((int64_t)inc + (int64_t)inc / 1000000 * hda.tm[SD_OUT].ppm);   /* |ppm| <= HDA_DRIFT_MAX */
    if (!inc) inc = 1;
    while (hda.rs_frac < (1ull << 32)) {
        int32_t o[2];
        for (int k = 0; k < 2; k++)
            o[k] = hda.rs_prev[k] + (int32_t)(((int64_t)(hda.rs_cur[k] - hda.rs_prev[k]) * (int64_t)(hda.rs_frac >> 16)) >> 16);
        ring_put(o[0], o[1], rr, w);
        hda.rs_frac += inc;
    }
    hda.rs_frac -= 1ull << 32;
}

/* ---- the microphone's side of the input stream */
/* Throw away what the ring holds and start the resampler over: the
 * microphone is off, the ADC is not on the stream, or the stream starts. */
static void mic_discard(void)
{
    uint32_t w = (uint32_t)ATOM_LOAD(&mic_w), q = w - (uint32_t)ATOM_LOAD(&mic_r);
    hda.mic_discarded += q > HDA_MIC_RING ? HDA_MIC_RING : q;
    ATOM_XCHG(&mic_r, (atom_t)w);
    hda.mic_primed = hda.mic_dry = 0;
    memset(hda.mic_prev, 0, sizeof hda.mic_prev);
    memset(hda.mic_cur, 0, sizeof hda.mic_cur);
    hda.mic_frac = 0;
}

/* The next 48 kHz frame from the ring into hda.mic_cur; silence until the
 * ring has filled to HDA_MIC_PREFILL, and again after it ran dry. */
static void mic_take(void)
{
    uint32_t w = (uint32_t)ATOM_LOAD(&mic_w), r = (uint32_t)ATOM_LOAD(&mic_r);
    uint32_t q = w - r;
    if (q > HDA_MIC_RING) { r = w; q = 0; }               /* cannot happen; a guard for the read below */
    if (!hda.mic_primed && q >= HDA_MIC_PREFILL) hda.mic_primed = 1, hda.mic_dry = 0;
    if (hda.mic_primed && !q) { hda.mic_primed = 0; hda.mic_dry = 1; hda.mic_underruns++; }
    if (!hda.mic_primed) {
        hda.mic_cur[0] = hda.mic_cur[1] = 0;
        hda.mic_silence += hda.mic_dry;                    /* silence for a ring that ran dry (not the first prefill) */
        return;
    }
    if (q > HDA_MIC_MAXQ) {                                /* keep the delay short */
        hda.mic_skipped += q - HDA_MIC_PREFILL;
        hda.mic_skips++;
        r = w - HDA_MIC_PREFILL;
    }
    uint32_t i = (r & (HDA_MIC_RING - 1)) * 2;
    hda.mic_cur[0] = mic_ring[i];
    hda.mic_cur[1] = mic_ring[i + 1];
    ATOM_XCHG(&mic_r, (atom_t)(r + 1));
    hda.mic_frames++;
}

/* The microphone's left and right at the stream's rate (linear
 * interpolation between the 48 kHz frames around the output frame). */
static void mic_next(uint32_t rate, int32_t v[2])
{
    /* +ppm: the ring is above its target (the microphone's clock is faster
     * than host_ns()): a little more of it a frame */
    uint64_t step = ((uint64_t)HDA_RATE << 32) / (rate ? rate : 1);   /* below 2^36 */
    step = (uint64_t)((int64_t)step + (int64_t)step / 1000000 * hda.tm[SD_IN].ppm);
    while (hda.mic_frac >= (1ull << 32)) {                 /* at most 48000 / 5512 + 1 frames */
        hda.mic_prev[0] = hda.mic_cur[0]; hda.mic_prev[1] = hda.mic_cur[1];
        mic_take();
        hda.mic_frac -= 1ull << 32;
    }
    for (int k = 0; k < 2; k++)
        v[k] = hda.mic_prev[k] + (int32_t)(((int64_t)(hda.mic_cur[k] - hda.mic_prev[k]) * (int64_t)(hda.mic_frac >> 16)) >> 16);
    hda.mic_frac += step;
}

static void put_sample(uint8_t *p, uint32_t cs, int32_t x)
{
    x = x > 32767 ? 32767 : x < -32768 ? -32768 : x;
    if (cs == 1) { p[0] = (uint8_t)((x >> 8) + 128); return; }
    uint32_t u = cs == 2 ? (uint32_t)x & 0xFFFFu : (uint32_t)x << 16;   /* 32-bit containers: MSB-justified */
    for (uint32_t k = 0; k < cs; k++) p[k] = (uint8_t)(u >> (8 * k));
}

/* One whole frame of the input stream, in its format, into f (fmt_frame()
 * bytes, at most 64): the ADC's left and right after its gain and mute,
 * from the microphone while it is on, else silence. */
static void in_frame(const HdaSd *s, uint8_t *f, uint32_t rate)
{
    const HdaCodec *c = &hda.c;
    uint32_t cs = fmt_container(s->fmt), ch = (s->fmt & 0xFu) + 1, tag = (s->ctl >> 20) & 0xF;
    int32_t v[2] = { 0, 0 };
    int live = tag && (c->adc_stream >> 4) == tag && (c->mic_ctl & PIN_IN) && c->pwr[NID_ADC] == 0 && ATOM_LOAD(&mic_on);
    if (live) {
        mic_next(rate, v);
        for (int k = 0; k < 2; k++)
            v[k] = (c->adc_amp[k] & 0x80) ? 0 : (int32_t)(((int64_t)v[k] * hda_gain_q16[c->adc_amp[k] & 0x7F]) / 65536);
    } else if (ATOM_LOAD(&mic_w) != ATOM_LOAD(&mic_r) || hda.mic_primed) {
        mic_discard();                                     /* nothing of it reaches the guest later either */
    }
    uint32_t lo = c->adc_stream & 0xFu;
    for (uint32_t k = 0; k < ch; k++) {
        int32_t x = 0;
        if (ch == 1) x = lo == 0 ? (v[0] + v[1]) / 2 : 0;
        else if (k == lo) x = v[0];
        else if (k == lo + 1) x = v[1];
        put_sample(f + k * cs, cs, x);
    }
}

static void sd_pos_update(int i)
{
    if (!(hda.dplbase & 1)) return;
    uint64_t b = ((uint64_t)hda.dpubase << 32 | (hda.dplbase & ~0x7Fu));
    uint32_t e[2] = { hda.sd[i].lpib, 0 };
    if (b <= UINT64_MAX - 8u * HDA_NSD) (void)gpa_write(b + 8u * (uint32_t)i, e, sizeof e);   /* not RAM: nothing written */
}

static void sd_desc_error(HdaSd *s)
{
    s->sts |= STS_DESE;
    s->err = 1;
    s->bvalid = 0;
    hda.desc_errors++;
}

/* Load the descriptor list's current entry (a copy). 0 = descriptor error. */
static int sd_load_entry(HdaSd *s)
{
    uint64_t bdl = (uint64_t)s->bdpu << 32 | (s->bdpl & ~0x7Fu);
    uint8_t e[16];
    if (bdl > UINT64_MAX - 16u * 256u || !gpa_read(bdl + 16u * s->bidx, e, sizeof e)) return 0;
    uint64_t a = 0;
    for (int k = 7; k >= 0; k--) a = a << 8 | e[k];
    s->baddr = a;
    s->blen = (uint32_t)e[8] | (uint32_t)e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
    s->bioc = e[12] & 1;
    s->boff = 0;
    s->bvalid = 1;
    return 1;
}
static void sd_next_entry(HdaSd *s)
{
    s->bidx = s->bidx >= (s->lvi & 0xFFu) ? 0 : s->bidx + 1;
    s->bvalid = 0;
}

/* ---- timing and the drift correction (dev_hda.h "Clock drift") */
static void tm_start(HdaTiming *t, uint64_t now)
{
    t->t_start = now;
    t->tick_at = now;
    t->looks = 0;
    t->ema = 0;
    t->ppm = (int32_t)(t->drift / 1000);                   /* the first second: what the slow loop learnt before */
}
static void hist_add(uint32_t *h, uint64_t ns)
{
    uint64_t us = ns / 1000u;
    int b = 0;
    while (b < HDA_HIST - 1 && us >= (1ull << b)) b++;
    h[b]++;
}
/* A stream was run (by anyone: the sound clock, CPU 0's poll, an LPIB
 * read) after `gap` ns without. */
static void tm_gap(HdaTiming *t, uint64_t gap)
{
    t->gaps++;
    if (gap > HDA_LATE_NS) t->late++;
    if (gap > t->late_max) t->late_max = gap;
}
/* Every HDA_TICK_NS: the ring's level (fill frames) into the stream's
 * statistics and the smoothed level; after the stream's first second, and
 * when `adapt`, the correction: two loops on the distance e (frames) of
 * the smoothed level from target. The fast one, 2 ppm a frame, brings a
 * step (a host stall, a stream start) back within ~10 s; the slow one
 * adds e/3000 ppm a look (integral time 60 s) and so learns the host
 * device's clock difference: the level then sits on the target, not
 * drift/2 frames off it, and the next stream starts with it. Both at most
 * HDA_DRIFT_MAX; the time spent there is counted and logged (a device
 * further off than that loses or doubles sound slowly). */
static void tm_tick(HdaTiming *t, uint32_t fill, uint32_t target, int adapt, uint64_t now, const char *dir)
{
    if (now < t->tick_at) return;
    t->tick_at = now + HDA_TICK_NS;
    t->ema = t->looks++ ? t->ema + ((int64_t)fill * 256 - t->ema) / 32 : (int64_t)fill * 256;
    if (!adapt) t->ppm = 0;
    if (now - t->t_start < 1000000000ull) return;          /* the first second: the ring settles */
    if (!t->fn || fill < t->fmin) t->fmin = fill;
    if (fill > t->fmax) t->fmax = fill;
    t->fsum += fill;
    t->fn++;
    if (!adapt) return;
    const int64_t lim = (int64_t)HDA_DRIFT_MAX * 1000;
    int64_t e = t->ema / 256 - (int64_t)target;
    t->drift += e / 3;                                     /* ppm * 1000: e/3000 ppm */
    t->drift = t->drift > lim ? lim : t->drift < -lim ? -lim : t->drift;
    int64_t c = 2 * e + t->drift / 1000;
    if (c >= HDA_DRIFT_MAX || c <= -HDA_DRIFT_MAX) {
        c = c > 0 ? HDA_DRIFT_MAX : -HDA_DRIFT_MAX;
        if (!t->at_limit++)
            log_limit(4, LOG_NOTE, "audio %s: the rate correction reached its limit (%+d ppm): the host's sound device's "
                      "clock is that far from vslop's, or the stream was not run for a while", dir, (int)c);
    }
    t->ppm = (int32_t)c;
}

/* Run stream i for the time since it last ran (bounded); out = output. */
static void sd_advance(int i)
{
    HdaSd *s = &hda.sd[i];
    if (!(s->ctl & CTL_RUN) || (s->ctl & CTL_SRST) || s->err || (hda.ssync >> i & 1) || !(hda.gctl & GCTL_CRST)) return;
    uint64_t now = host_ns();
    if (now <= s->t_last) return;
    uint64_t dt = now - s->t_last;
    s->t_last = now;
    tm_gap(&hda.tm[i], dt);
    if (dt > 100000000u) {                                 /* stalled: skip the time, do not catch up */
        uint64_t cut = dt - 100000000u;
        hda.tm[i].cut_ns += cut;
        dt = 100000000u;
        if (i == SD_IN && hda.mic_primed) {                /* and the microphone's frames of that time, or */
            uint32_t r = (uint32_t)ATOM_LOAD(&mic_r), q = (uint32_t)ATOM_LOAD(&mic_w) - r;   /* the level jumps */
            uint64_t d = cut / 1000u * HDA_RATE / 1000000u;
            if (q > HDA_MIC_RING) q = 0;
            if (d > q) d = q;
            hda.mic_cut += d;
            ATOM_XCHG(&mic_r, (atom_t)(r + (uint32_t)d));
        }
    }
    uint32_t rate = fmt_rate(s->fmt), fsz = fmt_frame(s->fmt);
    s->acc += dt * rate;
    uint64_t frames = s->acc / 1000000000u;
    s->acc %= 1000000000u;
    if (!frames || !s->cbl) return;
    uint64_t want = frames * fsz;
    if (want > HDA_POLL_BYTES) want = HDA_POLL_BYTES;      /* the rest of the time is dropped */
    uint32_t left = (uint32_t)want;
    int out = i == SD_OUT;
    uint32_t rr = (uint32_t)ATOM_LOAD(&ring_r), w = (uint32_t)ATOM_LOAD(&ring_w);
    uint8_t buf[4096];
    uint32_t steps = 0, empty = 0, moved = 0;
    while (left && steps++ < 2u * 256u + 2u) {
        if (!s->bvalid && !sd_load_entry(s)) { sd_desc_error(s); break; }
        if (s->boff >= s->blen) {                          /* empty entry (or a finished one): skip */
            if (s->blen == 0 && ++empty > (s->lvi & 0xFFu)) { sd_desc_error(s); break; }   /* a list with nothing in it */
            if (s->blen && s->bioc) s->sts |= STS_BCIS;
            sd_next_entry(s);
            continue;
        }
        uint32_t take = s->blen - s->boff;
        if (take > left) take = left;
        if (take > sizeof buf) take = sizeof buf;
        if (take > s->cbl - s->lpib) take = s->cbl - s->lpib;   /* LPIB wraps at CBL */
        if (!take) { s->lpib = 0; continue; }
        if (s->boff > UINT64_MAX - s->baddr) { sd_desc_error(s); break; }
        uint64_t ga = s->baddr + s->boff;
        if (out) {
            if (!gpa_read(ga, buf, take)) { sd_desc_error(s); break; }
            for (uint32_t k = 0; k < take; ) {             /* whole frames, a part kept for the next entry */
                if (s->npart || take - k < fsz) {
                    uint32_t n = fsz - s->npart;
                    if (n > take - k) n = take - k;
                    memcpy(s->part + s->npart, buf + k, n);
                    s->npart += n; k += n;
                    if (s->npart == fsz) { out_frame(s, s->part, rate, rr, &w); s->npart = 0; }
                } else { out_frame(s, buf + k, rate, rr, &w); k += fsz; }
            }
        } else {
            for (uint32_t k = 0; k < take; ) {             /* whole frames made, written across entries as they come */
                if (!s->npart) in_frame(s, s->part, rate); /* npart: bytes of s->part already written */
                uint32_t n = fsz - s->npart;
                if (n > take - k) n = take - k;
                memcpy(buf + k, s->part + s->npart, n);
                s->npart += n; k += n;
                if (s->npart == fsz) s->npart = 0;
            }
            if (!gpa_write(ga, buf, take)) { sd_desc_error(s); break; }
        }
        moved += take;
        empty = 0;
        left -= take;
        s->boff += take;
        s->lpib += take;
        if (s->lpib >= s->cbl) s->lpib = 0;
        if (s->boff >= s->blen) {
            if (s->bioc) s->sts |= STS_BCIS;
            sd_next_entry(s);
        }
    }
    if (out) {
        ATOM_XCHG(&ring_w, (atom_t)w);
        tm_tick(&hda.tm[i], w - (uint32_t)ATOM_LOAD(&ring_r), HDA_OUT_TARGET, ATOM_LOAD(&hda_sink_paced) != 0, now, "out");
    } else if (hda.mic_primed) {                           /* the level of a ring being taken from */
        uint32_t q = (uint32_t)ATOM_LOAD(&mic_w) - (uint32_t)ATOM_LOAD(&mic_r);
        tm_tick(&hda.tm[i], q > HDA_MIC_RING ? HDA_MIC_RING : q, HDA_MIC_PREFILL, 1, now, "in");
    }
    if (moved) sd_pos_update(i);
    hda_irq();
}

static void sd_reset(HdaSd *s)
{
    memset(s, 0, sizeof *s);
}

/* ------------------------------------------------------------ registers */
static void hda_controller_reset(void)
{
    hda.intctl = hda.ssync = 0;
    hda.wakeen = hda.statests = hda.gsts = 0;
    hda.corblbase = hda.corbubase = hda.rirblbase = hda.rirbubase = 0;
    hda.corbwp = hda.corbrp = hda.rirbwp = hda.rintcnt = hda.icis = 0;
    hda.corbctl = hda.corbsts = hda.rirbctl = hda.rirbsts = hda.corbrp_rst = 0;
    hda.rirb_count = 0;
    hda.icoi = hda.icii = 0;
    hda.dplbase = hda.dpubase = 0;
    for (int i = 0; i < HDA_NSD; i++) sd_reset(&hda.sd[i]);
    codec_reset();
    ATOM_XCHG(&out_running, 0);
    ATOM_XCHG(&in_running, 0);
}

/* The register that byte `off` of the BAR belongs to: its start and size. */
static int reg_find(uint32_t off, uint32_t *start, uint32_t *size)
{
    static const uint8_t glob[][2] = {
        { R_GCAP, 2 }, { R_VMIN, 1 }, { R_VMAJ, 1 }, { R_OUTPAY, 2 }, { R_INPAY, 2 }, { R_GCTL, 4 }, { R_WAKEEN, 2 },
        { R_STATESTS, 2 }, { R_GSTS, 2 }, { R_OUTSTRMPAY, 2 }, { R_INSTRMPAY, 2 }, { R_INTCTL, 4 }, { R_INTSTS, 4 },
        { R_WALCLK, 4 }, { R_SSYNC, 4 }, { R_CORBLBASE, 4 }, { R_CORBUBASE, 4 }, { R_CORBWP, 2 }, { R_CORBRP, 2 },
        { R_CORBCTL, 1 }, { R_CORBSTS, 1 }, { R_CORBSIZE, 1 }, { R_RIRBLBASE, 4 }, { R_RIRBUBASE, 4 }, { R_RIRBWP, 2 },
        { R_RINTCNT, 2 }, { R_RIRBCTL, 1 }, { R_RIRBSTS, 1 }, { R_RIRBSIZE, 1 }, { R_ICOI, 4 }, { R_ICII, 4 },
        { R_ICIS, 2 }, { R_DPLBASE, 4 }, { R_DPUBASE, 4 },
    };
    static const uint8_t sdr[][2] = {
        { S_CTL, 3 }, { S_STS, 1 }, { S_LPIB, 4 }, { S_CBL, 4 }, { S_LVI, 2 }, { S_FIFOW, 2 }, { S_FIFOS, 2 },
        { S_FMT, 2 }, { S_BDPL, 4 }, { S_BDPU, 4 },
    };
    if (off >= R_ALIAS) {                                  /* the aliases: WALCLK, each stream's LPIB */
        uint32_t o = off - R_ALIAS;
        if (o >= R_WALCLK && o < R_WALCLK + 4) { *start = R_ALIAS + R_WALCLK; *size = 4; return 1; }
        if (o >= R_SD0 && o < R_SD0 + SD_STRIDE * HDA_NSD && (o - R_SD0) % SD_STRIDE >= S_LPIB && (o - R_SD0) % SD_STRIDE < S_LPIB + 4) {
            *start = off - (o - R_SD0) % SD_STRIDE + S_LPIB; *size = 4; return 1;
        }
        return 0;
    }
    if (off >= R_SD0 && off < R_SD0 + SD_STRIDE * HDA_NSD) {
        uint32_t b = off - (off - R_SD0) % SD_STRIDE, o = off - b;
        for (size_t k = 0; k < sizeof sdr / sizeof sdr[0]; k++)
            if (o >= sdr[k][0] && o < (uint32_t)sdr[k][0] + sdr[k][1]) { *start = b + sdr[k][0]; *size = sdr[k][1]; return 1; }
        return 0;
    }
    for (size_t k = 0; k < sizeof glob / sizeof glob[0]; k++)
        if (off >= glob[k][0] && off < (uint32_t)glob[k][0] + glob[k][1]) { *start = glob[k][0]; *size = glob[k][1]; return 1; }
    return 0;
}

static uint32_t sd_reg_rd(int i, uint32_t o)
{
    HdaSd *s = &hda.sd[i];
    switch (o) {
    case S_CTL: return s->ctl;
    case S_STS: return s->sts | ((s->ctl & CTL_RUN) ? STS_FIFORDY : 0);
    case S_LPIB: sd_advance(i); return s->lpib;            /* exact to the host clock, not to the last poll */
    case S_CBL: return s->cbl;
    case S_LVI: return s->lvi;
    case S_FIFOW: return s->fifow;
    case S_FIFOS: return i == SD_OUT ? 0xFF : 0x3F;
    case S_FMT: return s->fmt;
    case S_BDPL: return s->bdpl;
    case S_BDPU: return s->bdpu;
    }
    return 0;
}

static uint32_t reg_rd(uint32_t r)
{
    if (r >= R_ALIAS) {
        if (r == R_ALIAS + R_WALCLK) return (uint32_t)(host_ns() * 3 / 125);
        return sd_reg_rd((int)((r - R_ALIAS - R_SD0) / SD_STRIDE), S_LPIB);
    }
    if (r >= R_SD0) return sd_reg_rd((int)((r - R_SD0) / SD_STRIDE), (r - R_SD0) % SD_STRIDE);
    switch (r) {
    case R_GCAP: return (HDA_NSD - 1u) << 12 | 1u << 8 | 1u;   /* 1 output, 1 input, 0 bidirectional, 1 SDO, 64-bit */
    case R_VMIN: return 0;
    case R_VMAJ: return 1;
    case R_OUTPAY: return 0x3C;
    case R_INPAY: return 0x1D;
    case R_GCTL: return hda.gctl;
    case R_WAKEEN: return hda.wakeen;
    case R_STATESTS: return hda.statests;
    case R_GSTS: return hda.gsts;
    case R_INTCTL: return hda.intctl;
    case R_INTSTS: return hda_intsts();
    case R_WALCLK: return (uint32_t)(host_ns() * 3 / 125);   /* 24 MHz */
    case R_SSYNC: return hda.ssync;
    case R_CORBLBASE: return hda.corblbase;
    case R_CORBUBASE: return hda.corbubase;
    case R_CORBWP: return hda.corbwp;
    case R_CORBRP: return (uint32_t)(hda.corbrp_rst ? 0x8000u : 0u) | hda.corbrp;
    case R_CORBCTL: return hda.corbctl;
    case R_CORBSTS: return hda.corbsts;
    case R_CORBSIZE: case R_RIRBSIZE: return 0x42;          /* 256 entries, the only size */
    case R_RIRBLBASE: return hda.rirblbase;
    case R_RIRBUBASE: return hda.rirbubase;
    case R_RIRBWP: return hda.rirbwp;
    case R_RINTCNT: return hda.rintcnt;
    case R_RIRBCTL: return hda.rirbctl;
    case R_RIRBSTS: return hda.rirbsts;
    case R_ICOI: return hda.icoi;
    case R_ICII: return hda.icii;
    case R_ICIS: return hda.icis;
    case R_DPLBASE: return hda.dplbase;
    case R_DPUBASE: return hda.dpubase;
    }
    return 0;
}

static void sd_ctl_write(int i, uint32_t v)
{
    HdaSd *s = &hda.sd[i];
    uint32_t old = s->ctl;
    v &= 0xFF001Fu;
    if ((old & CTL_RUN) && !(v & CTL_RUN)) sd_advance(i);  /* stopping: up to now first */
    if (v & CTL_SRST) {                                    /* stream reset: everything but the bit itself */
        sd_reset(s);
        s->ctl = CTL_SRST;
    } else {
        s->ctl = v;
        if ((v & CTL_RUN) && (!(old & CTL_RUN) || (old & CTL_SRST))) {   /* start */
            s->t_last = host_ns();
            s->acc = 0;
            s->err = 0;
            tm_start(&hda.tm[i], s->t_last);
            if (i == SD_IN) mic_discard();                 /* a recording starts with what the microphone hears from now */
        }
    }
    if (i == SD_OUT) ATOM_XCHG(&out_running, (s->ctl & CTL_RUN) && !(s->ctl & CTL_SRST));
    if (i == SD_IN) ATOM_XCHG(&in_running, (s->ctl & CTL_RUN) && !(s->ctl & CTL_SRST));
    hda_irq();
}

static void sd_reg_wr(int i, uint32_t o, uint32_t v, uint32_t m)
{
    HdaSd *s = &hda.sd[i];
    switch (o) {
    case S_CTL: sd_ctl_write(i, (s->ctl & ~m) | (v & m)); return;
    case S_STS: s->sts &= (uint8_t)~(v & m & (STS_BCIS | STS_FIFOE | STS_DESE)); hda_irq(); return;
    case S_CBL: s->cbl = (s->cbl & ~m) | (v & m); if (s->lpib >= s->cbl) s->lpib = 0; return;
    case S_LVI: s->lvi = (uint16_t)(((s->lvi & ~m) | (v & m)) & 0xFF); return;
    case S_FIFOW: s->fifow = (uint16_t)(((s->fifow & ~m) | (v & m)) & 7); return;
    case S_FMT: s->fmt = (uint16_t)(((s->fmt & ~m) | (v & m)) & 0x7F7F); s->npart = 0; return;
    case S_BDPL: s->bdpl = ((s->bdpl & ~m) | (v & m)) & ~0x7Fu; s->bvalid = 0; return;
    case S_BDPU: s->bdpu = (s->bdpu & ~m) | (v & m); s->bvalid = 0; return;
    default: return;                                       /* LPIB, FIFOS: read-only */
    }
}

/* A write of the bytes `m` selects (in the register's own position) of
 * register r: v holds the written bytes. */
static void reg_wr(uint32_t r, uint32_t v, uint32_t m)
{
    if (r >= R_ALIAS) return;                              /* the aliases are read-only */
    if (r == R_GCTL) {
        uint32_t old = hda.gctl;
        hda.gctl = ((hda.gctl & ~m) | (v & m)) & 0x103u;
        if (!(hda.gctl & GCTL_CRST) && (old & GCTL_CRST)) hda_controller_reset();
        if ((hda.gctl & GCTL_CRST) && !(old & GCTL_CRST)) { hda.statests |= 1; codec_reset(); }   /* codec 0 says it is there */
        hda_irq();
        return;
    }
    if (!(hda.gctl & GCTL_CRST)) return;                   /* in reset: only GCTL can be written */
    if (r >= R_SD0) { sd_reg_wr((int)((r - R_SD0) / SD_STRIDE), (r - R_SD0) % SD_STRIDE, v, m); return; }
    switch (r) {
    case R_WAKEEN: hda.wakeen = (uint16_t)(((hda.wakeen & ~m) | (v & m)) & 0x7FFF); hda_irq(); break;
    case R_STATESTS: hda.statests &= (uint16_t)~(v & m); hda_irq(); break;
    case R_GSTS: hda.gsts &= (uint16_t)~(v & m & 2); break;
    case R_INTCTL: hda.intctl = ((hda.intctl & ~m) | (v & m)) & (INT_GIE | INT_CIE | ((1u << HDA_NSD) - 1)); hda_irq(); break;
    case R_SSYNC: hda.ssync = ((hda.ssync & ~m) | (v & m)) & ((1u << HDA_NSD) - 1);
        for (int i = 0; i < HDA_NSD; i++) if (hda.ssync >> i & 1) hda.sd[i].t_last = host_ns();   /* held: no time passes */
        break;
    case R_CORBLBASE: hda.corblbase = ((hda.corblbase & ~m) | (v & m)) & ~0x7Fu; break;
    case R_CORBUBASE: hda.corbubase = (hda.corbubase & ~m) | (v & m); break;
    case R_CORBWP: hda.corbwp = (uint16_t)(((hda.corbwp & ~m) | (v & m)) & 0xFF); corb_run(); break;
    case R_CORBRP:
        if (m & 0xFF00) {
            hda.corbrp_rst = (v & 0x8000) != 0;
            if (hda.corbrp_rst) hda.corbrp = 0;
        }
        break;
    case R_CORBCTL: hda.corbctl = (uint8_t)(((hda.corbctl & ~m) | (v & m)) & 3); corb_run(); break;
    case R_CORBSTS: hda.corbsts &= (uint8_t)~(v & m & CORB_MEI); hda_irq(); break;
    case R_RIRBLBASE: hda.rirblbase = ((hda.rirblbase & ~m) | (v & m)) & ~0x7Fu; break;
    case R_RIRBUBASE: hda.rirbubase = (hda.rirbubase & ~m) | (v & m); break;
    case R_RIRBWP: if ((m & 0xFF00) && (v & 0x8000)) { hda.rirbwp = 0; hda.rirb_count = 0; } break;
    case R_RINTCNT: hda.rintcnt = (uint16_t)(((hda.rintcnt & ~m) | (v & m)) & 0xFF); break;
    case R_RIRBCTL: hda.rirbctl = (uint8_t)(((hda.rirbctl & ~m) | (v & m)) & 7); hda_irq(); break;
    case R_RIRBSTS: hda.rirbsts &= (uint8_t)~(v & m & (RIRB_RINTFL | RIRB_OIS)); hda_irq(); break;
    case R_ICOI: hda.icoi = (hda.icoi & ~m) | (v & m); break;
    case R_ICIS:
        if (m & 0xFF) {
            if (v & ICIS_IRV) hda.icis &= (uint16_t)~ICIS_IRV;
            if ((v & ICIS_ICB) && !(hda.corbctl & CORB_RUN)) {   /* immediate command: answered at once */
                uint32_t resp;
                if (codec_verb(hda.icoi, &resp)) { hda.icii = resp; hda.icis |= ICIS_IRV; }
            }
        }
        break;
    case R_DPLBASE: hda.dplbase = ((hda.dplbase & ~m) | (v & m)) & ~0x7Eu; break;
    case R_DPUBASE: hda.dpubase = (hda.dpubase & ~m) | (v & m); break;
    default: break;                                        /* read-only */
    }
}

static uint64_t hda_mmio_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    if (a < hda.base || a - hda.base >= HDA_BAR || sz < 1 || sz > 8) return 0;
    uint32_t off = (uint32_t)(a - hda.base), start = 0, size = 0, have = UINT32_MAX;
    uint32_t val = 0;
    uint64_t v = 0;
    for (int k = 0; k < sz && off + (uint32_t)k < HDA_BAR; k++) {
        uint32_t o = off + (uint32_t)k;
        if (!reg_find(o, &start, &size)) continue;
        if (start != have) { val = reg_rd(start); have = start; }   /* each register read once per access */
        v |= (uint64_t)((val >> (8 * (o - start))) & 0xFF) << (8 * k);
    }
    log_debug("hda", "hda: read +%X size %d = %llX", (unsigned)off, sz, (unsigned long long)v);
    return v;
}

static void hda_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    if (a < hda.base || a - hda.base >= HDA_BAR || sz < 1 || sz > 8) return;
    uint32_t off = (uint32_t)(a - hda.base);
    log_debug("hda", "hda: write +%X size %d value %llX", (unsigned)off, sz, (unsigned long long)v);
    for (int k = 0; k < sz && off + (uint32_t)k < HDA_BAR; ) {
        uint32_t o = off + (uint32_t)k, start, size;
        if (!reg_find(o, &start, &size)) { k++; continue; }
        uint32_t rv = 0, rm = 0;                           /* this register's bytes in the write */
        while (k < sz && off + (uint32_t)k < start + size) {
            uint32_t b = off + (uint32_t)k - start;
            rv |= (uint32_t)((v >> (8 * k)) & 0xFF) << (8 * b);
            rm |= 0xFFu << (8 * b);
            k++;
        }
        reg_wr(start, rv, rm);
    }
}

/* ------------------------------------------------------------ poll, stat */
void hda_poll(void)
{
    if (!g_audio || !hda.pci) return;
    for (int i = 0; i < HDA_NSD; i++) sd_advance(i);
}

int hda_service(int (*held)(void))
{
    static int idle;                                       /* (only the calling thread's: the sound clock) */
    if (!ATOM_LOAD(&out_running) && !ATOM_LOAD(&in_running)) { idle = 1; return 0; }   /* nothing to run: no lock taken */
    int wake = 0;
    uint64_t t0 = host_ns();
    LOCK();
    uint64_t t1 = host_ns(), wait = t1 - t0;
    if (hda.clk_last && !idle && t1 > hda.clk_last) {    /* (not across a stretch with no stream) */
        uint64_t g = t1 - hda.clk_last;
        hist_add(hda.clk_hist, g);
        hda.clk_runs++;
        if (g > hda.clk_max) hda.clk_max = g;
    }
    hda.clk_last = t1;
    idle = 0;
    if (wait > hda.clk_wait_max) hda.clk_wait_max = wait;
    if (wait > HDA_LATE_NS) hda.clk_wait_late++;
    if (g_audio && hda.pci) {
        if (held && held()) {                          /* paused, a snapshot, the debugger: no time passes */
            uint64_t now = host_ns();
            for (int i = 0; i < HDA_NSD; i++) hda.sd[i].t_last = now;
            if (ATOM_LOAD(&mic_w) != ATOM_LOAD(&mic_r) || hda.mic_primed) mic_discard();
        } else {
            int was = hda.pci->irq_level;
            hda_poll();
            /* through the PIC the interrupt waits for CPU 0's inject(): bring
             * it out of the guest (the I/O APIC and MSI deliver at once) */
            wake = !g_apic && hda.pci->irq_level && !was;
        }
    }
    UNLOCK();
    if (wake) kick();
    return 1;
}

uint32_t hda_audio_take(int16_t *out, uint32_t frames)
{
    uint32_t r = (uint32_t)ATOM_LOAD(&ring_r), w = (uint32_t)ATOM_LOAD(&ring_w);
    uint32_t n = w - r;
    if (n > HDA_RING) n = HDA_RING;                        /* cannot happen; a guard for the copy below */
    if (n > frames) n = frames;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = ((r + k) & (HDA_RING - 1)) * 2;
        out[2 * k] = ring[i];
        out[2 * k + 1] = ring[i + 1];
    }
    ATOM_XCHG(&ring_r, (atom_t)(r + n));
    return n;
}
int hda_audio_playing(void) { return ATOM_LOAD(&out_running) != 0; }

void hda_mic_set(int on) { ATOM_XCHG(&mic_on, on ? 1 : 0); }
int hda_mic_on(void) { return ATOM_LOAD(&mic_on) != 0; }
int hda_mic_wanted(void) { return g_audio && ATOM_LOAD(&mic_on) && ATOM_LOAD(&in_running); }

uint32_t hda_mic_put(const int16_t *in, uint32_t frames)
{
    if (!ATOM_LOAD(&mic_on)) return 0;                     /* off: nothing is kept */
    uint32_t w = (uint32_t)ATOM_LOAD(&mic_w), r = (uint32_t)ATOM_LOAD(&mic_r);
    uint32_t room = HDA_MIC_RING - (w - r > HDA_MIC_RING ? HDA_MIC_RING : w - r);
    uint32_t n = frames < room ? frames : room;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t i = ((w + k) & (HDA_MIC_RING - 1)) * 2;
        mic_ring[i] = in[2 * k];
        mic_ring[i + 1] = in[2 * k + 1];
    }
    ATOM_XCHG(&mic_w, (atom_t)(w + n));
    if (n < frames) ATOM_XCHG(&mic_dropped, ATOM_LOAD(&mic_dropped) + (atom_t)(frames - n));
    return n;
}
uint32_t hda_audio_queued(void)
{
    uint32_t n = (uint32_t)ATOM_LOAD(&ring_w) - (uint32_t)ATOM_LOAD(&ring_r);
    return n > HDA_RING ? HDA_RING : n;
}

/* The bucket that p (0-1) of n gaps are below: its top, in us. */
static uint64_t hist_pct(const uint32_t *h, uint64_t n, double p)
{
    uint64_t want = (uint64_t)((double)n * p), seen = 0;
    for (int b = 0; b < HDA_HIST; b++) {
        seen += h[b];
        if (seen > want || b == HDA_HIST - 1) return 1ull << b;
    }
    return 0;
}
/* One direction's timing: "ring 20/31/45 ms (min/avg/max, target 30), rate
 * correction +12 ppm (clock difference learnt +10 ppm, 0 s at the limit);
 * longest without a run 9.1 ms, 0 late stretches over 20 ms, 0 ms not
 * caught up". A run is any advance of the stream: the sound clock, CPU 0's
 * poll, a guest read of LPIB. */
static int tm_stat(char *o, size_t n, const HdaTiming *t, uint32_t target)
{
    char lv[96] = "ring level not measured (no stream has run for a second)";
    if (t->fn)
        snprintf(lv, sizeof lv, "ring %.1f/%.1f/%.1f ms (min/avg/max, target %.0f)", t->fmin / 48.0,
                 (double)t->fsum / (double)t->fn / 48.0, t->fmax / 48.0, target / 48.0);
    if (!t->gaps) return snprintf(o, n, "%s; the stream has not run", lv);
    return snprintf(o, n, "%s, rate correction %+d ppm (clock difference learnt %+.0f ppm, %.1f s at the +-%d limit); "
                    "longest without a run %.1f ms, %llu late stretches over %llu ms, %llu ms not caught up",
                    lv, (int)t->ppm, (double)t->drift / 1000.0, (double)t->at_limit * (HDA_TICK_NS / 1e9), HDA_DRIFT_MAX,
                    (double)t->late_max / 1e6, (unsigned long long)t->late, (unsigned long long)(HDA_LATE_NS / 1000000u),
                    (unsigned long long)(t->cut_ns / 1000000u));
}

void hda_stat(char *out, size_t n)
{
    const HdaSd *s = &hda.sd[SD_OUT], *si = &hda.sd[SD_IN];
    int run = (s->ctl & CTL_RUN) && !(s->ctl & CTL_SRST), irun = (si->ctl & CTL_RUN) && !(si->ctl & CTL_SRST);
    size_t k = 0;
    int w = snprintf(out, n, "audio: HD Audio, sink %s%s; output %s, %u Hz %u ch, %llu frames played, %llu dropped (sink behind), "
             "%ld underruns (%.1f ms of silence), %llu descriptor errors; DAC %s gain %u/%u",
             g_audio_sink, hda_sink_desc[0] ? hda_sink_desc : "", run ? "running" : "stopped", (unsigned)fmt_rate(s->fmt),
             (unsigned)(s->fmt & 0xF) + 1, (unsigned long long)hda.frames_out, (unsigned long long)hda.frames_dropped,
             (long)ATOM_LOAD(&hda_sink_underruns), (double)ATOM_LOAD(&hda_sink_silence) / 48.0, (unsigned long long)hda.desc_errors,
             (hda.c.dac_amp[0] & 0x80) ? "muted," : "", (unsigned)(hda.c.dac_amp[0] & 0x7F), (unsigned)AMP_STEPS);
    if (w < 0 || (size_t)w >= n) return;
    k += (size_t)w;
    w = snprintf(out + k, n - k, "; microphone %s (%s%s), input %s, %u Hz %u ch, device %s (opened %ld times), "
             "%llu frames recorded, %llu underruns (%.1f ms of silence), %llu skipped (%llu times over %u ms queued), "
             "%ld dropped (ring full), %llu thrown away (not recording or paused)",
             ATOM_LOAD(&mic_on) ? "on" : "off", g_mic_src == MIC_SRC_TONE ? "tone" : "host", hda_mic_desc,
             irun ? "running" : "stopped", (unsigned)fmt_rate(si->fmt), (unsigned)(si->fmt & 0xF) + 1,
             ATOM_LOAD(&hda_mic_open) ? "open" : "closed", (long)ATOM_LOAD(&hda_mic_opens),
             (unsigned long long)hda.mic_frames, (unsigned long long)hda.mic_underruns, (double)hda.mic_silence / 48.0,
             (unsigned long long)hda.mic_skipped, (unsigned long long)hda.mic_skips, HDA_MIC_MAXQ / 48u,
             (long)ATOM_LOAD(&mic_dropped), (unsigned long long)hda.mic_discarded);
    if (w < 0 || (size_t)w >= n - k) return;
    k += (size_t)w;
    w = snprintf(out + k, n - k, "\naudio out: ");
    if (w < 0 || (size_t)w >= n - k) return;
    k += (size_t)w;
    w = tm_stat(out + k, n - k, &hda.tm[SD_OUT], HDA_OUT_TARGET);
    if (w < 0 || (size_t)w >= n - k) return;
    k += (size_t)w;
    w = snprintf(out + k, n - k, "\naudio in: ");
    if (w < 0 || (size_t)w >= n - k) return;
    k += (size_t)w;
    w = tm_stat(out + k, n - k, &hda.tm[SD_IN], HDA_MIC_PREFILL);
    if (w < 0 || (size_t)w >= n - k) return;
    k += (size_t)w;
    if (hda.mic_cut) {
        w = snprintf(out + k, n - k, " (the microphone's %.1f ms of it dropped)", (double)hda.mic_cut / 48.0);
        if (w < 0 || (size_t)w >= n - k) return;
        k += (size_t)w;
    }
    (void)snprintf(out + k, n - k, "\naudio clock: %llu runs while a stream ran, every (power-of-two buckets) p50 <= %llu us, p99 <= %llu us, "
                   "longest %.1f ms; waited for the device lock at most %.1f ms (%llu times over %llu ms)",
                   (unsigned long long)hda.clk_runs, (unsigned long long)hist_pct(hda.clk_hist, hda.clk_runs, 0.5),
                   (unsigned long long)hist_pct(hda.clk_hist, hda.clk_runs, 0.99), (double)hda.clk_max / 1e6,
                   (double)hda.clk_wait_max / 1e6, (unsigned long long)hda.clk_wait_late,
                   (unsigned long long)(HDA_LATE_NS / 1000000u));
}

/* ------------------------------------------------------------ PCI */
static void hda_cfg_written(PciFn *f)
{
    uint64_t a = pci_bar_addr(f, 0);
    hda.base = a;
    if (a) bus_move_mmio(hda.mmio, a, a + HDA_BAR - 1);
    else bus_move_mmio(hda.mmio, 1, 0);
    pci_irq(f, f->irq_level);
}

static void hda_pci_add(void)
{
    PciFn *f = pci_fn_new(HDA_SLOT, 0, 0x8086, 0x2668, 0x04030001u, 0x00);   /* ICH6 HD Audio, class 0403, revision 1 */
    for (int k = 0x40; k < 0x100; k++) f->wmask[k] = 0;
    f->wmask[0x40] = 0x01;                                 /* HDCTL: low-power clock select (kept, no effect) */
    f->wmask[0x44] = 0x07;                                 /* TCSEL: traffic class (Linux clears it) */
    pci_put16(f, 0x2C, 0x1AF4); pci_put16(f, 0x2E, 0x1100);
    pci_bar_mem(f, 0, HDA_BAR, 1, 0);
    f->cfg[0x3D] = 1;                                      /* INTA# */
    pci_add_msi(f, HDA_MSI_AT);
    f->cfg_written = hda_cfg_written;
    hda.pci = f;
    hda.base = 0;
    bus_move_mmio(hda.mmio, 1, 0);
    hda.gctl = 0;                                          /* in reset until the driver takes it out */
    hda_controller_reset();
    memset(hda.rs_prev, 0, sizeof hda.rs_prev);
    memset(hda.rs_cur, 0, sizeof hda.rs_cur);
    hda.rs_frac = 0;
}

void hda_register(void)
{
    if (!g_audio) {
        if (ATOM_LOAD(&mic_on)) die("-mic: the microphone is the sound card's input: it needs -audio");
        return;
    }
    double g = 65536.0;                                    /* 0 dB at the top step, 1 dB less each step down */
    for (int k = (int)AMP_STEPS; k >= 0; k--) {
        hda_gain_q16[k] = (uint32_t)(g + 0.5);
        g *= 0.89125093813374552;                          /* 10^(-1/20) */
    }
    hda.mmio = bus_add_mmio(1, 0, hda_mmio_rd, hda_mmio_wr, NULL);
    pci_add_device(hda_pci_add);
}

/* ------------------------------------------------------------ snapshot */
#define HDA_SNAP_VER 2              /* 2 (0.7): version 1's fields, then the ADC's and the microphone pin's */
static void snap_put_sd(SnapBuf *b, const HdaSd *s)
{
    snap_pu32(b, s->ctl); snap_pu8(b, s->sts); snap_pu32(b, s->lpib); snap_pu32(b, s->cbl);
    snap_pu16(b, s->lvi); snap_pu16(b, s->fifow); snap_pu16(b, s->fmt); snap_pu32(b, s->bdpl); snap_pu32(b, s->bdpu);
    snap_pu32(b, s->bidx); snap_pu8(b, s->bvalid); snap_pu8(b, s->bioc); snap_pu8(b, s->err);
    snap_pu64(b, s->baddr); snap_pu32(b, s->blen); snap_pu32(b, s->boff);
    snap_pu32(b, s->npart); snap_put(b, s->part, sizeof s->part);
}
static int snap_get_sd(SnapRd *r, HdaSd *s)
{
    int ok = snap_gu32(r, &s->ctl) && snap_gu8(r, &s->sts) && snap_gu32(r, &s->lpib) && snap_gu32(r, &s->cbl) &&
             snap_gu16(r, &s->lvi) && snap_gu16(r, &s->fifow) && snap_gu16(r, &s->fmt) && snap_gu32(r, &s->bdpl) &&
             snap_gu32(r, &s->bdpu) && snap_gu32(r, &s->bidx) && snap_gu8(r, &s->bvalid) && snap_gu8(r, &s->bioc) &&
             snap_gu8(r, &s->err) && snap_gu64(r, &s->baddr) && snap_gu32(r, &s->blen) && snap_gu32(r, &s->boff) &&
             snap_gu32(r, &s->npart) && snap_get(r, s->part, sizeof s->part);
    /* the ranges the registers and the engine keep */
    return ok && s->bidx <= 0xFF && s->lvi <= 0xFF && s->npart < fmt_frame(s->fmt) && (s->lpib < s->cbl || !s->lpib) &&
           s->boff <= s->blen && !(s->bdpl & 0x7F);
}
void snap_save_hda(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_audio != 0));
    if (g_audio) {
        const Hda *h = &hda;
        const HdaCodec *c = &h->c;
        snap_pu8(&b, HDA_SNAP_VER);
        snap_pu32(&b, h->gctl); snap_pu32(&b, h->intctl); snap_pu32(&b, h->ssync);
        snap_pu16(&b, h->wakeen); snap_pu16(&b, h->statests); snap_pu16(&b, h->gsts);
        snap_pu32(&b, h->corblbase); snap_pu32(&b, h->corbubase); snap_pu32(&b, h->rirblbase); snap_pu32(&b, h->rirbubase);
        snap_pu16(&b, h->corbwp); snap_pu16(&b, h->corbrp); snap_pu16(&b, h->rirbwp); snap_pu16(&b, h->rintcnt); snap_pu16(&b, h->icis);
        snap_pu8(&b, h->corbctl); snap_pu8(&b, h->corbsts); snap_pu8(&b, h->rirbctl); snap_pu8(&b, h->rirbsts); snap_pu8(&b, h->corbrp_rst);
        snap_pu32(&b, h->rirb_count); snap_pu32(&b, h->icoi); snap_pu32(&b, h->icii); snap_pu32(&b, h->dplbase); snap_pu32(&b, h->dpubase);
        snap_pu32(&b, HDA_NSD);
        for (int i = 0; i < HDA_NSD; i++) snap_put_sd(&b, &h->sd[i]);
        snap_pu16(&b, c->dac_fmt); snap_pu8(&b, c->dac_stream); snap_pu8(&b, c->dac_amp[0]); snap_pu8(&b, c->dac_amp[1]);
        snap_put(&b, c->pwr, NID_V1_COUNT);
        snap_pu8(&b, c->pin_ctl); snap_pu8(&b, c->pin_unsol); snap_pu8(&b, c->pin_eapd); snap_pu8(&b, c->chan_cnt);
        snap_pu32(&b, c->pin_cfg); snap_pu32(&b, c->subsys);
        /* version 2 */
        snap_put(&b, c->pwr + NID_V1_COUNT, NID_COUNT - NID_V1_COUNT);
        snap_pu16(&b, c->adc_fmt); snap_pu8(&b, c->adc_stream); snap_pu8(&b, c->adc_amp[0]); snap_pu8(&b, c->adc_amp[1]);
        snap_pu8(&b, c->mic_ctl); snap_pu8(&b, c->mic_unsol); snap_pu32(&b, c->mic_cfg);
    }
    snap_section(out, SNAP_T_HDA, &b);
}
int snap_load_hda(SnapRd *r, int apply)
{
    uint8_t present, ver;
    uint32_t nsd;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_audio != 0))
        return snap_fail("the snapshot was taken %s -audio; this machine is %s it", present ? "with" : "without", g_audio ? "with" : "without");
    if (!present) return 1;
    Hda *t = (Hda *)malloc(sizeof *t);
    if (!t) return snap_fail("out of memory");
    *t = hda;
    HdaCodec *c = &t->c;
    int ok = snap_gu8(r, &ver) && ver >= 1 && ver <= HDA_SNAP_VER &&
             snap_gu32(r, &t->gctl) && snap_gu32(r, &t->intctl) && snap_gu32(r, &t->ssync) &&
             snap_gu16(r, &t->wakeen) && snap_gu16(r, &t->statests) && snap_gu16(r, &t->gsts) &&
             snap_gu32(r, &t->corblbase) && snap_gu32(r, &t->corbubase) && snap_gu32(r, &t->rirblbase) && snap_gu32(r, &t->rirbubase) &&
             snap_gu16(r, &t->corbwp) && snap_gu16(r, &t->corbrp) && snap_gu16(r, &t->rirbwp) && snap_gu16(r, &t->rintcnt) &&
             snap_gu16(r, &t->icis) && snap_gu8(r, &t->corbctl) && snap_gu8(r, &t->corbsts) && snap_gu8(r, &t->rirbctl) &&
             snap_gu8(r, &t->rirbsts) && snap_gu8(r, &t->corbrp_rst) && snap_gu32(r, &t->rirb_count) && snap_gu32(r, &t->icoi) &&
             snap_gu32(r, &t->icii) && snap_gu32(r, &t->dplbase) && snap_gu32(r, &t->dpubase) &&
             snap_gu32(r, &nsd) && nsd == HDA_NSD;
    for (int i = 0; ok && i < HDA_NSD; i++) ok = snap_get_sd(r, &t->sd[i]);
    ok = ok && snap_gu16(r, &c->dac_fmt) && snap_gu8(r, &c->dac_stream) && snap_gu8(r, &c->dac_amp[0]) &&
         snap_gu8(r, &c->dac_amp[1]) && snap_get(r, c->pwr, NID_V1_COUNT) && snap_gu8(r, &c->pin_ctl) &&
         snap_gu8(r, &c->pin_unsol) && snap_gu8(r, &c->pin_eapd) && snap_gu8(r, &c->chan_cnt) &&
         snap_gu32(r, &c->pin_cfg) && snap_gu32(r, &c->subsys);
    if (ok && ver >= 2)
        ok = snap_get(r, c->pwr + NID_V1_COUNT, NID_COUNT - NID_V1_COUNT) && snap_gu16(r, &c->adc_fmt) &&
             snap_gu8(r, &c->adc_stream) && snap_gu8(r, &c->adc_amp[0]) && snap_gu8(r, &c->adc_amp[1]) &&
             snap_gu8(r, &c->mic_ctl) && snap_gu8(r, &c->mic_unsol) && snap_gu32(r, &c->mic_cfg);
    else if (ok) codec_input_defaults(c);                  /* version 1: the codec had no input side */
    ok = ok && t->corbwp <= 0xFF && t->corbrp <= 0xFF && t->rirbwp <= 0xFF && t->rintcnt <= 0xFF &&
         (c->dac_amp[0] & 0x7F) <= AMP_STEPS && (c->dac_amp[1] & 0x7F) <= AMP_STEPS &&
         (c->adc_amp[0] & 0x7F) <= AMP_STEPS && (c->adc_amp[1] & 0x7F) <= AMP_STEPS &&
         !(t->corblbase & 0x7F) && !(t->rirblbase & 0x7F);
    if (!ok) { free(t); return snap_fail("the snapshot's HD Audio section is damaged"); }
    if (apply) {
        LOCK();
        uint64_t now = host_ns();
        for (int i = 0; i < HDA_NSD; i++) { t->sd[i].t_last = now; t->sd[i].acc = 0; }   /* the host clock starts again here */
        t->pci = hda.pci; t->mmio = hda.mmio; t->base = hda.base;
        hda = *t;
        mic_discard();                                     /* the ring holds this run's sound, not the snapshot's */
        ATOM_XCHG(&out_running, (hda.sd[SD_OUT].ctl & CTL_RUN) && !(hda.sd[SD_OUT].ctl & CTL_SRST));
        ATOM_XCHG(&in_running, (hda.sd[SD_IN].ctl & CTL_RUN) && !(hda.sd[SD_IN].ctl & CTL_SRST));
        UNLOCK();
    }
    free(t);
    return 1;
}
