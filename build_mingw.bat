@echo off
setlocal
rem Thin wrapper around CMake: keep build flags in CMakeLists.txt only.
set "VER=%~1"
if "%VER%"=="" set "VER=1.1.3"
echo Building Aria2Manager.exe with CMake + MinGW-w64 (Release, -Os, version %VER%)...
cmake -B build-mingw -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release "-DAPP_VERSION=%VER%" || goto :fail
cmake --build build-mingw || goto :fail
copy /y "build-mingw\Aria2Manager.exe" . >nul || goto :fail
echo Build succeeded: Aria2Manager.exe
exit /b 0
:fail
echo Build failed.
exit /b 1
