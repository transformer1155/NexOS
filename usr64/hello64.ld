/* =====================================================================
 *  usr64/hello64.ld - layout for the flat ring-3 C blob (agent: libc64)
 * ---------------------------------------------------------------------
 *  probe64 (.attic64/user64.cpp) jumps to USER_BASE64 = 0x8000000000
 *  and executes the FIRST BYTE of the flat binary.  This script pins
 *  the layout in one place:
 *
 *    * .text begins EXACTLY at 0x8000000000 (the probe64 entry VA);
 *    * hello64_crt0.o's .text (holding _start) is placed FIRST inside
 *      the output .text.  This matters: GCC puts main() into section
 *      .text.startup, and the DEFAULT linker script orders
 *      .text.startup BEFORE plain .text, which pushed _start to
 *      base+0x430 in the first build (main landed at the entry point).
 *    * .rodata/.data/.bss follow at higher LMAs; comment/note/
 *      eh_frame sections are discarded so nothing allocatable can
 *      ever sit below .text.
 *
 *  objcopy -O binary starts the flat file at the LOWEST LMA (= the
 *  .text base here), so byte 0 of the blob is byte 0 of _start.
 * ===================================================================== */
ENTRY(_start)
SECTIONS
{
  . = 0x8000000000;

  .text : {
    *crt0.o(.text .text.*)                        /* _start first, always */
    *(.text.startup .text.startup.*)              /* main() (gcc default) */
    *(.text.hot .text.hot.*)
    *(.text.unlikely .text.*_unlikely .text.unlikely.*)
    *(.text .stub .text.*)
  }

  . = ALIGN(16);
  .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }

  . = ALIGN(16);
  .data : { *(.data .data.* .gnu.linkonce.d.*) }

  . = ALIGN(16);
  .bss (NOLOAD) : { *(.bss .bss.* COMMON) }

  /DISCARD/ : {
    *(.comment)
    *(.note .note.*)
    *(.eh_frame .eh_frame.*)
    *(.gnu.attributes)
  }
}
