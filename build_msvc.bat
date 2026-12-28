@echo off
setlocal
rem Thin wrapper around CMake: keep build flags in CMakeLists.txt only.
set "VER=%~1"
if "%VER%"=="" set "VER=1.1.3"

where cmake >nul 2>nul
if errorlevel 1 goto :err_cmake

echo Building Aria2Manager.exe with CMake + MSVC x64 (Release, /O1 + LTCG, version %VER%)...
cmake -B build -A x64 "-DAPP_VERSION=%VER%" || goto :fail_vs
cmake --build build --config Release || goto :fail_vs
echo Copying build\Release\Aria2Manager.exe to %CD%\Aria2Manager.exe (overwrites existing file)...
copy /y "build\Release\Aria2Manager.exe" . >nul || goto :fail
echo Build succeeded. Copied to: %CD%\Aria2Manager.exe
echo Run it from the folder that also contains aria2c.exe and aria2.conf.
exit /b 0

:err_cmake
echo [ERROR] cmake not found in PATH. Install CMake and add it to PATH, then retry.
goto :fail

:fail_vs
echo [HINT] MSVC build failed. Confirm Visual Studio 2022 or 2026 with the Desktop development with C++ workload is installed.
echo CMake's Visual Studio generator does not need vcvars, but it does need an installed MSVC compiler.
goto :fail

:fail
echo Build failed.
exit /b 1
