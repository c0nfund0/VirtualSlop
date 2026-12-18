/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * linux_boot.h - direct Linux boot (-kernel, -initrd, -append).
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_LINUX_BOOT_H
#define VSLOP_CORE_LINUX_BOOT_H
#include "core/base.h"

extern uint8_t *lx_kernel, *lx_initrd;
void linux_setup(const char *kernel, const char *initrd, const char *append, int ram_given);
void fwcfg_kernel(void);
void linux_boot(void);

#endif /* VSLOP_CORE_LINUX_BOOT_H */
