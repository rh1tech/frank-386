/* Real -> 16-bit protected -> real trampoline bytecode emitter.
 * Copyright (c) 2026 murm386 contributors. MIT License.
 */
#include "ne_boot.h"
#include "x86bridge.h"
#include <string.h>

typedef struct {
    uint8_t bytes[WIN_NE_BOOT_CAPACITY];
    size_t n;
    int overflow;
} emitter;
static void b8(emitter *e, uint8_t v)
{
    if (e->n < sizeof(e->bytes)) e->bytes[e->n] = v;
    else e->overflow = 1;
    e->n++;
}
static void b16(emitter *e, uint16_t v)
{
    b8(e, (uint8_t)v); b8(e, (uint8_t)(v >> 8));
}
static void b32(emitter *e, uint32_t v)
{
    b16(e, (uint16_t)v); b16(e, (uint16_t)(v >> 16));
}
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void patch16(emitter *e, size_t at, uint16_t v)
{
    e->bytes[at] = (uint8_t)v;
    e->bytes[at + 1] = (uint8_t)(v >> 8);
}

size_t win_ne_boot_make(uint8_t *buffer, size_t capacity,
                        const win_ne_boot_args *a)
{
    if (!buffer || !a || capacity < WIN_NE_BOOT_CAPACITY ||
        (a->pm_segment & 7u) || !a->pm_segment || !a->rm_segment ||
        !a->ne_cs || !a->ne_ss || (!a->flat && a->ne_sp < 64u) || !a->tss || !a->ring0 ||
        (a->flat && (!a->fs || a->flat_sp < 64u)) ||
        !a->exit_gate || !a->cbret_gate ||
        a->gdt_linear >= 0x1000000u || !a->gdt_limit ||
        ((uint32_t)a->rm_segment << 4) < WIN_NE_BOOT_OFFSET ||
        ((uint32_t)a->rm_segment << 4) +
            (WIN_NE_THUNK_SEGMENT_BYTES - WIN_NE_BOOT_OFFSET) >= 0x1000000u)
        return 0;

    emitter e = { 0 };
    /* Entry is addressed as RM_SEG:0000, with the thunk allocation aligned
     * to 16 bytes.  CLI, load saved/new GDTR, then enable PE. */
    b8(&e, 0xfa);                              /* cli */
    b8(&e, 0x8c); b8(&e, 0xc8);                /* mov ax,cs */
    b8(&e, 0x8e); b8(&e, 0xd8);                /* mov ds,ax */
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x06); /* sgdt [saved_gdtr] */
    size_t save_ref1 = e.n; b16(&e, WIN_NE_BOOT_SAVED_GDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x0e); /* sidt [saved_idtr] */
    b16(&e, WIN_NE_BOOT_SAVED_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16); /* lgdt [new_gdtr] */
    size_t new_ref = e.n; b16(&e, WIN_NE_BOOT_NEW_GDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e); /* lidt [private_idtr] */
    b16(&e, WIN_NE_BOOT_NEW_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0); /* mov eax,cr0 */
    b8(&e, 0x0c); b8(&e, 0x01);                /* or al,1 */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0); /* mov cr0,eax */
    b8(&e, 0xea);                              /* jmp far pm:selector */
    size_t pm_ref = e.n; b16(&e, 0); b16(&e, a->pm_segment);
    size_t pm_start = e.n;

    /* ring 0: the TSS, the ring 0 stack; then into the entry in ring 3 by
     * a far return (SS:SP, CS:IP), DS and ES its DGROUP */
    b8(&e, 0xb8); b16(&e, a->tss);            /* mov ax,tss */
    b8(&e, 0x0f); b8(&e, 0x00); b8(&e, 0xd8); /* ltr ax */
    b8(&e, 0xb8); b16(&e, a->ring0);          /* mov ax,ring0 */
    b8(&e, 0x8e); b8(&e, 0xd0);               /* mov ss,ax */
    b8(&e, 0xbc); b16(&e, (uint16_t)WIN_NE_RING0_BYTES); /* mov sp,top */
    if (a->flat) {                            /* push dword ss3, esp3, cs3, eip3 */
        b8(&e, 0x66); b8(&e, 0x68); b32(&e, a->ne_ss);
        b8(&e, 0x66); b8(&e, 0x68); b32(&e, a->flat_sp);
        b8(&e, 0x66); b8(&e, 0x68); b32(&e, a->ne_cs);
        b8(&e, 0x66); b8(&e, 0x68); b32(&e, a->flat_ip);
    } else {
        b8(&e, 0x68); b16(&e, a->ne_ss);      /* push ss3 */
        b8(&e, 0x68); b16(&e, a->ne_sp);      /* push sp3 */
        b8(&e, 0x68); b16(&e, a->ne_cs);      /* push cs3 */
        b8(&e, 0x68); b16(&e, a->ne_ip);      /* push ip3 */
    }
    b8(&e, 0xb8); b16(&e, a->ne_ss);          /* mov ax,ds3 */
    b8(&e, 0x8e); b8(&e, 0xd8);               /* mov ds,ax */
    b8(&e, 0x8e); b8(&e, 0xc0);               /* mov es,ax */
    if (a->flat) {
        b8(&e, 0xb8); b16(&e, a->fs);         /* mov ax,fs3 */
        b8(&e, 0x8e); b8(&e, 0xe0);           /* mov fs,ax */
        b8(&e, 0x66);                         /* o32 */
    }
    b8(&e, 0xcb);                             /* retf: ring 3 */

    /* the exit: the entry returned to the exit stub, which called the exit
     * gate; ring 0 with its result in DX:AX */
    if (e.n > WIN_NE_BOOT_EXIT_OFFSET - WIN_NE_BOOT_OFFSET)
        return 0;
    while (e.n < WIN_NE_BOOT_EXIT_OFFSET - WIN_NE_BOOT_OFFSET)
        b8(&e, 0xcc);
    if (a->flat) {
        b8(&e, 0x66); b8(&e, 0x89); b8(&e, 0xc3); /* mov ebx,eax */
    } else {
        b8(&e, 0x89); b8(&e, 0xc3);           /* mov bx,ax (return LO) */
        b8(&e, 0x89); b8(&e, 0xd1);           /* mov cx,dx (return HI) */
    }
    b8(&e, 0xfa);                             /* cli */
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0); /* mov eax,cr0 */
    b8(&e, 0x24); b8(&e, 0xfe);               /* and al,~PE */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0); /* mov cr0,eax */
    b8(&e, 0xea);                              /* jmp far rm:offset */
    size_t rm_ref = e.n; b16(&e, 0); b16(&e, a->rm_segment);
    size_t rm_start = e.n;

    b8(&e, 0x8c); b8(&e, 0xc8);               /* mov ax,cs */
    b8(&e, 0x8e); b8(&e, 0xd8);               /* mov ds,ax */
    b8(&e, 0x8e); b8(&e, 0xd0);               /* mov ss,ax */
    b8(&e, 0x8e); b8(&e, 0xc0);               /* mov es,ax */
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e);/* lidt [saved_idtr] */
    b16(&e, WIN_NE_BOOT_SAVED_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16);/* lgdt [saved_gdtr] */
    size_t save_ref2 = e.n; b16(&e, WIN_NE_BOOT_SAVED_GDTR_OFFSET);
    b8(&e, 0xba); b16(&e, WINX86_BRIDGE_PORT); /* mov dx,port */
    b8(&e, 0xb8); b16(&e, WINX86_BRIDGE_EXIT);/* mov ax,exit */
    b8(&e, 0xef);                              /* out dx,ax */
    b8(&e, 0xeb); b8(&e, 0xfe);                /* jmp $ (should never run) */

    size_t saved = WIN_NE_BOOT_SAVED_GDTR_OFFSET;
    size_t fresh = WIN_NE_BOOT_NEW_GDTR_OFFSET;

    /* A Win16 API thunk CALL FARs the shared gateway through the API call
     * gate (a DOS or yield stub directly). The gateway saves the guest
     * register/segment state on the ring 0 stack, drops CR0.PE, and issues
     * OUT from real mode. The ARM handler may now call BIOS/DOS. On return
     * the gateway re-enters PE, reloads TR, restores the registers and
     * returns to ring 3 (or the stub). */
    if (e.n > WIN_NE_BOOT_GATEWAY_OFFSET - WIN_NE_BOOT_OFFSET)
        return 0;
    while (e.n < WIN_NE_BOOT_GATEWAY_OFFSET - WIN_NE_BOOT_OFFSET)
        b8(&e, 0xcc);
    /* CS points at the full thunk segment while PE=1, so scratch offsets
     * carry WIN_NE_BOOT_OFFSET. In RM, DS points at this boot image alone. */
#define PM_SCRATCH(o) ((uint16_t)(WIN_NE_BOOT_OFFSET + (o)))
    /* The native side does all of that itself: it puts the registers on the
     * ring 0 stack, and returns to the caller. What it cannot return to it
     * leaves to the code after the OUT, with SP at those registers. */
    size_t callback_rm_ref = 0, callback_rm = 0, callback_pm_ref = 0, callback_pm = 0;
    if (a->direct) {
        b8(&e, 0xe7); b8(&e, WINX86_DIRECT_PORT); /* out port,ax */
        goto resume;
    }
    b8(&e, 0x2e); b8(&e, 0xa3); b16(&e, PM_SCRATCH(WIN_NE_BOOT_SVC_OFFSET));
    b8(&e, 0x2e); b8(&e, 0x89); b8(&e, 0x26);
    b16(&e, PM_SCRATCH(WIN_NE_BOOT_CALL_SP_OFFSET)); /* mov cs:[call_sp],sp */
    b8(&e, 0x60); /* pusha (16-bit) */
    b8(&e, 0x1e); b8(&e, 0x06); b8(&e, 0x9c); /* push ds,es,flags */
    b8(&e, 0x0f); b8(&e, 0xa0);               /* push fs */
    b8(&e, 0x0f); b8(&e, 0xa8);               /* push gs */
    if (!a->flat) {                           /* push eax: its high half (CR0 goes */
        b8(&e, 0x66); b8(&e, 0x50);           /* through EAX), 386 code's between two */
    }                                         /* instructions at its turn's end */
    b8(&e, 0x8c); b8(&e, 0xd0); /* mov ax,ss */
    b8(&e, 0x2e); b8(&e, 0xa3); b16(&e, PM_SCRATCH(WIN_NE_BOOT_PM_SS_OFFSET));
    b8(&e, 0x2e); b8(&e, 0x89); b8(&e, 0x26);
    b16(&e, PM_SCRATCH(WIN_NE_BOOT_PM_SP_OFFSET));
    b8(&e, 0xfa); /* cli */
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0); /* mov eax,cr0 */
    b8(&e, 0x24); b8(&e, 0xfe);                /* and al,~PE */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0); /* mov cr0,eax */
    b8(&e, 0xea); /* jump to real-mode service code */
    callback_rm_ref = e.n; b16(&e, 0); b16(&e, a->rm_segment);
    callback_rm = e.n;

    b8(&e, 0x8c); b8(&e, 0xc8); /* mov ax,cs */
    b8(&e, 0x8e); b8(&e, 0xd8); /* mov ds,ax */
    b8(&e, 0x8e); b8(&e, 0xd0); /* mov ss,ax */
    b8(&e, 0xbc); b16(&e, 0x00ee); /* no guest pushes in RM callback */
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e); /* lidt [saved_idtr] */
    b16(&e, WIN_NE_BOOT_SAVED_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16); /* lgdt [saved_gdtr] */
    b16(&e, (uint16_t)saved);
    b8(&e, 0xba); b16(&e, WINX86_BRIDGE_PORT); /* mov dx,port */
    b8(&e, 0xa1); b16(&e, WIN_NE_BOOT_SVC_OFFSET); /* mov ax,[svc] */
    b8(&e, 0xef); /* OUT: return to the owning ARM WINN thread, in RM */
    b8(&e, 0xa3); b16(&e, WIN_NE_BOOT_RESULT_AX_OFFSET);
    b8(&e, 0x89); b8(&e, 0x16); b16(&e, WIN_NE_BOOT_RESULT_DX_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16); /* lgdt [new_gdtr] */
    b16(&e, (uint16_t)fresh);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e); /* lidt [private_idtr] */
    b16(&e, WIN_NE_BOOT_NEW_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0);
    b8(&e, 0x0c); b8(&e, 0x01); /* or al,1 */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0);
    b8(&e, 0xea); /* jump to 16-bit PM resume code */
    callback_pm_ref = e.n; b16(&e, 0); b16(&e, a->pm_segment);
    callback_pm = e.n;

    b8(&e, 0xb8); b16(&e, a->tss);             /* mov ax,tss: TR may be */
    b8(&e, 0x0f); b8(&e, 0x00); b8(&e, 0xd8);  /* ltr ax   another program's */
    b8(&e, 0x2e); b8(&e, 0xa1); b16(&e, PM_SCRATCH(WIN_NE_BOOT_PM_SS_OFFSET));
    b8(&e, 0x8e); b8(&e, 0xd0); /* mov ss,ax */
    b8(&e, 0x2e); b8(&e, 0x8b); b8(&e, 0x26);
    b16(&e, PM_SCRATCH(WIN_NE_BOOT_PM_SP_OFFSET)); /* mov sp,cs:[saved] */
resume:
    if (!a->flat) {
        b8(&e, 0x66); b8(&e, 0x58);           /* pop eax */
    }
    b8(&e, 0x0f); b8(&e, 0xa9);               /* pop gs */
    b8(&e, 0x0f); b8(&e, 0xa1);               /* pop fs */
    b8(&e, 0x9d); b8(&e, 0x07); b8(&e, 0x1f); b8(&e, 0x61); /* popf,es,ds,popa */
    if (a->flat) {                            /* EAX = DX:AX, o32 retf */
        b8(&e, 0x2e); b8(&e, 0xa1); b16(&e, PM_SCRATCH(WIN_NE_BOOT_RESULT_DX_OFFSET));
        b8(&e, 0x66); b8(&e, 0xc1); b8(&e, 0xe0); b8(&e, 0x10);   /* shl eax,16 */
        b8(&e, 0x2e); b8(&e, 0xa1); b16(&e, PM_SCRATCH(WIN_NE_BOOT_RESULT_AX_OFFSET));
        b8(&e, 0x66); b8(&e, 0xcb);
    } else {
        b8(&e, 0x2e); b8(&e, 0xa1); b16(&e, PM_SCRATCH(WIN_NE_BOOT_RESULT_AX_OFFSET));
        b8(&e, 0x2e); b8(&e, 0x8b); b8(&e, 0x16);
        b16(&e, PM_SCRATCH(WIN_NE_BOOT_RESULT_DX_OFFSET));
        b8(&e, 0xcb); /* RETF to the importing Win16 thunk (ring 3) */
    }
#undef PM_SCRATCH
    if (e.overflow || e.n > WIN_NE_BOOT_SCRATCH_OFFSET)
        return 0;
    while (e.n < WIN_NE_BOOT_SCRATCH_OFFSET) b8(&e, 0xcc);
    while (e.n < WIN_NE_BOOT_CAPACITY) b8(&e, 0);
    if (callback_pm) {
        patch16(&e, callback_rm_ref, (uint16_t)callback_rm);
        patch16(&e, callback_pm_ref, (uint16_t)(WIN_NE_BOOT_OFFSET + callback_pm));
    }
    if (e.n > WIN_NE_BOOT_CAPACITY ||
        WIN_NE_BOOT_OFFSET + pm_start > UINT16_MAX)
        return 0;
    patch16(&e, save_ref1, (uint16_t)saved);
    patch16(&e, save_ref2, (uint16_t)saved);
    patch16(&e, new_ref, (uint16_t)fresh);
    patch16(&e, pm_ref, (uint16_t)(WIN_NE_BOOT_OFFSET + pm_start));
    patch16(&e, rm_ref, (uint16_t)rm_start);
    memset(buffer, 0xcc, capacity);
    memcpy(buffer, e.bytes, e.n);
    put16(buffer + WIN_NE_BOOT_NEW_GDTR_OFFSET, a->gdt_limit);
    buffer[WIN_NE_BOOT_NEW_GDTR_OFFSET + 2] = (uint8_t)a->gdt_linear;
    buffer[WIN_NE_BOOT_NEW_GDTR_OFFSET + 3] = (uint8_t)(a->gdt_linear >> 8);
    buffer[WIN_NE_BOOT_NEW_GDTR_OFFSET + 4] = (uint8_t)(a->gdt_linear >> 16);
    buffer[WIN_NE_BOOT_NEW_GDTR_OFFSET + 5] = (uint8_t)(a->gdt_linear >> 24);
    put16(buffer + WIN_NE_BOOT_NEW_IDTR_OFFSET,
          (uint16_t)(WIN_NE_FAULT_IDT_BYTES - 1u));
    uint32_t idt_base = ((uint32_t)a->rm_segment << 4) -
                        WIN_NE_BOOT_OFFSET + WIN_NE_FAULT_IDT_OFFSET;
    buffer[WIN_NE_BOOT_NEW_IDTR_OFFSET + 2] = (uint8_t)idt_base;
    buffer[WIN_NE_BOOT_NEW_IDTR_OFFSET + 3] = (uint8_t)(idt_base >> 8);
    buffer[WIN_NE_BOOT_NEW_IDTR_OFFSET + 4] = (uint8_t)(idt_base >> 16);
    buffer[WIN_NE_BOOT_NEW_IDTR_OFFSET + 5] = (uint8_t)(idt_base >> 24);
    return e.n;
}

/* The i386 core's existing call_isr() accepts 16-bit interrupt gates (0x86).
 * Every vector uses a separate MOV BX,vector / JMP near common stub. The
 * common handler notes where the exception frame is (its layout differs for
 * error-code vectors; ARM reads it), drops PE, restores the DOS descriptor
 * tables, and reports FAULT to the ARM bridge from real mode. No x86 core
 * changes are required. */
/* a 16-bit interrupt gate: P, DPL 0 (only the CPU's exceptions and
 * interrupts), DPL 3 (INT n from the program too) */
static void gate(uint8_t *idt, unsigned v, uint16_t offset, uint16_t selector, int dpl3)
{
    put16(idt + 8u*v, offset);
    put16(idt + 8u*v + 2u, selector);
    idt[8u*v + 5u] = dpl3 ? 0xe6 : 0x86;
}

/* a flat program's: a 386 interrupt gate (its frames 32-bit), DPL 0 */
static void gate386(uint8_t *idt, unsigned v, uint16_t offset, uint16_t selector)
{
    put16(idt + 8u*v, offset);
    put16(idt + 8u*v + 2u, selector);
    idt[8u*v + 5u] = 0x8e;
}

int win_ne_fault_make(uint8_t idt[WIN_NE_FAULT_IDT_BYTES],
                      uint8_t code[WIN_NE_FAULT_CODE_BYTES],
                      const win_ne_boot_args *a)
{
    if (!idt || !code || !a || !a->rm_segment || !a->pm_segment ||
        (a->pm_segment & 7u))
        return 0;
    memset(idt, 0, WIN_NE_FAULT_IDT_BYTES);
    memset(code, 0xcc, WIN_NE_FAULT_CODE_BYTES);
    if (!a->flat) {
        gate(idt, 0x20, WIN_NE_INT20_OFFSET, a->pm_segment, 1);
        gate(idt, 0x21, WIN_NE_INT21_OFFSET, a->pm_segment, 1);
    }
    /* a stub of 6 bytes for each vector but INT 20h's and 21h's */
    const unsigned common = 6u * WIN_NE_IDT_VECTORS;
    for (unsigned v = 0; v < WIN_NE_IDT_VECTORS; v++) {
        unsigned pos = 6u * v;
        uint16_t off = (uint16_t)(WIN_NE_FAULT_CODE_OFFSET + pos);
        if (a->flat) {                          /* all of them faults but the yield */
            gate386(idt, v, v == WIN_NE_YIELD_VECTOR ? (uint16_t)WIN_NE_YIELD32_OFFSET : off,
                    a->pm_segment);
            if (v < WIN_NE_EXCEPTION_VECTORS) { /* o32 push vector; jmp near exception */
                code[pos] = 0x66;
                code[pos + 1u] = 0x6a;
                code[pos + 2u] = (uint8_t)v;
                code[pos + 3u] = 0xe9;          /* (its offset below) */
                continue;
            }
            code[pos] = 0xbb;
            put16(code + pos + 1u, (uint16_t)v);
            code[pos + 3u] = 0xe9;
            put16(code + pos + 4u, (uint16_t)(common - (pos + 6u)));
            continue;
        }
        if (v == 0x20u || v == 0x21u)
            continue;
        if (v == 3u) {                          /* INT 3, a breakpoint: no debugger, */
            gate(idt, v, off, a->pm_segment, 1);    /* nothing (as Windows without one: */
            code[pos] = 0xcf;                   /* Word for Windows 1.0 calls one) */
            continue;                           /* iret */
        }
        gate(idt, v, v == WIN_NE_YIELD_VECTOR ? (uint16_t)WIN_NE_YIELD_OFFSET : off,
             a->pm_segment, WIN_NE_BIOS_VECTOR(v));
        if (WIN_NE_BIOS_VECTOR(v)) {            /* push vector; jmp near bios (below) */
            code[pos] = 0x6a;
            code[pos + 1u] = (uint8_t)v;
            code[pos + 2u] = 0xe9;
            continue;
        }
        code[pos] = 0xbb; /* mov bx,vector */
        put16(code + pos + 1u, (uint16_t)v);
        code[pos + 3u] = 0xe9; /* jmp near common */
        put16(code + pos + 4u, (uint16_t)(common - (pos + 6u)));
    }
    emitter e = { 0 };
    b8(&e, 0x8c); b8(&e, 0xd6);              /* mov si,ss: the frame, */
    b8(&e, 0x89); b8(&e, 0xe7);              /* mov di,sp  for the report */
    b8(&e, 0xfa);                             /* cli */
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0);/* mov eax,cr0 */
    b8(&e, 0x24); b8(&e, 0xfe);               /* and al,~PE */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0);/* mov cr0,eax */
    b8(&e, 0xea);                            /* far jmp to RM */
    size_t rmref = e.n; b16(&e, 0); b16(&e, a->rm_segment);
    size_t rm = e.n;
    b8(&e, 0x8c); b8(&e, 0xc8);              /* mov ax,cs */
    b8(&e, 0x8e); b8(&e, 0xd8);              /* mov ds,ax */
    b8(&e, 0x8e); b8(&e, 0xd0);              /* mov ss,ax */
    b8(&e, 0xbc); b16(&e, 0x00ee);          /* sp for RM only */
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e); /* lidt saved */
    b16(&e, WIN_NE_BOOT_SAVED_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16); /* lgdt saved */
    b16(&e, WIN_NE_BOOT_SAVED_GDTR_OFFSET);
    b8(&e, 0xba); b16(&e, WINX86_BRIDGE_PORT);
    b8(&e, 0xb8); b16(&e, WINX86_BRIDGE_FAULT);
    b8(&e, 0xef);                          /* OUT, from RM */
    b8(&e, 0xeb); b8(&e, 0xfe);            /* no return */
    /* the BIOS interrupts (PM, ring 0): as INT 21h's, the vector above AX */
    size_t bios = e.n;
    if (!a->flat) {                            /* (a flat program has none) */
        b8(&e, 0x50);                          /* push ax */
        b8(&e, 0xb8); b16(&e, WIN_NE_SERVICE_BIOS);  /* mov ax,service */
        b8(&e, 0x9a); b16(&e, WIN_NE_BOOT_GATEWAY_OFFSET); /* call far gateway */
        b16(&e, a->pm_segment);
        b8(&e, 0x83); b8(&e, 0xc4); b8(&e, 0x04);  /* add sp,4 (AX, the vector) */
        b8(&e, 0xcf);                          /* iret */
    }
    /* a flat program's exceptions (ring 3): WIN_PE_SERVICE_EXCEPTION_ makes
     * them its own (its handlers', on its stack): the frame then IRETD's
     * to where the service put it, one dword up (the vector's place, or
     * the error code's: the service moves the frame) */
    size_t exc = e.n;
    if (a->flat) {
        b8(&e, 0x66); b8(&e, 0x50);           /* push eax */
        b8(&e, 0xb8); b16(&e, WIN_PE_SERVICE_EXCEPTION_); /* mov ax,service */
        b8(&e, 0x66); b8(&e, 0x9a);           /* o32 call far gateway */
        b32(&e, WIN_NE_BOOT_GATEWAY_OFFSET); b16(&e, a->pm_segment);
        b8(&e, 0x66); b8(&e, 0x58);           /* pop eax */
        b8(&e, 0x83); b8(&e, 0xc4); b8(&e, 0x04);  /* add sp,4 */
        b8(&e, 0x66); b8(&e, 0xcf);           /* iretd */
    }
    if (e.overflow || common + e.n > WIN_NE_FAULT_CODE_BYTES)
        return 0;
    for (unsigned v = 0; v < WIN_NE_IDT_VECTORS && !a->flat; v++)
        if (WIN_NE_BIOS_VECTOR(v))
            put16(code + 6u * v + 3u, (uint16_t)(common + bios - (6u * v + 5u)));
    for (unsigned v = 0; v < WIN_NE_EXCEPTION_VECTORS && a->flat; v++)
        if (v != WIN_NE_YIELD_VECTOR)
            put16(code + 6u * v + 4u, (uint16_t)(common + exc - (6u * v + 6u)));
    patch16(&e, rmref, (uint16_t)(WIN_NE_FAULT_CODE_OFFSET -
                                 WIN_NE_BOOT_OFFSET + common + rm));
    memcpy(code + common, e.bytes, e.n);
    if (!a->flat) {
        /* #NP (a segment not present: one loaded when used, or discarded):
         * WIN_NE_SERVICE_NP loads it, the faulting instruction runs again;
         * AX, DX kept, the error code (the selector) dropped. Its 16 bytes
         * in the stubs of the vectors whose gates go elsewhere: the yield
         * vector's, INT 20h's, INT 21h's (18 bytes) */
        emitter n = { 0 };
        b8(&n, 0x52);                          /* push dx */
        b8(&n, 0x50);                          /* push ax */
        b8(&n, 0xb8); b16(&n, WIN_NE_SERVICE_NP_);  /* mov ax,service */
        b8(&n, 0x9a); b16(&n, WIN_NE_BOOT_GATEWAY_OFFSET); /* call far gateway */
        b16(&n, a->pm_segment);
        b8(&n, 0x58);                          /* pop ax */
        b8(&n, 0x5a);                          /* pop dx */
        b8(&n, 0x83); b8(&n, 0xc4); b8(&n, 0x02);  /* add sp,2 (the error code) */
        b8(&n, 0xcf);                          /* iret */
        const unsigned at = 6u * WIN_NE_YIELD_VECTOR;
        _Static_assert(WIN_NE_YIELD_VECTOR + 1u == 0x20u, "the stubs after the yield vector's");
        if (n.overflow || n.n > 18u)
            return 0;
        memcpy(code + at, n.bytes, n.n);
        gate(idt, 11, (uint16_t)(WIN_NE_FAULT_CODE_OFFSET + at), a->pm_segment, 0);

        /* #GP has the same saved-register and IRET frame as #NP.
         * Jump into #NP's CALL FAR / register restore / error pop, but use
         * a distinct service so only CLI/STI can be recovered in WINN. */
        unsigned gp = common + (unsigned)e.n;
        if (gp + 8u > WIN_NE_FAULT_CODE_BYTES)
            return 0;
        code[gp] = 0x52;                     /* push dx */
        code[gp + 1u] = 0x50;                /* push ax */
        code[gp + 2u] = 0xb8;                /* mov ax, WIN_NE_SERVICE_GP */
        put16(code + gp + 3u, WIN_NE_SERVICE_GP);
        code[gp + 5u] = 0xe9;                /* jmp to NP's call far */
        put16(code + gp + 6u, (uint16_t)((int)(at + 5u) - (int)(gp + 8u)));
        gate(idt, 13, (uint16_t)(WIN_NE_FAULT_CODE_OFFSET + gp), a->pm_segment, 0);
    }
    return 1;
}

/* An interrupt as a service: the guest's AX kept above the gateway's
 * return address, AX and DX its results, IRET */
static void int21_like(emitter *e, uint16_t service, uint16_t pm_segment)
{
    b8(e, 0x50);                              /* push ax */
    b8(e, 0xb8); b16(e, service);             /* mov ax,service */
    b8(e, 0x9a); b16(e, WIN_NE_BOOT_GATEWAY_OFFSET); /* call far gateway */
    b16(e, pm_segment);
    b8(e, 0x83); b8(e, 0xc4); b8(e, 0x02);    /* add sp,2 (AX, DX: results) */
    b8(e, 0xcf);                              /* iret */
}

int win_ne_dos_make(uint8_t stub[WIN_NE_DOS_STUB_BYTES], const win_ne_boot_args *a)
{
    if (!stub || !a || !a->pm_segment || (a->pm_segment & 7u) || !a->rm_segment ||
        !a->tss || !a->ring0 || !a->exit_gate || !a->cbret_gate)
        return 0;
    memset(stub, 0xcc, WIN_NE_DOS_STUB_BYTES);
    emitter e = { 0 };
    if (a->flat) {
        /* the yield vector's (a 386 interrupt gate): EAX kept, the
         * gateway called as a 386 one is, IRETD */
        b8(&e, 0x66); b8(&e, 0x50);           /* push eax */
        b8(&e, 0xb8); b16(&e, WIN_NE_SERVICE_YIELD); /* mov ax,service */
        b8(&e, 0x66); b8(&e, 0x9a);           /* o32 call far gateway */
        b32(&e, WIN_NE_BOOT_GATEWAY_OFFSET); b16(&e, a->pm_segment);
        b8(&e, 0x66); b8(&e, 0x58);           /* pop eax */
        b8(&e, 0x66); b8(&e, 0xcf);           /* iretd */
    } else {
        b8(&e, 0xb8); b16(&e, 0x4c00);        /* INT 20h: mov ax,4C00h */
        if (e.n != WIN_NE_INT21_OFFSET - WIN_NE_INT20_OFFSET)
            return 0;
        int21_like(&e, WIN_NE_SERVICE_INT21, a->pm_segment);
        while (e.n < WIN_NE_YIELD_OFFSET - WIN_NE_INT20_OFFSET)
            b8(&e, 0xcc);
        if (e.n != WIN_NE_YIELD_OFFSET - WIN_NE_INT20_OFFSET)
            return 0;
        int21_like(&e, WIN_NE_SERVICE_YIELD, a->pm_segment);
    }

    /* the callback: from Real Mode (CS the trampoline's segment) to PM,
     * ring 0, and by a far return into the procedure in ring 3 */
    while (e.n < WIN_NE_CALLBACK_OFFSET - WIN_NE_INT20_OFFSET)
        b8(&e, 0xcc);
    b8(&e, 0xfa);                              /* cli */
    b8(&e, 0x8c); b8(&e, 0xc8);                /* mov ax,cs */
    b8(&e, 0x8e); b8(&e, 0xd8);                /* mov ds,ax */
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16);  /* lgdt [new_gdtr] */
    b16(&e, WIN_NE_BOOT_NEW_GDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e);  /* lidt [private_idtr] */
    b16(&e, WIN_NE_BOOT_NEW_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0);  /* mov eax,cr0 */
    b8(&e, 0x0c); b8(&e, 0x01);                /* or al,1 */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0);  /* mov cr0,eax */
    b8(&e, 0xea);                              /* jmp far pm */
    b16(&e, (uint16_t)(WIN_NE_INT20_OFFSET + e.n + 4u)); b16(&e, a->pm_segment);
    b8(&e, 0xb8); b16(&e, a->tss);             /* mov ax,tss */
    b8(&e, 0x0f); b8(&e, 0x00); b8(&e, 0xd8);  /* ltr ax */
    b8(&e, 0xb8); b16(&e, a->ring0);           /* mov ax,ring0 */
    b8(&e, 0x8e); b8(&e, 0xd0);                /* mov ss,ax */
    b8(&e, 0x2e); b8(&e, 0x8b); b8(&e, 0x26);  /* mov sp,cs:[cb_r0sp] */
    b16(&e, WIN_NE_CB_R0SP_OFFSET);
    if (a->flat) {                             /* push dword ss3, [esp], cs3, [eip] */
        b8(&e, 0x66); b8(&e, 0x68); b32(&e, a->ne_ss);
        b8(&e, 0x66); b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x36);
        b16(&e, WIN_NE_CB_ESP_OFFSET);
        b8(&e, 0x66); b8(&e, 0x68); b32(&e, a->ne_cs);
        b8(&e, 0x66); b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x36);
        b16(&e, WIN_NE_CB_PROC_OFFSET);
        b8(&e, 0xb8); b16(&e, a->ne_ss);       /* mov ax,ds3 */
        b8(&e, 0x8e); b8(&e, 0xd8);            /* mov ds,ax */
        b8(&e, 0x8e); b8(&e, 0xc0);            /* mov es,ax */
        b8(&e, 0xb8); b16(&e, a->fs);          /* mov ax,fs3 */
        b8(&e, 0x8e); b8(&e, 0xe0);            /* mov fs,ax */
        b8(&e, 0x66); b8(&e, 0xcb);            /* o32 retf: ring 3 */
        goto cbret;
    }
    b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x36);  /* push word cs:[cb_ss] */
    b16(&e, WIN_NE_CB_SS_OFFSET);
    b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x36);  /* push word cs:[cb_sp] */
    b16(&e, WIN_NE_CB_SP_OFFSET);
    b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x36);  /* push word cs:[cb_proc+2] */
    b16(&e, WIN_NE_CB_PROC_OFFSET + 2u);
    b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x36);  /* push word cs:[cb_proc] */
    b16(&e, WIN_NE_CB_PROC_OFFSET);
    b8(&e, 0x2e); b8(&e, 0xa1);                /* mov ax,cs:[cb_ds] */
    b16(&e, WIN_NE_CB_DS_OFFSET);
    b8(&e, 0x8e); b8(&e, 0xd8);                /* mov ds,ax (AX too: the */
    b8(&e, 0x8e); b8(&e, 0xc0);                /* mov es,ax  prologue's DS) */
    b8(&e, 0x2e); b8(&e, 0x8b); b8(&e, 0x3e);  /* mov di,cs:[cb_di] */
    b16(&e, WIN_NE_CB_DI_OFFSET);
    b8(&e, 0x2e); b8(&e, 0x8b); b8(&e, 0x0e);  /* mov cx,cs:[cb_cx] */
    b16(&e, WIN_NE_CB_CX_OFFSET);
    b8(&e, 0x31); b8(&e, 0xf6);                /* xor si,si (a DLL's ES:SI) */
    b8(&e, 0xcb);                              /* retf: ring 3 */

    /* the procedure returned to the callback-return stub, which called the
     * gate to here: ring 0, its result in DX:AX (a flat one's in EAX) */
cbret:
    if (e.n > WIN_NE_CBRET_OFFSET - WIN_NE_INT20_OFFSET)
        return 0;
    while (e.n < WIN_NE_CBRET_OFFSET - WIN_NE_INT20_OFFSET)
        b8(&e, 0xcc);
    if (a->flat) {
        b8(&e, 0x66); b8(&e, 0x89); b8(&e, 0xc3);  /* mov ebx,eax */
    } else {
        b8(&e, 0x89); b8(&e, 0xc3);            /* mov bx,ax */
        b8(&e, 0x89); b8(&e, 0xd1);            /* mov cx,dx */
    }
    if (a->direct) {
        b8(&e, 0xb8); b16(&e, WINX86_BRIDGE_RETURN); /* mov ax,return */
        b8(&e, 0xe7); b8(&e, WINX86_DIRECT_PORT);  /* out port,ax */
        b8(&e, 0xeb); b8(&e, 0xfe);            /* no return */
        goto stubs;
    }
    b8(&e, 0xfa);                              /* cli */
    b8(&e, 0x0f); b8(&e, 0x20); b8(&e, 0xc0);  /* mov eax,cr0 */
    b8(&e, 0x24); b8(&e, 0xfe);                /* and al,~PE */
    b8(&e, 0x0f); b8(&e, 0x22); b8(&e, 0xc0);  /* mov cr0,eax */
    b8(&e, 0xea);                              /* jmp far rm */
    b16(&e, (uint16_t)(WIN_NE_INT20_OFFSET + e.n + 4u - WIN_NE_BOOT_OFFSET));
    b16(&e, a->rm_segment);
    b8(&e, 0x8c); b8(&e, 0xc8);                /* mov ax,cs */
    b8(&e, 0x8e); b8(&e, 0xd8);                /* mov ds,ax */
    b8(&e, 0x8e); b8(&e, 0xd0);                /* mov ss,ax */
    b8(&e, 0xbc); b16(&e, 0x00ee);             /* no pushes in RM */
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x1e);  /* lidt [saved_idtr] */
    b16(&e, WIN_NE_BOOT_SAVED_IDTR_OFFSET);
    b8(&e, 0x0f); b8(&e, 0x01); b8(&e, 0x16);  /* lgdt [saved_gdtr] */
    b16(&e, WIN_NE_BOOT_SAVED_GDTR_OFFSET);
    b8(&e, 0xba); b16(&e, WINX86_BRIDGE_PORT); /* mov dx,port */
    b8(&e, 0xb8); b16(&e, WINX86_BRIDGE_RETURN); /* mov ax,return */
    b8(&e, 0xef);                              /* out dx,ax */
    b8(&e, 0xeb); b8(&e, 0xfe);                /* no return */

stubs:
    /* ring 3 stubs: the entry's and the procedures' return address */
    if (e.n > WIN_NE_EXIT_STUB_OFFSET - WIN_NE_INT20_OFFSET)
        return 0;
    while (e.n < WIN_NE_EXIT_STUB_OFFSET - WIN_NE_INT20_OFFSET)
        b8(&e, 0xcc);
    b8(&e, 0x9a); b16(&e, 0); if (a->flat) b16(&e, 0);  /* call far exit gate */
    b16(&e, a->exit_gate);
    while (e.n < WIN_NE_CBRET_STUB_OFFSET - WIN_NE_INT20_OFFSET)
        b8(&e, 0xcc);
    b8(&e, 0x9a); b16(&e, 0); if (a->flat) b16(&e, 0);  /* call far return gate */
    b16(&e, a->cbret_gate);
    if (e.overflow || e.n > WIN_NE_CB_PROC_OFFSET - WIN_NE_INT20_OFFSET)
        return 0;
    memcpy(stub, e.bytes, e.n);
    return 1;
}

int win_ne_selfload_make(uint8_t stub[WIN_NE_DOS_STUB_BYTES], uint16_t api_gate)
{
    if (!stub || !api_gate)
        return 0;
    emitter e = { 0 };
    const uint16_t entry = (uint16_t)WIN_NE_SELFLOAD_ENTRY_OFFSET;
    b8(&e, 0xb8); b16(&e, WIN_NE_SERVICE_SELFLOAD);     /* mov ax,service */
    b8(&e, 0x9a); b16(&e, 0); b16(&e, api_gate);        /* call far api gate */
    b8(&e, 0x2e); b8(&e, 0x8e); b8(&e, 0x16);           /* mov ss,cs:[entry+4] */
    b16(&e, (uint16_t)(entry + 4u));
    b8(&e, 0x2e); b8(&e, 0x8b); b8(&e, 0x26);           /* mov sp,cs:[entry+6] */
    b16(&e, (uint16_t)(entry + 6u));
    b8(&e, 0x8c); b8(&e, 0xd0);                         /* mov ax,ss */
    b8(&e, 0x8e); b8(&e, 0xd8);                         /* mov ds,ax */
    b8(&e, 0x8e); b8(&e, 0xc0);                         /* mov es,ax */
    b8(&e, 0x31); b8(&e, 0xc0);                         /* xor ax,ax */
    b8(&e, 0x2e); b8(&e, 0xff); b8(&e, 0x2e);           /* jmp far cs:[entry] */
    b16(&e, entry);
    if (e.overflow || e.n > WIN_NE_SELFLOAD_ENTRY_OFFSET - WIN_NE_SELFLOAD_OFFSET)
        return 0;
    memcpy(stub + (WIN_NE_SELFLOAD_OFFSET - WIN_NE_DOS_STUB_OFFSET), e.bytes, e.n);
    memset(stub + (WIN_NE_SELFLOAD_ENTRY_OFFSET - WIN_NE_DOS_STUB_OFFSET), 0, 8);
    return 1;
}
