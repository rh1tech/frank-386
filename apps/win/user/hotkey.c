/*
 * hotkey.c - the keys that are for no window: the ones a program asked for
 * (RegisterHotKey, WM_HOTKEY), and the Windows key while there is a taskbar
 * (SetTaskmanWindow): pressed and let go alone it opens the Start menu, with
 * another key it is a hot key of the shell's or nothing at all.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "user.h"

#define HOTKEYS 32
static struct {
    HWND  h;                        /* 0: the task's own */
    HTASK task;
    int   id;
    WORD  mods, vk;                 /* vk 0: free */
} hot[HOTKEYS];

/* The Windows key held for longer opens nothing: the firmware's own keys
 * (Win+F11, Win+F12) stop Windows for a while and it sees only this one */
#define ALONE_MS 1000
static int win_alone;               /* down, and no other key since */
static uint32_t win_since;
static int eaten;                   /* its release is not for a window either */

BOOL WINAPI RegisterHotKey(HWND h, int id, UINT mods, UINT vk)
{
    int at = -1;
    mods &= MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN;
    if (!vk || vk > 0xFE || (h && !IsWindow(h)))
        return FALSE;
    for (int i = HOTKEYS - 1; i >= 0; i--)
        if (!hot[i].vk)
            at = i;
        else if (hot[i].vk == vk && hot[i].mods == mods)
            return FALSE;           /* another's */
    if (at < 0)
        return FALSE;
    hot[at].h = h;
    hot[at].task = GetCurrentTask();
    hot[at].id = id;
    hot[at].mods = (WORD)mods;
    hot[at].vk = (WORD)vk;
    return TRUE;
}

BOOL WINAPI UnregisterHotKey(HWND h, int id)
{
    BOOL there = FALSE;
    for (int i = 0; i < HOTKEYS; i++)
        if (hot[i].vk && hot[i].h == h && hot[i].id == id && (h || hot[i].task == GetCurrentTask())) {
            hot[i].vk = 0;
            there = TRUE;
        }
    return there;
}

static UINT modifiers(void)
{
    return (GetKeyState(VK_MENU) < 0 ? MOD_ALT : 0) | (GetKeyState(VK_CONTROL) < 0 ? MOD_CONTROL : 0) |
           (GetKeyState(VK_SHIFT) < 0 ? MOD_SHIFT : 0) |
           (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0 ? MOD_WIN : 0);
}

/* a key as the driver has it, U.keys up to date: 1 if no window gets it */
int user_hotkey_key(int vk, int down, int was)
{
    const HWND bar = GetTaskmanWindow();
    if (vk == VK_LWIN || vk == VK_RWIN) {
        if (!bar)
            return 0;
        if (down && !was) {
            win_alone = 1;
            win_since = win_sys.input->ticks_ms();
        } else if (!down && win_alone) {
            win_alone = 0;
            if (win_sys.input->ticks_ms() - win_since < ALONE_MS && !GetSysModalWindow())
                user_shell_taskman();
        }
        return 1;
    }
    if (!down) {
        if (!eaten || vk != eaten)
            return 0;
        eaten = 0;
        return 1;
    }
    win_alone = 0;
    if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_CAPITAL || vk == VK_NUMLOCK ||
        vk == VK_SCROLL)
        return 0;
    const UINT mods = modifiers();
    for (int i = 0; i < HOTKEYS && !GetSysModalWindow(); i++) {
        if (hot[i].vk != vk || hot[i].mods != mods)
            continue;
        const LPARAM lp = MAKELPARAM(mods, vk);
        if (was)
            ;                       /* held: once */
        else if (hot[i].h)
            PostMessage(hot[i].h, WM_HOTKEY, (WPARAM)hot[i].id, lp);
        else
            PostAppMessage(hot[i].task, WM_HOTKEY, (WPARAM)hot[i].id, lp);
        eaten = vk;
        return 1;
    }
    if (!(mods & MOD_WIN) || !bar)
        return 0;
    eaten = vk;                     /* nobody's: not a letter typed either */
    return 1;
}

/* a mouse button with the Windows key held */
void user_hotkey_mouse(void) { win_alone = 0; }

void user_hotkey_window_gone(HWND h)
{
    for (int i = 0; i < HOTKEYS; i++)
        if (h && hot[i].h == h)
            hot[i].vk = 0;
}

void user_hotkey_task_ended(HTASK task)
{
    for (int i = 0; i < HOTKEYS; i++)
        if (hot[i].task == task)
            hot[i].vk = 0;
}
