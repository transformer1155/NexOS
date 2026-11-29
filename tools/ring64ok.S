; =====================================================================
;  ring64ok.S - positive control for the 64-bit ring-3 subsystem.
;  Enters ring 3 via cmd_probe64, does VALID syscalls (write + getpid),
;  and exits cleanly through SYS_EXIT.  Every step prints a marker the
;  test driver asserts on; exit code 7 is checked by the driver.
;  Syscall ABI: rax=nr, rdi/rsi/rdx = args, result in rax.
; =====================================================================
BITS 64
section .text
global _start

%define SYS_EXIT   1
%define SYS_WRITE  4
%define SYS_GETPID 20

_start:
    ; ---- valid serial write ----
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_ok
    mov rdx, MSG_LEN_ok
    int 0x80

    ; ---- getpid must return the kernel's marker value (4242) ----
    mov rax, SYS_GETPID
    int 0x80
    mov rbx, rax
    mov rax, rbx
    mov r15, rax
    cmp r15, 4242
    jne .badpid
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_pid
    mov rdx, MSG_LEN_pid
    int 0x80
    jmp .exit
.badpid:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_badpid
    mov rdx, MSG_LEN_badpid
    int 0x80
.exit:
    ; ---- clean exit: unwinds into the shell, no fault involved ----
    mov rax, SYS_EXIT
    mov rdi, 7
    int 0x80
    jmp $                       ; never reached

section .data
msg_ok:     db "RING3_OK_64", 10
MSG_LEN_ok  equ $ - msg_ok
msg_pid:    db "PID_OK_64", 10
MSG_LEN_pid equ $ - msg_pid
msg_badpid: db "PID_BAD_64", 10
MSG_LEN_badpid equ $ - msg_badpid
