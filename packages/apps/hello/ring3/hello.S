; =====================================================================
;  hello.S - ring-3 payload of the nexos.app.hello package (P1 bring-up)
; ---------------------------------------------------------------------
;  Runs in RING 3 through the EXISTING Stage 22 path:
;      probe64 hello_ring3
;      -> cmd_probe64 loads this flat blob at USER_BASE64 (0x8000000000)
;      -> user64_exec iretq's into ring 3 (CS 0x3B / SS 0x43)
;
;  It is the package-side twin of tools/ring64ok.S: SAME syscall
;  convention (rax=nr, rdi/rsi/rdx = args, int 0x80), SAME core numbers
;  (EXIT=1 / WRITE=4 / GETPID=20 - see include/nexos/abi_v1.h), but the
;  markers name the PACKAGE so the log line proves a *package payload*
;  ran in ring 3, not just a kernel test blob.
;
;  Markers on COM1 (asserted by tools/pkg/test_hello_ring3.py):
;      PKG_RING3_HELLO nexos.app.hello   write() through the gate
;      PKG_RING3_ABI_V1                  second write (repeat calls ok)
;      PKG_RING3_PID_OK                  getpid() returned 4242
;      PKG_RING3_PID_BAD                 getpid mismatch (would be a bug)
;  Clean exit: SYS_EXIT(66) -> "[usys64] exit code 66", rc=0x42.
;
;  Build: tools/pkg/build_hello_ring3.sh (same flags as the BADPTR64
;  pattern rule; no Makefile change needed - see M-014/M-016).
; =====================================================================
BITS 64
section .text
global _start

%define SYS_EXIT   1
%define SYS_WRITE  4
%define SYS_GETPID 20

_start:
    ; ---- write #1: package identity ----------------------------------
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_hello
    mov rdx, MSG_LEN_hello
    int 0x80

    ; ---- write #2: repeated syscalls stay consistent -----------------
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_abi
    mov rdx, MSG_LEN_abi
    int 0x80

    ; ---- getpid: dispatcher return path must be intact ---------------
    mov rax, SYS_GETPID
    int 0x80
    mov r15, rax
    cmp r15, 4242
    jne .badpid
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_pidok
    mov rdx, MSG_LEN_pidok
    int 0x80
    jmp .exit
.badpid:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_pidbad
    mov rdx, MSG_LEN_pidbad
    int 0x80
.exit:
    ; ---- clean exit 66 (0x42), unwinds into the shell ----------------
    mov rax, SYS_EXIT
    mov rdi, 66
    int 0x80
    jmp $                       ; never reached

section .data
msg_hello:  db "PKG_RING3_HELLO nexos.app.hello", 10
MSG_LEN_hello equ $ - msg_hello
msg_abi:    db "PKG_RING3_ABI_V1", 10
MSG_LEN_abi equ $ - msg_abi
msg_pidok:  db "PKG_RING3_PID_OK", 10
MSG_LEN_pidok equ $ - msg_pidok
msg_pidbad: db "PKG_RING3_PID_BAD", 10
MSG_LEN_pidbad equ $ - msg_pidbad
