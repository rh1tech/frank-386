#!/usr/bin/env python3
"""Write a Win32 program built by clang and lld for WINN's Win32 layer, with
no start-up code or C library; its source is here, the file as it came out
of the linker (zlib, base64).

    mkpe_clang.py NAME OUTPUT

TRAY32 (TRAY32.EXE): Windows 95's icons beside the clock: Shell_NotifyIconA
    and W, SHAppBarMessage, as its window shows them under PROG98: "icons:
    added 1, twice 0, wide 1, modified 1, none's 0 0", "bar: 1, edge 3,
    0,372-640,400, state 2"; the first icon is a STOP (its tip "TRAY32, an
    ANSI icon"), the second an "i" (its tip in Russian, from Unicode); a
    click: "icon 2: up 1"; the right button their menu: Count ("menu: 1"),
    Drop this icon ("dropped: 1"), Exit; a double click hides and shows the
    window; PROG98 started later: "TaskbarCreated 1". The icon it leaves
    goes with its window.

Built with

    clang -target i686-pc-windows-msvc -Os -ffreestanding -fno-stack-protector \\
        -mno-sse -march=i386 -c tray32.c
    llvm-dlltool -m i386 -k -d user32.def -l user32.lib     (shell32, kernel32,
        gdi32 too: a .def's EXPORTS are the functions declared, "TextOutA@20")
    lld-link /entry:start /subsystem:windows,4.0 /nodefaultlib /merge:.rdata=.text \\
        /out:TRAY32.EXE tray32.obj shell32.lib kernel32.lib gdi32.lib user32.lib
"""
import base64
import sys
import zlib

PROGRAMS = {
    'TRAY32': (
# /* TRAY32: Windows 95's icons beside the clock for a Win32 program:
#  * Shell_NotifyIconA and W, SHAppBarMessage, the messages the icons send,
#  * the menu of one, "TaskbarCreated"; its findings are its window's lines */
# typedef unsigned int UINT, DWORD, HWND, HICON, HMENU, HDC, HINST;
# typedef unsigned short WCHAR;
# typedef struct { int left, top, right, bottom; } RECT;
# typedef struct { int x, y; } POINT;
# typedef struct { HWND h; UINT msg, wp, lp; DWORD time; POINT pt; } MSG;
# typedef struct { HDC dc; int erase; RECT rc; int a, b; char r[32]; } PAINT;
# typedef unsigned (__stdcall *PROC)(HWND, UINT, UINT, UINT);
# typedef struct { UINT style; PROC proc; int c, w; HINST inst; HICON icon; UINT cur, bg;
#                  const char *menu, *name; } WNDCLASS;
# typedef struct { DWORD size; HWND h; UINT id, flags, msg; HICON icon; char tip[64]; } NIDA;
# typedef struct { DWORD size; HWND h; UINT id, flags, msg; HICON icon; WCHAR tip[64]; } NIDW;
# typedef struct { DWORD size; HWND h; UINT msg, edge; RECT rc; int lp; } ABD;
# #define F(r) __declspec(dllimport) r __stdcall
# F(int) Shell_NotifyIconA(DWORD, NIDA *);
# F(int) Shell_NotifyIconW(DWORD, NIDW *);
# F(UINT) SHAppBarMessage(DWORD, ABD *);
# F(HINST) GetModuleHandleA(const char *);
# F(void) ExitProcess(UINT);
# F(HICON) LoadIconA(HINST, UINT);
# F(UINT) LoadCursorA(HINST, UINT);
# F(int) RegisterClassA(WNDCLASS *);
# F(HWND) CreateWindowExA(DWORD, const char *, const char *, DWORD, int, int, int, int, HWND,
#                         HMENU, HINST, void *);
# F(int) GetMessageA(MSG *, HWND, UINT, UINT);
# F(int) DispatchMessageA(MSG *);
# F(UINT) DefWindowProcA(HWND, UINT, UINT, UINT);
# F(HDC) BeginPaint(HWND, PAINT *);
# F(int) EndPaint(HWND, PAINT *);
# F(int) InvalidateRect(HWND, RECT *, int);
# F(int) ShowWindow(HWND, int);
# F(int) IsWindowVisible(HWND);
# F(int) SetForegroundWindow(HWND);
# F(int) DestroyWindow(HWND);
# F(void) PostQuitMessage(int);
# F(UINT) RegisterWindowMessageA(const char *);
# F(HMENU) CreatePopupMenu(void);
# F(int) AppendMenuA(HMENU, UINT, UINT, const char *);
# F(int) TrackPopupMenu(HMENU, UINT, int, int, int, HWND, RECT *);
# F(int) DestroyMenu(HMENU);
# F(int) GetCursorPos(POINT *);
# F(int) TextOutA(HDC, int, int, const char *, int);
# __declspec(dllimport) int __cdecl wsprintfA(char *, const char *, ...);
#
# #define WM_ICON 0x464
# static char line[6][100];
# static UINT created;
# static int ups, menus, again;
#
# static void show(HWND h, int i) { (void)i; InvalidateRect(h, 0, 1); }
#
# static void icons(HWND h)
# {
#     static NIDA a;
#     static NIDW w;
#     static const char tip[] = "TRAY32, an ANSI icon";
#     static const WCHAR wtip[] = { 0x0422, 0x0440, 0x0435, 0x0439, ' ', '3', '2', 0 };
#     a.size = sizeof(a);
#     a.h = h;
#     a.id = 1;
#     a.flags = 7;
#     a.msg = WM_ICON;
#     a.icon = LoadIconA(0, 32515);       /* IDI_EXCLAMATION */
#     for (int i = 0; i < (int)sizeof(tip); i++)
#         a.tip[i] = tip[i];
#     w.size = sizeof(w);
#     w.h = h;
#     w.id = 2;
#     w.flags = 7;
#     w.msg = WM_ICON;
#     w.icon = LoadIconA(0, 32516);       /* IDI_ASTERISK */
#     for (int i = 0; i < 8; i++)
#         w.tip[i] = wtip[i];
#     int add = Shell_NotifyIconA(0, &a), twice = Shell_NotifyIconA(0, &a);
#     int wide = Shell_NotifyIconW(0, &w);
#     a.flags = 2;
#     a.icon = LoadIconA(0, 32513);       /* IDI_HAND */
#     int mod = Shell_NotifyIconA(1, &a);
#     a.id = 3;
#     wsprintfA(line[0], "icons: added %d, twice %d, wide %d, modified %d, none's %d %d", add, twice,
#               wide, mod, Shell_NotifyIconA(1, &a), Shell_NotifyIconA(2, &a));
# }
#
# static unsigned __stdcall proc(HWND h, UINT msg, UINT wp, UINT lp)
# {
#     if (msg == created && msg) {
#         wsprintfA(line[4], "TaskbarCreated %d", ++again);
#         show(h, 4);
#         return 0;
#     }
#     switch (msg) {
#     case WM_ICON:
#         if (lp == 0x202)                /* WM_LBUTTONUP */
#             wsprintfA(line[2], "icon %d: up %d", wp, ++ups);
#         else if (lp == 0x203)           /* WM_LBUTTONDBLCLK */
#             ShowWindow(h, IsWindowVisible(h) ? 0 : 5);
#         else if (lp == 0x205) {         /* WM_RBUTTONUP */
#             POINT p;
#             HMENU m = CreatePopupMenu();
#             AppendMenuA(m, 0, 101, "&Count");
#             AppendMenuA(m, 0, 102, "&Drop this icon");
#             AppendMenuA(m, 0x800, 0, 0);
#             AppendMenuA(m, 0, 103, "E&xit");
#             GetCursorPos(&p);
#             SetForegroundWindow(h);
#             TrackPopupMenu(m, 0x20, p.x, p.y, 0, h, 0);
#             DestroyMenu(m);
#         }
#         show(h, 2);
#         return 0;
#     case 0x111:                         /* WM_COMMAND */
#         if (wp == 101)
#             wsprintfA(line[3], "menu: %d", ++menus);
#         if (wp == 102) {
#             static NIDA d;
#             d.size = sizeof(d);
#             d.h = h;
#             d.id = 1;
#             wsprintfA(line[3], "dropped: %d", Shell_NotifyIconA(2, &d));
#         }
#         if (wp == 103)
#             DestroyWindow(h);
#         show(h, 3);
#         return 0;
#     case 0x0F: {                        /* WM_PAINT */
#         PAINT ps;
#         HDC dc = BeginPaint(h, &ps);
#         for (int i = 0; i < 6; i++) {
#             int n = 0;
#             while (line[i][n])
#                 n++;
#             TextOutA(dc, 8, 8 + 18 * i, line[i], n);
#         }
#         EndPaint(h, &ps);
#         return 0;
#     }
#     case 2:                             /* WM_DESTROY: its icons go with it */
#         PostQuitMessage(0);
#         return 0;
#     }
#     return DefWindowProcA(h, msg, wp, lp);
# }
#
# void __stdcall start(void)
# {
#     static WNDCLASS c;
#     static ABD b;
#     MSG m;
#     HINST inst = GetModuleHandleA(0);
#     c.proc = proc;
#     c.inst = inst;
#     c.icon = LoadIconA(0, 32515);
#     c.cur = LoadCursorA(0, 32512);
#     c.bg = 6;
#     c.name = "Tray32";
#     RegisterClassA(&c);
#     created = RegisterWindowMessageA("TaskbarCreated");
#     HWND h = CreateWindowExA(0, "Tray32", "TRAY32 - the icons beside the clock", 0x00CF0000, 60, 60,
#                              500, 170, 0, 0, inst, 0);
#     b.size = sizeof(b);
#     int got = SHAppBarMessage(5, &b);
#     wsprintfA(line[1], "bar: %d, edge %d, %d,%d-%d,%d, state %d", got, b.edge, b.rc.left, b.rc.top,
#               b.rc.right, b.rc.bottom, SHAppBarMessage(4, &b));
#     icons(h);
#     ShowWindow(h, 1);
#     while (GetMessageA(&m, 0, 0, 0) > 0)
#         DispatchMessageA(&m);
#     ExitProcess(0);
# }
        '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'
    ),
}
if len(sys.argv) != 3 or sys.argv[1] not in PROGRAMS:
    raise SystemExit('usage: mkpe_clang.py ' + '|'.join(PROGRAMS) + ' OUTPUT')
with open(sys.argv[2], 'wb') as f:
    f.write(zlib.decompress(base64.b64decode(PROGRAMS[sys.argv[1]])))
