@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem vslop guest tools: run as Administrator. Starts install.ps1 next to it.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
if errorlevel 1 pause
