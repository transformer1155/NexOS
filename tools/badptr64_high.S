; =====================================================================
;  badptr64_high.S - HIGH unmapped deref (0xC0000000) from ring 3.
;  See badptr64_null.S for the flow; driver asserts _HIGH markers.
; =====================================================================
BITS 64
section .text
global _start

%define SYS_WRITE 4

_start:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_about
    mov rdx, MSG_LEN_about
    int 0x80

    mov rax, [0xC0000000]       ; <- high unmapped deref: #PF kills us
    ; never reached:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_after
    mov rdx, MSG_LEN_after
    int 0x80
    jmp $

section .data
msg_about: db "BAD64_ABOUT_HIGH", 10
MSG_LEN_about equ $ - msg_about
msg_after: db "BAD64_AFTER_HIGH", 10
MSG_LEN_after equ $ - msg_after
