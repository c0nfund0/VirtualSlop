# SPDX-License-Identifier: GPL-3.0-or-later
# VirtualSlop - Linux-side build. Everything built lands in build/ (gitignored),
# which is also the folder to copy to a Windows machine.
#
#   make            build/vslop (Linux, KVM), build/vslop.exe and
#                   build/vslop-manager.exe (Windows, cross-compiled if
#                   MinGW-w64 is installed), build/vslbench.img,
#                   and a copy of the test boot image
#   make test       every check that can run here; the ones that need /dev/kvm,
#                   QEMU or busybox-static skip themselves when it is missing.
#                   Before a push to bootstrap; CI runs it on every push.
#   make test-changed   while developing: `make`, then only the tests that
#                   cover the files changed since the merge-base with
#                   origin/bootstrap (tools/test_changed.py). BASE=REF
#                   compares with REF, DRY=1 only lists, EXTRA=1 also runs
#                   covering tests kept out of `make test`
#   make clean
#   make RUST=1     the same, with the Rust pilot's modules in place of
#                   their C versions (docs/RUST_PILOT.md; needs rustc)
B      := build
CFLAGS ?= -O2
CFLAGS += -std=gnu11 -Wall -Wextra
MINGW  := x86_64-w64-mingw32-gcc
# Hardening for the programs we ship (docs/CODING.md 6; tests/test_hardening.sh
# checks the result). HARDEN=0 builds without, to measure or to debug.
#   Linux: stack canaries, FORTIFY (3 where the compiler has
#   __builtin_dynamic_object_size, GCC 12+/clang; else 2), PIE, full RELRO,
#   non-executable stack, CET (IBT/SHSTK markers) and stack-clash probes.
#   MinGW: stack canaries from GCC's libssp, linked statically so vslop.exe
#   needs no libssp-0.dll; ASLR with a relocation table, 64-bit (high
#   entropy) ASLR with an image base above 4 GB, DEP. _FORTIFY_SOURCE=2 is
#   passed but does nothing before mingw-w64 11 (Ubuntu 22.04 has 8; its
#   headers have no fortify support, and GCC's own libssp headers clash
#   with them: gnu_inline errors in stdio.h); mingw-w64 11 and later
#   fortify with the checks in its own libmingwex. No CFG/CET: GCC cannot
#   emit them; build.bat's MSVC build has both.
HARDEN ?= 1
# The process sandbox is always on (src/core/sandbox.h). SANDBOX_DEBUG=1
# builds the developer's log mode in: with VSLOP_DEBUG=sandbox a system
# call outside the seccomp allow-list is logged and let through instead of
# stopping vslop - not a sandbox, so never in a default or release build
# (-version's features line says "sandbox-debug"). Build it into its own
# folder: make B=build/sandbox-debug SANDBOX_DEBUG=1 build/sandbox-debug/vslop
SANDBOX_DEBUG ?=
SBX_CF := $(if $(filter 1,$(SANDBOX_DEBUG)),-DSANDBOX_DEBUG)
comma := ,
# cc_ok COMPILER,FLAGS,PROGRAM: 1 when PROGRAM compiles and links with FLAGS
cc_ok = $(shell printf '%s\n' '$(3)' | $(1) $(2) -Werror -x c -o /dev/null - >/dev/null 2>&1 && echo 1)
CC_MAIN := int main(void) { return 0; }
CC_DOS  := int main(void) { char b[4]; return (int)__builtin_dynamic_object_size(b, 0); }
FORTIFY_LVL := $(if $(call cc_ok,$(CC),-O2,$(CC_DOS)),3,2)
HARDEN_CF := $(if $(filter 1,$(HARDEN)),-fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=$(FORTIFY_LVL) \
             -fstack-clash-protection $(if $(call cc_ok,$(CC),-fcf-protection,$(CC_MAIN)),-fcf-protection))
HARDEN_PIE := $(if $(filter 1,$(HARDEN)),-fPIE)
LD_RELRO   := -Wl$(comma)-z$(comma)relro -Wl$(comma)-z$(comma)now -Wl$(comma)-z$(comma)noexecstack
HARDEN_LD  := $(if $(filter 1,$(HARDEN)),-pie $(LD_RELRO))
# libssp only where the toolchain has one: mingw-w64 11 and later keep the
# stack-protector functions in its own runtime (libmingwex) and ship none.
MSSP_A     := $(wildcard $(shell $(MINGW) -print-file-name=libssp.a 2>/dev/null))
MSSP       := $(if $(MSSP_A),-Wl$(comma)-Bstatic -lssp -Wl$(comma)-Bdynamic)
MHARDEN_CF := $(if $(filter 1,$(HARDEN)),-fstack-protector-strong -D_FORTIFY_SOURCE=2)
MHARDEN_LD := $(if $(filter 1,$(HARDEN)),-Wl$(comma)--dynamicbase -Wl$(comma)--nxcompat -Wl$(comma)--high-entropy-va \
              -Wl$(comma)--image-base$(comma)0x140000000 $(MSSP))
# The version (CHANGELOG.md; docs/RELEASING.md): src/version.h holds the
# release number; tools/version_info.sh writes the commit (git describe),
# the build date and the VERSIONINFO values into $(B)/gen/vslop_build.h,
# rewritten only when they change. Only the files that print the version
# see it (VERSION_CF), so a new commit rebuilds those and nothing else.
VER_H := $(shell sh tools/version_info.sh $(B)/gen/vslop_build.h)
VERSION_CF := -DVSLOP_BUILD_INFO -I$(B)/gen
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
MTPM_LIBS   := $(if $(MTPM),$(MTPM_A) $(wildcard $(MINGW_TPM_DIR)/lib/libtre.a) $(MINGW_TPM_DIR)/lib/libcrypto.a -lcrypt32 -lbcrypt -ladvapi32 -lws2_32 -luser32 $(if $(MSSP_A),-l:libssp.a) -l:libwinpthread.a)
# 3D GPU (-gpu3d on): virglrenderer (MIT), Venus over the host's Vulkan, run-
# ning the guest's 3D command stream on the host GPU. Pinned in
# tools/third_party.lock; tools/fetch_virglrenderer.sh installs the public
# headers, tools/build_mingw_virgl.sh cross-builds the MinGW library
# (libepoxy + virglrenderer) into MINGW_VIRGL_DIR (needs meson + ninja).
# The release Linux/KVM build never links the library (fetch_virglrenderer.sh
# installs headers only), so -gpu3d on there offers no capset
# (src/host/host_gpu3d.c: gpu3d_backend stays NULL, fail closed). Without the
# library the Windows build is the same; virglrenderer loads the Vulkan
# driver (vulkan-1.dll) itself, so no SDK is linked.
VIRGL_DIR ?= $(B)/third_party/virglrenderer
VIRGL_A := $(wildcard $(VIRGL_DIR)/lib/libvirglrenderer.a)
VIRGL   := $(if $(and $(VIRGL_A),$(wildcard $(VIRGL_DIR)/include/virglrenderer.h)),1)
VIRGL_CFLAGS := $(if $(VIRGL),-DGPU3D_VIRGL -I$(VIRGL_DIR)/include)
VIRGL_LIBS   := $(if $(VIRGL),$(VIRGL_A) $(wildcard $(VIRGL_DIR)/lib/libvirgl.a) -lepoxy -ldl -lpthread -lm)
MINGW_VIRGL_DIR ?= $(B)/third_party/mingw-virgl
MVIRGL_A := $(wildcard $(MINGW_VIRGL_DIR)/lib/libvirglrenderer.a)
MVIRGL   := $(if $(and $(MVIRGL_A),$(wildcard $(MINGW_VIRGL_DIR)/include/virglrenderer.h)),1)
MVIRGL_CFLAGS := $(if $(MVIRGL),-DGPU3D_VIRGL -I$(MINGW_VIRGL_DIR)/include)
MVIRGL_LIBS   := $(if $(MVIRGL),$(MVIRGL_A) $(MINGW_VIRGL_DIR)/lib/libvirgl.a -L$(MINGW_VIRGL_DIR)/lib -lepoxy -lopengl32 -lgdi32 -lws2_32 -lbcrypt $(if $(MSSP_A),-l:libssp.a) -l:libwinpthread.a)
# The Linux build's window (-display sdl) needs SDL2: from pkg-config
# (libsdl2-dev), else from SDL_DIR (tools/fetch_sdl2.sh puts the headers
# there). Without it vslop builds as before, terminal only. NOSDL=1: never.
SDL_DIR ?= $(B)/third_party/sdl2
SDL2_PC := $(if $(NOSDL),,$(shell pkg-config --exists sdl2 2>/dev/null && echo 1))
SDL2_LOCAL := $(if $(NOSDL)$(SDL2_PC),,$(wildcard $(SDL_DIR)/include/SDL2/SDL.h))
SDL_CFLAGS := $(if $(SDL2_PC),-DHAVE_SDL2 $(shell pkg-config --cflags sdl2),$(if $(SDL2_LOCAL),-DHAVE_SDL2 -D_REENTRANT -I$(SDL_DIR)/include/SDL2 -I$(SDL_DIR)/include))
SDL_LIBS   := $(if $(SDL2_PC),$(shell pkg-config --libs sdl2),$(if $(SDL2_LOCAL),-L$(SDL_DIR)/lib -lSDL2))
# -audio host on Linux plays through ALSA when its headers are installed
# (libasound2-dev); without them vslop builds as before and -audio takes
# wav:FILE or none. NOALSA=1: never.
ALSA_PC     := $(if $(NOALSA),,$(shell pkg-config --exists alsa 2>/dev/null && echo 1))
ALSA_CFLAGS := $(if $(ALSA_PC),-DHAVE_ALSA $(shell pkg-config --cflags alsa))
ALSA_LIBS   := $(if $(ALSA_PC),$(shell pkg-config --libs alsa))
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
# the screen recorder (src/host/host_record.h): both builds; Windows adds Media Foundation's
REC_SRCS := src/host/host_record.c src/host/rec_avi.c src/host/jpeg_enc.c
LNX_SRCS := src/vslop_kvm.c src/host/host_posix.c src/host/sandbox_posix.c src/host/host_fs_posix.c src/host/host_audio.c src/host/host_gpu3d.c $(REC_SRCS) $(MOD_SRCS)
WIN_SRCS := src/vslop.c src/host/host_win.c src/host/sandbox_win.c src/host/tpm_dpapi_win.c src/host/host_fs_win.c src/host/host_audio.c src/host/host_gpu3d.c src/host/hcs_win.c src/host/hcn_win.c src/host/hcs_view_win.c src/host/hcs_fast_win.c src/host/hcs_audio_win.c src/host/wasapi_out_win.c src/host/hcs_cert_win.c src/host/agent_hvsock_win.c src/host/sign_key_file_win.c src/host/sign_key_tpm_win.c src/host/sign_hvsock_win.c src/host/vmgs_seal_win.c src/host/uefi_vmgs_file.c $(REC_SRCS) src/host/rec_mf_win.c $(MOD_SRCS)
# The Rust pilot (docs/RUST_PILOT.md), off unless RUST=1: src/rust/ is built
# with rustc alone (no cargo, no crates, so no network) into one static
# library per target, linked in place of the C modules it replaces (same C
# interface). RUSTC: rustc on PATH, else rustup's ~/.cargo/bin/rustc.
RUST ?= 0
RUSTC ?= $(or $(shell command -v rustc 2>/dev/null),$(wildcard $(HOME)/.cargo/bin/rustc),rustc)
RUST_REPLACES := src/dev/dev_pflash.c
RUST_FLAGS := --edition 2021 --crate-type staticlib --crate-name vslop_rust -C opt-level=3 \
              -C panic=abort -C overflow-checks=on -C debuginfo=0 \
              -C lto=fat -C codegen-units=1 -D warnings
LNX_RUST_A := $(if $(filter 1,$(RUST)),$(B)/rust/linux/libvslop_rust.a)
WIN_RUST_A := $(if $(filter 1,$(RUST)),$(B)/rust/win/libvslop_rust.a)
ifeq ($(RUST),1)
LNX_SRCS := $(filter-out $(RUST_REPLACES),$(LNX_SRCS))
WIN_SRCS := $(filter-out $(RUST_REPLACES),$(WIN_SRCS))
endif
LNX_OBJS := $(patsubst src/%.c,$(B)/obj/linux/%.o,$(LNX_SRCS))
WIN_OBJS := $(patsubst src/%.c,$(B)/obj/win/%.o,$(WIN_SRCS))
LNX_FLAGS := $(CFLAGS) $(HARDEN_CF) $(HARDEN_PIE) $(SBX_CF) -Isrc $(TPM_CFLAGS) $(VIRGL_CFLAGS) $(SDL_CFLAGS) $(ALSA_CFLAGS) -pthread
WIN_FLAGS := $(CFLAGS) $(MHARDEN_CF) -Isrc $(MTPM_CFLAGS) $(MVIRGL_CFLAGS) -I$(B)/whp-shim
# Objects are rebuilt when the compiler flags change (TPM or SDL2 found or
# gone): each build remembers its flags in a stamp file.
flagstamp = $(shell mkdir -p $(dir $(1)) && { [ -f $(1) ] && [ "$$(cat $(1))" = "$(2)" ] || echo "$(2)" > $(1); } && echo $(1))
LNX_STAMP := $(call flagstamp,$(B)/obj/linux/flags,$(CC) $(LNX_FLAGS))
WIN_STAMP := $(call flagstamp,$(B)/obj/win/flags,$(MINGW) $(WIN_FLAGS))
# The commit goes only into the objects that print it.
VER_STAMP := $(VER_H)
$(B)/obj/linux/vslop_kvm.o $(B)/obj/win/vslop.o: $(VER_STAMP) src/version.h
$(B)/obj/linux/vslop_kvm.o: LNX_FLAGS += $(VERSION_CF)
$(B)/obj/win/vslop.o: WIN_FLAGS += $(VERSION_CF)

$(B)/obj/linux/%.o: src/%.c $(LNX_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(LNX_FLAGS) -MMD -MP -c -o $@ $<
$(B)/obj/win/%.o: src/%.c $(WIN_STAMP) | $(B)/whp-shim/WinHvPlatform.h
	@mkdir -p $(dir $@)
	$(MINGW) $(WIN_FLAGS) -MMD -MP -c -o $@ $<
-include $(LNX_OBJS:.o=.d) $(WIN_OBJS:.o=.d)

# The pilot's libraries (rebuilt when RUSTC or RUST_FLAGS change); the
# programs relink when RUST changes.
RUST_STAMP := $(call flagstamp,$(B)/obj/rust,$(RUST))
RUST_FSTAMP := $(if $(filter 1,$(RUST)),$(call flagstamp,$(B)/rust/flags,$(RUSTC) $(RUST_FLAGS)))
$(B)/rust/linux/libvslop_rust.a: $(wildcard src/rust/*.rs) $(RUST_FSTAMP)
	@mkdir -p $(dir $@)
	MAKEFLAGS= $(RUSTC) $(RUST_FLAGS) -o $@ src/rust/lib.rs
$(B)/rust/win/libvslop_rust.a: $(wildcard src/rust/*.rs) $(RUST_FSTAMP)
	@mkdir -p $(dir $@)
	MAKEFLAGS= $(RUSTC) $(RUST_FLAGS) --target x86_64-pc-windows-gnu -o $@ src/rust/lib.rs

$(B)/vslop: $(LNX_OBJS) $(TPM_A) $(LNX_RUST_A) $(RUST_STAMP) | $(B)
	$(CC) $(CFLAGS) $(HARDEN_CF) $(HARDEN_LD) -pthread -o $@ $(LNX_OBJS) $(LNX_RUST_A) $(TPM_LIBS) $(VIRGL_LIBS) $(SDL_LIBS) $(ALSA_LIBS)
	@$(if $(TPM),echo "$@: with TPM 2.0 (libtpms from $(LIBTPMS_DIR))",echo "$@: without TPM (no libtpms in $(LIBTPMS_DIR), or no OpenSSL headers; see tools/fetch_libtpms.sh)")
	@$(if $(SDL_CFLAGS),echo "$@: with an SDL2 window (-display sdl)",echo "$@: terminal only (no SDL2: install libsdl2-dev or see tools/fetch_sdl2.sh)")
	@$(if $(ALSA_PC),echo "$@: -audio host through ALSA",echo "$@: -audio without host sound (no ALSA headers: libasound2-dev); wav:FILE works")

# The TPM's unit test (tests/test_tpm.sh): the CRB device and its ACPI
# tables with libtpms behind them, driven the way a guest driver does.
tpm-check:
	@test -n "$(TPM)"
TPM_TEST_SRCS := tests/test_tpm.c src/dev/dev_tpm.c src/dev/tpm_file.c src/dev/dev_acpi.c src/core/guest_mem.c src/core/snap_fmt.c
$(B)/test_tpm: $(TPM_TEST_SRCS) $(wildcard src/*/*.h) tests/stub_tpm_crypt.h $(TPM_A) | $(B)
	$(CC) $(CFLAGS) $(TPM_CFLAGS) -Isrc -Itests -Wno-unused-function -pthread -o $@ $(TPM_TEST_SRCS) $(TPM_LIBS)
# the same test built for Windows, to run under Wine (or on Windows)
$(B)/test_tpm.exe: $(TPM_TEST_SRCS) src/host/tpm_dpapi_win.c $(wildcard src/*/*.h) $(MTPM_A) | $(B)
	$(MINGW) $(CFLAGS) $(MTPM_CFLAGS) -Isrc -Wno-unused-function -o $@ $(TPM_TEST_SRCS) src/host/tpm_dpapi_win.c $(MTPM_LIBS)

windows: | $(B)
	@if command -v $(MINGW) >/dev/null && [ -e $(WHPHDR) ]; then $(MAKE) --no-print-directory $(B)/vslop.exe $(B)/vslop-manager.exe $(B)/vslop-agent.exe $(B)/vslop-screen.exe $(B)/vslop-vdd.exe; \
	 else echo "MinGW-w64 not found: skipping $(B)/vslop.exe"; fi

# vslop.exe's manifest: UTF-8 process code page (paths from -config files)
$(B)/vslop_res.o: src/vslop.rc src/vslop.manifest src/vslop.ico src/versioninfo.rc src/version.h $(VER_H) | $(B)
	$(WINDRES) -Isrc $(VERSION_CF) src/vslop.rc -O coff -o $@

# MinGW-w64 ships the WHP headers in lowercase; vslop.c includes them the
# way the Windows SDK spells them.
$(B)/whp-shim/WinHvPlatform.h:
	mkdir -p $(B)/whp-shim
	ln -sf $(WHPHDR) $(B)/whp-shim/WinHvPlatform.h
	ln -sf $(dir $(WHPHDR))winhvemulation.h $(B)/whp-shim/WinHvEmulation.h

$(B)/vslop.exe: $(WIN_OBJS) $(MTPM_A) $(MVIRGL_A) $(WIN_RUST_A) $(RUST_STAMP) $(B)/vslop_res.o | $(B)
	$(MINGW) $(CFLAGS) $(MHARDEN_CF) -o $@ $(WIN_OBJS) $(WIN_RUST_A) $(B)/vslop_res.o $(MTPM_LIBS) $(MVIRGL_LIBS) $(MHARDEN_LD) -lwinhvplatform -lwinhvemulation -luser32 -lgdi32 -lshell32 -lole32 -lcomdlg32 -lwinmm -lws2_32 -liphlpapi -lbcrypt -lmfuuid -loleaut32 -lcrypt32 -lncrypt -ladvapi32 -luuid
	python3 tools/pe_swaprun.py $@   # run from swap: survives its drive being pulled (tools/pe_swaprun.py)
	@$(if $(MTPM),echo "$@: with TPM 2.0 (OpenSSL + libtpms from $(MINGW_TPM_DIR))",echo "$@: without TPM (see tools/build_mingw_tpm.sh)")
	@$(if $(MVIRGL),echo "$@: with 3D GPU (virglrenderer OpenGL from $(MINGW_VIRGL_DIR))",echo "$@: without 3D GPU (no virglrenderer in $(MINGW_VIRGL_DIR); see tools/fetch_virglrenderer.sh)")

# The VM manager (Windows GUI): plain Win32 + common controls; dialogs and
# manifest in src/manager.rc. MGR_ENGINE_SRCS: the engines' capability
# table and the HCS disk's plan and conversion (src/manager_engine.h)
MGR_ENGINE_SRCS := src/core/engine.c src/core/hcs_doc.c src/core/json_w.c src/disk/img_read.c src/disk/inflate.c src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/fve_probe.c
$(B)/manager_res.o: src/manager.rc src/manager_res.h src/manager.manifest src/vslop.ico src/versioninfo.rc src/version.h $(VER_H) | $(B)
	$(WINDRES) -Isrc $(VERSION_CF) src/manager.rc -O coff -o $@
# every header: a hand-kept list missed some, and an old program was tested
$(B)/vslop-manager.exe: $(wildcard src/*.h src/*/*.h) src/manager_win.c src/manager_core.h src/manager_import.h src/manager_ui_win.h src/manager_service_win.h src/manager_snap_win.h src/manager_capt.h src/manager_capt_win.h src/manager_update.h src/manager_update_core.h src/manager_labels.h src/manager_labels_win.h src/manager_cmdline.h src/manager_cmdline_win.h src/manager_vmops_win.h src/manager_usb.h src/manager_usb_win.h src/manager_res.h src/core/vslop_config.c src/core/vslop_config.h src/attach.h src/attach_view_win.h src/version.h $(VER_STAMP) $(B)/manager_res.o \
                      src/manager_engine.h src/manager_hcs_win.h $(MGR_ENGINE_SRCS) src/core/engine.h src/core/hcs_doc.h src/core/json_w.h src/disk/img_read.h src/disk/inflate.h src/disk/vhd_write.h src/disk/disk_vhdx.h src/disk/fve_probe.h | $(B)
	$(MINGW) $(CFLAGS) $(MHARDEN_CF) $(VERSION_CF) -Isrc -municode -mwindows -o $@ src/manager_win.c src/core/vslop_config.c $(MGR_ENGINE_SRCS) $(B)/manager_res.o $(MHARDEN_LD) -lcomctl32 -lcomdlg32 -lshell32 -lole32 -lws2_32 -lbcrypt -lwinhttp -lgdi32 -luser32 -lnetapi32 -lsecur32
	python3 tools/pe_swaprun.py $@

# The guest agent (docs/GUEST_AGENT.md): runs inside the guest. Linux:
# static, so one binary runs on any distribution (and in a test initrd);
# Windows: a GUI program with no visible window.
AGENT_SRCS := tools/guest-agent/vslop-agent.c src/ctl/agent_proto.c
# Hardened like vslop; the Linux one as a static PIE (ASLR without a loader).
$(B)/vslop-agent: $(AGENT_SRCS) src/ctl/agent_proto.h tools/guest-agent/winlist_x11.h tools/guest-agent/clip_x11.h src/version.h $(VER_STAMP) | $(B)
	$(CC) $(CFLAGS) $(HARDEN_CF) $(VERSION_CF) $(if $(filter 1,$(HARDEN)),-static-pie $(LD_RELRO),-static) -s -Isrc -o $@ $(AGENT_SRCS)
# The Linux VM manager (GTK 3: Ubuntu/Debian libgtk-3-dev, Fedora gtk3-devel).
# A program of its own, not in "all": nothing else here needs GTK.
GTKMGR_SRCS := $(wildcard src/manager_gtk*.c) src/core/vslop_config.c
$(B)/vslop-manager: $(GTKMGR_SRCS) $(wildcard src/manager_*.h) src/core/vslop_config.h src/vslop.ico src/version.h $(VER_STAMP) | $(B)
	@pkg-config --exists gtk+-3.0 || { echo "$@: GTK 3's headers are missing (Ubuntu/Debian: libgtk-3-dev, Fedora: gtk3-devel, Arch: gtk3)"; exit 1; }
	$(CC) $(CFLAGS) $(HARDEN_CF) $(HARDEN_LD) $(VERSION_CF) -Isrc $$(pkg-config --cflags gtk+-3.0) -o $@ $(GTKMGR_SRCS) $$(pkg-config --libs gtk+-3.0) -lm
$(B)/agent_res.o: tools/guest-agent/vslop-agent.rc src/vslop.ico src/versioninfo.rc src/version.h $(VER_H) | $(B)
	$(WINDRES) -Isrc $(VERSION_CF) tools/guest-agent/vslop-agent.rc -O coff -o $@
$(B)/vslop-agent.exe: $(AGENT_SRCS) $(B)/agent_res.o src/ctl/agent_proto.h tools/guest-agent/winlist_x11.h tools/guest-agent/clip_x11.h src/version.h $(VER_STAMP) | $(B)
	$(MINGW) $(CFLAGS) $(MHARDEN_CF) $(VERSION_CF) -s -Isrc -municode -mwindows -o $@ $(AGENT_SRCS) $(B)/agent_res.o $(MHARDEN_LD) -lole32 -luuid -lshell32 -liphlpapi -lwtsapi32 -ladvapi32
	python3 tools/pe_swaprun.py $@
# The HCS engine's guest side for Windows guests (docs/HCS_ENGINE.md "The
# fast view"): the VSlopScreen service and the Virtual Display Driver's
# helper, on the guest tools disc in windows\screen. Hardened like the agent.
SCREEN_SRCS := $(addprefix tools/guest-agent/win/,vslop-screen.c screen_dup.c screen_dxgi.c screen_core.c screen_sound.c sound_wasapi.c)
$(B)/vslop-screen.exe: $(SCREEN_SRCS) $(wildcard tools/guest-agent/win/screen_*.h) tools/guest-agent/win/sound_wasapi.h src/core/fastview_proto.h src/core/fastaudio_proto.h | $(B)
	$(MINGW) $(CFLAGS) $(MHARDEN_CF) -s -Isrc -municode -mwindows -o $@ $(SCREEN_SRCS) $(MHARDEN_LD) -ld3d11 -ldxgi -luuid -lws2_32 -lgdi32 -luser32 -lshell32 -ladvapi32 -lwtsapi32 -luserenv -lcfgmgr32 -lole32 -lsetupapi
$(B)/vslop-vdd.exe: tools/guest-agent/win/vslop-vdd.c | $(B)
	$(MINGW) $(CFLAGS) $(MHARDEN_CF) -s -municode -o $@ $< $(MHARDEN_LD) -lsetupapi -lnewdev -luser32 -lcfgmgr32

# tools/memlat: memory latency by pointer chasing (tools/memlat/README.md),
# for the host and for guests (static: runs from a test initramfs). Not in
# `all`: `make memlat`.
memlat: $(B)/memlat $(if $(shell command -v $(MINGW) 2>/dev/null),$(B)/memlat.exe)
$(B)/memlat: tools/memlat/memlat.c | $(B)
	$(CC) -O2 -Wall -Wextra -static -o $@ $<
$(B)/memlat.exe: tools/memlat/memlat.c | $(B)
	$(MINGW) -O2 -Wall -Wextra -static -o $@ $<

# for tests/test_display.sh: the SDL2 compiler flags, then the libraries
sdl-flags:
	@$(if $(SDL_CFLAGS),echo "$(SDL_CFLAGS)"; echo "$(SDL_LIBS)",true)

$(B)/vslbench.img: bench/boot.S bench/bench.c bench/bench.ld | $(B)
	$(CC) $(M16) -c bench/bench.c -o $(B)/bench.o
	$(CC) -m16 -c bench/boot.S -o $(B)/bench_boot.o
	ld -m elf_i386 -T bench/bench.ld -o $@ $(B)/bench_boot.o $(B)/bench.o
	truncate -s 1474560 $@

# vslbench64 (bench/README.md "vslbench64"): the 64-bit benchmark OS as a
# hybrid ISO (BIOS CD/disk; UEFI too when MinGW-w64 is installed), the host
# tool vslbench-host for Linux and Windows, and build/vslbench64-out/ with
# them, bench/compare64.py and the HOWTO. Not in `all`: `make bench64`;
# vslbench64.iso is in the releases (owner, 2027-01-02). vslbench64-quick.iso is the test
# build (tests/test_vslbench64.sh): short tests, then ACPI power off.
# vslbench64-monitor.iso (B64_MONITOR): the lost-time test once a second,
# until the VM is switched off (HOWTO.txt "Monitor").
B64_DEPS := $(wildcard bench/b64/*.c bench/b64/*.h bench/b64/*.S bench/b64/*.ld bench/b64/*.py) \
            bench/b64/build.sh bench/b64/HOWTO.txt src/dev/font_vga16.h
B64_HOST := bench/b64/host.c bench/b64/hostnet.c bench/b64/hostdisk.c bench/b64/bench64.c bench/b64/work.S
B64_EXE  := $(if $(shell command -v $(MINGW) 2>/dev/null),$(B)/vslbench-host.exe)
bench64: $(B)/vslbench64.iso $(B)/vslbench64-monitor.iso $(B)/vslbench-host $(B64_EXE) bench/compare64.py
	mkdir -p $(B)/vslbench64-out
	cp $(B)/vslbench64.iso $(B)/vslbench64-monitor.iso $(B)/vslbench-host $(B64_EXE) bench/compare64.py $(B)/vslbench64-out/
	cp bench/b64/HOWTO.txt $(B)/vslbench64-out/HOWTO.txt
$(B)/vslbench64.iso: $(B64_DEPS) | $(B)
	CC="$(CC)" MINGW="$(MINGW)" B64_EXTRA= sh bench/b64/build.sh $(B)/b64 $@
$(B)/vslbench64-monitor.iso: $(B64_DEPS) | $(B)
	CC="$(CC)" MINGW="$(MINGW)" B64_EXTRA="-DB64_MONITOR" sh bench/b64/build.sh $(B)/b64m $@
$(B)/vslbench64-quick.iso: $(B64_DEPS) | $(B)
	CC="$(CC)" MINGW="$(MINGW)" B64_EXTRA="-DB64_SECONDS=0.15 -DB64_POWEROFF" sh bench/b64/build.sh $(B)/b64q $@
$(B)/vslbench-host: $(B64_HOST) bench/b64/bench64.h bench/b64/netproto.h bench/b64/diskmark.h | $(B)
	$(CC) -O2 -Wall -Wextra -static -pthread -o $@ $(B64_HOST)
$(B)/vslbench-host.exe: $(B64_HOST) bench/b64/bench64.h bench/b64/netproto.h bench/b64/diskmark.h | $(B)
	$(MINGW) -O2 -Wall -Wextra -static -o $@ $(B64_HOST) -lws2_32

$(B)/bootdemo.img: tests/bootdemo.img | $(B)
	cp tests/bootdemo.img $@

test: all
	./tests/test_hcs.sh
	./tests/test_hcs_wine.sh
	./tests/test_engine.sh
	./tests/test_fastview.sh
	./tests/test_fastaudio.sh
	./tests/test_screen_core.sh
	./tests/test_screen_wine.sh
	./tests/test_sound_wine.sh
	./tests/test_vmgs.sh
	python3 tools/vslop_emu.py tests/bootdemo.img
	python3 tests/test_pic_pit.py
	python3 tests/test_cmos.py
	./tests/test_rtc.sh
	python3 tests/test_i8042.py
	python3 tests/test_uart.py
	./tests/test_select.sh
	./tests/test_tidy.sh
	./tests/test_guest_mem.sh
	./tests/test_hardening.sh
	./tests/test_fuzz_repro.sh
	./tests/test_display.sh
	./tests/test_bios_fast.sh
	./tests/test_config.sh
	./tests/test_options.sh
	./tests/test_term_filter.sh
	./tests/test_log.sh
	./tests/test_boot_trace.sh
	./tests/test_mmio_insn.sh
	./tests/test_doorbell.sh
	./tests/test_manager.sh
	./tests/test_vmlib.sh
	./tests/test_manager_gtk.sh
	./tests/test_import.sh
	./tests/test_ova.sh
	./tests/test_update.sh
	./tests/test_release_tool.sh
	./tests/test_ci_reuse.sh
	./tests/test_ci_policy.sh
	./tests/test_release_package.sh
	./tests/test_bootdemo.sh
	./tests/test_timeout_watchdog.sh
	./tests/test_linux_boot.sh
	./tests/test_vdi.sh
	./tests/test_vhdx.sh
	./tests/test_vdi_chain.sh
	./tests/test_vhd.sh
	./tests/test_vhd_linux.sh
	./tests/test_vhdx_linux.sh
	./tests/test_disk_snap.sh
	./tests/test_disk_chain.sh
	./tests/test_disk_grow.sh
	./tests/test_disk_guard.sh
	./tests/test_disk_safety_linux.sh
	./tests/test_disk_snap_linux.sh
	./tests/test_virtio_blk.sh
	./tests/test_nvme.sh
	./tests/test_virtio_blk_linux.sh
	./tests/test_nvme_linux.sh
	./tests/test_drives_linux.sh
	./tests/test_cdrom_linux.sh
	./tests/test_pirq_linux.sh
	./tests/test_rtc_linux.sh
	./tests/test_ahci.sh
	./tests/test_ahci_worker.sh
	./tests/test_disk_worker.sh
	./tests/test_disk_hotplug.sh
	./tests/test_cd_drive.sh
	./tests/test_disk_hotplug_linux.sh
	./tests/test_disk_grow_linux.sh
	./tests/test_cpuhp.sh
	./tests/test_cpu_hotplug_linux.sh
	./tests/test_usb.sh
	./tests/test_usb_pass.sh
	./tests/test_usb_pass_linux.sh
	./tests/test_power_button.sh
	./tests/test_crash_linux.sh
	./tests/test_defaults_linux.sh
	./tests/test_sandbox.sh
	./tests/test_attach.sh
	./tests/test_close.sh
	./tests/test_vmwin.sh
	./tests/test_win_resident.sh
	./tests/test_version.sh
	./tests/test_guest_tools.sh
	./tests/test_tpm.sh
	./tests/test_tpm_file.sh
	./tests/test_tpm_ppi.sh
	./tests/test_tpm_ppi_linux.sh
	./tests/test_fw_vars.sh
	./tests/test_rust_pflash.sh
	./tests/test_uefi_flash.sh
	./tests/test_ovmf_package.sh
	./tests/test_fetch_pinned.sh
	./tests/test_smbios.sh
	./tests/test_fw_tables.sh
	./tests/test_control.sh
	./tests/test_control_net.sh
	./tests/test_park_wait.sh
	./tests/test_vnc.sh
	./tests/test_vnc_linux.sh
	./tests/test_snapshot.sh
	./tests/test_tsc_sync.sh
	./tests/test_snapshot_linux.sh
	./tests/test_snap_tsc_linux.sh
	./tests/test_virtiofs_snap_linux.sh
	./tests/test_compat.sh
	./tests/test_gdb.sh
	./tests/test_nested.sh
	./tests/test_nested_snap_linux.sh
	./tests/test_hyperv.sh
	./tests/test_hyperv_linux.sh
	./tests/test_mem_pages.sh
	./tests/test_pmu.sh
	./tests/test_cpu_timer.sh
	./tests/test_topo.sh
	./tests/test_xhci.sh
	./tests/test_nohost.sh
	./tests/test_net_ip6.sh
	./tests/test_pm_button.sh
	./tests/test_vmfolder_links.sh
	./tests/test_net_capture.sh
	./tests/test_net_dns.sh
	./tests/test_net_inet.sh
	./tests/test_net_rate.sh
	./tests/test_net_bridge.sh
	./tests/test_mgr.sh
	./tests/test_serial_wait.sh
	./tests/test_net_thread.sh
	./tests/test_nat_persist.sh
	./tests/test_virtiofs.sh
	./tests/test_virtio_gpu.sh
	./tests/test_gpu3d_snap.sh
	./tests/test_virtio_net.sh
	./tests/test_virtio_input.sh
	./tests/test_virtio_rng.sh
	./tests/test_virtio_mem.sh
	./tests/test_hda.sh
	./tests/test_e1000e.sh
	./tests/test_agent.sh
	./tests/test_agent_resize.sh
	./tests/test_agent_wlclip.sh
	./tests/test_agent_svc.sh
	./tests/test_guest_install.sh
	./tests/test_guest_logo.sh
	./tests/test_guest_send.sh
	./tests/test_guest_gpup.sh
	./tests/test_sign_svc.sh
	./tests/test_agent_linux.sh
	./tests/test_virtio_gpu_linux.sh
	./tests/test_virtio_gpu_resize_linux.sh
	./tests/test_virtio_gpu_monitors_linux.sh
	./tests/test_gpu3d_snap_linux.sh
	./tests/test_virtio_input_linux.sh
	./tests/test_virtio_rng_linux.sh
	./tests/test_hda_linux.sh
	./tests/test_mic_linux.sh
	./tests/test_record.sh
	./tests/test_record_linux.sh
	./tests/test_mem_pages_linux.sh
	./tests/test_live_memory_linux.sh

# Only the tests that cover what changed (tools/test_changed.py says how it
# chooses); it runs `make` first.
test-changed:
	@python3 tools/test_changed.py $(if $(BASE),--base $(BASE)) $(if $(filter 1,$(DRY)),--dry-run) $(if $(filter 1,$(EXTRA)),--extra)

# Network throughput benchmark: the e1000e and the NAT driven by a simulated
# guest over loopback sockets, no hypervisor needed (not part of `test`).
bench: $(B)/bench_net
	$(B)/bench_net
BENCH_SRCS := tests/bench_net.c $(foreach d,core bios dev net disk,$(wildcard src/$(d)/*.c)) src/ctl/agent.c src/ctl/agent_proto.c src/host/host_posix.c src/host/sandbox_posix.c src/host/host_fs_posix.c src/host/host_gpu3d.c
$(B)/bench_net: $(BENCH_SRCS) $(wildcard src/*/*.h) | $(B)
	$(CC) $(CFLAGS) $(HARDEN_CF) $(HARDEN_PIE) $(HARDEN_LD) -Isrc -Wno-unused-function -pthread -o $@ $(BENCH_SRCS)

# libFuzzer targets for the device models (needs clang; not part of `test`).
# Run them with tests/fuzz/run.sh; see SECURITY.md.
fuzz:
	./tests/fuzz/build.sh

clean:
	rm -rf $(B)

.PHONY: all windows test test-changed clean tpm-check fuzz bench bench64 sdl-flags
