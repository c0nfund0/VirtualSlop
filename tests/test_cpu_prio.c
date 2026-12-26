/* SPDX-License-Identifier: GPL-3.0-or-later */
/* -priority's values and the auto rule (src/core/cpu_prio.h), with no
 * host: the words, hostile words refused, the default, and what auto
 * gives for guest CPUs against host logical processors. Run by
 * tests/test_cpu_prio.sh. */
#include <stdio.h>
#include <string.h>
#include "core/cpu_prio.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(void)
{
    /* the words, both ways */
    EXPECT(cpu_prio_parse("auto") == PRIO_AUTO);
    EXPECT(cpu_prio_parse("normal") == PRIO_NORMAL);
    EXPECT(cpu_prio_parse("above") == PRIO_ABOVE);
    EXPECT(cpu_prio_parse("highest") == PRIO_HIGHEST);
    EXPECT(cpu_prio_parse("mmcss") == PRIO_MMCSS);
    EXPECT(cpu_prio_parse("high") == PRIO_HIGH);
    for (int p = 0; p < PRIO_COUNT; p++) EXPECT(cpu_prio_parse(cpu_prio_name(p)) == p);
    EXPECT(!strcmp(cpu_prio_name(-1), "?") && !strcmp(cpu_prio_name(PRIO_COUNT), "?"));
    /* refused: case, spaces, prefixes, numbers, empty, NULL, realtime */
    const char *bad[] = { "", "Auto", "HIGH", " high", "high ", "hig", "highestt", "above-normal",
                          "realtime", "0", "1", "-1", "mmcss,high", "normal\n", NULL };
    for (int i = 0; bad[i]; i++) EXPECT(cpu_prio_parse(bad[i]) == -1);
    EXPECT(cpu_prio_parse(NULL) == -1);
    /* the default (one place: PRIO_DEFAULT) */
    EXPECT(g_cpu_prio == PRIO_DEFAULT && !g_cpu_prio_given);
    EXPECT(PRIO_DEFAULT == PRIO_AUTO);
    EXPECT(cpu_prio_parse("critical") == PRIO_CRITICAL);
    /* auto: critical while the host keeps two logical processors of its
     * own, else above */
    EXPECT(cpu_prio_auto(1, 16) == PRIO_CRITICAL);
    EXPECT(cpu_prio_auto(4, 16) == PRIO_CRITICAL);
    EXPECT(cpu_prio_auto(14, 16) == PRIO_CRITICAL);
    EXPECT(cpu_prio_auto(15, 16) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(16, 16) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(32, 16) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(2, 4) == PRIO_CRITICAL);   /* the 4-thread laptop */
    EXPECT(cpu_prio_auto(3, 4) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(4, 4) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(6, 8) == PRIO_CRITICAL);   /* 4 cores, 8 threads */
    EXPECT(cpu_prio_auto(7, 8) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(1, 3) == PRIO_CRITICAL);
    EXPECT(cpu_prio_auto(1, 2) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(1, 1) == PRIO_ABOVE);
    EXPECT(cpu_prio_auto(1, 0) == PRIO_ABOVE);   /* unknown host */
    EXPECT(cpu_prio_auto(64, -5) == PRIO_ABOVE);
    for (int g = 1; g <= 64; g++)   /* auto never picks mmcss (its 2 ms stalls) or the whole process */
        for (int h = 0; h <= 66; h++) { int a = cpu_prio_auto(g, h); EXPECT(a == PRIO_CRITICAL || a == PRIO_ABOVE); }
    /* resolve: auto (and anything out of range) by the rule, the rest as asked */
    EXPECT(cpu_prio_resolve(PRIO_AUTO, 2, 16) == PRIO_CRITICAL);
    EXPECT(cpu_prio_resolve(PRIO_AUTO, 4, 4) == PRIO_ABOVE);
    EXPECT(cpu_prio_resolve(-3, 4, 4) == PRIO_ABOVE);
    EXPECT(cpu_prio_resolve(PRIO_COUNT, 2, 16) == PRIO_CRITICAL);
    for (int p = PRIO_NORMAL; p < PRIO_COUNT; p++) EXPECT(cpu_prio_resolve(p, 16, 16) == p);
    /* -cpu-limit: 1-100, digits only */
    EXPECT(g_cpu_limit == 0);
    EXPECT(cpu_limit_parse("1") == 1 && cpu_limit_parse("50") == 50 && cpu_limit_parse("100") == 100);
    EXPECT(cpu_limit_parse("007") == 7);
    const char *badl[] = { "", "0", "101", "1000", "-5", "+5", " 5", "5 ", "5%", "50.5", "0x10", "abc",
                           "99999999999999999999", "4294967346", NULL };
    for (int i = 0; badl[i]; i++) EXPECT(cpu_limit_parse(badl[i]) == -1);
    EXPECT(cpu_limit_parse(NULL) == -1);
    printf("%s\n", fails ? "test_cpu_prio: FAIL" : "test_cpu_prio: OK");
    return fails ? 1 : 0;
}
