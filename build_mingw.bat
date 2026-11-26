@echo off
setlocal
echo Building Aria2Manager.exe with MinGW-w64 (size-optimized, UTF-8)...

windres --codepage=65001 res\app.rc -O coff -o app_res.o
if errorlevel 1 exit /b 1

gcc -std=c11 -finput-charset=UTF-8 -fexec-charset=UTF-8 -DNDEBUG -Os -Wall -Wextra ^
    -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 ^
    -ffunction-sections -fdata-sections ^
    src\main.c src\aria2_proc.c src\log_viewer.c src\tracker_updater.c src\url_parse.c src\url_scheme.c src\tray.c app_res.o ^
    -municode -mwindows -s -Wl,--gc-sections ^
    -luser32 -lgdi32 -lshell32 -ladvapi32 -lole32 -lws2_32 ^
    -o Aria2Manager.exe

if errorlevel 1 exit /b 1
del /q app_res.o 2>nul
echo Build succeeded: Aria2Manager.exe
endlocal
