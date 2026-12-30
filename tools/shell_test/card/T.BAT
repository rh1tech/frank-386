@ECHO OFF
ECHO 1 list>>R.TXT
FOR %%F IN (A B C) DO ECHO item %%F>>R.TXT
ECHO 2 delimiters>>R.TXT
FOR %%F IN (A,B;C=D  E) DO ECHO item %%F>>R.TXT
ECHO 3 pattern with IF EXIST and COPY>>R.TXT
FOR %%F IN (D1\*.TXT) DO IF EXIST %%F ECHO found %%F>>R.TXT
FOR %%F IN (D1\*.TXT) DO COPY %%F NUL >NUL
CD D1
FOR %%F IN (*.TXT) DO COPY %%F ..\%%F >NUL
CD ..
FOR %%F IN (A*.TXT) DO ECHO copied %%F>>R.TXT
ECHO 4 mixed>>R.TXT
FOR %%F IN (one A?.TXT no*.no two) DO ECHO item %%F>>R.TXT
ECHO 5 nested>>R.TXT
FOR %%A IN (1 2) DO FOR %%B IN (a b) DO ECHO %%A%%B>>R.TXT
FOR %%A IN (1 2) DO CALL SUBF %%A
FOR %%A IN (A?.TXT) DO CALL SUBF %%A
ECHO 6 CALL and redirection>>R.TXT
CALL SUB p1 p2 >O1.TXT
ECHO on the screen 1
IF EXIST T.BAT ECHO by IF>O2.TXT
ECHO on the screen 2
FOR %%F IN (A B) DO ECHO by FOR %%F>O3.TXT
ECHO on the screen 3
TYPE O1.TXT>>R.TXT
TYPE O2.TXT>>R.TXT
TYPE O3.TXT>>R.TXT
ECHO 7 REN>>R.TXT
REN A1.TXT B1.DAT
ECHO after REN %0 %1 %2>>R.TXT
REN A?.TXT C?.DAT
FOR %%F IN (*.DAT) DO ECHO file %%F>>R.TXT
ECHO 8 pipe>>R.TXT
CALL SUBP|SET /P Z=
ECHO [%Y%] [%Z%]>>R.TXT
ECHO on the screen 4
ECHO 9 SET /E>>R.TXT
SET /E NAME=ECHO value
ECHO [%NAME%]>>R.TXT
FOR %%F IN () DO ECHO none>>R.TXT
FOR %%F IN ("A B" C) DO ECHO quoted %%F>>R.TXT
ECHO 10 GOTO>>R.TXT
FOR %%F IN (q r) DO IF %%F==r GOTO OK
ECHO wrong>>R.TXT
:OK
ECHO end>>R.TXT
ECHO 11 WHICH and DEL>>R.TXT
PATH C:\NONE;C:\D1
WHICH TOOL>>R.TXT
MD D2
COPY D1\A1.TXT D2 >NUL
ECHO Y|DEL D2\*.*>>R.TXT
ECHO.>>R.TXT
IF EXIST D2\A1.TXT ECHO not deleted>>R.TXT
COPY D1\A1.TXT D2 >NUL
ECHO A|SET /P Q=|SET /P W=
REN D2\A1.TXT *.NEW
FOR %%F IN (D2\*.*) DO ECHO %%F>>R.TXT
ECHO last>>R.TXT
ECHO on the screen 5
