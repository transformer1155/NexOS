; =====================================================================
;  usr64/crt0.S - process entry stub for 64-bit ring-3 C programs
; ---------------------------------------------------------------------
;  probe64 (.attic64/user64.cpp) executes the FLAT blob at USER_BASE64
;  = 0x8000000000, i.e. the FIRST BYTE of the file is the first
;  instruction executed, with RSP = USER_STACK_TOP = 0x8000200000
;  (16-byte aligned, no return address -- like a fresh exec).
;
;  This file MUST be linked FIRST so _start lands at .text offset 0
;  (see the hello64 rule in the Makefile).  First byte of this file is
;  0x31 ("xor ebp,ebp"), which the build rule asserts.
; =====================================================================
BITS 64
section .text
global _start
extern main

_start:
    ; Mark the outermost frame (backtrace terminator), like the ABI's
    ; __libc_start_main would.
    xor ebp, ebp
    ; probe64 enters 16-byte aligned; `and` is a no-op then, but keeps
    ; the ABI promise (RSP % 16 == 0 right before `call main`, so main
    ; sees RSP % 16 == 8 at entry) even if the loader ever changes.
    and rsp, -16
    call main
    ; main returned: exit with its return value.
    mov rdi, rax
    mov rax, 1                  ; SYS_EXIT (core number, user64.cpp authority)
    int 0x80
    ; SYS_EXIT never returns (it longjmps into the shell).  Park here so
    ; a future kernel change cannot fall through into whatever follows.
    jmp $
