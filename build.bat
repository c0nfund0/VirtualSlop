@echo off
rem Build build\vmmin.exe. Use "x64 Native Tools Command Prompt for VS" (MSVC), or MinGW-w64 gcc.
if not exist build mkdir build
if exist build\vmmin.exe del build\vmmin.exe
where cl >nul 2>nul
if %errorlevel%==0 (
    cl /nologo /O2 /W3 vmmin.c /Fe:build\vmmin.exe /Fo:build\
) else (
    gcc -O2 -Wall -o build\vmmin.exe vmmin.c -lwinhvplatform -luser32 -lgdi32 -lwinmm
)
if not exist build\vmmin.exe (
    echo Build failed
    exit /b 1
)
copy /y bootdemo.img build\ >nul
echo Built build\vmmin.exe
