/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * profile.h - machine profiles and -virtio-input (both platform files'
 * main() call these; the -config key is `profile = secure`).
 *
 * -profile secure: the smallest set of devices a modern guest needs, all
 * of them paravirtual, so the legacy device models are not on the bus at
 * all (their code cannot be reached from the guest). docs/ROADMAP.md
 * Stage S.5, SECURITY.md "The secure profile".
 *   needs:    -bios (UEFI firmware, OVMF)
 *   on:       virtio-gpu (-vga virtio), virtio-input (keyboard + tablet),
 *             virtio-net for -net user (no host access, restrict=internet)
 *   CD-ROMs:  -cdrom / -guest-tools sit on AHCI (read-only ATAPI); AHCI is
 *             on the bus only when one is given (an OS install needs it)
 *   hard disk: virtio-blk (PROFILE_HD_VIRTIO below); until that lands,
 *             -hda is refused under the profile
 *   off:      the PIIX3 IDE function and its ports, the e1000e, xHCI/USB,
 *             the std-VGA alone, the guest agent unless -agent (and its
 *             file transfer unless -agent-files), nested virtualization
 *             (off by default everywhere), the default TPM (-tpm FILE
 *             still gives one), TCP listeners other
 *             than 127.0.0.1 (-control, -serial tcp:; loopback is kept
 *             with a warning, the instance manager uses it)
 *   refused:  -usb, -ide, -vga std, -fda, -hda (see above), -nested [on], -audio
 *             (HD Audio is an emulated DMA device),
 *             -noapic, -net user,host and ,model=e1000e, -share without
 *             ,ro, -control / -serial on another address than 127.x
 *   kept:     the platform: PIC, PIT, I/O APIC, CMOS, PCI host and ISA
 *             bridges, ACPI PM, fw_cfg, the firmware's flash, i8042 (reset
 *             line, and OVMF's keyboard before the OS), COM1, port E9h
 * An option the profile cannot honour is refused with a message, never
 * silently changed; main() calls profile_finish() after its loop.
 */
#ifndef VSLOP_CORE_PROFILE_H
#define VSLOP_CORE_PROFILE_H
#include "core/base.h"

extern int g_profile_secure;
/* -profile NAME and -virtio-input: 1 = taken (as disk_guard_option()). */
int profile_option(int argc, char **argv, int *i);
/* After main()'s option loop: check argv against the profile (dies with a
 * message on a conflict), set the devices, print what it turned off. */
void profile_finish(int argc, char **argv);
/* For tests: the same check, 0 + err on a conflict instead of dying. */
int profile_check(int argc, char **argv, char *err, size_t errn);

#endif /* VSLOP_CORE_PROFILE_H */
