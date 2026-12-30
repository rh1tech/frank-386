# A test of the shell

`SHTEST/` goes to the root of drive C:, and there

    C:\SHTEST\RUN.BAT

It takes a few seconds and ends with `SHELL TEST: PASSED`, or with the number of the first line of `C:\SHTEST\W\R.TXT` that is not as in `EXPECT.TXT`. It writes only into `C:\SHTEST\W` and may be run again.

What it does: `FOR` with lists, patterns, nested and in called files, `CALL` and `IF` with a redirected output, programs started from there, `REN`, pipes, `SET /E`, `SHIFT`, `GOTO`, `WHICH`, `DIR` and `DEL *.*`, parameters with separators, `CALL` of programs and commands, batch files that start each other, a line that is too long (`Line too long.` on the screen is right), the search order and the serial number of the disk, all in a second shell (`COMMAND /C`).

`TXTCMP.COM` compares two short files, `SERIAL.COM` asks for the serial number: `nasm -f bin -o SHTEST/TXTCMP.COM txtcmp.asm`, the same for `serial.asm`.

Run it on a firmware with `p` after the board and on one without: with paging the shell works on copies of its buffers (`fcom_buffer_ref` in `src/fdos/fcom/fcom.c`). Two rules follow from this:

- What an expression writes into `g.buffer()` comes to the guest at the end of the full expression. Do not read `g.buffer()` in the same one.
- A pointer into `g.buffer()` is good as long as the object is: `auto line = g.buffer();`, not `char *line = g.buffer();`.
