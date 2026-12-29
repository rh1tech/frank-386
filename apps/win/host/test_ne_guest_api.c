/* Verify checked 16-bit PASCAL stack, FAR pointer and DX:AX marshalling. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../core/ne_guest_api.h"
#include "../core/ne_boot.h"

#define BASE 0x30000u
static uint8_t mem[256];

static int read_guest(void *opaque, uint32_t addr, void *dst, uint32_t n)
{
    (void)opaque;
    if (addr < BASE || addr - BASE > sizeof(mem) ||
        n > sizeof(mem) - (addr - BASE)) return 0;
    memcpy(dst, mem + (addr - BASE), n);
    return 1;
}
static int write_guest(void *opaque, uint32_t addr, const void *src, uint32_t n)
{
    (void)opaque;
    if (addr < BASE || addr - BASE > sizeof(mem) ||
        n > sizeof(mem) - (addr - BASE)) return 0;
    memcpy(mem + (addr - BASE), src, n);
    return 1;
}
static void put16(size_t at, uint16_t n)
{
    assert(at + 1 < sizeof(mem));
    mem[at] = (uint8_t)n;
    mem[at+1] = (uint8_t)(n >> 8);
}

void *win_alloc(size_t n) { return calloc(1, n); }
void win_free(void *p) { free(p); }
uint32_t GetVersion(void) { return 0x07000A03UL; }
uint16_t GetCurrentTask(void) { return 0x1234; }
unsigned int GetNumTasks(void) { return 2; }
uint32_t GetTickCount(void) { return 0x34567890UL; }
int GetSystemMetrics(int id) { return id == 0 ? 640 : -1; }
uint32_t GetSysColor(int id) { return id == 5 ? 0x00123456u : 0; }
static unsigned messagebox_calls;
static unsigned wave_services;
void win_dll_audio_service(void) { wave_services++; }
int MessageBox(uint16_t owner, const char *text, const char *title, unsigned type)
{
    assert(owner == 0 && type == 0);
    assert(!strcmp(text, "Hello from Win16 NE"));
    assert(!strcmp(title, "NE dialog"));
    messagebox_calls++;
    return 1; /* IDOK */
}

static uint16_t get16(size_t at) { return (uint16_t)(mem[at] | mem[at + 1] << 8); }
static int port_calls;
static uint16_t port_last;

static void port_io(uint16_t port, int bytes, int out, uint16_t *v)
{
    port_calls++;
    port_last = port;
    if (!out)
        *v = bytes == 2 ? 0x5aa5 : 0xa5;
}

win_ne_guest_segment *win_ne_guest_find(win_ne_guest_image *g, uint16_t sel)
{
    for (uint16_t i = 1; g && i <= g->info.segment_count; i++)
        if ((g->segments[i].selector & ~3u) == (sel & ~3u))
            return &g->segments[i];
    return NULL;
}

int main(void)
{
    win_ne_regs cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.gprx[regax].r32 = 0x1234FFFF;
    cpu.gprx[regdx].r32 = 0x5678FFFF;
    assert(win_ne_guest_api(NULL, &cpu, 3));
    assert(cpu.gprx[regax].r16 == 0x0A03);
    assert(cpu.gprx[regdx].r16 == 0x0700);
    assert(cpu.gprx[regax].r32 == 0x12340A03);
    assert(cpu.gprx[regdx].r32 == 0x56780700);
    assert(win_ne_guest_api(NULL, &cpu, 36) && cpu.gprx[regax].r16 == 0x1234);
    assert(cpu.gprx[regdx].r16 == 0);
    assert(win_ne_guest_api(NULL, &cpu, 152) && cpu.gprx[regax].r16 == 2);
    assert(win_ne_guest_api(NULL, &cpu, 0x100d));
    assert(cpu.gprx[regax].r16 == 0x7890 && cpu.gprx[regdx].r16 == 0x3456);

    win_ne_guest_segment segments[2] = { {0}, {BASE, sizeof(mem), 0x18, 1, 0, 0} };
    win_ne_guest_image img = { 0 };
    img.info.segment_count = 1;
    img.segments = segments;
    img.ss = 0x18;
    img.io.write = write_guest;
    win_ne_guest_api_context ctx = { .image = &img, .read = read_guest, .path = "TEST.EXE", .show = 1,
                                     .virtual_if = 1 };
    win_ne_guest_api_context other = { .virtual_if = 1 };
    assert(win_ne_virtual_if(&ctx, 2) == 1);
    assert(win_ne_virtual_if(&ctx, 0) == 1 && ctx.virtual_if == 0);
    assert(win_ne_virtual_if(&ctx, 2) == 0);
    assert(win_ne_virtual_if(&other, 2) == 1); /* task state is isolated */
    assert(win_ne_virtual_if(&ctx, 1) == 0 && ctx.virtual_if == 1);
    assert(win_ne_virtual_if(&ctx, 2) == 1);
    cpu.gprx[regsp].r16 = 0x80; /* SS:SP points at caller's far return IP */
    cpu.ss = 0x18;
    put16(0x80, 0x2222);
    put16(0x82, 0x0010);

    /* USER.GetSystemMetrics(0): one word at SP+4 */
    put16(0x84, 0);
    assert(win_ne_guest_api(&ctx, &cpu, 0x10b3));
    assert(cpu.gprx[regax].r16 == 640 && cpu.gprx[regdx].r16 == 0);
    /* USER.GetSysColor(5): DWORD result in DX:AX */
    put16(0x84, 5);
    assert(win_ne_guest_api(&ctx, &cpu, 0x10b4));
    assert(cpu.gprx[regax].r16 == 0x3456 && cpu.gprx[regdx].r16 == 0x0012);

    /* #GP of a program's IN and OUT: made for it, AL or AX the result in the
     * saved registers, IP behind it; a write Windows keeps is not made */
    static const struct { uint8_t code[2]; uint16_t dx, ax; int calls; uint16_t port, after; } io[] = {
        { { 0xe4, 0x61 }, 0, 0x1234, 1, 0x61, 0x12a5 },         /* in al,61h */
        { { 0xe6, 0x61 }, 0, 0x1234, 1, 0x61, 0x1234 },         /* out 61h,al */
        { { 0xed, 0 }, 0x3da, 0x1234, 1, 0x3da, 0x5aa5 },       /* in ax,dx */
        { { 0xee, 0 }, 0x3c8, 0x1234, 1, 0x3c8, 0x1234 },       /* out dx,al */
        { { 0xe6, 0x21 }, 0, 0x12ff, 0, 0, 0x12ff },            /* the IRQ mask */
        { { 0xe6, 0x43 }, 0, 0x1236, 0, 0, 0x1236 },            /* counter 0's mode */
        { { 0xe6, 0x43 }, 0, 0x12b4, 1, 0x43, 0x12b4 },         /* counter 2's */
        { { 0xe6, 0x43 }, 0, 0x1200, 1, 0x43, 0x1200 },         /* counter 0 latched */
    };
    cpu.frame = BASE + 0x60;
    ctx.port = port_io;
    for (unsigned i = 0; i < sizeof(io) / sizeof(io[0]); i++) {
        mem[0x90] = io[i].code[0];
        mem[0x91] = io[i].code[1];
        put16(0x60, io[i].ax);
        put16(0x62, io[i].dx);
        put16(0x64, 0);
        put16(0x66, 0x90);
        put16(0x68, 0x1b);
        port_calls = 0;
        assert(win_ne_guest_api(&ctx, &cpu, WIN_NE_SERVICE_GP) == 1 && !ctx.dead);
        assert(port_calls == io[i].calls && (!port_calls || port_last == io[i].port));
        assert(get16(0x60) == io[i].after && get16(0x62) == io[i].dx);
        assert(get16(0x66) == (io[i].code[0] & 8 ? 0x91 : 0x92));
    }

    /* Win16 yield must service native PCM without waiting for GetMessage,
     * and preserve the ring-0 frame's saved AX:DX. */
    cpu.frame = BASE + 0x60;
    put16(0x60, 0x1234); /* AX */
    put16(0x56, 0xabcd); /* DX */
    put16(0x66, 0x0200); /* FLAGS */
    assert(win_ne_guest_api(&ctx, &cpu, WIN_NE_SERVICE_YIELD));
    assert(wave_services == 1);
    assert(cpu.gprx[regax].r16 == 0x1234 && cpu.gprx[regdx].r16 == 0xabcd);
    assert(mem[0x66] == 0x00 && mem[0x67] == 0x00);
    cpu.frame = 0;

    /* KERNEL.lstrlen(SS:0x10): valid FAR pointer */
    memcpy(mem + 0x10, "NE arguments", 13);
    put16(0x84, 0x10); put16(0x86, 0x18);
    assert(win_ne_guest_api(&ctx, &cpu, 90));
    assert(cpu.gprx[regax].r16 == 12 && cpu.gprx[regdx].r16 == 0);
    assert(!ctx.invalid_args);
    /* MessageBox args are pushed left-to-right (Win16 PASCAL). */
    memcpy(mem + 0x10, "Hello from Win16 NE", 20);
    memcpy(mem + 0x40, "NE dialog", 10);
    put16(0x84, 0);               /* type, last argument */
    put16(0x86, 0x40); put16(0x88, 0x18); /* caption */
    put16(0x8a, 0x10); put16(0x8c, 0x18); /* text */
    put16(0x8e, 0);               /* HWND */
    assert(win_ne_guest_api(&ctx, &cpu, 0x1001));
    assert(messagebox_calls == 1 && cpu.gprx[regax].r16 == 1);
    put16(0x8c, 0xffff);           /* invalid text selector */
    assert(win_ne_guest_api(&ctx, &cpu, 0x1001));
    assert(ctx.invalid_args && messagebox_calls == 1);
    ctx.invalid_args = 0;
    /* Invalid selector: no out-of-bounds read, fault latched. */
    put16(0x86, 0x7777);
    assert(win_ne_guest_api(&ctx, &cpu, 90));
    assert(ctx.invalid_args && cpu.gprx[regax].r16 == 0);
    ctx.invalid_args = 0;
    /* NULL: 0, and no fault (installers ask it). */
    put16(0x84, 0); put16(0x86, 0);
    cpu.gprx[regax].r16 = 0xffff;
    assert(win_ne_guest_api(&ctx, &cpu, 90));
    assert(!ctx.invalid_args && cpu.gprx[regax].r16 == 0);
    /* Unterminated string at the end of the segment is rejected. */
    put16(0x84, 254); put16(0x86, 0x18);
    mem[254] = 'X'; mem[255] = 'Y';
    assert(win_ne_guest_api(&ctx, &cpu, 90) && ctx.invalid_args);
    ctx.invalid_args = 0;
    /* Read spanning the segment boundary must fail before the callback. */
    cpu.gprx[regsp].r16 = 252;
    assert(win_ne_guest_api(&ctx, &cpu, 0x10b3) && ctx.invalid_args);

    /* KERNEL.lstrcpy: two FAR parameters; destination must be writable. */
    ctx.invalid_args = 0;
    cpu.gprx[regsp].r16 = 0x80;
    memcpy(mem + 0xb0, "Copy", 5);
    memset(mem + 0x90, 0x55, 32);
    put16(0x84, 0xb0); put16(0x86, 0x18); /* source FAR */
    put16(0x88, 0x90); put16(0x8a, 0x18); /* destination FAR */
    assert(win_ne_guest_api(&ctx, &cpu, 88));
    assert(!ctx.invalid_args && !strcmp((char *)mem+0x90, "Copy"));
    assert(cpu.gprx[regax].r16 == 0x90 && cpu.gprx[regdx].r16 == 0x18);

    /* KERNEL.lstrcat: append while retaining the destination FAR result. */
    memcpy(mem + 0xb0, " Win16", 7);
    assert(win_ne_guest_api(&ctx, &cpu, 89));
    assert(!strcmp((char *)mem+0x90, "Copy Win16"));
    assert(cpu.gprx[regax].r16 == 0x90 && cpu.gprx[regdx].r16 == 0x18);

    /* A string copied onto itself (PIFEDIT does it): nothing changes. */
    put16(0x84, 0x90);
    assert(win_ne_guest_api(&ctx, &cpu, 88) && !ctx.invalid_args);
    assert(!strcmp((char *)mem+0x90, "Copy Win16"));
    assert(cpu.gprx[regax].r16 == 0x90 && cpu.gprx[regdx].r16 == 0x18);
    /* Overlapping: copied a byte at a time from the front, as KERNEL does. */
    put16(0x84, 0x91);
    assert(win_ne_guest_api(&ctx, &cpu, 88) && !ctx.invalid_args);
    assert(!strcmp((char *)mem+0x90, "opy Win16"));
    memcpy(mem + 0x90, "Copy Win16", 11);
    put16(0x84, 0xb0);
    /* Destination too small: reject before the first write. */
    put16(0x88, 0xfd);
    mem[0xfd] = 0x5a;
    assert(win_ne_guest_api(&ctx, &cpu, 88) && ctx.invalid_args);
    assert(mem[0xfd] == 0x5a);
    ctx.invalid_args = 0;
    put16(0x88, 0x90);
    /* Reject writes to code segments, including a valid readable string. */
    segments[1].flags = 0;
    assert(win_ne_guest_api(&ctx, &cpu, 88) && ctx.invalid_args);
    segments[1].flags = 1;
    ctx.invalid_args = 0;
    /* No guest write callback means no modification. */
    img.io.write = NULL;
    assert(win_ne_guest_api(&ctx, &cpu, 88) && ctx.invalid_args);
    assert(!strcmp((char *)mem+0x90, "Copy Win16"));
    img.io.write = write_guest;
    ctx.invalid_args = 0;

    /* Long strings cross the 64-byte staging buffer without truncation. */
    img.io.write = write_guest;
    ctx.invalid_args = 0;
    for (unsigned i = 0; i < 80; ++i)
        mem[0xa0+i] = (uint8_t)('a' + i % 26);
    mem[0xf0] = 0;
    put16(0x84, 0xa0); put16(0x86, 0x18); /* source */
    put16(0x88, 0x10); put16(0x8a, 0x18); /* destination */
    assert(win_ne_guest_api(&ctx, &cpu, 88) && !ctx.invalid_args);
    assert(!memcmp(mem + 0x10, mem + 0xa0, 81));
    assert(cpu.gprx[regax].r16 == 0x10 && cpu.gprx[regdx].r16 == 0x18);

    assert(!win_ne_guest_api(&ctx, &cpu, 1));
    assert(!win_ne_guest_api(NULL, NULL, 3));
    puts("ne guest stack/api: PASS");
    return 0;
}
