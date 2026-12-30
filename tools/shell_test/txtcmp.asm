; TXTCMP FILE1 FILE2: are two short text files (up to 8 KB) the same?
; "the same" and errorlevel 0, or the number of the first line that differs
; and errorlevel 1. nasm -f bin -o TXTCMP.COM txtcmp.asm
        org     100h
size    equ     8192
        mov     sp, stack_end
        cld
        mov     si, 81h
        mov     di, buf1
        call    load
        push    cx
        mov     di, buf2
        call    load
        pop     bx
        mov     si, buf1
        mov     di, buf2
        mov     word [si+bx], 0         ; a 0 at the end of each
        mov     bx, cx
        mov     word [di+bx], 0
        mov     cx, 1                   ; the line
.next:  lodsb
        cmp     al, [di]
        jne     .differ
        inc     di
        or      al, al
        jz      .same
        cmp     al, 10
        jne     .next
        inc     cx
        jmp     .next
.same:  mov     dx, same
        mov     cx, same_len
        mov     al, 0
        jmp     finish
.differ:
        mov     ax, cx                  ; the number into the text
        mov     bx, 10
        mov     di, number_end
.digit: xor     dx, dx
        div     bx
        add     dl, '0'
        dec     di
        mov     [di], dl
        or      ax, ax
        jnz     .digit
        mov     si, di                  ; and to its beginning
        mov     cx, number_end + 2
        sub     cx, si
        mov     di, number
        rep     movsb
        mov     dx, differ
        mov     cx, di
        sub     cx, dx
        mov     al, 1
finish: push    ax
        mov     bx, 1
        mov     ah, 40h
        int     21h
        pop     ax
        mov     ah, 4Ch
        int     21h

; the next name at SI, the file to DI, CX: its length
load:   lodsb
        cmp     al, ' '
        je      load
        cmp     al, 9
        je      load
        lea     dx, [si-1]
.name:  cmp     al, 13
        je      .end
        cmp     al, ' '
        je      .end
        cmp     al, 9
        je      .end
        lodsb
        jmp     .name
.end:   dec     si
        mov     byte [si], 0
        cmp     al, 13
        je      .last
        inc     si
        jmp     .open
.last:  mov     byte [si+1], 13
        inc     si
.open:  mov     ax, 3D00h
        int     21h
        jc      .fail
        mov     bx, ax
        mov     dx, di
        mov     cx, size
        mov     ah, 3Fh
        int     21h
        jc      .fail
        push    ax
        mov     ah, 3Eh
        int     21h
        pop     cx
        ret
.fail:  mov     dx, nofile
        mov     cx, nofile_len
        mov     al, 2
        jmp     finish

same    db      'the same', 13, 10
same_len equ    $ - same
nofile  db      'cannot read a file', 13, 10
nofile_len equ  $ - nofile
differ  db      'different in line '
number  db      '     '
number_end db   13, 10
        section .bss
buf1    resb    size + 2
buf2    resb    size + 2
        resb    512
stack_end:
