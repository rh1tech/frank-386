@ECHO OFF
SET N=%N%x
IF %N%==xxxxxxxxxxxxxxxxxxxx GOTO END
SUBB2 %N%
ECHO wrong>>R.TXT
:END
