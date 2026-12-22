; PITTEST.COM - the 8254 timer as a DOS program uses it (tests): its
; counter must count, and at a reload value of 11932 the timer interrupt
; must come 100 times a second (by the clock chip's seconds).
; Then a wait of 3.5 seconds (INT 15h AH=86h) from the start of a second
; must end in the fourth (a session's own tick count is no measure: ticks
; it is owed come later).
; Prints "PITTEST: counter moves", "PITTEST: interrupts in a second: nnn"
; and "PITTEST: seconds begun in a 3.5 second wait: n".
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

        call    second
        mov     bl, al
.edge2: call    second                  ; a second begins
        cmp     al, bl
        je      .edge2
        call    bin
        push    ax
        mov     cx, 35h                 ; 3500000 microseconds: ends between two seconds
        mov     dx, 67e0h
        mov     ah, 86h
        int     15h
        call    second
        call    bin
        pop     bx
        sub     al, bl
        jnc     .same
        add     al, 60                  ; into the next minute
.same:  add     al, '0'
        mov     [m_secs], al
        mov     dx, m_wait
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

; AL from BCD
bin:    mov     ah, al
        and     al, 0fh
        shr     ah, 4
        aad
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
m_wait  db      'PITTEST: seconds begun in a 3.5 second wait: '
m_secs  db      '0', 13, 10, '$'
digits  db      '00000', 13, 10, '$'
