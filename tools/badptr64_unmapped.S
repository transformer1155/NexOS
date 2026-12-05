; =====================================================================
;  badptr64_unmapped.S - syscall pointer that is INSIDE the user window
;  but NOT MAPPED (64-bit ring-3 kernel).
;
;  Why this exists: the first cut of sys64_dispatch validated pointers with
;  a plain range compare (USER_BASE64 <= p < USER_LIMIT64).  The window is
;  2 MiB but probe64 only maps the blob's own pages plus one stack page,
;  so a range check accepts addresses that have no page behind them.  The
;  kernel then dereferences the pointer itself and takes a SUPERVISOR #PF
;  -- which is not the ring-3 unwind path -- and the machine parks.
;
;  Expected behaviour after the fix:
;    BAD64_ABOUT_UNMAPPED           deref attempt reached
;    BAD64_UNMAPPED_REFUSED         syscall returned -EFAULT
;    exit code 0
;  Failure modes the driver must catch:
;    BAD64_UNMAPPED_ACCEPTED        write() returned something else
;    a missing [probe64] returned   the kernel died on a bad syscall arg
; =====================================================================
BITS 64
section .text
global _start

%define SYS_EXIT  1
%define SYS_WRITE 4

%define UNMAPPED  0x8000100000      ; middle of the 2 MiB window, no page

_start:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_about
    mov rdx, MSG_LEN_about
    int 0x80

    ; ---- write() with an in-window but unmapped buffer ----------------
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, UNMAPPED
    mov rdx, 8
    int 0x80                    ; must return -1, must NOT fault in ring 0

    cmp rax, -1
    jne .accepted

    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_refused
    mov rdx, MSG_LEN_refused
    int 0x80

    mov rax, SYS_EXIT
    xor rdi, rdi                ; exit 0
    int 0x80
    jmp $

.accepted:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_accepted
    mov rdx, MSG_LEN_accepted
    int 0x80
    mov rax, SYS_EXIT
    mov rdi, 1                  ; exit 1
    int 0x80
    jmp $

section .data
msg_about:    db "BAD64_ABOUT_UNMAPPED", 10
MSG_LEN_about equ $ - msg_about
msg_refused:  db "BAD64_UNMAPPED_REFUSED", 10
MSG_LEN_refused equ $ - msg_refused
msg_accepted: db "BAD64_UNMAPPED_ACCEPTED", 10
MSG_LEN_accepted equ $ - msg_accepted
