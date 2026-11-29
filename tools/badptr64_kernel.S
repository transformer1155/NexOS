; =====================================================================
;  badptr64_kernel.S - KERNEL address deref (0x100000, where the 64-bit
;  kernel image itself is loaded) from ring 3.  The identity PTEs have
  ;  no PG_USER bit, so CPL3 access must #PF.  If it ever SUCCEEDS the
;  kernel page tables leak kernel memory to user mode - a security hole
;  this test catches.  Driver asserts _KERNEL markers.
; =====================================================================
BITS 64
section .text
global _start

%define SYS_WRITE 4

_start:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_about
    mov rdx, MSG_LEN_about
    int 0x80

    mov rax, [0x100000]         ; <- kernel image addr: must #PF (U/S=0)
    ; never reached:
    mov rax, SYS_WRITE
    mov rdi, 1
    mov rsi, msg_after
    mov rdx, MSG_LEN_after
    int 0x80
    jmp $

section .data
msg_about: db "BAD64_ABOUT_KERNEL", 10
MSG_LEN_about equ $ - msg_about
msg_after: db "BAD64_AFTER_KERNEL", 10
MSG_LEN_after equ $ - msg_after
