; =====================================================================
;  entry64.asm  -  64-bit kernel entry point
; ---------------------------------------------------------------------
;  NASM ELF64 format, linked as first object in kernel64.elf
;  Entry address: 0x100000 (1MB), page-aligned for 2MB pages
;
;  Responsibilities:
;    1. Debug output ('6' on serial)
;    2. Set up 64-bit stack
;    3. Enable FPU + SSE
;    4. Load permanent GDT (with 64-bit + 32-bit compat segments)
;    5. Clear BSS
;    6. Call kmain64()
; =====================================================================

[BITS 64]

%macro DBG 1
    mov dx, 0x3FD
%%w:
    in al, dx
    test al, 0x20             ; THRE
    jz %%w
    mov dx, 0x3F8
    mov al, %1
    out dx, al
%endmacro

global _start64
extern kmain64
extern __bss_start
extern __bss_end

section .text

_start64:
    ; ---- Serial debug: 'E' for entry64 reached (immediate, no wait so it
    ;      can never be dropped/delayed before a possible early crash) ----
    mov dx, 0x3F8
    mov al, 0x45           ; 'E'
    out dx, al

    ; ---- Set up 64-bit stack --------------------------------------------
    ; The stack must sit ABOVE the 64-bit image AND its .bss, because it
    ; grows downward into whatever lies below it.
    ;
    ; This used to be a literal 0x1F0000, which was safe while kernel64.bin
    ; ended near 0x1B5510.  The image has since grown past 0x1CA8B8 and its
    ; .bss now ends at 0x48ACA8, so 0x1F0000 landed INSIDE the running kernel:
    ; the first push overwrote 64-bit code/data, which is why the serial
    ; markers came out scrambled and kmain64 was never reached.
    ;
    ; 0x1828000 is __lm_stack_top from linker.ld: the 32-bit side reserves a
    ; 64 KiB boot stack at 0x1800000..0x1828000 in the .lmboot region, which
    ; vmm_init() identity-maps and PMM marks used.  It sits above kernel64's
    ; .bss and below the 32 MiB identity-map ceiling, so it is valid from the
    ; instant long mode is entered.
    ;
    ; NOTE: entry64.o links against linker64.ld, which does not define
    ; __lm_stack_top, so this cannot be an extern -- keep it in sync with
    ; linker.ld's __lm_stack_top by hand.
    ; 64-bit stack.  It used to be 0x1828000, which sits inside the .lmboot region
; (0x1800000..0x2000000) -- the same region the long-mode page tables live in
; (CR3 = 0x1810000), so a stack there can be silently overwritten and then even
; the #PF handler triple-faults with no diagnostic output.  3 MiB is clear of
; kernel64 (0x100000..~0x1F3000) and of .lmboot.
; 64-bit stack.  8 MiB keeps it clear of both kernel images (32-bit at
; 0x10000..0x9FC00, kernel64 at 0x100000..~0x1F3000), of the .lmboot region
; (0x1800000..0x2000000) and of the ATA bus-master PRDT area (~0x3477B0).
; The earlier 0x1828000 overlapped .lmboot; 0x300000 sat next to the DMA
; buffers; 0x90000 (in the switch stub) was inside the 32-bit kernel image.
mov rsp, 0x800000

    ; ---- Enable FPU (x87) + SSE ----
    mov rax, cr0
    and rax, ~(1 << 2)     ; Clear EM
    and rax, ~(1 << 3)     ; Clear TS
    or rax, (1 << 1)       ; Set MP
    or rax, (1 << 5)       ; Set NE
    mov cr0, rax
    DBG 0x46               ; 'F' FPU/cr0 done

    mov rax, cr4
    or rax, (1 << 9)       ; OSFXSR (SSE)
    or rax, (1 << 10)      ; OSXMMEXCPT
    mov cr4, rax
    fninit                  ; Init x87 FPU
    DBG 0x47               ; 'G' cr4+fninit done

    ; ---- Load permanent GDT ----
    lgdt [rel gdt64_desc]
    DBG 0x48               ; 'H' lgdt done

    ; Reload segment registers with new GDT selectors
    mov ax, 0x10            ; 64-bit data segment
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    DBG 0x49               ; 'I' segs reloaded

    ; ---- Clear BSS ----
    mov rdi, __bss_start
    mov rcx, __bss_end
    sub rcx, rdi            ; byte count
    DBG 0x4A               ; 'J' about to clear bss (rcx below)
    xor rax, rax
    cld
    rep stosb
    DBG 0x4B               ; 'K' bss cleared

    ; ---- Call C++ kernel ----
    DBG 0x4C               ; 'L' about to call kmain64
    call kmain64

.hang:
    cli
    hlt
    jmp .hang

; =====================================================================
;  GDT for 64-bit kernel
;  Contains both 64-bit and 32-bit compat segments (for switch back)
; =====================================================================
section .data
align 16

; ---------------------------------------------------------------------
;  64-bit TSS, ONE PER CPU (MAX_CPUS = 8)
;  Layout (IA-32e):  reserved(8) rsp0 rsp1 rsp2 reserved(8) ist[7]
;  reserved(8) reserved(2) iomap(2).  Total 108 bytes; each slot is padded
;  to 112 bytes so every TSS base is 8-byte aligned.  The descriptor's
;  limit stays 107 (the architectural 104-byte TSS starts 4 bytes into
;  each slot -- see the historical note in kernel64.cpp::fault_ist_setup).
;
;  Stage 5: user64 used to patch a single global TSS.RSP0.  With two CPUs
;  in ring 3 that let the AP's syscall land on the BSP's kernel stack.
;  Each CPU now loads its own TSS selector and its own RSP0.
; ---------------------------------------------------------------------
%define TSS64_STRIDE 112
%macro TSS64_BODY 0
    dq 0                   ; reserved0 (architectural bytes 0..7)
    dq 0                   ; rsp0      (architectural bytes 8..15 -> +4)
    dq 0                   ; rsp1
    dq 0                   ; rsp2
    dq 0                   ; reserved1
    dq 0                   ; ist[0]    (architectural +36, patched by kernel)
    dq 0, 0, 0, 0, 0, 0    ; ist[1..6]
    dq 0                   ; reserved2
    dw 0                   ; reserved3
    dw 0                   ; iomap base
    dq 0                   ; pad to TSS64_STRIDE (8-byte base alignment)
%endmacro
align 16
gdt64_tss:
    %rep 8
    TSS64_BODY
    %endrep
gdt64_tss_end:
global gdt64_tss
global gdt64_tss_end

align 8
gdt64:
    dq 0x0000000000000000       ; 0x00: Null descriptor
    dq 0x00AF9A000000FFFF       ; 0x08: 64-bit code (L=1, D=0, G=1)
    dq 0x00CF92000000FFFF       ; 0x10: 64-bit data (flat, G=1, D=1)
    dq 0x00CF9A000000FFFF       ; 0x18: 32-bit compat code (L=0, D=1)
    dq 0x00CF92000000FFFF       ; 0x20: 32-bit data (flat)
    ; 0x28: TSS0 (CPU0).  kernel64.cpp::gdt_install_tss() patches all
    ;       descriptors at boot; NASM cannot encode the 64-bit base split
    ;       across a 16-byte system descriptor.
gdt64_tss_desc:
    dq 0
    dq 0
    ; --- ring-3 user segments (user64.cpp switches to these via iretq) ---
    dq 0x00AFFA000000FFFF       ; 0x38: user 64-bit code (L=1, DPL=3, exec/read)
    dq 0x00CFF2000000FFFF       ; 0x40: user data (DPL=3, RW)
    ; 0x48..: TSS1..TSS7.  They MUST come after the user segments: the
    ;         original 0x28 selector is ABI-fixed, and 0x38/0x40 are user
    ;         code/data.  k64_tss_selector(cpu) mirrors this layout.
    %rep 7
    dq 0
    dq 0
    %endrep
gdt64_end:
global gdt64
global gdt64_tss_desc
global gdt64_end

; 64-bit GDT descriptor (10 bytes: 2 limit + 8 base)
gdt64_desc:
    dw gdt64_end - gdt64 - 1
    dq gdt64

; =====================================================================
;  64-bit IDT + fault ISRs (diagnostic)
;  Generated so that ANY exception / fault (#PF, #GP, #UD, #DE, ...) lands
;  in fault_common() (C, kernel64.cpp), which prints CR2/RIP/step to the
;  serial port and writes a 512-byte record to LBA34 on disk.  This replaces
;  the old "paint a full-screen color and guess where we hung" approach.
;
;  Safety: the 64-bit kernel NEVER enables hardware interrupts (no STI
;  anywhere in kernel64.cpp), so loading a real IDT only catches synchronous
;  CPU faults (page fault / GPF / #UD / ...).  It CANNOT trigger an IRQ storm.
;  The table is identity-mapped already (link base 0x100000 == physical).
; =====================================================================
section .text

; --- Per-vector stubs -------------------------------------------------
; Vectors the CPU pushes an error code for: push only the vector number.
; All other vectors: push a dummy errcode (0) then the vector number.
; Both branches fall through to isr_common with a uniform 7-qword frame:
;   [intno, errcode, rip, cs, rflags, rsp, ss]
%assign v 0
%rep 256
    %assign iserr 0
    %if (v == 8) || (v == 10) || (v == 11) || (v == 12) || (v == 13) || (v == 14) || (v == 17) || (v == 30)
        %assign iserr 1
    %endif
    isr_stub_%+ v:
    %if iserr
        push v                      ; error code already on stack -> just vector#
    %else
        push 0                      ; dummy error code
        push v                      ; vector number
    %endif
        jmp isr_common
    %assign v v+1
%endrep

; --- Common fault entry ----------------------------------------------
; Stack at entry: [intno(8), errcode(8), rip(8), cs(8), rflags(8), rsp(8), ss(8)]
; Pass to fault_common(intno, errcode, rip, cs, rflags, cr2) per SysV ABI
; (rdi, rsi, rdx, rcx, r8, r9).  CR2 is read before any other faulting
; access so it stays accurate for #PF.
global isr_common
global isr_stub_0
isr_common:
    ; Save every GP register so a handled #PF can iretq back to the faulting
    ; instruction with the interrupted context intact.  The legacy path
    ; never returns, so these were not needed before demand paging.
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    ; frame now at rsp + 15*8 = rsp+120:
    ;   [intno, errcode, rip, cs, rflags, rsp, ss]
    mov rdi, [rsp + 120]           ; intno
    mov rsi, [rsp + 128]           ; errcode
    mov rdx, [rsp + 136]           ; rip
    mov rcx, [rsp + 144]           ; cs
    mov r8,  [rsp + 152]           ; rflags
    mov rax, cr2
    mov r9,  rax                   ; cr2
    call fault_common
    ; fault_common returns 0 when it resolved a #PF (via paging64) and the
    ; faulting instruction must be retried; any other value is fatal.
    test eax, eax
    jz .resume
.halt:
    cli
    hlt
    jmp .halt
.resume:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                    ; drop intno + errcode -> [rip,cs,flags,rsp,ss]
    iretq

section .data
align 8
; Table of 256 stub entry points.  C-side build_idt() reads this table and
; packs each address into a gate.  Addresses are identity-mapped (physical
; == virtual at 0x100000 base), so they can be split into offlow/offmid/offhigh
; directly.
global isr_stub_table
isr_stub_table:
%assign v 0
%rep 256
    dq isr_stub_%+ v
    %assign v v+1
%endrep

extern fault_common

; =====================================================================
;  V2.1 headless: IRQ0 (PIT) stub + preemptive context switch
; ---------------------------------------------------------------------
;  The 256 generic stubs above all funnel into fault_common(), which halts.
;  A hardware interrupt must NEVER take that path: it has to return with
;  iretq so the hlt loop (or the next thread) can resume.
;
;  On an interrupt gate with no CPL change the CPU pushes only
;      [rsp+0]=rip  [rsp+8]=cs  [rsp+16]=rflags
;  and clears IF.  We save the 15 GP registers below that frame, then hand
;  the frame pointer to a C scheduler.  Calling C on the interrupted stack
;  would overwrite the CPU's iret frame, so the stub first switches to a
;  dedicated 8 KiB IRQ stack (symbol exported by kernel64.cpp).
;
;  headless_irq0_c(uint64_t frame_rsp) returns the frame pointer of the
;  context to run next -- the SAME one for stage 2 (no switch), or another
;  thread's for stage 3.  Restoring rsp, popping the registers and issuing
;  iretq then lands in the selected context.
; =====================================================================
section .text
global irq0_stub
extern headless_irq0_c

section .bss
align 16
hs_irq_stack:     resb 8192
hs_irq_stack_top:

section .text
irq0_stub:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rdi, rsp
    mov rsp, hs_irq_stack_top
    cld
    call headless_irq0_c
    mov rsp, rax
    mov al, 0x20
    out 0x20, al             ; master PIC EOI (only IRQ0 is unmasked)
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    iretq

; =====================================================================
;  Hardware IRQ gates 32..47 (8259A remapped) -- generic, driver-owned
; ---------------------------------------------------------------------
;  Why these exist: every one of the 256 generic stubs above funnels into
;  isr_common -> fault_common(), and fault_common prints then does cli/hlt.
;  For a synchronous fault that is right.  For a HARDWARE interrupt it is
;  catastrophic: the first timer tick the moment a driver unmasks a PIC line
;  parks the whole machine.  Until now the only gate that could return was
;  vector 32, and only in a headless build.
;
;  One stub per line, each pushing its own immediate vector, so the C side
;  never has to guess which line fired.  The dispatcher runs on a dedicated
;  16 KiB stack: an IRQ can arrive on any kernel stack, including one that is
;  already deep (a driver calling into the loader, a PE slice, a syscall),
;  and the interrupted frame must not be damaged.
;
;  Frame at stub entry (CPL0 interrupted, interrupt gate, IST=0):
;      [rsp] = rip   [rsp+8] = cs   [rsp+16] = rflags
;  When the CPU came from CPL3 it also pushed rsp and ss.  We push a dummy
;  error code + the vector on top, so the saved frame is uniform, and iretq
;  restores either shape by itself (it decides from the saved CS.RPL).
; =====================================================================
%macro K64_IRQ_STUB 1
global irq_stub_%1
irq_stub_%1:
    push qword 0                ; dummy error code: identical frame shape
    push qword %1               ; the vector this gate is bound to
    jmp k64_irq_common
%endmacro

section .text
%assign k64iv 32
%rep 16
    K64_IRQ_STUB k64iv
    %assign k64iv k64iv+1
%endrep

k64_irq_common:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    ; r15..rax occupy 120 bytes, then the vector we pushed as an immediate.
    mov rdi, [rsp + 120]        ; vector number -> arg0
    ; Two counters the C side reads back: "did the gate run at all" and "what
    ; vector did the CPU say", which are the only two things that can be
    ; wrong when an interrupt is acknowledged but never dispatched.
    inc qword [k64_irq_dbg_entry]
    mov [k64_irq_dbg_vec], rdi
    mov rax, rsp                ; the frame to restore on the way out

    mov rsp, k64_irq_stack_top
    and rsp, -16                ; SysV: rsp%16 == 0 immediately before call
    push rax                    ; [rsp+8]  = interrupted frame
    push rax                    ; [rsp]    = padding (keeps the 16 alignment)
    cld
    call k64_irq_dispatch_c     ; handler + EOI live on the C side; returns alternate frame or 0

    test rax, rax               ; non-zero = preempt to another process's frame
    jz .no_preempt
    ; rax holds the alternate frame pointer (points to that process's saved r15)
    mov rsp, rax
    jmp .restore_and_iret

.no_preempt:
    add rsp, 8
    mov rsp, [rsp]              ; back onto the interrupted stack

.restore_and_iret:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                 ; drop the pushed vector + dummy error code
    iretq

; Spurious-interrupt gate.  With the local APIC enabled (virtual-wire mode,
; see kernel64.cpp:irq_subsystem_init) the CPU can deliver a spurious
; interrupt with no in-service bit; there is no error code, nothing to
; acknowledge and nothing to dispatch -- the only correct response is to
; return.  Routing it to a fault stub (what the generic table does) would
; halt the machine on a condition that is entirely benign.
global irq_stub_spurious
irq_stub_spurious:
    iretq

; =====================================================================
;  SMP IPI gates: vector 0x50 (reschedule) and 0x51 (TLB shootdown).
; ---------------------------------------------------------------------
;  These are LAPIC-generated interrupts, so they NEVER go through the
;  8259A EOI path.  k64_ipi_dispatch_c() sends the LAPIC EOI itself.
;
;  Each CPU needs its own stack.  g_my_cpu is the logical index written by
;  smp_impl64.cpp; the BSP is 0.  A per-CPU top table keeps the switch to
;  two instructions and, unlike a shared stack, cannot be corrupted when
;  both CPUs take an IPI at the same time.
; =====================================================================
%define SMP_MAX_CPUS 8
%define SMP_IPI_STACK_SZ 4096

extern k64_ipi_dispatch_c

section .bss
align 16
k64_ipi_stacks:    resb SMP_MAX_CPUS * SMP_IPI_STACK_SZ

section .data
align 8
global k64_ipi_stack_top
k64_ipi_stack_top:
%assign s 0
%rep SMP_MAX_CPUS
    dq k64_ipi_stacks + (s + 1) * SMP_IPI_STACK_SZ
    %assign s s + 1
%endrep

%macro K64_IPI_STUB 1
global ipi_stub_%1
ipi_stub_%1:
    push qword 0                ; dummy error code: uniform iret frame
    push qword %1               ; vector number
    jmp k64_ipi_common
%endmacro

section .text
K64_IPI_STUB 80                 ; 0x50 SMP_RESCHED_IPI
K64_IPI_STUB 81                 ; 0x51 SMP_TLB_IPI

k64_ipi_common:
    ; Same frame shape as k64_irq_common: r15..rax (120 bytes) were pushed,
    ; then vector + dummy error code sit above them.
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15

    mov rbx, rsp                ; callee-saved across the C call
    mov rdi, [rsp + 120]        ; vector -> arg0
    inc qword [k64_ipi_dbg_entry]  ; gate-entry proof, independent of C dispatch

    ; Select the stack by the LOCAL APIC id, which is per-CPU.  A single
    ; shared g_my_cpu global is racy: the AP writes it and the BSP then
    ; starts using the AP's stack too.
    ; A bare [0xFEE00020] is a sign-extended 32-bit displacement in 64-bit
    ; mode (0xFFFFFFFFFEE00020 -> #PF).  Materialize the full 64-bit address
    ; in a register first.
    mov rax, 0xFEE00020
    mov eax, [rax]              ; LAPIC ID register (identity-mapped MMIO)
    shr eax, 24
    xor edx, edx
    cmp eax, SMP_MAX_CPUS - 1
    ja .ipi_stack0
    mov edx, eax
.ipi_stack0:
    ; RIP-relative cannot carry an index register; identity mapping makes
    ; the absolute table address safe here.
    mov rax, k64_ipi_stack_top
    mov rsp, [rax + rdx * 8]
    and rsp, -16
    mov rsi, rbx                ; frame pointer -> arg1
    cld
    call k64_ipi_dispatch_c     ; returns 0: resume interrupted context

    mov rsp, rbx
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16                 ; drop pushed vector + dummy error code
    iretq

; Gate addresses for kernel64.cpp::build_idt().  Index i == vector 32+i.
section .data
align 8
global k64_irq_stub_table
k64_irq_stub_table:
%assign k64iv 32
%rep 16
    dq irq_stub_%+ k64iv
    %assign k64iv k64iv+1
%endrep

; IPI gates, indexed by (vector - 0x50).
align 8
global k64_ipi_stub_table
k64_ipi_stub_table:
    dq ipi_stub_80
    dq ipi_stub_81

extern k64_irq_dispatch_c

section .bss
align 16
k64_irq_stack:      resb 16384
k64_irq_stack_top:
global k64_irq_dbg_entry
global k64_irq_dbg_vec
k64_irq_dbg_entry:  resq 1
k64_irq_dbg_vec:    resq 1
global k64_ipi_dbg_entry
k64_ipi_dbg_entry:  resq 1

section .text

; =====================================================================
;  ring-3 syscall entry (int 0x80) + 64-bit setjmp/longjmp
; ---------------------------------------------------------------------
;  The int 0x80 gate (DPL3, installed by kernel64.cpp::build_idt) is an
;  interrupt gate WITHOUT IST, so the CPU switches to TSS.RSP0 (patched
;  by user64.cpp::user64_init) and pushes SS RSP RFLAGS CS RIP there.
;  The stub builds a register frame below that and hands it to
;  sys64_dispatch(&regs).  ABI: rax=nr, rdi/rsi/rdx = args, result in
;  rax (written back by the C side).  SYS_EXIT and user faults never
;  come back here -- they longjmp into the shell's stack instead.
; =====================================================================
global sys64_entry
global setjmp64_asm
global longjmp64_asm
extern sys64_dispatch

section .text
sys64_entry:
    push rax                    ; regs->rax  = syscall number (C may overwrite)
    push rcx
    push rdx
    push rbx
    push rbp
    push rsi                    ; regs->rsi  = arg1
    push rdi                    ; regs->rdi  = arg0
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rdi, rsp                ; struct Sys64Regs*
    cld
    call sys64_dispatch         ; writes the return value into regs->rax
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    pop rdx
    pop rcx
    pop rax
    iretq

; --- setjmp64: rdi = ctx (8 x uint64), returns 0 ----------------------
;  Saves callee-saved regs + rsp (as it will be AFTER the return) + the
;  return address.  longjmp64 restores all of it and jumps to the
;  return address with rax = value, so the caller sees a normal return.
setjmp64_asm:
    mov [rdi+0],  rbx
    lea rax, [rsp+8]
    mov [rdi+8],  rax           ; rsp after setjmp's own ret consumed the slot
    mov [rdi+16], rbp
    mov [rdi+24], r12
    mov [rdi+32], r13
    mov [rdi+40], r14
    mov [rdi+48], r15
    mov rax, [rsp]              ; return address
    mov [rdi+56], rax
    xor eax, eax
    ret

; --- longjmp64: rdi = ctx, rsi = value; "returns" rsi at the setjmp ---
longjmp64_asm:
    mov rbx, [rdi+0]
    mov rsp, [rdi+8]
    mov rbp, [rdi+16]
    mov r12, [rdi+24]
    mov r13, [rdi+32]
    mov r14, [rdi+40]
    mov r15, [rdi+48]
    mov rax, rsi
    jmp [rdi+56]

; ---------------------------------------------------------------------
;  k64_ap_enter(rdi=stack_top, rsi=target, edx=cpu_index)
;  Move an AP off the 4 KiB trampoline stack and onto its own kernel
;  stack before it starts calling the scheduler / user64_exec.  RSP0 is
;  deliberately NOT used here: the CPU loads RSP0 on every ring3 trap, so
;  a scheduler loop living there would be overwritten by the next syscall.
;  The target never returns; the hlt is only a tripwire.
; ---------------------------------------------------------------------
global k64_ap_enter
k64_ap_enter:
    ; rdi=stack top, rsi=target, edx=cpu idx.  The target is a normal C
    ; function, so it expects its FIRST argument in rdi -- move idx there
    ; before clobbering rdi with the stack pointer.
    mov rcx, rdi
    mov rdi, rdx
    mov rsp, rcx
    and rsp, -16
    call rsi
    hlt
