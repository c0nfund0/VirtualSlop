# Everything built from source lands in build/ (gitignored). That directory is
# also what to copy to a Windows machine: vmmin.exe plus the two boot images.
#
#   make            Linux build, Windows cross-build (if MinGW-w64 is installed),
#                   benchmark image, and a copy of bootdemo.img
#   make test       the checks that need no hypervisor, plus the KVM boot test
#                   when /dev/kvm exists
#   make clean
B      := build
CFLAGS := -O2 -Wall -Wextra
MINGW  := x86_64-w64-mingw32-gcc
# MinGW-w64 ships the WHP header in lowercase; vmmin.c includes it the way the
# Windows SDK spells it, so give the cross-compiler a correctly-cased alias.
WHPHDR := /usr/x86_64-w64-mingw32/include/winhvplatform.h
M16    := -m16 -march=i386 -Os -ffreestanding -fno-pic -fno-stack-protector \
          -fno-asynchronous-unwind-tables -fno-builtin -Wall -Wextra

all: $(B)/vmmin_kvm $(B)/vslbench.img $(B)/bootdemo.img windows

$(B):
	mkdir -p $(B)

$(B)/vmmin_kvm: vmmin_kvm.c vmmin_core.h | $(B)
	$(CC) $(CFLAGS) -o $@ vmmin_kvm.c

windows: | $(B)
	@if command -v $(MINGW) >/dev/null && [ -e $(WHPHDR) ]; then $(MAKE) --no-print-directory $(B)/vmmin.exe; \
	 else echo "MinGW-w64 not found: skipping $(B)/vmmin.exe"; fi

$(B)/vmmin.exe: vmmin.c vmmin_core.h | $(B)
	mkdir -p $(B)/whp-shim
	ln -sf $(WHPHDR) $(B)/whp-shim/WinHvPlatform.h
	$(MINGW) $(CFLAGS) -I$(B)/whp-shim -o $@ vmmin.c -lwinhvplatform -luser32 -lgdi32 -lwinmm

$(B)/vslbench.img: bench/boot.S bench/bench.c bench/bench.ld | $(B)
	$(CC) $(M16) -c bench/bench.c -o $(B)/bench.o
	$(CC) -m16 -c bench/boot.S -o $(B)/bench_boot.o
	ld -m elf_i386 -T bench/bench.ld -o $@ $(B)/bench_boot.o $(B)/bench.o
	truncate -s 1474560 $@

$(B)/bootdemo.img: bootdemo.img | $(B)
	cp bootdemo.img $@

test: all
	python3 vmmin_emu.py bootdemo.img
	python3 test_pic_pit.py
	python3 test_cmos.py
	python3 test_i8042.py
	python3 test_uart.py
	./tests/test_bios_fast.sh
	@if [ -e /dev/kvm ]; then $(B)/vmmin_kvm -fda bootdemo.img -keys 'ABC\e' -expect 'vmmin test OK'; \
	 else echo "no /dev/kvm: skipping the vmmin_kvm boot test"; fi

clean:
	rm -rf $(B)

.PHONY: all windows test clean
