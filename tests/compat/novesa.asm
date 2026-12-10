; NOVESA - a card without a VESA BIOS (tests/compat/game.sh): stays in
; memory and answers INT 10h AH=4Fh with "no such function", so that a
; program stays with the VGA's own modes.
        cpu     8086
        org     100h

start:  jmp     install

old:    dd      0

handler:
        cmp     ah, 4fh
        jne     .chain
        mov     ax, 0100h               ; AL is not 4Fh: not there
        iret
.chain: jmp     far [cs:old]

install:
        mov     ax, 3510h
        int     21h
        mov     [old], bx
        mov     [old + 2], es
        mov     dx, handler
        mov     ax, 2510h
        int     21h
        mov     dx, install
        int     27h
