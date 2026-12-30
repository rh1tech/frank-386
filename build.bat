@echo off
setlocal EnableExtensions EnableDelayedExpansion

rem Build one supported murm386/FRANK RP2350 firmware variant.

set "ROOT=%~dp0"
cd /d "%ROOT%"

set "BOARD=M1"
set "CPU_SPEED=504"
set "PSRAM_SPEED=66"
set "BUILD_TYPE=Release"
set "BUILD_DIR=%ROOT%build"
set "JOBS="
set "CLEAN=1"
set "FORCE_HDMI=OFF"
set "FORCE_VGA=OFF"
set "DEBUG=OFF"
set "DIAG=OFF"
set "EMM=OFF"
set "NO_PAGING=OFF"
set "XLAT=ON"
set "PIO=OFF"

:parse
if "%~1"=="" goto validate
if /I "%~1"=="-h" goto help
if /I "%~1"=="--help" goto help
if /I "%~1"=="--clean" set "CLEAN=1"& shift& goto parse
if /I "%~1"=="-clean" set "CLEAN=1"& shift& goto parse
if /I "%~1"=="--hdmi" set "FORCE_HDMI=ON"& set "FORCE_VGA=OFF"& shift& goto parse
if /I "%~1"=="--vga" set "FORCE_VGA=ON"& set "FORCE_HDMI=OFF"& shift& goto parse
if /I "%~1"=="--debug" set "DEBUG=ON"& shift& goto parse
if /I "%~1"=="--diag" set "DIAG=ON"& shift& goto parse
if /I "%~1"=="--emm" set "EMM=ON"& shift& goto parse
if /I "%~1"=="--no-paging" set "NO_PAGING=ON"& shift& goto parse
if /I "%~1"=="--xlat" set "XLAT=ON"& shift& goto parse
if /I "%~1"=="--no-xlat" set "XLAT=OFF"& shift& goto parse
if /I "%~1"=="--pio" set "PIO=ON"& shift& goto parse

if /I "%~1"=="-M1" set "BOARD=M1"& shift& goto parse
if /I "%~1"=="-M2" set "BOARD=M2"& shift& goto parse
if /I "%~1"=="-PC" set "BOARD=PC"& shift& goto parse
if /I "%~1"=="-Z2" set "BOARD=Z2"& shift& goto parse
if /I "%~1"=="-C2" set "BOARD=C2"& shift& goto parse
if "%~1"=="-252" set "CPU_SPEED=252"& shift& goto parse
if "%~1"=="-378" set "CPU_SPEED=378"& shift& goto parse
if "%~1"=="-504" set "CPU_SPEED=504"& shift& goto parse

if /I "%~1"=="-b" goto board_arg
if /I "%~1"=="--board" goto board_arg
if /I "%~1"=="-c" goto clock_arg
if /I "%~1"=="--clock" goto clock_arg
if /I "%~1"=="-p" goto psram_arg
if /I "%~1"=="--psram" goto psram_arg
if /I "%~1"=="--build-type" goto type_arg
if /I "%~1"=="--build-dir" goto dir_arg
if /I "%~1"=="-j" goto jobs_arg
if /I "%~1"=="--jobs" goto jobs_arg

echo Unknown option: %~1 1>&2
goto usage_error

:board_arg
if "%~2"=="" goto missing_arg
set "BOARD=%~2"& shift& shift& goto parse
:clock_arg
if "%~2"=="" goto missing_arg
set "CPU_SPEED=%~2"& shift& shift& goto parse
:psram_arg
if "%~2"=="" goto missing_arg
set "PSRAM_SPEED=%~2"& shift& shift& goto parse
:type_arg
if "%~2"=="" goto missing_arg
set "BUILD_TYPE=%~2"& shift& shift& goto parse
:dir_arg
if "%~2"=="" goto missing_arg
set "BUILD_DIR=%~2"& shift& shift& goto parse
:jobs_arg
if "%~2"=="" goto missing_arg
set "JOBS=%~2"& shift& shift& goto parse

:missing_arg
echo Missing argument for %~1 1>&2
goto usage_error

:validate
for %%B in (M1 M2 PC Z2 C2) do if /I "!BOARD!"=="%%B" set "BOARD=%%B"& set "BOARD_OK=1"
if not defined BOARD_OK echo Invalid board: !BOARD! 1>&2& exit /b 2
if "!NO_PAGING!"=="OFF" set "XLAT=OFF"
rem HSTX has the video pins of these boards, and needs 504 MHz
set "HSTX=OFF"
for %%B in (M2 PC C2) do if "!BOARD!"=="%%B" set "HSTX=ON"
if "!PIO!"=="ON" set "HSTX=OFF"
if not "!CPU_SPEED!"=="504" set "HSTX=OFF"
if "!CLEAN!"=="1" if exist "!BUILD_DIR!" rmdir /s /q "!BUILD_DIR!"

rem build.bat/build_all.bat intentionally use Ninja.  If this directory was
rem configured by an older script with Visual Studio/MSBuild, recreate it.
if exist "!BUILD_DIR!\CMakeCache.txt" (
    findstr /x /c:"CMAKE_GENERATOR:INTERNAL=Ninja" "!BUILD_DIR!\CMakeCache.txt" >nul 2>&1
    if errorlevel 1 (
        echo Build directory uses a non-Ninja CMake generator; recreating: !BUILD_DIR!
        rmdir /s /q "!BUILD_DIR!"
    )
)
if not exist "!BUILD_DIR!" mkdir "!BUILD_DIR!"

rem VS Code/Pico SDK may know Ninja even when plain cmd.exe does not.
rem Prefer PATH, then discover the Pico SDK extension's bundled Ninja.
set "NINJA_EXE="
for /f "delims=" %%N in ('where ninja.exe 2^>nul') do if not defined NINJA_EXE set "NINJA_EXE=%%N"
if not defined NINJA_EXE (
    for /d %%D in ("%USERPROFILE%\.pico-sdk\ninja\*") do (
        if exist "%%~fD\ninja.exe" set "NINJA_EXE=%%~fD\ninja.exe"
    )
)
if not defined NINJA_EXE (
    echo Ninja was not found on PATH or under "%USERPROFILE%\.pico-sdk\ninja". 1^>^&2
    exit /b 2
)

echo murm386 build
echo   CPU target : 386 (XRIP)
echo   Board      : !BOARD!
echo   RP2350     : !CPU_SPEED! MHz
echo   PSRAM max  : !PSRAM_SPEED! MHz
echo   EMM        : !EMM!
echo   NO_PAGING  : !NO_PAGING!
echo   XLAT       : !XLAT!
echo   HSTX       : !HSTX!
echo   Build type : !BUILD_TYPE!
echo   Build dir  : !BUILD_DIR!
echo   Ninja      : !NINJA_EXE!
echo.

cmake -G Ninja "-DCMAKE_MAKE_PROGRAM:FILEPATH=!NINJA_EXE!" -S "%ROOT%." -B "!BUILD_DIR!" -DCMAKE_BUILD_TYPE=!BUILD_TYPE! -DBOARD=!BOARD! -DCPU_SPEED=!CPU_SPEED! -DPSRAM_SPEED=!PSRAM_SPEED! -DFORCE_HDMI=!FORCE_HDMI! -DFORCE_VGA=!FORCE_VGA! -DDEBUG_ENABLED=!DEBUG! -DDIAG_ENABLED=!DIAG! -DEMM=!EMM! -DNO_PAGING=!NO_PAGING! -DXLAT=!XLAT! -DM2P2_HSTX_AUDIO=!HSTX!
if errorlevel 1 exit /b %errorlevel%
if defined JOBS (
    cmake --build "!BUILD_DIR!" --config "!BUILD_TYPE!" --parallel !JOBS!
) else (
    cmake --build "!BUILD_DIR!" --config "!BUILD_TYPE!" --parallel
)
exit /b %errorlevel%

:help
call :usage
exit /b 0

:usage_error
call :usage 1>&2
exit /b 2

:usage
echo Usage: build.bat [options]
echo.
echo CPU target: 386 (XRIP only)
echo.
echo   -b, --board M1^|M2^|PC^|Z2^|C2
echo   -c, --clock MHz
echo   -p, --psram MHz
echo       --hdmi / --vga
echo       --debug / --diag / --emm / --no-paging
echo       --no-xlat  with --no-paging: leave out the x86 to ARM translator
echo       --pio  M2, PC, C2: video by PIO instead of HSTX
echo       --build-type TYPE
echo       --build-dir DIR
echo   -j, --jobs N
echo       --clean
echo.
echo Short forms: -M1 -M2 -PC -Z2 -C2 -252 -378 -504
exit /b 0
