/* SPDX-License-Identifier: GPL-3.0-or-later */
/* engine.c - see engine.h. The table docs/ENGINES.md shows is this one:
 * change both together. */
#include "core/engine.h"
#include <string.h>

static const char *const cap_names[ECAP_COUNT] = {
    [ECAP_PAUSE] = "pause", [ECAP_RESET] = "reset", [ECAP_POWER_BUTTON] = "power-button",
    [ECAP_POWEROFF] = "poweroff", [ECAP_SAVESTATE] = "save-state", [ECAP_SNAPSHOT] = "snapshots",
    [ECAP_SCREENSHOT] = "screenshot", [ECAP_RECORD] = "record", [ECAP_SEND_KEYS] = "send-keys",
    [ECAP_TYPE_TEXT] = "type-text", [ECAP_KBD_LAYOUT] = "typing-layout", [ECAP_LOCK] = "lock",
    [ECAP_FW_VARS] = "firmware-variables", [ECAP_DISK_HOTPLUG] = "disk-hotplug", [ECAP_DISK_GROW] = "disk-grow",
    [ECAP_CPU_LIMIT] = "cpu-limit", [ECAP_CPU_COUNT] = "cpu-count", [ECAP_MEMORY] = "memory-size", [ECAP_CDROM] = "cdrom",
    [ECAP_USB] = "usb", [ECAP_GUEST_CHANNEL] = "guest-channel", [ECAP_FILES] = "files",
    [ECAP_DISPLAY_SWITCH] = "display-switch", [ECAP_SHARE] = "shared-folders", [ECAP_AUDIO] = "audio",
    [ECAP_GPU_PARTITION] = "gpu-partition",
    [ECAP_TPM] = "tpm", [ECAP_NETWORK] = "network", [ECAP_SEAMLESS] = "seamless",
    [ECAP_MIC] = "microphone", [ECAP_MONITORS] = "monitors",
    [ECAP_NET_CABLE] = "network-cable",
};

static void cap_off(EngineCaps *c, int cap, const char *why)
{
    c->on &= ~(1ull << cap);
    c->why[cap] = why;
}

static void caps_native(EngineCaps *c)
{
    cap_off(c, ECAP_LOCK, "not with the native engine yet (use the guest's own Lock)");
    cap_off(c, ECAP_DISPLAY_SWITCH, "the native engine draws the guest's screen itself");
    cap_off(c, ECAP_GPU_PARTITION, "a GPU partition needs -engine hcs");
}

static void caps_hcs(const EngineCfg *cfg, EngineCaps *c)
{
    const char *saved = cfg->gpu == GPU_PARTITION ? "Hyper-V cannot save a VM that has a GPU partition"
                                                  : "not with -engine hcs yet";
    cap_off(c, ECAP_RESET, "Hyper-V's compute service has no reset: shut down and start again");
    cap_off(c, ECAP_SAVESTATE, saved);
    cap_off(c, ECAP_SNAPSHOT, saved);
    cap_off(c, ECAP_RECORD, "not with -engine hcs yet");
    cap_off(c, ECAP_KBD_LAYOUT, "keys go to Hyper-V as scan codes: the guest's own layout applies");
    cap_off(c, ECAP_DISK_HOTPLUG, "not with -engine hcs yet");
    cap_off(c, ECAP_DISK_GROW, "not with -engine hcs yet: shut the VM down to change a disk's size");
    cap_off(c, ECAP_CPU_LIMIT, "not with -engine hcs yet");
    cap_off(c, ECAP_CPU_COUNT, "not with -engine hcs: shut the VM down to change its CPUs");
    cap_off(c, ECAP_MEMORY, "not with -engine hcs yet: shut the VM down to change its memory");
    cap_off(c, ECAP_CDROM, "changing the disc while the VM runs is not with -engine hcs yet (the guest tools disc and -cdrom go in at the start)");
    cap_off(c, ECAP_USB, "host USB devices are vslop's own USB controller");
    cap_off(c, ECAP_SHARE, "shared folders are vslop's own device");
    cap_off(c, ECAP_MONITORS, "not with -engine hcs yet: the guest has one monitor");
    cap_off(c, ECAP_NET_CABLE, "not with -engine hcs yet: the network card is Hyper-V's");
    cap_off(c, ECAP_SEAMLESS, "not with -engine hcs yet: its window always shows the guest's whole screen");
    if (cfg->guest_os != GUEST_OS_WINDOWS) {
        cap_off(c, ECAP_DISPLAY_SWITCH, "the fast view needs the Windows guest tools (Linux: not yet)");
        cap_off(c, ECAP_LOCK, "not for Linux guests yet");
        cap_off(c, ECAP_AUDIO, "Hyper-V has no sound card: sound needs the Windows guest tools (Linux: not yet)");
        cap_off(c, ECAP_MIC, "the microphone needs the Windows guest tools (Linux: not yet)");
    }
}

void engine_caps(const EngineCfg *cfg, EngineCaps *out)
{
    memset(out, 0, sizeof *out);
    out->on = ~0ull >> (64 - ECAP_COUNT);
    if (cfg->engine == ENGINE_HCS) caps_hcs(cfg, out);
    else caps_native(out);
}

const char *engine_name(int engine) { return engine == ENGINE_HCS ? "hcs" : "native"; }

const char *engine_desc(int engine)
{
#ifdef _WIN32
    return engine == ENGINE_HCS ? "Hyper-V (HCS)" : "vslop (WHP)";
#else
    return engine == ENGINE_HCS ? "Hyper-V (HCS)" : "vslop (KVM)";
#endif
}

const char *engine_cap_name(int cap) { return cap >= 0 && cap < ECAP_COUNT ? cap_names[cap] : "?"; }
