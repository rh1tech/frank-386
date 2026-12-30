@ECHO OFF
REM Puts WINN over an installed Windows 3.x: OVERWIN C:\WINDOWS
REM What it replaces is kept in MSWIN there, once.
IF "%1"=="" GOTO USAGE
IF NOT EXIST WINN.EXE GOTO USAGE
IF NOT EXIST %1\SYSTEM.INI GOTO NOWIN
IF EXIST %1\MSWIN\SYSTEM.INI GOTO COPIES
ECHO Keeping the present files in %1\MSWIN
MD %1\MSWIN
MD %1\MSWIN\SYSTEM
@KEEP@
COPY /Y %1\SYSTEM.INI %1\MSWIN
IF NOT EXIST %1\MSWIN\SYSTEM.INI GOTO FAILED
TYPE PROGMAN3.INI >> %1\PROGMAN.INI
:COPIES
ECHO Copying WINN to %1
COPY /Y *.EXE %1
COPY /Y WIN.COM %1
COPY /Y *.BMP %1
COPY /Y SYSTEM\*.* %1\SYSTEM
ECHO Now edit %1\SYSTEM.INI as MURM386.TXT says (part 3).
GOTO END
:NOWIN
ECHO There is no Windows in %1 (no SYSTEM.INI).
GOTO END
:FAILED
ECHO The present files could not be kept, so nothing was replaced.
GOTO END
:USAGE
ECHO Run it in the directory of WINN and name that of Windows 3.x:
ECHO   CD \WINN
ECHO   OVERWIN C:\WINDOWS
:END
