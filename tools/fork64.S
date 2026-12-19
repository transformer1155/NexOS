; =====================================================================
;  fork64.S - fork/wait/exec test for 64-bit ring-3
;  Prints:
;    PARENT_BEFORE
;    CHILD_OK (child branch)
;    WAIT_OK_9 (parent wait returns exit code 9)
;  Exits: child exits 9, parent exits 0
;  Syscall ABI: rax=nr, rdi/rsi/rdx=args, result in rax
; =====================================================================
BITS 64
section .text
global _start

%define SYS_EXIT   1
%define SYS_WRITE  4
%define SYS_FORK   50
%define SYS_WAIT   51
%define SYS_EXEC   52

_start:
    ; ---- PARENT_BEFORE ----
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_parent_before
    mov rdx, MSG_LEN_parent_before
    int 0x80

    ; ---- fork() ----
    mov rax, SYS_FORK
    int 0x80
    ; rax = child slot (parent) or 0 (child)

    cmp rax, 0
    je .child_branch

    ; ---- PARENT BRANCH ----
    ; rax = child slot number
    mov rbx, rax          ; save child slot

    ; wait for child
    mov rax, SYS_WAIT
    mov rdi, rbx
    int 0x80
    ; rax = (state<<32) | exit_code
    ; low 32 bits = exit code
    mov rdx, rax
    and edx, 0xFFFFFFFF   ; low 32 bits = exit code
    cmp edx, 9
    jne .wait_failed

    ; ---- WAIT_OK_9 ----
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_wait_ok
    mov rdx, MSG_LEN_wait_ok
    int 0x80

    ; parent exit 0
    mov rax, SYS_EXIT
    mov rdi, 0
    int 0x80
    jmp $

.wait_failed:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_wait_fail
    mov rdx, MSG_LEN_wait_fail
    int 0x80
    mov rax, SYS_EXIT
    mov rdi, 1
    int 0x80
    jmp $

.child_branch:
    ; ---- CHILD: print CHILD_OK and exit 9 ----
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_child_ok
    mov rdx, MSG_LEN_child_ok
    int 0x80

    mov rax, SYS_EXIT
    mov rdi, 9
    int 0x80
    jmp $

section .data
msg_parent_before:  db "PARENT_BEFORE", 10
MSG_LEN_parent_before equ $ - msg_parent_before
msg_child_ok:       db "CHILD_OK", 10
MSG_LEN_child_ok    equ $ - msg_child_ok
msg_wait_ok:        db "WAIT_OK_9", 10
MSG_LEN_wait_ok     equ $ - msg_wait_ok
msg_wait_fail:      db "WAIT_FAIL", 10
MSG_LEN_wait_fail   equ $ - msg_wait_fail