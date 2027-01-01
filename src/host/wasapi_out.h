/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * wasapi_out.h - 48 kHz stereo 16-bit sound to the default output device
 * with little delay (WASAPI, shared mode, event driven): the HCS engine's
 * guest sound (src/host/hcs_audio_win.c). One thread uses it, in a COM
 * apartment. tests/test_hcs_audio_win.c has a stand-in: no test opens a
 * real device.
 */
#ifndef VSLOP_HOST_WASAPI_OUT_H
#define VSLOP_HOST_WASAPI_OUT_H
#include <stddef.h>
#include <stdint.h>
#include <windows.h>

typedef struct WasapiOut WasapiOut;
/* ev (auto-reset) is set each time the device wants frames. NULL: err */
WasapiOut *wout_open(HANDLE ev, char *err, size_t errn);
uint32_t wout_size(const WasapiOut *o);          /* the device's buffer, frames: the delay it adds when kept full */
int wout_room(WasapiOut *o);                     /* frames that fit now; -1 = the device is gone */
int wout_write(WasapiOut *o, const int16_t *s, uint32_t frames);   /* at most the room; s NULL = silence. 0 = the device is gone */
int wout_moved(WasapiOut *o);                    /* 1: the default output is another device now */
void wout_close(WasapiOut *o);
#endif /* VSLOP_HOST_WASAPI_OUT_H */
