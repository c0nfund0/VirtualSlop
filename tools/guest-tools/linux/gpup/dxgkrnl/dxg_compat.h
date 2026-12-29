/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dxg_compat.h - lets Microsoft's dxgkrnl (WSL2-Linux-Kernel,
 * drivers/hv/dxgkrnl, GPL-2.0) build as an out-of-tree module for a
 * distribution kernel (Ubuntu 6.8 to 7.0 tried). Included before every
 * dxgkrnl source file (-include in Makefile). GPL-2.0-or-later, not the
 * project's GPL-3.0-or-later, because it is compiled into that GPL-2.0
 * module. Written fresh (docs/GPUP_PLAN.md 6.2).
 */
#ifndef DXG_COMPAT_H
#define DXG_COMPAT_H
#include <linux/version.h>
#include <linux/hyperv.h>
#include <linux/eventfd.h>
#include <linux/vmalloc.h>
#include <linux/sched.h>
#include <linux/string.h>

/* The VMBus channel ids, defined in WSL's include/linux/hyperv.h only. */
#ifndef HV_GPUP_DXGK_GLOBAL_GUID
#define HV_GPUP_DXGK_GLOBAL_GUID \
	.guid = GUID_INIT(0xdde9cbc0, 0x5060, 0x4436, 0x94, 0x48, \
			  0xea, 0x12, 0x54, 0xa5, 0xd1, 0x77)
#endif
#ifndef HV_GPUP_DXGK_VGPU_GUID
#define HV_GPUP_DXGK_VGPU_GUID \
	.guid = GUID_INIT(0x6e382d18, 0x3336, 0x4f4b, 0xac, 0xc4, \
			  0x2b, 0x77, 0x3, 0xd4, 0xdf, 0x4a)
#endif

/* eventfd_signal() lost its count argument in 6.8. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
#define eventfd_signal(ctx, n) eventfd_signal(ctx)
#endif

/* __get_task_comm() is gone in newer kernels (6.14 has none); the
 * comm without the task lock, as their get_task_comm() does. */
#define __get_task_comm(buf, len, tsk) strscpy_pad(buf, (tsk)->comm, len)

#endif
