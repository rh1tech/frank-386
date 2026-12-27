/* AN505, secure: code, data, and the vectors where pm32_mpu.c wants them (test.h) */
SECTIONS
{
    . = 0x10000000;
    .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) }
    . = 0x38000000;
    .bss (NOLOAD) : { _sbss = .; *(.scratch_y*) *(.data*) *(.bss*) *(COMMON) _ebss = .; }
    .vectors_ram 0x30000000 (NOLOAD) : { *(.vectors_ram) }
}
