# Batch files in the shell

`card/` is the root of an empty disk C:, a FAT image or an SD card. Its `AUTOEXEC.BAT` runs `T.BAT`, which writes `C:\R.TXT`. Without the `CR`s it is to be the same as `expect.txt`; on the screen there are five lines, `on the screen 1` to `on the screen 5`.

`T.BAT` has `FOR` with lists, patterns, nested and in called files, `CALL` and `IF` with a redirected output, `REN`, pipes, `SET /E`, `GOTO`, `WHICH` and `DEL *.*`.

Run it on a firmware with `p` after the board and on one without: with paging the shell works on copies of its buffers (`fcom_buffer_ref` in `src/fdos/fcom/fcom.c`). Two rules follow from this:

- What an expression writes into `g.buffer()` comes to the guest at the end of the full expression. Do not read `g.buffer()` in the same one.
- A pointer into `g.buffer()` is good as long as the object is: `auto line = g.buffer();`, not `char *line = g.buffer();`.
