# SPDX-License-Identifier: GPL-3.0-or-later
# vslop_has FEATURE [VSLOP]: true if the vslop build (default build/vslop)
# was linked with FEATURE, as its -version's "features:" line says (tpm,
# sdl). Sourced by the tests that need one, so they skip cleanly on a build
# without it: e.g. a build with no libtpms refuses -tpm at start.
vslop_has() {
    "${2:-build/vslop}" -version 2>/dev/null | grep -q "^features:.* $1\( \|\$\)"
}
