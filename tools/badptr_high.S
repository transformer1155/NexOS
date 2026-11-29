; =====================================================================
;  badptr_high.S - ring-3 deref of a HIGH unmapped address (0xC0000000)
;  See badptr.S for the full doc.
; =====================================================================
BITS 32
section .text
global _start

%define SYS_WRITE 4

_start:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_about
    mov edx, 15
    int 0x80

    mov eax, [0xC0000000]   ; <- high unmapped deref: #PF kills the proc
    ; never reached:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_after
    mov edx, 15
    int 0x80
    jmp $

section .data
msg_about: db "BADPTR_ABOUT_HIGH", 10
msg_after: db "BADPTR_AFTER_HIGH", 10