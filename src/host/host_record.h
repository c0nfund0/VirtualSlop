/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * host_record.h - screenshots and screen recordings (docs/USAGE.md
 * "Screenshots and recording"; the settings are core/capture.h). Linked
 * into both programs; called by the platform files, the control port
 * (through ctl_media, control.h) and the windows' menus.
 *
 * Recording. Two threads per recording, so a vCPU never waits for it:
 *  - the grabber wakes at a fixed rate (fps), draws the screen the way the
 *    window does (dev_display.h's display_render(): every mode, text,
 *    mode 13h, the VGA framebuffer, the virtio GPU), scales it into the
 *    recording's size if the screen has another (as large as fits, same
 *    shape, black bars: the size never changes inside one file), and
 *    hands a changed picture to the writer through a bounded queue
 *    (REC_POOL pictures). A full queue drops the picture and counts it;
 *    a tick the grabber was too late for is counted too. The picture is
 *    read without the device lock except for the moments display_render()
 *    takes it, as the window's repaint does.
 *  - the writer encodes and writes: one video frame per tick (a tick with
 *    no new picture repeats the last one), and the sound (-audio) as the
 *    host sink takes it from the sound card (host_audio.c's tap), placed
 *    by the host clock: silence where the guest plays none, so sound and
 *    picture stay together (within about 50-150 ms).
 * Encoders (RecEncOps): rec_avi.c (MJPEG video + 16-bit PCM in AVI; both
 * builds; written here, no library) and, on Windows, rec_mf_win.c (H.264 +
 * AAC in MP4 through Media Foundation, which Windows 10/11 have built in;
 * mfplat.dll is loaded at run time, so a Windows without it - the N
 * editions - still runs vslop and records AVI).
 * Stops: `record stop`, vslop's exit (the platform calls
 * host_record_stop(); also an atexit handler), a write error (a full
 * drive), or less than REC_FREE_MIN free on the drive: the recording ends,
 * its file is finished so it plays, and the machine runs on; `record
 * status` and `stat` say why. An AVI is split into parts of at most
 * 1 GB (NAME-2.avi, ...): AVI 1.0's 32-bit sizes.
 * Files: created new (an existing file is never overwritten), readable by
 * this user only (host_file_private()).
 */
#ifndef VSLOP_HOST_HOST_RECORD_H
#define VSLOP_HOST_HOST_RECORD_H
#include <stdio.h>
#include "core/base.h"
#include "core/capture.h"

#define REC_POOL      3                 /* pictures between the grabber and the writer */
#define REC_QUEUE     8                 /* queue entries (>= REC_POOL) */
#define REC_AUDIO_RING (1u << 18)       /* sound frames waiting for the writer (5.4 s) */
#define REC_FREE_MIN  (512ull << 20)    /* stop when the drive has less free */
#define REC_MAX_W     3840              /* the default size is scaled down into 3840x2160 */
#define REC_MAX_H     2160

/* ---- encoders */
typedef struct {
    int w, h, fps;                      /* even sizes */
    int audio;                          /* a sound track: 48 kHz, stereo, 16-bit */
} RecFormat;
typedef struct RecEncOps {
    const char *name;                   /* "MJPEG + PCM, AVI" */
    const char *ext;                    /* ".avi" */
    uint64_t max_bytes;                 /* a file this large is ended and the next part begun; 0 = no limit */
    /* f: the new, empty file at path (the encoder writes to it, or closes
     * it and opens path itself). NULL = err says why (f is closed). */
    void *(*open)(const char *path, FILE *f, const RecFormat *fmt, char *err, size_t errn);
    /* one frame: px (w * h, 0x00RRGGBB) or NULL = the same picture again */
    int (*video)(void *e, const uint32_t *px);
    int (*audio)(void *e, const int16_t *s, uint32_t frames);   /* interleaved L/R */
    uint64_t (*size)(void *e);          /* bytes written so far */
    int (*close)(void *e);              /* finish the file; 1 = it is whole */
    const char *(*error)(void *e);      /* why the last call failed */
} RecEncOps;
extern const RecEncOps rec_avi_ops;     /* rec_avi.c */
#ifdef _WIN32
extern const RecEncOps rec_mf_ops;      /* rec_mf_win.c */
#endif

/* ---- the platform's calls */
/* Before the sandbox is prepared (Linux: Landlock rules are made from the
 * list then): the capture folder (made now if it is the default one and
 * the control port is on) and -record's folder go on its path list. */
void host_record_sandbox(int control_on);
/* After the sandbox is applied and the machine runs: -record FILE. */
void host_record_begin(void);
/* End a recording and finish its file (vslop's exit paths; idempotent). */
void host_record_stop(void);
int host_record_active(void);
/* The window's menu: start (a timestamped file in the capture folder) or
 * stop; msg says what happened. 1 = ok. */
int host_record_toggle(char *msg, size_t n);
/* A PNG of the screen in the capture folder, NAME or a timestamped name;
 * msg = its path, or why not. 1 = ok. */
int host_screenshot(const char *name, char *msg, size_t n);
int host_screenshot_head(int head, const char *name, char *msg, size_t n);   /* monitor head + 1 (-monitors) */

/* ---- the control port's side (ctl_media) and tests */
int host_record_cmd(const char *args, char *msg, size_t n);   /* "start [NAME] [fps=N] [size=WxH]", "stop", "status" */
void host_record_stat(char *out, size_t n);
void host_record_register(void);        /* ctl_media = these; the audio tap */
/* Tests: other encoders (NULL = the build's own) */
void host_record_set_encoders(const RecEncOps *primary, const RecEncOps *fallback);
/* Tests: the frame source (NULL = dev_display.h's) */
void host_record_set_source(int (*size)(int *w, int *h), void (*render)(uint32_t *out, int w, int h, uint32_t ms));
/* What the last (or current) recording did. */
typedef struct {
    uint64_t ticks, pictures, dropped, audio_frames, bytes;
    int w, h, fps, parts;
} RecStats;
void host_record_stats(RecStats *s);

#endif /* VSLOP_HOST_HOST_RECORD_H */
