@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem hcs-w6.cmd with the live window the way run 4 made it: no event sink,
rem a new control for every attempt. Same arguments as hcs-w6.cmd.
setlocal
set "VSLOP_VIEW_FLAGS=--events off --reuse off"
call "%~dp0hcs-w6.cmd" %*
