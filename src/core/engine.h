/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * engine.h - what each engine can do: one table, asked by the VM window
 * (src/vmwin_win.h), the control port and vslop-manager, so that no menu
 * or dialog carries engine-specific code (docs/ENGINES.md).
 *
 * Two engines run a VM: the native one (vslop's own machine on WHP or
 * KVM) and HCS (Hyper-V's Host Compute Service, -engine hcs, Windows
 * only; docs/HCS_ENGINE.md). Each capability below is either on, or off
 * with a reason a user can read in a greyed item's note or a refusal.
 * engine_caps() is the engine's own limit; whether the running VM can do
 * it right now (a CD drive present, the guest agent connected, a crash)
 * stays the window's runtime state (VmwState) on top of it.
 *
 * A new feature adds its capability here and fills both engines' answers
 * (and its docs/ENGINES.md row) in the same change: an engine that cannot
 * do it says why. Portable: no host calls, tested on Linux
 * (tests/test_engine.sh).
 */
#ifndef VSLOP_CORE_ENGINE_H
#define VSLOP_CORE_ENGINE_H
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "core/hcs_doc.h"       /* ENGINE_NATIVE, ENGINE_HCS, GPU_NONE, GPU_PARTITION */

enum {
    ECAP_PAUSE,          /* pause and resume */
    ECAP_RESET,          /* a hard reset */
    ECAP_POWER_BUTTON,   /* ask the guest to shut down */
    ECAP_POWEROFF,       /* switch off at once */
    ECAP_SAVESTATE,      /* save the machine's state and switch off */
    ECAP_SNAPSHOT,       /* machine and disk snapshots */
    ECAP_SCREENSHOT,     /* save the screen as a picture */
    ECAP_RECORD,         /* record screen and sound */
    ECAP_SEND_KEYS,      /* Ctrl+Alt+Del, the Windows key, host-key chords */
    ECAP_TYPE_TEXT,      /* type the clipboard's text */
    ECAP_KBD_LAYOUT,     /* choose the typing layout used for that */
    ECAP_LOCK,           /* lock the guest's session (Win+L cannot be taken from the host) */
    ECAP_FW_VARS,        /* the firmware's variables kept between runs (UEFI store) */
    ECAP_DISK_HOTPLUG,   /* attach and detach disks while running */
    ECAP_DISK_GROW,      /* make a disk larger while running */
    ECAP_CPU_LIMIT,      /* change how much host CPU time the VM may use while it runs */
    ECAP_CPU_COUNT,      /* add CPUs and take them back while running (-max-cpus) */
    ECAP_CDROM,          /* a CD drive (guest tools disc) */
    ECAP_USB,            /* host USB devices */
    ECAP_GUEST_CHANNEL,  /* the guest agent's channel: clipboard, files, power, clock */
    ECAP_FILES,          /* send and receive files through the agent */
    ECAP_DISPLAY_SWITCH, /* choose between the boot view (RDP) and the fast view */
    ECAP_SHARE,          /* shared folders */
    ECAP_AUDIO,          /* sound */
    ECAP_GPU_PARTITION,  /* a partition of the host's GPU */
    ECAP_TPM,            /* a TPM 2.0 (native: dev_tpm, -tpm FILE; HCS: Hyper-V's vTPM in the guest state file) */
    ECAP_NETWORK,        /* a network card (native: vslop's NAT, internal networks, bridge; HCS: Hyper-V's Default Switch) */
    ECAP_COUNT
};

/* The engines' guest operating systems (vm.cfg "guest-os"): the HCS
 * engine's Secure Boot template and guest tools follow it. */
enum { GUEST_OS_WINDOWS, GUEST_OS_LINUX };

typedef struct {
    int engine;          /* ENGINE_NATIVE, ENGINE_HCS */
    int gpu;             /* GPU_NONE, GPU_PARTITION */
    int guest_os;        /* GUEST_OS_* */
} EngineCfg;

typedef struct {
    uint32_t on;                    /* bit (1u << ECAP_x) */
    const char *why[ECAP_COUNT];    /* off: why, a phrase ("Hyper-V has no reset call"); on: NULL */
} EngineCaps;

/* The capabilities of CFG's engine. Always fills every entry. */
void engine_caps(const EngineCfg *cfg, EngineCaps *out);
static inline int engine_can(const EngineCaps *c, int cap)
{
    return cap >= 0 && cap < ECAP_COUNT && (c->on >> cap & 1u);
}
/* Why the native engine on this computer does not change the CPU count of
 * a running VM (-max-cpus), or NULL. On Windows it has never run (WHP
 * making and deleting a virtual processor while others run), so it is off
 * there until it has; VSLOP_DEBUG=cpuhp, for vslop.exe and vslop-manager,
 * turns it on to try it (docs/CPU_HOTPLUG.md). */
static inline const char *engine_cpu_count_why(void)
{
#ifdef _WIN32
    const char *d = getenv("VSLOP_DEBUG");
    if (!d || !strstr(d, "cpuhp")) return "not on Windows hosts yet (untested): shut the VM down to change its CPUs";
#endif
    return NULL;
}
/* "native" / "hcs": the vm.cfg and command-line value */
const char *engine_name(int engine);
/* What the user sees: "vslop (WHP)" / "Hyper-V (HCS)". Only as the
 * engine's description; product and VM names stay vslop's. */
const char *engine_desc(int engine);
/* A capability's name ("pause", "save-state"...), for the control port and docs */
const char *engine_cap_name(int cap);

#endif /* VSLOP_CORE_ENGINE_H */
