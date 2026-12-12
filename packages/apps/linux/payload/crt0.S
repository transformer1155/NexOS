BITS 64
section .text
global _start
extern linux_main

_start:
    call linux_main
    mov rdi, rax
    mov rax, 1              ; SYS_EXIT (core number, user64.cpp authority)
    int 0x80
    jmp $                   ; never reached
