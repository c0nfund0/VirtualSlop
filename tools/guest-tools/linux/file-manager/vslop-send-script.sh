#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# GNOME Files (Nautilus) and Caja: right-click > Scripts > Send to
# VirtualSlop host (install.sh gives it that name). The selection is taken
# as URIs, one a line: percent-encoded, so no name can hold a line end or
# a space; the relative names in "$@" lose every "%" on the way here.
IFS='
'
set -f
# shellcheck disable=SC2086  # split at the line ends, and only there
exec "$HOME/.local/bin/vslop-agent" send --notify --uri -- ${CAJA_SCRIPT_SELECTED_URIS:-${NAUTILUS_SCRIPT_SELECTED_URIS:-}}
