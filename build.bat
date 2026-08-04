@echo off
REM ============================================
REM OBS AirPlay Receiver - Windows Build Script
REM ============================================
REM
REM Prerequisites:
REM   1. Visual Studio 2019/2022 with C/C++ workload
REM   2. CMake 3.16+
REM   3. Dependencies prepared under deps (see README)
REM
REM Optional overrides:
REM   OPENSSL_DIR - Path to OpenSSL
REM   FFMPEG_ROOT - Path to the FFmpeg 7 shared SDK/runtime
REM
REM Example:
REM   set OPENSSL_DIR=C:\OpenSSL
REM   set FFMPEG_ROOT=C:\ffmpeg-7.1-shared
REM   build.bat
REM ============================================

if not exist "deps\obs-sdk\obs-studio-30.0.0\libobs" (
    echo ERROR: Missing baseline OBS 30.0.0 SDK under deps\obs-sdk.
    echo See README.md Building from Source.
    exit /b 1
)

if defined FFMPEG_ROOT (
    echo Using FFMPEG_ROOT: %FFMPEG_ROOT%
    set FFMPEG_CMAKE=-DFFMPEG_ROOT="%FFMPEG_ROOT%"
) else (
    echo Using FFmpeg from deps\ffmpeg7-runtime
    set FFMPEG_CMAKE=
)

if defined OPENSSL_DIR (
    set OPENSSL_CMAKE=-DOPENSSL_DIR="%OPENSSL_DIR%"
) else (
    set OPENSSL_CMAKE=
)

REM Create build directory
if not exist build mkdir build
cd build

REM Configure with CMake
cmake .. -G "Visual Studio 17 2022" -A x64 ^
    %FFMPEG_CMAKE% ^
    %OPENSSL_CMAKE%

if errorlevel 1 (
    echo.
    echo CMake configuration failed!
    echo Make sure the dependencies in deps\ are prepared correctly.
    cd ..
    exit /b 1
)

REM Build
cmake --build . --config Release

if errorlevel 1 (
    echo.
    echo Build failed!
    cd ..
    exit /b 1
)

echo.
echo ============================================
echo Build successful!
echo.
echo To install, run:
echo   cmake --install . --config Release
echo.
echo Or manually copy:
echo   build\Release\obs-airplay-receiver.dll
echo   to: %%APPDATA%%\obs-studio\plugins\obs-airplay-receiver\bin\64bit\
echo ============================================

cd ..
