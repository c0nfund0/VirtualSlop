#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/rust/* src/dev/dev_pflash.* src/dev/dev_fw.*
# The Rust pilot (docs/RUST_PILOT.md): src/rust/pflash.rs, the Rust version
# of the -bios-vars flash chip (src/dev/dev_pflash.c), must pass everything
# the C one passes, and behave the same:
#   1. its own unit tests (rustc --test, no cargo)
#   2. tests/test_rust_pflash.c: C and Rust side by side on the fuzz
#      corpus, the reproducers and 2000 seeded random runs, compared after
#      every operation (registers, return values, every byte)
#   3. tests/test_fw_vars.c (the -bios-vars unit test) linked with the Rust
#      library instead of dev_pflash.c
#   4. tests/fuzz/fuzz_pflash.c on its corpus and reproducers, with Rust
#   5. with MinGW and the x86_64-pc-windows-gnu Rust target: 2 built for
#      Windows and run under Wine (skipped when either is missing)
# C code with ASan+UBSan when available (the Rust library is not
# instrumented; it checks its own bounds). Skips (exit 0) without rustc.
set -e
cd "$(dirname "$0")/.."
RUSTC=${RUSTC:-$(command -v rustc || { [ -x "$HOME/.cargo/bin/rustc" ] && echo "$HOME/.cargo/bin/rustc"; } || true)}
if [ -z "$RUSTC" ]; then echo "SKIP: Rust pilot (no rustc; see docs/RUST_PILOT.md)"; exit 0; fi
B=build/rust-test
mkdir -p $B
make -s RUST=1 RUSTC="$RUSTC" build/rust/linux/libvslop_rust.a
LIB=build/rust/linux/libvslop_rust.a
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc"
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
export ASAN_OPTIONS=detect_leaks=0
RENAME="-Dpflash_init=c_pflash_init -Dpflash_reset=c_pflash_reset -Dpflash_read=c_pflash_read -Dpflash_write=c_pflash_write -Dpflash_take_dirty=c_pflash_take_dirty"
INPUTS="$(ls tests/fuzz/corpus/pflash/* tests/fuzz/repro/pflash-* 2>/dev/null || true)"

# 1. the Rust unit tests
MAKEFLAGS= "$RUSTC" --edition 2021 --test -C overflow-checks=on -o $B/rust_unit src/rust/lib.rs
$B/rust_unit -q >$B/unit.log 2>&1 || { cat $B/unit.log; echo "FAIL: Rust pilot: rustc --test"; exit 1; }

# 2. C and Rust side by side
cc $CF $RENAME -c -o $B/c_pflash.o src/dev/dev_pflash.c
cc $CF -o $B/test_rust_pflash tests/test_rust_pflash.c $B/c_pflash.o $LIB
# shellcheck disable=SC2086
$RUN $B/test_rust_pflash $INPUTS >$B/diff.log 2>&1 || { cat $B/diff.log; echo "FAIL: Rust pilot: C and Rust flash differ"; exit 1; }

# 3. the -bios-vars unit test on the Rust chip
cc $CF -o $B/test_fw_vars tests/test_fw_vars.c src/dev/dev_fw.c src/core/snap_fmt.c $LIB
$RUN $B/test_fw_vars >$B/fw_vars.log 2>&1 || { cat $B/fw_vars.log; echo "FAIL: Rust pilot: tests/test_fw_vars.c on the Rust flash"; exit 1; }

# 4. the fuzz target's saved inputs on the Rust chip
cc $CF -o $B/fuzz_pflash tests/fuzz/fuzz_pflash.c tests/fuzz/standalone_main.c $LIB
: >$B/empty
# shellcheck disable=SC2086
$RUN $B/fuzz_pflash $B/empty $INPUTS >$B/fuzz.log 2>&1 || { tail -n 20 $B/fuzz.log; echo "FAIL: Rust pilot: fuzz_pflash inputs on the Rust flash"; exit 1; }

# 5. the same comparison built for Windows, under Wine
WIN="skipped"
if command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null &&
   "$RUSTC" --print sysroot >/dev/null 2>&1 && [ -d "$("$RUSTC" --print sysroot)/lib/rustlib/x86_64-pc-windows-gnu" ]; then
    make -s RUST=1 RUSTC="$RUSTC" build/rust/win/libvslop_rust.a
    WCF="-std=gnu11 -O1 -Wall -Wextra -Werror -Isrc"
    x86_64-w64-mingw32-gcc $WCF $RENAME -c -o $B/c_pflash_w.o src/dev/dev_pflash.c
    x86_64-w64-mingw32-gcc $WCF -o $B/test_rust_pflash.exe tests/test_rust_pflash.c $B/c_pflash_w.o build/rust/win/libvslop_rust.a 2>$B/win_link.log \
        || { cat $B/win_link.log; echo "FAIL: Rust pilot: MinGW link"; exit 1; }
    # shellcheck disable=SC2086
    WINEDEBUG=-all wine $B/test_rust_pflash.exe -n 300 $INPUTS >$B/wine.log 2>&1 || { cat $B/wine.log; echo "FAIL: Rust pilot: C and Rust differ on Windows (Wine)"; exit 1; }
    WIN="Wine: $(tail -n 1 $B/wine.log | tr -d '\r')"
fi
echo "PASS: Rust pilot (pflash): $(tail -n 1 $B/diff.log); test_fw_vars: $(tail -n 1 $B/fw_vars.log); fuzz inputs clean; $WIN"
