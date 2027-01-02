/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_engine.c - src/core/engine.c, the engines' capability table, and
 * src/ui_vmwin.h's command -> capability map: every capability is named
 * and filled for both engines (off with a reason, on without one), the
 * engine-specific answers the docs promise hold, and every VM window
 * command that one engine cannot run maps to a capability. Run by
 * tests/test_engine.sh.
 */
#include <stdio.h>
#include <string.h>
#include "core/engine.h"
#include "ui_vmwin.h"

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void table_filled(const char *what, const EngineCaps *c)
{
    for (int i = 0; i < ECAP_COUNT; i++) {
        int on = engine_can(c, i);
        CHECK(on ? c->why[i] == NULL : c->why[i] != NULL && strlen(c->why[i]) > 8,
              "%s: %s is %s with%s a reason", what, engine_cap_name(i), on ? "on" : "off", c->why[i] ? "" : "out");
    }
    CHECK(!engine_can(c, -1) && !engine_can(c, ECAP_COUNT), "%s: out-of-range capabilities are off", what);
}

int main(void)
{
    EngineCaps c;
    CHECK(sizeof c.on * 8 >= 64, "the mask has room past 32 capabilities: %d bits", (int)sizeof c.on * 8);
    c.on = 1ull << (ECAP_COUNT - 1);
    CHECK(engine_can(&c, ECAP_COUNT - 1) && !engine_can(&c, 0), "the last capability has its own bit");
    for (int i = 0; i < ECAP_COUNT; i++) {
        CHECK(strcmp(engine_cap_name(i), "?") != 0, "capability %d has a name", i);
        for (int j = 0; j < i; j++) CHECK(strcmp(engine_cap_name(i), engine_cap_name(j)), "names %d and %d differ", i, j);
    }
    for (int os = GUEST_OS_WINDOWS; os <= GUEST_OS_LINUX; os++)
        for (int gpu = GPU_NONE; gpu <= GPU_PARTITION; gpu++)
            for (int e = ENGINE_NATIVE; e <= ENGINE_HCS; e++) {
                EngineCfg cfg = { e, gpu, os };
                char w[64];
                snprintf(w, sizeof w, "%s gpu=%d os=%d", engine_name(e), gpu, os);
                engine_caps(&cfg, &c);
                table_filled(w, &c);
            }

    EngineCfg nat = { ENGINE_NATIVE, GPU_NONE, GUEST_OS_WINDOWS };
    engine_caps(&nat, &c);
    CHECK(engine_can(&c, ECAP_RESET) && engine_can(&c, ECAP_SNAPSHOT) && engine_can(&c, ECAP_SAVESTATE) &&
          engine_can(&c, ECAP_FILES) && engine_can(&c, ECAP_CDROM) && engine_can(&c, ECAP_SEAMLESS), "native: reset, snapshots, save state, files, CD, seamless");
    CHECK(!engine_can(&c, ECAP_GPU_PARTITION) && !engine_can(&c, ECAP_DISPLAY_SWITCH), "native: no GPU partition, no view switch");

    EngineCfg hg = { ENGINE_HCS, GPU_PARTITION, GUEST_OS_WINDOWS };
    engine_caps(&hg, &c);
    CHECK(engine_can(&c, ECAP_PAUSE) && engine_can(&c, ECAP_POWER_BUTTON) && engine_can(&c, ECAP_POWEROFF) &&
          engine_can(&c, ECAP_SCREENSHOT) && engine_can(&c, ECAP_LOCK) && engine_can(&c, ECAP_DISPLAY_SWITCH) &&
          engine_can(&c, ECAP_GPU_PARTITION) && engine_can(&c, ECAP_FW_VARS), "hcs+gpu: what HCS runs");
    CHECK(!engine_can(&c, ECAP_RESET) && !engine_can(&c, ECAP_SAVESTATE) && !engine_can(&c, ECAP_SNAPSHOT),
          "hcs+gpu: no reset, save state, snapshots");
    CHECK(strstr(c.why[ECAP_SNAPSHOT], "GPU partition") != NULL, "hcs+gpu: snapshots refused because of the GPU: %s",
          c.why[ECAP_SNAPSHOT]);
    CHECK(engine_can(&c, ECAP_GUEST_CHANNEL) && engine_can(&c, ECAP_FILES),
          "hcs: the guest agent's channel and files (its Hyper-V socket)");
    EngineCfg h0 = { ENGINE_HCS, GPU_NONE, GUEST_OS_LINUX };
    engine_caps(&h0, &c);
    CHECK(!strstr(c.why[ECAP_SNAPSHOT], "GPU"), "hcs without a GPU: another reason: %s", c.why[ECAP_SNAPSHOT]);
    CHECK(!engine_can(&c, ECAP_DISPLAY_SWITCH), "hcs linux: no fast view yet");
    CHECK(engine_can(&c, ECAP_GUEST_CHANNEL) && engine_can(&c, ECAP_FILES), "hcs linux: the agent's channel and files (vsock)");
    CHECK(ui_cmd_allowed(&c, VMC_SEND_FILES, NULL) && ui_cmd_allowed(&c, VMC_RECEIVED, NULL), "hcs: Send files and received files allowed");
    CHECK(!strcmp(engine_name(ENGINE_HCS), "hcs") && !strcmp(engine_name(ENGINE_NATIVE), "native"), "engine names");
    CHECK(strstr(engine_desc(ENGINE_HCS), "HCS") != NULL, "HCS's description");

    /* the window: every command one engine refuses maps to a capability;
     * window-only commands (view, help, close) map to none */
    int unmapped[] = { VMC_FIT, VMC_FULLSCREEN, VMC_SHORTCUTS, VMC_ABOUT, VMC_WEBSITE, VMC_MENU, VMC_CLOSE, VMC_RELEASE_MOUSE };
    for (unsigned i = 0; i < sizeof unmapped / sizeof unmapped[0]; i++)
        CHECK(ui_cmd_cap(unmapped[i]) == -1, "command %d needs no capability", unmapped[i]);
    for (int cmd = 1; cmd < VMC_COUNT; cmd++) {
        int cap = ui_cmd_cap(cmd);
        CHECK(cap >= -1 && cap < ECAP_COUNT, "command %d maps into the table", cmd);
    }
    engine_caps(&hg, &c);
    const char *why = NULL;
    CHECK(!ui_cmd_allowed(&c, VMC_RESET, &why) && why && strstr(why, "reset"), "hcs: Reset refused with its reason");
    CHECK(!ui_cmd_allowed(&c, VMC_DISK_DETACH0 + 3, &why), "hcs: Detach disk refused");
    CHECK(!ui_cmd_allowed(&c, VMC_DISK_GROW_LAST, &why) && strstr(why, "not with -engine hcs yet"), "hcs: Grow disk refused with its reason");
    CHECK(!ui_cmd_allowed(&c, VMC_MEMORY, &why) && strstr(why, "not with -engine hcs yet"), "hcs: Memory refused with its reason");
    CHECK(ui_cmd_cap(VMC_DISK_GROW0) == ECAP_DISK_GROW && ui_cmd_cap(VMC_DISK_DETACH_LAST) == ECAP_DISK_HOTPLUG, "the two ranges do not overlap");
    CHECK(!ui_cmd_allowed(&c, VMC_CPUS, &why) && strstr(why, "not with -engine hcs yet"), "hcs: CPUs... refused with its reason");
    CHECK(ui_cmd_allowed(&c, VMC_PAUSE, NULL) && ui_cmd_allowed(&c, VMC_ABOUT, NULL), "hcs: Pause and About allowed");
    CHECK(ui_cmd_allowed(NULL, VMC_RESET, NULL), "no table: everything allowed");
    CHECK(ui_hostkey_cmd('L') == VMC_LOCK, "host key + L locks the guest");

    printf("%s: engine capabilities, %d checks\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0;
}
