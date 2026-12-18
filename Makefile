# SPDX-License-Identifier: GPL-2.0-or-later
# VirtualSlop - Linux-side build. Everything built lands in build/ (gitignored),
# which is also the folder to copy to a Windows machine.
#
#   make            build/vslop (Linux, KVM), build/vslop.exe and
#                   build/vslop-manager.exe (Windows, cross-compiled if
#                   MinGW-w64 is installed), build/vslbench.img,
#                   and a copy of the test boot image
#   make test       every check that can run here; the ones that need /dev/kvm,
#                   QEMU or busybox-static skip themselves when it is missing
#   make clean
B      := build
CFLAGS ?= -O2
CFLAGS += -std=gnu11 -Wall -Wextra
MINGW  := x86_64-w64-mingw32-gcc
WINDRES := x86_64-w64-mingw32-windres
# MinGW-w64 ships the WHP header in lowercase; src/vslop.c includes it the way
# the Windows SDK spells it, so give the cross-compiler a correctly-cased alias.
WHPHDR := /usr/x86_64-w64-mingw32/include/winhvplatform.h
# TPM 2.0 (-tpm) needs libtpms, linked statically, and OpenSSL's libcrypto.
# libtpms is looked for in LIBTPMS_DIR (include/libtpms/, lib/libtpms.a);
# tools/fetch_libtpms.sh builds the pinned upstream release there (versions
# and hashes in tools/third_party.lock). Without it vslop builds
# with no TPM, and -tpm says so.
LIBTPMS_DIR ?= $(B)/third_party/libtpms
TPM_A  := $(wildcard $(LIBTPMS_DIR)/lib/libtpms.a)
TPM    := $(if $(and $(TPM_A),$(wildcard $(LIBTPMS_DIR)/include/libtpms/tpm_library.h),$(wildcard /usr/include/openssl/evp.h)),1)
TPM_CFLAGS := $(if $(TPM),-DVSLOP_TPM -I$(LIBTPMS_DIR)/include)
TPM_LIBS   := $(if $(TPM),$(TPM_A) -lcrypto)
# The Windows build's TPM: OpenSSL and libtpms cross-compiled for MinGW-w64 by
# tools/build_mingw_tpm.sh into MINGW_TPM_DIR (libtpms 0.10 also needs TRE's
# regex library there).
MINGW_TPM_DIR ?= $(B)/third_party/mingw
MTPM_A := $(wildcard $(MINGW_TPM_DIR)/lib/libtpms.a)
MTPM   := $(if $(and $(MTPM_A),$(wildcard $(MINGW_TPM_DIR)/lib/libcrypto.a)),1)
MTPM_CFLAGS := $(if $(MTPM),-DVSLOP_TPM -I$(MINGW_TPM_DIR)/include)
MTPM_LIBS   := $(if $(MTPM),$(MTPM_A) $(wildcard $(MINGW_TPM_DIR)/lib/libtre.a) $(MINGW_TPM_DIR)/lib/libcrypto.a -lcrypt32 -lbcrypt -ladvapi32 -lws2_32 -luser32 -l:libssp.a -l:libwinpthread.a)
# The Linux build's window (-display sdl) needs SDL2: from pkg-config
# (libsdl2-dev), else from SDL_DIR (tools/fetch_sdl2.sh puts the headers
# there). Without it vslop builds as before, terminal only. NOSDL=1: never.
SDL_DIR ?= $(B)/third_party/sdl2
SDL2_PC := $(if $(NOSDL),,$(shell pkg-config --exists sdl2 2>/dev/null && echo 1))
SDL2_LOCAL := $(if $(NOSDL)$(SDL2_PC),,$(wildcard $(SDL_DIR)/include/SDL2/SDL.h))
SDL_CFLAGS := $(if $(SDL2_PC),-DHAVE_SDL2 $(shell pkg-config --cflags sdl2),$(if $(SDL2_LOCAL),-DHAVE_SDL2 -D_REENTRANT -I$(SDL_DIR)/include/SDL2 -I$(SDL_DIR)/include))
SDL_LIBS   := $(if $(SDL2_PC),$(shell pkg-config --libs sdl2),$(if $(SDL2_LOCAL),-L$(SDL_DIR)/lib -lSDL2))
M16    := -m16 -march=i386 -Os -ffreestanding -fno-pic -fno-stack-protector \
          -fno-asynchronous-unwind-tables -fno-builtin -Wall -Wextra

all: $(B)/vslop $(B)/vslop-agent $(B)/vslbench.img $(B)/bootdemo.img windows

$(B):
	mkdir -p $(B)

# The source layout (docs/CODING.md "Layout"): the portable machine is one
# module per .c under these folders, each compiled on its own; the platform
# layers (src/vslop_kvm.c, src/vslop.c) and their host contracts (src/host/)
# link them into the program. One object per source, in build/obj/linux/
# and build/obj/win/, with dependency files (-MMD) so a changed header
# rebuilds only the modules that include it.
MOD_DIRS := core bios dev net disk ctl
MOD_SRCS := $(foreach d,$(MOD_DIRS),$(wildcard src/$(d)/*.c))
LNX_SRCS := src/vslop_kvm.c src/host/host_posix.c src/host/host_fs_posix.c $(MOD_SRCS)
WIN_SRCS := src/vslop.c src/host/host_win.c src/host/host_fs_win.c $(MOD_SRCS)
LNX_OBJS := $(patsubst src/%.c,$(B)/obj/linux/%.o,$(LNX_SRCS))
WIN_OBJS := $(patsubst src/%.c,$(B)/obj/win/%.o,$(WIN_SRCS))
LNX_FLAGS := $(CFLAGS) -Isrc $(TPM_CFLAGS) $(SDL_CFLAGS) -pthread
WIN_FLAGS := $(CFLAGS) -Isrc $(MTPM_CFLAGS) -I$(B)/whp-shim
# Objects are rebuilt when the compiler flags change (TPM or SDL2 found or
# gone): each build remembers its flags in a stamp file.
flagstamp = $(shell mkdir -p $(dir $(1)) && { [ -f $(1) ] && [ "$$(cat $(1))" = "$(2)" ] || echo "$(2)" > $(1); } && echo $(1))
LNX_STAMP := $(call flagstamp,$(B)/obj/linux/flags,$(CC) $(LNX_FLAGS))
WIN_STAMP := $(call flagstamp,$(B)/obj/win/flags,$(MINGW) $(WIN_FLAGS))

$(B)/obj/linux/%.o: src/%.c $(LNX_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(LNX_FLAGS) -MMD -MP -c -o $@ $<
$(B)/obj/win/%.o: src/%.c $(WIN_STAMP) | $(B)/whp-shim/WinHvPlatform.h
	@mkdir -p $(dir $@)
	$(MINGW) $(WIN_FLAGS) -MMD -MP -c -o $@ $<
-include $(LNX_OBJS:.o=.d) $(WIN_OBJS:.o=.d)

$(B)/vslop: $(LNX_OBJS) $(TPM_A) | $(B)
	$(CC) $(CFLAGS) -pthread -o $@ $(LNX_OBJS) $(TPM_LIBS) $(SDL_LIBS)
	@$(if $(TPM),echo "$@: with TPM 2.0 (libtpms from $(LIBTPMS_DIR))",echo "$@: without TPM (no libtpms in $(LIBTPMS_DIR), or no OpenSSL headers; see tools/fetch_libtpms.sh)")
	@$(if $(SDL_CFLAGS),echo "$@: with an SDL2 window (-display sdl)",echo "$@: terminal only (no SDL2: install libsdl2-dev or see tools/fetch_sdl2.sh)")

# The TPM's unit test (tests/test_tpm.sh): the CRB device and its ACPI
# tables with libtpms behind them, driven the way a guest driver does.
tpm-check:
	@test -n "$(TPM)"
TPM_TEST_SRCS := tests/test_tpm.c src/dev/dev_tpm.c src/dev/dev_acpi.c src/core/guest_mem.c src/core/snap_fmt.c
$(B)/test_tpm: $(TPM_TEST_SRCS) $(wildcard src/*/*.h) $(TPM_A) | $(B)
	$(CC) $(CFLAGS) $(TPM_CFLAGS) -Isrc -Wno-unused-function -o $@ $(TPM_TEST_SRCS) $(TPM_LIBS)
# the same test built for Windows, to run under Wine (or on Windows)
$(B)/test_tpm.exe: $(TPM_TEST_SRCS) $(wildcard src/*/*.h) $(MTPM_A) | $(B)
	$(MINGW) $(CFLAGS) $(MTPM_CFLAGS) -Isrc -Wno-unused-function -o $@ $(TPM_TEST_SRCS) $(MTPM_LIBS)

windows: | $(B)
	@if command -v $(MINGW) >/dev/null && [ -e $(WHPHDR) ]; then $(MAKE) --no-print-directory $(B)/vslop.exe $(B)/vslop-manager.exe $(B)/vslop-agent.exe; \
	 else echo "MinGW-w64 not found: skipping $(B)/vslop.exe"; fi

# vslop.exe's manifest: UTF-8 process code page (paths from -config files)
$(B)/vslop_res.o: src/vslop.rc src/vslop.manifest | $(B)
	$(WINDRES) src/vslop.rc -O coff -o $@

# MinGW-w64 ships the WHP headers in lowercase; vslop.c includes them the
# way the Windows SDK spells them.
$(B)/whp-shim/WinHvPlatform.h:
	mkdir -p $(B)/whp-shim
	ln -sf $(WHPHDR) $(B)/whp-shim/WinHvPlatform.h
	ln -sf $(dir $(WHPHDR))winhvemulation.h $(B)/whp-shim/WinHvEmulation.h

$(B)/vslop.exe: $(WIN_OBJS) $(MTPM_A) $(B)/vslop_res.o | $(B)
	$(MINGW) $(CFLAGS) -o $@ $(WIN_OBJS) $(B)/vslop_res.o $(MTPM_LIBS) -lwinhvplatform -lwinhvemulation -luser32 -lgdi32 -lshell32 -lwinmm -lws2_32 -liphlpapi -lbcrypt
	@$(if $(MTPM),echo "$@: with TPM 2.0 (OpenSSL + libtpms from $(MINGW_TPM_DIR))",echo "$@: without TPM (see tools/build_mingw_tpm.sh)")

# The VM manager (Windows GUI): plain Win32 + common controls; dialogs and
# manifest in src/manager.rc
$(B)/manager_res.o: src/manager.rc src/manager_res.h src/manager.manifest | $(B)
	$(WINDRES) -Isrc src/manager.rc -O coff -o $@
$(B)/vslop-manager.exe: src/manager_win.c src/manager_core.h src/manager_res.h src/core/vslop_config.c src/core/vslop_config.h src/attach.h src/attach_view_win.h $(B)/manager_res.o | $(B)
	$(MINGW) $(CFLAGS) -Isrc -municode -mwindows -o $@ src/manager_win.c src/core/vslop_config.c $(B)/manager_res.o -lcomctl32 -lcomdlg32 -lshell32 -lole32 -lws2_32 -lbcrypt -lgdi32 -luser32

# The guest agent (docs/GUEST_AGENT.md): runs inside the guest. Linux:
# static, so one binary runs on any distribution (and in a test initrd);
# Windows: a GUI program with no visible window.
AGENT_SRCS := tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c
$(B)/vslop-agent: $(AGENT_SRCS) src/ctl/agent_proto.h | $(B)
	$(CC) $(CFLAGS) -static -s -Isrc -o $@ $(AGENT_SRCS)
$(B)/vslop-agent.exe: $(AGENT_SRCS) src/ctl/agent_proto.h | $(B)
	$(MINGW) $(CFLAGS) -s -Isrc -municode -mwindows -o $@ $(AGENT_SRCS) -lole32 -luuid -lshell32

# for tests/test_display.sh: the SDL2 compiler flags, then the libraries
sdl-flags:
	@$(if $(SDL_CFLAGS),echo "$(SDL_CFLAGS)"; echo "$(SDL_LIBS)",true)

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
	./tests/test_guest_mem.sh
	./tests/test_display.sh
	./tests/test_bios_fast.sh
	./tests/test_config.sh
	./tests/test_term_filter.sh
	./tests/test_manager.sh
	./tests/test_bootdemo.sh
	./tests/test_linux_boot.sh
	./tests/test_vdi.sh
	./tests/test_vdi_chain.sh
	./tests/test_disk_guard.sh
	./tests/test_disk_safety_linux.sh
	./tests/test_ahci.sh
	./tests/test_usb.sh
	./tests/test_power_button.sh
	./tests/test_attach.sh
	./tests/test_close.sh
	./tests/test_guest_tools.sh
	./tests/test_tpm.sh
	./tests/test_tpm_ppi.sh
	./tests/test_tpm_ppi_linux.sh
	./tests/test_fw_vars.sh
	./tests/test_uefi_flash.sh
	./tests/test_smbios.sh
	./tests/test_control.sh
	./tests/test_control_net.sh
	./tests/test_snapshot.sh
	./tests/test_snapshot_linux.sh
	./tests/test_gdb.sh
	./tests/test_nested.sh
	./tests/test_pmu.sh
	./tests/test_topo.sh
	./tests/test_xhci.sh
	./tests/test_nohost.sh
	./tests/test_mgr.sh
	./tests/test_serial_wait.sh
	./tests/test_net_thread.sh
	./tests/test_nat_persist.sh
	./tests/test_virtiofs.sh
	./tests/test_virtio_gpu.sh
	./tests/test_virtio_net.sh
	./tests/test_agent.sh
	./tests/test_agent_linux.sh
	./tests/test_virtio_gpu_linux.sh
	./tests/test_virtio_gpu_resize_linux.sh

# Network throughput benchmark: the e1000e and the NAT driven by a simulated
# guest over loopback sockets, no hypervisor needed (not part of `test`).
bench: $(B)/bench_net
	$(B)/bench_net
BENCH_SRCS := tests/bench_net.c $(foreach d,core bios dev net disk,$(wildcard src/$(d)/*.c)) src/host/host_posix.c src/host/host_fs_posix.c
$(B)/bench_net: $(BENCH_SRCS) $(wildcard src/*/*.h) | $(B)
	$(CC) $(CFLAGS) -Isrc -Wno-unused-function -pthread -o $@ $(BENCH_SRCS)

# libFuzzer targets for the device models (needs clang; not part of `test`).
# Run them with tests/fuzz/run.sh; see SECURITY.md.
fuzz:
	./tests/fuzz/build.sh

clean:
	rm -rf $(B)

.PHONY: all windows test clean tpm-check fuzz bench sdl-flags
