#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Every fuzz target, built with ASan + UBSan by the ordinary C compiler (no
# clang or libFuzzer needed: tests/fuzz/standalone_main.c is the main()),
# runs the inputs that must stay clean (docs/CODING.md 7.3):
#   - every reproducer in tests/fuzz/repro/; its name starts with the target
#     it is for (ide-..., fwcfg-..., xhci-...), and an unknown prefix fails
#   - the target's seed corpus in tests/fuzz/corpus/<target>/, and an empty
#     input, so a target with neither still builds and starts
# Any sanitizer report, die() or crash fails the test.
#
#   tests/test_fuzz_repro.sh               every target
#   tests/test_fuzz_repro.sh ide xhci      just these
#   FUZZ_RACE=1 tests/test_fuzz_repro.sh   also the SEC-005 two-thread
#                                          reproducer (runs 20 s; CI's fuzz job)
# CC=... picks the compiler. Skips (exit 0) when it has no ASan/UBSan.
#
# What the targets sharing tests/fuzz/fuzz_vslop.c exercise, for `make
# test-changed` (tools/test_changed.py; the other targets are read from
# what their own tests/fuzz/fuzz_TARGET.c names and includes):
# fuzz-covers legacy: src/dev/pic_pit.* src/dev/cmos.* src/dev/i8042.* src/dev/uart.* src/dev/dev_vga.* src/dev/dev_pci.* src/dev/dev_pm.* src/dev/dev_ioapic.* src/dev/dev_display.* src/core/kbd_layout.* src/bios/bios_kbd.* src/bios/bios_mouse.*
# fuzz-covers ide: src/dev/dev_ata.* src/dev/dev_pci.*
# fuzz-covers ide2: src/dev/dev_ata.*
# fuzz-covers ahci: src/dev/dev_ahci.* src/dev/dev_ata.*
# fuzz-covers e1000e: src/dev/dev_e1000e.* src/net/*
# fuzz-covers net: src/net/*
# fuzz-covers xhci: src/dev/dev_xhci.* src/dev/usb_hid.*
# fuzz-covers fwcfg: src/dev/dev_fwcfg.* src/dev/dev_acpi.* src/dev/dev_smbios.* src/core/linux_boot.*
# fuzz-covers tpm: src/dev/dev_tpm.*
# fuzz-covers bios: src/bios/* src/disk/disk_vdi.*
# fuzz-covers snapshot: src/core/snap_fmt.*
# fuzz-covers usbip: src/net/usbip.* src/dev/usb_pass.*
# fuzz-covers deflate: src/disk/deflate.* src/disk/vmdk_write.* src/disk/ovf_write.*
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
CC=${CC:-cc}
B=build/fuzz-repro
mkdir -p $B/obj
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | $CC $SAN -x c -o $B/probe - 2>/dev/null; then
    echo "SKIP: fuzz reproducers ($CC has no ASan/UBSan)"; exit 0
fi
CF="-std=gnu11 -O1 -g -fno-omit-frame-pointer -Wno-unused-function -Wno-unused-parameter -Wno-unused-result $SAN -Isrc"

ALL="legacy ide ide2 ahci e1000e net xhci fwcfg tpm bios vdi vhd control gdb virtiofs virtio_gpu pflash snapshot virtio_net agent virtio_input virtio_blk nvme virtio_rng hda config vnc update snaptree usbip usbipd dns dnshosts inet mmio_insn inflate ovf img ova fastview fastaudio vmgs vhdx deflate inetsw dnsctl links virtio_mem xfer"
TARGETS=${*:-$ALL}

# Each reproducer must name a target this script knows.
for f in tests/fuzz/repro/*; do
    [ -f "$f" ] || continue
    t=${f##*/}; t=${t%%-*}
    case " $ALL " in *" $t "*) ;; *) echo "FAIL: $f: no fuzz target '$t' (name reproducers TARGET-...)"; exit 1 ;; esac
done

# The machine's modules, compiled once for every target (no module reads the
# targets' -DFZ_* switches), in parallel; rebuilt when a source or header is newer.
NEWEST_H=$(ls -t src/*/*.h src/*.h tests/*.h tests/fuzz/*.c | head -n 1)
OBJ_LIST=""
for s in $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX tests/fuzz/standalone_main.c; do
    o=$B/obj/$(echo "$s" | tr / _).o
    OBJ_LIST="$OBJ_LIST $o"
    if [ ! -f "$o" ] || [ "$s" -nt "$o" ] || [ "$NEWEST_H" -nt "$o" ]; then echo "$s $o"; fi
done >$B/todo
if [ -s $B/todo ]; then
    echo "fuzz reproducers: compiling $(wc -l <$B/todo) module(s) with ASan+UBSan"
    # shellcheck disable=SC2016
    xargs -P "$(nproc 2>/dev/null || echo 2)" -L 1 sh -c '$0 '"$CF"' -c -o "$2" "$1" || exit 255' "$CC" <$B/todo
fi
obj() { echo "$B/obj/$(echo "$1" | tr / _).o"; }
objs_of() { for s in "$@"; do obj "$s"; done; }
objs_except() { for s in $MACHINE_SRCS; do case " $* " in *" $s "*) ;; *) obj "$s" ;; esac; done; }

M="$(objs_of $MACHINE_SRCS $HOST_FS_POSIX)"
MC="$M $(objs_of $CTL_SRCS)"
MAIN=$(obj tests/fuzz/standalone_main.c)
LIBTPMS_DIR=${LIBTPMS_DIR:-build/third_party/libtpms}
: >$B/empty
RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"   # clang 14 ASan start-up crashes (AGENTS.md)
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:allocator_may_return_null=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
NREPRO=0; NIN=0; DONE=""
for t in $TARGETS; do
    BIN=$B/fuzz_$t
    case $t in
    vdi) $CC $CF -o $BIN tests/fuzz/fuzz_vdi.c $MAIN ;;
    control|gdb|virtio_gpu|snapshot|virtio_net|agent|virtio_input|virtio_blk|nvme|virtio_rng|virtio_mem|hda|vnc|usbip)
        $CC $CF -o $BIN tests/fuzz/fuzz_$t.c $MC $MAIN ;;
    virtiofs) $CC $CF -o $BIN tests/fuzz/fuzz_virtiofs.c $(objs_except src/dev/dev_virtiofs.c) $(objs_of $CTL_SRCS $HOST_FS_POSIX) $MAIN ;;
    pflash) $CC $CF -o $BIN tests/fuzz/fuzz_pflash.c "$(obj src/dev/dev_pflash.c)" $MAIN ;;
    config) $CC $CF -o $BIN tests/fuzz/fuzz_config.c "$(obj src/core/vslop_config.c)" $MAIN ;;
    update) $CC $CF -o $BIN tests/fuzz/fuzz_update.c $MAIN ;;
    dns) $CC $CF -o $BIN tests/fuzz/fuzz_dns.c src/net/net_dns.c $MAIN ;;
    dnshosts) $CC $CF -o $BIN tests/fuzz/fuzz_dnshosts.c src/net/net_dnshosts.c $MAIN ;;
    mmio_insn) $CC $CF -o $BIN tests/fuzz/fuzz_mmio_insn.c "$(obj src/core/mmio_insn.c)" $MAIN ;;
    inet) $CC $CF -o $BIN tests/fuzz/fuzz_inet.c src/net/net_inet_proto.c src/net/net_seal.c $MAIN ;;
    inetsw) $CC $CF -o $BIN tests/fuzz/fuzz_inetsw.c src/net/net_inet_proto.c src/net/net_seal.c $MAIN ;;
    dnsctl) $CC $CF -o $BIN tests/fuzz/fuzz_dnsctl.c src/net/net_dns.c src/net/net_dnshosts.c $MAIN ;;
    xfer) $CC $CF -o $BIN tests/fuzz/fuzz_xfer.c "$(obj src/ctl/agent_proto.c)" $MAIN ;;
    links) $CC $CF -o $BIN tests/fuzz/fuzz_links.c $MAIN ;;
    usbipd) $CC $CF -o $BIN tests/fuzz/fuzz_usbipd.c "$(obj src/core/vslop_config.c)" $MAIN ;;
    inflate) $CC $CF -o $BIN tests/fuzz/fuzz_inflate.c "$(obj src/disk/inflate.c)" $MAIN ;;
    fastview) $CC $CF -o $BIN tests/fuzz/fuzz_fastview.c "$(obj src/core/fastview.c)" $MAIN ;;
    fastaudio) $CC $CF -o $BIN tests/fuzz/fuzz_fastaudio.c "$(obj src/core/fastaudio.c)" $MAIN ;;
    ovf) $CC $CF -o $BIN tests/fuzz/fuzz_ovf.c "$(obj src/disk/ovf.c)" "$(obj src/disk/xml_lite.c)" $MAIN ;;
    img) $CC $CF -o $BIN tests/fuzz/fuzz_img.c "$(obj src/disk/img_read.c)" "$(obj src/disk/inflate.c)" $MAIN ;;
    vhd) $CC $CF -o $BIN tests/fuzz/fuzz_vhd.c "$(obj src/disk/disk_vhd.c)" "$(obj src/disk/vhd_write.c)" $MAIN ;;
    deflate) $CC $CF -o $BIN tests/fuzz/fuzz_deflate.c $(objs_of src/disk/deflate.c src/disk/inflate.c src/disk/vmdk_write.c src/disk/img_read.c \
                                                           src/disk/ovf_write.c src/disk/ovf.c src/disk/xml_lite.c src/core/vslop_config.c) $MAIN ;;
    ova) $CC $CF -o $BIN tests/fuzz/fuzz_ova.c $(objs_of src/disk/ova.c src/disk/ovf.c src/disk/xml_lite.c src/disk/img_read.c src/disk/inflate.c \
                                                   src/disk/disk_snap.c src/core/vslop_config.c src/core/log.c) $MAIN ;;
    vhdx) $CC $CF -o $BIN tests/fuzz/fuzz_vhdx.c "$(obj src/disk/disk_vhdx.c)" $MAIN ;;
    vmgs) $CC $CF -o $BIN tests/fuzz/fuzz_vmgs.c $(objs_of src/disk/vmgs.c src/core/uefi_vars.c src/disk/inflate.c) $MAIN ;;
    snaptree) $CC $CF -o $BIN tests/fuzz/fuzz_snaptree.c "$(obj src/disk/disk_snap.c)" "$(obj src/core/vslop_config.c)" "$(obj src/core/log.c)" $MAIN ;;
    ide2) $CC $CF -DFZ_IDE -DFZ_AVOID_KNOWN -o $BIN tests/fuzz/fuzz_vslop.c $M $MAIN ;;
    tpm)
        if [ -f "$LIBTPMS_DIR/lib/libtpms.a" ] && [ -f /usr/include/openssl/evp.h ]; then
            # dev_tpm.c again, with libtpms (the shared object has the stub)
            $CC $CF -DFZ_TPM -DVSLOP_TPM -I"$LIBTPMS_DIR/include" -o $BIN tests/fuzz/fuzz_vslop.c src/dev/dev_tpm.c \
                $(objs_except src/dev/dev_tpm.c) "$(obj $HOST_FS_POSIX)" $MAIN "$LIBTPMS_DIR/lib/libtpms.a" -lcrypto
        else   # without libtpms -tpm stops vslop at start, by design
            echo "fuzz_tpm: skipped, no libtpms in $LIBTPMS_DIR (tools/fetch_libtpms.sh)"; continue
        fi ;;
    legacy|ide|ahci|e1000e|net|xhci|fwcfg|bios)
        U=$(echo "$t" | tr a-z A-Z)
        $CC $CF -DFZ_$U -o $BIN tests/fuzz/fuzz_vslop.c $M $MAIN ;;
    *) echo "FAIL: unknown fuzz target '$t' (known: $ALL)"; exit 1 ;;
    esac
    set -- $B/empty
    for f in tests/fuzz/repro/"$t"-*; do [ -f "$f" ] && { set -- "$@" "$f"; NREPRO=$((NREPRO + 1)); }; done
    for f in tests/fuzz/corpus/"$t"/*; do [ -f "$f" ] && set -- "$@" "$f"; done
    NIN=$((NIN + $#))
    if ! $RUN $BIN "$@" >$B/$t.log 2>&1; then
        tail -n 40 $B/$t.log
        echo "FAIL: fuzz target $t on a saved input (log: $B/$t.log; the last 'running' line names it)"
        exit 1
    fi
    DONE="$DONE $t"
done
if [ "${FUZZ_RACE:-0}" = 1 ]; then
    $CC -std=gnu11 -O1 -g -fsanitize=address -Wno-unused-function -pthread -Isrc \
        -o $B/race_ahci tests/fuzz/race_ahci.c $MACHINE_SRCS $HOST_FS_POSIX
    $RUN $B/race_ahci >$B/race_ahci.log 2>&1 || { tail -n 40 $B/race_ahci.log; echo "FAIL: SEC-005 race reproducer"; exit 1; }
    DONE="$DONE race_ahci"
fi
echo "PASS: fuzz reproducers: $NREPRO reproducer(s), $NIN input(s) in all, clean on:$DONE"
