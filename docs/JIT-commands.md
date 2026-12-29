# JITMODE and JITMEM

Two commands of the native shell (`src/fdos/fcom/jit_shell.c`), always as new as the firmware. A program,
a batch file or a commander starts them as any other command of the shell: `COMMAND /C JITMEM 0`. Copies of
the former `JITMODE.COM` and `JITMEM.COM` on the disk are of no use any more and can be deleted.

## JITMODE

    JITMODE        show the mode, the clocks and the counters
    JITMODE 0      the older translator (from flash, slower)
    JITMODE 1      the interpreters fast16 and fast32 only
    JITMODE 2      the interpreters with the traces they translate (the default)
    JITMODE /M     what an access to PSRAM and flash costs, and an instruction

Firmware without `FAST16_JIT` has other meanings: 0 always run translated code, 1 never, 2 only where it is
faster than the interpreter. The mode lasts until the next reset. `JITMEM 0` turns translated code off in
modes 0 and 2 as well; `JITMODE` says so. Each mode takes only the PSRAM it needs, and a change of the mode
gives back what the other one had.

Counters and `/M` are in firmware built with `cmake -DFAST16_STATS=ON` (the default is OFF; `JITMODE` says so
then). There `JITMODE n` also starts them. They are those of the last program that ran for 3 seconds or more,
so the time at the prompt does not count and `JITMODE` can be run any time later; without such a program they
run since the start or `JITMODE n`. The programs that run in WINN count as one, WINN, from the first Windows
program it starts. `JITMODE` in a console of WINN shows them, too.

On the left who ran the guest: time, share, instructions and clocks per instruction. On the right parts of
that: a stack segment that is not flat, protected-mode code left to XRIP because neither interpreter takes it,
ports, native DOS and BIOS calls, the OPL synthesis (it interrupts all others; 0 when core 1 does it) and the
service of the devices between two bursts, with the poll of keyboards, mice and USB in it. Below that:

- the most expensive INTs with ms/calls;
- `fast32:` is what the bus did while fast32 ran (the counters of BUSCTRL; both cores and the DMA): how long
  somebody waited for PSRAM and flash, and for SRAM that another one was using, below 256 KB and above; then
  millions of accesses to the same three. What is left of fast32's time are the instructions themselves. Every
  other run is counted for the waits and the others for the accesses, of the SRAM one bank of four, so these
  are estimates;
- `PSRAM and flash` are the counters of the XIP cache, of both cores, for all of the time;
- `traces`: `VRAM` is how long, and how many times, a part of the display memory was lent to the 32-bit traces
  (156 KB in mode 13h, else 60 KB);
- `helpers of fast32 copied to VRAM`: how many times the code of `src/xrip386/lent_code.h` was copied there, too (paging
  programs only: Quake, not Doom)
- `past the cache` (only for programs with paging, as Quake): memory that is mostly written, a screen or a
  z-buffer, goes past the cache of the PSRAM; how much of it and how long, how many times it was chosen, how
  many times that was no good any more (`spoilt`) or somebody used that memory by its usual addresses
  (`touched`, the last place behind `at`), and the pages;
- `XRIP:` the opcodes most often left to XRIP.

All of it takes 16 lines, so what the program wrote last stays on the screen.

`JITMODE /M` (`src/mem_cost.c`) shows clocks of the CPU for one access, without the loop around it, of 8192
with the interrupts off, the best of three. It uses 64 KB of free PSRAM. `random` never finds the line in the
cache, `in a row` goes through memory 8 bytes (reads) or 4 bytes (writes) at a time, `backwards` down 4 bytes
at a time; with `wait` there are 96 clocks of other work between two accesses, which shows how much of the time
a write goes on without the CPU. `past` is the alias of PSRAM that does not use the cache, `drop` writes a line
back and forgets it. `CS off` has the PSRAM deselected at once after each access (COOLDOWN 0). Number 25 is no
time: 2000 blocks are filled and copied past the cache (`src/xrip386/past_cache.h`), and it is how many words
were wrong then. Anything but 0.0 means that this must be switched off (`F32_PAST_CACHE`).

From 26 on it is the CPU itself, on code in SRAM as the traces are: clocks of an instruction, of a pair
(`SRAM read, 32-bit ins.`: a read and a 32-bit instruction after it that does not need it), of a taken jump.
The Cortex-M33 has one bus for SRAM, so code there waits for its own data. Number 40 is how many per cent of
the time the interrupts of core 0 take at the prompt. Number 41 is a read of a line of the cache after lines A,
B, A, C of the same set, which has room for two: 1 clock when the cache drops the one that was not used for the
longest time, about 67 when any of them. (RP2350: 69.3, any of them.)

## JITMEM

A game that needs more XMS than is left beside the JIT refuses to start; JITMEM gives the memory back, for
example in the game's batch file:

    JITMEM 0
    GAME.EXE
    JITMEM DEFAULT

What it is depends on `JITMODE`:

| JITMODE | JIT memory, KiB |
|---|---|
| 2, the default: interpreter with traces | about 245, a fixed size: the tables of the traces and a copy of 60 KiB of video memory. The traces themselves are in SRAM. Not from XMS: it is where native programs have their stacks, and from XMS only while such a program runs guest code |
| 1: interpreter only | none (245 in `FAST16_STATS` builds, for the counters) |
| 0: the older translator | its state, about 130, and the arena that JITMEM sets: the RM16 ring with the PM32 ring loaned from it |

`JITMEM 0` (or `OFF`) gives all of it back at once and no translated code runs, in any JITMODE, until `JITMEM
DEFAULT`, another size or a reset. The interpreters fast16 and fast32 need no JIT memory and stay, so the
machine is slower than with traces but far from as slow as XRIP alone.

| Command | Effect |
|---|---|
| `JITMEM` | show whether the JIT is on, all of its memory allocated now, how much of it XMS lacks and the largest free block of the pool; in JITMODE 0 the configured and allocated sizes |
| `JITMEM 0`, `JITMEM OFF` | no JIT memory: everything back to XMS, guest code only interpreted |
| `JITMEM <arena> [<pm32>]` | JIT memory on. arena: 64..8192 KiB; pm32: cap of the PM32 part, KiB, 0..1024 (0: PM32 off); pm32 omitted: unchanged. The sizes matter in JITMODE 0 only |
| `JITMEM DEFAULT` | the firmware build defaults |

The JIT block is returned to the pool at once, or, if translated code called the shell, as soon as that call
returns. The next hot spot, normally the next program's EXEC, allocates the new sizes; if the pool has less, the
arena halves down to 32 KiB. PM32 takes at most `pm32` KiB but always leaves 64 KiB of the arena to RM16. The
sizes stay until the machine is reset.

ERRORLEVEL of both: 0 done, 1 bad arguments, out of range or no memory, 2 no JIT in this firmware (built
without XLAT).

## INT 2Fh AH=E3h

For programs (benchmarks, WINN), `jit_2fh()` in `src/fdos/fdos_2fh.c`:

| AX | In | Out |
|---|---|---|
| E300h | | AL=FFh, BX=4A54h ('JT'), CX=version (1) |
| E301h | | KiB: BX arena, CX PM32 cap (configured); DX arena, SI PM32 (allocated now); DI largest free block of the native pool; AL bit 0: release deferred |
| E302h | BX arena, CX PM32 cap, KiB | CF=0, or CF=1 AX=0001h out of range |
| E303h | | build defaults restored; BX, CX = them |
| E304h | BX counter number | CF=0, DX:AX unsigned PM32 counter, or CF=1 when unavailable |
| E30Ah | BX mode, FFFFh: ask | CF=0, BX the mode, CX=4650h ('PF') with fast16, DX=5452h ('RT') if 2 means the traces; CF=1 for another BX |
| E30Ch | | CF=0, KiB: BX all the JIT memory allocated now, in any JITMODE (E301h: the arena of JITMODE 0 only); SI what XMS lacks for it, if DI=4D58h ('XM'); CX the JITMODE; DX=5452h ('RT') if 2 means the traces |
| E30Dh | BX | from a native program that runs guest programs itself (WINN), see there; BX=3: ECX the address of the function that changes the CPU's context (`cpu_switch_fn` in apps/api/cpu.h); BX=4: it tells `dos_jit_note_write()` of all that it writes into the guest's memory, so its 16-bit protected-mode programs may have traces; CF=1 for another BX |
| E30Eh | | flash and PSRAM since the last such call (RP2350): CF=0, DI=5843h ('XC'), DX:AX accesses that the XIP cache did not have, CX:BX all of them in 1024; both cores'. The chip's counters are full after some 10 s, so a benchmark asks before and after each test (OWSPEED) |

E304h is read-only. BX selects successful translations (0), evictions (1), source invalidations (2), compiler
time in microseconds (3) or guest instructions executed by PM32 JIT (4). Subtract successive readings modulo
2^32. The request preserves BX, leaves the counters intact and does not reconfigure the cache.
[JITWARM](../tools/jitbench/JITWARM.md) uses this query between passes.
