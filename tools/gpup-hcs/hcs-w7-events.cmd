@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem hcs-w7.cmd with the live window's event sink on (now agile, as
rem NanaBox's), plus --diag. Same arguments as hcs-w7.cmd.
setlocal
set "VSLOP_VIEW_FLAGS=--events on --diag"
call "%~dp0hcs-w7.cmd" %*
