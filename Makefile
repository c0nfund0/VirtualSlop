# SPDX-License-Identifier: GPL-2.0-or-later
# VirtualSlop - Linux-side build. Everything built lands in build/ (gitignored),
# which is also the folder to copy to a Windows machine.
#
#   make            build/vslop (Linux, KVM), build/vslop.exe (Windows, cross-
#                   compiled if MinGW-w64 is installed), build/vslbench.img,
#                   and a copy of the test boot image
#   make test       every check that can run here; the ones that need /dev/kvm,
#                   QEMU or busybox-static skip themselves when it is missing
#   make clean
B      := build
CFLAGS ?= -O2
CFLAGS += -std=gnu11 -Wall -Wextra
MINGW  := x86_64-w64-mingw32-gcc
# MinGW-w64 ships the WHP header in lowercase; src/vslop.c includes it the way
# the Windows SDK spells it, so give the cross-compiler a correctly-cased alias.
WHPHDR := /usr/x86_64-w64-mingw32/include/winhvplatform.h
M16    := -m16 -march=i386 -Os -ffreestanding -fno-pic -fno-stack-protector \
          -fno-asynchronous-unwind-tables -fno-builtin -Wall -Wextra

all: $(B)/vslop $(B)/vslbench.img $(B)/bootdemo.img windows

$(B):
	mkdir -p $(B)

$(B)/vslop: src/vslop_kvm.c src/vslop_core.h $(wildcard src/dev_*.h) $(wildcard src/net_*.h) | $(B)
	$(CC) $(CFLAGS) -pthread -o $@ src/vslop_kvm.c

windows: | $(B)
	@if command -v $(MINGW) >/dev/null && [ -e $(WHPHDR) ]; then $(MAKE) --no-print-directory $(B)/vslop.exe; \
	 else echo "MinGW-w64 not found: skipping $(B)/vslop.exe"; fi

$(B)/vslop.exe: src/vslop.c src/vslop_core.h $(wildcard src/dev_*.h) $(wildcard src/net_*.h) | $(B)
	mkdir -p $(B)/whp-shim
	ln -sf $(WHPHDR) $(B)/whp-shim/WinHvPlatform.h
	ln -sf $(dir $(WHPHDR))winhvemulation.h $(B)/whp-shim/WinHvEmulation.h
	$(MINGW) $(CFLAGS) -I$(B)/whp-shim -o $@ src/vslop.c -lwinhvplatform -lwinhvemulation -luser32 -lgdi32 -lwinmm -lws2_32 -liphlpapi

$(B)/vslbench.img: bench/boot.S bench/bench.c bench/bench.ld | $(B)
	$(CC) $(M16) -c bench/bench.c -o $(B)/bench.o
	$(CC) -m16 -c bench/boot.S -o $(B)/bench_boot.o
	ld -m elf_i386 -T bench/bench.ld -o $@ $(B)/bench_boot.o $(B)/bench.o
	truncate -s 1474560 $@

$(B)/bootdemo.img: tests/bootdemo.img | $(B)
	cp tests/bootdemo.img $@

test: all
	python3 tools/vslop_emu.py tests/bootdemo.img
	python3 tests/test_pic_pit.py
	python3 tests/test_cmos.py
	python3 tests/test_i8042.py
	python3 tests/test_uart.py
	./tests/test_bios_fast.sh
	./tests/test_bootdemo.sh
	./tests/test_linux_boot.sh
	./tests/test_vdi.sh
	./tests/test_ahci.sh
	./tests/test_usb.sh

clean:
	rm -rf $(B)

.PHONY: all windows test clean
