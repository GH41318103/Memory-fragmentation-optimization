@echo off
cd /d "%~dp0"
windres fragprobe.rc -O coff -o fragprobe.o || exit /b 1
gcc fragprobe.c fragprobe.o -o fragprobe.exe -Wall -Wextra -O2 -lpdh || exit /b 1
echo Created tools\fragprobe.exe
