BITS 64
section .text
global _start
extern desktop_main

_start:
    call desktop_main
    mov rdi, rax
    mov rax, 1              ; SYS_EXIT (core number, user64.cpp authority)
    int 0x80
    jmp $                   ; never reached
