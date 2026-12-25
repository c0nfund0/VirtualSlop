/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sandbox.h - the process sandbox, always on: what the vslop process may
 * still do once the guest runs (docs/REVIEW_PLAN.md F6/S4, WP-H; SECURITY.md "The
 * process sandbox"). Defence in depth: the device models are C in this
 * one process, and a guest that escapes one of them gets the process's
 * rights. The sandbox takes away what vslop does not need after start-up.
 *
 * There is no option to turn it off (owner, 2026-12-19): `-sandbox` is
 * refused, `sandbox =` in a -config file ignored with a note
 * (SANDBOX_GONE). It is reduced only where a technical reason forces it
 * (g_sandbox_lite below), and the developer log mode (VSLOP_DEBUG=sandbox:
 * blocked calls logged and let through) exists only in builds compiled
 * with -DSANDBOX_DEBUG (make SANDBOX_DEBUG=1), never in a default build.
 *
 * This module is platform-free: the list of host paths vslop
 * still needs (from the options), the status line and the escape-test
 * hook. The platform does the work:
 *   Linux  src/host/sandbox_posix.c: no new privileges, Landlock (only
 *          the paths listed here; no TCP bind), seccomp-bpf allow-list.
 *   Windows src/host/sandbox_win.c: a job object (no child processes, UI
 *          limits), process mitigation policies, privileges removed.
 * Every step fails soft: a note, never an exit.
 *
 * Order in each platform's main(): options parsed and files opened ->
 * sandbox_collect() -> host_sandbox_prepare() (before the first thread:
 * Landlock is per thread) -> threads, listeners -> host_sandbox_apply()
 * -> the guest runs.
 */
#ifndef VSLOP_CORE_SANDBOX_H
#define VSLOP_CORE_SANDBOX_H
#include "core/base.h"

/* Set by the platform before host_sandbox_prepare() when a library that
 * loads code and opens files at run time is in use (the Linux SDL window:
 * GPU drivers, input methods; -audio host: ALSA's plugins): only the steps
 * that cannot break it ("no new privileges"); the status line says so. */
extern const char *g_sandbox_lite;

/* Windows: set by vslop.c before host_sandbox_apply() when -mem-pages asks
 * for large pages: SeLockMemoryPrivilege stays in the token for the
 * allocation, which removes it afterwards (src/host/sandbox_win.c). */
extern int g_sandbox_keep_lockmem;

/* Why `-sandbox` and `sandbox =` are no longer options (options.c refuses
 * the one, vslop_config.c ignores the other with this note). */
#define SANDBOX_GONE "the sandbox is always on"

/* What a path is needed for. A folder rule covers what is beneath it. */
#define SBX_READ      1u    /* read files (a file, or the files in a folder) */
#define SBX_WRITE     2u    /* write existing files */
#define SBX_CREATE    4u    /* folder: make, replace (rename over) and remove files */
#define SBX_DIR       8u    /* it is a folder: list it */
#define SBX_TREE     16u    /* folder: make and remove folders, rename across them (-share) */
#define SBX_SOCKDIR  32u    /* folder of a local socket: remove it at exit */

typedef struct { const char *path; unsigned what; } SbxPath;
extern SbxPath *sbx_paths;   /* grows as needed; die() if it cannot (AUD-23) */
extern int sbx_npaths;
void sandbox_add(const char *path, unsigned what);
/* The machine's own paths, from the options: -bios-vars and -tpm (their
 * folders: saved as NAME.new, then renamed), -share folders, the guest
 * agent's folder (made here if it is the default one). The platform adds
 * its own (-snapdir with -control, local sockets, -screenshot). */
void sandbox_collect(void);
/* The folder a file is in, into out ("." for a bare name). */
void sandbox_parent(const char *path, char *out, size_t n);

/* The status line (control port `stat`, the start-up line). The platform
 * adds its parts with sandbox_note(). */
void sandbox_note(const char *fmt, ...);
const char *sandbox_status(void);
/* Print "vslop: sandbox: STATUS" once (stderr). */
void sandbox_report(void);

/* Platform: build what can be built before the first thread (Linux: the
 * Landlock rule set); then enforce it.
 * Paths added between the two calls are in the main thread's rules (and
 * those of threads started after apply) only. */
void host_sandbox_prepare(void);
void host_sandbox_apply(void);
/* Linux: Landlock is per thread. host_thread() asks in the new thread's
 * creator, and passes the answer to the new thread (sandbox_posix.c). */
int  host_sandbox_thread_parent(void);
/* Linux: the local sockets' paths (-control/-serial pipe:), NULL past the last. */
const char *host_local_path(int i);
void host_sandbox_thread_child(int token);
/* VSLOP_DEBUG=escapetest (the control port's `debug escapetest`): once
 * per change of VSLOP_DEBUG, CPU 0's loop calls host_sandbox_probe(),
 * which tries what an escaped guest would: open a file no option named,
 * start a program. It prints what happened; Linux
 * stops at the program start (seccomp). */
int sandbox_escape_test(void);
void host_sandbox_probe(void);

#endif /* VSLOP_CORE_SANDBOX_H */
