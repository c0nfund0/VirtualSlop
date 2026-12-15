@echo off
rem Build vmmin.exe. Use "x64 Native Tools Command Prompt for VS" (MSVC), or MinGW-w64 gcc.
where cl >nul 2>nul
if %errorlevel%==0 (
    cl /nologo /O2 /W3 vmmin.c /Fe:vmmin.exe
) else (
    gcc -O2 -Wall -o vmmin.exe vmmin.c -lwinhvplatform -luser32 -lgdi32 -lwinmm
)
if exist vmmin.exe (echo Built vmmin.exe) else (echo Build failed)
