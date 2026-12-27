/*
 * input_dos.c - input driver: keyboard through the guest BIOS, INT 33h
 * mouse, time from the emulator's microsecond counter.
 *
 * Keys are taken from the BIOS keyboard buffer (INT 16h) and the shift
 * flags at 40:17h, i.e. after the firmware has seen them. Reading the raw
 * host queue (dos_keyboard_get_event) would race the firmware for every
 * key: its hot keys (Win+F11 and others) and the NumPad mouse would lose
 * the keys we took. The BIOS gives no key releases, so every key is
 * reported as a press immediately followed by a release; Shift, Ctrl and
 * Alt follow the flag bits and are exact.
 *
 * The Windows keys, the Menu key and Pause are not in that buffer. INT 9
 * calls INT 15h/4Fh with every byte of the keyboard: a small handler of
 * ours there (the tap) writes them down and changes nothing. From them the
 * Windows keys have their presses and releases, in their place among the
 * BIOS' keys.
 *
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include <stdint.h>
#include "dos.h"
#include "dos_guest_ptr.h"
#include "dos_mem.h"
#include "dos_phys.h"
#include "dos_yield.h"
#include "windows.h"
#include "winddi.h"

/* Set 1 scancode -> virtual key, keys 0x00..0x58. */
static const uint8_t sc_vk[0x59] = {
    0, VK_ESCAPE, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB, VK_BACK, VK_TAB,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', 0xDB, 0xDD, VK_RETURN, VK_CONTROL, 'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', 0xBA, 0xDE, 0xC0, VK_SHIFT, 0xDC, 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', 0xBC, 0xBE, 0xBF, VK_SHIFT, VK_MULTIPLY, VK_MENU, VK_SPACE, VK_CAPITAL,
    VK_F1, VK_F1 + 1, VK_F1 + 2, VK_F1 + 3, VK_F1 + 4,
    VK_F1 + 5, VK_F1 + 6, VK_F1 + 7, VK_F1 + 8, VK_F10, VK_NUMLOCK, VK_SCROLL,
    VK_NUMPAD0 + 7, VK_NUMPAD0 + 8, VK_NUMPAD0 + 9, VK_SUBTRACT,
    VK_NUMPAD0 + 4, VK_NUMPAD0 + 5, VK_NUMPAD0 + 6, VK_ADD,
    VK_NUMPAD0 + 1, VK_NUMPAD0 + 2, VK_NUMPAD0 + 3, VK_NUMPAD0, VK_DECIMAL,
    0, 0, 0xE2, VK_F11, VK_F12,
};

/* Extended BIOS codes (AL = 0 or E0h) -> virtual key; 0x100 marks keys
 * that come from the grey block (E0 prefix). */
static int ext_vk(uint8_t sc, uint8_t al, int *xsc)
{
    static const struct { uint8_t sc; uint8_t vk; } nav[] = {
        { 0x47, VK_HOME }, { 0x48, VK_UP }, { 0x49, VK_PRIOR }, { 0x4B, VK_LEFT },
        { 0x4D, VK_RIGHT }, { 0x4F, VK_END }, { 0x50, VK_DOWN }, { 0x51, VK_NEXT },
        { 0x52, VK_INSERT }, { 0x53, VK_DELETE }, { 0x4C, VK_CLEAR },
        /* Ctrl+ and Alt+ variants of the same keys */
        { 0x77, VK_HOME }, { 0x8D, VK_UP }, { 0x84, VK_PRIOR }, { 0x73, VK_LEFT },
        { 0x74, VK_RIGHT }, { 0x75, VK_END }, { 0x91, VK_DOWN }, { 0x76, VK_NEXT },
        { 0x92, VK_INSERT }, { 0x93, VK_DELETE },
        { 0x97, VK_HOME }, { 0x98, VK_UP }, { 0x99, VK_PRIOR }, { 0x9B, VK_LEFT },
        { 0x9D, VK_RIGHT }, { 0x9F, VK_END }, { 0xA0, VK_DOWN }, { 0xA1, VK_NEXT },
        { 0xA2, VK_INSERT }, { 0xA3, VK_DELETE },
        { 0x94, VK_TAB }, { 0xA5, VK_TAB }, { 0xA6, VK_RETURN }, { 0xA4, VK_DIVIDE },
        { 0x85, VK_F11 }, { 0x86, VK_F12 }, { 0x87, VK_F11 }, { 0x88, VK_F12 },
        { 0x89, VK_F11 }, { 0x8A, VK_F12 }, { 0x8B, VK_F11 }, { 0x8C, VK_F12 },
    };
    *xsc = (al == 0xE0) ? 0x100 : 0;
    for (unsigned i = 0; i < sizeof(nav) / sizeof(nav[0]); i++)
        if (nav[i].sc == sc)
            return nav[i].vk;
    if (sc >= 0x54 && sc <= 0x71)                 /* Shift/Ctrl/Alt + F1..F10 */
        return VK_F1 + (sc - 0x54) % 10;
    if (sc >= 0x78 && sc <= 0x83) {               /* Alt + 1..0 - = */
        static const uint8_t d[12] = { '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', 0xBD, 0xBB };
        return d[sc - 0x78];
    }
    if (sc < sizeof(sc_vk))
        return sc_vk[sc];
    return 0;
}

/* The microsecond counter wraps every ~71 minutes: accumulate deltas. */
static uint32_t last_us, ms_acc, us_rem;
static int clock_started;
static uint32_t update_ticks(void);

static int has_mouse;
static uint8_t kb_flags;        /* last 40:17h seen */
static int last_x = -1, last_y = -1;
static unsigned last_btn;

/* The buttons as they changed between two polls, seen by track: a click
 * may be over before the next poll. */
static struct { int16_t x, y; uint8_t b; } clicks[8];
static unsigned nclicks, seen_btn;

/* ---------------------------------------------------------------- the tap at INT 15h */

/*  00  pushf                   06  push bx                 18  pop  bx
 *  01  cmp  ah,4Fh             07  mov  bx,cs:[count]      19  popf
 *  04  jne  19                 0C  and  bx,7Fh             1A  jmp  far cs:[old]
 *                              0F  mov  cs:[bx+ring],al
 *                              13  inc  word cs:[count]                         */
static const uint8_t tap_code[] = {
    0x9C, 0x80, 0xFC, 0x4F, 0x75, 0x13, 0x53, 0x2E, 0x8B, 0x1E, 0x40, 0x00, 0x83, 0xE3, 0x7F,
    0x2E, 0x88, 0x47, 0x50, 0x2E, 0xFF, 0x06, 0x40, 0x00, 0x5B, 0x9D, 0x2E, 0xFF, 0x2E, 0x44, 0x00,
};
#define TAP_COUNT   0x40            /* a WORD: the bytes there were */
#define TAP_OLD     0x44            /* the handler before it */
#define TAP_RING    0x50
#define TAP_KEYS    128
#define TAP_VECTOR  (0x15u * 4)

static void *tap;                   /* NULL: there is none */
static uint32_t tap_at;
static uint16_t tap_seen;
static uint8_t tap_e0, tap_e1;

/* What the bytes are, in their order: a key the BIOS has too (its scan
 * code), or a key to be told of (SEQ_SEND | its virtual key). */
#define SEQ_SEND    0x100
#define SEQ_UP      0x200
static uint16_t seq[64];
static unsigned nseq;
static uint8_t win_now, win_told;   /* 1 the left Windows key is down, 2 the right one */

static void tap_start(void)
{
    win_now = 0;
    nseq = tap_e0 = tap_e1 = 0;
    if (!tap) {
        tap = dos_alloc_low(TAP_RING + TAP_KEYS);
        const uint16_t seg = tap ? dos_ptr_segment(tap) : 0;
        if (!seg) {
            if (tap)
                dos_free_low(tap);
            tap = NULL;
            return;
        }
        tap_at = (uint32_t)seg << 4;
        for (unsigned i = 0; i < TAP_RING + TAP_KEYS; i++)
            dos_phys_write8(tap_at + i, i < sizeof(tap_code) ? tap_code[i] : 0);
        dos_phys_write32(tap_at + TAP_OLD, dos_phys_read32(TAP_VECTOR));
        dos_phys_write32(TAP_VECTOR, (uint32_t)seg << 16);
    }
    tap_seen = dos_phys_read16(tap_at + TAP_COUNT);
}

static void tap_stop(void)
{
    /* (another handler over it calls it: then it stays) */
    if (!tap || dos_phys_read32(TAP_VECTOR) != tap_at << 12)
        return;
    dos_phys_write32(TAP_VECTOR, dos_phys_read32(tap_at + TAP_OLD));
    dos_free_low(tap);
    tap = NULL;
}

static void seq_put(unsigned what)
{
    if (nseq == sizeof(seq) / sizeof(seq[0])) {     /* the first one less */
        nseq--;
        for (unsigned i = 0; i < nseq; i++)
            seq[i] = seq[i + 1];
    }
    seq[nseq++] = (uint16_t)what;
}

static void tap_byte(uint8_t b)
{
    if (b == 0xE0) {
        tap_e0 = 1;
        return;
    }
    if (b == 0xE1) {                    /* Pause: E1 1D 45 E1 9D C5 */
        tap_e1 = 2;
        return;
    }
    if (tap_e1) {
        if (!--tap_e1 && b == 0x45) {
            seq_put(SEQ_SEND | VK_PAUSE);
            seq_put(SEQ_SEND | SEQ_UP | VK_PAUSE);
        }
        return;
    }
    const int ext = tap_e0, up = b & 0x80;
    tap_e0 = 0;
    b &= 0x7F;
    if (ext && (b == 0x5B || b == 0x5C)) {
        const uint8_t bit = b == 0x5B ? 1 : 2;
        if (((win_now & bit) != 0) == !up)
            return;                     /* held: it repeats */
        win_now ^= bit;
        seq_put(SEQ_SEND | (up ? SEQ_UP : 0) | (b == 0x5B ? VK_LWIN : VK_RWIN));
    } else if (ext && b == 0x5D) {
        seq_put(SEQ_SEND | (up ? SEQ_UP : 0) | VK_APPS);
    } else if (!up && b != 0x2A && b != 0x36 && b != 0x1D && b != 0x38) {
        seq_put(b);
    }
}

static void tap_read(void)
{
    if (!tap)
        return;
    const uint16_t count = dos_phys_read16(tap_at + TAP_COUNT);
    if ((uint16_t)(count - tap_seen) > TAP_KEYS) {  /* too long ago: what is down is not known */
        nseq = tap_e0 = tap_e1 = 0;
        win_now = 0;
        tap_seen = count;
    }
    while (tap_seen != count)
        tap_byte(dos_phys_read8(tap_at + TAP_RING + (tap_seen++ & (TAP_KEYS - 1))));
}

static void send_key(int vk, int down)
{
    const uint8_t bit = vk == VK_LWIN ? 1 : vk == VK_RWIN ? 2 : 0;
    if (bit) {
        if (((win_told & bit) != 0) == down)
            return;
        win_told ^= bit;
    }
    win_ddi_key_event(vk, vk == VK_PAUSE ? 0x45 : 0x100 | (vk == VK_LWIN ? 0x5B : vk == VK_RWIN ? 0x5C : 0x5D),
                      down);
}

/* the first n of them have been: the keys the BIOS does not have are told of */
static void seq_done(unsigned n)
{
    while (n-- && nseq) {
        const unsigned what = seq[0];
        nseq--;
        for (unsigned i = 0; i < nseq; i++)
            seq[i] = seq[i + 1];
        if (what & SEQ_SEND)
            send_key((int)(what & 0xFF), !(what & SEQ_UP));
    }
}

/* a key of the BIOS' buffer: what there was before it */
static void seq_key(uint8_t sc, uint8_t al)
{
    if (sc == 0xE0)
        sc = al == '/' ? 0x35 : 0x1C;
    else if (sc >= 0x54 && sc <= 0x71)              /* Shift/Ctrl/Alt + F1..F10 */
        sc = (uint8_t)(0x3B + (sc - 0x54) % 10);
    else if (sc >= 0x85 && sc <= 0x8C)              /* F11, F12 */
        sc = (uint8_t)(0x57 + ((sc - 0x85) & 1));
    tap_read();
    for (unsigned i = 0; i < nseq; i++)
        if (seq[i] == sc) {
            seq_done(i + 1);
            return;
        }
}

/* ---------------------------------------------------------------- the driver */

static int dos_in_enable(int w, int h)
{
    union REGS r = { 0 };
    r.w.ax = 0x0000;
    int386(0x33, &r, &r);
    has_mouse = r.w.ax == 0xFFFF;
    if (has_mouse) {
        r.w.ax = 0x0007; r.w.cx = 0; r.w.dx = (uint16_t)(w - 1);
        int386(0x33, &r, &r);
        r.w.ax = 0x0008; r.w.cx = 0; r.w.dx = (uint16_t)(h - 1);
        int386(0x33, &r, &r);
        r.w.ax = 0x0004;
        r.w.cx = (uint16_t)(last_x >= 0 && last_x < w ? last_x : w / 2);
        r.w.dx = (uint16_t)(last_y >= 0 && last_y < h ? last_y : h / 2);
        int386(0x33, &r, &r);
    }
    if (clock_started) {
        update_ticks();
    } else {
        clock_started = 1;
        last_us = dos_yield();
        kb_flags = 0x20;        /* what USER starts with: NumLock on */
    }
    last_x = last_y = -1;
    nclicks = seen_btn = 0;
    tap_start();
    return 0;
}

static void dos_in_disable(void)
{
    tap_stop();
    if (has_mouse) {
        union REGS r = { 0 };
        r.w.ax = 0x0000;
        int386(0x33, &r, &r);
    }
}

/* the mouse now; its buttons' changes kept for the poll */
static int mouse_x, mouse_y;

static void see_buttons(void)
{
    union REGS r = { 0 };
    r.w.ax = 0x0003;
    int386(0x33, &r, &r);
    mouse_x = (int16_t)r.w.cx;
    mouse_y = (int16_t)r.w.dx;
    unsigned b = r.w.bx & 7;
    if (b == seen_btn)
        return;
    seen_btn = b;
    if (nclicks == sizeof(clicks) / sizeof(clicks[0]))
        nclicks -= 2;                   /* a press and its release less */
    clicks[nclicks].x = (int16_t)mouse_x;
    clicks[nclicks].y = (int16_t)mouse_y;
    clicks[nclicks++].b = (uint8_t)b;
}

static void mouse_event(int x, int y, unsigned b)
{
    if (x == last_x && y == last_y && b == last_btn)
        return;
    last_x = x; last_y = y; last_btn = b;
    win_ddi_mouse_event(x, y, b);
}

static void dos_in_poll(void)
{
    update_ticks();
    volatile uint8_t *bda = (volatile uint8_t *)dos_guest_far_ptr(0x40, 0);
    uint8_t f = bda[0x17], ch = f ^ kb_flags;
    tap_read();
    /* lock keys: one press toggles USER's state */
    if (ch & 0x20) { win_ddi_key_event(VK_NUMLOCK, 0x45, 1); win_ddi_key_event(VK_NUMLOCK, 0x45, 0); }
    if (ch & 0x40) { win_ddi_key_event(VK_CAPITAL, 0x3A, 1); win_ddi_key_event(VK_CAPITAL, 0x3A, 0); }
    if (ch & 0x10) { win_ddi_key_event(VK_SCROLL, 0x46, 1); win_ddi_key_event(VK_SCROLL, 0x46, 0); }
    /* modifiers going down before the keys, going up after them */
    if ((ch & 0x03) && (f & 0x03)) win_ddi_key_event(VK_SHIFT, 0x2A, 1);
    if ((ch & 0x04) && (f & 0x04)) win_ddi_key_event(VK_CONTROL, 0x1D, 1);
    if ((ch & 0x08) && (f & 0x08)) win_ddi_key_event(VK_MENU, 0x38, 1);

    while (*(volatile uint16_t *)&bda[0x1A] != *(volatile uint16_t *)&bda[0x1C]) {
        union REGS r = { 0 };
        r.h.ah = 0x10;
        int386(0x16, &r, &r);
        uint8_t sc = r.h.ah, al = r.h.al;
        int vk, xsc = 0;
        seq_key(sc, al);
        if (al == 0xE0 && sc >= 0x5B && sc <= 0x5D) {
            /* a firmware before the BIOS' correction has these in the buffer:
             * the tap's keys; without a tap a press is all there is */
            if (tap)
                continue;
            send_key(sc == 0x5B ? VK_LWIN : sc == 0x5C ? VK_RWIN : VK_APPS, 1);
            send_key(sc == 0x5B ? VK_LWIN : sc == 0x5C ? VK_RWIN : VK_APPS, 0);
            continue;
        }
        if (al == 0 || al == 0xE0) {
            vk = ext_vk(sc, al, &xsc);
        } else if (sc == 0xE0) {              /* grey Enter and / */
            vk = al == '/' ? VK_DIVIDE : VK_RETURN;
            xsc = 0x100;
            sc = al == '/' ? 0x35 : 0x1C;
        } else if (sc >= 0x47 && sc <= 0x53 && sc != 0x4A && sc != 0x4E &&
                   ((al >= '0' && al <= '9') || al == '.' || al == ',')) {
            vk = al == '.' || al == ',' ? VK_DECIMAL : VK_NUMPAD0 + (al - '0');
        } else {
            vk = sc < sizeof(sc_vk) ? sc_vk[sc] : 0;
        }
        if (!vk)
            continue;
        win_ddi_key_event(vk, sc | xsc, 1);
        win_ddi_key_event(vk, sc | xsc, 0);
    }
    tap_read();
    seq_done(nseq);
    send_key(VK_LWIN, win_now & 1);
    send_key(VK_RWIN, (win_now & 2) != 0);

    if ((ch & 0x08) && !(f & 0x08)) win_ddi_key_event(VK_MENU, 0x38, 0);
    if ((ch & 0x04) && !(f & 0x04)) win_ddi_key_event(VK_CONTROL, 0x1D, 0);
    if ((ch & 0x03) && !(f & 0x03)) win_ddi_key_event(VK_SHIFT, 0x2A, 0);
    kb_flags = f;

    if (has_mouse) {
        see_buttons();
        while (nclicks) {               /* (an event may lead to a poll within it) */
            int x = clicks[0].x, y = clicks[0].y;
            unsigned b = clicks[0].b;
            nclicks--;
            for (unsigned i = 0; i < nclicks; i++)
                clicks[i] = clicks[i + 1];
            mouse_event(x, y, b);
        }
        mouse_event(mouse_x, mouse_y, seen_btn);
    }
}


/* The microsecond counter dos_yield() returns, without its work: the
 * RP2350's TIMER0 (TIMERAWL). GetTickCount() is asked for all the time,
 * and win_busy() needs it to go on while the core works. */
#define MICROSECONDS (*(const volatile uint32_t *)0x400B0028u)

static uint32_t clock_at(uint32_t now)
{
    if ((int32_t)(now - last_us) <= 0)
        return ms_acc;                  /* taken before a later one was */
    us_rem += now - last_us;
    last_us = now;
    if (us_rem >= 1000u) {
        ms_acc += us_rem / 1000u;
        us_rem %= 1000u;
    }
    return ms_acc;
}

/* dos_yield() services the emulator (devices, guest IRQs such as the
 * mouse): once per poll, idle and track. */
static uint32_t update_ticks(void) { return clock_at(dos_yield()); }

static uint32_t dos_in_ticks(void) { return clock_started ? clock_at(MICROSECONDS) : 0; }
static void dos_in_idle(void) { (void)update_ticks(); }

/* The core is busy: the emulator serviced (the mouse's IRQ), the cursor
 * where the mouse is. last_x/y stay: poll reports the move. */
static void dos_in_track(void)
{
    (void)update_ticks();
    tap_read();
    if (!has_mouse)
        return;
    see_buttons();
    win_ddi_mouse_track(mouse_x, mouse_y);
}

const win_input_driver win_input_dos = {
    WINDDI_VERSION, "DOS", dos_in_enable, dos_in_disable, dos_in_poll,
    dos_in_ticks, dos_in_idle, dos_in_track,
};
