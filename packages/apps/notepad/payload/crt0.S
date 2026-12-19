BITS 64
section .text
global _start
extern notepad_main

_start:
    call notepad_main
    mov rdi, rax
    mov rax, 1              ; SYS_EXIT (scheduled mode: this YIELDs)
    int 0x80
    jmp $                   ; never reached
