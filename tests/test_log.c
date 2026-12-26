/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_log.c - the logger in src/core/log.c (vlog(), log_once(),
 * log_limit(), log_debug(), VSLOP_LOG levels; VSLOP_DEBUG read by
 * debug_load() after a trace was asked), on the stub platform:
 * stderr goes to a file, which is then read back. Threads race on one
 * log_once() call site: it must still print exactly once.
 */
#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include "control_stub.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static void once_site(int i) { log_once(LOG_WARN, "once %d", i); }
static void limit_site(int i) { log_limit(3, LOG_NOTE, "limit %d", i); }
static void *racer(void *p) { (void)p; for (int i = 0; i < 1000; i++) once_site(i); return NULL; }

static int count(const char *text, const char *what)
{
    int n = 0;
    for (const char *s = text; (s = strstr(s, what)); s++) n++;
    return n;
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: test_log SCRATCHFILE\n"); return 2; }
    fflush(stderr);
    int saved = dup(2);
    if (!freopen(argv[1], "w", stderr)) { printf("cannot open %s\n", argv[1]); return 2; }
    setvbuf(stderr, NULL, _IONBF, 0);

    vlog(LOG_NOTE, "plain %s %d", "note", 7);
    vlog(LOG_ERR, "an error");
    for (int i = 0; i < 5; i++) once_site(i);
    for (int i = 0; i < 5; i++) limit_site(i);
    pthread_t t[4];
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, racer, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    g_log_level = LOG_WARN;
    vlog(LOG_NOTE, "hidden note");
    vlog(LOG_WARN, "shown warning");
    g_log_level = LOG_NOTE;
    log_debug("logtest", "debug off");
    snprintf(g_debug, sizeof g_debug - 1, "net,logtest");
    dbg_gen++;
    log_debug("logtest", "debug on %d", 1);
    static int early_seen, early_on;
    int early_before = debug_on("early", &early_seen, &early_on);   /* asked before debug_load(), as WHP's exits trace is */
    setenv("VSLOP_DEBUG", "early", 1);
    setenv("VSLOP_LOG", "error", 1);
    debug_load();
    int early_after = debug_on("early", &early_seen, &early_on);
    int lvl = g_log_level;
    g_log_level = LOG_NOTE;

    fflush(stderr);
    dup2(saved, 2);
    FILE *f = fopen(argv[1], "r");
    static char text[8192];
    size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;
    if (f) fclose(f);
    text[n] = 0;

    CHECK(strstr(text, "vslop: plain note 7\n") != NULL);
    CHECK(strstr(text, "vslop: an error\n") != NULL);
    CHECK(count(text, "vslop: once ") == 1 && strstr(text, "vslop: once 0\n"));   /* the threads' calls too */
    CHECK(count(text, "vslop: limit ") == 3 && strstr(text, "vslop: limit 2\n") && !strstr(text, "limit 3"));
    CHECK(!strstr(text, "hidden note") && strstr(text, "vslop: shown warning\n"));
    CHECK(!strstr(text, "debug off") && strstr(text, "vslop: debug on 1\n"));
    CHECK(lvl == LOG_ERR);
    CHECK(!early_before && early_after);   /* debug_load() makes a trace asked earlier look again */
    printf("%s: %d checks\n", fails ? "FAIL" : "log OK", checks);
    return fails ? 1 : 0;
}
