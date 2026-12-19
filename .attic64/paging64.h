/* =====================================================================
   paging64.h - 4 KiB demand paging + swap skeleton for the NexOS x86_64
   kernel.  Freestanding: no STL, no libc, no exceptions/RTTI.

   Hardware / address-space assumptions (documented, see paging64.cpp):
     * Classic 4-level IA-32e paging, 4 KiB leaf pages, CR3 -> PML4 phys.
     * PML4[0] identity-maps physical memory below 4 GiB, so page-table
       pages returned by the PMM can be written via their physical address.
     * The user-private window lives in PML4[1].  Hard contract = the 2 MiB
        window of user64.cpp: VA 0x8000000000 .. 0x8000200000.
       Faults outside that range are NEVER demand-filled (red line).
     * A swapped-out leaf PTE has P=0 and the software bit PG_SWAP set;
       bits 1..62 encode the swap slot index (bit 0 stays clear so the CPU
       really sees the page as not-present).
   ===================================================================== */
#ifndef NEXOS_PAGING64_H
#define NEXOS_PAGING64_H

#include <stdint.h>

/* ---- x86_64 page-table entry bits ---- */
#define PG_PRESENT      (1ULL << 0)
#define PG_RW           (1ULL << 1)
#define PG_USER         (1ULL << 2)
#define PG_PWT          (1ULL << 3)
#define PG_PCD          (1ULL << 4)
#define PG_ACCESSED     (1ULL << 5)
#define PG_DIRTY        (1ULL << 6)
#define PG_PS           (1ULL << 7)
/* Software-only marker in a non-present leaf PTE: this page is on disk. */
#define PG_SWAP         (1ULL << 63)

#define PT_ADDR_MASK    0x000FFFFFFFFFF000ULL
#define PAGE_SHIFT      12
#define PAGE_SIZE       4096ULL

/* ---- 4-level index extractors ---- */
#define PML4_IDX(va)    (((uint64_t)(va) >> 39) & 511ULL)
#define PDPT_IDX(va)    (((uint64_t)(va) >> 30) & 511ULL)
#define PD_IDX(va)      (((uint64_t)(va) >> 21) & 511ULL)
#define PT_IDX(va)      (((uint64_t)(va) >> 12) & 511ULL)

/* ---- User private VA window (PML4[1] subtree) ---- */
#define PAGING64_USER_VA_BASE   0x0000008000000000ULL   /* 2^39 */
/* END is the HARD 2 MiB contract (user64.cpp USER_LIMIT64).  A not-present
   fault outside [BASE, END) is NEVER demand-filled: it keeps the fatal /
   kill-process path (red line). */
#define PAGING64_USER_VA_END    0x0000008000200000ULL   /* 2 MiB window end */

/* ---- Swap backend layout ----
   Swap lives on the ATA PRIMARY-channel master drive (IO 0x1F0, drive 0xE0)
   in a fixed LBA range starting at 200000.  ASSUMPTION: that range is not
   used by SFS, the payload image, or the data disk (the kernel keeps its
   fault log at LBA 1500 and kernel64.bin at LBA 2048; the data disk is on
   the SECONDARY channel 0x170).  One 4 KiB page = 8 x 512-byte sectors. */
#define PAGING64_SWAP_LBA_BASE      200000u
#define PAGING64_SWAP_SLOTS         256u
#define PAGING64_SECTORS_PER_PAGE   8u

/* ---- Statistics snapshot ---- */
typedef struct {
    uint64_t page_faults;
    uint64_t swap_out_count;
    uint64_t swap_in_count;
    uint32_t swap_slots_used;
} paging64_stats_t;

/* ---- Public API ---- */
/* Set up swap bitmap/counters.  Call once during kernel init. */
extern "C" void paging64_init(void);

/* #PF handler hook.  err: bit0=P, bit1=W/R, bit2=U/S, bit4=I/D.
   Returns 0 if the fault was handled, -1 if the caller should panic. */
extern "C" int paging64_page_fault(uint64_t cr2, uint64_t err);

/* Write a resident user page to a swap slot and clear its PTE.
   Returns 0 on success, -1 on error. */
extern "C" int swap_out(uint64_t page_va);

/* Re-provision a swapped-out page: read its slot back into a new frame.
   Returns 0 on success, -1 on error. */
extern "C" int swap_in(uint64_t page_va);

/* Print fault/swap statistics over COM1. */
extern "C" void paging64_selftest(void);

/* Copy the current counters into out (may be 0). */
extern "C" void paging64_get_stats(paging64_stats_t* out);

#endif /* NEXOS_PAGING64_H */
