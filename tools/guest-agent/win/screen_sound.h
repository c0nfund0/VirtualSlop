/* SPDX-License-Identifier: GPL-3.0-or-later */
/* screen_sound.h - vslop-screen.exe -sound (screen_sound.c) and what it
 * uses of vslop-screen.c. */
#ifndef VSLOP_SCREEN_SOUND_H
#define VSLOP_SCREEN_SOUND_H

int sound_main(int seconds); /* 0 = until the process is ended; the exit code */

/* vslop-screen.c */
void logf_(const char *fmt, ...);
void boost_thread(const char *who);

#endif
