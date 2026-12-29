/*
 * msg.c - message queue, input translation, timers, GetMessage family.
 *
 * One application, one thread: SendMessage is a direct call of the window
 * procedure. Input from the driver is turned into window messages when it
 * is polled (hit testing, capture, activation, double clicks), then queued
 * together with posted messages. WM_PAINT and WM_TIMER are generated when
 * the queue is empty, as in Windows.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <string.h>
#include "user.h"

static UINT dblclk_time = 500;      /* ms; WIN.INI [windows] DoubleClickSpeed */

void WINAPI SetDoubleClickTime(UINT ms) { dblclk_time = ms ? (ms > 5000 ? 5000 : ms) : 500; }
UINT WINAPI GetDoubleClickTime(void) { return dblclk_time; }

/* the left and right buttons exchanged at the input, for everyone */
static BOOL swap_buttons;
BOOL WINAPI SwapMouseButton(BOOL swap)
{
    BOOL was = swap_buttons;
    swap_buttons = swap != 0;
    return was;
}
int user_buttons_swapped(void) { return swap_buttons; }

#define QSIZE 256

static MSG queue[QSIZE];
static int16_t qchar[QSIZE];     /* key-down: character at post time, -1 none */
static HTASK qtask[QSIZE];      /* task the message is for (0: any) */
/* INPUT: the keyboard's, the mouse's, not posted; INPUT_USER: that for
 * USER's own loop (press.all). COMMAND: another task's (the taskbar's) to
 * minimize, restore or maximize the window, or for its system menu */
enum { POSTED, INPUT, INPUT_USER, COMMAND };
static uint8_t qinput[QSIZE];
static int putting_input;
static int last_char = -1;       /* of the last key message retrieved */
static MSG last_key;
static int q_head, q_count;
static int ctrl_shift_pending;

static uint32_t now_ms(void) { return GetTickCount(); }

/* ClipCursor's rectangle (right, bottom outside it); none: the screen */
static RECT clip_rc;
static int clip_on;

static void clip_point(int *x, int *y)
{
    if (!clip_on)
        return;
    if (*x < clip_rc.left) *x = clip_rc.left;
    if (*y < clip_rc.top) *y = clip_rc.top;
    if (*x >= clip_rc.right) *x = clip_rc.right - 1;
    if (*y >= clip_rc.bottom) *y = clip_rc.bottom - 1;
}


/* the task a window belongs to; 0 for the desktop (any task may serve) */
static HTASK wnd_task(HWND h)
{
    wwnd *w = user_wnd(h);
    return w ? w->task : 0;
}

static void q_put_t(const MSG *m, int ch, HTASK task)
{
    if (q_count == QSIZE)          /* full: drop the oldest */
        q_head = (q_head + 1) % QSIZE, q_count--;
    int i = (q_head + q_count) % QSIZE;
    queue[i] = *m;
    qchar[i] = (int16_t)ch;
    qtask[i] = task;
    qinput[i] = (uint8_t)putting_input;
    q_count++;
}

static void q_put_ch(const MSG *m, int ch) { q_put_t(m, ch, m->hwnd ? wnd_task(m->hwnd) : task_current()->h); }
static void q_put(const MSG *m) { q_put_ch(m, -1); }

static MSG *q_at(int i) { return &queue[(q_head + i) % QSIZE]; }

static void q_remove(int i)
{
    for (int k = i; k > 0; k--) {
        *q_at(k) = *q_at(k - 1);
        qchar[(q_head + k) % QSIZE] = qchar[(q_head + k - 1) % QSIZE];
        qtask[(q_head + k) % QSIZE] = qtask[(q_head + k - 1) % QSIZE];
        qinput[(q_head + k) % QSIZE] = qinput[(q_head + k - 1) % QSIZE];
    }
    q_head = (q_head + 1) % QSIZE;
    q_count--;
}

void user_post(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    MSG msg = { h, m, wp, lp, now_ms(), { U.mouse_x, U.mouse_y } };
    q_put(&msg);
    const UINT sc = (UINT)wp & 0xFFF0;
    if ((m == WM_POPUPSYSMENU ||
         (m == WM_SYSCOMMAND && (sc == SC_MINIMIZE || sc == SC_RESTORE || sc == SC_MAXIMIZE))) &&
        wnd_task(h) != task_current()->h)
        qinput[(q_head + q_count - 1) % QSIZE] = COMMAND;
}

int user_posted(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    for (int i = 0; i < q_count; i++) {
        const MSG *q = q_at(i);
        if (q->hwnd == h && q->message == m && q->wParam == wp && q->lParam == lp)
            return 1;
    }
    return 0;
}

void user_purge_window(HWND h)
{
    for (int i = q_count - 1; i >= 0; i--)
        if (q_at(i)->hwnd == h)
            q_remove(i);
}

BOOL WINAPI PostMessage(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (h == 0xFFFF) {
        for (wwnd *w = U.desktop->child; w; w = w->next)
            user_post(w->h, m, wp, lp);
        return TRUE;
    }
    if (h && !IsWindow(h))
        return FALSE;
    user_post(h, m, wp, lp);
    return TRUE;
}

BOOL WINAPI PostAppMessage(HTASK task, UINT m, WPARAM wp, LPARAM lp)
{
    if (!task_from_handle(task))
        return FALSE;
    MSG msg = { 0, m, wp, lp, now_ms(), { U.mouse_x, U.mouse_y } };
    q_put_t(&msg, -1, task);
    return TRUE;
}

void WINAPI PostQuitMessage(int code)
{
    wtask *t = task_current();
    t->quit = 1;
    t->quit_code = code;
}

/* the hooks' callers: Win16 programs' (0), Win32 programs' (1); what
 * types each has */
static unsigned hook_types, hook_types_of[2];
static LRESULT (*hook_calls[2])(int, int, WPARAM, LPARAM);

void user_set_hooks_of(int who, unsigned types,
                       LRESULT (*call)(int type, int code, WPARAM wp, LPARAM lp))
{
    if (who < 0 || who > 1)
        return;
    hook_types_of[who] = call ? types : 0;
    hook_calls[who] = call;
    hook_types = hook_types_of[0] | hook_types_of[1];
}

void user_set_hooks(unsigned types, LRESULT (*call)(int type, int code, WPARAM wp, LPARAM lp))
{
    user_set_hooks_of(0, types, call);
}

/* each caller with hooks of the type: the first's nonzero result */
static LRESULT hook_call(int type, int code, WPARAM wp, LPARAM lp)
{
    LRESULT r = 0;
    for (int who = 0; who < 2; who++)
        if ((hook_types_of[who] & USER_HOOK_BIT(type)) && hook_calls[who]) {
            LRESULT x = hook_calls[who](type, code, wp, lp);
            if (!r)
                r = x;
        }
    return r;
}

LRESULT user_hook(int type, int code, WPARAM wp, LPARAM lp)
{
    return hook_types & USER_HOOK_BIT(type) ? hook_call(type, code, wp, lp) : 0;
}

/* A modal loop's message (a dialog's, a menu's ...) to the message
 * filters: the system's, then the task's; nonzero, one of them took it */
BOOL WINAPI CallMsgFilter(LPMSG msg, int code)
{
    if (!msg)
        return FALSE;
    if (user_hook(WH_SYSMSGFILTER, code, 0, (LPARAM)(intptr_t)msg))
        return TRUE;
    return user_hook(WH_MSGFILTER, code, 0, (LPARAM)(intptr_t)msg) != 0;
}

/* WH_CALLWNDPROC's hooks with the message (they may subclass the window,
 * destroy it): its procedure then, NULL if it is gone */
static WNDPROC send_hook(HWND h, UINT m, WPARAM wp, LPARAM lp, int same)
{
    if (hook_types & USER_HOOK_BIT(WH_CALLWNDPROC)) {
        CWPSTRUCT cwp = { lp, wp, m, h };
        hook_call(WH_CALLWNDPROC, HC_ACTION, (WPARAM)same, (LPARAM)(intptr_t)&cwp);
    }
    wwnd *w = user_wnd(h);
    return w ? w->proc : NULL;
}

LRESULT WINAPI SendMessage(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (h == 0xFFFF) {
        for (wwnd *w = U.desktop->child, *n; w; w = n) {
            n = w->next;
            SendMessage(w->h, m, wp, lp);
        }
        return 0;
    }
    wwnd *w = user_wnd(h);
    if (!w || !w->proc)
        return 0;
    /* Keep the synchronous call, but attribute API calls inside its
     * window procedure to the window's owning task, not to the sender. */
    wtask *owner = task_from_handle(w->task);
    if (!owner || owner == task_current()) {
        WNDPROC proc = send_hook(h, m, wp, lp, 1);
        return proc ? proc(h, m, wp, lp) : 0;
    }
    wtask *previous = task_set_dispatch_owner(owner);
    task_lend(owner, 1);                /* it waits until the procedure returns */
    WNDPROC proc = send_hook(h, m, wp, lp, 0);
    LRESULT result = proc ? proc(h, m, wp, lp) : 0;
    task_lend(owner, -1);
    task_set_dispatch_owner(previous);
    return result;
}

LRESULT WINAPI CallWindowProc(WNDPROC proc, HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    return proc ? proc(h, m, wp, lp) : 0;
}

BOOL WINAPI InSendMessage(void) { return task_in_send_message(); }

/* ---------------------------------------------------------------- keyboard input */

static int key_down(int vk) { return (U.keys[vk & 0xFF] & 0x80) != 0; }

/* keys (and buttons) pressed since GetAsyncKeyState last asked (its bit 0:
 * a press and release between two of its calls, Word for Windows 1.0's
 * Esc, is seen) */
static uint8_t async_hit[256];

/* Shared layout state for the legacy KEYBOARD.DRV RusLat protocol. */
int WINAPI GetKeyboardLayoutN(void) { return U.layout; }
int user_keyboard_layout(void) { return GetKeyboardLayoutN(); }

void WINAPI SetKeyboardLayoutN(int russian)
{
    if (U.layout != (russian != 0)) {
        U.layout = russian != 0;
        user_shell_notify(HSHELL_LANGUAGE, NULL);
    }
}
void user_set_keyboard_layout(int russian) { SetKeyboardLayoutN(russian); }

/* EnableHardwareInput's: the keys and the mouse's buttons ignored */
static int input_off;

BOOL WINAPI EnableHardwareInput(BOOL enable)
{
    BOOL was = !input_off;
    input_off = !enable;
    return was;
}

/* the last input poll; an Alt+Tab USER does itself (unresponsive), the
 * switching running */
static uint32_t last_pump;
static HWND alt_tab_for;            /* the busy application's window */
static uint32_t alt_tab_when;
static int alt_tab_running;

/* a window whose task has not looked at its queue for a while, and is
 * not waiting for a message either */
static int not_looking(const wtask *t)
{
    return t && t->waiting != WTASK_WAIT_MESSAGE && t->waiting != WTASK_WAIT_EVENT &&
           now_ms() - t->queue_time >= 250u;
}

static int unresponsive(wwnd *w)
{
    return not_looking(task_from_handle(user_toplevel(w)->task));
}

/* A press on the frame of such a task's window (its caption, the boxes
 * there, its sizing border), that USER is at instead of the program: see
 * press_for_busy */
static struct {
    HWND  h;                        /* 0: none */
    HTASK task;
    POINT at;                       /* the mouse, as its loop has it */
    POINT up_at;
    int   up, esc;                  /* let go at up_at; Esc pressed */
    int   all;                      /* the system menu: all the input is its (INPUT_USER) */
    uint32_t time;
} press;

/* Alt+Space for such a window: its system menu, at the end of the poll */
static HWND alt_space_for;
static uint32_t alt_space_when;

void win_ddi_key_event(int vk, int sc, int down)
{
    if (input_off)
        return;
    vk &= 0xFF;
    /* keypad without NumLock: navigation keys */
    if (!(sc & 0x100) && !(U.keys[VK_NUMLOCK] & 1)) {
        static const uint8_t nav[10] = { VK_INSERT, VK_END, VK_DOWN, VK_NEXT, VK_LEFT,
                                         VK_CLEAR, VK_RIGHT, VK_HOME, VK_UP, VK_PRIOR };
        if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD0 + 9)
            vk = nav[vk - VK_NUMPAD0];
        else if (vk == VK_DECIMAL)
            vk = VK_DELETE;
    }
    const int menu = press.h && press.all;
    if (press.h && !menu && vk == VK_ESCAPE) {  /* the move or sizing USER does: not the program's */
        press.esc |= down;
        return;
    }
    int was = key_down(vk);
    if (down) {
        U.keys[vk] |= 0x80;
        async_hit[vk & 0xFF] = 1;
        if (!was)
            U.keys[vk] ^= 1;
    } else {
        U.keys[vk] &= 0x7F;
    }

    /* Ctrl+Shift alone switches the keyboard layout */
    if (vk == VK_SHIFT || vk == VK_CONTROL) {
        if (down && key_down(VK_SHIFT) && key_down(VK_CONTROL))
            ctrl_shift_pending = 1;
        else if (!down && ctrl_shift_pending) {
            ctrl_shift_pending = 0;
            user_set_keyboard_layout(!user_keyboard_layout());
        }
    } else if (down) {
        ctrl_shift_pending = 0;
    }

    int alt = key_down(VK_MENU), ctrl = key_down(VK_CONTROL);
    /* Ctrl+Alt+Shift+Esc dumps the trace without posting to a blocked queue. */
    if (vk == VK_ESCAPE && ctrl && key_down(VK_SHIFT) && alt) {
        if (down && !was)
            win_trace_dump();
        return;
    }
    /* a system-modal window has the keys: it active */
    if (down && GetSysModalWindow() && user_sysmodal_blocks(U.active))
        SetActiveWindow(GetSysModalWindow());
    if (user_hotkey_key(vk, down, was))
        return;
    /* Ctrl+Esc (also Ctrl+Shift+Esc) opens the Task List; the taskbar's
     * Start menu, if there is one, as the Windows key does. */
    if (vk == VK_ESCAPE && ctrl && !alt) {
        if (down && !was && U.desktop && !GetSysModalWindow() &&
            (key_down(VK_SHIFT) || !user_shell_taskman()))
            user_post(U.desktop->h, WM_SYSCOMMAND, SC_TASKLIST, 0);
        return;
    }
    wwnd *target = menu ? user_wnd(press.h) : U.focus;
    /* Alt+Tab while the active application does not look at its queue
     * (it loads, computes): USER switches without it, at the end of this
     * poll, not after its long work (Windows 3.1 had it wait) */
    if (vk == VK_TAB && alt && !ctrl && down && !menu && !alt_tab_running && U.active &&
        unresponsive(U.active)) {
        alt_tab_for = user_toplevel(U.active)->h;
        alt_tab_when = now_ms();
        return;
    }
    if (vk == VK_SPACE && alt && !ctrl && down && !press.h && !alt_tab_running && U.active &&
        unresponsive(U.active) && !GetSysModalWindow()) {
        alt_space_for = user_toplevel(U.active)->h;
        alt_space_when = now_ms();
        return;
    }
    int sys = (alt && !ctrl) || vk == VK_F10 || (vk == VK_MENU);
    if (!target) {
        target = U.active;
        sys = 1;
    }
    if (!target)
        return;
    UINT m = sys ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP);
    LPARAM lp = 1 | ((LPARAM)(sc & 0xFF) << 16) | ((sc & 0x100) ? (1L << 24) : 0) |
                (alt ? (1L << 29) : 0) | (was ? (1L << 30) : 0) |
                (down ? 0 : (LPARAM)(1UL << 31));
    /* the character depends on the shift state now, not when the
     * application gets around to TranslateMessage */
    unsigned char ch;
    int c = (down && user_vk_to_char(vk, sc, &ch)) ? ch : -1;
    MSG msg = { target->h, m, (WPARAM)vk, lp, now_ms(), { U.mouse_x, U.mouse_y } };
    putting_input = menu ? INPUT_USER : INPUT;
    q_put_ch(&msg, c);
    putting_input = 0;
}

int WINAPI GetKeyState(int vk)
{
    /* a 16-bit value in Win16: "down" is the sign bit, so "< 0" tests it */
    uint8_t s = U.keys[vk & 0xFF];
    return (int16_t)(((s & 0x80) ? 0x8000 : 0) | (s & 1));
}

int WINAPI GetAsyncKeyState(int vk)
{
    int hit = async_hit[vk & 0xFF];
    async_hit[vk & 0xFF] = 0;
    return (int16_t)((GetKeyState(vk) & 0x8000) | hit);
}

BOOL WINAPI TranslateMessage(const MSG *msg)
{
    if (msg->message != WM_KEYDOWN && msg->message != WM_SYSKEYDOWN)
        return FALSE;
    unsigned char ch;
    if (last_char >= 0 && msg->hwnd == last_key.hwnd && msg->message == last_key.message &&
        msg->wParam == last_key.wParam && msg->lParam == last_key.lParam) {
        ch = (unsigned char)last_char;
    } else {
        int sc = (int)((msg->lParam >> 16) & 0xFF) | ((msg->lParam & (1L << 24)) ? 0x100 : 0);
        if (!user_vk_to_char((int)msg->wParam, sc, &ch))
            return FALSE;
    }
    UINT m = msg->message == WM_SYSKEYDOWN ? WM_SYSCHAR : WM_CHAR;
    MSG c = *msg;
    c.message = m;
    c.wParam = ch;
    /* goes to the front so it follows its key-down */
    if (q_count == QSIZE)
        q_count--;
    q_head = (q_head + QSIZE - 1) % QSIZE;
    queue[q_head] = c;
    qchar[q_head] = -1;
    qtask[q_head] = wnd_task(c.hwnd);
    qinput[q_head] = POSTED;
    q_count++;
    return TRUE;
}

/* ---------------------------------------------------------------- mouse input */

static unsigned mk_flags(void)
{
    unsigned f = 0;
    if (U.buttons & 1) f |= MK_LBUTTON;
    if (U.buttons & 2) f |= MK_RBUTTON;
    if (U.buttons & 4) f |= MK_MBUTTON;
    if (key_down(VK_SHIFT)) f |= MK_SHIFT;
    if (key_down(VK_CONTROL)) f |= MK_CONTROL;
    return f;
}

static void post_mouse(wwnd *w, int hit, UINT client_msg, int x, int y)
{
    UINT m;
    WPARAM wp;
    LPARAM lp;
    if (press.h && !press.up && w->task == press.task) {
        if (client_msg == WM_LBUTTONUP) {       /* press_for_busy's loop has the mouse */
            press.up = 1;
            press.up_at = (POINT){ x, y };
        }
        return;
    }
    if (hit == HTCLIENT) {
        m = client_msg;
        wp = mk_flags();
        lp = MAKELPARAM(x - w->client.left, y - w->client.top);
    } else {
        m = client_msg - WM_MOUSEMOVE + WM_NCMOUSEMOVE;
        wp = (WPARAM)hit;
        lp = MAKELPARAM(x, y);
    }
    if (client_msg == WM_MOUSEMOVE && q_count) {
        MSG *last = q_at(q_count - 1);
        if (last->hwnd == w->h && last->message == m &&
            (qinput[(q_head + q_count - 1) % QSIZE] == INPUT_USER) == (press.h && press.all)) {
            last->wParam = wp;
            last->lParam = lp;
            last->time = now_ms();
            last->pt.x = x;
            last->pt.y = y;
            return;
        }
    }
    putting_input = press.h && press.all && w->task == press.task ? INPUT_USER : INPUT;
    user_post(w->h, m, wp, lp);
    putting_input = 0;
}

static void mouse_button(int x, int y, int btn, int down)
{
    static const UINT downs[3] = { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN };
    user_hotkey_mouse();
    UINT m = down ? downs[btn] : downs[btn] + 1;
    wwnd *w;
    int hit;
    if (U.capture) {
        w = U.capture;
        hit = HTCLIENT;
    } else {
        w = user_window_from_point(x, y, &hit);
        if (!w)
            return;
        if (user_sysmodal_blocks(w)) {  /* a system-modal window's time */
            if (down)
                MessageBeep(0);
            return;
        }
        if (hit == HTERROR) {
            if (down)
                MessageBeep(0);
            /* a click on a window disabled by a modal dialog brings the
             * application forward with the dialog active */
            if (down)
                user_switch_to(user_toplevel(w));
            return;
        }
        SendMessage(w->h, WM_SETCURSOR, w->h, MAKELPARAM(hit, m));
        if (down && w != U.desktop) {
            wwnd *top = user_toplevel(w);
            if (top != U.active && top != U.desktop) {
                LRESULT r = SendMessage(w->h, WM_MOUSEACTIVATE, top->h, MAKELPARAM(hit, m));
                if (r != MA_NOACTIVATE && IsWindow(top->h))
                    SetActiveWindow(top->h);
                if (r == MA_ACTIVATEANDEAT || !IsWindow(w->h))
                    return;
            }
        }
    }
    if (down) {
        uint32_t t = now_ms();
        int dbl = (w->cls->wc.style & CS_DBLCLKS) || hit != HTCLIENT;
        if (dbl && U.last_click_hwnd == w->h && U.last_click_msg == (int)m &&
            t - U.last_click_time < dblclk_time &&
            (x - U.last_click_x) * (x - U.last_click_x) < 16 &&
            (y - U.last_click_y) * (y - U.last_click_y) < 16) {
            m += 2;                                  /* xBUTTONDBLCLK */
            U.last_click_hwnd = 0;
        } else {
            U.last_click_hwnd = w->h;
            U.last_click_msg = (int)m;
            U.last_click_time = t;
            U.last_click_x = x;
            U.last_click_y = y;
        }
    }
    post_mouse(w, hit, m, x, y);
}

void win_ddi_mouse_event(int x, int y, unsigned buttons)
{
    int sw = win_sys.screen.width, sh = win_sys.screen.height;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= sw) x = sw - 1;
    if (y >= sh) y = sh - 1;
    clip_point(&x, &y);
    if (input_off)
        buttons = U.buttons;
    static unsigned events;
    const unsigned mine = ++events;
    int moved = x != U.mouse_x || y != U.mouse_y;
    U.mouse_x = x;
    U.mouse_y = y;
    cursor_move(x, y);
    if (moved) {
        wwnd *w;
        int hit;
        if (U.capture) {
            w = U.capture;
            hit = HTCLIENT;
        } else {
            w = user_window_from_point(x, y, &hit);
            if (w && user_sysmodal_blocks(w))
                hit = HTERROR;
            if (w && hit != HTERROR)
                SendMessage(w->h, WM_SETCURSOR, w->h, MAKELPARAM(hit, WM_MOUSEMOVE));
            else if (w)
                user_cursor_builtin(WCUR_ARROW);
        }
        if (mine != events)             /* a message loop in a procedure of theirs */
            return;                     /* has had later ones */
        if (w && hit != HTERROR)
            post_mouse(w, hit, WM_MOUSEMOVE, x, y);
    }
    if (swap_buttons)
        buttons = (buttons & ~3u) | ((buttons & 1u) << 1) | ((buttons >> 1) & 1u);
    unsigned changed = buttons ^ U.buttons;
    for (int b = 0; b < 3; b++) {
        if (!(changed & (1u << b)))
            continue;
        U.buttons ^= 1u << b;
        mouse_button(x, y, b, (buttons >> b) & 1);
        int vkb = b == 0 ? VK_LBUTTON : b == 1 ? VK_RBUTTON : VK_MBUTTON;
        U.keys[vkb] = (uint8_t)(((buttons >> b) & 1) ? 0x80 : 0);
        if ((buttons >> b) & 1)
            async_hit[vkb] = 1;
    }
}

void WINAPI GetCursorPos(LPPOINT pt)
{
    pt->x = U.mouse_x;
    pt->y = U.mouse_y;
}

void WINAPI SetCursorPos(int x, int y)
{
    clip_point(&x, &y);
    U.mouse_x = x;
    U.mouse_y = y;
    cursor_move(x, y);
}

void WINAPI ClipCursor(const RECT *rc)
{
    RECT scr = { 0, 0, win_sys.screen.width, win_sys.screen.height };
    clip_on = rc && IntersectRect(&clip_rc, rc, &scr);
    if (clip_on)
        SetCursorPos(U.mouse_x, U.mouse_y);
}

void WINAPI GetClipCursor(RECT *rc)
{
    if (!rc)
        return;
    if (clip_on)
        *rc = clip_rc;
    else
        SetRect(rc, 0, 0, win_sys.screen.width, win_sys.screen.height);
}

/* ---------------------------------------------------------------- timers */

typedef struct {
    HWND      hwnd;
    UINT      id;
    UINT      elapse;
    uint32_t  due;
    TIMERPROC proc;
    int       used, pending;
    HTASK     task;
    int       sys;              /* SetSystemTimer's: WM_SYSTIMER */
} wtimer;

#define NTIMERS 32
static wtimer timers[NTIMERS];
static UINT next_timer_id = 0x100;

static UINT set_timer(HWND h, UINT id, UINT elapse, TIMERPROC proc, int sys)
{
    if (elapse < 10)
        elapse = 10;
    if (!h)
        id = next_timer_id++;
    for (int i = 0; i < NTIMERS; i++)
        if (timers[i].used && timers[i].hwnd == h && timers[i].id == id &&
            timers[i].sys == sys) {
            timers[i].elapse = elapse;
            timers[i].due = now_ms() + elapse;
            timers[i].proc = proc;
            return id ? id : 1;
        }
    for (int i = 0; i < NTIMERS; i++)
        if (!timers[i].used) {
            timers[i] = (wtimer){ h, id, elapse, now_ms() + elapse, proc, 1, 0,
                                  h ? wnd_task(h) : task_current()->h, sys };
            return id ? id : 1;
        }
    return 0;
}

static BOOL kill_timer(HWND h, UINT id, int sys)
{
    for (int i = 0; i < NTIMERS; i++)
        if (timers[i].used && timers[i].hwnd == h && timers[i].id == id &&
            timers[i].sys == sys) {
            timers[i].used = 0;
            return TRUE;
        }
    return FALSE;
}

UINT WINAPI SetTimer(HWND h, UINT id, UINT elapse, TIMERPROC proc)
{
    return set_timer(h, id, elapse, proc, 0);
}

BOOL WINAPI KillTimer(HWND h, UINT id) { return kill_timer(h, id, 0); }

UINT WINAPI SetSystemTimer(HWND h, UINT id, UINT elapse, TIMERPROC proc)
{
    return set_timer(h, id, elapse, proc, 1);
}

BOOL WINAPI KillSystemTimer(HWND h, UINT id) { return kill_timer(h, id, 1); }

/* microseconds a timer tick: WINN's timers count milliseconds */
DWORD WINAPI GetTimerResolution(void) { return 1000; }

void user_kill_window_timers(HWND h)
{
    for (int i = 0; i < NTIMERS; i++)
        if (timers[i].used && timers[i].hwnd == h)
            timers[i].used = 0;
}

static int timer_due(HTASK task)
{
    uint32_t t = now_ms();
    for (int i = 0; i < NTIMERS; i++)
        if (timers[i].used && timers[i].task == task && (int32_t)(t - timers[i].due) >= 0)
            return 1;
    return 0;
}

static int timer_message(MSG *m, HWND filter, HTASK task, int remove, UINT first, UINT last)
{
    uint32_t t = now_ms();
    for (int i = 0; i < NTIMERS; i++) {
        wtimer *tm = &timers[i];
        UINT msg = tm->sys ? WM_SYSTIMER : WM_TIMER;
        if (!tm->used || tm->task != task || (int32_t)(t - tm->due) < 0)
            continue;
        if ((first || last) && (msg < first || msg > last))
            continue;
        if (filter && tm->hwnd != filter && !IsChild(filter, tm->hwnd))
            continue;
        if (remove)
            tm->due = t + tm->elapse;
        m->hwnd = tm->hwnd;
        m->message = tm->sys ? WM_SYSTIMER : WM_TIMER;
        m->wParam = tm->id;
        m->lParam = (LPARAM)(intptr_t)tm->proc;
        m->time = t;
        m->pt.x = U.mouse_x;
        m->pt.y = U.mouse_y;
        return 1;
    }
    return 0;
}

/* Windowless native system timers have an immediate (task-local) callback.
 * Unlike standard WM_TIMER / WM_SYSTIMER messages, multimedia playback
 * must not be starved behind pending mouse events, posts or WM_PAINT.
 * The callback runs after the DOS input poll, NOT from an IRQ. */
static void pump_native_system_timers(void)
{
    static int dispatching;
    if (dispatching)
        return;
    dispatching = 1;
    HTASK task = GetCurrentTask();
    uint32_t now = now_ms();
    for (int i = 0; i < NTIMERS; i++) {
        wtimer *tm = &timers[i];
        if (!tm->used || !tm->sys || tm->hwnd || !tm->proc ||
            tm->task != task || (int32_t)(now - tm->due) < 0)
            continue;
        /* Advance before the call: the callback may kill or replace itself,
         * yield, or enter a nested USER message loop. */
        TIMERPROC proc = tm->proc;
        UINT id = tm->id;
        tm->due = now + tm->elapse;
        proc(0, WM_SYSTIMER, id, now);
    }
    dispatching = 0;
}

/* ---------------------------------------------------------------- retrieval */

static int matches(const MSG *m, HWND h, UINT first, UINT last)
{
    if (h && m->hwnd != h && !IsChild(h, m->hwnd))
        return 0;
    if ((first || last) && (m->message < first || m->message > last))
        return 0;
    return 1;
}

static void press_for_busy(void);

/* An event asks windows' procedures (WM_NCHITTEST, WM_SETCURSOR), whose
 * program may be due for a turn meanwhile: that turn (Yield) does not poll,
 * a later event would be done within the earlier one and its buttons taken
 * for released, pressed again. A message loop of theirs does. */
static int polling;

static void pump_input(void)
{
    last_pump = now_ms();
    if (win_sys.input) {
        polling++;
        win_sys.input->poll();
        polling--;
    }
    last_pump = now_ms();
    pump_native_system_timers();
    user_caret_tick(last_pump);
    sound_service(last_pump);
    user_comm_poll();
    /* an Alt+Tab held back for a busy application: run where the keys
     * that follow come, its task's (its turn's end, a call of its) */
    if (alt_tab_for && last_pump - alt_tab_when >= 1000u)
        alt_tab_for = 0;                /* Alt long released: too late */
    if (alt_tab_for && !alt_tab_running && !press.h && U.active &&
        user_toplevel(U.active)->h == alt_tab_for && U.active->task == task_current()->h) {
        alt_tab_for = 0;
        alt_tab_running = 1;
        user_alt_tab(user_toplevel(U.active));
        alt_tab_running = 0;
    }
    press_for_busy();
}

/*
 * A program that loads or computes takes its messages after that: its window
 * could not be minimized, maximized, moved or sized until then (Windows 3.1
 * had it so). A press on the frame that waits in its queue is done by USER,
 * in the program's turn (a call of its, or its time slice's end), once the
 * program has not looked there for a while. Its window's procedure has the
 * messages of it, but WM_SIZE and WM_MOVE (user_tell): these come through
 * its queue, not into the middle of its work. The frame is drawn at once,
 * the client area empty: the rest is the program's WM_PAINT. The same for the
 * taskbar's button of the window: what it posts waits there too.
 *
 * So is one on the system menu's box, or Alt+Space, or the right button on a
 * caption of Windows 95's (menu.c): what USER does itself is done, the other
 * commands (Close, the program's own) are posted.
 */
/* a double click there to come: that closes the window, for the program */
static int box_clicked_twice(int i, HWND h)
{
    for (i++; i < q_count; i++) {
        const MSG *m = q_at(i);
        if (m->hwnd == h && m->message == WM_NCLBUTTONDBLCLK && m->wParam == HTSYSMENU)
            return 1;
    }
    return 0;
}

/* what USER does for the program: the message i of the queue, w's */
static int press_does(int i, const wwnd *w)
{
    const MSG *m = q_at(i);
    const int hit = (int)m->wParam;
    switch (qinput[(q_head + i) % QSIZE] == POSTED ? WM_NULL : m->message) {
    case WM_SYSCOMMAND:
    case WM_POPUPSYSMENU:
        return 1;
    case WM_NCRBUTTONUP:
        return U.look95 && (hit == HTCAPTION || hit == HTSYSMENU);
    case WM_NCLBUTTONDOWN:
        if (hit == HTSYSMENU)
            return !box_clicked_twice(i, w->h);
        /* fall through */
    case WM_NCLBUTTONDBLCLK:
        return hit == HTCAPTION || hit == HTMINBUTTON || hit == HTMAXBUTTON ||
               (hit >= HTLEFT && hit <= HTBOTTOMRIGHT);
    default:
        return 0;
    }
}

static int press_find(HTASK task)
{
    for (int i = 0; i < q_count; i++) {
        const wwnd *w = qtask[(q_head + i) % QSIZE] == task ? user_wnd(q_at(i)->hwnd) : NULL;
        if (w && w->parent == U.desktop && !(w->style & WS_DISABLED) && press_does(i, w))
            return i;
    }
    return -1;
}

/* m to its window's procedure, USER's loops there with the input */
static void press_send(wtask *me, const MSG *m, int all)
{
    const uint32_t looked = me->queue_time;
    press.task = me->h;
    press.h = m->hwnd;
    press.all = all;
    press.time = m->time;
    SendMessage(m->hwnd, m->message, m->wParam, m->lParam);
    press.h = 0;
    press.all = 0;
    for (int i = 0; i < q_count; i++)   /* what they left is the program's */
        if (qinput[(q_head + i) % QSIZE] == INPUT_USER)
            qinput[(q_head + i) % QSIZE] = INPUT;
    me->queue_time = looked;            /* the program itself has not */
    wwnd *w = user_wnd(m->hwnd);
    if (w)
        user_paint_for_busy(w);
    /* the desktop, there may be no other program to have it painted. Not
     * UpdateWindow: that has its children paint too, this program's window
     * among them */
    if (U.desktop->update.n)
        SendMessage(U.desktop->h, WM_PAINT, 0, 0);
}

static void press_for_busy(void)
{
    wtask *me = task_current();
    if (alt_space_for && last_pump - alt_space_when >= 1000u)
        alt_space_for = 0;
    if (press.h || alt_tab_running || (!q_count && !alt_space_for) || task_in_send_message() ||
        me->quit || !not_looking(me) || (hook_types & USER_HOOK_BIT(WH_MOUSE)))
        return;
    if (alt_space_for && wnd_task(alt_space_for) == me->h) {
        MSG m = { alt_space_for, WM_SYSCOMMAND, SC_KEYMENU, ' ', last_pump,
                  { U.mouse_x, U.mouse_y } };
        alt_space_for = 0;
        /* the Alt that waits for the program is not one alone (its menu bar) */
        for (int i = q_count - 1; i >= 0; i--)
            if (qtask[(q_head + i) % QSIZE] == me->h && q_at(i)->message == WM_SYSKEYDOWN &&
                q_at(i)->wParam == VK_MENU)
                q_remove(i);
        press.up = 1;
        press.esc = 0;
        press_send(me, &m, 1);
        return;
    }
    int i = press_find(me->h);
    if (i < 0)
        return;
    const MSG m = *q_at(i);
    const int left = m.message == WM_NCLBUTTONDOWN || m.message == WM_NCLBUTTONDBLCLK;
    const int box = left && m.wParam == HTSYSMENU;
    const int menu = box || m.message == WM_NCRBUTTONUP || m.message == WM_POPUPSYSMENU;
    q_remove(i);
    press.up = press.esc = 0;
    press.at = (POINT){ (int16_t)LOWORD(m.lParam), (int16_t)HIWORD(m.lParam) };
    /* let go meanwhile: that message is not the program's either */
    for (; left && i < q_count; i++) {
        const MSG *u = q_at(i);
        if (qtask[(q_head + i) % QSIZE] == me->h && qinput[(q_head + i) % QSIZE] &&
            (u->message == WM_NCLBUTTONUP || u->message == WM_LBUTTONUP)) {
            press.up = 1;
            press.up_at = u->pt;
            q_remove(i);
            break;
        }
    }
    if (!press.up && !(U.buttons & 1)) {
        press.up = 1;
        press.up_at = press.at;
    }
    /* the box clicked again as nothing came: once is enough */
    for (int k = q_count - 1; k >= i && box; k--)
        if (q_at(k)->hwnd == m.hwnd && q_at(k)->wParam == HTSYSMENU &&
            (q_at(k)->message == WM_NCLBUTTONDOWN || q_at(k)->message == WM_NCLBUTTONUP))
            q_remove(k);
    /* what was there when it was pressed: a press before may have moved it */
    if ((left || m.message == WM_NCRBUTTONUP) &&
        (int)SendMessage(m.hwnd, WM_NCHITTEST, 0, m.lParam) != (int)m.wParam)
        return;
    /* keys pressed after the click are the menu's */
    for (int k = i; k < q_count && menu; k++)
        if (qtask[(q_head + k) % QSIZE] == me->h && qinput[(q_head + k) % QSIZE] == INPUT &&
            q_at(k)->message >= WM_KEYFIRST && q_at(k)->message <= WM_KEYLAST)
            qinput[(q_head + k) % QSIZE] = INPUT_USER;
    press_send(me, &m, menu);
}

/* nc.c's loops while a button is held, for press_for_busy: the mouse as it
 * is, not messages from the queue, which has some for the program too. -1:
 * not one of these; 1 with a message, 0 none yet. */
int user_press_track(MSG *m, POINT *pt)
{
    if (!press.h || press.task != task_current()->h)
        return -1;
    if (press.all) {
        pump_input();
        for (int i = 0; i < q_count; i++)
            if (qinput[(q_head + i) % QSIZE] == INPUT_USER) {
                *m = *q_at(i);
                *pt = m->pt;
                q_remove(i);
                return 1;
            }
        *pt = (POINT){ U.mouse_x, U.mouse_y };
        if (!task_yield() && win_sys.input)
            win_sys.input->idle();
        return 0;
    }
    if (!press.up)
        pump_input();
    const POINT now = press.up ? press.up_at : (POINT){ U.mouse_x, U.mouse_y };
    memset(m, 0, sizeof(*m));
    m->hwnd = press.h;
    *pt = now;
    if (press.esc) {
        press.esc = 0;
        m->message = WM_KEYDOWN;
        m->wParam = VK_ESCAPE;
        return 1;
    }
    if (now.x != press.at.x || now.y != press.at.y) {
        press.at = now;
        m->message = WM_MOUSEMOVE;
        return 1;
    }
    if (press.up) {
        m->message = WM_LBUTTONUP;
        return 1;
    }
    if (!task_yield() && win_sys.input)
        win_sys.input->idle();
    return 0;
}

/* where the button went down (press_for_busy's), as the mouse is by now
 * elsewhere */
int user_press_from(POINT *pt)
{
    if (!press.h || press.all || press.task != task_current()->h)
        return 0;
    *pt = press.at;
    return 1;
}

/* a menu of the window is for its busy program: when it was pressed */
int user_press_menu(const wwnd *w, uint32_t *when)
{
    if (!press.h || !press.all || w->h != press.h)
        return 0;
    if (when)
        *when = press.time;
    return 1;
}

/* WM_SIZE, WM_MOVE: sent, but posted if it is USER that sizes the window
 * for the busy program (the last of them only) */
void user_tell(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!press.h || wnd_task(h) != press.task) {
        SendMessage(h, msg, wp, lp);
        return;
    }
    for (int i = q_count - 1; i >= 0; i--)
        if (q_at(i)->hwnd == h && q_at(i)->message == msg)
            q_remove(i);
    user_post(h, msg, wp, lp);
}

/* ---------------------------------------------------------------- busy */

/* The core's long work (win_busy): the driver's track every 5 ms (or 256
 * calls, for a driver whose clock stands meanwhile); input waiting 50 ms
 * asks for a turn. Not a count of calls that fits: after many quick ones
 * the slow ones that followed, a picture read from the card, left the
 * cursor where it was for seconds. */
#define TRACK_MS    5u
#define TRACK_CALLS 256u
#define TURN_MS     50u
static uint32_t last_track;
static unsigned track_count;

int win_busy(void)
{
    const win_input_driver *in = win_sys.input;
    if (!in)
        return 0;
    if (in->ddi_version >= 3 && in->track &&
        (now_ms() - last_track >= TRACK_MS || ++track_count >= TRACK_CALLS)) {
        track_count = 0;
        in->track();
        last_track = now_ms();
    }
    return now_ms() - last_pump >= TURN_MS;
}

/* A program that computes, or calls and calls, gives the others a turn (and
 * the input, and what plays) so long after the last. The turn costs the
 * board 0.5 ms and more. */
#define PROGRAM_MS  8u
int user_turn_due(void) { return now_ms() - last_pump >= PROGRAM_MS; }

void win_ddi_mouse_track(int x, int y)
{
    int sw = win_sys.screen.width, sh = win_sys.screen.height;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= sw) x = sw - 1;
    if (y >= sh) y = sh - 1;
    clip_point(&x, &y);
    if (!input_off)
        cursor_move(x, y);      /* U.mouse_x/y stay: the next event moves */
}

void user_cursor_refresh(void)
{
    int hit;
    wwnd *w = U.capture || !U.desktop ? NULL : user_window_from_point(U.mouse_x, U.mouse_y, &hit);
    if (w && hit != HTERROR)
        SendMessage(w->h, WM_SETCURSOR, w->h, MAKELPARAM(hit, WM_MOUSEMOVE));
    else if (w)
        user_cursor_builtin(WCUR_ARROW);
}

/* One pass; 1 = message, 0 = nothing, -1 = WM_QUIT. */
/* A button went down in a child window: its parents hear of it
 * (WM_PARENTNOTIFY, position in each parent's client coordinates), as the
 * message is taken from the queue, on the receiving task. */
static void parent_notify(const MSG *m)
{
    UINT msg = m->message;
    if (msg >= WM_NCMOUSEMOVE && msg <= WM_NCMBUTTONDBLCLK)
        msg += WM_MOUSEMOVE - WM_NCMOUSEMOVE;
    if (msg != WM_LBUTTONDOWN && msg != WM_RBUTTONDOWN && msg != WM_MBUTTONDOWN)
        return;
    for (wwnd *w = user_wnd(m->hwnd); w && (w->style & WS_CHILD) && w->parent &&
         !(w->exstyle & WS_EX_NOPARENTNOTIFY); w = w->parent) {
        wwnd *p = w->parent;
        HWND ph = p->h;
        SendMessage(ph, WM_PARENTNOTIFY, msg,
                    MAKELPARAM(m->pt.x - p->client.left, m->pt.y - p->client.top));
        if (!IsWindow(ph) || !IsWindow(w->h))
            break;
    }
}

static int quit_message(MSG *out, wtask *t, int remove)
{
    memset(out, 0, sizeof(*out));
    out->message = WM_QUIT;
    out->wParam = (WPARAM)t->quit_code;
    if (remove)
        t->quit = 0;
    return -1;
}

/* The keyboard's and the mouse's hooks with input a task takes (removed:
 * HC_ACTION, looked at: HC_NOREMOVE), the keyboard's and the mouse's own,
 * not a message posted: nonzero, it is to be thrown away. Not again while
 * one of them runs. */
static int input_hooking;

static int input_hooked_away(const MSG *m, int remove)
{
    int key = m->message >= WM_KEYDOWN && m->message <= WM_SYSKEYUP &&
              m->message != WM_CHAR && m->message != WM_DEADCHAR &&
              m->message != WM_SYSCHAR && m->message != WM_SYSDEADCHAR;
    int nc = m->message >= WM_NCMOUSEMOVE && m->message <= WM_NCMBUTTONDBLCLK;
    int mouse = nc || (m->message >= WM_MOUSEFIRST && m->message <= WM_MOUSELAST);
    if (input_hooking || (!key && !mouse) ||
        !(hook_types & USER_HOOK_BIT(key ? WH_KEYBOARD : WH_MOUSE)))
        return 0;
    int code = remove ? HC_ACTION : HC_NOREMOVE;
    LRESULT r;
    input_hooking = 1;
    if (key) {
        r = hook_call(WH_KEYBOARD, code, m->wParam, m->lParam);
    } else {
        MOUSEHOOKSTRUCT mh = { m->pt, m->hwnd, nc ? (UINT)m->wParam : (UINT)HTCLIENT, 0 };
        r = hook_call(WH_MOUSE, code, m->message, (LPARAM)(intptr_t)&mh);
    }
    input_hooking = 0;
    return r != 0;
}

/* the queued message just like m, if it is still there: gone */
static void q_drop(const MSG *m)
{
    for (int i = 0; i < q_count; i++)
        if (!memcmp(q_at(i), m, sizeof(*m))) {
            q_remove(i);
            return;
        }
}

static int get_one(MSG *out, HWND h, UINT first, UINT last, int remove)
{
    wtask *me = task_current();
    me->queue_time = now_ms();          /* before the input: it is not busy any more */
    pump_input();
    /* A committed exit must not drain queued GUI input or begin a paint. */
    if (U.shutting_down && me->quit)
        return quit_message(out, me, remove);
    for (int i = 0; i < q_count; i++) {
        MSG *m = q_at(i);
        if (m->hwnd && !IsWindow(m->hwnd)) {
            q_remove(i--);
            continue;
        }
        HTASK owner = qtask[(q_head + i) % QSIZE];
        if (owner && owner != me->h)
            continue;
        if (!matches(m, h, first, last))
            continue;
        MSG got = *m;
        int ch = qchar[(q_head + i) % QSIZE], input = qinput[(q_head + i) % QSIZE];
        if (remove)
            q_remove(i);
        if ((input == INPUT || input == INPUT_USER) && input_hooked_away(&got, remove)) {   /* the queue may have changed */
            if (!remove)
                q_drop(&got);
            i = -1;
            continue;
        }
        *out = got;
        if (got.message == WM_KEYDOWN || got.message == WM_SYSKEYDOWN) {
            last_key = got;
            last_char = ch;
        }
        if (remove)
            parent_notify(out);
        return 1;
    }
    if (me->quit)
        return quit_message(out, me, remove);
    if (!first || (WM_PAINT >= first && WM_PAINT <= last)) {
        wwnd *w = user_find_paint_for(me->h, h);
        if (w) {
            memset(out, 0, sizeof(*out));
            out->hwnd = w->h;
            out->message = WM_PAINT;
            out->time = now_ms();
            out->pt.x = U.mouse_x;
            out->pt.y = U.mouse_y;
            return 1;
        }
    }
    MSG t;
    if (timer_message(&t, h, me->h, remove, first, last)) {
        *out = t;
        return 1;
    }
    return 0;
}

/* What the task's queue has (QS_*), current and new alike: input (keys,
 * the mouse's moves and buttons), posted messages, a timer due, a window
 * to paint. Sent messages are delivered at once: never any. */
DWORD WINAPI GetQueueStatus(UINT flags)
{
    pump_input();
    wtask *me = task_current();
    UINT has = 0;
    for (int i = 0; i < q_count; i++) {
        HTASK owner = qtask[(q_head + i) % QSIZE];
        UINT m = q_at(i)->message;
        if (owner && owner != me->h)
            continue;
        if (m >= WM_KEYFIRST && m <= WM_KEYLAST)
            has |= QS_KEY;
        else if (m == WM_MOUSEMOVE || m == WM_NCMOUSEMOVE)
            has |= QS_MOUSEMOVE;
        else if ((m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) ||
                 (m >= WM_NCMOUSEMOVE && m <= WM_NCMBUTTONDBLCLK))
            has |= QS_MOUSEBUTTON;
        else
            has |= QS_POSTMESSAGE;
    }
    if (timer_due(me->h))
        has |= QS_TIMER;
    if (user_find_paint(me->h))
        has |= QS_PAINT;
    has &= flags;
    return MAKELONG(has, has);
}

BOOL WINAPI GetInputState(void)
{
    return (LOWORD(GetQueueStatus(QS_INPUT)) & QS_INPUT) != 0;
}

/* a sent message is handled as it is sent: nobody waits for a reply */
void WINAPI ReplyMessage(LRESULT result) { (void)result; }

/* the keys as WINN has them: bit 7 down, bit 0 toggled */
void WINAPI GetKeyboardState(BYTE *keys) { memcpy(keys, U.keys, sizeof(U.keys)); }
void WINAPI SetKeyboardState(const BYTE *keys) { memcpy(U.keys, keys, sizeof(U.keys)); }

/* Windows' start sound: from the first idle turn on (the shell and what it
 * started have painted) the shell plays it, as its message loop feeds it */
static enum { NOT_IDLE, START_DUE, STARTED } start_sound;

/* Nothing for this task: let the others run, or idle when nobody can. */
static void wait_turn(void)
{
    wtask *me = task_current();
    if (start_sound == START_DUE && GetCurrentTask() == task_shell()) {
        start_sound = STARTED;
        user_event_sound("SystemStart", 0);
    }
    task_started(me);
    me->waiting = WTASK_WAIT_MESSAGE;
    if (!task_yield()) {
        /* The kernel's idle task need not run again after it yields to the
         * shell (e.g. when Startup launches another task immediately).
         * Complete the splash transition on the first true idle turn. */
        win_logo_end();
        if (start_sound == NOT_IDLE) {
            start_sound = START_DUE;
            PostAppMessage(task_shell(), WM_NULL, 0, 0);
        } else {
            task_idle();
        }
    }
    me->waiting = WTASK_WAIT_NONE;
}

/* WH_GETMESSAGE's hooks with a message retrieved (they may change it) */
static void got_message(MSG *msg)
{
    if (hook_types & USER_HOOK_BIT(WH_GETMESSAGE))
        hook_call(WH_GETMESSAGE, HC_ACTION, 0, (LPARAM)(intptr_t)msg);
}

BOOL WINAPI GetMessage(LPMSG msg, HWND h, UINT first, UINT last)
{
    /* WinExec waits for the message loop, even if a message is already queued. */
    task_started(task_current());
    for (;;) {
        int r = get_one(msg, h, first, last, 1);
        if (r) {
            got_message(msg);
            U.cur_msg = *msg;
            return r > 0;
        }
        wait_turn();
    }
}

/* Win16: finding nothing yields to the other tasks (unless PM_NOYIELD),
 * then gives the system its idle turn (time goes on for a program waiting
 * in a PeekMessage loop, Write's blinking caret, though it keeps having
 * work). USER's own loops (menus, capture) idle themselves: user_peek,
 * without. */
static BOOL peek(LPMSG msg, HWND h, UINT first, UINT last, UINT flags, int idle)
{
    int r = get_one(msg, h, first, last, flags & PM_REMOVE);
    if (r) {
        got_message(msg);
        U.cur_msg = *msg;
    } else {
        if (!alt_tab_running)           /* not USER's switching in its turn */
            task_started(task_current());   /* a game's loop: nothing waiting for it */
        if (!(flags & PM_NOYIELD)) {
            task_yield();
            if (idle && win_sys.input)
                win_sys.input->idle();
        }
    }
    return r != 0;
}

BOOL WINAPI PeekMessage(LPMSG msg, HWND h, UINT first, UINT last, UINT flags)
{
    return peek(msg, h, first, last, flags, 1);
}

BOOL user_peek(LPMSG msg, HWND h, UINT first, UINT last, UINT flags)
{
    return peek(msg, h, first, last, flags, 0);
}

BOOL WINAPI WaitMessage(void)
{
    MSG m;
    while (!get_one(&m, 0, 0, 0, 0))
        wait_turn();
    return TRUE;
}

BOOL WINAPI Yield(void)
{
    if (!polling)
        pump_input();
    task_yield();
    return TRUE;
}

/* the task's event (PostEvent's; a message for it too, as Windows' own
 * PostMessage posts one): FALSE if there was one, TRUE after waiting */
BOOL WINAPI WaitEvent(HTASK task)
{
    wtask *me = task_current();
    if (task && task_from_handle(task) != me)
        return FALSE;
    if (me->events > 0) {
        me->events--;
        return FALSE;
    }
    task_started(me);
    while (!me->events && !user_task_has_work(me->h)) {
        me->waiting = WTASK_WAIT_EVENT;
        pump_input();
        if (!task_yield())
            task_idle();
    }
    me->waiting = WTASK_WAIT_NONE;
    if (me->events > 0)
        me->events--;
    return TRUE;
}

/* ---------------------------------------------------------------- tasks */

void user_poll_input(void) { pump_input(); }

int user_task_has_work(HTASK task)
{
    wtask *t = task_from_handle(task);
    if (t && t->quit)
        return 1;
    for (int i = 0; i < q_count; i++)
        if (qtask[(q_head + i) % QSIZE] == task || !qtask[(q_head + i) % QSIZE])
            return 1;
    return user_find_paint(task) != NULL || timer_due(task);
}

/* Ask every top-level window, then end all applications (Windows ends
 * with its shell); how it ends noted for WIN.COM (task.c) */
static BOOL end_session(void)
{
    if (U.shutting_down)
        return TRUE;
    /* Show progress through potentially slow task queries and SD writes. */
    cursor_wait_begin();
    for (wwnd *w = U.desktop->child; w; w = w->next)
        if (!SendMessage(w->h, WM_QUERYENDSESSION, 0, 0)) {
            cursor_wait_end();
            return FALSE;
        }
    user_event_sound("SystemExit", 1);  /* Windows' exit sound, to its end */
    /* Keep the last complete frame (including a confirmation dialog) until
     * the display is shut down; no half-painted desktop underneath it. */
    U.shutting_down = 1;
    for (wwnd *w = U.desktop->child, *n; w; w = n) {
        n = w->next;
        SendMessage(w->h, WM_ENDSESSION, TRUE, 0);
    }
    task_quit_all();
    return TRUE;
}

/* its low word: EW_RESTARTWINDOWS, EW_REBOOTSYSTEM, else DOS's exit code */
BOOL WINAPI ExitWindows(DWORD code, UINT reserved)
{
    (void)reserved;
    if (U.shutting_down)
        return TRUE;
    if (!end_session())
        return FALSE;
    UINT c = LOWORD(code);
    win_end_set(c == EW_RESTARTWINDOWS ? WIN_END_RESTART : c == EW_REBOOTSYSTEM ? WIN_END_REBOOT :
                WIN_END_EXIT, NULL, NULL, (int)(c & 0xff));
    return TRUE;
}

/* Windows left to run a DOS program (exe found as OpenFile finds it), then
 * started again (WIN.COM); FALSE if the program is not there or a window
 * refused to end */
BOOL WINAPI ExitWindowsExec(LPCSTR exe, LPCSTR params)
{
    OFSTRUCT of;
    if (!exe || !*exe || U.shutting_down)
        return FALSE;
    memset(&of, 0, sizeof(of));
    if (OpenFile(exe, &of, OF_EXIST) == HFILE_ERROR)
        return FALSE;
    if (!end_session())
        return FALSE;
    win_end_set(WIN_END_EXEC, of.szPathName, params ? params : "", 0);
    return TRUE;
}

/* A task ended: its windows, timers and messages go. */
void user_task_ended(HTASK task)
{
    user_clipboard_task_ended(task);
    user_comm_task_ended(task);
    print_task_ended(task);
    for (int again = 1; again;) {
        again = 0;
        for (wwnd *w = U.desktop->child; w; w = w->next)
            if (w->task == task) {
                DestroyWindow(w->h);
                again = 1;
                break;
            }
    }
    for (int i = 0; i < NTIMERS; i++)
        if (timers[i].used && timers[i].task == task)
            timers[i].used = 0;
    user_shell_task_ended(task);
    user_hotkey_task_ended(task);
    user_drop_task_ended(task);
    user_unregister_task_classes(task);
    for (int i = q_count - 1; i >= 0; i--)
        if (qtask[(q_head + i) % QSIZE] == task)
            q_remove(i);
}

DWORD WINAPI GetMessagePos(void) { return (DWORD)MAKELONG(U.cur_msg.pt.x, U.cur_msg.pt.y); }
LONG WINAPI GetMessageTime(void) { return (LONG)U.cur_msg.time; }

LONG WINAPI DispatchMessage(const MSG *msg)
{
    if (msg->message == WM_TIMER && msg->lParam) {
        TIMERPROC p = (TIMERPROC)(intptr_t)msg->lParam;
        p(msg->hwnd, WM_TIMER, (UINT)msg->wParam, GetTickCount());
        return 0;
    }
    if (!msg->hwnd)
        return 0;
    wwnd *w = user_wnd(msg->hwnd);
    if (!w)
        return 0;
    return w->proc(msg->hwnd, msg->message, msg->wParam, msg->lParam);
}

int user_pump_one(void)
{
    MSG m;
    if (!GetMessage(&m, 0, 0, 0)) {
        PostQuitMessage((int)m.wParam);
        return 0;
    }
    TranslateMessage(&m);
    DispatchMessage(&m);
    return 1;
}


/* ---------------------------------------------------------------- the rest of 3.1's */

/* idle: no input waiting for anyone */
BOOL WINAPI IsUserIdle(void)
{
    for (int i = 0; i < q_count; i++)
        if (qinput[(q_head + i) % QSIZE] == INPUT || qinput[(q_head + i) % QSIZE] == INPUT_USER)
            return FALSE;
    return TRUE;
}

void WINAPI UserYield(void)
{
    pump_input();
    task_yield();
}

/* a queue of that many messages: WINN's grows as it must */
BOOL WINAPI SetMessageQueue(int size) { return size > 0; }

DWORD WINAPI GetSystemDebugState(void) { return 0; }
