/* prelude.js in the program, with a 0 after it */
#ifdef __arm__
    .section .rodata.prelude,"a",%progbits
#else
    .section .rodata.prelude,"a",@progbits
    .section .note.GNU-stack,"",@progbits
    .section .rodata.prelude,"a",@progbits
#endif
    .global prelude, prelude_end
prelude:
    .incbin "prelude.js"
prelude_end:
    .byte 0
