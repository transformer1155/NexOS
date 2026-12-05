; =====================================================================
;  crt0.S - entry stub for ring-3 C payloads (packages/*/payload/)
; ---------------------------------------------------------------------
;  Linked FIRST so _start lands at file offset 0 (probe64 executes the
;  blob at USER_BASE64 = the first byte).  Calls the payload's main and
;  exits with its return value through the Stage 22 gate.
; =====================================================================
BITS 64
section .text
global _start
extern hello_main

_start:
    call hello_main
    mov rdi, rax
    mov rax, 1              ; SYS_EXIT (core number, user64.cpp authority)
    int 0x80
    jmp $                   ; never reached
