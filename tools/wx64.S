; =====================================================================
;  wx64.S - W^X (write-xor-execute) negative test for the 64-bit
;  kernel's ring-3 user window (agent: harden64).
;
;  user64.cpp maps the probe64 window with a W^X split:
;    * blob CODE pages (0x8000000000, file-backed) -> RX  (P|U,
;      RW cleared, NX cleared)
;    * zero-filled .bss/heap pages and the stack page -> RW|U + NX
;      (PTE bit 63, enforced because kmain64 sets IA32_EFER.NXE=1)
;
;  This blob proves the split from inside ring 3:
;    1. an UNKNOWN syscall (0x7F) must return -ENOSYS (-38)  -> WX_ENOSYS_OK
;    2. WX_BEFORE
;    3. a READ from its own code page must still work (RX allows reads;
;       RW=0 only blocks writes)                             -> WX_READ_OK
;    4. a WRITE to the first byte of its own code page must #PF:
;       the kernel's fault_common() kills the process (USER-MODE FAULT,
;       exit code 0xF00E) and WX_AFTER is never printed.
;
;  Driver: tools/test_harden64.py asserts WX_BEFORE/WX_ENOSYS_OK/
;  WX_READ_OK present, WX_AFTER absent, USER-MODE FAULT present,
;  rc=0xF00E, and that a later `probe64 ring64ok` still passes.
;  Syscall ABI: rax=nr, rdi/rsi/rdx = args, result in rax.
; =====================================================================
BITS 64
section .text
global _start

%define SYS_WRITE 4

%define CODE_BASE 0x8000000000        ; first byte of our own code page

_start:
    ; ---- 1) unknown syscall must be refused with -ENOSYS (-38) -------
    mov rax, 0x7F                     ; not EXIT/WRITE/GETPKG/package range
    xor rdi, rdi
    xor rsi, rsi
    xor rdx, rdx
    int 0x80
    cmp rax, -38
    jne .enosys_bad
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_enosys_ok
    mov rdx, MSG_LEN_enosys_ok
    int 0x80
    jmp .wx

.enosys_bad:
    ; driver treats this marker as a hard failure
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_enosys_bad
    mov rdx, MSG_LEN_enosys_bad
    int 0x80

.wx:
    ; ---- 2) W^X marker BEFORE the forbidden store --------------------
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_before
    mov rdx, MSG_LEN_before
    int 0x80

    ; ---- 3) READ from the code page: must NOT fault ------------------
    ; RW=0 removes write permission only; reads are always allowed on a
    ; present user page.  Prove the RX mapping really is readable, so a
    ; future "code page unreadable" regression is distinguishable from
    ; the intended write fault below.
    mov rax, CODE_BASE
    mov al, [rax]                     ; code page read: allowed (RX)
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_readok
    mov rdx, MSG_LEN_readok
    int 0x80

    ; ---- 4) WRITE to the code page: MUST #PF -------------------------
    ; The page is P|U with RW=0: a ring-3 store raises #PF(err=P|W|U).
    ; fault_common() sees CS.RPL==3, prints USER-MODE FAULT and unwinds
    ; into the shell; the lines after this store never execute.
    mov rax, CODE_BASE
    mov byte [rax], 0x90              ; <- W^X violation: process dies here

    ; never reached (WX_AFTER must be absent from the serial log):
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_after
    mov rdx, MSG_LEN_after
    int 0x80
    jmp $

section .data
msg_enosys_ok:  db "WX_ENOSYS_OK", 10
MSG_LEN_enosys_ok equ $ - msg_enosys_ok
msg_enosys_bad: db "WX_ENOSYS_BAD", 10
MSG_LEN_enosys_bad equ $ - msg_enosys_bad
msg_before:     db "WX_BEFORE", 10
MSG_LEN_before  equ $ - msg_before
msg_readok:     db "WX_READ_OK", 10
MSG_LEN_readok  equ $ - msg_readok
msg_after:      db "WX_AFTER", 10
MSG_LEN_after   equ $ - msg_after
