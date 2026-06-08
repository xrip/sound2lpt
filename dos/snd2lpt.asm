org 100h
        mov     ah,09h          ; DOS print-$; AH stays 9 until trashed
        mov     dx,title
        int     21h             ; banner, always

        cmp     byte [80h],2
        jb      help            ; no argument

        mov     bl,[82h]        ; raw mode char (sent to the port verbatim)
        and     bl,0DFh         ; fold to upper case for match and send
        mov     si,modes
        mov     cx,4
scan:
        cmp     bl,[si]
        je      found
        add     si,3
        loop    scan            ; ran through all 4 -> unknown mode

help:
        mov     dx,usg
        int     21h             ; AH still 9
        mov     si,modes
        mov     cx,4
hline:
        inc     si              ; skip the key char
        lodsw                   ; AX = description pointer
        xchg    dx,ax
        mov     ah,09h          ; xchg trashed AH
        int     21h
        loop    hline
        ret

found:
        mov     dx,[si+1]
        int     21h             ; echo selected mode (AH still 9)

        mov     dx,37Ah
        mov     al,0Bh
        out     dx,al           ; all control pins low
        mov     dl,78h          ; DX = 378h
        xor     al,al
        out     dx,al           ; data 0 -> bus 0x000 (preamble)
        mov     ax,0ADDEh
        out     dx,al           ; DE
        mov     al,ah
        out     dx,al           ; AD
        mov     ax,0EFBEh
        out     dx,al           ; BE
        mov     al,ah
        out     dx,al           ; EF
        mov     al,bl
        out     dx,al           ; mode byte -> firmware switches here
        ret

modes:
        db 'C'
        dw cvx
        db 'G'
        dw cms
        db 'T'
        dw tnd
        db 'O'
        dw opl

title db 'SOUND2LPT (c) 2026 xrip',13,10,13,10,'$'
usg   db 'Usage: SOUND2LPT [mode]',13,10,'$'
cvx   db '  C',9,'= Covox / DSS / Stereo-on-1 (auto detect)',13,10,'$'
cms   db '  G',9,'= GameBlaster / CMS',13,10,'$'
tnd   db '  T',9,'= Tandy',13,10,'$'
opl   db '  O',9,'= OPL2',13,10,'$'
