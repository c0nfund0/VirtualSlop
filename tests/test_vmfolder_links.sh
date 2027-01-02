#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/vslop_config.* src/host/host_posix.c src/host/host_win.c src/host/host_audio.c src/net/net_dnsctl.* src/net/net_dnslog.* src/net/net_pcap.*
# SEC-015: the files a vm.cfg names stay in the VM's folder when a folder
# in it is a link: tests/test_vmfolder_links.c with ASan and UBSan, then
# the Windows side under Wine (LINKS_WINE=0 leaves it out), whose links are
# made here: Wine follows Linux's. Real junctions: run
# build/vmfolder-links-test/test_vmfolder_links.exe DIR on Windows, DIR an
# empty folder. Last, the real vslop refuses such a VM.
set -e
cd "$(dirname "$0")/.."
TIDY="build/vmfolder-links-test"; . tests/tidy.sh
. tests/srcs.sh
B=build/vmfolder-links-test
rm -rf $B; mkdir -p $B/files
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -Isrc"
cc $CF $SAN -pthread -o $B/t tests/test_vmfolder_links.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX src/host/host_audio.c -lm
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/t $B/files >$B/log 2>&1 || { grep -v '^vslop:' $B/log; echo "FAIL: links in a VM's folder"; exit 1; }
msg="$(tail -n 1 $B/log)"

if [ "${LINKS_WINE:-}" != 0 ] && command -v x86_64-w64-mingw32-gcc >/dev/null && command -v wine >/dev/null && command -v winepath >/dev/null; then
    W=$B/wine
    mkdir -p $W/vm/in $W/vm-other $W/out
    echo x >$W/out/hosts
    ln -s ../out $W/vm/lead; ln -s ../vm-other $W/vm/side; ln -s in $W/vm/leadin; ln -s ../out/hosts $W/vm/flink; ln -s vm $W/vmlink
    x86_64-w64-mingw32-windres src/vslop.rc -O coff -o $B/res.o   # the manifest: paths are UTF-8
    x86_64-w64-mingw32-gcc $CF -static -o $B/test_vmfolder_links.exe tests/test_vmfolder_links.c $MACHINE_SRCS $CTL_SRCS $HOST_WIN \
        src/host/host_audio.c $B/res.o -lws2_32 -liphlpapi -lbcrypt -ladvapi32 -lwinmm -lole32 -lm
    WINEDEBUG=-all timeout 120 wine $B/test_vmfolder_links.exe "$(WINEDEBUG=-all winepath -w "$PWD/$W" 2>/dev/null)" >$B/wlog 2>&1 ||
        { grep -v '^vslop:' $B/wlog; echo "FAIL: links in a VM's folder, Windows side (Wine)"; exit 1; }
    msg="$msg; under Wine: $(tr -d '\r' <$B/wlog | tail -n 1)"
fi

# the real program, before any guest runs (it needs /dev/kvm to get there)
if [ -x build/vslop ] && [ -w /dev/kvm ]; then
    mkdir -p $B/real/vm $B/real/out
    printf keep >$B/real/out/victim
    ln -s ../out $B/real/vm/lead
    printf 'm = 16\nnet = user,capture=lead/victim\n' >$B/real/vm/vm.cfg
    out="$(timeout 20 build/vslop -config $B/real/vm/vm.cfg -fda tests/bootdemo.img -display none -timeout 1 </dev/null 2>&1 || true)"
    echo "$out" | grep -q "leads out of it" && [ "$(cat $B/real/out/victim)" = keep ] ||
        { echo "$out" | tail -5; echo "FAIL: vslop followed a link out of the VM's folder"; exit 1; }
    msg="$msg; build/vslop refuses it"
fi
echo "PASS: links in a VM's folder: $msg"
