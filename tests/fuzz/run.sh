#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Run one fuzz target (or all, one after the other) for a while.
#
#   tests/fuzz/run.sh ahci 600       fuzz the AHCI target for 10 minutes
#   tests/fuzz/run.sh all 300        every target, 5 minutes each
#   FORK=4 tests/fuzz/run.sh xhci    libFuzzer fork mode, 4 workers
#
# A known bug must not end the run: libFuzzer is restarted (with the corpus
# it has built) after each crash until the time is up, or with FORK=N it
# runs in fork mode, which carries on by itself (in some setups the fork
# mode parent crashed at start for some targets; the restart loop is the
# default for that reason).
# Build first with tests/fuzz/build.sh. The working corpus is
# build/fuzz/<target>/corpus (seeded from tests/fuzz/corpus/<target>);
# crashes, timeouts and out-of-memory inputs go to build/fuzz/<target>/,
# the log to build/fuzz/<target>/log. Reproduce one with
#   build/fuzz/fuzz_<target> build/fuzz/<target>/crash-...
set -e
cd "$(dirname "$0")/../.."
T=${1:-all}
SECS=${2:-600}
FORK=${FORK:-0}
# LeakSanitizer is off: the harness keeps machine state on purpose, and LSan
# cannot run under some sandboxes (ptrace).
export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:allocator_may_return_null=1}
mkdir -p build/fuzz/tmp; export TMPDIR="$PWD/build/fuzz/tmp"   # fork mode's temporary corpora
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=0}
if [ "$T" = all ]; then
    set -- legacy ide ahci e1000e net xhci fwcfg tpm bios vdi vhd control gdb virtiofs virtio_gpu pflash virtio_net virtio_input virtio_blk hda config vnc update snaptree usbip inflate ovf img ova fastview fastaudio vmgs vhdx cpuhp deflate inetsw dnsctl links xfer
else
    set -- "$T"
fi
for t in "$@"; do
    B=build/fuzz/fuzz_$t
    if [ ! -x "$B" ]; then echo "$B: not built (tests/fuzz/build.sh $t)"; continue; fi
    D=build/fuzz/$t
    mkdir -p "$D/corpus"
    MAXLEN=8192
    [ "$t" = vdi ] && MAXLEN=200000
    echo "fuzzing $t for $SECS s, log in $D/log"
    OPTS="-artifact_prefix=$D/ -timeout=10 -rss_limit_mb=2048 -max_len=$MAXLEN -detect_leaks=0 -print_final_stats=1"
    : >"$D/log"
    if [ "$FORK" -gt 0 ]; then
        "$B" "$D/corpus" tests/fuzz/corpus/${t%2} $OPTS -max_total_time="$SECS" \
            -fork="$FORK" -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1 >>"$D/log" 2>&1 || true
    else
        END=$(( $(date +%s) + SECS )); RUNS=0
        while [ "$(date +%s)" -lt "$END" ] && [ $RUNS -lt 500 ]; do
            "$B" "$D/corpus" tests/fuzz/corpus/${t%2} $OPTS -max_total_time=$(( END - $(date +%s) )) >>"$D/log" 2>&1 || true
            RUNS=$((RUNS + 1))
        done
        echo "run.sh: $RUNS libFuzzer run(s)" >>"$D/log"
    fi
    tail -n 12 "$D/log" | grep -E "stat::|DONE|Done|SUMMARY|ERROR" || true
    ls "$D" | grep -E "^(crash|timeout|oom|leak|slow-unit)-" || echo "$t: no crashes"
done
