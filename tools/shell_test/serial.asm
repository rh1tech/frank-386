; SERIAL.COM: is there a serial number of the current disk (INT 21h, AH=69h)?
; nasm -f bin -o SHTEST/SERIAL.COM serial.asm
        org 100h
        mov ax, 6900h
        xor bx, bx
        mov dx, buffer
        int 21h
        mov dx, failed
        jc say
        mov dx, zero
        mov ax, [buffer + 2]
        or ax, [buffer + 4]
        jz say
        mov dx, good
say:    mov ah, 9
        int 21h
        ret
failed  db 'INT 21h, AH=69h: an error', 13, 10, '$'
zero    db 'the serial number of the disk is 0', 13, 10, '$'
good    db 'the serial number of the disk is not 0', 13, 10, '$'
buffer  times 32 db 0
