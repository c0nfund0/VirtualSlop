#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_chain.* src/disk/disk_vhd.* src/disk/disk_vhdx.* src/disk/utf16_path.h
# Differencing VHDs and VHDXs (src/disk/disk_chain.h), on real files, no
# hypervisor (tests/test_disk_snap.c's vx commands), for each format:
#  1. a chain base <- c1 <- c2 (vslop's differencing images on a qemu-img
#     base): each level reads as its model, writes go to the top only,
#     c1 merged into the base, c2 relinked to the base, c2 merged; the
#     base then passes qemu-img compare (and check, VHDX) with the last
#     model;
#  2. crash safety: a merge and a relink stopped before each of their file
#     writes: the child still reads as before, and doing it again
#     finishes it; a write into a new block stopped at each step: the
#     image still opens and the parent is unchanged;
#  3. hostile parent locators refused: outside the VM folder (".."), an
#     absolute path, a drive, a DOS device name, a stream, a link inside
#     the folder, a parent that is not the one recorded, a loop, a chain
#     deeper than 60 (VHD).
# Small sparse images in $TMPDIR (tmpfs if set).
set -e
cd "$(dirname "$0")/.."
B=build/disk-chain-test
mkdir -p $B
command -v qemu-img >/dev/null || { echo "SKIP: disk chains: no qemu-img"; exit 0; }
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -Itests -o $B/t tests/test_disk_snap.c \
    src/disk/disk_vdi.c src/disk/disk_vbox.c src/disk/disk_snap.c src/disk/disk_snap_ops.c src/disk/vdi_diff.c src/disk/disk_resize.c src/disk/disk_vhd.c \
    src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/disk_chain.c \
    src/core/vslop_config.c src/core/log.c src/core/term_filter.c
export ASAN_OPTIONS=detect_leaks=0
T=$(pwd)/$B/t
# one fixed folder in build/ (a killed test's is used again), its full path: the trap runs from any folder
W=$(pwd)/build/disk-chain-work; [ -z "$TMPDIR" ] || W=$(cd "$TMPDIR" && pwd)/disk-chain.$$
rm -rf "$W"; mkdir -p "$W"
trap 'RC=$?; [ $RC != 0 ] || rm -rf "$W"' EXIT
cd "$W"
fail() { echo "FAIL: disk chains: $*"; exit 1; }
q() { "$@" >>log 2>&1 || { tail -n 20 log; fail "$*"; }; }
qn() { if "$@" >>log 2>&1; then tail -n 20 log; fail "should have been refused: $*"; fi; }
crashes=0
for k in vhdx vhd; do
    rm -rf v; mkdir -p v/Snapshots; cd v
    head -c 16M /dev/urandom >m0
    if [ $k = vhd ]; then qemu-img convert -q -f raw -O vpc -o subformat=dynamic,force_size=on m0 base.vhd; F=vpc
    else qemu-img convert -q -f raw -O vhdx m0 base.vhdx; F=vhdx; fi
    b=base.$k; c1=Snapshots/c1.$k; c2=Snapshots/c2.$k
    # 1
    q $T vxdiff $b $c1; q $T vxread $c1 m0
    cp m0 m1; q $T vxwrite $c1 m1 5; q $T vxread $b m0
    q $T vxdiff $c1 $c2; cp m1 m2; q $T vxwrite $c2 m2 7; q $T vxread $c1 m1
    [ "$($T vxpaths $c2 | tr '\n' ' ')" = "$c2 $c1 $b " ] || fail "$k: the chain's files"
    cp -a . ../tpl
    q $T vxmerge $c1 $b; q $T vxread $b m1; q $T vxread $c2 m2
    q $T vxrelink $c2 $b; q $T vxread $c2 m2
    [ "$($T vxpaths $c2 | tr '\n' ' ')" = "$c2 $b " ] || fail "$k: relinked chain"
    q $T vxmerge $c2 $b; q $T vxread $b m2
    qemu-img compare -q -f $F -F raw $b m2 || fail "$k: qemu-img compare of the merged base"
    [ $k = vhdx ] && { qemu-img check -q $b || fail "$k: qemu-img check of the merged base"; }
    cd ..
    # 2: crash points of a merge, a relink, a new block
    for op in merge relink write; do
        rm -rf c; cp -a tpl c
        case $op in
        merge) n=$(cd c && $T -crash 0 vxmerge $c1 $b | sed -n 's/^changes: //p') ;;
        relink) (cd c && $T vxmerge $c1 $b >/dev/null); rm -rf tpl2; cp -a c tpl2
                n=$(cd c && $T -crash 0 vxrelink $c2 $b | sed -n 's/^changes: //p') ;;
        write) n=$(cd c && cp m2 mx && $T -crash 0 vxwrite $c2 mx 9 | sed -n 's/^changes: //p'); n=$((n < 40 ? n : 40)) ;;
        esac
        [ -n "$n" ] && [ "$n" -gt 0 ] || fail "$k $op: no changes counted"
        i=1
        while [ $i -le $n ]; do
            rm -rf c; if [ $op = relink ]; then cp -a tpl2 c; else cp -a tpl c; fi
            cd c
            set +e
            case $op in
            merge) $T -crash $i vxmerge $c1 $b >>../log 2>&1 ;;
            relink) $T -crash $i vxrelink $c2 $b >>../log 2>&1 ;;
            write) cp m2 mx; $T -crash $i vxwrite $c2 mx 9 >>../log 2>&1 ;;
            esac
            rc=$?; set -e
            [ $rc = 99 ] || fail "$k $op: crash $i: exit $rc"
            case $op in
            merge) $T vxread $c1 m1 >>../log 2>&1 || fail "$k merge: crash $i: the child reads wrong"
                   $T vxread $c2 m2 >>../log 2>&1 || fail "$k merge: crash $i: the grandchild reads wrong"
                   $T vxmerge $c1 $b >>../log 2>&1 && $T vxread $b m1 >>../log 2>&1 || fail "$k merge: crash $i: merging again" ;;
            relink) $T vxread $c2 m2 >>../log 2>&1 || fail "$k relink: crash $i: the child reads wrong"
                    $T vxrelink $c2 $b >>../log 2>&1 && $T vxread $c2 m2 >>../log 2>&1 || fail "$k relink: crash $i: relinking again" ;;
            write) $T vxopen $c2 rw >>../log 2>&1 || fail "$k write: crash $i: the image does not open"
                   $T vxread $c1 m1 >>../log 2>&1 || fail "$k write: crash $i: the parent changed" ;;
            esac
            cd ..
            crashes=$((crashes + 1)); i=$((i + 1))
        done
    done
    # 3: hostile locators (the relative one rewritten; the absolute one is none)
    rm -rf h; cp -a tpl h; cd h
    mkdir -p ../outside; cp $b ../outside/$b
    for bad in "../../outside/$b" "../outside/$b" "/etc/passwd" "C:\\x\\$b" "\\\\host\\share\\$b" "CON" "nul.$k" \
               "COM1" "$b:stream" "x/../" "base.$k." "base.$k " "../Snapshots/../../outside/$b" "*.$k"; do
        q $T vxsetloc $c1 "$bad"
        : >log2; $T vxopen $c1 >log2 2>&1 && { cat log2; fail "$k: locator \"$bad\" followed"; }
        grep -q 'refused' log2 || fail "$k: locator \"$bad\": $(cat log2)"
    done
    q $T vxsetloc $c1 "..\\$b"; q $T vxopen $c1; q $T vxread $c1 m1       # backslashes, as Windows writes it
    ln -s ../$b Snapshots/link.$k
    q $T vxsetloc $c1 "link.$k"; qn $T vxopen $c1                          # a link inside the folder
    grep -q 'through a link' log || fail "$k: the link's refusal"
    rm Snapshots/link.$k
    cp $b keep; head -c 16M /dev/urandom >m9
    rm $b
    if [ $k = vhd ]; then qemu-img convert -q -f raw -O vpc -o subformat=dynamic,force_size=on m9 $b; else qemu-img convert -q -f raw -O vhdx m9 $b; fi
    q $T vxsetloc $c1 "../$b"; qn $T vxopen $c1                            # another file of that name
    grep -q 'not the image it was made on' log || fail "$k: wrong parent's refusal"
    mv keep $b
    q $T vxopen $c1
    q $T vxsetloc $c1 "c2.$k" $c2; qn $T vxopen $c2                       # c1 -> c2 -> c1
    grep -q 'loops back' log || fail "$k: the loop's refusal"
    cd ..
done
# a chain deeper than VXC_MAX_DEPTH (VHD: small files)
rm -rf d; mkdir -p d; cd d
head -c 4M /dev/urandom >m0
qemu-img convert -q -f raw -O vpc -o subformat=dynamic,force_size=on m0 l0.vhd
i=1; while [ $i -le 60 ]; do q $T vxdiff l$((i - 1)).vhd l$i.vhd; i=$((i + 1)); done
q $T vxread l58.vhd m0
qn $T vxopen l60.vhd
grep -q 'longer than 60' log || fail "depth refusal"
cd ..
echo "PASS: disk chains: VHD and VHDX differencing images read through their parents, written on top, merged and relinked (qemu-img compares the merged bases), $crashes crash points of merges, relinks and new blocks each recovered, hostile parent locators refused (outside the folder, absolute, drives, UNC, devices, streams, links, a changed parent, a loop, depth over 60)"
