# SPDX-License-Identifier: GPL-3.0-or-later
# Sourced by a test that makes virtual disks or a Wine prefix, right after
# its `cd` to the repository root:
#     TIDY="build/NAME ..."; . tests/tidy.sh
# It starts the test again as a child. When that ends with 0, the disk
# images, saved machine states and Wine prefixes in the named folders are
# deleted (tests/tidy.py); when it fails, everything stays to be looked at.
# Programs, logs and pictures always stay. VSLOP_TEST_KEEP=1 deletes nothing.
# (A child, and not a trap: the tests set EXIT traps of their own.)
TIDY_SELF=$(basename "$0")
if [ "${VSLOP_TIDY:-}" != "$TIDY_SELF" ]; then
    TIDY_RC=0
    VSLOP_TIDY=$TIDY_SELF "./tests/$TIDY_SELF" "$@" || TIDY_RC=$?
    if [ $TIDY_RC = 0 ] && [ "${VSLOP_TEST_KEEP:-0}" = 0 ]; then
        # shellcheck disable=SC2086 # names without spaces
        python3 tests/tidy.py $TIDY || TIDY_RC=1
    fi
    exit $TIDY_RC
fi
unset VSLOP_TIDY TIDY TIDY_SELF   # (a test may run another one)
