@echo off
setlocal
rem Thin wrapper around CMake: keep build flags in CMakeLists.txt only.
set "VER=%~1"
if "%VER%"=="" set "VER=1.1.3"
echo Building Aria2Manager.exe with CMake + MSVC x64 (Release, /O1 + LTCG, version %VER%)...
cmake -B build -A x64 "-DAPP_VERSION=%VER%" || goto :fail
cmake --build build --config Release || goto :fail
copy /y "build\Release\Aria2Manager.exe" . >nul || goto :fail
echo Build succeeded: Aria2Manager.exe
exit /b 0
:fail
echo Build failed.
exit /b 1
