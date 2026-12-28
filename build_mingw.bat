@echo off
setlocal
rem Thin wrapper around CMake: keep build flags in CMakeLists.txt only.
set "VER=%~1"
if "%VER%"=="" set "VER=1.1.3"

where cmake >nul 2>nul
if errorlevel 1 goto :err_cmake
where gcc >nul 2>nul
if errorlevel 1 goto :err_mingw
where mingw32-make >nul 2>nul
if errorlevel 1 goto :err_mingw

echo Building Aria2Manager.exe with CMake + MinGW-w64 (Release, -Os, version %VER%)...
cmake -B build-mingw -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release "-DAPP_VERSION=%VER%" || goto :fail
cmake --build build-mingw || goto :fail
echo Copying build-mingw\Aria2Manager.exe to %CD%\Aria2Manager.exe (overwrites existing file)...
copy /y "build-mingw\Aria2Manager.exe" . >nul || goto :fail
echo Build succeeded. Copied to: %CD%\Aria2Manager.exe
echo Run it from the folder that also contains aria2c.exe and aria2.conf.
exit /b 0

:err_cmake
echo [ERROR] cmake not found in PATH. Install CMake and add it to PATH, then retry.
goto :fail

:err_mingw
echo [ERROR] gcc or mingw32-make not found in PATH.
echo Install MinGW-w64 and add its bin folder to PATH, then retry.
goto :fail

:fail
echo Build failed.
exit /b 1
