; =====================================================================
;  badptr64_unmapped.S - syscall pointer WITHOUT a backing page (64-bit
;  ring-3 kernel).
;
;  History: this blob originally targeted an in-window-but-unmapped VA,
;  exercising the page-table walk (user_range_mapped).  Since the P2
;  probe64 rework the WHOLE 2 MiB user window is mapped (blob + zeroed
;  .bss/heap + stack -- monitor's 470 KiB .bss needs it), so an in-window
;  unmapped address no longer exists.  The contract is now: anything past
;  USER_LIMIT64 (0x8000200000) is range-refused with -EFAULT by the same
;  syscall gate, and the kernel never dereferences it.  The walk stays as
;  defence in depth.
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

%define UNMAPPED  0x8000201000      ; one page PAST the user window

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
