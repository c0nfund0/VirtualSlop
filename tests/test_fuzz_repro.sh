#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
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

ALL="legacy ide ide2 ahci e1000e net xhci fwcfg tpm bios vdi control gdb virtiofs virtio_gpu pflash snapshot virtio_net agent virtio_input"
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
    control|gdb|virtio_gpu|snapshot|virtio_net|agent|virtio_input)
        $CC $CF -o $BIN tests/fuzz/fuzz_$t.c $MC $MAIN ;;
    virtiofs) $CC $CF -o $BIN tests/fuzz/fuzz_virtiofs.c $(objs_except src/dev/dev_virtiofs.c) $(objs_of $CTL_SRCS $HOST_FS_POSIX) $MAIN ;;
    pflash) $CC $CF -o $BIN tests/fuzz/fuzz_pflash.c "$(obj src/dev/dev_pflash.c)" $MAIN ;;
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
