#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# fetch-dxgkrnl.sh OUTDIR - Microsoft's dxgkrnl driver (WSL2-Linux-Kernel,
# branch linux-msft-wsl-6.6.y at the pinned commit, drivers/hv/dxgkrnl and
# include/uapi/misc/d3dkmthk.h, GPL-2.0) as a DKMS source folder
# OUTDIR/dxgkrnl-6.6.123.2 (docs/GPUP_PLAN.md 6.2): each file checked
# against its pinned SHA-256, then dxgkrnl/{Makefile,dxg_compat.h,dkms.conf}
# from this folder added, and dxgsyncfile.c changed for kernels whose
# dma_fence API differs (#ifdefs, see Makefile). Nothing is run; the
# sources stay out of git (GPL-2.0-only).
set -eu
out=${1:?usage: fetch-dxgkrnl.sh OUTDIR}
here=$(cd "$(dirname "$0")" && pwd)
commit=a07f9ea8a99139913acbcc1c160b132cb2a49c81
url=https://raw.githubusercontent.com/microsoft/WSL2-Linux-Kernel/$commit
dst=$out/dxgkrnl-6.6.123.2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/sums" <<'SUMS'
5be3cfa37acde15d05c6b309d94e5db2c5efafcdb0645558a00a5b9de01ea195  drivers/hv/dxgkrnl/dxgadapter.c
b7328dd85b9192c688b7261209e0d56321e9b53e889a81b784822997ac95da7b  drivers/hv/dxgkrnl/dxgkrnl.h
4b78d821cf8859300bcdc5cb2b8bdba3fab770cfdf98b04c0aef536c5c83127b  drivers/hv/dxgkrnl/dxgmodule.c
78400afb458ee96f3d1b2188486918407e56e137faf85900f9e2376df41fb1c1  drivers/hv/dxgkrnl/dxgprocess.c
7d246aff4ba26469c2ab058f4708aa453890efd2a68696ff7c77a2fc730fd2f3  drivers/hv/dxgkrnl/dxgsyncfile.c
e5b4e4e50db66fae851fe6749af11c8143f9986461688c6f46480685cbc37330  drivers/hv/dxgkrnl/dxgsyncfile.h
6365e8473d51b877f350217b56ed747cb2092b66aac64804ec8e0473b8911fb4  drivers/hv/dxgkrnl/dxgvmbus.c
5fbcc4cab428c9cf27071fe6dea1d4ab11402a5e5f42045ff4a58f4a50d53361  drivers/hv/dxgkrnl/dxgvmbus.h
336a197bec22b0ddd43884b4686e5145237ebb85479f932b7a74b34f90f861a1  drivers/hv/dxgkrnl/hmgr.c
48cdb16c621234d484e336709a6ea54d03638faff2178ee08d066147066bdde1  drivers/hv/dxgkrnl/hmgr.h
8d2605ca2d0459445d720bbcd3b0fbd19cb37bc70ba83b092ef1d99160ea5b06  drivers/hv/dxgkrnl/ioctl.c
df3ae757086bc8097e1914e0bb711c569ab9a6ea66a1e426a070a5af2240d17d  drivers/hv/dxgkrnl/misc.c
de7bc643a6096f581a93f991f94e9dd069d197f1a89e583268320f5c5e3cb8fe  drivers/hv/dxgkrnl/misc.h
618c16dadff0e9a8203e3de3c972d1c365cc0328f2b536a1b82868cecc40f7aa  include/uapi/misc/d3dkmthk.h
SUMS
while read -r _sum path; do
    mkdir -p "$tmp/src/$(dirname "$path")"
    curl -fsSL -o "$tmp/src/$path" "$url/$path"
done < "$tmp/sums"
(cd "$tmp/src" && sha256sum -c --quiet "$tmp/sums")
rm -rf "$dst"
mkdir -p "$dst/include/uapi/misc"
cp "$tmp"/src/drivers/hv/dxgkrnl/* "$dst/"
cp "$tmp/src/include/uapi/misc/d3dkmthk.h" "$dst/include/uapi/misc/"
cp "$here/dxgkrnl/Makefile" "$here/dxgkrnl/dxg_compat.h" "$here/dxgkrnl/dkms.conf" "$dst/"
python3 -I - "$dst/dxgsyncfile.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
edits = [
    ("\treturn __dma_fence_is_later(syncpoint->fence_value, fence->seqno,\n\t\t\t\t    fence->ops);",
     "#ifdef DXG_IS_LATER_FENCE\n\treturn __dma_fence_is_later(fence, syncpoint->fence_value,\n\t\t\t\t    fence->seqno);\n#else\n"
     "\treturn __dma_fence_is_later(syncpoint->fence_value, fence->seqno,\n\t\t\t\t    fence->ops);\n#endif"),
    ("static void dxgdmafence_value_str(struct dma_fence *fence,",
     "#ifdef DXG_FENCE_VALUE_STR\nstatic void dxgdmafence_value_str(struct dma_fence *fence,"),
    ("\tsnprintf(str, size, \"%lld\", syncpoint->fence_value);\n}\n",
     "\tsnprintf(str, size, \"%lld\", syncpoint->fence_value);\n}\n#endif\n"),
    ("\t.fence_value_str = dxgdmafence_value_str,\n\t.timeline_value_str = dxgdmafence_timeline_value_str,\n",
     "#ifdef DXG_FENCE_VALUE_STR\n\t.fence_value_str = dxgdmafence_value_str,\n"
     "\t.timeline_value_str = dxgdmafence_timeline_value_str,\n#endif\n"),
]
for a, b in edits:
    if s.count(a) != 1:
        sys.exit("dxgsyncfile.c: an edit does not fit (%r)" % a[:40])
    s = s.replace(a, b)
open(p, "w").write(s)
PY
cat > "$dst/SOURCE.txt" <<TXT
Microsoft dxgkrnl, GPL-2.0 (SPDX lines in each file), from
https://github.com/microsoft/WSL2-Linux-Kernel commit $commit
(branch linux-msft-wsl-6.6.y). Makefile, dxg_compat.h, dkms.conf and the
#ifdefs in dxgsyncfile.c: VirtualSlop tools/guest-tools/linux/gpup (GPL-2.0-or-later).
TXT
ls -l "$dst"
