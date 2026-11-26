@echo off
setlocal
echo Building Aria2Manager.exe with MSVC (size-optimized, delay-load, UTF-8)...

rc /nologo /c65001 /fo app.res res\app.rc
if errorlevel 1 exit /b 1

cl /nologo /utf-8 /std:c11 /W4 /O1 /GL /Gy /GF /Zc:inline /MD /DNDEBUG ^
   /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0601 /DWINVER=0x0601 /D_CRT_SECURE_NO_WARNINGS ^
   src\main.c src\aria2_proc.c src\log_viewer.c src\tracker_updater.c src\url_parse.c src\url_scheme.c src\tray.c app.res ^
   /Fe:Aria2Manager.exe ^
   /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /MANIFEST:NO ^
   /DELAYLOAD:ws2_32.dll /DELAYLOAD:ole32.dll ^
   user32.lib gdi32.lib shell32.lib advapi32.lib ole32.lib ws2_32.lib delayimp.lib

if errorlevel 1 exit /b 1
del /q *.obj app.res 2>nul
echo Build succeeded: Aria2Manager.exe
endlocal
