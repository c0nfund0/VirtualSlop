/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * capture.h - the settings of screenshots and recordings (docs/USAGE.md
 * "Screenshots and recording"): the options, the folder, the file names.
 * Platform-free; the work (threads, encoders, files) is the host's,
 * src/host/host_record.c.
 *
 *   -record FILE[,fps=N][,size=WxH]   record from the start: FILE.avi
 *            (MJPEG + PCM, both builds) or FILE.mp4 (H.264 + AAC, Windows'
 *            Media Foundation); no extension = the build's default
 *   -capture-dir DIR   where the control port's `screenshot` and
 *            `record start [NAME]` (and the window's menu) put their files
 *
 * The folder (capture_dir()): -capture-dir DIR; else, with -config FILE,
 * a "screenshots" folder next to FILE (a manager VM's own folder); else
 * Windows: %USERPROFILE%\Pictures\vslop, Linux: the working folder.
 *
 * Names from the control port are bare file names (the snapshot rule,
 * snap_name_ok(): no path, no device names), joined to that folder; a
 * client never names another place. Files are never overwritten.
 */
#ifndef VSLOP_CORE_CAPTURE_H
#define VSLOP_CORE_CAPTURE_H
#include "core/base.h"

#define REC_FPS_DEFAULT 30
#define REC_FPS_MAX     60
#define REC_W_MIN       64
#define REC_H_MIN       64

extern const char *g_record_spec;    /* -record's value, NULL without */
extern const char *g_capture_dir;    /* -capture-dir, NULL = the default */

/* What a recording is asked for: -record's value or `record start`'s
 * words. w = h = 0: the picture's size when the recording starts. */
typedef struct {
    char name[512];                  /* FILE (-record) or NAME (control port); "" = a timestamped name */
    int fps, w, h;
} RecSpec;
/* "NAME,fps=N,size=WxH" (-record; sep ',') or "NAME fps=N size=WxH"
 * (control port; sep ' '); NAME may be left out when name_optional.
 * 1 = ok; else err says why. */
int rec_spec_parse(const char *s, char sep, int name_optional, RecSpec *r, char *err, size_t errn);

/* The folder files go to, as above (never NULL). */
const char *capture_dir(void);
/* The default folder is one vslop makes itself (screenshots next to
 * -config, Pictures\vslop), not one the owner named. */
int capture_dir_is_default(void);
/* A file in that folder: a bare NAME (1 = ok, 0 = not a bare file name or
 * too long). */
int capture_path(const char *name, char *out, size_t outn);
/* A new name: "vslop-YYYYMMDD-HHMMSS" + ext in that folder, "-2", "-3"...
 * added while a file of that name exists. t: the local time. */
int capture_new_path(const HostTime *t, const char *ext, char *out, size_t outn);

/* options.c's hook: -record, -capture-dir. */
int capture_option(int argc, char **argv, int *i);
#define CAPTURE_USAGE \
    "  -record FILE[,fps=N][,size=WxH]  record the screen (and -audio's sound) from the start\n" \
    "            to FILE: .avi = MJPEG video + PCM sound (both builds), .mp4 = H.264 + AAC\n" \
    "            (Windows); no extension = the build's default. fps 1-60 (default 30);\n" \
    "            size: the video's size (default: the screen's when recording starts; later\n" \
    "            sizes are scaled into it). The control port's record start/stop does the same\n" \
    "  -capture-dir DIR  where `screenshot` and `record start [NAME]` put their files\n" \
    "            (default: \"screenshots\" next to -config's file, else " CAPTURE_DEFAULT_TEXT ")\n"
#ifdef _WIN32
#define CAPTURE_DEFAULT_TEXT "Pictures\\vslop"
#else
#define CAPTURE_DEFAULT_TEXT "the working folder"
#endif

#endif /* VSLOP_CORE_CAPTURE_H */
