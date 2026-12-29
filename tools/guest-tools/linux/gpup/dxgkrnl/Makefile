# SPDX-License-Identifier: GPL-2.0-or-later
# dxgkrnl as an out-of-tree module (fetch-dxgkrnl.sh puts Microsoft's
# sources next to this file). Kernel API differences are found in the
# kernel's own headers, not by version number:
#   DXG_FENCE_VALUE_STR  dma_fence_ops still has fence_value_str
#   DXG_IS_LATER_FENCE   __dma_fence_is_later(fence, f1, f2) (7.0 has it)
obj-m += dxgkrnl.o
dxgkrnl-y := dxgmodule.o hmgr.o misc.o dxgadapter.o ioctl.o dxgvmbus.o \
	     dxgprocess.o dxgsyncfile.o
DXG_FENCE_H := $(srctree)/include/linux/dma-fence.h
ccflags-y += -I$(src)/include -include $(src)/dxg_compat.h -DCONFIG_DXGKRNL=1
ccflags-y += $(if $(shell grep -s 'fence_value_str' $(DXG_FENCE_H)),-DDXG_FENCE_VALUE_STR)
ccflags-y += $(if $(shell grep -s 'bool __dma_fence_is_later.struct dma_fence' $(DXG_FENCE_H)),-DDXG_IS_LATER_FENCE)

KDIR ?= /lib/modules/$(shell uname -r)/build
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
