/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * log.h - vslop's messages on stderr. Included by core/base.h; its own
 * module (log.c, no other dependencies) so that tests which link one
 * module with stubs (tests/test_vdi.c, fuzz_vdi) need only add log.c.
 */
#ifndef VSLOP_CORE_LOG_H
#define VSLOP_CORE_LOG_H
#include <stddef.h>
#include <stdint.h>
#include "plat.h"

/* Messages for the person running vslop, on stderr, one line each,
 * starting "vslop: " (docs/CODING.md 5.1). Levels: LOG_ERR and LOG_WARN
 * for what went wrong, LOG_NOTE for what vslop decided or did, LOG_DEBUG
 * for a VSLOP_DEBUG trace's lines (log_debug()). VSLOP_LOG=error|warn|
 * note|debug picks the least important level printed (default note;
 * read by debug_load()); a trace's lines also need the trace on. The text
 * is the caller's, without "vslop: " and without the newline; the level
 * adds no words, so a message reads the same as before it moved here.
 *
 * log_once() and log_limit() replace "static int told; if (!told++)
 * fprintf(stderr, ...)": once (n times) per call site, from any thread. */
enum { LOG_ERR, LOG_WARN, LOG_NOTE, LOG_DEBUG };
extern int g_log_level;
#if defined(__MINGW32__)
void vlog(int level, const char *fmt, ...) __attribute__((format(gnu_printf, 2, 3)));   /* %llu, as fprintf takes it there */
#elif defined(__GNUC__)
void vlog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#else
void vlog(int level, const char *fmt, ...);
#endif
int log_take(volatile atom_t *count, int n);   /* 1 = *count was below n (and is one more now) */
#define log_limit(n, level, ...) do { \
        static volatile atom_t log_count_; \
        if (log_take(&log_count_, (n))) vlog(level, __VA_ARGS__); \
    } while (0)
#define log_once(level, ...) log_limit(1, level, __VA_ARGS__)
#define log_debug(name, ...) do { \
        static int log_seen_, log_on_; \
        if (debug_on(name, &log_seen_, &log_on_)) vlog(LOG_DEBUG, __VA_ARGS__); \
    } while (0)
int debug_on(const char *name, int *seen, int *on);   /* core/base.h: VSLOP_DEBUG */

/* The GPU-PV path's recent log lines (gpup, vpci, vmbus): the last n,
 * one per line, into out; returns the bytes written. */
void log_ring_add(const char *line);
size_t log_ring_get(unsigned n, char *out, size_t outn);
#endif /* VSLOP_CORE_LOG_H */
