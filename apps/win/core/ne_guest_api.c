/*
 * ne_guest_api.c - checked Win16 stack/pointer marshalling into Native WINN.
 * While CR0.PE=1 only nonblocking, DOS-independent native calls are allowed.
 * The x86 OUT callback has already returned to the WINN ARM call stack.
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "ne_guest_api.h"
#include <stdint.h>
#include <string.h>
#include "ne_boot.h"

extern uint32_t GetVersion(void);
extern uint16_t GetCurrentTask(void);
extern unsigned int GetNumTasks(void);
extern uint32_t GetTickCount(void);
extern int GetSystemMetrics(int);
extern uint32_t GetSysColor(int);
extern int MessageBox(uint16_t, const char *, const char *, unsigned int);
extern int wsprintf(char *, const char *, ...);
extern int WaitEvent(uint16_t);
extern void *win_alloc(size_t);
extern void win_free(void *);

/* The segment of a selector: one of the program's, its PSP, a global block */
static const win_ne_guest_segment *lookup_segment(
    const win_ne_guest_api_context *ctx, uint16_t selector)
{
    if (!ctx || !ctx->image || !ctx->image->segments)
        return NULL;
    const win_ne_guest_image *g = ctx->image;
    for (uint16_t i = 1; i <= g->info.segment_count; i++)
        if ((g->segments[i].selector & ~3u) == (selector & ~3u)) {
            if (g->segments[i].vm & WIN_NE_VM_ABSENT)       /* in memory first */
                win_ne_guest_present((win_ne_guest_image *)g, selector);
            return &g->segments[i];
        }
    if (g->psp.selector && (g->psp.selector & ~3u) == (selector & ~3u))
        return &g->psp;
    for (unsigned i = 0; i < WIN_NE_GUEST_GLOBALS; i++)     /* GlobalAlloc's */
        if (g->globals[i].linear && (g->globals[i].selector & ~3u) == (selector & ~3u))
            return &g->globals[i];
    for (unsigned i = 0; i < g->dll_segment_count; i++) {   /* its DLLs' */
        const win_ne_guest_segment *s = &g->dll_segments[i];
        if ((s->selector & ~3u) != (selector & ~3u) || (!s->linear && !(s->vm & WIN_NE_VM_ABSENT)))
            continue;
        if (s->vm & WIN_NE_VM_ABSENT)
            win_ne_guest_present((win_ne_guest_image *)g, selector);
        return s->linear ? s : NULL;
    }
    return NULL;
}

/* Bounds are those of the segment, not of the complete DOS memory map. */
static int read_segment(win_ne_guest_api_context *ctx, uint16_t selector,
                        uint32_t offset, void *dst, uint32_t len)
{
    const win_ne_guest_segment *s = lookup_segment(ctx, selector);
    if (!s || !ctx->read || !dst || offset > s->size || len > s->size - offset)
        return 0;
    return ctx->read(ctx->opaque, s->linear + offset, dst, len);
}

static int read_stack_word(win_ne_guest_api_context *ctx, win_ne_regs *cpu,
                           uint32_t stack_offset, uint16_t *value)
{
    uint32_t sp = cpu->gprx[regsp].r16;
    uint8_t bytes[2];
    if (!ctx || !ctx->image ||
        !read_segment(ctx, cpu->ss, sp + stack_offset, bytes, 2))
        return 0;
    *value = (uint16_t)(bytes[0] | (uint16_t)bytes[1] << 8);
    return 1;
}

/* A far pointer is a *selector:offset*, never an ARM address or RM segment.
 * Strings must be entirely contained and NUL-terminated within that segment.
 * Scan in fixed-size chunks to bound native stack and allocation overhead. */
static int guest_strlen(win_ne_guest_api_context *ctx,
                        uint16_t selector, uint16_t offset, uint16_t *length)
{
    const win_ne_guest_segment *s = lookup_segment(ctx, selector);
    if (!s || offset >= s->size)
        return 0;
    uint32_t pos = offset;
    uint8_t buf[32];
    while (pos < s->size) {
        uint32_t n = s->size - pos;
        if (n > sizeof(buf)) n = sizeof(buf);
        if (!read_segment(ctx, selector, pos, buf, n)) return 0;
        const uint8_t *end = (const uint8_t *)memchr(buf, 0, n);
        if (end) {
            uint32_t count = pos - offset + (uint32_t)(end - buf);
            if (count > UINT16_MAX) return 0;
            *length = (uint16_t)count;
            return 1;
        }
        pos += n;
    }
    return 0;
}

/* Guest string functions write only to loaded, writable data segments.
 * The original DOS guest allocator owns the memory; its write callback
 * works while the bridge has restored the CPU's Real Mode DOS context. */
static int write_segment(win_ne_guest_api_context *ctx, uint16_t selector,
                         uint32_t offset, const void *src, uint32_t len)
{
    const win_ne_guest_segment *s = lookup_segment(ctx, selector);
    if (!s || !(s->flags & 1u) || !ctx->image->io.write ||
        !src || offset > s->size || len > s->size - offset)
        return 0;
    return ctx->image->io.write(ctx->image->opaque,
                                s->linear + offset, src, len);
}

/* Copy a NUL-terminated source using a bounded temporary buffer.  Check the
 * complete source and destination ranges before writing. */
static __attribute__((noinline)) int guest_string_edit(win_ne_guest_api_context *ctx,
                             uint16_t dst_sel, uint16_t dst_off,
                             uint16_t src_sel, uint16_t src_off, int append)
{
    const win_ne_guest_segment *dst = lookup_segment(ctx, dst_sel);
    const win_ne_guest_segment *src = lookup_segment(ctx, src_sel);
    uint16_t src_len, dst_len = 0;
    if (!dst || !src || !(dst->flags & 1u) || !ctx->image->io.write ||
        !guest_strlen(ctx, src_sel, src_off, &src_len))
        return 0;
    if (append && !guest_strlen(ctx, dst_sel, dst_off, &dst_len))
        return 0;
    uint32_t start = (uint32_t)dst_off + dst_len;
    uint32_t count = (uint32_t)src_len + 1u;
    if (start > dst->size || count > dst->size - start)
        return 0;
    /* overlapping: as KERNEL's own copy does it, a byte at a time from the
     * front (programs copy a string onto itself: nothing changes) */
    if (dst_sel == src_sel &&
        start < (uint32_t)src_off + count &&
        (uint32_t)src_off < start + count) {
        if (start == src_off)
            return 1;
        for (uint32_t i = 0; i < count; i++) {
            uint8_t c;
            if (!read_segment(ctx, src_sel, (uint32_t)src_off + i, &c, 1) ||
                !write_segment(ctx, dst_sel, start + i, &c, 1))
                return 0;
        }
        return 1;
    }
    uint8_t buf[64];
    for (uint32_t copied = 0; copied < count;) {
        uint32_t n = count - copied;
        if (n > sizeof(buf)) n = sizeof(buf);
        if (!read_segment(ctx, src_sel, (uint32_t)src_off + copied, buf, n) ||
            !write_segment(ctx, dst_sel, start + copied, buf, n))
            return 0;
        copied += n;
    }
    return 1;
}

/* Bounded Win16 FAR ANSI string copy. Never pass a guest pointer into a
 * native USER routine: the DOS-backed NE memory belongs to the emulator. */
static int guest_copy_string(win_ne_guest_api_context *ctx,
                             uint16_t selector, uint16_t offset,
                             char *dst, uint32_t capacity)
{
    if (!dst || !capacity) return 0;
    if (!selector && !offset) { dst[0] = 0; return 1; }
    for (uint32_t i = 0; i < capacity; i++) {
        if (!read_segment(ctx, selector, (uint32_t)offset + i, dst + i, 1))
            return 0;
        if (!dst[i]) return 1;
    }
    return 0; /* unterminated, even when the guest segment is larger */
}

/* The guest's other registers, as the gateway saved them below its return
 * address (4 bytes below the frame): PUSHA, then DS, ES, FLAGS. A service
 * that returns more than AX and DX writes them there. An interrupt's frame
 * is above: the guest's AX, IP, CS, FLAGS. The ring 0 stack, where the
 * CPU and the gateway put all of it, is no segment of the program's. */
enum { FR_CX = -8, FR_DX = -10, FR_BX = -12, FR_BP = -16, FR_SI = -18,
       FR_DI = -20, FR_DS = -22, FR_ES = -24, FR_FS = -28, FR_GS = -30, FR_AX = 0,
       FR_FLAGS = 6 };

static int frame_get(win_ne_guest_api_context *ctx, win_ne_regs *cpu, int at, uint16_t *v)
{
    uint8_t b[2];
    if (!ctx->read || !cpu->frame || !ctx->read(ctx->opaque, (uint32_t)(cpu->frame + at), b, 2))
        return 0;
    *v = (uint16_t)(b[0] | b[1] << 8);
    return 1;
}

static int frame_set(win_ne_guest_api_context *ctx, win_ne_regs *cpu, int at, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    return cpu->frame && ctx->image->io.write &&
           ctx->image->io.write(ctx->image->opaque, (uint32_t)(cpu->frame + at), b, 2);
}

/* What Windows' virtual devices keep to themselves of a program's writes to
 * the ports: the interrupt controllers', the system timer's (channel 0; the
 * others it may set: the speaker's measures its time), the keyboard
 * controller's (the reset), the A20 gate's. They are not made. */
static int port_kept(uint16_t port, uint8_t v)
{
    switch (port) {
    case 0x20: case 0x21: case 0xa0: case 0xa1:
    case 0x40: case 0x60: case 0x64: case 0x92:
        return 1;
    case 0x43:                          /* (its counter latched: 0) */
        return !(v & 0xc0u) && (v & 0x30u);
    }
    return 0;
}

/* IN and OUT of a program (ring 3, IOPL 0: a fault) at cs:ip, AX and DX in
 * the frame: Windows makes them for it. The bytes it is long, 0: not one. */
static int port_io(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint16_t cs, uint16_t ip)
{
    uint8_t c[2];
    uint16_t ax, port;
    if (!ctx->port || !read_segment(ctx, cs, ip, c, 1) || (c[0] & 0xf4u) != 0xe4u ||
        !frame_get(ctx, cpu, FR_AX, &ax) || !frame_get(ctx, cpu, 2, &port))
        return 0;
    const int n = c[0] & 8u ? 1 : 2, word = c[0] & 1u, out = c[0] & 2u;   /* DX, or a byte */
    if (n == 2) {
        if (!read_segment(ctx, cs, ip + 1u, c + 1, 1))
            return 0;
        port = c[1];
    }
    if (out) {
        if (!port_kept(port, (uint8_t)ax))
            ctx->port(port, word ? 2 : 1, 1, &ax);
        return n;
    }
    uint16_t v = 0xffffu;
    ctx->port(port, word ? 2 : 1, 0, &v);
    return frame_set(ctx, cpu, FR_AX, word ? v : (uint16_t)((ax & 0xff00u) | (v & 0xffu))) ? n : 0;
}

/* CLI/STI and the DPMI virtual-interrupt functions share one task-local bit.
 * This does not alter the emulator's IF/IOPL or the host DOS IRQ state. */
unsigned win_ne_virtual_if(win_ne_guest_api_context *ctx, unsigned op)
{
    unsigned old = ctx && ctx->virtual_if ? 1u : 0u;
    if (ctx && op <= 1u)
        ctx->virtual_if = (uint8_t)op;
    return old;
}

/* the guest's BX, CX, DX, SI, DI as they were when it called (keybd_event
 * and mouse_event have them as their arguments) */
int win_ne_saved_regs(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint16_t r[5])
{
    return frame_get(ctx, cpu, FR_BX, &r[0]) && frame_get(ctx, cpu, FR_CX, &r[1]) &&
           frame_get(ctx, cpu, FR_DX, &r[2]) && frame_get(ctx, cpu, FR_SI, &r[3]) &&
           frame_get(ctx, cpu, FR_DI, &r[4]);
}

static uint16_t dgroup(const win_ne_guest_image *g)
{
    uint16_t i = g->info.auto_data ? g->info.auto_data : g->info.ss_index;
    return i ? g->segments[i].selector : 0;
}

/* KERNEL.91 InitTask: AX 1, BX the command line (ES:BX, in the PSP), CX
 * the stack size, DX nCmdShow, SI hPrevInstance, DI hInstance (DGROUP's
 * selector, as in Windows), ES the PSP; the stack bounds in DGROUP's
 * header (pStackTop, pStackMin, pStackBottom at 0Ah). */
static int init_task(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint32_t *value)
{
    const win_ne_guest_image *g = ctx->image;
    uint16_t ds = dgroup(g);
    if (!frame_set(ctx, cpu, FR_BX, 0x81) ||
        !frame_set(ctx, cpu, FR_CX, g->info.stack_size) ||
        !frame_set(ctx, cpu, FR_SI, 0) ||
        !frame_set(ctx, cpu, FR_DI, ds) ||
        !frame_set(ctx, cpu, FR_ES, g->psp.selector))
        return 0;
    uint16_t bottom = g->sp, top = (uint16_t)(g->sp - g->info.stack_size);
    uint8_t hdr[6] = { (uint8_t)top, (uint8_t)(top >> 8), (uint8_t)top, (uint8_t)(top >> 8),
                       (uint8_t)bottom, (uint8_t)(bottom >> 8) };
    if (g->info.stack_size && g->info.stack_size < g->sp)
        write_segment(ctx, ds, 0x0a, hdr, sizeof(hdr));
    *value = ((uint32_t)(uint16_t)ctx->show << 16) | 1u;
    return 1;
}

/* INT 21h: the guest's AX is the frame's first word, then the interrupt's
 * IP, CS, FLAGS (its carry: the error); the other registers as the gateway
 * saved them, those a function sets written back. DX stays the guest's
 * unless the function sets it. */
static int int21(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint32_t *value)
{
    win_ne_dos_regs r, in;
    uint16_t flags;
    memset(&r, 0, sizeof(r));
    if (!frame_get(ctx, cpu, FR_AX, &r.ax) || !frame_get(ctx, cpu, FR_BX, &r.bx) ||
        !frame_get(ctx, cpu, FR_CX, &r.cx) || !frame_get(ctx, cpu, FR_DX, &r.dx) ||
        !frame_get(ctx, cpu, FR_SI, &r.si) || !frame_get(ctx, cpu, FR_DI, &r.di) ||
        !frame_get(ctx, cpu, FR_DS, &r.ds) || !frame_get(ctx, cpu, FR_ES, &r.es) ||
        !frame_get(ctx, cpu, FR_FLAGS, &flags))
        return 0;
    in = r;
    switch (r.ax >> 8) {
    case 0x30:                  /* DOS version: 7.0, as GetVersion says */
        r.ax = 0x0007;
        r.bx = r.cx = 0;
        break;
    case 0x4c:                  /* exit */
        ctx->exited = 1;
        ctx->exit_code = (uint8_t)r.ax;
        return WINX86_SERVICE_EXIT;
    default:
        if (!win_ne_dos(ctx, &r)) {
            ctx->unsupported = (uint16_t)(WIN_NE_SERVICE_INT21 + (in.ax >> 8));
            return 0;
        }
        break;
    }
    flags = (uint16_t)(r.carry ? flags | 1u : flags & ~1u);   /* CF: the error */
    if ((r.bx != in.bx && !frame_set(ctx, cpu, FR_BX, r.bx)) ||
        (r.cx != in.cx && !frame_set(ctx, cpu, FR_CX, r.cx)) ||
        (r.si != in.si && !frame_set(ctx, cpu, FR_SI, r.si)) ||
        (r.di != in.di && !frame_set(ctx, cpu, FR_DI, r.di)) ||
        (r.ds != in.ds && !frame_set(ctx, cpu, FR_DS, r.ds)) ||
        (r.es != in.es && !frame_set(ctx, cpu, FR_ES, r.es)) ||
        !frame_set(ctx, cpu, FR_FLAGS, flags))
        return 0;
    *value = ((uint32_t)r.dx << 16) | r.ax;
    return 1;
}

/* The BIOS interrupts: AX, the vector, then the interrupt's IP, CS, FLAGS
 * above the gateway's return address; CF and ZF the results' too */
static int bios(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint32_t *value)
{
    win_ne_dos_regs r, in;
    uint16_t vector, flags;
    memset(&r, 0, sizeof(r));
    if (!frame_get(ctx, cpu, FR_AX, &r.ax) || !frame_get(ctx, cpu, 2, &vector) ||
        !frame_get(ctx, cpu, FR_BX, &r.bx) || !frame_get(ctx, cpu, FR_CX, &r.cx) ||
        !frame_get(ctx, cpu, FR_DX, &r.dx) || !frame_get(ctx, cpu, FR_SI, &r.si) ||
        !frame_get(ctx, cpu, FR_DI, &r.di) || !frame_get(ctx, cpu, FR_DS, &r.ds) ||
        !frame_get(ctx, cpu, FR_ES, &r.es) || !frame_get(ctx, cpu, FR_FLAGS + 2, &flags))
        return 0;
    r.carry = flags & 1u;
    r.zero = (flags & 0x40u) != 0;
    in = r;
    win_ne_bios(ctx, vector, &r);
    flags = (uint16_t)((flags & ~0x41u) | (r.carry ? 1u : 0u) | (r.zero ? 0x40u : 0u));
    if ((r.bx != in.bx && !frame_set(ctx, cpu, FR_BX, r.bx)) ||
        (r.cx != in.cx && !frame_set(ctx, cpu, FR_CX, r.cx)) ||
        (r.si != in.si && !frame_set(ctx, cpu, FR_SI, r.si)) ||
        (r.di != in.di && !frame_set(ctx, cpu, FR_DI, r.di)) ||
        (r.es != in.es && !frame_set(ctx, cpu, FR_ES, r.es)) ||
        !frame_set(ctx, cpu, FR_FLAGS + 2, flags))
        return 0;
    *value = ((uint32_t)r.dx << 16) | r.ax;
    return 1;
}

/* Catch and Throw. Called through the API gate: the frame starts with the
 * caller's SP and SS (ring 3), the gateway's registers below it. A
 * CATCHBUF: Catch's return address (IP, CS), the SP after its return, BP,
 * SI, DI, DS, SS. Throw returns there: its thunk's RETF 6 finds Catch's
 * return address at the new SP, with room for Throw's arguments above. */
static int catch_throw(win_ne_guest_api_context *ctx, win_ne_regs *cpu, int throw_,
                       uint32_t *value)
{
    uint16_t buf_off, buf_sel, ret, w[9];
    uint8_t b[18];
    if (!read_stack_word(ctx, cpu, throw_ ? 6 : 4, &buf_off) ||
        !read_stack_word(ctx, cpu, throw_ ? 8 : 6, &buf_sel))
        return 0;
    if (!throw_) {
        uint16_t sp = cpu->gprx[regsp].r16;
        if (!read_stack_word(ctx, cpu, 0, &w[0]) || !read_stack_word(ctx, cpu, 2, &w[1]) ||
            !frame_get(ctx, cpu, FR_BP, &w[3]) || !frame_get(ctx, cpu, FR_SI, &w[4]) ||
            !frame_get(ctx, cpu, FR_DI, &w[5]) || !frame_get(ctx, cpu, FR_DS, &w[6]))
            return 0;
        w[2] = (uint16_t)(sp + 8u);
        w[7] = cpu->ss;
        w[8] = 0;
        for (int i = 0; i < 9; i++) {
            b[2 * i] = (uint8_t)w[i];
            b[2 * i + 1] = (uint8_t)(w[i] >> 8);
        }
        if (!write_segment(ctx, buf_sel, buf_off, b, sizeof(b)))
            return 0;
        *value = 0;
        return 1;
    }
    if (!read_stack_word(ctx, cpu, 4, &ret) || !read_segment(ctx, buf_sel, buf_off, b, sizeof(b)))
        return 0;
    for (int i = 0; i < 9; i++)
        w[i] = (uint16_t)(b[2 * i] | b[2 * i + 1] << 8);
    uint16_t sp = (uint16_t)(w[2] - 10u);
    uint8_t to[4] = { b[0], b[1], b[2], b[3] };      /* Catch's return address */
    if (w[2] < 10u || !write_segment(ctx, w[7], sp, to, 4) ||
        !frame_set(ctx, cpu, 0, sp) || !frame_set(ctx, cpu, 2, w[7]) ||
        !frame_set(ctx, cpu, FR_BP, w[3]) || !frame_set(ctx, cpu, FR_SI, w[4]) ||
        !frame_set(ctx, cpu, FR_DI, w[5]) || !frame_set(ctx, cpu, FR_DS, w[6]))
        return 0;
    *value = ret;
    return 1;
}

/* SwitchStackTo(seg, ptr, top): the caller's frame (from the return
 * address to its BP) copied to below seg:ptr, BP ptr (the word there 0: no
 * frame before it), the old SS and BP kept in the segment's instance data
 * (old_ss_sp at 2; the stack's top, minimum and bottom at 0Ah, 0Ch, 0Eh).
 * SwitchStackBack: the frame (with what its locals became) copied back
 * below the old BP, the old stack again. */
static int switch_stack(win_ne_guest_api_context *ctx, win_ne_regs *cpu, int back)
{
    uint16_t sp = cpu->gprx[regsp].r16, ss = cpu->ss, bp;
    static uint8_t buf[1024];           /* the frame (not on the native stack) */
    if (!frame_get(ctx, cpu, FR_BP, &bp))
        return 0;
    uint16_t n = (uint16_t)(bp - sp);
    if (bp <= sp || n > sizeof(buf) || !read_segment(ctx, ss, sp, buf, n))
        return 0;
    if (!back) {
        uint16_t top, ptr, seg;
        if (!read_stack_word(ctx, cpu, 4, &top) || !read_stack_word(ctx, cpu, 6, &ptr) ||
            !read_stack_word(ctx, cpu, 8, &seg) || ptr < n + 16u)
            return 0;
        uint16_t nsp = (uint16_t)(ptr - n);
        static const uint8_t zero[2] = { 0, 0 };
        /* old_ss_sp (its offset the BP), then (past the heap's and the
         * atoms' words) the stack's top, minimum, bottom */
        const uint8_t old[4] = { (uint8_t)bp, (uint8_t)(bp >> 8), (uint8_t)ss, (uint8_t)(ss >> 8) };
        const uint8_t stack[6] = { (uint8_t)top, (uint8_t)(top >> 8), (uint8_t)ptr,
                                   (uint8_t)(ptr >> 8), (uint8_t)ptr, (uint8_t)(ptr >> 8) };
        if (!write_segment(ctx, seg, nsp, buf, n) || !write_segment(ctx, seg, ptr, zero, 2) ||
            !write_segment(ctx, seg, 2, old, 4) || !write_segment(ctx, seg, 0x0a, stack, 6) ||
            !frame_set(ctx, cpu, 0, nsp) || !frame_set(ctx, cpu, 2, seg) ||
            !frame_set(ctx, cpu, FR_BP, ptr))
            return 0;
        return 1;
    }
    uint8_t old[4];
    static const uint8_t none[4] = { 0, 0, 0, 0 };
    if (!read_segment(ctx, ss, 2, old, 4))
        return 0;
    uint16_t obp = (uint16_t)(old[0] | old[1] << 8), oss = (uint16_t)(old[2] | old[3] << 8);
    if (!oss)                           /* no SwitchStackTo before: as it is */
        return 1;
    uint16_t osp = (uint16_t)(obp - n);
    if (obp < n || !write_segment(ctx, oss, osp, buf, n) || !write_segment(ctx, ss, 2, none, 4) ||
        !frame_set(ctx, cpu, 0, osp) || !frame_set(ctx, cpu, 2, oss) ||
        !frame_set(ctx, cpu, FR_BP, obp))
        return 0;
    return 1;
}

/* no window services where ne_guest_user.c is not linked in */
__attribute__((weak)) int win_ne_guest_user(win_ne_guest_api_context *ctx, win_ne_regs *cpu,
                                            uint16_t service, uint32_t *value, int *dword)
{
    (void)ctx; (void)cpu; (void)service; (void)value; (void)dword;
    return 0;
}
__attribute__((weak)) void win_ne_notify(uint16_t id, uint32_t data) { (void)id; (void)data; }
__attribute__((weak)) void win_ne_user_start(win_ne_guest_api_context *ctx) { (void)ctx; }
/* no names where ne_guest.c is not linked in */
__attribute__((weak)) void win_ne_guest_undefined_text(const win_ne_guest_image *g,
                                                       uint16_t service, char *out, size_t cap)
{
    (void)g; (void)service;
    if (cap)
        out[0] = 0;
}
__attribute__((weak)) void win_ne_dll_init(win_ne_guest_api_context *ctx) { (void)ctx; }
/* ... nor its memory manager's segments (ne_guest.c) */
__attribute__((weak)) int win_ne_guest_dll_of(const win_ne_guest_image *g, uint16_t instance)
{
    (void)g;
    (void)instance;
    return -1;
}

__attribute__((weak)) int win_ne_guest_present(win_ne_guest_image *g, uint16_t sel)
{
    (void)g; (void)sel;
    return -1;
}
__attribute__((weak)) int wsprintf(char *out, const char *fmt, ...)
{
    (void)fmt;
    if (out)
        out[0] = 0;
    return 0;
}
/* ... nor a trace */
__attribute__((weak)) void win_trace_event(const char *name, uint32_t a, uint32_t b)
{
    (void)name; (void)a; (void)b;
}
/* Optional native-DLL audio service at Win16's safe real-mode yield.
 * Host tests without the DLL manager retain a no-op. */
__attribute__((weak)) void win_dll_audio_service(void) { }
/* the tests': an event always there */
__attribute__((weak)) int WaitEvent(uint16_t task) { (void)task; return 0; }
/* ... nor global blocks (a self-loading program's loader's stack) */
__attribute__((weak)) int win_ne_guest_global_free(win_ne_guest_image *g, uint16_t sel)
{
    (void)g; (void)sel;
    return 0;
}
__attribute__((weak)) int win_ne_dos(win_ne_guest_api_context *ctx, win_ne_dos_regs *r)
{
    (void)ctx; (void)r;
    return 0;
}
__attribute__((weak)) void win_ne_user_end(win_ne_guest_api_context *ctx) { (void)ctx; }
__attribute__((weak)) void win_ne_bios(win_ne_guest_api_context *ctx, unsigned vector,
                                       win_ne_dos_regs *r)
{
    (void)ctx; (void)vector; (void)r;
}

int win_ne_buffer_fits(win_ne_guest_api_context *ctx, uint32_t far, uint64_t bytes, int write)
{
    const win_ne_guest_segment *s = lookup_segment(ctx, (uint16_t)(far >> 16));
    uint32_t offset = (uint16_t)far;
    return s && (!write || (s->flags & 1u)) && offset <= s->size && bytes <= s->size - offset;
}

int win_ne_read(win_ne_guest_api_context *ctx, uint16_t sel, uint32_t off, void *dst, uint32_t n)
{
    return read_segment(ctx, sel, off, dst, n);
}

int win_ne_write(win_ne_guest_api_context *ctx, uint16_t sel, uint32_t off, const void *src,
                 uint32_t n)
{
    return write_segment(ctx, sel, off, src, n);
}

int win_ne_arg(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint32_t off, uint16_t *v)
{
    return read_stack_word(ctx, cpu, off, v);
}

/* a selector the program may have in DS or ES (ne_guest.c's GDT; any
 * without it) */
__attribute__((weak)) int win_ne_guest_selector_live(const win_ne_guest_image *g, uint16_t sel)
{
    (void)g; (void)sel;
    return 1;
}

/* DS and ES as the program gets them back: 0 for a selector there is no
 * more (a block the call freed, FreeResource's, GlobalFree's ...), as
 * Windows' KERNEL does; else loading it would fault */
static void forget_dead(win_ne_guest_api_context *ctx, win_ne_regs *cpu)
{
    static const int at[2] = { FR_DS, FR_ES };
    for (int i = 0; cpu->frame && i < 2; i++) {
        uint16_t v;
        if (frame_get(ctx, cpu, at[i], &v) && v && !win_ne_guest_selector_live(ctx->image, v))
            frame_set(ctx, cpu, at[i], 0);
    }
}

void win_ne_forget_selector(win_ne_guest_api_context *ctx, win_ne_regs *cpu, uint16_t sel)
{
    static const int at[4] = { FR_DS, FR_ES, FR_FS, FR_GS };
    for (int i = 0; cpu && i < 4; i++) {
        uint16_t v;
        if (frame_get(ctx, cpu, at[i], &v) && v && (v & ~3u) == (sel & ~3u))
            frame_set(ctx, cpu, at[i], 0);
    }
}

int win_ne_string(win_ne_guest_api_context *ctx, uint16_t sel, uint16_t off, char *dst,
                  uint32_t cap)
{
    return guest_copy_string(ctx, sel, off, dst, cap);
}

/* a program's string of any length, a copy (win_free); NULL if it has no end */
static char *guest_string(win_ne_guest_api_context *ctx, uint16_t selector, uint16_t offset)
{
    uint32_t n = 0;
    char c = 0;
    if (selector || offset)
        do {
            if ((uint32_t)offset + n > 0xffffu || !read_segment(ctx, selector, offset + n, &c, 1))
                return NULL;
            n++;
        } while (c);
    char *s = (char *)win_alloc(n + 1u);
    if (s && n)
        read_segment(ctx, selector, offset, s, n);
    return s;
}

/* MessageBox's strings: in a frame of its own, not in the dispatcher's
 * (which a program's nested window procedures stack up on its task) */
static __attribute__((noinline)) uint32_t message_box(win_ne_guest_api_context *ctx,
                                                      win_ne_regs *cpu, uint32_t at)
{
    uint16_t type, title_off, title_sel, text_off, text_sel, owner;
    char *title = NULL, *message = NULL;
    uint32_t v = 0;
    if (read_stack_word(ctx, cpu, at, &type) &&
        read_stack_word(ctx, cpu, at + 2, &title_off) &&
        read_stack_word(ctx, cpu, at + 4, &title_sel) &&
        read_stack_word(ctx, cpu, at + 6, &text_off) &&
        read_stack_word(ctx, cpu, at + 8, &text_sel) &&
        read_stack_word(ctx, cpu, at + 10, &owner) &&
        (!title_sel || (title = guest_string(ctx, title_sel, title_off)) != NULL) &&
        (message = guest_string(ctx, text_sel, text_off)) != NULL)
        v = (uint16_t)MessageBox(owner, message, title ? title : "Error", type);    /* NULL: Windows' caption */
    else if (ctx)
        ctx->invalid_args = 1;
    win_free(title);
    win_free(message);
    return v;
}

int win_ne_guest_caller(void *opaque, win_ne_regs *cpu, uint16_t *cs, uint16_t *ip)
{
    win_ne_guest_api_context *ctx = (win_ne_guest_api_context *)opaque;
    return cpu && read_stack_word(ctx, cpu, 0, ip) && read_stack_word(ctx, cpu, 2, cs);
}

/* Before the program goes back from a service: the selectors its ring 0
 * code loads in memory (DS and ES as the gateway saved them, an
 * interrupt's CS: the IRET to ring 3), a #NP being no exception ring 0
 * may take. Those of a segment discarded while it waited are loaded again. */
void win_ne_fault_segment(const win_ne_guest_image *g, win_ne_fault *f)
{
    f->segment = 0;
    f->module[0] = 0;
    for (uint16_t i = 1; i <= g->info.segment_count; i++)
        if ((g->segments[i].selector & ~3u) == (f->cs & ~3u))
            f->segment = i;
    int d = f->segment ? -1 : win_ne_guest_dll_of(g, f->cs);
    for (uint16_t k = 0; d >= 0 && k < g->dlls[d].count; k++)
        if ((g->dll_segments[g->dlls[d].first + k].selector & ~3u) == (f->cs & ~3u)) {
            f->segment = (uint16_t)(k + 1u);
            memcpy(f->module, g->dlls[d].name, sizeof(g->dlls[d].name));
        }
}

void win_ne_vm_return(void *opaque, win_ne_regs *cpu, uint16_t service)
{
    win_ne_guest_api_context *ctx = (win_ne_guest_api_context *)opaque;
    if (!ctx || !ctx->image || !cpu || !cpu->frame)
        return;
    win_ne_guest_image *g = (win_ne_guest_image *)ctx->image;
    static const int segs[4] = { FR_DS, FR_ES, FR_FS, FR_GS };
    uint16_t v;
    for (int i = 0; i < 4; i++)
        if (frame_get(ctx, cpu, segs[i], &v) && (v & ~3u)) {
            win_ne_guest_present(g, v);
            /* a selector freed meanwhile (DPMI's): none */
            if (segs[i] <= FR_FS && !win_ne_guest_selector_live(g, v))
                frame_set(ctx, cpu, segs[i], 0);
        }
    int at = service == WIN_NE_SERVICE_INT21 || service == WIN_NE_SERVICE_YIELD ? 4 :
             service == WIN_NE_SERVICE_BIOS ? 6 :
             (service == WIN_NE_SERVICE_NP || service == WIN_NE_SERVICE_GP) ? 8 : 0;
    if (at && frame_get(ctx, cpu, at, &v))
        win_ne_guest_present(g, v);
    /* a call through the gate: the caller's code segment, which the gateway
     * returns to from ring 0 (a #NP there could not be taken): discarded
     * meanwhile (memory the call needed), back */
    if (!at && frame_get(ctx, cpu, -2, &v) && (v & 3u) == 3u)
        win_ne_guest_present(g, v);
}

/* a #NP of a program's that ends it (not in win_ne_guest_api, which is on the
 * stack once for each of its nested calls) */
static __attribute__((noinline)) void absent_note(const char *path, uint16_t sel, int fault)
{
    char msg[200];
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            name = p + 1;
    if (fault)
        wsprintf(msg, "%s caused a Segment Not Present fault (selector %04X).", name,
                 (unsigned)sel);
    else
        wsprintf(msg, "There is not enough memory to load a segment (%04X) of %s.",
                 (unsigned)sel, name);
    MessageBox(0, msg, "Application Error", 0x10u);    /* MB_ICONSTOP */
}

int win_ne_guest_api(void *opaque, win_ne_regs *cpu, uint16_t service)
{
    if (!cpu) return 0;
    win_ne_guest_api_context *ctx = (win_ne_guest_api_context *)opaque;
    uint32_t value = 0;
    int dword = 0;
    uint16_t arg, ptr_seg;
    switch (service) {
    case 91: {    /* KERNEL.InitTask: registers; the DLLs it needs started first */
        win_ne_guest_image *g = (win_ne_guest_image *)ctx->image;
        if (g && g->loader_stack && (cpu->ss & ~3u) != (g->loader_stack & ~3u)) {
            win_ne_guest_global_free(g, g->loader_stack);   /* a self-loading one's */
            g->loader_stack = 0;                            /* loader's: done */
        }
        win_ne_dll_init(ctx);
        if (!init_task(ctx, cpu, &value)) {
            ctx->invalid_args = 1;
            value = 0;
        }
        dword = 1;
        break;
    }
    case 30:      /* KERNEL.WaitEvent(HTASK): the task's event, waited for */
        value = read_stack_word(ctx, cpu, 4, &arg) ? (uint16_t)WaitEvent(arg) : 0;
        break;
    case 0x1005:  /* USER.InitApp(HINSTANCE) */
        value = 1;
        break;
    case 49: {    /* KERNEL.GetModuleFileName(HINSTANCE, LPSTR, int) */
        uint16_t size, off, sel, module;
        value = 0;
        if (!read_stack_word(ctx, cpu, 4, &size) || !read_stack_word(ctx, cpu, 6, &off) ||
            !read_stack_word(ctx, cpu, 8, &sel) || !read_stack_word(ctx, cpu, 10, &module) ||
            !size) {
            ctx->invalid_args = 1;
            break;
        }
        const win_ne_guest_image *g = ctx->image;
        const char *p = ctx->path ? ctx->path : "";
        /* A nonzero hInstance can designate a loaded Win16 DLL, not just
         * the running EXE.  An unknown handle is not the EXE's filename. */
        if (module && (module & ~3u) != (dgroup(g) & ~3u) &&
            (!g->module_db || (module & ~3u) != (g->module_db & ~3u))) {
            p = NULL;
            for (uint16_t i = 0; i < g->dll_count && !p; i++) {
                const win_ne_guest_dll *dll = &g->dlls[i];
                for (uint16_t j = 0; j < dll->count; j++)
                    if ((g->dll_segments[dll->first + j].selector & ~3u) ==
                        (module & ~3u)) {
                        p = dll->path;
                        break;
                    }
            }
            if (!p)
                break;
        }
        uint16_t n = (uint16_t)strlen(p);
        if (n > size - 1u)
            n = (uint16_t)(size - 1u);
#ifdef WINN_NE_HOST
        /* the host's name of the file (win_file_native), as DOS has it */
        char dos[256];
        if (n >= sizeof(dos))
            n = sizeof(dos) - 1;
        for (uint16_t i = 0; i < n; i++)
            dos[i] = p[i] == '/' ? '\\' : p[i];
        p = dos;
#endif
        static const char nul = 0;
        if (!write_segment(ctx, sel, off, p, n) || !write_segment(ctx, sel, (uint32_t)off + n, &nul, 1))
            ctx->invalid_args = 1;
        else
            value = n;
        break;
    }
    case 108:     /* KERNEL.SwitchStackTo(seg, ptr, top) */
    case 109:     /* KERNEL.SwitchStackBack */
        if (!switch_stack(ctx, cpu, service == 109))
            ctx->invalid_args = 1;
        break;
    case 55:      /* KERNEL.Catch(LPCATCHBUF): 0, and where it returns to */
    case 56: {    /* KERNEL.Throw(LPCATCHBUF, int): back there, Catch giving the int */
        int r = catch_throw(ctx, cpu, service == 56, &value);
        if (r != 1)
            return r;
        break;
    }
    case WIN_NE_SERVICE_YIELD: {
        /* the yield vector: AX, DX and the flags as they were, but IF (set
         * to take it) */
        uint16_t ax, dx, flags;
        if (!frame_get(ctx, cpu, FR_AX, &ax) || !frame_get(ctx, cpu, FR_DX, &dx) ||
            !frame_get(ctx, cpu, FR_FLAGS, &flags))
            return 0;
        flags &= (uint16_t)~0x200u;
        if (!frame_set(ctx, cpu, FR_FLAGS, flags))
            return 0;
        /* The guest need not return to GetMessage while synthesizing PCM.
         * Pump its native wave device here, in the original DOS context. */
        win_dll_audio_service();
        if (ctx->yield && ctx->yield()) {
            ctx->stopped = 1;
            return WINX86_SERVICE_EXIT;
        }
        value = ((uint32_t)dx << 16) | ax;
        dword = 1;
        break;
    }
    case WIN_NE_SERVICE_BIOS:
        if (!bios(ctx, cpu, &value))
            return 0;
        dword = 1;
        break;
    case WIN_NE_SERVICE_NP: {
        /* #NP: the segment of the error code's selector in memory (loaded
         * on call, or discarded), the instruction again; AX and DX the stub
         * keeps. Another selector, or no memory for it: as Windows, the end */
        uint16_t err;
        win_ne_guest_image *g = (win_ne_guest_image *)ctx->image;
        if (!frame_get(ctx, cpu, 4, &err))
            return 0;
        int r = win_ne_guest_present(g, (uint16_t)((err & ~7u) | 3u));
        if (r != 1) {
            absent_note(g->path, (uint16_t)(err | 3u), r < 0);
            ctx->stopped = 1;
            return WINX86_SERVICE_EXIT;
        }
        value = 0;
        dword = 1;
        break;
    }
    case WIN_NE_SERVICE_GP: {
        /* CPL=3, IOPL=0 faults on CLI/STI.  Recover only these opcodes;
         * maintain the task's VIF, without changing the physical IF or
         * allowing a guest to mask the DOS host's hardware interrupts. */
        uint16_t err = 0, ip = 0, cs = 0;
        uint8_t opcode = 0;
        int valid = ctx && ctx->image && frame_get(ctx, cpu, 4, &err) &&
                    frame_get(ctx, cpu, 6, &ip) && frame_get(ctx, cpu, 8, &cs);
        if (valid && err == 0 && (cs & 3u) == 3u &&
            read_segment(ctx, cs, ip, &opcode, 1) &&
            (opcode == 0xfau || opcode == 0xfbu) &&
            frame_set(ctx, cpu, 6, (uint16_t)(ip + 1u))) {
            win_ne_virtual_if(ctx, opcode == 0xfbu ? 1u : 0u);
            value = 0;
            dword = 1;
            break;
        }
        const int port = valid && err == 0 && (cs & 3u) == 3u ? port_io(ctx, cpu, cs, ip) : 0;
        if (port && frame_set(ctx, cpu, 6, (uint16_t)(ip + (unsigned)port))) {
            value = 0;
            dword = 1;
            break;
        }
        /* INT n above DOS's (the IDT has those up to 33h): nobody answers
         * it, as in DOS without its driver: back behind it, the registers as
         * they were (Myst asks INT 4Bh, the DMA services, for a version). */
        uint8_t in[2];
        if (valid && (err & 7u) == 2u && (err >> 3) > 0x33u && (cs & 3u) == 3u &&
            read_segment(ctx, cs, ip, in, 2) && in[0] == 0xcdu && in[1] == err >> 3 &&
            frame_set(ctx, cpu, 6, (uint16_t)(ip + 2u))) {
            value = 0;
            dword = 1;
            break;
        }
        /* All other general-protection faults still terminate the guest. */
        memset(&ctx->fault, 0, sizeof(ctx->fault));
        ctx->fault.vector = 13;
        if (valid) {
            ctx->fault.frame_valid = 1;
            ctx->fault.cs = cs;
            ctx->fault.ip = ip;
            win_ne_fault_segment(ctx->image, &ctx->fault);
        }
        ctx->dead = 1;
        return WINX86_SERVICE_EXIT;
    }
    case WIN_NE_SERVICE_INT21: {
        int r = int21(ctx, cpu, &value);
        if (r != 1)
            return r;
        dword = 1;
        break;
    }
    case 3:       value = GetVersion(); dword = 1; break;
    case 36:      value = GetCurrentTask(); break;
    case 152:     value = GetNumTasks(); break;
    case 0x100d:  value = GetTickCount(); dword = 1; break;
    case 88: case 89: /* KERNEL.lstrcpy/lstrcat: (FAR dst, FAR src) */
        {
            uint16_t src_off, src_sel, dst_off, dst_sel;
            dword = 1;          /* return destination FAR pointer in DX:AX */
            if (!read_stack_word(ctx, cpu, 4, &src_off) ||
                !read_stack_word(ctx, cpu, 6, &src_sel) ||
                !read_stack_word(ctx, cpu, 8, &dst_off) ||
                !read_stack_word(ctx, cpu, 10, &dst_sel) ||
                !guest_string_edit(ctx, dst_sel, dst_off,
                                   src_sel, src_off, service == 89)) {
                if (ctx) ctx->invalid_args = 1;
                value = 0;
            } else {
                value = ((uint32_t)dst_sel << 16) | dst_off;
            }
        }
        break;
    case 90:      /* KERNEL.90 lstrlen(LPCSTR): 16:16 FAR pointer */
        {
            uint16_t len = 0;
            if (!read_stack_word(ctx, cpu, 4, &arg) ||
                !read_stack_word(ctx, cpu, 6, &ptr_seg) ||
                /* NULL's is 0, no error (Broderbund's installer asks it) */
                ((ptr_seg || arg) && !guest_strlen(ctx, ptr_seg, arg, &len))) {
                if (ctx) ctx->invalid_args = 1;
            }
            value = len;
        }
        break;
    case 0x1001: /* USER.1 MessageBox(HWND, FAR text, FAR caption, UINT) */
        value = message_box(ctx, cpu, 4);
        break;
    case 0x13a2: /* USER.930 MessageBoxEx(..., WORD language): the same */
        value = message_box(ctx, cpu, 6);
        break;
    case 0x10b3:  /* USER.179 GetSystemMetrics(int): Win16 WORD argument */
        if (!read_stack_word(ctx, cpu, 4, &arg)) {
            if (ctx) ctx->invalid_args = 1;
            value = 0;
        } else {
            /* the caption's (4) and the menu bar's height (15) as Windows 3.1
             * counts them, the first with both its lines, the second with
             * none: the same sum (Delphi sizes its window by it); so what a
             * maximized window has below its caption (17) is less by a line
             * (WinBench's is to have that but the menu bar) */
            value = (uint16_t)(GetSystemMetrics((int)(int16_t)arg) + (arg == 4) -
                               (arg == 15 || arg == 17));
        }
        break;
    case 0x10b4:  /* USER.180 GetSysColor(int): DWORD result */
        dword = 1;
        if (!read_stack_word(ctx, cpu, 4, &arg)) {
            if (ctx) ctx->invalid_args = 1;
            value = 0;
        } else {
            value = GetSysColor((int)(int16_t)arg);
        }
        break;
    default:
        if (!win_ne_guest_user(ctx, cpu, service, &value, &dword)) {
            ctx->unsupported = service;
            if (service >= WIN_NE_SERVICE_UNDEFINED)
                win_ne_guest_undefined_text(ctx->image, service, ctx->undefined,
                                            sizeof(ctx->undefined));
            return 0;
        }
        break;
    }
    cpu->gprx[regax].r16 = (uint16_t)value;
    cpu->gprx[regdx].r16 = dword ? (uint16_t)(value >> 16) : 0;
    /* KERNEL's GetProcAddress and EntryAddrProc leave CX = AX OR DX (zero:
     * none), as callers test it (Word for Windows 1.0's loader: JCXZ) */
    if ((service == 50 || service == 667) && !frame_set(ctx, cpu, FR_CX, (uint16_t)(value | value >> 16)))
        return 0;
    if (ctx && ctx->image)
        forget_dead(ctx, cpu);
    return 1;
}
