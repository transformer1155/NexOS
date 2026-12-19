; =====================================================================
;  demand64.S - demand paging test blob for probe64p.
;  Expects: probe64p demand64 <N>  where N >= 1 (code+data in first page).
;  The test accesses page index N (0-based), which is the FIRST unmapped
;  page in the user window.  If demand paging works, the #PF handler
;  allocates a zero-filled page and retries the instruction -> we read 0.
;  Prints DEMAND_BEFORE, then DEMAND_AFTER, then exit(0).
;
;  Syscall ABI: rax=nr, rdi/rsi/rdx=args.
;  SYS_WRITE=4, SYS_EXIT=1.
; =====================================================================
BITS 64
section .text
global _start

%define SYS_WRITE 4
%define SYS_EXIT  1

_start:
    ; ---- DEMAND_BEFORE marker ----
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_before
    mov rdx, MSG_LEN_before
    int 0x80

    ; ---- Access page N (the first unmapped page) ----
    ; Page 0 is at 0x8000000000 (USER_BASE64).
    ; probe64p mapped exactly <N> pages = indices 0..N-1.
    ; We want index N: VA = 0x8000000000 + N * 4096.
    ; The test driver invokes: probe64p demand64 5
    ; so N=5, target VA = 0x8000005000.
    ; Must use register-indirect because x86-64 absolute addressing
    ; is only 32-bit sign-extended; 0x8000005000 would truncate to 0x5000.
    mov rdi, 0x8000005000
    mov rax, [rdi]            ; demand-fill target (page 5)

    ; ---- If demand paging works, the above load returns 0 (zero page).
    ; ---- DEMAND_AFTER marker ----
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_after
    mov rdx, MSG_LEN_after
    int 0x80

    ; ---- Clean exit ----
    mov rax, SYS_EXIT
    xor rdi, rdi              ; exit 0
    int 0x80
    jmp $

section .data
msg_before:  db "DEMAND_BEFORE", 10
MSG_LEN_before equ $ - msg_before
msg_after:   db "DEMAND_AFTER", 10
MSG_LEN_after equ $ - msg_after