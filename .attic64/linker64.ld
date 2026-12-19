/* =====================================================================
   linker64.ld  -  Linker script for 64-bit kernel
   ---------------------------------------------------------------------
   Load address: 0x100000 (1MB, page-aligned for 2MB pages)
   Entry point:  _start64 (entry64.o linked first => offset 0)
   ===================================================================== */

OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start64)

SECTIONS
{
    . = 0x100000;

    .text : {
        *(.text)
        *(.text.*)
    }

    .rodata : {
        *(.rodata)
        *(.rodata.*)
    }

    .data : {
        *(.data)
        *(.data.*)
    }

    /* .bss follows .data on a page boundary instead of a hard-coded floor.
       It used to sit at a fixed 0x240000, which silently became an overlap
       the moment .rodata grew past that line: the linker then emitted both
       sections at the same address and the only symptom was "section .bss
       overlaps .data" from ld.  Page-aligning after .data cannot drift out
       of sync with how much code the kernel actually has. */
    . = ALIGN(0x1000);

    .bss : {
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        __bss_end = .;
    }

    /* Link-time capacity assertion, symmetric to the 32-bit linker.ld
       (ASSERT(__kimage_end <= 0x9FC00)).

       Why it matters: without it an over-large .bss simply runs past the heap
       start, the heap then overlaps kernel data, and the machine dies silently
       at the first big allocation -- no fault, no diagnostic.  That is exactly
       what happened when the AI modules pushed .bss past HEAP_START: a
       200-second mystery instead of a one-line build error.

       SECOND SOURCE OF TRUTH: HEAP_START is a C++ constant in kernel64.cpp
       (currently 0x854000), not a linker symbol.  If you change one, change BOTH.  The
       durable fix (have the constant reference this symbol) is deliberate
       technical debt, not an oversight.

       Ceiling: HEAP_END must stay at or below LMBOOT_BASE (0x1800000, the
       .lmboot block in linker.ld), so HEAP_START + HEAP_SIZE is pinned and
       every HEAP_START raise must be matched by an equal HEAP_SIZE cut.
       History: 0x800000 -> 0x820000 (M-066 hw/security modules)
                0x820000 -> 0x840000 (M-067 KerneTile rasterizer; measured
                                      __bss_end = 0x8313B0, 61,520 B headroom)
                0x844000 -> 0x854000 (M-071 L9 desktop render tree) */
    ASSERT(__bss_end <= 0x854000,
        "kernel64 .bss overruns HEAP_START (see kernel64.cpp HEAP_START) -- raise HEAP_START or shrink .bss")

    /DISCARD/ : {
        *(.comment)
        *(.eh_frame)
        *(.eh_frame_hdr)
        *(.note.*)
        *(.gnu.hash)
    }
}
