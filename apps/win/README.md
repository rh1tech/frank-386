# Native Windows 3.x API for murm386

An MIT-licensed implementation of the Windows 3.x API (KERNEL, GDI, USER
subset) for native ARM programs. `WIN.COM` loads the adjacent `WINN.EXE`
into the native heap, which uses QSPI PSRAM first. `WINN.EXE` holds
KERNEL, GDI, USER and the built-in drivers, loads driver modules, and runs
applications (separate EZ files) as cooperative tasks, as Windows 3.x does.
The preliminary 386 NE path is available through ordinary `WinExec` and
`WIN PROGRAM.EXE`: a Win16 program of code segments and one data segment
(the small and medium models of Open Watcom, `wcl -bt=windows -l=windows
-ms`/`-mm`) runs on the
emulator's 386 core in 16-bit protected mode with its own GDT, with its
own start-up code: its DGROUP gets the local heap and the stack of its
header, `InitTask` gives it its PSP (the command line), its instance and
nCmdShow, it ends with INT 21h 4Ch (an entry that returns with `RETF` works
too). Each 16-byte import thunk, and INT 21h, calls a common guest PM→RM→PM
gateway; the native callback runs with the original DOS Real Mode CPU
context, so WINN can service keyboard/mouse BIOS calls and cooperative
modal dialogs. After the native call, the same Win16 registers and stack
are resumed; each `RETF imm16` cleans the Win16 PASCAL arguments.

The code is not checked beforehand. It runs in ring 3 (IOPL 0): its
segments are DPL 3, its import thunks call the gateway through a call gate,
INT 21h and the yield vector below reach it through interrupt gates, and
the entry's and a window procedure's return come back through call gates
too; all of them, and every exception, switch to a ring 0 stack its own
16-bit TSS names, out of the program's reach. So a program cannot leave
protected mode, load descriptor tables, CLI, HLT or forge the gateway's
OUT (its IN and OUT WINN makes for it, on the emulated PC's ports: the
interrupt controllers', the timer's rate, the keyboard's are kept, never
the gateway's), and a fault with its own stack gone (SP 0) still has a stack for its
frame. An exception goes through a private IDT back to Real Mode and DOS
and ends the program with the Windows 3.1 "Application Error" message and
the place, `segment:offset`. (The emulated CPU checks no segment limits or
write permissions, nor the DPL of a data segment loaded: within the
first megabyte a program's stores are not confined to its segments.) WINN runs the guest's instructions itself, in bursts of
CPU steps: a program that has run some 260 thousand instructions without
calling the API takes a vector of the same IDT (WINN answers the CPU's
interrupt controller callback with it for one step), whose stub calls the
gateway like an API call: the other tasks get their turn, then the program
goes on where it was. So a program busy computing does not stop the rest
of the system, as it would in Windows 3.1, and one that never returns ends
with Windows. Neither x86 CPU implementation is modified.

A program that loads or computes does not look at its messages, and in
Windows 3.1 its window could not be minimized or moved until it did. Here
USER does that for it (`user/msg.c`, `press_for_busy`): a press on the
caption, the minimize and maximize boxes or the sizing border that waits in
the queue of a program that has not looked there for 250 ms is done in that
program's own turn. The frame is drawn at once; WM_SIZE and WM_MOVE come
through its queue and WM_PAINT when it asks for messages, not into the middle
of its work. The system menu (its box, Alt+Space) is the window's as well: it
opens at once, without the program's WM_INITMENU, and Restore, Move, Size,
Minimize, Maximize and Switch To are done; Close and what the program put
there are posted to it. The menu bar is the program's own: that, the scroll
bars and the windows within its window wait for it, as does a press while it
has the mouse captured (a film that ends with a click). PROG98's taskbar
button of such a window minimizes and restores it the same way, and has its
system menu. The pointer follows the mouse every 5 ms, also between the 4 KB
pieces a file is read by and during a large blit.
A window only moved is copied on the screen, not painted again; so is what a
menu covered, as it closes, unless it changed meanwhile. A menu ends when another
program's window (its message box, say) becomes the active one.

A program can have windows of its own classes (by a name, or an atom's):
`RegisterClass` registers them with a native window procedure that calls the program's (USER's
calls go through a callback entry of the trampoline, into protected mode
and ring 3 and back, nesting as the procedure calls the API in turn), and its
messages, painting and drawing are converted between the Win16 structures
in the guest and the native ones; a message's `lParam` reaches the window
procedure as it is (a native pointer, for the program to hand on to
`DefWindowProc`), but WM_SETTEXT's text and WM_GETTEXT's buffer are lent it
in its own memory. `CallWindowProc` of a native control's procedure (a
subclassed or superclassed list box, say) takes the program's own far
pointers as `SendMessage` does. The title of another program's window
(`GetWindowText`: the taskbar) is read without a message, as in Windows 95.
The tables of its classes, subclassed windows, resources, icons and local
heaps grow as needed. Its resources are read from its file as it asks for them:
menus (`LoadMenu`, the menu of a class), accelerators, strings, dialogs
(made native templates, their dialog procedures its own code as well),
icons and cursors (`LoadIcon`, `LoadCursor`: WINN's 32x32 16-colour icons,
the group's entry closest to that, scaled; 32x32 cursors with their hot
spot), bitmaps (`LoadBitmap`: DIBs of 1, 4, 8 and 24 bits, monochrome or of
the screen's palette); names RC numbered in its RT_NAMETABLE (Windows 3.0),
resources' and types' (Taipei finds its "LAYOUT" so), also where only the
type is given by name (Borland's installer: its script is "INSTALL" of
type "SCR", both numbers in the file). Its icons and the description in its file are those
the Program Manager, Alt+Tab and the Task List show, as an EZ
application's. A class it registers with a native class's procedure
(`GetClassInfo`: a superclass) works as that class.

A self-loading program (NE flag 0800h: Word for Windows 1.x, Excel 2.x)
loads itself, as Windows lets it: WINN loads and relocates its first
segment, the loader (a `SELFLOADHEADER` at its offset 0), and gives each
other segment a selector (up to 1024 segments: Word for Windows 1.0 has
196), nothing more of them is read (on disk they are the loader's, its
own format). The program starts on a stack of its own (64K less 256
bytes); WINN builds its module database (hModule: the NE header and
tables as Windows keeps them, the segment table with handles, the module
references the imported modules' handles), puts KERNEL's `MyAlloc`,
`EntryAddrProc` and `FarSetOwner` into the header, calls `BootApp(hModule,
hFile)` and then `LoadAppSeg(hModule, hFile, n)` for every segment after
the first (the file opened for each), and the handle each answers is that
segment's from then on (`MyAlloc`'s blocks are global ones, in the
segments' own selectors, `GlobalReAlloc` and the rest work on them; DGROUP
gets its local heap and stack added); then it switches to the program's
stack and enters it as any other program. Its `ExitProc` is not called.
`host/mkne_selfload.py` makes `SELFLOAD.EXE` of `OWSEGS.EXE` (201
segments, the program's scrambled on disk, its loader in the script;
`scripts/selfload.txt`). Any other program gets such a database, all its
segments' handles in it, once it asks GetModuleHandle for the module of its
instance (the name's selector 0, its offset the instance).

DOS MZ and COM executables and native FDOS EZ executables can also be launched
through WinExec. They run full screen through FDOS EXEC. A launch from a
native shell starts in the executable's directory. A launch from a
guest Windows program inherits the calling task's working drive and
directories. After the DOS child exits,
WINN leaves its text output visible and waits for a key before restoring
the Windows display, palette and input. WinExec returns after that.
Native DOS executables can use the .EXE, .EZ or .COM extension and require
QSPI PSRAM as when launched from FDOS. For a command without an extension
WinExec tries .EXE first and then .COM in its normal launch directories.

Word for Windows 1.0 (WINWORD.EXE, November 1989) runs so: it starts, asks
for the user's name, opens Document1, takes typing, its menus and dialogs
work. What it counts on, as Windows 2.x and 3.x had it: DGROUP's stack
right after its data, the local heap above it (the initial SP, its own
heap manager grows the segment); global blocks in whole paragraphs
(`GlobalSize`); `GlobalReAlloc(h, 0, GMEM_MOVEABLE)` a discard (WINN keeps
the block: no reloading); `GetModuleHandle("DISPLAY")`, whose bitmaps are
the system's (`OBM_OLD_*` too); Windows 2.x icons and cursors (no groups);
menu texts with `\b` (RC's `\a`: the right column, at a menu bar's start
the item to the right); "Switch To..." in a system menu; up to 32 window
classes; `GetParent` of a child at its `WM_NCDESTROY`;
`GetAsyncKeyState`'s "pressed since" bit. Its own dialogs do not take Esc
yet.

A Win16 program's own DLLs (NE libraries) are loaded with it, from its
directory, the Windows one or its `SYSTEM` (Windows' own NE DLLs, as
CARDS.DLL, are there): those it imports from (by name or ordinal,
and those they import from in turn) as it is loaded, others when it calls
`LoadLibrary`, `GetProcAddress` finding their exports. Their segments get
selectors of the program's own (each program its own copy of a DLL: no
data shared between programs), the exported procedures' prologue gets
their DGROUP (`MOV AX,DGROUP`, as Windows patches it), and their entries
(`LibEntry`: DS their DGROUP, DI their instance, CX their heap's size) are
called before the program's `InitTask` returns, those they need first.
`LocalAlloc` and the rest work in the caller's DS's heap (the program's
DGROUP, a DLL's, or a global block's, as `LocalInit` makes it: OLE 2's
libraries keep theirs in blocks); a DLL's instance handle
finds its resources (strings, menus, dialogs, icons, bitmaps). A DLL
stays until its program ends (`FreeLibrary` frees nothing); `WEP` is not
called. A program can have 32 DLLs, with 256 segments together (Delphi 1.0:
14 DLLs, 190 segments), and import 640 different functions with them. A
data segment can be an iterated one (flag 0008h: runs of
repeated bytes). A program that needs a DLL which is not there, or a function one
has not, is named in the message.

A function of Windows' WINN does not have (of KERNEL, USER, GDI and the
rest of WINN's modules, or of Windows' own DLLs WINN has nothing of:
PENWIN, and LZEXPAND, VER, DDEML, MMSYSTEM, COMMDLG, OLECLI, OLESVR, SOUND when their DLL is
not there or has not the function) keeps no
program from loading: as Windows' "undefined dynalink" its call ends the
program, the function named ("PROG.EXE called PENWIN.REGISTERPENAPP, which
WINN does not have yet."). A program may import up to 384 of WINN's functions.

A program's PSP has its DOS environment (2Ch), made before it runs, as
DOS 3 has it: WINN's strings, the count 1, the program's path (a C
startup reads it there, without GetDOSEnvironment, which gives the same
block). LocalReAlloc keeps a block where it is when what follows it is
free, its bytes whether moved or not. A dialog template's menu, or its
class's, is the dialog's (a dialog as a program's main window); its ICON
controls show the program's icons, by name or number (a static control
takes an icon by STM_SETICON as well).

The BIOS's software interrupts a program calls itself (INT 10h, 11h, 12h,
16h, 1Ah) are answered as Windows' DOS extender would: VGA, colour (the
display combination, EGA's information, the mode), the equipment, 640K,
the keyboard's shift state (no keys come this way), the clock (ticks, the
RTC's time and date); nothing is set. INT 13h to 15h and 17h say that
there is no disk, port, extended memory or printer that way. So are DOS's others up to 33h
(the program's IDT has them all): the multiplex INT 2Fh (Windows 3.10 in
enhanced mode, 1600h and 160Ah; the idle calls; MSCDEX's 1500h, 150Bh and
150Ch, asked of the DOS below; no XMS), DPMI
0.9's INT 31h as Windows gives it to a program (descriptors: allocate,
free, a real mode segment's, base, limit, access rights, an alias, get and
set the descriptor, 16- or 32-bit; DOS memory; linear memory; the version, the free memory, the virtual
interrupt flag, locking; the vectors taken and kept by nobody; a real mode
interrupt, 0300h: DOS's, the disks', the multiplex's, VESA's questions go to
the DOS below, but what ends or starts a program; the others are answered as
above; real mode calls and callbacks fail with DPMI's error), the mouse's INT 33h (no DOS
driver: the program has its messages). One above 33h, which nobody
answers, returns with the registers as they were. INT 21h 66h gives or sets DOS's
code page (DOS's own; 866 on the host). A call WINN has not, or refuses, in a
procedure WINN called (a window's, a dialog's) is named as one in the
program's own code is, not a fault.

Windows' own DLLs WINN has: TOOLHELP (`core/ne_guest_sys.c`), and as
native DLLs (see Native DLLs) MMSYSTEM, VER, LZEXPAND, DDEML, COMMDLG, OLECLI,
OLESVR, SOUND. SOUND is
Windows' sound driver with one voice, the PC speaker's: a task opens it,
queues notes (1 to 84, middle C 37, of a length and dots in the voice's
tempo, mode and pitch) and tones (a frequency for clock ticks),
StartSound plays them, StopSound silences them, WaitSoundState waits for
them, CountVoiceNotes counts them; volume, envelopes, noise and
thresholds do nothing (`include/sound.h` for native callers).
OLESVR exposes server and document registration, renaming and revocation
to both Win16 and native callers. Registrations belong to their task.
Revoking a server closes its documents before releasing their resources
and the server itself; a document can revoke itself from its Close
callback, with Release deferred until Close returns.
OLESVR registers each server class as a DDEML service. An
OLE_SERVER_MULTI instance with an open document accepts connections to
that document, leaving System and OLESystem connections to free instances.
An OLE_SERVER_SINGLE instance can serve several documents.
The system topics support discovery and dispatch StdOpenDocument,
StdNewDocument, StdNewFromTemplate, StdEditDocument, StdCloseDocument and StdExit through
the server's methods. A created or registered document is available
as a named topic. A request on that topic resolves the entire document
or the named item through GetObject, copies the GetData result into DDEML,
and releases the object. This covers global-memory formats including
Native, DIB and text. Existing conversations retain their document
identity through rename. A poke on that topic passes a copy of a
global-memory payload to the target object's SetData method.
StdShowItem on the system or document topic calls the object's Show
method. StdDoVerbItem on the document topic passes the verb, visibility
and focus flags to DoVerb. StdCloseDocument closes the document associated
with the topic. An open document conversation keeps working after the
server renames the document.
DDE transport for GDI-object formats, document advises and server request
queues are still pending.
OLECLI's OleCreate uses a running server or launches the registered
StdFileEditing server with /Embedding. It creates a temporary document,
captures its Native data and optional DIB, then closes the temporary
document. The result can be stored as an embedded object. OleActivate
opens a linked document or restores an embedded object's Native data into
a temporary document, then runs the requested verb. OleUpdate refreshes
the cached DIB and, for an open embedded object, its Native data. OleClose
captures changes to an embedded object before closing its temporary
document. Closing a linked object disconnects from the source document.
OLECLI registers client documents and supports OLE 1.0 static raster
and metafile pictures. The Static protocol can paste CF_DIB and
CF_METAFILEPICT, and converts CF_BITMAP when drawing is requested.
Static streams can contain DIB, BITMAP or METAFILEPICT. BITMAP pictures
are normalized to DIB when loaded, and WMF pictures retain their vector
records through drawing, copying and saving. WMF playback also follows
map-mode changes and the metafile's SaveDC/RestoreDC stack. Win16 uses the OLECLI
ordinals and native callers use GetProcAddress with include/ole.h.
StdFileEditing can load linked and embedded OLE 1.0 objects from a
document stream and display cached DIB, BITMAP and WMF pictures. Saving
or cloning these objects retains their wire data, including the link
fields and embedded native bytes. Objects with null or unrenderable
generic previews can be retained without drawing. The generic WMF
format with a boundary-dependent trailer is unsupported. Opening the
source, updating links and editing still require the OLE server protocol.
Clients can read ObjectLink for links and OwnerLink/Native for embeddings
through OleGetData. OleSetData with ObjectLink changes the source of a
link, retaining its cached preview and update preference when saved.
OleObjectConvert can break the link by creating a static copy of the
cached picture.
Clipboard Paste and Paste Link accept OwnerLink/Native and ObjectLink
with standard picture previews. Copy publishes Native before OwnerLink
for embedded objects, and OwnerLink for linked objects. A copy replaces
the OLE formats as a group, leaving unrelated clipboard formats intact.
COMMDLG has
Windows 3.1's common dialogs: Open and Save As, Find and Replace (the
program's FINDREPLACE in their messages, kept up to date), Color (the 48
basic colours, 16 custom ones, a colour defined by hue, saturation and
luminosity or red, green and blue), Font (the faces of the system's raster
and TrueType fonts, the screen's and the "printer's" alike, their styles,
simulated or not, sizes (a TrueType face's Windows' list, 8 to 72), effects
and colour, a sample), Print (the default printer, all, the selection or
pages, copies, to a file; Setup...) and Print Setup (the default printer or
another installed one, its orientation and paper), their DC or IC,
DEVNAMES and DEVMODE (with no printer installed "No default printer", PDERR_NODEFAULTPRN), GetFileTitle, CommDlgExtendedError. The
Open and Save As dialogs have Windows 3.1's drives, Read Only and Help
too. A hook gets each message of its dialog before the dialog does,
WM_INITDIALOG after it (lParam the program's structure), FILEOKSTRING
(nonzero: the dialog stays), LBSELCHSTRING, COLOROKSTRING; the owner
gets HELPMSGSTRING as Help is pressed; SETRGBSTRING and
WM_CHOOSEFONT_GETLOGFONT are the Color's and the Font dialog's. A template
of the program's (a resource of its module, or a block of its memory)
is made with the dialog's own procedure, its controls Windows' ids
(`include/dlgs.h`); Print and Print Setup each have theirs. Native
applications call them as they are (`include/commdlg.h`; a native
caller's hooks, not its templates): WINN loads the DLL for the task at
its first call of one. MMSYSTEM's devices
are its drivers' (Volume below: wave output, MIDI, the master volume, a
mixer; no inputs, no joysticks), sndPlaySound and PlaySound (`snd.c`: a
WAV file, a [sounds] event's, an image in memory; synchronous,
asynchronous, looped; on the wave driver, the device a program opens
stopping it), the
multimedia timer (timeGetTime, timeGetSystemTime, timeGetDevCaps,
timeSetEvent: its procedure is called as the program takes its messages,
as a timer's, as often as its period went by since, ten times at most),
mmio's files (mmioOpen, Read, Write, Seek, Close,
Descend, Ascend, CreateChunk: RIFF files; unbuffered, no I/O procedures
or memory files), for native callers too (`include/mmsystem.h`);
Windows 95's MIDI streams (midiStreamOpen, Out, Property: tempo and time
division, Position in milliseconds or ticks, Pause, Restart, Stop, Close:
MIDIEVENTs played on a midiOut device's timer, tempo events, position
callbacks, SysEx skipped), DriverCallback (a window, a task, a
procedure), DriverProc's defaults, mmTaskSignal and mmTaskBlock,
mmGetCurrentTask, mmTaskYield; mmTaskCreate, mmThreadCreate and
mciLoadCommandResource answer "not supported";
TOOLHELP's TimerCount, MemManInfo and SystemHeapInfo
(the memory as GetFreeSpace has it), TaskFirst, TaskNext,
TaskFindHandle, ModuleFirst, ModuleNext, ModuleFindName and
ModuleFindHandle (WINN's modules), MemoryRead and MemoryWrite,
NotifyRegister (a task's start and end, NFY_STARTTASK and NFY_EXITTASK, told
in that task to every other program that asked, until one returns nonzero: how
WinBench 96 learns that a test's program has ended; the rest of the
notifications are never made) and NotifyUnRegister, InterruptRegister (taken,
never called); the heaps' walks find nothing. VER's GetFileVersionInfo(Size), VerQueryValue, GetFileResource(Size),
VerLanguageName, VerFindFile and VerInstallFile (a copy, expanded by
LZEXPAND's LZCopy); LZEXPAND's files compressed by COMPRESS.EXE ("SZDD"), read expanded
(LZOpenFile finds FILE.TX_ for FILE.TXT, LZInit, LZRead, LZSeek, LZCopy,
CopyLZFile, GetExpandedName), others as they are.

When a program's call returns, a selector in its DS or ES that is no
more (a block the call freed: GlobalFree, FreeResource, ...) is 0, as
Windows' KERNEL makes it.

GetSystemDirectory is the Windows directory's `SYSTEM` when it has one
(the Windows directory itself otherwise); OpenFile (KERNEL's, native
callers' too) looks for a file in the current directory, the Windows one,
then the system one.

The clipboard's data goes between a program's global blocks and WINN's
(SetClipboardData copies the block, which is the clipboard's then and
freed; GetClipboardData gives a copy of its own, freed as the program
closes or empties the clipboard); bitmaps and palettes go as they are.

Floating point (WIN87EM): the coprocessor is the emulator's own, which
WINN turns on when it runs a Win16 program if the configuration has it
off (`[cpu] fpu=0`); it stays on afterwards, for DOS too. GetWinFlags
says there is one, so a program's coprocessor instructions stay as they
are; their OS fixups (which in Windows make them the emulator's
interrupts INT 34h to 3Dh when there is none) change nothing, or, if a
linker left the interrupts in, make them the instructions again.
WIN87EM's `__FPMATH` is a small routine of WINN's in the program's ring 3
code (by BX: initialize, the control word set and got, pop as a long,
the status word, clear, "a coprocessor": others return 0);
`__WinEm87Info` tells its version (3.10), the save area's size (94, FSAVE's)
and a coprocessor there; `__WinEm87Save` and `__WinEm87Restore` are the
coprocessor's FSAVE and FRSTOR into and from the program's buffer (code of
their own in the thunks: the tasks share the coprocessor, as they share
Windows' one).

The functions a program can call: some 330 go the generic way
(`core/ne_sigs.h`, made by `sdk/gen_ne_sigs.py` from the native prototypes:
words, signed words, dwords, strings, buffers with their sizes, RECTs,
POINTs, converted and handed to the function of the native export table);
the rest have code of their own (the table in `core/ne_guest.c`): start-up
(InitTask ...), messages and window procedures, resources, dialogs,
SendMessage and PostMessage (strings for the controls made native),
SetTimer with a procedure of its own, EnumWindows, subclassing
(SetWindowLong GWL_WNDPROC, CallWindowProc), memory (GlobalAlloc: a
selector of its own per block; LocalAlloc: in DGROUP's local heap, which
grows past the stack up to 64K as in Windows: DGROUP moves, its selector
stays; a fixed block's handle its pointer, a moveable one's an entry
holding its pointer, lock count and flags as Windows 3.1 has them, so a
program may read the pointer itself (`*h`, as WRITE.EXE does); LocalLock
counts, LocalReAlloc moves a block (its entry kept up to date) and
discards a moveable one (size 0), LocalFlags, LocalHandle,
LocalHandleDelta), OpenFile, GetDOSEnvironment, KEYBOARD's AnsiToOem,
OemToAnsi (the ...Buff ones), GetKBCodePage, GetKeyboardType, VkKeyScan,
OemKeyScan, MapVirtualKey, GetKeyNameText and ToAscii (the layout in use,
US or Russian), Inquire and the driver's others (doing nothing),
structures (TEXTMETRIC, LOGFONT, LOGPEN, LOGBRUSH, BITMAP), wsprintf,
ExtTextOut, GetTextExtentPoint, TabbedTextOut, GetTabbedTextExtent,
GetTextFace, CreateBitmap(Indirect), Get/SetBitmapBits, GetClassInfo,
_hread/_hwrite (a huge block's selectors each reach to its end, as
Windows' tiled ones: a read crossing 64K goes on into the next); KERNEL's GetModuleHandle, LoadLibrary and GetProcAddress for the
modules WINN has (KERNEL, USER, GDI, KEYBOARD, SHELL, WIN87EM) and its own
DLLs (below), FindResource, LoadResource, LockResource (and GlobalLock) of
a resource's block or of an icon or a cursor (its size, its AND mask and
image, as Windows 3.1 keeps them: Delphi reads its icons so), SizeofResource,
AccessResource (the module's file opened at the resource),
Catch and Throw, GetTempFileName (TF_FORCEDRIVE: `C:~PRE1234.TMP`, in the
drive's current directory, as setups count on), GetWinFlags, WinExec, SetErrorMode,
FatalAppExit and the constants __AHINCR, __AHSHIFT, __WINFLAGS, __0040H
(the BIOS data, to write as well: selector 0040h itself, as Windows has
it; Borland's run-time library writes there without __0040H), __0000H, __A000H, __B000H, __B800H, __C000H,
__D000H, __E000H, __F000H and __ROMBIOS (the first megabyte's segments,
read only); the rest of Windows 3.1's (`core/ne_guest_more.c`):
installable drivers (OpenDriver: a key of SYSTEM.INI's [drivers], or of
the section given, names the driver's DLL and its parameters, or the name
is the file; DRV_LOAD and DRV_ENABLE as its DLL is first opened, DRV_OPEN
with the parameters each time, DRV_CLOSE, DRV_DISABLE and DRV_FREE as the
last of them closes; SendDriverMessage, DefDriverProc, GetDriverInfo,
GetNextDriver, GetDriverModuleHandle), keybd_event and mouse_event (their
arguments the registers: the input as the keyboard's and the mouse's;
GetMouseEventProc), SystemParametersInfo (all of Windows 3.1's actions,
kept in WIN.INI with SPIF_UPDATEINIFILE: the beep, the mouse's
thresholds and speed, the border, the keyboard's speed and delay, the
icons' spacing and titles, the screen saver's time, the grid, the menus'
alignment, the double click's size and time, fast task switching, the
wallpaper and the pattern), SetDeskWallPaper (a .BMP, centred or with
[Desktop] TileWallpaper=1 tiled), LongPtrAdd (the selector's base moved),
GetCodeInfo, GetModuleName, AllocResource, DirectResAlloc,
SetTaskSignalProc, SetLastError and GetLastError, LookupMenuHandle,
GetNextQueueWindow, IconSize, NoHookDosCall; SHELL's RegDeleteKey (its
subkeys too), RegEnumKey, DragQueryPoint, DoEnvironmentSubst,
FindEnvironmentString, ExtractAssociatedIcon and DriveType, KERNEL's
registry functions the same; the network's (WNet*: WN_NOT_SUPPORTED,
WNetGetCaps 0); the debugging, ROM, signal and hook functions of the
kernel and USER answered as a retail Windows 3.1 with nothing of them
does; SwitchStackTo and SwitchStackBack (the caller's frame copied to
the other stack and back, the old SS and BP in the segment's instance
data); GDI's own functions USER calls (SaveVisRgn, RestoreVisRgn,
ExcludeVisRect, IntersectVisRect, OffsetVisRgn, SelectVisRgn,
InquireVisRgn, GetClipRgn, SetDCOrg, SetDCHook, GetDCHook and
SetHookFlags: the hook kept, never called, WINN's USER keeping the DCs'
areas itself; SelectBitmap, GetPhysicalFontHandle, GetSystemIconFont,
GetTextExtentEx); and what Windows 95 added to Win16's KERNEL and USER:
Get(Private)ProfileSectionNames, CreateDirectory, RemoveDirectory,
DeleteFile, GetVersionEx (3.10), the registry's values (RegSetValueEx,
RegQueryValueEx, RegEnumValue, RegDeleteValue: a REG_SZ as it is, other
types `#type:` and hex, in WINNREG.INI), DrawTextEx, LoadImage (a module's
or the system's, or LR_LOADFROMFILE an .ICO, .CUR or .BMP file),
CopyImage, DrawIconEx, GetIconInfo, RegisterClassEx, GetClassInfoEx,
ChildWindowFromPointEx, SetPropEx, GetPropEx, RemovePropEx (32 bits: two
properties), Set/GetWindowContextHelpID, Set/GetMenuContextHelpId,
SetMessageExtraInfo; and more of Windows 95's: KERNEL's GetShortPathName
(DOS names are short already), Get/SetFileAttributes, FindFirstFile,
FindNextFile, FindClose, Get/SetCurrentDirectory, GetDiskFreeSpace,
Get/Write(Private)ProfileSection, Get/WritePrivateProfileStruct (hex
bytes and their sum, as Windows 95 writes them), IsPeFormat; USER's
FindWindowEx, Get/SetForegroundWindow, GetShellWindow, Get/SetScrollInfo
(no proportional thumbs: nPage 0), InsertMenuItem, Get/SetMenuItemInfo,
CheckMenuRadioItem, Get/SetMenuDefaultItem (kept, not drawn bold),
TrackPopupMenuEx, DrawEdge, DrawFrameControl, DrawState (a DST_COMPLEX
procedure called), DrawAnimatedRects (no animation), TileWindows,
CascadeWindows, MessageBoxEx, MessageBoxIndirect,
CreateIconFromResourceEx, LookupIconIdFromDirectoryEx, GetIconID,
CreateCursorIconIndirect, the Load*Handler resource handlers, DestroyIcon32
and the control classes' procedures (EDITWNDPROC, BUTTONWNDPROC ...);
MenuItemFromPoint, GetMenuItemRect, Set/GetWindowRgn answer "none"; GDI's
PolyBezier, PolyBezierTo, Set/GetArcDirection, ExtSelectClipRgn,
GetRegionData, ExtCreateRegion, GetTextCharset, Set/GetLayout (left to
right only), CreateHalftonePalette, EnumFontFamiliesEx (ENUMLOGFONTEX's
script, the character set chosen), GetCharacterPlacement (left to right,
a glyph a character), GetFontLanguageInfo (none), ExtCreatePen (a
cosmetic pen of its style and colour; geometric ones their width),
Get/SetMiterLimit (10), SetMetaRgn (the clip region as it is),
GetRandomRgn (SYSRGN: the DC's visible box); USER's keyboard layouts
(GetKeyboardLayout(List/Name), Load/Activate/UnloadKeyboardLayout: US
English 04090409 and Russian 04190419, WINN's two), BroadcastSystemMessage
(to the top-level windows), Change/EnumDisplaySettings (the one mode),
MsgWaitForMultipleObjects (no objects: the input or the time out),
DrawCaption, and Windows 3.1's Get/SetInternalWindowPos, DragObject
(nothing dropped), GetFilePortName, WNetErrorText, WNetEnable, WNetDisable,
WNetInitialize (WN_NOT_SUPPORTED); SHELL's ExtractIconEx (the small icons
the same ones) and InternalExtractIcon; the old entry points of functions
that moved (KERNEL's Reserved5 lstrcmp, GDI's RectInRegionOld,
GDISelectPalette, GDIRealizePalette, RealizeDefaultPalette, USER's
OldExitWindows, OldSetDeskPattern); GDI's priority queues (CreatePQ,
InsertPQ, MinPQ, ExtractPQ, SizePQ, DeletePQ) and Copy; the spooler's
OpenJob, StartSpoolPage, WriteSpool, EndSpoolPage, DeleteSpoolPage,
CloseJob, DeleteJob, WriteDialog, QueryJob, SpoolFile (see Printers; Print
Manager's GetSpoolJob, undocumented: its 14h list of queues empty);
Get/SetEnvironment (a port's environment: a driver's DEVMODE, which
CreateDC and ExtDeviceMode take when it is of the device);
palettes, CreateDC and CreateIC, SetSysColors;
the mapping modes (all of them: the metric and English ones and MM_TWIPS
at 96 pixels an inch, MM_ISOTROPIC keeping the axes alike; pens, rounded
corners and blits scale, fonts are realized at the height the mapping
mode makes, their metrics and extents in logical units), the Ex functions of the origins and extents,
DPtoLP and LPtoDP; Arc, Pie, Chord, PolyPolygon, FloodFill and
ExtFloodFill; elliptic, rounded and polygonal regions, FrameRgn,
InvertRgn, OffsetClipRgn; DIBs: SetDIBitsToDevice, StretchDIBits,
CreateDIBitmap, SetDIBits, GetDIBits, CreateDIBPatternBrush (within one
block, 1, 4, 8 or 24 bits, no RLE); metafiles: CreateMetaFile records
(Windows 3.x's records: pens, brushes, fonts, regions and palettes made
as they are selected, shapes, text, PatBlt, BitBlt and StretchBlt with
the source's pixels as a DIB, the DIB functions, the attributes, origins,
extents and clipping), CloseMetaFile, PlayMetaFile, EnumMetaFile and
PlayMetaFileRecord (the table of objects in the program's memory),
GetMetaFile (a placeable one's header skipped), CopyMetaFile,
Get/SetMetaFileBits (a global block of the program's), IsValidMetaFile;
regions painted (FillRgn and the rest) in logical coordinates, as the
mapping mode has them; fonts: Windows' raster font files (.FON, .FNT,
versions 2 and 3) WIN.INI's [fonts] names in the Windows directory or its
SYSTEM, as Windows has them ("MS Sans Serif 8,10,12,14,18,24 (VGA
res)=SSERIFE.FON"),
and those AddFontResource adds (RemoveFontResource); TrueType fonts too,
a .FOT file naming a .TTF one ("Arial (TrueType)=ARIAL.FOT", the .TTF
looked for beside it, in the Windows and the SYSTEM directory) or the .TTF
itself (only its name, metrics and character map read at the start; a
path from the root on the Windows directory's drive; WIN.INI [TrueType]
TTEnable=0 none of them, TTOnly=1 no raster files of [fonts]; a family's
regular, bold and italic files its faces, a face with the Windows-1251
letters before one without for the family's name: "Arial Cyr" for
"Arial" when Arial has none), drawn by WINN's own rasterizer (`core/truetype.c`: simple and
composite glyphs, black and white as Windows 3.1 has them on a VGA, no
smoothing; the fonts' hints run by `core/ttinterp.c`, the TrueType
instructions' interpreter: fpgm and prep once a size, each glyph's own,
the hdmx widths; the scan converter's rules, dropout control by the
font's SCANCTRL and SCANTYPE, the rasterizer Windows' and FreeType's
share, its pixels FreeType's v35 interpreter's; turned or slanted glyphs
drawn from the outline unhinted) at any height (the
em's when lfHeight is negative, the cell's when positive), Windows-1251
through the font's Unicode map (Latin-1 for a font without Cyrillic) or
its symbol one; their faces found by
name (Helv, Arial and Helvetica for MS Sans Serif, Tms Rmn, Times and
Times New Roman for MS Serif, Courier New for Courier) or by family and
pitch, the nearest size, made larger by whole numbers (up to 8 times);
else the VGA glyphs, made larger the same way; bold and italic made when
the face is not; GetTextFace the realized face's; a dialog whose template
names a font (DS_SETFONT) a font file has is laid out in that font's
units, bold as Windows 3.x has it, its controls drawn in it (the edit
controls', list boxes' and combo boxes' lines its height; MapDialogRect,
WM_GETFONT), the others as before in the system font; EnumFonts and
EnumFontFamilies (the stock fonts and the files' faces; TrueType ones once
a family, TRUETYPE_FONTTYPE, their NEWTEXTMETRIC's flags and em),
GetCharWidth, GetRasterizerCaps (TT_AVAILABLE, TT_ENABLED when there is a
TrueType font), GetOutlineTextMetrics, GetGlyphOutline (GGO_METRICS,
GGO_BITMAP, GGO_NATIVE's polygons and quadratic splines, through a MAT2),
GetFontData, GetCharABCWidths, GetKerningPairs (the kern table's),
CreateScalableFontResource (a .FOT written), LineDDA, SetTextCharacterExtra; printing
(see Printers: StartDoc, StartPage, EndPage, EndDoc, AbortDoc, Windows 3.0's
escapes, SetAbortProc, QueryAbort); the serial and parallel ports (see
Communications); SHELL's ShellExecute (a program, or a document by WIN.INI's
[Extensions]), FindExecutable, ShellAbout, ExtractIcon, DragAcceptFiles,
and no registration database; selectors of its own (AllocSelector,
AllocCStoDSAlias, AllocDStoCSAlias, PrestoChangoSelector, Get/Set
SelectorBase and Limit, FreeSelector: aliases, global entries with no
memory of their own), GlobalDOSAlloc, GlobalWire and the rest of the
locks, LocalHandle, LocalCompact, LocalHeapSize and their kind, lstrcpyn,
hmemcpy (within a block), IsBadReadPtr and the other IsBad*Ptr (the
selector and its limit), Yield, FatalExit, SetHandleCount, GetExpWinVer;
AllocSelectorArray, SelectorAccessRights, GlobalHandleNoRIP, lstrcatn,
GetCodeHandle, LoadModule (a program, or with -1 a library), DirectedYield,
LocalNotify and GlobalNotify (nothing is discarded), GetHeapSpaces,
GetFreeMemInfo; DlgDirList, DlgDirSelect and their combo box and Ex ones
(the subdirectories "[name]", drives "[-c-]"), Get/SetWindowPlacement,
EnumProps, LoadMenuIndirect, ChangeMenu, CreateCursor and CreateIcon
(32x32), CopyIcon, CopyCursor, ScrollWindowEx, ScrollDC, SwitchToThisWindow;
DialogBoxParam, CreateDialogParam and the Indirect ones (a template in its
memory: a far pointer, or a global block), with their WM_INITDIALOG
lParam; SetClassWord, SetClassLong (the class's extra bytes, its procedure
for its own classes), CreateWindowEx, MapWindowPoints, Get/SetKeyboardState,
EnumTaskWindows, GrayString (a string grayed; a procedure of its own draws
as it is), AnsiUpperBuff and AnsiLowerBuff, LoadBitmap(NULL, OBM_...)
(the system's bitmaps: the arrows, the caption's buttons, the check marks,
drawn at their sizes), scroll bars of SBS_TOPALIGN or SBS_BOTTOMALIGN
(LEFT/RIGHT: their standard thickness at that edge), GDI's GetDCState and
SetDCState (a DC's state kept in a DC of its own), ScanLR, KERNEL's
GetProductName and UndefDynLink (the program's end, as in Windows). Hooks (SetWindowsHook(Ex),
CallNextHookEx, DefHookProc, CallMsgFilter) are called as Windows calls
them: WH_CALLWNDPROC with a message sent to a window of the task;
WH_CBT with a window made (HCBT_CREATEWND), destroyed, activated, given
the focus, minimized or maximized, a system command (nonzero: it does not
happen); WH_KEYBOARD and WH_MOUSE with the keyboard's and the mouse's
input the task takes (not messages posted; nonzero: thrown away);
WH_GETMESSAGE with a message GetMessage or PeekMessage retrieved (the hook
may change it); WH_MSGFILTER and WH_SYSMSGFILTER with a dialog's, a
message box's, a menu's loop's messages (CallMsgFilter: MSGF_DIALOGBOX,
MSGF_MESSAGEBOX, MSGF_MENU); WH_SHELL with a top-level window made and
gone. The journals' are taken and never called. Freeing a selector
(GlobalFree, FreeSelector) clears the caller's DS and ES if they hold it, as
Windows does. A
window procedure gets WM_CREATE's CREATESTRUCT, WM_GETMINMAXINFO's,
WM_WINDOWPOSCHANGING's and WM_NCCALCSIZE's structures as copies of its
own, which its DefWindowProc gives back. SM_CYCAPTION and SM_CYMENU are
Windows 3.1's for it (20 and 18: Delphi sums them up for its main window's
height), and so SM_CYFULLSCREEN (WinBench 96 runs its tests only in a window
of that height less the menu bar: 640x480, the taskbar hidden or
`shell=progman.exe`). DOS, as its C library (Open
Watcom's) calls it, by INT 21h or DOS3Call: files (3Ch, 3Dh, 3Eh, 3Fh, 40h,
42h, 45h, 46h, 5Ah, 5Bh, 57h, 68h, 6Ch), IOCTL (44h: what a handle is, its
position at the end or not, a drive fixed, removable, a network's or not),
names (41h, 43h, 56h, 60h; find 4Eh/4Fh, DOS's own search, all of it in the
program's DTA, 1Ah/2Fh), directories
and drives (39h, 3Ah, 3Bh, 47h, 0Eh, 19h, 1Bh, 1Ch, 36h), the date and time
(2Ah, 2Ch; 2Bh and 2Dh refused), its PSP (51h/62h), the version (30h), a
drive's parameter block (1Fh, 32h: a copy of DOS's), the
country and its tables (38h, 65h), the drive DOS started from (3305h),
locks (5Ch: a file's bytes, among WINN's programs), exit (4Ch, INT 20h),
and a few that need nothing (25h/35h: no handlers of its own, 33h, 50h, 54h,
58h, 59h, 67h); memory (48h to 4Ah), a network's (5Dh to 5Fh) and long names
(71h) fail as where there are none: done with WINN's own file functions, its files
closed when its task ends, 48 open in all (then error 4; DOS has to have as
many: `FILES=60` in CONFIG.SYS; WinBench 96's disk test has 36 open); the
standard handles 0-4 are no console (a
write goes nowhere, a read gets nothing). A call that fails gives DOS's own
error (39h: 3 without the directory above, 5 for one that is there), a
search has "." and "..", one with attribute 08h the volume's label only:
installers tell by them which directories to make. Its FAR ANSI strings are copied into bounded native buffers. A program
importing a DLL that is not there is refused before protected mode, the
DLL named; a function WINN does not have, or an INT 21h one, ends it as it
is called, that function named. Several NE programs can run at once, each as a
WINN task: while one waits in a native call (a modal MessageBox), another
starts or goes on.

`host/mkne_winexec.py`, `host/mkne_dialog.py`, `host/mkne_loop.py`,
`host/mkne_fault.py` (`--hang` for `NEHANG.EXE`), `host/mkne_fpu.py`,
`host/mkne_installer.py` (`NEINST.EXE`: what installers take for granted
of Windows and DOS, `scripts/neinst.txt`) and
`host/mkne_watcom.py` generate `NEAPP.EXE`, `NEDIALOG.EXE`, `NELOOP.EXE`,
`NEFAULT.EXE`, `NEHANG.EXE`, `NEFPU.EXE` (the emulator's interrupts with
their OS fixups, `__FPMATH`) and the `OW*.EXE`, built by Open Watcom, their sources in the
script: `OWHELLO`, `OWBUSY`, `OWLOAD` (busy, its window sized and
moved, its system menu opened meanwhile), `OWSETUP` (a setup program: a group
and items by DDE's messages sent to the Program Manager, which sends one back
that yields), `OWWIN`, `OWMENU` (resources), `OWSEGS` (three
code segments), `OWDEMO` (many functions at once), `OWFILE` and `OWFILEL`
(DOS through the C library, small and large model), `OWRES` (icons, a
cursor, bitmaps, text, a superclass), `OWKERN` (KERNEL, COMMDLG, SHELL),
`OWUSE` with `OWDLL.DLL` and `OWDLL2.DLL` (its DLLs), `OWFPU` (floating
point: WIN87EM), `OWAPI` (KERNEL and USER beyond the basics: selectors,
pointers, dialogs with an lParam, class words, hooks), `OWGDI` (GDI beyond
the basics: arcs, flood fill, regions, the mapping modes, DIBs, fonts
enumerated), `OWAPI2` (the clipboard, DlgDirList, window placement,
properties, menus from memory, cursors and icons of bits; OpenComm; a call
WINN has not), `OWMETA` (a metafile recorded, played, scaled, enumerated
record by record, its bits and a file), `OWSYS` (MMSYSTEM, TOOLHELP, VER,
LZEXPAND, INT 2Fh, DPMI, DDEML, the Program Manager's DDE, DDE's messages), `OWSPEED` (how fast
it all is: the processor, the memory, API calls and drawing, in 20 s; `OWSPEED.TXT`
has the figures, a console at the end shows them with `JITMODE`), `OWFONT` (a raster font file's faces, `WINNTEST.FON` beside
it, made by `host/mkfon.py`: its sizes, larger, bold, italic; the VGA
glyphs larger; a dialog in the font), `OWTT` (TrueType: `WINNTEST.FOT` and
`WINNTEST.TTF` beside it, made by `host/mkttf.py` from the VGA glyphs, the
face "Winn Test TT": its sizes, bold and italic made, Cyrillic, the outline
metrics, glyph bitmaps as they are, turned and wider, an outline drawn, a
.FOT made), `OWHELP` (WinHelp), `OWDLG` (COMMDLG's
Color, Font and Print dialogs, GetFileTitle), `OWHOOK` (COMMDLG's hooks
and templates), `OWDDE` (DDEML, DdeAccessData), `OWMISC` (moveable local
memory, KEYBOARD, OLECLI, OpenFile's OFSTRUCT: what WRITE.EXE needed),
`OWSND` (SOUND, OLESVR),
`OW31` (the rest of 3.1's USER, GDI, KERNEL), `OWMORE` with `OWDRV.DLL`
(an installable driver, keybd_event and mouse_event, SystemParametersInfo,
the registry enumerated, the environment, a wallpaper), `OWVFW` with
`OWVIDC.DRV` (movies of an installed codec), `OW95` (the stack
switched, the visible area, Windows 95's KERNEL and USER for Win16),
`OW95X` (old ordinals, priority queues and the spooler, Windows 95's
structures, DrawEdge, DrawFrameControl, DrawState, Bézier curves),
`OWCTL` (the controls' further styles and messages),
`OWMIDI` (Windows 95's MIDI streams), `OWPRINT` (printing on EPSON9),
`OWLAND` (a printer driver's ExtDeviceMode, DeviceCapabilities, DEVMODE,
ResetDC), `OWMIXER` (the mixer API), `OWWAVE` (waveOut and MCI's
waveaudio on HOSTWAVE.DLL), `OWREAL` (what were stubs: the spooler and
SetAbortProc, Get/SetEnvironment, PostEvent/WaitEvent, LockWindowUpdate,
WIN87EM's Save/Restore, ExitWindowsExec, the serial port looped back)
(`make NEFIXTURES` in
`host/`). All have DOS MZ stubs that explain how to launch them under WINN
when invoked directly from DOS. `host/test_ne_run` runs them on the
emulator's own i386 core (`src/i386.c` as it is, built for the host with
the stand-ins in `host/x86run/`), and so does the host `winhost`: they are
in its `HOSTWIN/` (`scripts/owwin.txt`, `scripts/owmenu.txt`,
`scripts/owdemo.txt`, `scripts/owfile.txt`, `scripts/owres.txt`,
`scripts/owkern.txt`, `scripts/owdll.txt`, `scripts/owfpu.txt`, `scripts/owapi.txt`, `scripts/owgdi.txt`,
`scripts/owapi2.txt`, `scripts/owmeta.txt`, `scripts/owsys.txt`, `scripts/owfont.txt`,
`scripts/owtt.txt`, `scripts/owmore.txt`, `scripts/owvfw.txt`, `scripts/ow95.txt`).

Win32 programs (PE, the 386's: Win32s', Windows 95's) run on the same core
(`core/pe.c`, `core/pe_api.c`, `core/pe_user.c`, the executor in
`core/ne_exec.c`): in ring 3, in a flat 4G code and data segment whose base
is where WINN put the image less the address it was linked for (so an EXE
without relocations, as most are, runs where WINN has the memory; its
DLLs, PE as well, are relocated), FS its thread's information block (the
exception handlers' chain, the TLS slots); its stack, image and heaps are
extended memory. Its calls of KERNEL32's, USER32's and GDI32's functions
are thunks of WINN's through a 386 call gate to the gateway (32-bit: the
result in EAX), its procedures are called back with the arguments on its
stack (stdcall); its time slice is ended by the yield vector (a 386
interrupt gate), its faults name the module and the offset. Most functions
are WINN's native ones as they are (the program's pointers are WINN's:
nothing is copied; `sdk/gen_pe_sigs.py` writes `core/pe_sigs.h` from
`sdk/win32.ord` and the native prototypes), the others have code of their
own: the process (its command line, environment, modules, LoadLibrary and
GetProcAddress, DllMain), memory (VirtualAlloc, heaps of its own in its
memory, Global and Local), files (CreateFile and the rest, FindFirstFile),
time, code pages and strings, TLS, events and critical sections (one
thread), resources (FindResource; its menus, dialogs (DLGTEMPLATE and
DLGTEMPLATEEX), strings, accelerators, icons, cursors and bitmaps), window
classes and subclassing (a native procedure it holds is a thunk it may
call), messages (Win32's parameters converted to and from Windows 3.1's:
WM_COMMAND's, the scroll bars', WM_CTLCOLOR*, the controls' messages'
numbers; a CREATESTRUCT, WINDOWPOS, DRAWITEMSTRUCT as copies of its
layout), painting, wsprintf, TEXTMETRIC, GetObject; DIB sections
(CreateDIBSection, 1 to 32 bits: the bits in its memory, given to the
bitmap before it is blitted and before GDI draws into its DC; the pixels
the drawing changed given back, the others left as the program wrote
them, whatever its colour table), WinG (WING32.DLL: its DCs, top-down 8-bit bitmaps as DIB
sections, WinGBitBlt and WinGStretchBlt); WINMM, the native MMSYSTEM.DLL's
functions (the time, MCI's strings, sounds, mmio, multimedia timers); its
devices (waveOut, midiOut, aux, mciSendCommand ...), which MMSYSTEM.DLL has
for Win16 callers only, by the DLL's own Win16 entry: the program's
arguments made a Win16 caller's, its far pointers its flat addresses
(`win_dll_call_flat`; WAVEHDR, MIDIHDR, WAVEFORMAT and MCI's structures
have the same layout in both; the capabilities, MMTIME and MCI_PUT's,
MCI_WHERE's RECT converted), its callbacks (a function's, a window's
MM_WOM_DONE with its own WAVEHDR) and buffers past 64K. Structured
exceptions: a fault in ring 3 (the vectors below 12h) goes by the fault
stubs' service, RaiseException by its call, to the program's own
dispatcher (made at the first one, on its stack: EXCEPTION_RECORD,
CONTEXT): the handlers of the chain at FS:[0] in turn (asked of WINN one
by one, so a handler that never returns, an __except block after
RtlUnwind, leaves nothing of WINN's behind), EXCEPTION_CONTINUE_EXECUTION
loads the CONTEXT; RtlUnwind calls those above its target frame
(EXCEPTION_UNWINDING) and goes on at its target IP; none to handle it, the
program's SetUnhandledExceptionFilter, then the Application Error. INT 3
has its own address (as NT), a privileged instruction its code. Win32s' other
DLLs (`core/pe_dlls.c`): ADVAPI32's registry (WINN's, `core/winreg.c`:
HKEY_CLASSES_ROOT is shared with Win16. WINN reads the Windows 3.1/3.11
`REG.DAT` in its Windows directory at startup. `WINNREG.INI` overrides
individual values and adds keys. Writes and deletions go to
`WINNREG.INI` only. A missing or invalid `REG.DAT` leaves the INI
registry available. HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE and the other
Win32 roots live in the INI and support values of any type) and GetUserName;
COMDLG32, the native
COMMDLG.DLL's dialogs (Open, Save, Color, Font, Print; Find and Replace
modeless, their registered message's lParam the program's FINDREPLACE;
hooks and templates as Win16 programs', the structures in the hooks'
messages the program's own); SHELL32's ShellExecute, FindExecutable
(WIN.INI's [Extensions]), ShellAbout, ExtractIcon; LZ32, LZEXPAND.DLL's;
VERSION: a file's VERSIONINFO, Win16's and Win32's (Unicode: VerQueryValueA's
strings ANSI, kept after the block, whose size GetFileVersionInfoSizeA
doubles). And of KERNEL32, USER32 and GDI32 what Win32s has besides:
OpenFile, profile sections and structures, CreateProcess (WinExec: its
process handle signaled when the task ends), WaitForMultipleObjects,
semaphores; USER32's DDEML (DDEML.DLL's, the callback's arguments
Win32's); hooks (SetWindowsHookEx: the task's own, with Win32's
structures; CallNextHookEx), the clipboard (the program's HGLOBALs copied),
the keyboard's functions, accelerator tables, icons from resources,
GrayString, LoadMenuIndirect, MessageBoxIndirect; PolyPolygon,
EnumFontFamilies, LineDDA, GetGlyphOutline, StartDoc, ExtCreateRegion ...
The rest of Win32s (`core/pe_w32.c`, its list `core/pe_w32.h`): the
Unicode functions of files, strings, resources, texts drawn and the registry,
whose texts are converted and the ANSI ones called (those of windows, classes
and messages, RegisterClassW, CreateWindowExW, SendMessageW ..., fail, as in
Win32s: its programs' windows are ANSI); file mappings (CreateFileMapping, OpenFileMapping,
MapViewOfFile: named ones shared between programs, a file's written back at
FlushViewOfFile and at the end), named events, mutexes and semaphores,
handles duplicated, CreateProcess's process, OVERLAPPED reads and writes
(done at once), the serial ports (CreateFile "COM1", SetCommState,
SetCommTimeouts, EscapeCommFunction, WaitCommEvent ...: USER's,
`user/comm.c`); resources by their language (the one of WIN.INI's [intl]
sLanguage, else what there is) and enumerated, FormatMessage with the
system's texts, the locale's (`core/pe_nls.c`: GetLocaleInfo, dates, times,
numbers, currencies, GetStringType, LCMapString, code pages); SCROLLINFO,
MENUITEMINFO, EnumWindows' kin, MDI's; metafiles' records and bits,
regions' data, PolyTextOut, outline metrics; WINSPOOL's OpenPrinter,
EnumPrinters, DeviceCapabilities. What Win32s itself has not (consoles,
pipes, security, paths, enhanced metafiles, world transformations, threads
...: `core/pe_absent.h`) is there for a program linked to it and fails with
ERROR_CALL_NOT_IMPLEMENTED, as in Win32s; GetProcAddress does not find it.
`ShowWindow`'s SW_SHOWDEFAULT, which Win32 start-up code passes, is
SW_SHOWNORMAL. A function neither WINN nor Win32s
has ends the program as it is called, named; a DLL that is not there is named
before it starts. `host/mkpe_watcom.py` writes `OW32.EXE` and
`OW32DLL.DLL` (Open Watcom's `nt_win` and `nt_dll`, their sources in the
script; `scripts/ow32.txt`), and `OW32S.EXE`, Win32s' DLLs and functions
(`scripts/ow32s.txt`), `OW32X.EXE`, structured exceptions
(`scripts/ow32x.txt`), `OW32W.EXE`, WINMM's devices (`scripts/ow32w.txt`),
`OW32H.EXE`, COMDLG32's hooks and templates (`scripts/ow32h.txt`),
`OW32D.EXE`, USER32's DDEML (`scripts/ow32d.txt`), `OW32G.EXE`, GDI drawing
into DIB sections (`scripts/ow32g.txt`), `OW32P.EXE`, printing (SetAbortProc,
ResetDC, the spooler: `scripts/ow32p.txt`), `OW32V.EXE`, the rest of Win32s
(`scripts/ow32v.txt`), `OW32C.EXE`, the controls, as Win16's `OWCTL.EXE`
(`scripts/ow32c.txt`, `scripts/owctl.txt`). `host/mkpe_clang.py` writes
`TRAY32.EXE`, the icons beside the clock (`scripts/tray32.txt`), and
`BAR32.EXE`, a bar at the screen's edges, a hot key and dropped files
(`scripts/bar32.txt`).

## Controls

BUTTON, STATIC, EDIT, LISTBOX, COMBOBOX and SCROLLBAR (`user/ctl_*.c`) are
native for all programs, with Windows 3.1's styles and messages. The list
box: single, multiple and extended selections (Shift, Ctrl, dragging,
Shift+F8), columns, tab stops, a horizontal extent, the owner's items (of one
height or of their own, with strings or data; WM_MEASUREITEM, WM_DRAWITEM,
WM_COMPAREITEM, WM_DELETEITEM), WM_VKEYTOITEM and WM_CHARTOITEM, LB_DIR; as
tall as the items it shows whole unless LBS_NOINTEGRALHEIGHT. The combo box:
its three kinds, owner-drawn too, the extended interface, CB_DIR. The edit
control: one line or more, passwords, centred and right-aligned lines, its
rectangle, tab stops, soft line breaks, undo, its text's memory (EM_GETHANDLE,
EM_SETHANDLE: a copy in the program's local heap). A word break procedure
(EM_SETWORDBREAKPROC) is not called.

    WIN [:] [program [arguments]]

Copy `apps/compiled/win31x` over the Windows directory: `WIN.COM`,
`WINN.EXE` and the applications into it, the native DLLs and display
drivers into its `SYSTEM`. Over an installed Windows 3.x this replaces its
`WIN.COM` and, in `SYSTEM`, COMMDLG, DDEML, LZEXPAND, MMSYSTEM, OLECLI,
OLESVR and VER `.DLL`: Microsoft's Windows starts from that directory only
with its own files put back, so keep a copy of them. The `.INI` files are
samples: keep an installed Windows' own and take the lines needed
(`apps/compiled/README.md`). Earlier versions had the DLLs and drivers beside
`WINN.EXE`; delete those. `LH WIN` can place the launcher in an available UMB.
Use the matching firmware for a shared PSRAM allocation map between XMS, WINN
and its native DOS children.

`WIN.INI` next to `WINN.EXE` (sample: `apps/compiled/win31x`) holds what programs
keep with GetProfileString and WriteProfileString: [windows] (the mouse),
[Desktop] (the pattern, the wallpaper), [colors], [fonts] (font files) and
[Extensions], the documents' programs ("hlp=winhelp.exe ^.hlp"): the File
Manager, the Program Manager (its items, Run) and ShellExecute open a
document with them. Without it each setting has its default (text files
open in Notepad).

`SYSTEM.INI` next to `WINN.EXE` (sample: `apps/compiled/win31x`) names the shell
(`[boot] shell=`), started first; Windows ends when it ends. Without the key
the shell is `PROGMAN.EXE`, if it is there, as in Windows 3.x; `shell=` with
nothing leaves the program from the command line in that part (`WINN DEMO`).
`shell=prog98.exe` is the desktop in the style of Windows 95 ("PROG98").

## Layout

| Path | Contents |
|------|----------|
| `include/` | `windows.h`, `winuser.h`, `commdlg.h`: the API applications see |
| `ddi/winddi.h` | driver interface: display (DIB surface + palette) and input |
| `ddi/winmod.h` | loadable driver modules: entry point and the tables exchanged with the core |
| `core/` | handle table, KERNEL subset (memory, strings, atoms, INI files, files, tasks), regions, 1/8 bpp raster engine, GDI, fonts, software cursor, module loader, export tables |
| `user/` | windows, messages, painting, non-client area, menus and accelerators, controls (BUTTON, STATIC, EDIT, LISTBOX, COMBOBOX, SCROLLBAR), dialogs, MessageBox, MDI (MDICLIENT, DefFrameProc, DefMDIChildProc), clipboard, the common dialogs' entries for native applications (COMMDLG.DLL's, loaded for them) |
| `drivers/dos/` | display drivers `VGA` (mode 12h 640x480 in 16 colours, the default; `planar16.h`, shared with VGA800.DRV) and `VBE8` (VBE 100h 640x400x8, 101h 640x480x8, fallback 13h), the `DOS` input driver (keyboard through the BIOS buffer, INT 33h mouse), the `SPEAKER` sound driver (the PC speaker through PIT channel 2: MessageBeep, SOUND.DLL; `core/sound.c` times the notes) |
| `runtime/` | `WINN.EXE` `main()`: drivers, core, shell and command-line program as tasks |
| `sdk/` | for applications: API stubs by Win16 ordinal, `__ez_start`, `winapp.cmake`; `gen_exports.py` makes the export tables; `gen_ne_sigs.py` and `gen_pe_sigs.py` (with `win32.ord`) the Win16 and Win32 programs' generic calls |
| `core/ne*.c`, `core/pe*.c` | Win16 (NE) and Win32 (PE) programs and DLLs on the emulator's 386 core: the loaders, the trampoline and gateway (`ne_boot.c`), the executor (`ne_exec.c`), their calls of WINN's functions |
| `../winapps/<name>/` | applications: `progman` (the Program Manager, the default shell; its groups and DDE in `pmgroup.c`), `prog98` (the shell in the style of Windows 95), `winfile` (File Manager), `taskman` (Task List), `winmine` (Minesweeper), `winhelp` (Windows Help), `winweb` (the web browser), `notepad`, `clock`, `calc`, `control` (Control Panel), `demo` (a tour of the API) |
| `../windrv/<name>/` | driver modules; `vga800` is VBE 102h 800x600 in 16 colours |
| `ddi/windll.h`, `core/windll.c` | native DLLs: the interface, and their loading, uses and unloading |
| `../windll/<name>/` | native DLLs: `lzexpand` (LZEXPAND.DLL), `ver` (VER.DLL), `ddeml` (DDEML.DLL), `mmsystem` (MMSYSTEM.DLL), `commdlg` (COMMDLG.DLL), `olecli` (OLECLI.DLL), `olesvr` (OLESVR.DLL), `sound` (SOUND.DLL), `epson9` (EPSON9.DLL, a printer driver) |
| `host/` | the same sources on Linux with a snapshot display and scripted input |

## Drivers

The core never touches video hardware. A display driver reports a
framebuffer as a surface (pointer, size, pitch, bpp), accepts palette
updates and is told which rectangles changed. Another mode or another
device is another driver; the core works at any size.

The built-in default is `VGA`: mode 12h, 640x480 in 16 colours, as
Windows 3.x's own VGA.DRV, the size Windows programs are made for. Like
`VGA800.DRV` (both are `drivers/dos/planar16.h`) it keeps an 8 bpp copy
of the screen and converts changed rectangles to the four VGA planes,
mapping colours to the standard 16. If it cannot start, or SYSTEM.INI's
[display] asks for another size (`height=400`), the other built-in one is
used: `VBE8`, VBE 100h, 640x400 in 256 colours, drawn straight into the
video memory. 640x480 in 256 colours (`display.drv=VBE8`, `width=640`,
`height=480`, or Control Panel, System) is VBE 101h: with the EXT HOST
board, or on a single board with the VGA 512K adapter (Win+F11). It does not
fit the directly drawn 256 KB, so WINN draws in a 300 KB copy and sends the
changed rectangles through the raw VRAM interface. On an HDMI
build the firmware shows VBE 100h and 101h with every second pixel of a line, and
the colours 252..255 (white, cyan, magenta, blue in Windows' palette) as
251: the HDMI signal's own symbols take those indices; 12h and VBE 102h
it shows in full.

Drivers can be separate files. A module is an EZ image built without crt0
whose `__ez_start` takes the core's service table and returns its driver
tables; the core reads it, relocates it and calls it itself, no firmware
support involved. `SYSTEM.INI` next to `WINN.EXE` names the modules, files
of `SYSTEM` (or, if not there, of the Windows directory):

    [boot]
    display.drv=VGA800.DRV

Without the file, or if a module fails to load, the built-in drivers are
used.

## Printers

A printer driver is a native DLL exporting `WinPrinterDriver`
(`include/printer_driver.h`): its models, its resolution, its papers, and
the three calls that turn pages into the printer's language. GDI draws a
page into a monochrome bitmap at the driver's resolution (`CreateDC(driver,
device, port, DEVMODE)`: GetDeviceCaps gives the page's size, dots an inch,
DT_RASPRINTER; the mapping modes go by its dots an inch), EndPage hands it
to the driver (a landscape page turned upright, each page as many times as
the copies), which writes it to the port: `FILE:` asks for a file's name
at each printing, `LPTn:`, `COMn:` are DOS's devices, any other name a
file.

The spooler (WIN.INI [windows] Spooler=yes, as Windows has it unless
Spooler=no): a document for a device port (LPT1: ...) is written to a file
of TEMP's (`~SPLnnnn.TMP`) and, at EndDoc, queued; the queue's jobs go to
their ports one after another while the system is idle, as Print
Manager's do (a port that fails: "Cannot write to the LPT1: port", Retry
or Cancel). FILE: and files are printed straight. GDI's spooler functions
(OpenJob, WriteSpool, StartSpoolPage, DeleteSpoolPage, CloseJob,
SpoolFile ...: Windows' printer drivers') queue jobs of the same queue;
a task's job not closed goes with the task. SetAbortProc's procedure (or
Escape SETABORTPROC's; a Win16 or a Win32 program's) is asked at each page
and between copies, SP_OUTOFDISK when the spool file cannot grow: FALSE
ends the job (EndPage SP_APPABORT).

The printer's settings are Windows 3.1's DEVMODE (the paper, the
orientation, the copies), GDI's for every driver, kept in WIN.INI's
`[<device>,<port>]` (Orientation=, PaperSize=). A Win16 program asks the
driver for them as it does Windows' drivers: `LoadLibrary("EPSON9.DRV")`
(the native DLL), ExtDeviceMode (its size, DM_COPY, DM_MODIFY, DM_UPDATE,
DM_PROMPT: the driver's dialog, Paper Size and Orientation),
DeviceCapabilities (DC_PAPERS, DC_PAPERNAMES, DC_PAPERSIZE,
DC_ENUMRESOLUTIONS, DC_COPIES, DC_ORIENTATION ...), DeviceMode,
AdvancedSetUpDialog; native programs call `PrinterDeviceModeN` and
`PrinterCapabilitiesN`. ResetDC changes them between pages (another paper:
the driver starts again on it), GETSETPRINTORIENT and SETCOPYCOUNT too.
COMMDLG's PrintDlg returns hDevMode (and takes the program's), its Print
Setup has Orientation and Paper Size, PD_USEDEVMODECOPIES leaves the
copies to the driver. WIN.INI keeps the printers as Windows 3.1 does ([devices],
[PrinterPorts], [windows] device=, [ports]); the Control Panel's Printers
adds them from the drivers' models (CONTROL.INI [printer drivers]
drivers=, EPSON9 when none), connects them to a port, sets the default.

`EPSON9.DLL` (`apps/windll/epson9`) prints on Epson's 9-pin dot matrix
printers (ESC/P: LX-350, LX-300, LX-800, FX-850, FX-1050): 72 x 72 dots an
inch, 8 inches across (80 columns of continuous paper) on Letter, A4,
Legal and German fanfold (the length set by ESC C), bands of the
one-to-one bit image (ESC * 5), blank bands as line feeds. The Control
Panel's Printers has its Setup... (the driver's dialog).

## Communications

USER's comm functions (`user/comm.c`): COM1-COM4 are the 8250 UARTs at
3F8h, 2F8h, 3E8h, 2E8h (the emulator's COM1 when it has one: a USB modem
or serial device), polled as input is: the emulator's UART gives a byte at
a time and holds the next until it is read, so nothing is lost between
polls. OpenComm (its id; IE_HARDWARE where no UART answers; WIN.INI's
[ports] COMn:= setting, 9600,n,8,1 by default) gives the queues asked for;
what comes in goes to the input queue (ReadComm, UngetCommChar), the
output queue to the port as it takes it (WriteComm, TransmitCommChar),
with XON/XOFF both ways and CTS/DSR flow as the DCB asks. BuildCommDCB
(MODE's syntax), Set/GetCommState (the speed, the frame, DTR and RTS),
GetCommError (CE_* and COMSTAT), FlushComm, EscapeCommFunction (SETXON ..
CLRDTR, GETMAXCOM, GETMAXLPT, GETBASEIRQ), Set/ClearCommBreak,
SetCommEventMask (EV_RXCHAR, EV_RXFLAG, EV_TXEMPTY, EV_CTS, EV_DSR,
EV_RLSD, EV_RING, EV_BREAK, EV_ERR: a Win16 program's word in its own
memory), GetCommEventMask, EnableCommNotification (WM_COMMNOTIFY:
CN_RECEIVE, CN_TRANSMIT, CN_EVENT). LPT1-LPT3 are DOS's devices, written
through. The host's tests have COM1 looped back.

## Wave output

`SYSTEM.INI` [drivers] wave= names the wave driver, a native DLL exporting
`WinWaveDriver` (`include/wave_driver.h`): `SBWAVE.DLL` plays on the
emulator's Sound Blaster 16. The blocks are queued, the next submitted
while one plays: waveOut fills each from the program's headers in turn
(a block may end one and begin the next), MCI's waveaudio from the file.
SBWAVE puts them one after another into a ring the DMA goes round
(auto-initialised) for as long as there is something to play: 16 KB of
conventional memory (the 8 KB of them that do not cross a 64 KB boundary
where the block does), 0.74 s of a 22-kHz film's sound; the DSP interrupts
after each 4 KB. The DMA goes on while WINN is busy and nobody asks, so the
interrupt only says that there is something to look at: how many blocks went
by the 8237's count says, how many rounds of the ring the clock. What was
played is silence then, not the same sound again, and blocks that come too
late go right before the DMA. `host/test_sbwave` runs it on a model of the
emulator's SB16 and DMA, with a player that is away for up to several rounds.
The host's tests use
`HOSTWAVE.DLL` (`host/host_wave.c`): its blocks on stderr, the samples in
HOSTWAVE.RAW.

## Video for Windows

MCI's AVIVideo (`mci_avi.c` in MMSYSTEM; SYSTEM.INI [mci] AVIVideo=,
[mci extensions] avi=) plays AVI files of the codecs Windows 3.1 came with:
uncompressed DIBs (8, 16, 24, 32 bits), RLE8 and Microsoft Video 1 (CRAM, 8
and 16 bits), and Cinepak (`video.c`), their sound (PCM or one of the
formats below) on the wave driver as MCI's waveaudio's.

A file of another codec (Indeo) is decoded by Windows' own, if it is
installed there (`vfw.c`): the Win16 driver SYSTEM.INI's [drivers] names
(`VIDC.IV31=IR32.DLL`, after it the driver's parameters; or [Installable
Compressors], Video for Windows 1.0's), looked for in the Windows and the
SYSTEM directory; with no such key (WINN's SYSTEM.INI copied over Windows'),
or no such file, the file the codec is known by: Indeo 3 (IV31, IV32)
IR32.DLL, IR30.DLL or INDEOV.DRV, Indeo 2 (YVU9, RT21) IR21_R.DLL or
INDEOV.DRV. The driver runs on the emulated 386, in ring 3, in a guest of
its own: a program that plays the file may be a Win16, a Win32 or a native
one, and a driver that faults ends without it (a message, the movie's last
picture stays). It gets DRV_LOAD, DRV_ENABLE and DRV_OPEN with an ICOPEN,
then ICM_DECOMPRESS_QUERY, _GET_PALETTE, _BEGIN, ICM_DECOMPRESS for each
frame and _END; its picture is asked for in 16 bits, then 24, 32, or 8 with
its own colours (a movie of 8 bits: these first). Its 386 code works in
segments made 32-bit through DPMI (0009h, 000Ch) or SelectorAccessRights. A
codec slower than the movie falls behind and catches up at the next key
frame; the sound goes on. Only decoding, only 16-bit drivers (not
IR32_32.DLL). Without the codec the sound plays, the picture black, after
Windows' warning ("cannot find 'vids:iv32' decompressor").
Intel's drivers are not in this repository and have not been tried yet: the
tests' codec is `OWVIDC.DRV`.

Pictures of more than 8 bits are dithered into a 6x6x6 colour cube
(Cinepak's as its codebooks come, not pixel by pixel). The frames go
into the default window (below the program's, shown when it plays, not
activated) or the program's (MCI_WINDOW), at the destination (MCI_PUT,
MCI_WHERE, MCI_UPDATE), as their time comes: a late one is decoded, not
drawn. Frames (the default) or milliseconds; play from, to, repeat,
notify, wait; pause, resume, seek, step; the device opened without a file
and MCI_LOAD (Media Player's Device menu); MCI's strings as well.

## Sound formats

`audio.c` in MMSYSTEM makes PCM of what Windows' audio compression manager
had codecs for: Microsoft's ADPCM (2), IMA's (0x11), GSM 6.10 (0x31), A-law
(6) and u-law (7), mono or stereo, 4 to 48 kHz. `sndPlaySound`, MCI's
waveaudio, the sound of AVI files and `waveOut` play them; `waveOutOpen`
takes them for the wave mapper, not for the device 0 (WAVERR_BADFORMAT), as
in Windows, and its positions in bytes are those of the program's data.
MSACM.DLL's own functions and its dialogs are not there.
`host/test_media` compares each format and picture codec with the output of
libsndfile and ffmpeg (as CRCs) and feeds them broken data.

## Volume

MMSYSTEM keeps three volumes in SYSTEM.INI [volume]: the master one (the
auxiliary device 0, "Master Volume"), the wave output's and the MIDI
output's (waveOut/midiOut/auxGet/SetVolume, left and right; the
capabilities say so). The drivers have none of their own: the samples are
scaled on their way to the wave driver (MCI's too), MIDI notes by their
velocity; each can be muted. SYSTEM.INI is written when a program ends,
a mixer is closed or MMSYSTEM is unloaded, not at each change (a program
fading its sound sets the volume tens of thousands of times).

The mixer (Windows 95's API, `mixer.c`; Win16 and native) is one device:
its destination, the speakers, is the master volume, its sources the wave
output and the synthesizer, each line a volume (left, right) and a mute
control (mixerGetLineInfo by destination, source, line ID, component
type, target type; mixerGetLineControls all, one by ID, one by type;
mixerGet/SetControlDetails). They are the same volumes, so whoever
changes one (waveOutSetVolume, auxSetVolume, the Control Panel), the
mixer's windows are told MM_MIXM_CONTROL_CHANGE. The Control Panel's
Volume is on the mixer: it sets the volumes as they are dragged, the
mutes, and shows other programs' changes.

## Native DLLs

Windows' own libraries are native DLLs of WINN's, loaded when a program
needs one and unloaded when none does any more, as Windows 3.x does with
its DLLs, instead of being built into `WINN.EXE`: `LZEXPAND.DLL`,
`VER.DLL` (it reads a file's resources with the core's
`GetFileResourceN`), `DDEML.DLL`, `MMSYSTEM.DLL`, `COMMDLG.DLL`, `OLECLI.DLL`,
`OLESVR.DLL`, `SOUND.DLL` (WINN's speaker: `SoundQueueN` and the rest),
`SYSTEM.DLL` (SYSTEM.DRV's: InquireSystem, the system timers called as
their task takes its messages, GetSystemMSecCount, the 80x87's state
size) and `MOUSE.DLL` (MOUSE.DRV's Inquire). A program importing one that is not there, or a
function the DLL has not, still loads; the call ends it.
A native DLL is an EZ image built with `sdk/windll.cmake` (no crt0; its
`__ez_start`, from `sdk/windll_entry.c`, begins with a branch over the
signature `NWDL`) whose `WinDllInit` gives its exports: the Win16
ordinal and name programs import each by, the bytes of a Win16 caller's
PASCAL arguments, the native function (fewer than 1024 exports: a Win16
program's call of one is the export's place in the table, whatever its
ordinal). It calls KERNEL, GDI and USER
through the API stubs as an application does, and has Win16 programs'
calls of its functions with their arguments and memory from the core
(`win_dll_ne`), which also calls a procedure of a task's Win16 program
for it (a callback), reads and writes a task's Win16 program's memory
outside its calls, sends a message to a procedure of a task's Win16
program as USER would (a dialog's hook), makes a dialog of a template of
the program's with the DLL's dialog procedure, and asks the DLL for the
lParam a Win16 window gets with a registered message one of the DLL's
windows sends (COMMDLG's: the program's own FINDREPLACE, OPENFILENAME
...).

DDEML (`include/ddeml.h` for native callers) is the DDE Management
Library between the programs WINN runs, native, Win16 and Win32 (USER32's
Dde* functions) alike:
instances with their callbacks and filters, services (DdeNameService,
XTYP_REGISTER), conversations (DdeConnect asks the servers' callbacks with
XTYP_CONNECT), the client's request, poke, execute and advise links
(DdePostAdvise: XTYP_ADVREQ, XTYP_ADVDATA), asynchronous transactions
(XTYP_XACT_COMPLETE as the client takes its messages), data handles and
string handles (global atoms). An instance's callback is called in its
task, through a hidden window of the instance. DdeEnableCallback controls
blockable transactions. A transaction that returns CBR_BLOCK remains in
the queue until the conversation is enabled. EC_QUERYWAITING inspects the
queue and EC_ENABLEONE allows one callback per selected conversation.
There is no NetDDE, no
conversation with a program speaking DDE's messages itself.
DdeConnectList enumerates local servers for a service/topic pair. A
wildcard service or topic asks servers for matching pairs with
XTYP_WILDCONNECT. DdeQueryNextServer walks the list, and DdeDisconnectList
ends its conversations. During XTYP_DISCONNECT the client can call
DdeReconnect to open a new conversation with the same server and ask
it to restore the advise loops. A program's DdeAccessData gives a copy
of the handle's bytes in its own memory (a Win16 program's a global block
of its),
which DdeUnaccessData takes back. The
Program Manager is a DDEML server as Windows' is for setup programs:
service and topic PROGMAN, [CreateGroup], [ShowGroup], [AddItem],
[DeleteItem], [ReplaceItem], [DeleteGroup] ([Reload], [ExitProgman] do
nothing), the item Groups; and to programs speaking DDE's messages
themselves (WM_DDE_INITIATE, EXECUTE, REQUEST, TERMINATE), as setup
programs do. DDE's global memory goes between programs as copies: a Win16
program's block (its selector) becomes a native one for the other end and
back (the ACK that returns an EXECUTE's commands gives the sender its own
block; DATA and POKE with fRelease are the receiver's). A block the
program sends again goes with what it holds then (an installer writing its
commands one after another into one block, not waiting for the ACKs).

The core looks for `<NAME>.DLL` in the Windows directory's `SYSTEM`, their
place, then in the Windows directory (`WINN.EXE`'s); a file there that is
not a native DLL (Windows' own NE DLL of that name) is left to the Win16
loader, which then loads that one, for Win16 programs only. So a setup must
not put its COMMDLG.DLL over WINN's: `VerInstallFile` leaves a native module
as it is and answers VIF_SRCOLD (the file there is newer). A setup that
copies by itself does replace it; copy WINN's again.
There is one instance of a DLL for all tasks: what it keeps for a task it
keeps by the task and lets go at the task's end (`task_end`); `term` is
called as it is unloaded. A task uses a DLL by importing it (a Win16
program) or by `LoadLibrary`, and lets it go by `FreeLibrary` or by
ending; `GetModuleHandle` and `GetProcAddress` (by name or ordinal) find
loaded DLLs, for native callers and Win16 programs alike, TOOLHELP's
module list has them. A Win16 program's import of a function the DLL has
not (by ordinal) is named when the program calls it. On the host the DLLs
are built into `winhost` (`host/host_dlls.c`).

## Applications

An application is an EZ image built with `sdk/winapp.cmake`: no crt0, its
entry `__ez_start` (from `sdk/winapp_entry.c`) gets the export tables from
`WINN.EXE` and calls `WinMain` on the application's own task stack. Each
API function the program uses is a small stub that jumps through
`table[module][ordinal]`, with the Win16 ordinals of KERNEL, GDI and USER
(native extensions such as `DialogBoxIndirectN` are module `WINN`). Started
from DOS directly, an application only prints that it needs Windows.
`__ez_start` begins with a branch over a signature word; `WinExec` refuses
EZ files without it (DOS programs, drivers) with error 11, and `IsWinAppN`
checks a file the same way without loading it.

What a Win16 program keeps in its resources, its name and its icons, an
application gives `win_app()`:

    win_app(WINMINE winmine.c DESCRIPTION "Minesweeper" ICON winmine.icon)
    win_app(CONTROL control.c DESCRIPTION "Control Panel"
            ICON control.icon color.icon desktop.icon mouse.icon datetime.icon)

An icon is a text file, 32 lines of 32 characters: `.` transparent, `0`-`F`
the 16 VGA colours; the first is the program's (up to 24). `winapp.cmake`
turns them into a `winapp_info` block whose address follows the signature
in `__ez_start`. `GetAppInfoN`, `ExtractIconN` and `ExtractIconExN` (the
n-th, or the count) read it from a file without loading the program (the
Program Manager's names and icons); `LoadIcon(hInstance,
MAKEINTRESOURCE(n))` gives a running program its n-th icon: 1 for its class
(minimized windows, Alt+Tab), the Control Panel's applets 2 to 9.
`DestroyIcon` frees one that `ExtractIcon*N` made.

`CONTROL` with an applet's name (`CONTROL Date/Time`) opens that one alone.

Tasks switch only in `GetMessage`, `PeekMessage`, `Yield` and `WinExec`.
A `PeekMessage` that finds nothing yields to the other tasks, then gives
the system its idle turn (a program waiting in such a loop, as WRITE.EXE's
blinking caret does, keeps nothing from going on). WinExec's hourglass stays until
the program started first waits for input (or ends). Every instance has its own copy of the program, so window classes belong to
the instance that registered them.

The rest of Windows 3.1's API for both kinds of programs: the clipboard
viewers' chain (`SetClipboardViewer`: WM_DRAWCLIPBOARD as the clipboard
changes, `ChangeClipboardChain`: WM_CHANGECBCHAIN), `GetPriorityClipboardFormat`,
`GetOpenClipboardWindow`; `ClipCursor` keeps the cursor in a rectangle
(`GetClipCursor`); system timers (`SetSystemTimer`: WM_SYSTIMER);
`EnableHardwareInput`, `IsUserIdle`, `UserYield`, `EndMenu`,
`SetSystemMenu`, `WindowFromDC`, `GetDCEx`, `GetControlBrush`,
`FillWindow`, `PaintRect`, `RepaintScreen`, `SysErrorBox`, `DragDetect`,
`CalcChildScroll` and `ScrollChildren` (MDI); a DC's bounds
(`SetBoundsRect`, `GetBoundsRect`: what was drawn while enabled), the
device's pens and brushes (`EnumObjects`), `IsGDIObject`, `GetCurLogFont`,
`SetRelAbs`, `SetMapperFlags`, `GetAspectRatioFilter(Ex)`,
`ResizePalette`, `AnimatePalette` (PC_RESERVED entries, on the screen as
realized), `Set/GetSystemPaletteUse`, TrueType's (`GetRasterizerCaps`,
`GetFontData`, `GetGlyphOutline`, `GetCharABCWidths`,
`GetOutlineTextMetrics`, `GetKerningPairs`, `CreateScalableFontResource`;
a raster font has none: GDI_ERROR, 0); KERNEL's `SetPriority`,
`LockCurrentTask`, `Get/SetTaskQueue`, `InitAtomTable`,
`GetAtomHandle` and the like WINN has no use for, done as asked;
`PostEvent` and `WaitEvent` (a task's events counted: WaitEvent takes one,
or waits for one, or for a message, as Windows' PostMessage posts one; a
task starts with one, its start-up code's WaitEvent's); `LockWindowUpdate`
(the window's DCs and its children's draw nowhere until it is unlocked,
then it is painted anew); `SetSysModalWindow`, `LockInput` and
MessageBox's MB_SYSTEMMODAL (the mouse and the keys for that window and
the windows it owns alone, no Alt+Tab or Task List; MB_TASKMODAL without
an owner disables the task's windows); `EnableScrollBar` (its arrows grey
and not pressed); `SetMenuItemBitmaps` (the item's own check marks);
`ExitWindows` (EW_RESTARTWINDOWS: Windows started again by WIN.COM,
EW_REBOOTSYSTEM: the machine reset, else the code DOS gets) and
`ExitWindowsExec` (Windows ends, WIN.COM runs the DOS program, then
Windows again; FALSE if the program is not found).

A window DC follows its window: one a
program keeps (`CS_OWNDC`, or a `GetDC` it has not released) is made new
for where the window is and what covers it when it is used after the
windows changed; after `EndPaint` a `CS_OWNDC` one has its whole visible
area again.

Files and disks beyond KERNEL's `_l*` functions are native WINN calls:
`WinFindFilesN` (entries with attributes, sizes and times),
`DeleteFileN`, `MoveFileN`, `CreateDirectoryN`, `RemoveDirectoryN`,
`GetDiskFreeSpaceN`, `GetCurrentDirectoryN`; `GetDriveType` is KERNEL's
(`DRIVE_CDROM` for a CD-ROM; a Win16 program gets `DRIVE_REMOTE` for it, as
in Windows 3.1, and asks MSCDEX).
DOS critical errors (a drive without a disk) fail the call instead of
asking "Abort, Retry, Fail?".

Windows Help (`WINHELP.EXE`, `hlpfile.c` reading the files) shows Windows
3.1's help files (.HLP: |SYSTEM, the phrases, |TOPIC's LZ77 blocks, |FONT,
|CONTEXT, |CTXOMAP, |TTLBTREE, the keywords, the bitmaps): a topic's
paragraphs laid out in the window's width with their fonts, indents, tabs,
alignment, table rows and bitmaps (DIBs and DDBs, RLE and LZ77), the
non-scrolling region above the rest; jumps (to this file or another),
pop-ups, macro hotspots; Contents, Search (the keywords, their topics, Go
To), Back, the browse sequence's << >> (BrowseButtons), the file's own
buttons (CreateButton), [CONFIG]'s and the hotspots' macros (Contents,
Search, Back, Prev, Next, JumpId, PopupId, JumpContext, PopupContext,
JumpKeyword, JumpContents, HelpOn, ExecProgram, Exit and the buttons'
ones; the rest do nothing), Edit Copy. Windows 95's files (2K blocks,
Hall compression), metafiles, bookmarks, annotations and printing it has
not. `WinHelp` (native callers and Win16 programs alike) starts it, or
asks the running one (`WINHELP_N`): HELP_CONTEXT, HELP_CONTEXTPOPUP,
HELP_KEY, HELP_PARTIALKEY, HELP_MULTIKEY, HELP_COMMAND, HELP_CONTENTS,
HELP_HELPONHELP, HELP_QUIT. Its command line: the file, then `-n` a
[MAP] number, `-i` a context string, `-k` a keyword, `-m` a macro (`-p`
before them: as a pop-up).

WinWeb (`WINWEB.EXE`) is a graphical web browser. The network is the
firmware's (`apps/api/dos_net.h`, slot 126 of the table: HTTP and HTTPS
through ZiModem, gzip, the reader of tags), so it needs a firmware with API
27 or newer and says so on an older one. `page.c` makes a tree of the tags,
`layout.c` the places on the screen: text styles and colours, lists, tables
(COLSPAN, ROWSPAN, widths in pixels and percent, one in another), pictures
and tables at the side, forms (GET and POST), of style attributes only the
simple ones. `picture.c` reads GIF (the first picture), PNG and JPEG
(progressive ones, too) and dithers them to the 6 x 6 x 6 cube or to 16
colours; a picture is made as small as the page shows it while it is read.
`svg.c` draws SVG, from a file or in the page: shapes, paths, gradients,
`<use>`, smooth edges; not text, clip paths, filters and animations. The few
plain colours a page uses most (backgrounds, letters) get palette entries of
their own, so they are exact in 256 colours.
Not there: WebP, other letters than those of Windows-1251. Pages (1 MB), pictures (2 MB), style sheets and scripts
(1.5 MB) stay in memory for Back; cookies are forgotten when it ends.

The keys: F6, Alt+D or Ctrl+L go to the address (it has the focus when WinWeb
starts with its home page), Tab and Shift+Tab to the next link or field and
the one before; the address is before the first and after the last one. F4 is
the next text field, a page's `autofocus` counts, too. A text field that is
gone to takes letters at once, Enter sends its form, ESC leaves it. Backspace
and Alt+Left are Back, Alt+Right Forward, Alt+Home the home page. The Menu key
and Shift+F10 open the menu of the right button for the link that has the
focus. F1 shows them all.

Only what looks different now is drawn again: for each part of the window of
64 x 32 points there is a number made of all that is drawn there
(`page_sums()` in `layout.c`: the same way through the page as for drawing),
and only the parts with another number are invalidated. What is drawn goes
into a bitmap in memory first, 64 rows at a time, and from there into the
window; the buttons and the status line, too.

`style.c` reads the style sheets, those of the page and those it links to:
selectors up to `:is()` and `:not()`, variables, `calc()`, media queries;
blocks, floats, positions, flexible boxes and grids are laid out. Background
pictures and gradients, rounded corners, opacity, `object-fit`,
`aspect-ratio`, `letter-spacing`, `text-overflow` and `line-clamp` are shown;
`rotate()` turns only lines and small boxes without a picture (crosses and
arrows are made of these). Shadows, transitions, several columns of text,
vertical writing and fonts of the network are left out.

The scripts run in the firmware's JavaScript engine (`apps/api/dos_js.h`, slot
127, API 28; an older firmware shows the pages without). `script.c` joins the
engine to the tree of the page, `prelude.js` is the rest of what a browser has
for a script: events, timers, `fetch`, `XMLHttpRequest`, modules, history,
`localStorage`, observers, streams, custom elements. Not there: canvas, video
and sound, workers, web sockets, IndexedDB; a shadow tree is kept but not
shown. Scripts and pictures of some 25 servers that only count visitors or
bring advertisements are not fetched (`only_watches()` in `winweb.c`). What a
page needs must fit into the memory: a simple page with scripts takes
1.4 MB, a large one made with React may want 15. If there is no more memory, the scripts
stop and the page stays. ESC stops a script that takes too long. Page
Messages in the View menu shows errors, what `console.log()` has said, which
files have not been loaded and why, and how much memory the last page took.

A frame (`<iframe>`, `<frame>` in a `<frameset>`) shows the page it names: up to
16 of them, three in one another. It is a `page` of its own, laid out for the
size of its box and drawn in it, with scroll bars if it is larger; the arrow
keys move the one that was clicked last. Links and forms go to the frame of
their `target`, Back leads to what was in a frame. For the scripts it is a
window of its own: `contentWindow`, `contentDocument`, `parent`, `top`,
`frameElement`, windows by name and number, `postMessage()`, `MessagePort`. A
page from another server only gets messages and another address, anything else
is a `SecurityError`; `sandbox` counts, and such a page neither sees nor sets
cookies. All of them run in one engine, each in a context of its own. The code
of `prelude.js` and of every script that several of them load is compiled and
kept once; that takes a firmware whose engine has `JS_IsCodeShareable()`, with
an older one each has its own. What a frame with scripts needs for itself is
about 350 KB (70 KB the page, 280 KB its objects), without scripts 70 KB. If the
memory ends, the scripts of the frames are stopped first. Frames with
`loading=lazy` and those of other servers are fetched when they are nearly in
sight, video players stay links. Show Frames in the View menu switches them
off: then their pages are links; Open Frame in the Window is in the menu of the
right button.

The status line tells what goes on: `Asking for <file>: <server> [waiting 5s]`
until the answer comes, then `Loading <file>: 45% of 120 KB, 17.8 KB/s - style
sheet 2 of 5` (without the percent if the server does not tell the length),
and `DOM rendering 15%...` or `Drawing the picture 40%...` if that takes longer
than 0.4 s. "Done." comes when its scripts have run, too. A file of the page is
given up if its server does not answer in 30 seconds, or sends nothing more for
20; the page goes on without it. After two such files in a row the server is not asked for 5 minutes, or until F5. A page,
a file to save and the data of a script have 60 seconds. A file that is larger
than its limit (a picture: 4 MB, a style sheet or script: 2 MB) or than the
free memory is refused as soon as the server has told its length.

Style sheets, scripts and pictures of the network are kept on the disk for the
next time (`cache.c`), in the directory `WEBCACHE` of the Windows directory: up
to 512 files with 8 MB, those not used for the longest time go first. The style
sheets and scripts leave the memory when the page is there. What a server allows counts
(`Cache-Control`, `Expires`, `Vary`): a file is used without asking as long as
it is said to be good, F5 included, then the server is asked whether it has
changed, and if it does not answer, the old one is used. The time for this is
that of the servers, so the clock of the PC does not matter. Pages and the data
of scripts are not kept. Keep Files on Disk in the View menu switches it off
and on, Delete Kept Files empties the directory; Page Messages tells how many
files of the page came from the disk, and what is there.

When the memory is not enough, WinWeb first gives up what it keeps for later:
style sheets and scripts, copies of pages for Back, pictures. If a page still
does not fit, it is shown without its scripts and frames, then without its style
sheets, too, and the status line says so ("Done, without scripts: there is not
enough memory for them."); Page Messages has the size of the page and of the
largest free piece. A page of the network on which nothing can be seen gets
"Done, but there is nothing to see on this page"; one that has ended too early
"Not all of this page has come: F5 loads it again".

`WINWEB.INI` in the Windows directory has `[Settings]` (`Home`, `Search`: the
address that the words are appended to, `TextSize` 0..2, `Pictures`, `Styles`,
`Scripts`, `Frames` and `Cache` 0 or 1, `CacheKB`: the most that the kept files may take,
256..65536, `CacheDir`: another directory for them, such as `D:\WEBCACHE`) and
`[Bookmarks]` (`1=title|address`). Its command line: an address, a file
or words to search for. The view is best with the TrueType fonts Arial and
Courier New ([fonts] in `WIN.INI`); without them there is one size of text.
While it runs, DOS programs have no network.

After adding an API function, run `sdk/gen_exports.py` (it updates
`core/exports.c` and `sdk/winapi_stubs.S`, both committed), then
`sdk/gen_ne_sigs.py` (`core/ne_sigs.h`: how Win16 programs reach it).

## PROG98

`PROG98.EXE` (`apps/winapps/prog98`) is a shell in the style of Windows 95 and
98, in the Program Manager's place (SYSTEM.INI `[boot] shell=prog98.exe`):

- the desktop with its icons (My Computer, the File Manager, Notepad at first;
  New, Shortcut in its menu and the folders' Create Shortcut on Desktop for
  others), moved with the mouse, several at once in a frame;
- the taskbar (`p98bar.c`): Start, a button for each window (the right button:
  its system menu), the programs' icons, the volume (where MMSYSTEM.DLL is),
  the keyboard's layout (a click changes it) and the clock (a double click:
  Date/Time). Its own menu: Cascade, Tile, Minimize All, the Task List,
  Properties (always on top, auto hide, small icons in the Start menu, the
  clock, the volume). Dragged by its free part it goes to another edge of the
  screen, by its border it gets more rows of buttons, or a width at the
  sides;
- the Start menu (`p98menu.c`): Programs, the last documents, Settings, Help,
  Run (a program, a document or a folder), Shut Down (to DOS, Windows or the
  computer restarted);
- folder windows (`p98fold.c`): My Computer, directories, the program groups;
  large and small icons or details, sorted by a column; open, delete, rename,
  a new folder, properties. Explore opens the File Manager;
- files (`p98file.c`): dragged between the folder windows, or Cut, Copy, Paste
  (Ctrl+X, Ctrl+C, Ctrl+V): moved on the same drive, copied to another one,
  Ctrl copies, Shift moves, Ctrl+Shift makes shortcuts, the right button asks.
  A copy in its own folder is called NAME-2.TXT; one that is there already is
  asked about (Yes to All); what takes longer shows its window with Cancel, and
  the other programs go on. Dropped on a program's icon, its shortcut or its
  item in a group, files are opened with it; dropped on the window of a running
  program (Notepad) they are given to it; dropped on a group or the desktop
  they get an icon there;
- the Recycle Bin: files deleted from a hard disk go into Windows 98's
  directory `RECYCLED` of that disk (its `INFO2`, so that either system can
  restore them), with Restore, Empty and the part of the disk it may take in
  its properties; the oldest go first. Shift+Del, and what is on diskettes and
  the network, is deleted at once;
- shortcuts (`p98link.c`): files `.LNK` of Windows 95 (what they open, its
  arguments, directory, window and icon), made by Create Shortcut, Paste
  Shortcut and the mouse; Alt+Enter changes them. With `[Extensions]`
  `lnk=prog98.exe ^.lnk` in WIN.INI the Program Manager and the File Manager
  open them too;
- keys: Win or Ctrl+Esc the Start menu, Win+E My Computer, Win+R Run, Win+D
  all windows away and back, Win+M and Win+Shift+M, Win+Tab the taskbar's
  buttons, Win+Break the System applet, Win+F1 Help, the Menu key the menu of
  what is selected. Win+F9 to Win+F12 are the firmware's.

Its Programs are the Program Manager's groups, the same `PROGMAN.INI`: what one
shell changes the other has; Startup is run at the start, but for Clock while
the taskbar shows the time (Show Clock in its properties). Its desktop is a
window of the class Progman and a DDE server as the Program Manager's, so setup
programs make their groups; those that ask SYSTEM.INI for `[boot] shell` are
told `progman.exe` for `prog98.exe`. Run from the Program Manager
(`PROG98`) it is a taskbar beside it, till Close PROG98 in the taskbar's menu.
With a taskbar there `PROG98 C:\DOCS` opens that folder.

`PROG98.INI` keeps `[Settings]` (`Look`, `OnTop`, `AutoHide`, `Clock`, `Volume`,
`SmallIcons`, `View`; `Edge`: 0 left, 1 top, 2 right, 3 bottom, `Rows`, `Width`;
`RecycleMax`: the bin's part of a disk in percent, 0: files are deleted at
once), `[Desktop]` (the icons and their places), `[Documents]` and `[Run]`.

What Windows 95 added for its shell WINN has for any program
(`user/shell95.c`; `sdk/winn.ord`):

- `SetLookN(95)`: the windows, menus and controls of all programs drawn as in
  Windows 95 (`user/nc95.c`, `core/gdi95.c`), minimized windows off the screen;
  Windows 3.1's again when the task that asked for it ends. PROG98 asks for it
  unless `[Settings] Look=31`;
- `SetShellWindow`, `SetTaskmanWindow` (Ctrl+Esc goes there as SC_TASKLIST),
  `RegisterShellHookWindow` (the message "SHELLHOOK": windows made, gone,
  active, renamed, flashing, the layout changed), `SPI_SETWORKAREA` (what
  maximized windows fill), `PaintDesktop`, `GetWindowIconN`;
- the icons beside the clock: `Shell_NotifyIcon` (NIM_ADD, NIM_MODIFY,
  NIM_DELETE; the mouse's messages come back as `uCallbackMessage`), for
  native and Win32 programs
  (SHELL32's `Shell_NotifyIconA` and `W`). WINN keeps them: a program may add
  its own before the taskbar is there, and they go with its window; the
  taskbar reads them with `GetTrayIconN` and broadcasts "TaskbarCreated" as it
  starts;
- bars at the edges of the screen: `SHAppBarMessage` (ABM_NEW, ABM_QUERYPOS,
  ABM_SETPOS, ABM_REMOVE, ABM_GETTASKBARPOS, ABM_GETSTATE, the auto hide bars;
  ABN_POSCHANGED and ABN_FULLSCREENAPP come back), native and Win32: the
  taskbar and the programs' bars stand beside each other, and the work area is
  what they leave;
- hot keys (`user/hotkey.c`): `RegisterHotKey`, `UnregisterHotKey`, WM_HOTKEY,
  native and Win32. Win alone is the taskbar's (SetTaskmanWindow); with a key
  nobody asked for it does nothing, and programs do not see it;
- dropped files (`user/drop.c`): `DragAcceptFiles`, WM_DROPFILES,
  `DragQueryFile`, `DragQueryPoint`, `DragFinish` for native, Win16 and Win32
  programs; `DropTargetN` and `DropFilesN` for the one that drags;
- menus with icons and a strip at the left: `SetMenuLookN`, `SetMenuItemIconN`.

## Start-up logo

While the shell loads, WINN shows `WINLOGO.BMP` (256 colours) or
`WINLOG16.BMP` (16-colour displays) from its directory, centred, scaled
down if it is larger than the screen. The shell starts and paints behind
it, into a copy of the screen; when the system is first idle, and the logo
has been up for SYSTEM.INI [boot] `logo.time` milliseconds (2000; 0: no
logo), the copy replaces it at once. `WINN :`
starts without it, as `WIN :` did. The files are 8 bpp BMPs, plain or
RLE8, of at most 236 colours (they take the free middle of the palette
while the logo is up); `logo/mklogo.py` makes both from `logo/logo.png`.

## Settings

`WIN.INI` next to `WINN.EXE` is read at start, as in Windows 3.1:
`[colors]` (the system colours, `Name=r g b`), `[Desktop] Pattern` (eight
row bytes, or `(None)`), `Wallpaper` (a .BMP file, or `(None)`) and
`TileWallpaper`, `[windows] DoubleClickSpeed` and `SwapMouseButtons`, and
what SystemParametersInfo keeps (`Beep`, `MouseThreshold1` ...). Control Panel (`CONTROL.EXE`) edits them and applies
them at once through `SetSysColors` and `SystemParametersInfo`
(`SPI_SETDESKPATTERN`, `SPI_SETDOUBLECLICKTIME`, `SPI_SETMOUSEBUTTONSWAP`,
`SPIF_UPDATEINIFILE`); its own `CONTROL.INI` keeps the colour schemes
(`[color schemes]`, 21 colours as hex `RRGGBB` in `COLOR_` order) and the
patterns (`[Patterns]`, the twelve of Windows 3.1 written on first use).
Date/Time sets the DOS clock with `SetLocalTimeN`. System's Style chooses the
shell, Windows 3.1 (`PROGMAN.EXE`) or Windows 98 (`PROG98.EXE`): SYSTEM.INI
`[boot] shell`, from the next start of Windows, which it offers. Sound keeps the system
events' sounds, `[sounds]` (`SystemAsterisk=chord.wav,Asterisk`: a WAV
file of the Windows directory, `<none>`; Windows 3.1's events and files
when there are none), tried with Test, and `[windows] Beep`: MessageBeep
plays the event of its type (SystemHand, SystemQuestion,
SystemExclamation, SystemAsterisk, SystemDefault), else SystemDefault,
MessageBox its icon's in the same way, the shell SystemStart when it and
the Startup group's programs are first idle, ExitWindows SystemExit to its
end, through MMSYSTEM; without a wave device MessageBeep beeps the speaker
(as MessageBeep(-1) always does) and the others are silent. Beep=no
silences them all. Copy Windows' own DING.WAV, CHORD.WAV, CHIMES.WAV and
TADA.WAV into the Windows directory to hear those; where a file is not
there, MMSYSTEM makes a sound of its own of the same kind (`sounds.c`).

In a dialog, Enter presses the button drawn as the default one: the
focused push button, or else the dialog's default (`DM_GETDEFID`, `IDOK`
without one). The default follows the focus however it moves (Tab, a
mouse click, `SetFocus`); a control that asks for Enter in
`WM_GETDLGCODE` (an open drop-down list, an `ES_WANTRETURN` edit) keeps it.

## Building

Everything at once, each project in a fresh build directory under
`build/win`, into `apps/compiled/win31x`, laid out as the Windows directory
(`apps/api/ez-publish.cmake` has the places, `apps/compiled/README.md` tells
what goes where):

    apps/win/build_win.sh            # or apps\win\build_win.bat

Identical sources give identical files only with the same compiler, Pico SDK
and build type. The scripts fix the build type (MinSizeRel) and take the SDK
2.2.0 and the Arm GNU Toolchain 14_2_Rel1 of the Pico VS Code extension (or
`PICO_SDK_PATH` / `PICO_TOOLCHAIN_PATH`); they end with the compiler, the SDK
and a SHA-256 of every file, so two builds can be compared. All of it is
Thumb-2 code for the Cortex-M33 of an RP2350, without FPU registers
(`apps/api/cortex-m33.cmake`); what draws every pixel is built with `-O2`, the
rest for size. One project:

    cmake -S apps/win -B build-win                 # win31x/{win.com,winn.exe}
    cmake --build build-win
    cmake -S apps/windrv/vga800 -B build-vga800    # win31x/SYSTEM/VGA800.DRV
    cmake --build build-vga800
    cmake -S apps/winapps/progman -B build-pm      # win31x/PROGMAN.exe
    cmake --build build-pm
    cmake -S apps/winapps/prog98 -B build-p98      # win31x/PROG98.exe
    cmake --build build-p98
    cmake -S apps/winapps/notepad -B build-np      # win31x/NOTEPAD.exe
    cmake --build build-np
    cmake -S apps/winapps/demo -B build-demo       # win31x/DEMO.exe
    cmake --build build-demo

Host (needs `gcc-multilib`, the core is built 32-bit like the target; tasks
use `ucontext`):

    cd apps/win/host && make
    ./winhost scripts/tour.txt       # writes tour_*.ppm snapshots

The firmware runs the programs on another core, XRIP with its fast
interpreters. `xrip.sh` builds `test_ne_run` and `winhost` on that, as ARM
code under qemu-arm (packages `gcc-arm-linux-gnueabihf`, `qemu-user`):

    ./xrip.sh                                # the NE programs of make check
    ./xrip.sh scripts/ow32.txt PROGMAN       # a script, as ./winhost
    XRIP_STATS=1 ./xrip.sh -t scripts/ow32.txt PROGMAN   # with the traces (JITMODE 2); who ran the guest

Drive C: is the directory the test runs in, `C:` a link to it there that
winhost makes (the Windows directory `C:/HOSTWIN`, a full path for fopen
and for DOS alike: tasks run in their programs' directories); `A:` too
(a setup run from `A:\`). File Manager and the directory searches do not
list the links.

    ./winhost scripts/menus.txt      # menus, combo box, scroll bar
    ./winhost scripts/tasks.txt      # two DEMO tasks
    rm -f HOSTWIN/PROGMAN.INI
    ./winhost scripts/progman.txt PROGMAN    # the shell: groups (MDI), items, Run, exit
    ./winhost scripts/look95.txt     # DEMO in the look of Windows 95
    ./winhost scripts/prog98.txt PROG98      # the shell in that style: Start, folders, the taskbar
    ./winhost scripts/p98load.txt PROG98     # a busy program's taskbar button
    ./winhost scripts/p98files.txt PROG98    # copies, moves, the question, the Recycle Bin
    ./winhost scripts/p98links.txt PROG98    # shortcuts (.LNK), files dropped on programs
    ./winhost scripts/p98groups.txt PROG98   # the groups' items and files moved by the mouse
    ./winhost scripts/p98keys.txt PROG98     # Win, Win+E, Win+R, Win+D, Win+Tab, Win+Break
    ./winhost scripts/p98edge.txt PROG98     # the taskbar at the other edges, two rows, hidden
    ./winhost scripts/tray32.txt PROG98      # a Win32 program's icons beside the clock (TRAY32)
    ./winhost scripts/bar32.txt PROG98       # a Win32 program's bar, hot key, dropped files (BAR32)
    ./winhost scripts/style.txt 'CONTROL System'   # Style: SYSTEM.INI [boot] shell, Windows restarted
    ./winhost scripts/notepad.txt 'NOTEPAD HOSTWIN\README.TXT'   # editing, Find, Save As, Open
    ./winhost scripts/clock.txt CLOCK        # analog, digital
    ./winhost scripts/calc.txt CALC          # arithmetic, memory, Error
    ./winhost scripts/control.txt CONTROL    # colours, pattern, schemes (writes HOSTWIN/*.INI)
    ./winhost scripts/winfile.txt WINFILE    # tree, copy, move, rename, delete in HOSTWIN/DOCS
    ./winhost scripts/taskman.txt PROGMAN    # Task List: Ctrl+Esc, Switch To, Tile, End Task
    ./winhost scripts/mdimax.txt PROGMAN     # a maximized group in the menu bar, Alt+-
    ./winhost scripts/switch.txt PROGMAN     # Alt+Tab, Alt+Esc past a MessageBox; DEMO's Alt+letters
    ./winhost scripts/owwin.txt PROGMAN      # a Win16 program's window, on the i386 core
    ./winhost scripts/owmenu.txt PROGMAN     # its menu, accelerator, string, dialog
    ./winhost scripts/owdemo.txt PROGMAN     # controls, GDI, timers, memory, a file, subclassing
    ./winhost scripts/owfile.txt PROGMAN     # its C library's DOS calls: files, find, directory, date
    ./winhost scripts/owload.txt PROGMAN     # a busy program's window minimized, moved, sized
    ./winhost scripts/owres.txt PROGMAN      # its icons, cursor, bitmaps; text; a superclass
    ./winhost scripts/owkern.txt PROGMAN     # Catch/Throw, GetProcAddress, Open, Find, ShellAbout
    ./winhost scripts/owdll.txt PROGMAN      # its DLLs: imports, LoadLibrary, their data, heap, class
    ./winhost scripts/owfpu.txt PROGMAN      # floating point: sqrt, sin, exp, printf's %f (WIN87EM)
    ./winhost scripts/owapi.txt PROGMAN      # selectors, IsBad*Ptr, DialogBoxParam, class words, hooks
    ./winhost scripts/owgdi.txt PROGMAN      # arcs, FloodFill, regions, MM_ISOTROPIC, DIBs, EnumFonts
    ./winhost scripts/owapi2.txt PROGMAN     # clipboard, DlgDirList, placement, a call WINN has not
    ./winhost scripts/winmine.txt WINMINE    # marks, a lost game, Expert, Best Times
    ./winhost scripts/winhelp.txt PROGMAN    # Windows Help on WINNTEST.HLP (mkhlp.py)
    ./winhost scripts/winweb.txt 'WINWEB http://test/'   # the browser on mkweb.py's pages (host_net.c: the network)
    ./winhost scripts/owhelp.txt PROGMAN     # WinHelp from a Win16 program: context, keyword, quit
    ./winhost scripts/neinst.txt PROGMAN     # INT 21h's errors, "." and "..", locks, 0040h, named resources, icons, heaps
    ./winhost scripts/owdlg.txt PROGMAN      # COMMDLG: Color (full), Font, Print (no printer), GetFileTitle
    ./winhost scripts/owhook.txt PROGMAN     # COMMDLG's hooks and templates: Open, Color, Font, Find, Print
    ./winhost scripts/owdde.txt PROGMAN      # DDEML: a server and a client of its own, DdeAccessData
    ./winhost scripts/owreal.txt PROGMAN     # spooler, AbortProc, events, LockWindowUpdate, COM1 looped back
    ./winhost scripts/ow32p.txt PROGMAN      # Win32 printing: SetAbortProc, ResetDC, the spooler
    ./winhost scripts/ow32v.txt PROGMAN      # the rest of Win32s: Unicode, mappings, named objects, resources...
    ./winhost scripts/owctl.txt PROGMAN      # list box, combo box, edit control: Windows 3.1's styles
    ./winhost scripts/ow32c.txt PROGMAN      # the same from a Win32 program
    ./winhost scripts/owmisc.txt PROGMAN     # moveable local memory, KEYBOARD, OLECLI
    ./winhost scripts/owsnd.txt PROGMAN      # SOUND (tones on stderr), OLESVR
    ./winhost scripts/ow31.txt PROGMAN       # clipboard viewers, ClipCursor, bounds, EnumObjects...
    ./winhost scripts/owtt.txt PROGMAN       # TrueType: WINNTEST.FOT/.TTF (mkttf.py), outlines, metrics
    ./winhost scripts/owmore.txt PROGMAN     # a driver (OWDRV.DLL), keybd/mouse_event, SPI, wallpaper
    ./winhost scripts/owvfw.txt PROGMAN      # AVI files of an installed codec (OWVIDC.DRV), one that faults
    ./winhost scripts/ow95.txt PROGMAN       # SwitchStackTo, the visible area, Win95's KERNEL/USER
    ./winhost scripts/ow95x.txt PROGMAN      # old ordinals, the spooler, Win95's structures and 3D drawing
    ./winhost scripts/owmidi.txt PROGMAN     # MIDI streams on HOSTMIDI.DLL (host_midi.c, notes on stderr)
    ./winhost scripts/owprint.txt PROGMAN    # printing: PrintDlg, two pages on EPSON9 to OWPRINT.PRN
    ./winhost scripts/printers.txt CONTROL   # Control Panel's Printers (add, connect, setup) and Volume
    ./winhost scripts/prsetup.txt PROGMAN    # COMMDLG's Print Setup: landscape A4, printed across
    ./winhost scripts/owland.txt PROGMAN     # ExtDeviceMode, DeviceCapabilities, DEVMODE DCs, ResetDC
    ./winhost scripts/owmixer.txt PROGMAN    # the mixer API: lines, controls, details, notifications
    ./winhost scripts/owwave.txt PROGMAN     # waveOut and MCI on HOSTWAVE.DLL: blocks without gaps
    ./winhost scripts/logo.txt PROGMAN       # the logo (copy the BMPs into HOSTWIN first)
    ./winhost800 scripts/vga800.txt  # the VGA800 driver, built in
    ./winhostvga scripts/vga.txt     # the built-in VGA driver (640x480x16), Win16 programs too
    ./test_gdi                       # GDI sample sheet, gdi.ppm
    make check                       # NE: loader, gateway, trampoline; the programs on the i386 core

The applications are built into the harness; `HOSTWIN/` is the Windows
directory, with empty stand-ins for their files and a "DOS program". On
the host, drive `C:` is the harness directory itself.

## Memory

Win16 programs run in protected mode, and their segments (code, data, local
heaps, GlobalAlloc's) are in extended memory: WINN's own heap above the HMA,
which on the target is the guest's extended memory itself (the PSRAM; XMS
hands out the same memory, so WINN takes it from its heap, not from XMS).
SYSTEM.INI [memory] `ext=` kilobytes they may have of it at most (0: none);
without the key, as much as there is. When there is none, DOS memory blocks
(the upper memory blocks first when DOS has them). What Real Mode must reach
stays below 1M: the trampoline, each program's PSP and descriptor table,
`GlobalDOSAlloc`'s and DPMI 0100h's blocks. A growing segment (a local heap)
grows where it is when it can. On the host, `WINN_EXT_KB` (decimal) limits
the extended memory (8M) and `WINN_DOS_TOP` (hex) makes DOS's memory end
lower than 640K, as a fuller DOS has it.

The segments are managed as Windows 3.x's memory manager does: a program's
and its DLLs' code segments without PRELOAD (all but the entry's) are not
loaded at the start; their descriptors are not present, and the first
use of one (a far call, a far return, a segment register loaded with it;
WINN's own access of it: a string there) takes the #NP whose gate goes to
the gateway (`WIN_NE_SERVICE_NP`): the segment is read from its file again,
its fixups applied as at the load, and the instruction runs again.
DISCARDABLE code segments go when memory runs out (an allocation that
fails: the least recently used first, of all the programs), their
descriptors not present again, and come back the same way. Ring 0 code
takes no #NP: before WINN goes back to a waiting program the selectors its
gateway loads (DS, ES, an interrupt's CS) and a callback's procedure are
in memory. GetFreeSpace and DPMI 0500h count the discardable code as free,
GlobalCompact discards until a block of its size is free. (Paging, a swap
file: none. Data and resources stay where they are.)

A module is loaded a segment at a time: all its segments get their
selectors (and those that stay, their memory) first, then each is read into
a buffer, relocated and written to its place. When there is no memory for
the buffer, discardable code goes, too. LoadLibrary answers why a DLL did
not load: 2 no file, 8 no memory, 11 not one WINN can load; it can be tried
again. (Delphi 1.0 calls each of them "Could not find Expert": its
EXPTDEMO.DLL is what it loads last, when most of the memory is in use.)

## Keyboard

Alt+Tab and Alt+Esc switch between applications (to one waiting in a
modal dialog: to the dialog); Ctrl+Esc, or the Windows key, opens PROG98's
Start menu; without its taskbar Ctrl+Esc (as a double click on the desktop)
opens the Task List, `TASKMAN.EXE` or SYSTEM.INI [boot] `taskman.exe`, whose Cascade, Tile and Arrange Icons work on the desktop
through `CascadeChildWindows`, `TileChildWindows` and
`ArrangeIconicWindows`. The Menu key sends WM_CONTEXTMENU to the window with the
focus (with the look of Windows 95 Shift+F10 does, too); an edit control shows
Undo, Cut, Copy, Paste, Delete and Select All then. With SYSTEM.INI [debug] `trace=1`,
Ctrl+Alt+Shift+Esc writes `WINNTRAC.LOG` in the Windows directory: the last 256
calls Win16 programs made of WINN's (the task, the caller's CS:IP, the
call, DX:AX; one repeated from the same place counted), where their
last turns ended, and the programs' memory (extended and DOS's, DOS's
largest free block), for a program that hangs; and a line of the
TrueType fonts': their files read (ms), sizes made and kept, glyphs drawn
(ms), advances hinted, for text that draws slowly.

Set `trace.call` to a Win16 API name (for a native DLL, `MODULE.Export`)
to record the trace after that call returns in `WINNCALL.LOG`. Set
`trace.call.before` to a name to record the trace before entering the
call in `WINNENTR.LOG`; the last event identifies its caller. Both
settings can be used together to diagnose a call that may not return.

Ctrl+Shift switches between the US and Russian (Windows-1251) layouts.
Text is ANSI Windows-1251 and is drawn with the CP866 VGA font, or with
the fonts of the font files: their bytes as they are, so the raster files
must be the Windows-1251 ones (as a Russian Windows has them) for
Cyrillic; TrueType fonts map the characters to Unicode themselves.

## Not yet

Win32: threads (CreateThread fails), access violations (no paging: a bad
pointer reads what is there), the FPU's exceptions' own codes, Unicode
windows (Win32s has none either), ADVAPI32 but the registry, WINMM's
CALLBACK_EVENT and wave input, COMCTL32, OLE32, OLEAUT32, WSOCK32, MPR,
DDEML's Unicode functions, WM_NCCALCSIZE (never sent); VxDs. Of
its own, the Indeo codecs (Windows' are used), MSVIDEO.DLL and MSACM.DLL.
Print Manager's own view of the queue (PRINTMAN.EXE's undocumented
GetSpoolJob), printer drivers of Windows' own (.DRV files: WINN's are native DLLs), a
driver's private DEVMODE data, the mixer's inputs, `.GRP` files (`PROGMAN.INI` holds the groups as text), DLLs (`LoadLibrary`) of native applications;
Windows 95's and NT's additions to Win16 (WOW, the thunks to Win32,
paths, enhanced metafiles), BiDi, STRESS.DLL, the
undocumented CallProcInstance, InitLib and DoSignal (KERNEL's own, whose
arguments nothing tells) and Windows 2's GetContinuingTextExtent.
