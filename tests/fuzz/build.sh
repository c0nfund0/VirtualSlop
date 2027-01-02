#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the libFuzzer targets for vslop's device models into build/fuzz/.
#
#   tests/fuzz/build.sh            every target
#   tests/fuzz/build.sh ahci xhci  just these
#
# Needs clang with libFuzzer (-fsanitize=fuzzer). CLANG=... picks the
# compiler; without one on PATH, a clang unpacked by
#   apt-get download clang-14 libclang-common-14-dev && dpkg -x ... build/toolchain/root
# is used (libllvm14 and libclang-cpp14 must be installed). The TPM target
# links libtpms + OpenSSL when LIBTPMS_DIR (default build/third_party/libtpms)
# has them, else it is built against the "no TPM" stub.
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-build/fuzz}     # OUT=... EXTRA_CFLAGS=... for variants
mkdir -p "$OUT"
if [ -z "$CLANG" ]; then
    if command -v clang >/dev/null 2>&1; then CLANG=clang
    elif [ -x build/toolchain/root/usr/lib/llvm-14/bin/clang ]; then CLANG=build/toolchain/root/usr/lib/llvm-14/bin/clang
    else echo "no clang: set CLANG=, see the comment at the top of $0" >&2; exit 1; fi
fi
# UBSan reports and goes on (run.sh collects them); ASan and SEGVs stop the input
SAN="-fsanitize=fuzzer,address,undefined -fsanitize-recover=undefined -fno-sanitize=function"
CF="-g -O1 -std=gnu11 -fno-omit-frame-pointer -Wno-unused-function -Wno-unused-parameter $SAN $EXTRA_CFLAGS"
LIBTPMS_DIR=${LIBTPMS_DIR:-build/third_party/libtpms}

. tests/srcs.sh
M="$MACHINE_SRCS $HOST_FS_POSIX"            # the machine on fuzz_vslop.c's stub platform
MC="$MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX" # ... and the control port (tests/control_stub.h)
CF="$CF -Isrc"
# the appliance readers fuzz_ova.c links (its own stub platform: one in-memory file)
OVA_SRCS="src/disk/ova.c src/disk/ovf.c src/disk/xml_lite.c src/disk/img_read.c src/disk/inflate.c src/disk/disk_snap.c src/core/vslop_config.c src/core/log.c"
ALL="legacy ide ide2 ahci e1000e net xhci fwcfg tpm bios vdi vhd race_ahci control gdb virtiofs virtio_gpu pflash snapshot virtio_net agent virtio_input virtio_blk nvme virtio_rng hda config vnc update snaptree usbip usbipd dns dnshosts inet mmio_insn inflate ovf img ova fastview fastaudio vmgs vhdx cpuhp deflate inetsw dnsctl links virtio_mem xfer"
TARGETS=${*:-$ALL}
for t in $TARGETS; do
    case $t in
    vdi) $CLANG $CF -o "$OUT/fuzz_vdi" tests/fuzz/fuzz_vdi.c ;;
    control) $CLANG $CF -o "$OUT/fuzz_control" tests/fuzz/fuzz_control.c $MC ;;
    gdb) $CLANG $CF -o "$OUT/fuzz_gdb" tests/fuzz/fuzz_gdb.c $MC ;;
    virtiofs) $CLANG $CF -o "$OUT/fuzz_virtiofs" tests/fuzz/fuzz_virtiofs.c $(srcs_except src/dev/dev_virtiofs.c) $CTL_SRCS $HOST_FS_POSIX ;;
    virtio_gpu) $CLANG $CF -o "$OUT/fuzz_virtio_gpu" tests/fuzz/fuzz_virtio_gpu.c $MC ;;
    pflash) $CLANG $CF -o "$OUT/fuzz_pflash" tests/fuzz/fuzz_pflash.c src/dev/dev_pflash.c ;;
    config) $CLANG $CF -o "$OUT/fuzz_config" tests/fuzz/fuzz_config.c src/core/vslop_config.c ;;
    update) $CLANG $CF -o "$OUT/fuzz_update" tests/fuzz/fuzz_update.c ;;
    dns) $CLANG $CF -o "$OUT/fuzz_dns" tests/fuzz/fuzz_dns.c src/net/net_dns.c ;;
    dnshosts) $CLANG $CF -o "$OUT/fuzz_dnshosts" tests/fuzz/fuzz_dnshosts.c src/net/net_dnshosts.c ;;
    mmio_insn) $CLANG $CF -o "$OUT/fuzz_mmio_insn" tests/fuzz/fuzz_mmio_insn.c src/core/mmio_insn.c ;;
    inet) $CLANG $CF -o "$OUT/fuzz_inet" tests/fuzz/fuzz_inet.c src/net/net_inet_proto.c src/net/net_seal.c ;;
    inetsw) $CLANG $CF -o "$OUT/fuzz_inetsw" tests/fuzz/fuzz_inetsw.c src/net/net_inet_proto.c src/net/net_seal.c ;;
    dnsctl) $CLANG $CF -o "$OUT/fuzz_dnsctl" tests/fuzz/fuzz_dnsctl.c src/net/net_dns.c src/net/net_dnshosts.c ;;
    links) $CLANG $CF -o "$OUT/fuzz_links" tests/fuzz/fuzz_links.c ;;
    usbipd) $CLANG $CF -o "$OUT/fuzz_usbipd" tests/fuzz/fuzz_usbipd.c src/core/vslop_config.c ;;
    inflate) $CLANG $CF -o "$OUT/fuzz_inflate" tests/fuzz/fuzz_inflate.c src/disk/inflate.c ;;
    fastview) $CLANG $CF -o "$OUT/fuzz_fastview" tests/fuzz/fuzz_fastview.c src/core/fastview.c ;;
    fastaudio) $CLANG $CF -o "$OUT/fuzz_fastaudio" tests/fuzz/fuzz_fastaudio.c src/core/fastaudio.c ;;
    ovf) $CLANG $CF -o "$OUT/fuzz_ovf" tests/fuzz/fuzz_ovf.c src/disk/ovf.c src/disk/xml_lite.c ;;
    img) $CLANG $CF -o "$OUT/fuzz_img" tests/fuzz/fuzz_img.c src/disk/img_read.c src/disk/inflate.c ;;
    vhd) $CLANG $CF -o "$OUT/fuzz_vhd" tests/fuzz/fuzz_vhd.c src/disk/disk_vhd.c src/disk/vhd_write.c ;;
    ova) $CLANG $CF -o "$OUT/fuzz_ova" tests/fuzz/fuzz_ova.c $OVA_SRCS ;;
    vhdx) $CLANG $CF -o "$OUT/fuzz_vhdx" tests/fuzz/fuzz_vhdx.c src/disk/disk_vhdx.c ;;
    vmgs) $CLANG $CF -o "$OUT/fuzz_vmgs" tests/fuzz/fuzz_vmgs.c src/disk/vmgs.c src/core/uefi_vars.c src/disk/inflate.c ;;
    deflate) $CLANG $CF -o "$OUT/fuzz_deflate" tests/fuzz/fuzz_deflate.c src/disk/deflate.c src/disk/inflate.c src/disk/vmdk_write.c \
                 src/disk/img_read.c src/disk/ovf_write.c src/disk/ovf.c src/disk/xml_lite.c src/core/vslop_config.c ;;
    snaptree) $CLANG $CF -o "$OUT/fuzz_snaptree" tests/fuzz/fuzz_snaptree.c src/disk/disk_snap.c src/core/vslop_config.c src/core/log.c ;;
    snapshot) $CLANG $CF -o "$OUT/fuzz_snapshot" tests/fuzz/fuzz_snapshot.c $MC ;;
    virtio_net) $CLANG $CF -o "$OUT/fuzz_virtio_net" tests/fuzz/fuzz_virtio_net.c $MC ;;
    xfer) $CLANG $CF -o "$OUT/fuzz_xfer" tests/fuzz/fuzz_xfer.c src/ctl/agent_proto.c ;;
    agent) $CLANG $CF -o "$OUT/fuzz_agent" tests/fuzz/fuzz_agent.c $MC ;;
    virtio_input) $CLANG $CF -o "$OUT/fuzz_virtio_input" tests/fuzz/fuzz_virtio_input.c $MC ;;
    cpuhp) $CLANG $CF -o "$OUT/fuzz_cpuhp" tests/fuzz/fuzz_cpuhp.c $MC ;;
    virtio_rng) $CLANG $CF -o "$OUT/fuzz_virtio_rng" tests/fuzz/fuzz_virtio_rng.c $MC ;;
    virtio_mem) $CLANG $CF -o "$OUT/fuzz_virtio_mem" tests/fuzz/fuzz_virtio_mem.c $MC ;;
    virtio_blk) $CLANG $CF -o "$OUT/fuzz_virtio_blk" tests/fuzz/fuzz_virtio_blk.c $MC ;;
    nvme) $CLANG $CF -o "$OUT/fuzz_nvme" tests/fuzz/fuzz_nvme.c $MC ;;
    hda) $CLANG $CF -o "$OUT/fuzz_hda" tests/fuzz/fuzz_hda.c $MC ;;
    vnc) $CLANG $CF -o "$OUT/fuzz_vnc" tests/fuzz/fuzz_vnc.c $MC ;;
    usbip) $CLANG $CF -o "$OUT/fuzz_usbip" tests/fuzz/fuzz_usbip.c $MC ;;
    race_ahci)   # SEC-005: two threads, no libFuzzer
        $CLANG -g -O1 -std=gnu11 -fsanitize=address -Wno-unused-function -pthread $EXTRA_CFLAGS \
            -Isrc -o "$OUT/race_ahci" tests/fuzz/race_ahci.c $M ;;
    ide2)   # IDE with the master always selected, past SEC-003 (SECURITY.md)
        $CLANG $CF -DFZ_IDE -DFZ_AVOID_KNOWN -o "$OUT/fuzz_ide2" tests/fuzz/fuzz_vslop.c $M ;;
    tpm)
        if [ -f "$LIBTPMS_DIR/lib/libtpms.a" ] && [ -f /usr/include/openssl/evp.h ]; then
            $CLANG $CF -DFZ_TPM -DVSLOP_TPM -I"$LIBTPMS_DIR/include" -o "$OUT/fuzz_tpm" tests/fuzz/fuzz_vslop.c $M \
                "$LIBTPMS_DIR/lib/libtpms.a" -lcrypto
            echo "fuzz_tpm: with libtpms"
        else
            echo "fuzz_tpm: no libtpms in $LIBTPMS_DIR, skipped (see tools/fetch_libtpms.sh)"
        fi ;;
    *)
        U=$(echo "$t" | tr a-z A-Z)
        $CLANG $CF -DFZ_$U -o "$OUT/fuzz_$t" tests/fuzz/fuzz_vslop.c $M ;;
    esac
    case $t in race_*) echo "built $OUT/$t" ;; *) echo "built $OUT/fuzz_$t" ;; esac
done
