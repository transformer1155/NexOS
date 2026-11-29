; =====================================================================
;  badptr64_null.S - NULL deref (0x0) from ring 3 (64-bit kernel).
;  1. valid write          -> BAD64_START
;  2. bad syscall pointer  -> must be REFUSED (-EFAULT), not fault
;  3. marker then NULL deref -> #PF -> killed -> kernel survives
;  Driver asserts: BAD64_ABOUT_NULL present, no BAD64_AFTER_NULL,
;  "*** USER-MODE FAULT" present, "[probe64] returned" present.
; =====================================================================
BITS 64
section .text
global _start

%define SYS_WRITE 4

_start:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_start
    mov rdx, MSG_LEN_start
    int 0x80

    ; bad pointer into the syscall: outside the user window -> -EFAULT
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, 0xDEAD0000
    mov rdx, 4
    int 0x80                    ; rax = -1, no fault

    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_about
    mov rdx, MSG_LEN_about
    int 0x80

    mov rax, [0]                ; <- NULL deref: #PF kills the process
    ; never reached:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_after
    mov rdx, MSG_LEN_after
    int 0x80
    jmp $

section .data
msg_start:  db "BAD64_START", 10
MSG_LEN_start equ $ - msg_start
msg_about:  db "BAD64_ABOUT_NULL", 10
MSG_LEN_about equ $ - msg_about
msg_after:  db "BAD64_AFTER_NULL", 10
MSG_LEN_after equ $ - msg_after
