; =====================================================================
;  badptr.S  -  ring-3 bad-pointer fault survival test payload
; ---------------------------------------------------------------------
;  Exercises the "user-mode fault recovery" path in the kernel.
;  This blob is the NULL-deref variant; sibling blobs badptr_low /
;  badptr_high / badptr_kernel each test one other unmapped address.
;
;  Flow (a single pass; the deref at the end faults and the kernel kills
;  the process -- everything after it never runs):
;    1. a VALID serial write                          -> BADPTR_START
;    2. a syscall with a BAD pointer (open @ garbage)  -> must be refused
;       by user_range_ok / user_str_ok, returns -1    -> BADPTR_EFAULT
;    3. deliberate NULL deref                         -> #PF in ring 3
;                                                       -> isr_common_c
;                                                       -> sys_user_fault_exit
;                                                       -> process dies,
;                                                          kernel survives
;
;  The test driver asserts BADPTR_START + BADPTR_EFAULT appear, that the
;  marker printed JUST BEFORE the deref does NOT appear after it, and that
;  the kernel logs "*** USER-MODE FAULT" + "probe: returned".
; =====================================================================

BITS 32
section .text
global _start

%define SYS_WRITE 4
%define SYS_OPEN  5

; syscall helper: eax=nr, ebx/ecx/edx=args -> int 0x80 -> result in eax.
%macro SYS_CALL 0
    int 0x80
%endmacro

_start:
    ; ---- 1. valid write (proves the payload runs + serial works) ----
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_start
    mov edx, MSG_LEN_start
    SYS_CALL

    ; ---- 2. bad pointer into a syscall must be refused, not fault ----
    ; open(path = 0x12345678) -> user_str_ok() returns false -> -1 (-EFAULT)
    mov eax, SYS_OPEN
    mov ebx, 0x12345678
    mov ecx, 0
    SYS_CALL
    cmp eax, -1
    je .refused
    ; kernel wrongly accepted it -> keep going, driver sees no EFAULT marker
    jmp .done
.refused:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_efault
    mov edx, MSG_LEN_efault
    SYS_CALL
.done:

    ; ---- 3. marker printed, THEN the deref that must fault ----
    ; "BADPTR_ABOUT_NULL" tells the driver we REACHED the deref; the deref
    ; itself kills the process, so "after" the fault the log has this marker
    ; followed by the kernel's USER-MODE FAULT lines, NOT by anything else
    ; this blob prints.
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_about
    mov edx, MSG_LEN_about
    SYS_CALL

    mov eax, [0]            ; <- NULL deref: #PF (not mapped) kills the proc
    ; never reached:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_after
    mov edx, MSG_LEN_after
    SYS_CALL
    jmp $

section .data
msg_start:  db "BADPTR_START", 10
MSG_LEN_start equ $ - msg_start
msg_efault: db "BADPTR_EFAULT", 10
MSG_LEN_efault equ $ - msg_efault
msg_about:  db "BADPTR_ABOUT_NULL", 10
MSG_LEN_about equ $ - msg_about
msg_after:  db "BADPTR_AFTER_NULL", 10
MSG_LEN_after equ $ - msg_after