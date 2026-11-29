; =====================================================================
;  badptr_kernel.S - ring-3 deref of a KERNEL address (0x00100000, where
;  the kernel's own loaded image typically lives; the PTE has no PG_USER
;  bit, so RPL3 access raises #PF - a protection violation, not
;  not-present).  If this ever DOESN'T fault, the kernel page tables are
;  mapping kernel memory user-accessible = a security hole the test
;  catches.  See badptr.S for the full doc.
; =====================================================================
BITS 32
section .text
global _start

%define SYS_WRITE 4

_start:
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_about
    mov edx, 17
    int 0x80

    mov eax, [0x00100000]   ; <- kernel addr deref: should #PF, never succeed
    ; never reached (unless kernel memory is wrongly user-accessible):
    mov eax, SYS_WRITE
    mov ebx, 1
    mov ecx, msg_after
    mov edx, 17
    int 0x80
    jmp $

section .data
msg_about: db "BADPTR_ABOUT_KERNEL", 10
msg_after: db "BADPTR_AFTER_KERNEL", 10