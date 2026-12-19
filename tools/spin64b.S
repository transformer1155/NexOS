; =====================================================================
;  spin64b.S - Preemptive scheduler spin test blob (64-bit ring-3)
;  Twin of spin64a.S: prints the SPIN_B_TICK marker, does ~500K
;  empty iterations, yields, prints again -- at least 50 cycles, never exits.
;  Linked at the user-window base 0x8000000000; run via probe64 /
;  spawn64.  Output goes to COM1 through the int 0x80 SYS_WRITE gate.
;
;  Syscall ABI (kernel64.cpp sys64_dispatch):
;      rax = syscall nr, rdi/rsi/rdx = args, result in rax
; =====================================================================
BITS 64
section .text
global _start

%define SYS_WRITE 4
%define SYS_YIELD 21

_start:
    lea rsi, [rel msg_tick]
    mov rdx, MSG_LEN
    mov rdi, 1                     ; fd 1 = COM1

.tick:
    ; ---- one marker per cycle ----
    push rsi
    push rdx
    push rdi
    mov rax, SYS_WRITE
    int 0x80
    pop rdi
    pop rdx
    pop rsi

    ; ---- ~500K empty iterations, then explicit yield ----
    mov rcx, 500000
.spin:
    dec rcx
    jnz .spin

    ; ---- yield to scheduler ----
    push rax
    mov rax, SYS_YIELD
    int 0x80
    pop rax

    jmp .tick

section .data
msg_tick:   db "SPIN_B_TICK", 10
MSG_LEN     equ $ - msg_tick