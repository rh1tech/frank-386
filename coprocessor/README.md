# EXT coprocessor — SVGA

This is separate from the existing Frank Core 2 `slave/` project.

The role values are currently set explicitly near the top of the root
`CMakeLists.txt`; edit those values for each build. Use separate build
directories (BOARD is cached). Set CPU_SPEED=504 for the current EXT bench.

| Role | HOST | SLAVE | EXT_LINK_TEST | BOARD | Status at r21 |
| --- | --- | --- | --- | --- | --- | --- |
| Standalone emulator | OFF | OFF | OFF | selected board | existing |
| EXT benchmark HOST | ON | OFF | ON | M1 | tested |
| Emulator EXT HOST | ON | OFF | OFF | M1 | r21 remote guest VGA + local diagnostic mirror (UAT pending) |
| EXT RPC SLAVE | OFF | ON | ON | M2 | tested |
| Autonomous SLAVE | OFF | ON | OFF | M2 | demo, no live EXT RPC |
* `-DFORCE_HDMI=ON` or `-DFORCE_VGA=ON` override the output probe. VGA wins.
* `-DSLAVE_PSRAM=OFF` explicitly exercises the missing-tail path.

For the autonomous demo (EXT_LINK_TEST=OFF), no Dupont connections are
required. Boot the SLAVE by itself.
It cycles through the VGA/SVGA test modes, starting with a 640x400 RGB565
color test in 640x480 HSTX timing. The red last row/column marks the end of
that 500 KiB framebuffer. The startup memory test checks all 512 KiB.
A green square in the bottom-left means the PSRAM tail passed; yellow means
it was absent, disabled or failed. The LED lights after successful start;
it goes out on any HSTX restart. A boot failure blinks 1 (clock), 2 (VRAM),
or 3 (video setup) times per group.

The SDK 2.3.1 default linker script is retained with overrides. Inspect the
ELF map: `.svga_vram` must be NOLOAD at 0x20000000, size 0x7d400;
ordinary RAM must start at 0x2007d400 and end at 0x20080000. Scratch X/Y
remain 4 KiB each. The renderer overlay is after the resident SCRATCH_X
sections, below the Core 1 stack. Link failure on RAM overflow is intentional;
do not reduce the 501 KiB VRAM reservation to make the target link.

Guest VRAM offsets 0..0x7d3ff map to SRAM (501 KiB). The last 11 KiB map to optional
PSRAM via the uncached alias, or behave as defective memory (discard writes,
return 0xff per byte). The generic VRAM API splits crossing requests; direct
DMA spans are granted only when a whole range has one real backing store.
The VGA register, RPC service and physical EXT transport are implemented
and tested by the dedicated benchmark. See EXT_RPC.md and EXT2_TEST.md.
Stage 11.2 routes guest VGA callbacks through the r21 RPC client; the
local VGA device is retained as a transitional diagnostic mirror and OSD
backend. The remote adapter owns guest reads (except the transitional
256 KiB capacity report).

Native memory tests (run from repository root):

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror -Icoprocessor \
  coprocessor/svga_vram.c coprocessor/tests/test_svga_vram.c -o /tmp/svga-vram-test
/tmp/svga-vram-test
```

## EXT transport test bench

See [EXT2_TEST.md](EXT2_TEST.md) for the current 4+4 wiring, adaptive
discovery, qualification, recovery and RPC benchmarks. The filename is
historical.

## Next priority: emulator HOST integration

Baseline: r21 (`5ea2f7a`). Freeze transport optimizations until the real
emulator displays through SLAVE. At 4+4 / 48 MBd / T0, UAT measured
RPC 789816, ECHO 6963025, WRITE VRAM 6309148, READ VRAM 5151320 B/s;
C1 R0 E00, with two failed 60 MBd qualification trials (X04 on EXT6).

Target HOST: HOST=ON, SLAVE=OFF, EXT_LINK_TEST=OFF, BOARD=M1.
Keep the existing tested SLAVE: HOST=OFF, SLAVE=ON, EXT_LINK_TEST=ON,
BOARD=M2. Do not change the RPC ABI or the 501 KiB SRAM VRAM reservation.

Integration checklist (Stage 11.2; hardware UAT pending):

- [x] Add ext_sio/ext_wire and generated PIO header to the emulator HOST
  target. CPU TX (T0) and r21 framing remain fixed.
- [x] Extract a Core 1-owned client with discovery, HELLO/READY,
  BUILD/GET_INFO, ECHO qualification, transaction validation and keepalive.
  Reconnect without replaying failed operations. No benchmark drawing.
- [x] Reserve EXT PIO0 SM0/1 and instruction memory. Transitional local
  VGA and HDMI use PIO1, SD retains its existing configuration, QMI PSRAM
  is unchanged. Physical PS/2 is disabled. Start the client only after the
  final boot clock setup (or a fatal boot error that cannot change clocks).
  Retain the local screen until remote VGA and OSD are implemented.
- [x] In MURM_EXT_HOST, disable physical PS/2 (both devices), NES, I2S,
  PWM, beeper and hardware AY using the board capability definitions.
  USB HID remains available. Keep guest device semantics; remote audio
  is a later stage. Never drive GP22/26/27/28 on HOST while connected.
- [x] Route guest VGA port reads/writes (including status/attribute flip-flop,
  DAC and ordered word I/O), VBE 1CE/1CF and A0000-BFFFF memory accesses
  through a single remote device backend. The existing service supports
  aperture offsets, byte blocks, 16/32-bit writes. Keep planar latch and
  side-effect ordering. Serialize all transactions on one HOST owner;
  no blocking transport calls from IRQ handlers.
- [x] Replace pc_guest_video_copy and vga_mem_write_string paths in the
  HOST build. Use ordered RPC writes, split at the payload limit and legal
  aperture boundaries. Preserve fallback and partial-transfer semantics:
  never report a failed or uncertain write as safe to repeat.
- [ ] Audit all JIT/HLE/native BIOS bypasses. PCI LFB is not advertised by
  the current native VBE BIOS (PhysBasePtr=0). Disable the unsupported BAR
  mapping in the initial remote backend; add raw physical VRAM RPC later
  if needed. Do not use a shadow VRAM/MPU dirty tracker for first boot.
- [ ] Add a bounded HOST-owned asynchronous write queue after synchronous
  correctness. Copy bytes into owned buffers (no retained guest pointer).
  Preserve order, latch-sensitive accesses, flush before VGA reads,
  register/mapping changes, reset and UI transitions. One transport owner;
  no RPC from IRQ. Never replay an uncertain transaction.
- [ ] Resolve local VGA state ownership, reset and video profile reporting.
  SLAVE owns guest-visible VGA registers, VRAM, latch and retrace; local
  scanout must not be mistaken for the remote display. Keep gfx_buffer
  allocations until OSD, scratch, paging and stack users are audited.
- [ ] Replace the HOST OSD backend with RPC, including boot messages,
  Disk Manager and settings. Pause the guest and flush writes, save the
  physical VRAM region to HOST (raw VRAM RPC), save guest registers/latch,
  reuse that region for OSD, then restore both before resuming. Do not
  allocate a separate SLAVE framebuffer or reduce the 501 KiB reservation.
- [ ] Handle idle/paused emulator, periodic keepalive and independent resets.
  A reconnected transport does not restore VGA state after SLAVE reset.
  Define a safe resynchronization/reset policy before resuming x86; never
  blindly replay an uncertain write or a read with side effects.
- [ ] UAT: start in text mode, boot BIOS/DOS, verify keyboard, mode 13h,
  palette and planar operations, then REP/string/JIT and VBE banked access.
  Test OSD/boot path and independent HOST/SLAVE restarts. Only after
  correctness, benchmark actual guest video traffic.

## Stage 11.1b link-only UAT

Keep the tested r21 SLAVE (no new image required). Build M1 with HOST=ON,
SLAVE=OFF, EXT_LINK_TEST=OFF, CPU_SPEED=504. The local screen still owns
all guest video and OSD. The SLAVE image is not changed by qualification.
Its existing link LED should stay on after negotiation; on loss it returns
to discovery blinking. HOST sends a full-size ECHO every 20 ms, even when
its guest is stopped or absent. A reconnected link does not synchronize
VGA state; the real remote backend remains a separate stage.
The legacy VGA256 build label remains until the remote video profile is
integrated. No transport optimization or ABI change is included.

Native client state-machine test (mock wire/PIO/clock):

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror \
  -Icoprocessor/tests/mock_ext_host -Icoprocessor \
  coprocessor/ext_host_client.c coprocessor/tests/test_ext_host_client.c \
  -o /tmp/ext-host-client-test
/tmp/ext-host-client-test
```

## Stage 11.2 synchronous guest video UAT

Stage 11.1b link-only UAT passed (both LEDs steady with the existing r21
SLAVE). Keep the same build settings and SLAVE firmware. Guest VGA ports,
VBE, aperture reads/writes and accepted chain4 string/copy spans now go
through a single Core 0 -> Core 1 mailbox. Every operation is acknowledged.
The mailbox publishes stack-backed arguments with release/acquire and
waits for completion; no asynchronous write queue yet. It is not an IRQ
API. Initial connection wait is bounded to 10 seconds per call. Any failed
or uncertain guest operation or subsequent loss of the used session is
fail-stop, even if discovery later succeeds. Restart HOST; no implicit
replay or resumption against an unknown VGA state.

Local VGA remains a diagnostic mirror for this UAT, including its old
256 KiB profile. The VBE memory-size report and bank mask retain that
capacity; LFB enable is masked and the PCI framebuffer BAR is not installed.
Native BIOS palette mode-set loads the same DAC bytes on both adapters
and resets the DAC write index to zero. Native BIOS and other guest I/O
otherwise use the ordinary callbacks. Wide reads explicitly execute in
ascending address order; the fast chain4 string path only accepts spans
before sending any bytes. A rejected fast path falls back to scalar VGA.
At aperture wrap, wide writes split into ordered bytes. No SLAVE storage,
wire format, PIO program or transport revision changes.

With an SD card, BIOS/DOS guest text should now appear on SLAVE as well
as the local monitor. Boot errors, splash and Disk Manager/OSD are still
local only; a no-SD boot does not exercise guest VGA. Verify mode 13h,
planar modes and native BIOS palette after first text boot. The full
JIT/HLE bypass audit, remote OSD, final video profile and state recovery
remain separate tasks. Expect reduced throughput in this correctness-only
stage: scalar RPC is synchronous and local scanout still runs.

Native VGA adapter test (mock local VGA and RPC, actual adapter code):

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror -Isrc -Icoprocessor \
  coprocessor/ext_host_vga.c coprocessor/tests/test_ext_host_vga.c \
  -o /tmp/ext-host-vga-test
/tmp/ext-host-vga-test
```

## Stage 11.2c consecutive write batching and failure diagnostics

Stage 11.2b UAT: PS/2 restored, VC screen restore fast; scalar text remains
slow. CheckIt v1 hangs at video test #5; Ctrl+Alt+Del did not recover it.
The hang cause is not yet confirmed. A used-session failure now displays
local EXT VGA Error with request function, reason (1 timeout, 2 failed
RPC/session), and first recorded wire error (0 means no wire-stage error
was recorded). No uncertain command is replayed. A physical PS/2 reset
chord is detected in the input producer before queueing, independent of
x86 polling while keyboard interrupt service is still running.

Core 0 accumulates consecutive byte writes up to 125 bytes, preserving
order. Wide stores join only where byte semantics are equivalent. Reads,
VGA/VBE port operations, explicit transfers and platform service flush the
run synchronously; no asynchronous queue or protocol change. Do not infer
success from a local mirror update before the pending run is acknowledged.

## Stage 11.2d recoverable guest RPC (r22)

Stage 11.2c UAT: scalar text output remains slow; CheckIt stopped with
RPC 11, reason 2, wire 6. Both LEDs were lit after rediscovery. Do not
limit the link to a lower speed or change the write-combining policy.

A single outstanding guest request retains its original tag and caller
buffers through reconnect. The separate service tag used by BUILD/ECHO/
GET_INFO does not advance the guest sequence. BEGIN opens a new guest
session only at HOST startup; QUERY returns the last completed tag,
function, reply length and status. If the last operation is the pending
one, acknowledge it locally (RESULT fetches cached read data without
repeating the read). If the last operation is the previously acknowledged
one, retransmit the pending request. Any other result, inactive session
(real SLAVE reboot), RPC application error or 10 s timeout is fail-stop.
The modulo-256 sequence is sufficient with one outstanding request and
no old frames surviving rediscovery. No persistent history or flash writes.

SLAVE records completion after dispatch and scanout publication, before
sending the response. The 133-byte session record lives in SCRATCH_Y;
verify the real linker budget. The standalone benchmark explicitly opens
untracked mode. Both firmware sides must be rebuilt for revision 22;
physical framing, DMA/PIO and 60/48/32 MBd selection remain r21.

## Stage 11.2h text-only presentation batching

Stage 11.2g UAT: asynchronous FIFO alone did not noticeably improve speed.
A HOST framebuffer refresh is intended only for text, not graphics. The
512 KiB guest graphics VRAM remains on SLAVE; do not introduce a new
HOST graphics framebuffer or a full graphics-frame copy protocol.

Core 0 stages ordinary odd/even text stores in one 4096-byte page with
512 bytes of dirty bits. Repeated writes to a byte retain the last value;
untouched bytes are not copied from a potentially stale local mirror.
Service publishes dirty runs at about 60 Hz; switching pages, critical
register operations and reads publish first. Native BIOS cursor updates
retain only the latest complete position. The existing r22 FIFO and
reconciliation semantics are unchanged. Planar, chain4, and other
non-text paths retain the previous operation stream. No SLAVE rebuild
or new graphics backing storage is required.

## Stage 11.2i Core 1 presentation worker

Stage 11.2h UAT (CheckIt v1): 47337 video CPS, 1897 Dhrystones,
38.0K Whetstones. Earlier r22 result: 4508 CPS, 2529 Dhrystones,
40.7K Whetstones. Remove both Core 0 periodic VGA service/clock calls;
repeat the CPU benchmark before attributing the entire DhS change to them.

Core 0 text stores update data, atomically OR dirty bits and publish work.
No sender lock, timer read, bitmap scan or text packet construction on
that path. Core 1 takes dirty runs at 60 Hz, clears the selected bits
before copying, and owns each immutable packet until r22 ACK. A new store
racing a copy marks the byte for a later refresh. Cursor position uses one
atomic latest-value mailbox; one complete indexed update per refresh.
Critical register/read/page barriers request immediate publication and
wait for it before draining the ordered FIFO. Partial graphics runs are
published by Core 1 after 1 ms (or at a barrier); full or disjoint runs
retain the existing Core 0 FIFO producer, which only stages guest data.
Noncritical graphics writes still enqueue without waiting for ACK.
No extra graphics framebuffer, no SLAVE changes or wire revision bump.

Optional native concurrency regression: compile the existing HOST VGA
adapter test with `-DEXT_TEST_THREADS -pthread` (100000 text stores racing
a real second thread). Re-run CheckIt v1 to measure the hardware result.

## Stage 11.2j HOST text-only local display

The local VGA backing is now 96 KiB (32 KiB interleaved character/attribute
bytes, 64 KiB packed plane-2 font data for all eight font slots). The remote
VGA remains authoritative; no local graphics copy or graphics scanout is
required. Local sync/status and service OSD stay active. The logical guest
profile remains VGA256 until the independent 512 KiB VBE profile is enabled.
Native raw-pointer graphics API returns unavailable on HOST; it needs a
remote API, not another framebuffer. Nonstandard no-clear transitions from
graphics can leave the local diagnostic text/font copy stale; SLAVE remains
authoritative. Normal text initialization and font loads populate the cache.

SRAM4..7: local display 0x20040000..0x20057fff; EXT region
0x20058000..0x2007ffff. The latter holds the four EXT modules' code/constants
and the mailbox, FIFO, DMA and text staging buffers. Startup copies the
code and zeros the buffers before launching Core 1. The rest stays reserved
until linker/UAT verification. SRAM0..3, stack, JIT and paging allocations
are unchanged except for freeing the relocated EXT objects. No change to
r22 or the SLAVE memory budget. Compare CheckIt and the new ELF map.

## Stage 11.2k upper SRAM JIT arena

EXT emulator HOST with XLAT and NO_PAGING moves the shared RM16/PM32
SRAM code arena out of RAM_4_EXT. The separate CMake cache setting
XLAT_HOST_SRAM_ARENA_KB defaults to 112 KiB (0 disables it); the standalone
XLAT_SRAM_ARENA_KB default and placement stay unchanged.

Default SRAM4..7 layout (half-open ranges):
- 0x20040000..0x20058000: local text/font backing (96 KiB).
- 0x20058000..0x20064000: EXT code, constants and buffers (48 KiB budget).
- 0x20064000..0x20080000: executable JIT L1 (112 KiB, NOLOAD).

Linker region limits protect EXT objects from the JIT arena. The old
RAM_4_EXT stack reserve is freed by the arena relocation. No changes to
PSRAM arena sizes, PM32 slot policy, or r22. RM16 and PM32 continue to
share the same SRAM arena under the existing ownership rules. Verify the
actual ELF map and measure RM16/PM32 separately before further tuning.

Stage 11.2k UAT: CheckIt v1.10 reports 9103 Dhrystones, 47337 video CPS
and 83.0K Whetstones; CheckIt v3 reports 5100 Dhrystones and 72.5K
Whetstones. The competitor target of 10000 Dhrystones refers specifically
to CheckIt v3. Current progress is 51%; the v1.10 result is not comparable
to that target. These benchmark results do not isolate PM32 performance.

## Stage 11.3a banked remote VBE

EXT HOST keeps the 256 KiB legacy VGA addressing/profile but gives its
VGAState the remote 512 KiB DISPI address space, not the compact 96 KiB
local text backing size. VBE 4F00h and DISPI VIDEO_MEMORY_64K report eight
64 KiB banks. Banks 0..7 are available for packed modes; planar 102h
retains its one per-plane window. The final 11 KiB is optional PSRAM on
SLAVE; no additional image pages depend on this tail. Mode 101h
(640x480x8) uses the existing SLAVE indexed scanout, and nonzero bank
chain4 writes can use the same RPC block path as bank zero.

The HOST BIOS no longer advertises the three 320x200 packed true-color
modes that current SLAVE scanout cannot display. 102h remains digital
output only on SLAVE; output-specific capability negotiation is pending.
Standalone BIOS mode tables and VRAM size are unchanged. The firmware
name is SVGA512-HOST.
The native raw-pointer framebuffer API and PCI LFB remain unavailable;
WINN requires an explicit remote physical VRAM API. No new graphics
buffer or protocol revision. Rebuild HOST only.

## Stage 11.3b native physical VRAM (r23)

RPC 18h reads physical VRAM (24-bit offset, count 1..128); 19h writes
(24-bit offset, 1..125 data bytes). Both reject requests crossing the
512 KiB logical end before any side effect, bypass VGA aperture mapping
and preserve registers/latches. Missing PSRAM tail reads FF and discards
writes. Existing r22 reconciliation retains the last result. No new
permanent SLAVE buffers. Both firmware sides must use r23.

Native DOS API v25, entry 123, exposes raw VRAM size/read/write.
The ordinary direct buffer API remains unchanged, returning NULL on EXT
HOST. The Windows planar driver uses the raw interface only when no
direct pointer exists: convert each dirty rectangle a row at a time
(maximum 400 bytes of temporary storage), not a new graphics framebuffer.
The existing application 8-bit drawing surface is unchanged. Rebuild
WINN and the separate VGA800.DRV to exercise the new API.
Raw writes are ordered with the normal guest FIFO and do not update the
local diagnostic text mirror. A future remote OSD must explicitly save
and restore remote backing; no change to JIT or PSRAM arena sizes.

## Stage 11.3e VBE 103h and remote output capabilities (r23)

GET_INFO bit 2 advertises the SLAVE's actual digital 800x600 capability.
HOST publishes the qualified capability atomically and retains it across
transport recovery. The native BIOS advertises and accepts 102h/103h only
with this bit; older SLAVE firmware and analog output omit both modes.
Standalone BIOS mode tables remain unchanged. Rebuild both firmware sides.
103h uses 480000 bytes of the guaranteed SRAM VRAM, eight 64 KiB banks,
800-byte pitch and no extra image pages. Existing digital scanout is reused.
WINN VBE8 also accepts 800x600; its sole GDI surface is allocated as before.
No extra static graphics backing, no changes to JIT, DOS API or RPC sizes.

## Stage 11.4a remote OSD scanout primitive (r23)

GET_INFO bit 3 and RPC 1Ah switch between guest, blank and service text.
Reuse the existing text renderer with a temporary 40768-byte physical
VRAM lease (font slot 0 and 80x25 interleaved cells). No extra framebuffer,
no new hot renderer, no writes to guest registers, DAC or latches; restore
scanout from current guest registers and invalidate the palette cache on
exit. Both digital and analog use the existing 640x480 timing for OSD.
The SLAVE primitive does not allocate backup storage or modify VRAM.
HOST integration is the next stage: pause/flush, allocate and read a
complete backup before the first raw write, convert the existing OSD font
and cells, publish updates, then restore before resuming. Fail-stop on
uncertain writes; keep local diagnostics for absent link/backup.
Rebuild SLAVE only for this stage; no HOST menu is redirected yet.

## Stage 11.4b HOST OSD lease backend (r23)

The new Core 0/thread-only backend takes a caller-owned, writable 40768-byte
backup (lifetime: successful begin through synchronous end). No permanent
buffer, no allocator or filesystem dependency in the backend. The caller
must suspend guest execution for the complete lease, including callbacks
that can access VGA, and must not overlap the backup with the font/cells.
A new atomic ready-capability snapshot is zero until SESSION_BEGIN or
recovery QUERY succeeds and during link loss/terminal failure. Existing
BIOS capability queries still retain the last qualified low byte.
Begin drains pending guest writes via RAW_READ, saves all leased bytes
before the first mutation, selects blank, expands the LSB-first HOST font
into the existing MSB-first VGA plane-2 format, uploads 80x25 cells and
selects text. Updates accept a contiguous range of cells; repeated text
selection is a synchronous barrier. End selects blank, restores every
byte, then selects guest and releases ownership only after acknowledgement.
No VGA register/latch/mirror writes. The transport's fail-stop/reconciliation
rules apply; do not try another remote operation from the fault-screen path.
The ready check is advisory, not a guarantee that a subsequent RPC succeeds.

Stage 11.4c still needs integration: a suitable temporary backup allocator
(or safe local-only fallback), modal guest pause/resume, boot/diagnostic
handling and OSD update cadence. No menu is redirected by 11.4b alone.
Rebuild HOST only; SLAVE must already include 11.4a. No protocol or JIT
arena change. The backend is ordinary cold code, outside the fixed EXT
transport code placement list.

## Stage 11.4c modal HOST OSD integration (r23)

In normal USB HOST mode, Disk Manager, Settings and the welcome screen
can use the remote OSD. Pause before drawing; reserve the first 44768
bytes of the existing local 96 KiB mirror through the SD scratch backup
(4000 bytes of cells + 40768 bytes of remote VRAM backup). No new permanent
framebuffer, no extra PSRAM/XMS allocation, no JIT arena change. The local
mirror and palette/window state must be backed up before it is borrowed.
If extended scratch acquisition fails, use the existing local OSD only.
Restore the remote lease first, then the local scratch; a failed local
restore after extended acquisition is fatal. Fault diagnostics never
perform remote RPCs or SD operations. Unarmed warnings remain local.
Modal platform_poll stays in the UI until close even from nested native
applications; no guest or device service can run underneath the lease.
Custom TSR callbacks currently select the local path; a read-only RPC
barrier drains any previous Core 1 callback before acquiring the mirror.
USB DEVICE remains local until SD ownership/page switches are audited.
A new session after a hard reboot abandons the old lease as in 11.4a.
Full OSD frames are published at the UI cadence; dirty runs follow in
11.4d. Rebuild HOST only; hardware UAT pending.

## TODO: WINN display drivers

- [x] Adapt the built-in VBE8 driver (100h, 640x400x8) and VGA320.DRV
  to remote RAW VRAM, retaining the local direct-pointer fast path.
- [x] Add WINN support for VBE 101h (640x480x8, 256 colors), using
  the same packed-pixel driver backend as 100h where possible.
- [x] Implement VBE 103h (800x600x8, 256 colors) in the HOST BIOS and
  the WINN packed driver, gated by the SLAVE output capability.
- [ ] UAT 103h mode setup, banks, digital timing, and 102h/103h rejection
  on analog SLAVE output.
- [ ] Audit other SLAVE scanout modes and add WINN drivers for supported
  modes that are useful to GDI. Do not advertise unsupported modes.
- [ ] Reuse dirty-rectangle transfers and existing application surfaces;
  avoid a redundant full-size graphics framebuffer in HOST SRAM. Keep
  the standalone driver path and existing WINDDI application ABI.
- [ ] Verify each mode on hardware, including palette, cursor, clipping,
  mode restore and both local and remote output paths.

## TODO: 2D acceleration and VBE/AF

- [ ] Design a capability-based 2D acceleration RPC interface with
  ordered execution, bounds checking and explicit completion semantics.
- [ ] Implement SLAVE-side rectangle fill, overlap-safe rectangle copy,
  line drawing and monochrome bitmap expansion; extend with clipping,
  raster operations, color key and off-screen VRAM surfaces as needed.
- [ ] Expose a transport-independent native DOS 2D API with local software
  fallback. Reuse it for remote OSD and optional WINN GDI/DDI acceleration,
  preserving the existing application ABI and standalone fast paths.
- [ ] Investigate VBE/AF (VESA BIOS Extension/Accelerator Functions), its
  driver ABI and compatible guest software. Implement a guest-accessible
  VBE/AF driver over the SLAVE 2D engine where practical; retain standard
  VGA/VBE compatibility and do not advertise unimplemented capabilities.
- [ ] Evaluate S3/Cirrus-compatible register interfaces separately for
  existing guest Windows display drivers. Benchmark before committing.

## TODO: recovery and wide forward transport (Stages 11.5/11.6)

Recovery policy: when the SLAVE session survives, reconcile the outstanding
RPC exactly, preserving order and avoiding duplicate side effects. When the
SLAVE actually resets, start a new session, restore the VGA register state
and continue best-effort; graphics VRAM is not reconstructed. The guest
may redraw it; the user can reset HOST if the missing content is critical.
Do not allocate a permanent graphics mirror. This is not a promise of
lossless continuation across a physical reset.

- [ ] Correct register replay ordering (DISPI enable before virtual width,
  viewport offsets and bank; also audit DAC/index and CGA state).
- [ ] Handle a SLAVE reset during an active remote OSD lease; do not send
  TEXT directly from GUEST. Audit text/font recovery from the local mirror.
- [ ] Keep exact r23 reconciliation for transient transport errors; test
  physical reset separately from CRC errors and lost ACKs.

The forward pin plan is in `ext_forward_plan.h`. Keep EXT18/22/24/26 as
four return lanes. Forward lane IDs are independent of GPIO numbers; keep
legacy bits 0..3 (EXT2/4/6/8), reserve bits 4..11 for new contacts. Use a
16-bit logical mask, not the old nibble or an 8-bit mask. The following
are candidate assignments, not an instruction to bridge all contacts
between different board types or enable outputs before qualification.

| EXT | M1 HOST TX | M2 HOST TX (future) | M2 test SLAVE RX |
| --- | --- | --- | --- |
| 2 | GP14 | GP20 | GP20 |
| 4 | GP15 | GP21 | GP21 |
| 6 | GP16 | GP26 | GP26 |
| 8 | GP17 | GP27 | GP27 |
| 10 | GP18 | GP0 | GP0 (temporary; target QMI CS1 conflict) |
| 12 | GP19 (B only) | GP1 | GP1 |
| 14 | GP20 | - | TBD |
| 16 | GP21 | - | TBD |
| 15 | - | GP28 | GP28 |
| 25 | - | GP8 (B only) | GP8 (B only) |
| 28 | GP29 | - | TBD |
| 23 | TBD | - | TBD |

EXT23 is reserved as requested, but the wiring sheet labels it SND L,
not GP23 (GP23 is EXT36 on M1). No GPIO assigned until clarified.
On M1 RP2350A exclude EXT12 before configuring pins (QMI CS GP19).
On M2 RP2350A exclude EXT25 before configuring pins (QMI CS GP8), both
for a future HOST and for the test SLAVE. M1/M2 B uses GP47 QMI CS.
The target board must not reuse GP0 for RX while it is QMI CS1.
Old SPI PSRAM, PS/2, audio and ADC wiring must not drive candidate lines.
M1 EXT15 is GND and EXT16 is 3V3 on M2: never connect those mismatched
contacts as a data lane on the M1/M2 bench. Other unmatched lines remain
unconnected. No M2 HOST build is enabled by this pin plan.

- [x] Define the role/package pin plan and test all logical mask subsets.
- [x] Extended discovery: listen on all mapped SLAVE inputs (GP20/21/26/27,
  GP0/1, GP28 and GP8 only on B), negotiate the connected bench subset,
  preserve EXT8/EXT18 as discovery references and legacy fallback.
  Qualify with normal HELLO/ECHO/RPC; no separate training phase.
- [x] M1/M2 bench: operational 4+4, 5+4 and 6+4 verified with r24.
  PIO GPIO base 0 and IN_BASE 20 sample GP20..31,0..3 with IN PINS,16.
  Keep 501 KiB SRAM VRAM and both JIT arena sizes unchanged.
- [x] Compare actual goodput on the temporary bench: r24 4+4/48 MBd
  is faster than 5+4 or 6+4/32 MBd. Preserve the 4+4 fast path.
  No return widening at this stage.
- [ ] Final board: assign RX GPIO for EXT14/16/28/23, revisit GP0, and
  qualify all available forward lines for each supported HOST profile.
  The complete M2 B RX pool additionally needs GP8 (e.g. 24- or 32-bit
  sample window). Check PIO instruction memory, DMA and linker budgets.

## Stage 11.6b: r24 operational forward extension

Replace the separate GPIO trainer with the normal 60/48/32 MBd discovery
and actual RPC traffic. Both peers must run r24. Discovery probes the
M1-M2 forward pool (EXT2/4/6/8/10/12); EXT12 is excluded on M1 A.
SLAVE observes all mapped input pins including GP28 and GP8 (B only),
but selects only the safe M1-M2 bench subset. Future M1/M2 profiles
remain in ext_forward_plan.h. Do not connect M1 EXT16 to M2 3V3.
The reply contains three 16-bit masks and CRC16; the return data path
is unchanged. Selection scores the actual byte/pair framing goodput.
HELLO/ECHO and CRC remain the existing operational qualification.
Four or more selected forward lines carry 16-bit frames. Legacy mask F
keeps its original one-word RX fast path. A mixed 4/5/6 mask uses one
8-bit-sample TX word and two 16-bit-sample RX words; the second RX word
is committed only after STOP. Six lanes use three data symbols, five
use four. Both fit the existing finite DMA reservation; no VRAM or JIT
arena change. For fewer than four selected lines, retain the validated
legacy subset. Failed qualification falls back through rates, then the
legacy 4/2/1 lane groups. No new trainer, RPC or service handshake.

Build with EXT_HOST_BENCH=ON for the standalone HOST benchmark; use the
existing SLAVE switch on the other build. Disable EXT_HOST_BENCH for
normal emulator HOST. RPC_HOST_DMA_TX remains available for legacy masks;
the extended path uses CPU TX. Native codec tests are in
`tests/test_ext_forward_link.c`; bench hardware UAT passed.

## r25: bounded qualification retries and forward RX phase

UAT r24: 4+4 at 48 MBd and 5+4/6+4 at 32 MBd passed; both extended
masks failed at 48 MBd with S12 (STOP check). Give each baud three
qualification attempts at the detected return width, then three at
EXT18 only before excluding that baud. Do not spend the budget on an
unanswered discovery. On the extended forward path, rotate the sample
phase by 0/-1/+1 PIO clocks; retain the successful phase for reconnect.
The existing POLL suffix requests the phase, and the CRC-protected
reply confirms it. No new trainer, additional RPC or guest replay.
Legacy RX timing and the return data path are unchanged. Benchmark
reports PH0/PH1/PH2 (nominal/early/late on extended masks). Update both
peers to r25. The 200 ms resume expiry measures unanswered discovery,
not time spent on a failed qualification.

UAT 2026-12-09 (r25, 0c14773): 6+4, mask 3F/F, 32 MBd, PH0, ERR 12,
C1 R0 E00, handshake 1524 us. RPC 994038 B/s, ECHO 4325237 B/s,
WRITE 3405704 B/s, READ 3795066 B/s. The additional attempts and phase
sweep did not improve the negotiated speed over r24. No runtime error
was reported in the captured benchmark round.

### TODO: final coprocessor PCB only

- [ ] Requalify the extended bus at 48/60 MBd on the final dedicated PCB
  before further physical-layer speed/phase/slew tuning. The temporary
  M1/M2 bench retains unrelated peripheral circuitry on reused GPIOs.
  PS/2 mouse Zener loading on M2 GP0/1 (EXT10/12) is a suspected cause,
  not an established diagnosis. Assess the actual signal integrity and
  loading on the final circuit before attributing failures to the PIO.
  Repeat the 4/5/6 and final-width comparisons on the new hardware.
  Preserve r25 retries and fallback; do not spend further tuning effort
  on the temporary bench. Software-level RPC/bulk/DMA/CRC efficiency
  and correctness work may proceed independently of this deferral.

## TODO: deferred performance work

- [ ] PM32 SRAM JIT arena: replace the two fixed L1 slots with dynamic
  variable-size region placement, using the RM16 L1 implementation as a
  reference. Store native code and its source snapshot together; retain
  the existing RM16/PM32 arena ownership and invalidation rules. Reuse or
  evict regions only at safe outer dispatch boundaries, with correct link
  invalidation and instruction synchronization. Measure SRAM occupancy,
  hit rate, evictions and promotion cost with protected-mode workloads.
  Keep the existing PSRAM arena sizes unchanged; no local graphics mirror.
- [ ] Prioritize large VRAM arrays: raise RPC payload from 128 toward 248
  bytes (245 bytes of write data), after checking the real linker map.
  Current u8 wire reply length limits universal payload to 251 bytes.
  Straight enlargement to 248 costs 720 additional bytes on SLAVE
  (480 RX DMA + 240 request/reply buffers); keep 501 KiB SRAM VRAM.
- [ ] Investigate bulk/streaming VRAM operations and fewer acknowledgements
  and DMA re-arms, with CRC validation before side effects and explicit
  partial-transfer semantics.
- [ ] Reduce per-word RX DMA checks only with equivalent error/STOP,
  timeout, bounds and ordering guarantees; optimize CRC16 per pair/block.
- [ ] Tune pair/block crossover for short RPC only after bulk traffic.
- [ ] Reconsider HOST DMA TX against the optimized CPU TX baseline;
  no SLAVE TX DMA buffer without a measured benefit and memory budget.
- [ ] Keep physical 16-bit frames. r17 32-bit forward trial regressed
  throughput and had a CRC error at 48 MBd; revisit only with a better
  RX implementation. Defer EXT6 loading at 60 MBd and physical-layer
  slew/phase tuning to the final coprocessor PCB; FAST slew trial r15
  lost the link and was reverted in r16.
- [ ] `tools/fast16_test/run.sh --jit32 700 3` finds one difference: program
  40000275 after 40000274 (`fast16_test-jit32 2 40000274`). With the x87 set to
  24 bits (control word 007Fh) a result of fast32 with traces differs from
  XRIP's in its last bit: 436B9CF7h, not 436B9CF8h.
- [ ] XLAT: tools/xlat_test with XLAT_KEEP=1, programs 2500, first seed 20000:
  seed 22213 (9B DE E7, an x87 form that fpu.c refuses) ends with another
  register and other memory than the reference.

## TODO: review findings (EXT HOST/SLAVE)

- [ ] `CMakeLists.txt` hard-codes `set(SLAVE OFF)`, which forces `HOST ON`
  and shadows any `-DSLAVE=ON` from the cache: the standalone firmware
  (no EXT, Z2 default) cannot be configured from this branch at all, and
  every build requires BOARD=M1. Restore a cache option (default: neither
  HOST nor SLAVE) before merging into main.
- [ ] HOST without a reachable SLAVE: the first synchronous VGA RPC of
  the BIOS mode set now waits for the SLAVE with the local "EXT VGA"
  plaque instead of stopping. Still to decide: a fallback (local
  text-only display with graphics modes refused) or document that HOST
  firmware needs the SLAVE.
- [ ] To verify on the boards: a lost SLAVE no longer stops the HOST.
  `wait_queue()`, `ext_host_wait_background()` and `ext_host_sync()` wait
  without a deadline; after 10 s `ext_host_link_waiting()` shows the
  local "EXT VGA" plaque, removed when the RPC completes. A SLAVE that
  rebooted (`SESSION_QUERY` r[0]==0) gets a new session and the HOST's
  register state (`ext_host_vga_restore_step()`: misc, SR, CRTC, GR, AR,
  DAC, indices, DISPI), then the pending operation again; the VRAM
  contents (a text-mode font included) come back only as the guest
  redraws them.
- [ ] To verify on the boards: fatal boot errors (`boot_halt_func()`,
  `wait_for_sd_card_func()`) are copied to the SLAVE once it is
  connected (`osd_fault_mirror_remote()`); guest faults stay local only.
- [ ] To verify on the boards: the SLAVE restarts through the watchdog
  (back to the boot picture) when, after a HOST has changed the display,
  no HOST discovery has started for 2 s (`HOST_LOST_US`).
- [ ] Ctrl+Alt+Del on the HOST PS/2 keyboard is consumed in
  `key_handler()` and calls `watchdog_reboot()`: the guest never receives
  it, so DOS warm reboot (and programs that trap it) no longer work. The
  USB HID keyboard path has no such interception, so the behaviour depends
  on the keyboard. Prefer a distinct emergency combination, or reboot only
  while Core 0 is blocked in an RPC wait.
- [ ] `dos_video_get_buffer()` returns NULL/0 on HOST. Native DOS API
  clients that still draw through the raw framebuffer pointer instead of
  the new raw VRAM API (table slot 123) silently lose output. Audit the
  native apps/ports and fail visibly where the pointer is required.
- [ ] Text staging (`stage_text`) keeps one 4 KiB window; every write
  outside it forces a full synchronous flush. Programs that alternate
  between text pages (page 0 at B800:0000, page 1 at B800:1000) pay a
  flush per window change. Measure; consider two windows or per-page
  dirty maps.
- [ ] `vga_bios_baner()` (HOST) builds `cells[160]` but initializes only
  `cols` cells and always sends 160 bytes: correct only for 80 columns.
  Initialize the whole array or send `cols * 2` bytes.
- [ ] `bios_10h_load_font_block()` (HOST) writes groups of up to three
  glyphs contiguously from `first_char + i`. When `first_char + count`
  exceeds 256 a group crosses character 255 into the next 8 KiB font
  block, unlike the byte loop, which wraps to character 0. Split groups
  at the 255 -> 0 boundary.

## TODO: CGA graphics modes in the native INT 10h

- [x] AH=0Eh (teletype) in modes 04h/05h/06h writes character/attribute
  pairs into B800 as in text mode, producing pixel garbage; scrolling is
  the text-mode row copy. DOS output (INT 21h -> INT 10h/0Eh) in CGA games
  is affected. Reuse the AH=09h glyph path (8x8 font, foreground in BL)
  and scroll by 8 scanlines in both interleaved halves (0000h/2000h).
- [x] AH=0Ah returns CF=1 in graphics modes; it needs the same glyph path
  without attribute changes.
- [x] AH=0Bh BH=00h stores raw BL into 0040:0066 and drops the palette bit
  (bit 5) set by BH=01h. Keep the CGA color-select layout.
- [x] AH=06h/07h return CF=1 in modes 04h/05h/06h. Scroll the cell window
  by 8 scanlines per row; BH is the raw fill byte.
- [x] AH=00h writes 0000h to 0040:0066 for every mode. The IBM BIOS stores
  the 3D9h value it programs: 30h for modes 00h-05h, 3Fh for mode 06h.
- [x] AH=08h returns CF=1 in graphics modes (the IBM BIOS matches the cell
  against the 8x8 font). Rarely used.
- [x] AH=0Ch/0Dh in modes 04h/05h pass the renderer's internal odd/even
  offset to write86() as a guest address, and mode 06h passes offset*4:
  the pixel lands elsewhere or is dropped. Paratrooper draws its bullets
  with AH=0Ch.
- [x] AH=09h/0Ah/0Eh read characters 80h..FFh through INT 1Fh, but the
  vector points at the generic native entry stub: stub code is drawn as
  glyphs. POST sets INT 1Fh to the upper half of the ROM 8x8 font.

## TODO: text and pixels in EGA/VGA graphics modes (native INT 10h)

- [x] AH=09h/0Ah return CF=1 and AH=0Eh writes character/attribute pairs
  to B800 in modes 0Dh-13h, so BIOS and DOS text is invisible there
  (DOS error messages and prompts of programs that stay in a graphics
  mode). AH=06h/07h return CF=1 as well. Needs a planar glyph path
  (8x8/8x14/8x16 by 0040:0085) and a 256-color path for mode 13h.
- [x] AH=0Ch/0Dh reject y >= 25 (30 in modes 11h/12h): the limit is taken
  from the text row count, not from the scanline count.
- [x] AH=0Ch/0Dh in the planar modes address A000 as offset*4 + plane and
  write each plane byte through write86(): with all planes enabled every
  write lands in four planes at the wrong offset. Use write mode 2 with
  the bit mask; save and restore the caller's Sequencer/GC registers.
- [x] AX=1121h..1124h load the table into font RAM (plane 2, pixel data
  in a graphics mode) and rewrite CRTC register 09h. They only set INT
  43h, 0040:0084 and 0040:0085 (SeaBIOS load_gfx_font).
- [x] INT 43h points at the generic native entry stub. Mode set points it
  at the ROM font of the mode; AX=1130h BH=00h/01h return the INT 1Fh and
  INT 43h vectors instead of the ROM 8x16 table.
- [x] AH=05h rejects every page but 0 in graphics modes and programs the
  CRTC start address as offset/2, which is right for text only. 0040:004E
  (page offset) is never updated.
- [ ] EXT HOST: the graphics scroll (AH=06h/07h, teletype) and AH=08h read
  video memory byte by byte, one synchronous RPC per byte. Move rows with
  ext_host_vga_read_bytes()/ext_host_vga_write_bytes(); the planar latch
  copy needs a plane-by-plane variant there.
- [ ] AH=13h does not interpret CR/LF/BS/BEL and does not scroll, in text
  and graphics modes alike. SeaBIOS handle_1013 sends every character
  through the teletype path.
- [ ] AH=0Fh returns 0040:0049 in AL without bit 7 of 0040:0087 (the
  no-clear flag of the last mode set).
- [ ] AX=1130h BH=05h/07h return the plain 8x14/8x16 tables. The alternate
  9-dot tables have another layout: character code, glyph, ..., 00h.
- [ ] VBE modes keep 13h in 0040:0049 with another geometry, so the text
  and pixel services are disabled there. They need the DISPI stride and
  bank to draw.
- [ ] The ROM 8x16 font is CP866, the ROM 8x8 and 8x14 fonts are CP437:
  text in 8- and 14-line cells (CGA modes, 0Dh/0Eh/10h/13h, 80x50 text)
  shows CP437 symbols for 80h..FFh instead of Cyrillic.

## TODO: native shell (FCOM)

- [x] INT 23h is installed once, in fcom_process_main(). Process
  termination restores it from the child's PSP (0Eh), so a child that
  damages its own PSP leaves a broken vector behind: PARA.EXE
  (Paratrooper) writes a word to PSP:0010h at startup, and after it
  exits the next Ctrl-C at the prompt jumps to a garbage segment.
  MS-DOS COMMAND.COM re-installs INT 22h/23h/24h after every program
  (SETVECT); do the same after each external command returns.
- [x] INT 24h is restored from the child's PSP (12h) in the same way and
  the shell has no handler of its own to put back. Keep the vector that
  was in force before EXEC and restore it after the child returns.

## TODO: equipment word and adapter detection

- [x] 0040:0010 bits 5-4 are 10b again (80x25 color), as every VGA BIOS
  leaves them; Paratrooper refuses to start with anything else. The
  earlier 00b was a workaround for Norton SI (NU 6.0), which then waited
  for a 3DAh retrace per word written. Re-run on 1.40 with 10b: SI is
  normal, no artifacts.

## TODO: PIT/PIC

- [ ] `i8259_withdraw_irq()` clears IRR but leaves the CPU interrupt line
  raised. After CLI, a mode-0 reprogram of PIT channel 0 and STI, the next
  INTA finds no request and delivers a spurious IRQ7 (INT 0Fh). With a
  Sound Blaster on IRQ7 its handler runs once more and sends an extra EOI.
  On a real 8259 with IF=0 the INT output simply drops. Lower the line
  (through the same XRIP/NVIC bridge as `cpu_raise_irq`) when
  `pic_get_irq(master) < 0` after the withdrawal.
- [ ] `i8259_irq1_epoch()` reads the master ISR only, so with AEOI the
  epoch is always 0 and the IRQ1 scan-code replay for chained INT 09h
  handlers is disabled. Rare under DOS; document or track the epoch per
  INTA.

## TODO: XT mode

- [ ] Port 62h: SW1 bit 0 (PB3=0) is always 0. 5150-compatible BIOSes read
  it as "IPL floppy drives present" and may fall back to ROM BASIC or
  "no boot device". Set it when the FDC is present, after checking with
  the XT BIOS images in use (GLaBIOS, Super PC/Turbo XT).

## TODO: video output

- [ ] `font_8x8` (drivers/vga/font8x8.c) is a plain `const` array in flash
  but is read per glyph scanline by `render_text_line()` (VGA ISR) and
  `render_text_line_to()` (HDMI) for CGA text. `font_8x16` lives in
  `.data` for this reason. Moving it costs 2 KiB SRAM: coordinate with
  the SRAM budget of each build (or reuse an existing RAM font copy).
- [ ] Hercules in physical 720x480 (`video=HERCULES`): to verify on
  monitors, HDMI and VGA. An analog monitor may take 31 kHz / 60 Hz with
  negative syncs for 640x480 and sample 640 columns; the standard 720x400
  at 70 Hz would avoid that.
- [ ] INT 33h draws no pointer in Hercules graphics. The Microsoft driver
  does when the program writes 6 (page 0) or 5 (page 1) to 0040:0049.
- [x] TGA (`video=TGA`) works on hardware. In the modes 640 dots wide PIO
  HDMI approximates pairs of color 11 with 12-15, as it does for the EGA.
- [ ] TGA: 640x200x16 of the Tandy 1000 SL/TL (array registers 5 and 8) is
  not there, and INT 33h draws no pointer in modes 04h-06h and 08h-0Ah.
- [ ] TGA: the video RAM is not part of the 640 KiB. Games that draw into
  the page at the top of conventional RAM (int 12h size and up) show
  nothing.
- [ ] EXT HOST/SLAVE has no Hercules and no TGA profile.

## TODO: modem on COM1 (USB-UART bridge, ZiModem on an ESP32)

- [x] COM1 is a 16550A at the guest's end of a byte channel. The USB
  interrupt runs the bridge's bulk endpoints (`usbserial.c`), received
  bytes wait in a 16 KB ring at the top of PSRAM, and nothing gets lost
  while the guest works on the disk.
- [ ] To verify on hardware: PPP at 115200 (EPPPDD and mTCP: HTGET, FTP of
  a few megabytes each way, with disk activity), the bridge behind a hub
  and plugged in later, the ESP32 flasher, a terminal that uses INT 14h,
  EMS on a 4 MB board with the modem on.
- [ ] ZiModem before the change of its PPP header drops full-size packets:
  it sends FF 03 00 21 although EPPPDD asked for the short header, and
  EPPPDD has no room for more than 1503 bytes. `mtu 1496` in MTCP.CFG
  avoids that.
- [ ] Nothing here can stop the ESP32: the bridge's RTS is its reset. A
  sender faster than the guest for longer than 16 KB of data loses bytes.
- [x] The shell's `WIFI` command joins a network and starts a packet driver
  at INT 60h (`netdrv.c`). It speaks PPP with the modem past COM1, at
  230400 baud by default, and answers ARP and DHCP itself. It takes no DOS
  memory.
- [x] Verified on hardware with a CH340: `WIFI` with and without a stored
  network, after a cold start and after a reset of the machine; 230400
  baud; DHCP, FTP and HTGET; `WIFI OFF` and then a terminal on COM1; the
  public DNS server 1.1.1.1 when the router does not answer.
- [ ] To verify on hardware: the second try at joining a network (a weak
  signal); 230400 baud through a CP2102 and an FT232; the driver under
  EMM386 and in a DOS box of Windows.
- [x] ZiModem 4.0.3.4 tells the DNS server that the router gave it (IPCP
  options 129 and 131, RFC 1877), and `WIFI` asks that one first. With an
  older version `WIFI` tries the first and the last address of the network.
  1.1.1.1 and 8.8.8.8 are the fallback in both cases.
- [x] ZiModem 4.0.3.4 answers an LCP echo (the codes are 9 and 10, it had 8
  and 9). `WIFI` still tests the link with an IPCP request: that works with
  older versions, too, and tells whether the modem has lost the Wi-Fi.
- [x] Verified on hardware: `WIFI` with ZiModem 4.0.3.4.
- [x] `WIFI /T`, also `WIFI ON /T`, sets the DOS clock: SNTP to pool.ntp.org,
  the time zone from `TZ` (`timezone.c`). Without `/T` the clock stays as it
  is. Verified on hardware.
- [x] The shell's `PING` and `WGET` need no DOS program. `WGET` takes HTTPS,
  too: ZiModem leaves PPP, opens the TLS connection itself (`ATCS`) and hands
  the data over in packets with a CRC-8 that are asked for one by one. About
  20 KB/s at 230400 baud. DOS programs have no network in that time.
- [x] Verified on hardware: `PING` and `WGET`.
- [x] `WEB` is a text browser (`web.c`, gzip in `inflate.c`) on top of `WGET`'s
  way through the modem. A page is laid out for 80 columns while it arrives.
  It is in the memory for XMS, up to 1 MB of it, which is free again when
  `WEB` ends.
- [x] Verified on hardware: `WEB` with a Russian page.
- [ ] To verify on hardware: a form in `WEB` (the search on the first page),
  saving a file, ESC while a page loads, and mTCP after `WEB`.
- [ ] `WEB` has no cookies, so it stays logged out everywhere, and it takes no
  host names with other letters than Latin ones.
- [x] What `WGET` and `WEB` consist of is open to programs: slot 126 of the
  table, `apps/api/dos_net.h`, API version 27.
- [x] WinWeb (`apps/winapps/winweb`), a graphical browser for WINN, uses it.
- [x] Verified on hardware: WinWeb with pages of the Internet.
- [x] WinWeb takes style sheets (`style.c`, `layout.c`) and runs scripts
  (`script.c`, `prelude.js`). The JavaScript engine is QuickJS-ng in the upper
  flash block (383 KB), open to programs: slot 127 of the table,
  `apps/api/dos_js.h`, API version 28. Run on the host build: test pages
  compared with Chromium, copies of pypi.org and nodejs.org (Next.js), random
  changes of the tree under AddressSanitizer, little memory.
- [x] Verified on hardware: pages with style sheets and scripts.
- [x] WinWeb draws SVG (`svg.c`), background pictures, gradients, rounded
  corners and opacity. Run on the host build: the pages of murmulator.ru,
  pypi.org and nodejs.org compared with Chromium element by element (place
  and size), random pages and drawings under AddressSanitizer, little memory.
- [x] Verified on hardware: murmulator.ru in WinWeb.
- [x] WinWeb's status line shows the file, the server and the seconds of
  waiting, the percent of a download, of the layout and of a picture. A server
  that is silent is given up (30 s for the answer, 20 s for more data), a file
  that cannot fit is refused by its length. Run on the host build with a
  server that is silent, a file that is cut off, and files that are too large.
- [x] Verified on hardware: the status line and the time limits of WinWeb.
- [x] The files of one server come through one connection (`netdrv.c`, for
  `WEB` and programs with the network API): the modem stays connected after an
  answer, the next request to the same server goes there. If the server has
  closed it, the request is sent again through a new one. The 44 requests of
  the first page of murmulator.ru need 15 connections. Run on the host with
  the code of ZiModem's command mode: servers that close, say 408 or nothing,
  damaged bytes on the line, ESC at any moment.
- [x] Verified on hardware: WinWeb and `WEB` with one connection for the files
  of a server.
- [x] WinWeb keeps style sheets, scripts and pictures on the disk for the
  next time (`cache.c`: `WEBCACHE` in the Windows directory, 8 MB), as long
  as the servers allow it, and asks them then whether a file has changed.
- [x] Verified on hardware: the files that WinWeb keeps on the disk.
- [x] WinWeb lets the page on display go before it makes the next one: with
  little memory a link said "There is not enough memory for this page",
  though the same page opened as the first one.
- [x] Verified on hardware: from murmulator.ru by its links to other pages.
- [x] `WEB`: a text field takes letters as soon as it is gone to; the arrows
  and Shift+Tab go back to the link or field before, Backspace and F8 to the
  page before and forward again; the mouse (INT 33h) for links, fields,
  scrolling and the keys in the first and the last line.
- [x] WinWeb by the keyboard: the address (F6, Alt+D), Tab from there to the
  page and around, F4 for text fields, the Menu key.
- [x] WinWeb draws only the parts of the page that look different, through a
  bitmap in memory: while murmulator.ru is loaded, 9 times instead of 23.
- [x] Verified on hardware: the mouse and the fields of `WEB`; WinWeb's keys
  and that nothing flickers while a page is loaded.
- [x] WinWeb shows frames (`<iframe>`, `<frameset>`): pages with styles, scripts
  and a window of their own, `postMessage()` between them; the compiled code of
  a script is there once for all of them.
- [x] White pages with "Done." in WinWeb since it has frames: after a page whose
  script had asked for something, WinWeb dropped each next page behind its first
  packet, as if it was the answer to that script. A page that has not come to its
  end is called so in the status line now.
- [x] The JavaScript engine wrote outside its blocks when the memory ended while
  it compiled a script, which could damage the heap of WINN.
- [x] WinWeb gives up what it keeps for later (texts, pictures, copies of pages)
  when memory is missing. If that is not enough, it shows the page without
  scripts, then without style sheets, and the status line says so.
- [ ] Verify on hardware: Google's search and murmulator.ru after it.
- [ ] Verify on hardware: frames, how much memory is left with several of them.
- [x] WinWeb says "Done." when the scripts of the page have run, not before
  them; the text of a script or style sheet is there once while it is read, not
  twice, and one without room for it is told of.
- [ ] reCAPTCHA in WinWeb: tried on the bench with Google's scripts and its public
  test key. The box is drawn, but that takes 11.3 MB, WINN included (the
  compiler of the engine has 6.6 MB at its peak for the script of 890 KB; 3 MB
  stay, 1 MB of them the text of each function, kept with each function around
  it once more), more than the PSRAM has. The box does not answer either: the
  script wants a `Worker`, and starts over if it is not ready in 20 seconds.
  Google's version of it without scripts is no longer there.
- [ ] WinWeb has no canvas, no WebP, no fonts of the network, no shadows;
  `localStorage` is forgotten when it ends. A page's files come one after
  another.

## TODO: OSD

- [x] Restore Disk Manager navigation and Select/Eject hints in USB DEVICE
  mode on a separate line above the Esc/auto-exit hint (11.4c).

## TODO: WINN programs, codecs and Win32s

- [x] The Menu key: it did not leave the keyboard drivers (USB, PS/2) at all.
  A window gets WM_CONTEXTMENU for it, an edit control shows Undo, Cut, Copy,
  Paste, Delete and Select All.
- [x] A scroll bar is drawn only if its range or position has changed.
- [x] Verified on hardware: the Menu key of a USB and of a PS/2 keyboard.
- [x] Win16 and Win32 programs under WINN run in the fast interpreters
  (ring 3, IOPL 0) with the traces; JITMODE shows their statistics.
- [ ] Try on a board: API calls without a gateway in guest code, segment
  registers, far transfers and the x87 of Win16 code inside fast16
  (docs/FDOS-JIT-architecture.md, 81). WINN and the firmware must both be
  new; JITMODE after Delphi's start shows what is left of XRIP.
- [x] Traces for 16-bit protected mode (81.1): Win16 code has them, too. WINN
  tells the firmware of what it writes into the guest's memory (INT 2Fh
  AX=E30Dh BX=4).
- [ ] Try them on a board, WINN and the firmware both new: CHESS.EXE and
  GOMOKU.EXE of the Mind Games pack (a move of the computer), Delphi's start
  and a project compiled in it. JITMODE after that: the share of the traces,
  how many were made, evicted and killed.
- [ ] Delphi's start gains little by traces (4 %): most of its code runs once.
  What is left there is the interpreter itself, segment loads, far transfers.
- [x] System sounds, the ACM's sound formats (ADPCM, GSM, A-law, u-law),
  Cinepak.
- [x] Win32s' functions (Unicode, file mappings, named objects, serial
  ports, resources by language, printers) and Windows 3.1's list box, combo
  box and edit control.
- [ ] Try the above on a board: so far only the host build, the XRIP core
  under qemu-arm and the ARM builds were run.
- [x] Indeo 3 (IV31, IV32) and other codecs by Windows' own drivers
  (IR32.DLL, SYSTEM.INI's VIDC.xxxx), run on the emulated 386.
- [ ] Try Intel's IR32.DLL itself: so far only a codec made for the tests
  (`OWVIDC.DRV`) was run. How fast it is on a board.
- [ ] Try the faster start of a Win16 program and a film with its sound on
  a board (CCHESS.EXE of the Mind Games pack): SBWAVE by the 8237's count,
  a DIB's palette converted once, the NE loader's reads by 2 KB.
- [ ] Try on a board, while a Win16 program loads (CCHESS.EXE after its
  film): the window minimized, maximized, moved and sized, its system menu
  (not only as the loading ends), the pointer's smoothness, a click made
  between two polls, sound during file reads (now by 4 KB pieces,
  `dos_set_io_service()`).
- [x] A setup program that makes its group by DDE under PROG98 (Mind Games
  from the CD, on a board); the CD-ROM as such in File Manager and My
  Computer, no letters without a drive (needs the firmware's DOS of the same
  version).
- [ ] Try the same setup program under the Program Manager on a board.
- [x] Delphi 1.0 on a board: it installs and starts without errors
  (EXPTDEMO.DLL, for which there was no memory, too).
- [ ] Try on a board: a project of Delphi's compiled and run (it needs some
  0.7 MB more than its start), BDECFG.EXE.
- [ ] Delphi's own debugger (Options, Environment, Integrated debugging: on
  by default): TOOLHELP tells no task's start, modules or end
  (NotifyRegister), no breakpoints (InterruptRegister), no stack
  (TaskSetCSIP, StackTraceFirst ...). Run says "Error creating process", the
  program runs all the same; with the debugging switched off it does not.
- [ ] Try Myst's installer on a board once more: "You need rights to create
  this directory" came of its trial file, which it reads back through the
  handle that made it; on a board that handle was for writing only. In the
  host test it now runs to its end, the group and both icons there.
- [ ] Myst itself does not start: its memory manager takes only selectors of
  an LDT (bit 2 set, as all of a program's are in Windows 3.1), WINN's are
  the GDT's ("Error 154 initializing memory manager"). It wants 4 MB free by
  GetFreeSpace as well, and QuickTime for Windows (QTIM.DLL) comes after.
- [ ] A DOS program in a window: WINN gives it the whole screen
  (`win_dos_exec`), and Windows waits until it ends. Alt+Enter, a console
  window (COMMAND.COM, JITMODE) beside others, its text marked and copied.
- [ ] WINN and its modules as code for the Cortex-M33 (they were built for a
  Cortex-M0+) and the screen written past the XIP cache: on a board WIN,
  WINN, the File Manager and OWSPEED start, the rest is to be tried. OWSPEED
  at 800x600x16, before and after: boxes 576 and 1032/s, texts 1033 and
  1077, bitmaps 377 and 584, API calls 8209 and 10727, messages 1887 and
  2289.
- [x] Descriptor tables in upper memory (DOS=UMB) for fast16's segment loads
  and its traces: until then no Win16 program had either. On a board, before
  and after: registers 9.46 and 34.65 MIPS, LES 1.85 and 15.53, far calls
  1.91 and 13.92, memory within 4 KB 6.44 and 27.79, sieve 43 and 126/s.
- [x] Calls of WINN that keep to a few KB of the cache, and a Win16 program's
  turns by the clock (docs/FDOS-JIT-architecture.md, 81.2). On a board, before
  and after: API calls 16484 and 59148/s, messages 2679 and 9829, boxes 1005
  and 2802, texts 1027 and 2174, bitmaps 586 and 973, sieve 126 and 518.
- [x] 32-bit instructions (66h) in fast16's traces (81.3). OWSPEED's regs32
  on a board, before and after: 0.80 and 51.6 MIPS.
- [x] No recording of traces that cannot have room (81.4). OWSPEED's Code
  32 KB on a board: from 5.6 to 12.4 MIPS from run to run before, 15.7 after.
- [ ] Traces of 16-bit protected mode: no more than 256, and OWSPEED's Code
  32 KB takes 28 of 33 KB of their SRAM then. A recording costs some 300
  thousand clocks for 48 instructions, by the model mostly cache misses.
- [x] x87 instructions of 16-bit code in fast16 and its traces (81.5).
  OWSPEED's FPU test on a board, before and after: 0.47 and 5.26 MFLOPS.
- [ ] The same in real mode on a board: a DOS program that computes.
- [ ] x87 divisions, comparisons, FXCH and FLD ST(i) of 16-bit code still call
  a C function each.
- [ ] A busy program's menu bar, scroll bars and MDI child windows still
  wait until it looks at its messages.
- [ ] A click on a minimized program's icon does not open its system menu
  (Windows 3.1's does), only Alt+Space.
- [ ] DIBs of 16, 24 and 32 bits: a colour not seen lately is still looked
  up among all 256 of the palette.
- [ ] MSVIDEO.DLL and MSACM.DLL for programs that call them (AVIFile,
  DrawDib, acmStream ...).
- [ ] Win32: COMCTL32, OLE32 and OLEAUT32, WSOCK32, MPR, WINMM's
  CALLBACK_EVENT and wave input, threads.
- [ ] WM_NCCALCSIZE is not sent: a program with a client area of its own
  making gets the plain one.
- [x] A call of WINN's functions from a guest program took about 60 guest
  instructions through the gateway: now a call gate and one OUT.
- [ ] GetScrollRange after SetScrollInfo with a page gives the range less
  the page; TPM_RETURNCMD works in TrackPopupMenuEx only;
  EM_SETWORDBREAKPROC is not called.
