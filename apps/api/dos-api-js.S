/* The functions of QuickJS for native programs: each jumps through the table
 * of the firmware, dos_js.h. Arguments in r0-r3 and on the stack are
 * untouched. Thumb-1 only, so the target goes through r12. */
    .syntax unified
    .thumb

    .section .bss.dos_js_function,"aw",%nobits
    .balign 4
    .global dos_js_function
dos_js_function:
    .space 4

    .set slot, 0

    .macro js_stub name
    .section .text.\name,"ax",%progbits
    .global \name
    .type \name, %function
    .thumb_func
\name:
    push {r0, r1}
    ldr  r0, =dos_js_function
    ldr  r0, [r0]
    ldr  r1, =slot * 4
    ldr  r0, [r0, r1]
    mov  r12, r0
    pop  {r0, r1}
    bx   r12
    .ltorg
    .size \name, .-\name
    .set slot, slot + 1
    .endm

#define JS_FN(name) js_stub name
#include "dos_js_list.h"
