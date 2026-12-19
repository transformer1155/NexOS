BITS 64
section .text
global _start
extern settings_main

_start:
    call settings_main
    mov rdi, rax
    mov rax, 1              ; SYS_EXIT (core number, user64.cpp authority)
    int 0x80
    jmp $                   ; never reached
