BITS 64
section .text
global _start
extern calc_main

_start:
    call calc_main
    mov rdi, rax
    mov rax, 1              ; SYS_EXIT (scheduled mode: this YIELDs)
    int 0x80
    jmp $                   ; never reached
