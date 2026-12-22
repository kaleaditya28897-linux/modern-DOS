; PITTEST.COM - the 8254 timer as a DOS program uses it (tests): its
; counter must count, and at a reload value of 11932 the timer interrupt
; must come 100 times a second (by the clock chip's seconds).
; Prints "PITTEST: counter moves" and "PITTEST: nnn interrupts in a second".
        org     100h

start:  call    readpit
        mov     bx, ax
        xor     cx, cx
.look:  call    readpit
        cmp     ax, bx
        jne     .moves
        loop    .look
        mov     dx, m_still
        mov     ah, 9
        int     21h
        mov     ax, 4c01h
        int     21h
.moves: mov     dx, m_moves
        mov     ah, 9
        int     21h

        mov     ax, 3508h
        int     21h
        mov     [old], bx
        mov     [old + 2], es
        mov     dx, isr
        mov     ax, 2508h
        int     21h
        cli
        mov     al, 36h                 ; channel 0, both bytes, mode 3
        out     43h, al
        mov     al, 9ch                 ; 11932: 100 Hz
        out     40h, al
        mov     al, 2eh
        out     40h, al
        sti

        call    second
        mov     bl, al
.edge:  call    second                  ; a second begins
        cmp     al, bl
        je      .edge
        mov     bl, al
        mov     word [count], 0
.run:   call    second
        cmp     al, bl
        je      .run
        mov     ax, [count]
        push    ax

        cli
        mov     al, 36h
        out     43h, al
        xor     al, al                  ; 65536: 18.2 Hz again
        out     40h, al
        out     40h, al
        sti
        push    ds
        lds     dx, [old]
        mov     ax, 2508h
        int     21h
        pop     ds

        pop     ax
        mov     di, digits + 5
        mov     bx, 10
.dec:   xor     dx, dx
        div     bx
        add     dl, '0'
        dec     di
        mov     [di], dl
        or      ax, ax
        jnz     .dec
        mov     dx, m_count
        mov     ah, 9
        int     21h
        mov     dx, di
        mov     ah, 9
        int     21h
        mov     ax, 4c00h
        int     21h

; AX = the counter, latched
readpit:
        xor     al, al
        out     43h, al
        in      al, 40h
        mov     ah, al
        in      al, 40h
        xchg    al, ah
        ret

; AL = the clock chip's seconds
second: mov     ah, 2
        int     1ah
        mov     al, dh
        ret

; the timer interrupt: counts; the BIOS gets its 18.2 a second of them
isr:    push    ax
        inc     word [cs:count]
        add     word [cs:acc], 11932
        jc      .bios
        mov     al, 20h
        out     20h, al
        pop     ax
        iret
.bios:  pop     ax
        jmp     far [cs:old]

old     dd      0
count   dw      0
acc     dw      0
m_still db      'PITTEST: the counter stands', 13, 10, '$'
m_moves db      'PITTEST: counter moves', 13, 10, '$'
m_count db      'PITTEST: interrupts in a second: $'
digits  db      '00000', 13, 10, '$'
