/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_close.c - src/ui_close.h: -close values and the SDL window's
 * two-step close (no dialog). tests/test_close.sh runs it. */
#include <stdio.h>
#include "ui_close.h"

static int fails, checks;
#define CHECK(c, m) do { checks++; if (!(c)) { fails++; printf("FAIL: %s\n", m); } } while (0)

int main(void)
{
    CHECK(close_parse("ask") == CLOSE_ASK, "ask");
    CHECK(close_parse("background") == CLOSE_BACKGROUND, "background");
    CHECK(close_parse("shutdown") == CLOSE_SHUTDOWN, "shutdown");
    CHECK(close_parse("poweroff") == CLOSE_POWEROFF, "poweroff");
    CHECK(close_parse("Ask") < 0 && close_parse("") < 0 && close_parse(NULL) < 0 && close_parse("ask ") < 0, "bad values");
    CHECK(close_press_nodialog(CLOSE_ASK, 0) == CLOSE_SHUTDOWN, "ask: first press = power button");
    CHECK(close_press_nodialog(CLOSE_ASK, 1) == CLOSE_POWEROFF, "ask: second press = off");
    CHECK(close_press_nodialog(CLOSE_ASK, 5) == CLOSE_POWEROFF, "ask: later presses = off");
    CHECK(close_press_nodialog(CLOSE_SHUTDOWN, 0) == CLOSE_SHUTDOWN && close_press_nodialog(CLOSE_SHUTDOWN, 3) == CLOSE_SHUTDOWN, "shutdown: always the button");
    CHECK(close_press_nodialog(CLOSE_POWEROFF, 0) == CLOSE_POWEROFF, "poweroff: at once");
    printf("%s: -close: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
