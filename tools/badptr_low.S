; =====================================================================
;  badptr_low.S - ring-3 deref of a LOW unmapped address (0x1000)
;  Marker BEFORE the deref proves we reached it; the #PF kills the
;  process and the kernel must survive (see badptr.S for the full doc).
; =====================================================================
BITS 32
section .text
global _start

%define SYS_WRITE 4

_start:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_about
    mov edx, 14
    int 0x80

    mov eax, [0x1000]       ; <- low unmapped deref: #PF kills the proc
    ; never reached:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_after
    mov edx, 14
    int 0x80
    jmp $

section .data
msg_about: db "BADPTR_ABOUT_LOW", 10
msg_after: db "BADPTR_AFTER_LOW", 10