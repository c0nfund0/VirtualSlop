#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# vslop guest tools for Linux: sh install.sh, as your own desktop user.
# Starts linux/install.sh with the same options (--help lists them).
exec sh "$(dirname "$0")/linux/install.sh" "$@"
