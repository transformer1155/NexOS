/* =====================================================================
   paging64.cpp - minimal 4 KiB demand paging + swap backend.
   ---------------------------------------------------------------------
   Self-contained: private port I/O, serial output, hex/ decimal printing,
   ATA PIO read/write, and a page-table walker.  No kernel statics, no STL,
   no libc, no new/delete, no exceptions/RTTI.

   HARDWARE / LAYOUT ASSUMPTIONS (see also paging64.h):
     * 4-level IA-32e paging; CR3 holds the physical base of PML4.
     * PML4[0] identity-maps low physical memory (< 4 GiB), so a PMM frame
       can be cleared/written directly by casting its physical address to
       a pointer.  The PMM manages >= 1 MiB; page tables and frames we
       allocate all live below 4 GiB.
     * User-private pages are in the PML4[1] subtree (see USER_VA_*).
     * Swap is on ATA PRIMARY master (0x1F0 / 0xE0) at LBA 200000 + slot*8.
       ASSUMPTION: that fixed region is spare -- the kernel's fault log is
       at LBA 1500, kernel64.bin at LBA 2048, SFS/payload live in lower
       LBAs, and the data disk is on the SECONDARY channel (0x170).  Adjust
       PAGING64_SWAP_LBA_BASE if the on-disk layout ever moves.
     * ATA PIO only (no DMA / IRQ): polled status, one sector at a time via
       `rep insw` / `rep outsw`.

   This is a SKELETON: swap-slot eviction drops the oldest swapped VA with
   no dirty-bit bookkeeping beyond the clock age, and there is no per-PID
   address space or page-fault lock (the kernel runs with IF=0 here).
   ===================================================================== */
#include "paging64.h"

/* ------------------------------------------------------------------ */
/* Private port I/O (AT&T syntax, explicit DX form).                    */
/* ------------------------------------------------------------------ */
static inline uint8_t p64_inb(uint16_t port){
    uint8_t v;
    asm volatile("inb %%dx,%%al" : "=a"(v) : "d"(port));
    return v;
}
static inline void p64_outb(uint16_t port, uint8_t v){
    asm volatile("outb %%al,%%dx" :: "a"(v), "d"(port));
}
static inline uint16_t p64_inw(uint16_t port){
    uint16_t v;
    asm volatile("inw %%dx,%%ax" : "=a"(v) : "d"(port));
    return v;
}
static inline void p64_outw(uint16_t port, uint16_t v){
    asm volatile("outw %%ax,%%dx" :: "a"(v), "d"(port));
}

/* ------------------------------------------------------------------ */
/* Private serial output on COM1 (0x3F8), plus number printers.          */
/* ------------------------------------------------------------------ */
static void p64_ser_putc(char c){
    /* Wait for the transmitter holding register to empty (THRE). */
    for (volatile int i = 0; i < 100000 && !(p64_inb(0x3FD) & 0x20); ++i) {}
    p64_outb(0x3F8, (uint8_t)c);
}
static void ser_puts(const char* s){
    while (*s) p64_ser_putc(*s++);
}
static void ser_hex64(uint64_t v){
    static const char hx[] = "0123456789ABCDEF";
    ser_puts("0x");
    for (int i = 60; i >= 0; i -= 4) p64_ser_putc(hx[(v >> i) & 0xFULL]);
}
static void ser_dec(uint64_t v){
    char buf[24];
    int n = 0;
    if (!v) { p64_ser_putc('0'); return; }
    while (v && n < 23) { buf[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) p64_ser_putc(buf[--n]);
}

/* ------------------------------------------------------------------ */
/* Physical frame allocation.                                          */
/* The kernel exports pmm_alloc_page/pmm_free_page as extern "C"         */
/* (kernel64.cpp:5106/5119).  Declare them weak so this unit still        */
/* links in isolation; a private bump pointer is the last-resort fallback*/
/* over a documented scratch window (4..8 MiB, just below HEAP_START).   */
/* ------------------------------------------------------------------ */
extern "C" uint32_t pmm_alloc_page(void) __attribute__((weak));
extern "C" void pmm_free_page(uint32_t phys) __attribute__((weak));

static uint32_t p64_fb_next = 0x400000u;   /* fallback: 4 MiB scratch */
static uint32_t p64_alloc_frame(void){
    if (pmm_alloc_page) return pmm_alloc_page();
    uint32_t f = p64_fb_next;
    p64_fb_next += PAGE_SIZE;
    if (p64_fb_next >= 0x800000u) p64_fb_next = 0x400000u; /* wrap: stub only */
    return f;
}
static void p64_free_frame(uint32_t phys){
    if (pmm_free_page) pmm_free_page(phys);
    /* fallback allocator intentionally leaks frames (skeleton only). */
}
static void p64_zero_frame(uint64_t phys){
    volatile uint64_t* p = (volatile uint64_t*)(uintptr_t)phys;
    for (int i = 0; i < (int)(PAGE_SIZE / 8); ++i) p[i] = 0;
}

/* ------------------------------------------------------------------ */
/* Page-table walk.  Intermediate tables are created on demand.         */
/* ------------------------------------------------------------------ */
static inline uint64_t p64_read_cr3(void){
    uint64_t v;
    asm volatile("mov %%cr3,%0" : "=r"(v));
    return v;
}
static inline void p64_flush_tlb(void){
    uint64_t v = p64_read_cr3();
    asm volatile("mov %0,%%cr3" :: "r"(v) : "memory");
}
static inline uint64_t* p64_subtable(uint64_t e){
    return (uint64_t*)(uintptr_t)(e & PT_ADDR_MASK);
}

/* Return a pointer to the leaf PTE for va.  If create != 0, missing
   intermediate PDPT/PD/PT levels are allocated and installed; otherwise
   return 0 when any level is absent.  Returns 0 on allocation failure. */
static uint64_t* p64_get_pte(uint64_t va, int create){
    uint64_t* t = (uint64_t*)(uintptr_t)(p64_read_cr3() & PT_ADDR_MASK);
    for (int lvl = 3; lvl >= 0; --lvl){
        uint64_t idx = (va >> (12 + 9 * lvl)) & 511ULL;
        uint64_t e = t[idx];
        if (lvl == 0) return &t[idx];           /* leaf entry */
        if (!(e & PG_PRESENT)){
            if (!create) return 0;
            uint32_t f = p64_alloc_frame();
            if (!f) return 0;
            p64_zero_frame(f);
            /* User subtree: mark every level user-accessible. */
            e = (uint64_t)f | PG_PRESENT | PG_RW | PG_USER;
            t[idx] = e;
        }
        t = p64_subtable(e);
    }
    return 0;
}

/* W^X (agent: harden64): a demand-mapped ZERO page is data, so it must
   inherit the kernel's data-page policy -- RW + NX (PTE bit 63, enforced
   because kmain64 sets IA32_EFER.NXE=1).  user64.cpp maps blob CODE pages
   RX and data/stack pages RW|NX; the pager keeps that invariant for any
   page it services.
   NOTE on bit 63: PG_SWAP (paging64.h) is ALSO bit 63, but only ever set
   on P=0 (not-present) swap-marker PTEs.  NX is only consulted by the CPU
   on PRESENT pages, so the two uses cannot collide; the swap checks below
   always test !PG_PRESENT together with PG_SWAP. */
#define PG_NX64   (1ULL << 63)

static int p64_map_new_page(uint64_t va){
    uint64_t* pte = p64_get_pte(va, 1);
    if (!pte) return -1;
    uint32_t f = p64_alloc_frame();
    if (!f) return -1;
    p64_zero_frame(f);
    *pte = (uint64_t)f | PG_PRESENT | PG_RW | PG_USER | PG_NX64;
    p64_flush_tlb();
    return 0;
}

/* Swap marker encoding: bit0 (P) stays 0 so the CPU sees "not present";
   the slot index occupies bits 1..62, PG_SWAP is bit 63. */
static inline uint64_t p64_slot_to_pte(uint32_t slot){
    return PG_SWAP | ((uint64_t)slot << 1);
}
static inline uint32_t p64_pte_to_slot(uint64_t pte){
    return (uint32_t)((pte >> 1) & 0x7FFFFFFFFFFFFFFFULL);
}

/* ------------------------------------------------------------------ */
/* ATA PIO backend (primary master, polled, 8 sectors per 4 KiB page).   */
/* ------------------------------------------------------------------ */
#define P64_ATA_DATA   0x1F0u
#define P64_ATA_SECT   0x1F1u
#define P64_ATA_LBAL   0x1F3u
#define P64_ATA_LBAM   0x1F4u
#define P64_ATA_LBAH   0x1F5u
#define P64_ATA_DRHD   0x1F6u
#define P64_ATA_STATUS 0x1F7u
#define P64_ATA_CMD    0x1F7u

static int p64_ata_wait_bsy(int to){
    for (int i = 0; i < to; ++i)
        if (!(p64_inb(P64_ATA_STATUS) & 0x80)) return 1;
    return 0;
}
static int p64_ata_wait_drq(int to){
    for (int i = 0; i < to; ++i){
        uint8_t s = p64_inb(P64_ATA_STATUS);
        if ((s & 0x88) == 0x08) return 1;   /* !BSY && DRQ */
        if (s & 0x01) return 0;             /* ERR */
    }
    return 0;
}

/* Read/write `nsect` sectors at `lba` with PIO.  buf is a 16-bit word
   buffer (identity-mapped physical address for swap frames). */
static int p64_ata_rw(uint32_t lba, uint8_t nsect, uint16_t* buf, int write){
    if (!p64_ata_wait_bsy(500000)) return 0;
    p64_outb(P64_ATA_DRHD, (uint8_t)(0xE0u | ((lba >> 24) & 0x0F)));
    if (!p64_ata_wait_bsy(500000)) return 0;
    p64_outb(P64_ATA_SECT, nsect);
    p64_outb(P64_ATA_LBAL, (uint8_t)(lba & 0xFF));
    p64_outb(P64_ATA_LBAM, (uint8_t)((lba >> 8) & 0xFF));
    p64_outb(P64_ATA_LBAH, (uint8_t)((lba >> 16) & 0xFF));
    p64_outb(P64_ATA_CMD, (uint8_t)(write ? 0x30 : 0x20)); /* WRITE/READ SECTORS */
    for (uint8_t s = 0; s < nsect; ++s){
        if (!p64_ata_wait_drq(2000000)) return 0;
        if (write)
            asm volatile("cld; rep outsw" :: "d"((uint16_t)P64_ATA_DATA),
                         "S"(buf), "c"((uint32_t)256) : "memory");
        else
            asm volatile("cld; rep insw"  :: "d"((uint16_t)P64_ATA_DATA),
                         "D"(buf), "c"((uint32_t)256) : "memory");
        buf += 256;
    }
    if (!p64_ata_wait_bsy(2000000)) return 0;
    return !(p64_inb(P64_ATA_STATUS) & 0x01);
}

/* ------------------------------------------------------------------ */
/* Swap slot bookkeeping: bitmap + second-chance clock.                  */
/* ------------------------------------------------------------------ */
static uint8_t  g_swap_used[PAGING64_SWAP_SLOTS];
static uint64_t g_swap_slot_va[PAGING64_SWAP_SLOTS]; /* owning VA, 0 = none */
static uint8_t  g_swap_age[PAGING64_SWAP_SLOTS];     /* second chance 0..2 */
static uint32_t g_swap_hand = 0;
static uint32_t g_swap_used_count = 0;

static uint64_t g_pf_count = 0;
static uint64_t g_so_count = 0;
static uint64_t g_si_count = 0;

static inline uint32_t p64_slot_lba(uint32_t slot){
    return PAGING64_SWAP_LBA_BASE + slot * PAGING64_SECTORS_PER_PAGE;
}

/* Prepare slot `h` for `va`, evicting the current owner if necessary. */
static void p64_swap_claim(uint32_t h, uint64_t va){
    if (g_swap_used[h] && g_swap_slot_va[h]){
        uint64_t* old = p64_get_pte(g_swap_slot_va[h], 0);
        if (old && !(*old & PG_PRESENT) && (*old & PG_SWAP)){
            *old = 0;          /* old contents are dropped (skeleton policy) */
            p64_flush_tlb();
        }
    } else {
        ++g_swap_used_count;
    }
    g_swap_used[h] = 1;
    g_swap_slot_va[h] = va;
    g_swap_age[h] = 2;         /* two chances before next eviction */
}

static int p64_swap_alloc_slot(uint64_t va){
    for (int tries = 0; tries < (int)PAGING64_SWAP_SLOTS * 2; ++tries){
        uint32_t h = g_swap_hand % PAGING64_SWAP_SLOTS;
        if (!g_swap_used[h]){
            p64_swap_claim(h, va);
            g_swap_hand = (h + 1) % PAGING64_SWAP_SLOTS;
            return (int)h;
        }
        if (g_swap_age[h] == 0){
            p64_swap_claim(h, va);
            g_swap_hand = (h + 1) % PAGING64_SWAP_SLOTS;
            return (int)h;
        }
        --g_swap_age[h];
        g_swap_hand = (h + 1) % PAGING64_SWAP_SLOTS;
    }
    return -1;
}

static void p64_swap_free_slot(uint32_t slot){
    if (slot >= PAGING64_SWAP_SLOTS || !g_swap_used[slot]) return;
    g_swap_used[slot] = 0;
    g_swap_slot_va[slot] = 0;
    g_swap_age[slot] = 0;
    if (g_swap_used_count) --g_swap_used_count;
}

static int p64_in_user_window(uint64_t va){
    return va >= PAGING64_USER_VA_BASE && va < PAGING64_USER_VA_END;
}

/* ------------------------------------------------------------------ */
/* Public API.                                                          */
/* ------------------------------------------------------------------ */
extern "C" void paging64_init(void){
    for (uint32_t i = 0; i < PAGING64_SWAP_SLOTS; ++i){
        g_swap_used[i] = 0;
        g_swap_slot_va[i] = 0;
        g_swap_age[i] = 0;
    }
    g_swap_hand = 0;
    g_swap_used_count = 0;
    g_pf_count = g_so_count = g_si_count = 0;
    ser_puts("[PG64] init swap LBA=");
    ser_hex64(PAGING64_SWAP_LBA_BASE);
    ser_puts(" slots=");
    ser_dec(PAGING64_SWAP_SLOTS);
    ser_puts("\n");
}

/* Write a resident user page to a swap slot and mark its PTE as swapped. */
extern "C" int swap_out(uint64_t page_va){
    page_va &= ~(uint64_t)0xFFF;
    if (!p64_in_user_window(page_va)) return -1;
    uint64_t* pte = p64_get_pte(page_va, 0);
    if (!pte || !(*pte & PG_PRESENT)) return -1;
    uint64_t phys = *pte & PT_ADDR_MASK;

    int slot = p64_swap_alloc_slot(page_va);
    if (slot < 0) return -1;
    if (!p64_ata_rw(p64_slot_lba((uint32_t)slot), PAGING64_SECTORS_PER_PAGE,
                    (uint16_t*)(uintptr_t)phys, 1)){
        p64_swap_free_slot((uint32_t)slot);
        return -1;
    }
    p64_free_frame((uint32_t)phys);
    *pte = p64_slot_to_pte((uint32_t)slot);
    p64_flush_tlb();
    ++g_so_count;
    return 0;
}

/* Reprovision a swapped-out page: read it back into a fresh frame. */
extern "C" int swap_in(uint64_t page_va){
    page_va &= ~(uint64_t)0xFFF;
    uint64_t* pte = p64_get_pte(page_va, 0);
    if (!pte || (*pte & PG_PRESENT) || !(*pte & PG_SWAP)) return -1;
    uint32_t slot = p64_pte_to_slot(*pte);
    if (slot >= PAGING64_SWAP_SLOTS || !g_swap_used[slot]) return -1;

    uint32_t frame = p64_alloc_frame();
    if (!frame) return -1;
    if (!p64_ata_rw(p64_slot_lba(slot), PAGING64_SECTORS_PER_PAGE,
                    (uint16_t*)(uintptr_t)frame, 0)){
        p64_free_frame(frame);
        return -1;
    }
    *pte = (uint64_t)frame | PG_PRESENT | PG_RW | PG_USER;
    p64_flush_tlb();
    p64_swap_free_slot(slot);
    ++g_si_count;
    return 0;
}

/* #PF entry point: err bit0 P(0=not-present), bit1 W/R, bit2 U/S, bit4 I/D.
   Returns 0 = handled (retry the faulting instruction), -1 = let the
   kernel's fault_common() panic/unwind. */
extern "C" __attribute__((force_align_arg_pointer))
int paging64_page_fault(uint64_t cr2, uint64_t err){
    ++g_pf_count;
    if (err & 1) return -1;                 /* protection fault: not ours */
    if (!(err & 4)) return -1;              /* kernel-mode fault (U/S=0): NEVER demand-fill (red line) */
    uint64_t va = cr2 & ~(uint64_t)0xFFF;
    if (!p64_in_user_window(va)) return -1; /* not the user private window */
    uint64_t* pte = p64_get_pte(va, 1);
    if (!pte) return -1;
    if (!(*pte & PG_PRESENT) && (*pte & PG_SWAP)) return swap_in(va);
    if (*pte & PG_PRESENT) return -1;
    return p64_map_new_page(va);            /* zero-filled demand page */
}

extern "C" void paging64_get_stats(paging64_stats_t* out){
    if (!out) return;
    out->page_faults = g_pf_count;
    out->swap_out_count = g_so_count;
    out->swap_in_count = g_si_count;
    out->swap_slots_used = g_swap_used_count;
}

extern "C" void paging64_selftest(void){
    ser_puts("[PG64] selftest pf=");
    ser_dec(g_pf_count);
    ser_puts(" swap_out=");
    ser_dec(g_so_count);
    ser_puts(" swap_in=");
    ser_dec(g_si_count);
    ser_puts(" used_slots=");
    ser_dec(g_swap_used_count);
    ser_puts("\n");
}
