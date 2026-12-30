@echo off
setlocal EnableExtensions EnableDelayedExpansion
set "ROOT=%~dp0"
cd /d "%ROOT%"

rem Exactly one guest interpreter: XRIP 386.
set "EXTRA_ARGS="
:collect_args
if "%~1"=="" goto args_done
for %%A in (--emm --pio) do if /I "%~1"=="%%A" (
    echo build_all builds the variants with and without %%A itself; do not pass it. 1>&2
    exit /b 2
)
set "EXTRA_ARGS=!EXTRA_ARGS! %~1"
shift
goto collect_args
:args_done
set /a COUNT=0
set "TOTAL=32"
for %%B in (M1 M2 PC Z2 C2) do (
    call :build_one %%B OFF PAGING
    if errorlevel 1 exit /b !errorlevel!
    call :build_one %%B ON PAGING
    if errorlevel 1 exit /b !errorlevel!
    call :build_one %%B OFF NP
    if errorlevel 1 exit /b !errorlevel!
    call :build_one %%B ON NP
    if errorlevel 1 exit /b !errorlevel!
)
rem These boards have HSTX, and a variant with PIO video, too.
for %%B in (M2 PC C2) do (
    call :build_one %%B OFF PAGING PIO
    if errorlevel 1 exit /b !errorlevel!
    call :build_one %%B ON PAGING PIO
    if errorlevel 1 exit /b !errorlevel!
    call :build_one %%B OFF NP PIO
    if errorlevel 1 exit /b !errorlevel!
    call :build_one %%B ON NP PIO
    if errorlevel 1 exit /b !errorlevel!
)
echo.
echo All %TOTAL% XRIP 386 variants ^(with and without EMM^) built. UF2 files are under bin/^<build-type^>/.
exit /b 0

:build_one
set /a COUNT+=1
set "B=%~1"
set "E=%~2"
set "P=%~3"
set "V=%~4"
set "TAG=!B!-386"
set "VIDEO_ARG="
if /I "!V!"=="PIO" (
    set "TAG=!TAG!-pio"
    set "VIDEO_ARG=--pio"
)
set "EMM_ARG="
set "PAGING_ARG="
if /I "!E!"=="ON" (
    set "TAG=!TAG!-emm"
    set "EMM_ARG=--emm"
)
if /I "!P!"=="NP" (
    set "TAG=!TAG!-np"
    set "PAGING_ARG=--no-paging"
)
echo.
echo [!COUNT!/%TOTAL%] !TAG!
call "%ROOT%build.bat" --board !B! --build-dir "%ROOT%build\all\!TAG!" !EMM_ARG! !PAGING_ARG! !VIDEO_ARG! %EXTRA_ARGS%
exit /b %errorlevel%
