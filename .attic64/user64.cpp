// =====================================================================
//  user64.cpp  -  ring-3 (user mode) subsystem for the 64-bit kernel
// ---------------------------------------------------------------------
//  Long-mode user-mode support, deliberately self-contained:
//
//    * GDT user segments 0x38 (64-bit code, DPL3) / 0x40 (data, DPL3)
//      live in .attic64/entry64.asm.
//    * int 0x80 syscall gate (DPL3 interrupt gate) is installed by
//      kernel64.cpp::build_idt() pointing at sys64_entry (entry64.asm).
//    * TSS.RSP0 (the ring3 -> ring0 kernel stack) is patched here at
//      first use -- the TSS only had IST1 wired up before this file.
//    * The user address window is its OWN page-table subtree:
//      PML4[1] => VAs 0x8000000000..0x80001FFFFF (2 MiB).  Because it
//      does not share any intermediate table with the kernel identity
//      map (PML4[0]), every level can carry PG_USER without making any
//      kernel mapping user-accessible.  The kernel keeps CPL0 access to
//      user pages (supervisor may always touch U/S=1 pages).
//    * A user fault (#PF/#GP/#UD/... with saved CS RPL==3) is caught by
//      kernel64.cpp::fault_common() which calls user64_fault_exit() ->
//      longjmp back into user64_exec() -> the shell survives.  This is
//      the long-mode twin of the 32-bit kernel's sys_user_fault_exit.
//
//  Every kernel service used here is an existing extern "C" symbol
//  (kern_fs_read / kmalloc / pmm_alloc_page / pmm_free_page / gdt64_tss)
//  so tools/check_k64_undefined.sh keeps passing; serial output is done
//  directly through COM1 ports to avoid any signature coupling.
// =====================================================================
#include <stdint.h>
#include "smp64.h"

// ---------------------------------------------------------------------
//  Constants
// ---------------------------------------------------------------------
#define USER_PML4_SLOT   1u                    // PML4[1]: private subtree
#define USER_BASE64      0x8000000000ull       // first byte of the window
#define USER_LIMIT64     0x8000200000ull       // one past the last byte
#define USER_STACK_VA    0x80001FF000ull       // stack page (top of window)
#define USER_STACK_TOP   0x8000200000ull       // initial RSP (grows down)
#define BLOB_MAX         (64u * 1024u)

#define PG_PRESENT 0x1ull
#define PG_RW      0x2ull
#define PG_USER    0x4ull
#define PG_MASK    0x000FFFFFFFFFF000ull
#define PG_PS      0x80ull                 // 1 GiB / 2 MiB leaf
// W^X (agent: harden64): long-mode no-execute bit in the leaf PTE.  It is
// only ENFORCED while IA32_EFER.NXE=1 (kmain64 sets it at boot; the AP
// trampoline sets it for the APs).  With NXE=0 bit 63 is silently ignored,
// so a kernel that has not enabled NXE keeps working, it just loses the
// execute-disable guarantee.  Existing kernel PTEs only ever set bits 0-2
// (+PS/PCD in the boot tables), so enabling NXE cannot mark any kernel
// page non-executable by accident.
#define PG_NX      0x8000000000000000ull
// Leaf permission policies for the user window:
//   * CODE: P|U only -- RW cleared (ring-3 stores #PF: the W half of W^X)
//     and NX cleared (the page is executable).  Ring-3 reads still work.
//     Kernel-side stores through the window (the blob copy in probe64) are
//     CPL0 writes, which bypass RW while CR0.WP=0 (the kernel never sets
//     WP), so loading the blob still works.
//   * DATA: P|RW|U|NX -- writable, never executable (zero-filled .bss /
//     heap pages and the stack page).  A ring-3 instruction fetch from one
//     of these #PFs exactly like a write to a code page does.
#define LEAF_CODE  (PG_PRESENT | PG_USER)
#define LEAF_DATA  (PG_PRESENT | PG_RW | PG_USER | PG_NX)

#define SEL_USER_CODE 0x3B                     // 0x38 | RPL3
#define SEL_USER_DATA 0x43                     // 0x40 | RPL3

// Syscall numbers (int 0x80, rax = nr, rdi/rsi/rdx = args)
#define SYS64_EXIT   1
#define SYS64_WRITE  4
#define SYS64_GETPID 20
#define SYS64_YIELD  21
// Process syscalls (procsys64):
#define SYS64_FORK   50
#define SYS64_WAIT   51
#define SYS64_EXEC   52

// ---------------------------------------------------------------------
//  Self-contained COM1 output
// ---------------------------------------------------------------------
static inline void u64_outb(uint16_t p, uint8_t v){
    __asm__ __volatile__("outb %0,%1" :: "a"(v), "Nd"(p));
}
static void u64_serial(const char* s){
    for (; *s; ++s){
        uint8_t ls;
        for (int i = 0; i < 20000; i++){
            __asm__ __volatile__("inb %1,%0" : "=a"(ls) : "Nd"((uint16_t)0x3FD));
            if (ls & 0x20) break;              // THR empty
        }
        u64_outb(0x3F8, (uint8_t)*s);
    }
}
static void u64_hex(uint64_t v){
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++){
        int nib = (int)((v >> ((15 - i) * 4)) & 0xF);
        b[2 + i] = (char)(nib < 10 ? '0' + nib : 'A' + nib - 10);
    }
    b[18] = 0;
    u64_serial(b);
}
static void u64_dec(uint64_t v){
    char b[21];
    int i = 20;
    b[i] = 0;
    if (!v) b[--i] = '0';
    while (v){ b[--i] = (char)('0' + (v % 10)); v /= 10; }
    u64_serial(&b[i]);
}

// ---------------------------------------------------------------------
//  Kernel services (all existing extern "C" definitions)
// ---------------------------------------------------------------------
extern "C" int      kern_fs_read(const char* name, unsigned char* buf, int bufsize);
extern "C" void*    kmalloc(uint32_t size);
extern "C" uint32_t pmm_alloc_page(void);
extern "C" void     pmm_free_page(uint32_t pa);
extern "C" uint8_t  gdt64_tss[];              // entry64.asm .data (TSS base)

// ---------------------------------------------------------------------
//  setjmp/longjmp (64-bit) -- implemented in entry64.asm
// ---------------------------------------------------------------------
struct UCtx { uint64_t rbx, rsp, rbp, r12, r13, r14, r15, ret; };
extern "C" int  setjmp64_asm(UCtx* ctx) __attribute__((returns_twice));
extern "C" void longjmp64_asm(UCtx* ctx, int val) __attribute__((noreturn));

// ---------------------------------------------------------------------
//  State
// ---------------------------------------------------------------------
// P2c: the unwind target is now a small STACK of contexts.  The desktop
// shell is resident in ring 3 while the compositor runs, and its PKG_RUN
// syscall runs a nested payload TO COMPLETION from inside the shell's own
// tick -- a nested user64_exec().  One shared jmp_buf would be overwritten
// by the nested setjmp, and the shell's next exit/fault would unwind into
// the stale inner context.  Slots follow strict LIFO discipline (see
// user64_exec); EXIT and faults always unwind the INNERMOST one.
#define UCTX_MAX 4
static inline int u64_cpu(void);    // defined below, used by the setters
// Stage 5: every one of these used to be process-global.  With two CPUs in
// ring 3, an AP's SYS_EXIT could unwind the BSP's setjmp stack and its
// TSS.RSP0 could overwrite the BSP's kernel stack.  Index them all by the
// logical CPU id, which cpu_index() derives from the LOCAL APIC id (never
// from the racy global g_my_cpu).
static UCtx      g_uctx[MAX_CPUS][UCTX_MAX]; // unwind targets per CPU
static int       g_uctx_sp[MAX_CPUS];        // next free slot per CPU
static long      g_exit_code[MAX_CPUS];
static int       g_u64_init[MAX_CPUS];

// Stage 5 AP execution: proof counters and a private kernel stack for the
// AP's own scheduler loop.  RSP0 must stay free for ring3 -> ring0 traps,
// so ap_main() cannot keep running on the stack the CPU loads on a syscall.
// These are incremented on the CPU that actually executes the ring switch
// / SYS_EXIT, which makes "AP ran the payload" observable from the BSP.
static uint64_t  g_ring3_entries[MAX_CPUS];
static uint64_t  g_sys_exits[MAX_CPUS];
static uint64_t  g_ap_main_stack[MAX_CPUS];
// P2c: the resident shell exits (rc=0) EVERY frame; the "[usys64] exit
// code 0" line that a normal payload prints once would flood COM1 at
// frame rate.  The shell tick glue toggles this around each tick.
static int       g_exit_quiet[MAX_CPUS];
extern "C" void user64_set_exit_quiet(int q){ g_exit_quiet[u64_cpu()] = q; }

// P2d (scheduler): exit MODE of the payload currently running.  0 = the
// SYS_EXIT is a REAL exit (probe / foreground `pkgs run` / the shell's
// per-frame tick).  1 = the payload is a SCHEDULER process: SYS_EXIT
// means "tick done, keep me resident" and unwinds with the YIELD context
// value (2) instead of recording an exit code.  Per CPU so an AP tick can
// never change the semantics of a syscall running on the BSP.
static int       g_exit_mode[MAX_CPUS];
extern "C" void user64_set_exit_mode(int m){ g_exit_mode[u64_cpu()] = m ? 1 : 0; }

// Local CPU index, validated before it indexes any of the arrays above.
// cpu_index() already falls back to 0 when SMP is off; keep the guard here
// so a bogus LAPIC id can never turn into an out-of-bounds store.
static inline int u64_cpu(void){
    int c = cpu_index();
    return (c >= 0 && c < MAX_CPUS) ? c : 0;
}

#define USER64_TSS_STRIDE 112       // matches TSS64_STRIDE in entry64.asm

// ---------------------------------------------------------------------
//  Page-table walking: map/unmap one 4 KiB page inside the user subtree
// ---------------------------------------------------------------------
static inline uint64_t u64_cr3(void){
    uint64_t v;
    __asm__ __volatile__("mov %%cr3,%0" : "=r"(v));
    return v;
}
static void tlb_flush_all(void){
    uint64_t c = u64_cr3();
    // AT&T operand order is `mov src, dst`.  Writing this as
    // "mov %%cr3,%0" only READS cr3 into a register and flushes nothing,
    // which is how a whole round of ring-3 testing ended up executing the
    // previous payload's code: the page tables were right, the data cache
    // saw the new pages because the copy itself faulted them in, but the
    // instruction TLB kept translating 0x8000000000 to the old frame.
    __asm__ __volatile__("mov %0, %%cr3" :: "r"(c) : "memory");
}

// Physical frames for resident spaces come from the PMM; the ceiling is
// probed at boot (kernel64.cpp pmm_init -> pmm_low_frame_ceiling): RAM
// top capped at 128 MiB.  The long-mode identity map covers VA 0..1 GiB
// with a single 1 GiB page, so anything below the real RAM top is
// reachable -- the old hard 32 MiB ceiling starved the P2d scheduler
// (kernel image + 16 MiB heap + lmboot + GUI double buffers leave under
// 1 MiB below 32 MiB; a monitor payload needs ~470 KiB of BSS).  Frames
// above the ceiling are freed again instead of being leaked.
extern "C" uint32_t pmm_low_frame_ceiling(void);
static uint64_t alloc_low_frame(void){
    const uint32_t ceiling = pmm_low_frame_ceiling();
    for (int t = 0; t < 512; t++){
        uint32_t pa = pmm_alloc_page();
        if (!pa) return 0;
        if (pa < ceiling) return (uint64_t)pa;
        pmm_free_page(pa);
    }
    return 0;
}

// Get (allocating + zeroing if needed) the next-level table.  User bits
// are set at every level: the effective U/S permission is the AND of the
// whole walk, and these tables are PRIVATE to the user subtree.
static uint64_t* next_level(uint64_t* tbl, int idx, uint64_t flags){
    if (!(tbl[idx] & PG_PRESENT)){
        uint64_t pa = alloc_low_frame();
        if (!pa) return 0;
        uint64_t* z = (uint64_t*)pa;       // identity-reachable (< 32 MiB)
        for (int i = 0; i < 512; i++) z[i] = 0;
        tbl[idx] = pa | flags;
    }
    return (uint64_t*)(tbl[idx] & 0x000FFFFFFFFFF000ull);
}

// Map one 4 KiB page inside the user subtree rooted at `root`.  `leaf` is
// the leaf-PTE permission set (LEAF_CODE / LEAF_DATA, W^X policy).  The
// INTERMEDIATE levels stay P|RW|U on purpose: NX and RW on a non-leaf entry
// would apply to the whole subtree below it, and code/data pages share
// those tables.
static int map_in(uint64_t* root, uint64_t va, uint64_t pa, uint64_t leaf){
    uint64_t f = PG_PRESENT | PG_RW | PG_USER;
    uint64_t* pdpt = next_level(root, (int)((va >> 39) & 511), f);
    if (!pdpt) return -1;
    uint64_t* pd = next_level(pdpt, (int)((va >> 30) & 511), f);
    if (!pd) return -1;
    uint64_t* pt = next_level(pd, (int)((va >> 21) & 511), f);
    if (!pt) return -1;
    pt[(va >> 12) & 511] = pa | leaf;
    __asm__ __volatile__("invlpg (%0)" :: "r"(va) : "memory");
    return 0;
}

// Translate one page inside `root`; 1 if present and user-accessible.
static int mapped_in(uint64_t* root, uint64_t va){
    uint64_t e = root[(va >> 39) & 511u];
    if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
    uint64_t* pdpt = (uint64_t*)(e & PG_MASK);
    e = pdpt[(va >> 30) & 511u];
    if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
    if (e & PG_PS) return 1;
    uint64_t* pd = (uint64_t*)(e & PG_MASK);
    e = pd[(va >> 21) & 511u];
    if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
    if (e & PG_PS) return 1;
    uint64_t* pt = (uint64_t*)(e & PG_MASK);
    e = pt[(va >> 12) & 511u];
    return (e & (PG_PRESENT | PG_USER)) == (PG_PRESENT | PG_USER);
}

// Convenience: the CURRENT address space (used by the syscall path, which
// always runs on the calling process' CR3).
static inline uint64_t* cur_root(void){ return (uint64_t*)(u64_cr3() & PG_MASK); }


// Is [va, va+len) fully backed by PRESENT + USER pages?
//
// A plain range compare against USER_BASE64..USER_LIMIT64 is NOT enough:
// the window is 2 MiB but probe64 maps only the blob's own pages plus one
// stack page, so most of the range has no page behind it.  If a syscall
// accepted such a pointer and the kernel then dereferenced it, the fault
// would be a SUPERVISOR #PF -- not the ring-3 unwind path -- and the
// machine would park.  Walking the user subtree costs a few memory reads
// and moves that failure into a clean -EFAULT.
static int user_range_mapped(uint64_t va, uint64_t len){
    if (!len) return 1;
    if (va < USER_BASE64) return 0;
    uint64_t end = va + len;
    if (end < va || end > USER_LIMIT64) return 0;   // wrap or past window

    uint64_t* pml4 = cur_root();
    const uint64_t PG_PS_LOCAL = 0x80ull;          // 1 GiB / 2 MiB leaf
    for (uint64_t p = va & ~0xFFFull; p < end; p += 4096ull){
        uint64_t e = pml4[(p >> 39) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
        uint64_t* pdpt = (uint64_t*)(e & PG_MASK);
        e = pdpt[(p >> 30) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
        if (e & PG_PS_LOCAL) continue;
        uint64_t* pd = (uint64_t*)(e & PG_MASK);
        e = pd[(p >> 21) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
        if (e & PG_PS_LOCAL) continue;
        uint64_t* pt = (uint64_t*)(e & PG_MASK);
        e = pt[(p >> 12) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------
//  Per-process address spaces
// ---------------------------------------------------------------------
//  A space is one PML4 whose slot 0 is the KERNEL identity subtree (shared,
//  U/S=0, so the kernel keeps full reach while running on this CR3) and
//  whose slot 1 is private.  Because slot 0 is shared by pointer rather
//  than copied, switching CR3 costs nothing but a TLB flush and the kernel
//  can keep running -- stack, heap, IDT, GDT, TSS.RSP0 and the framebuffer
//  all live under PML4[0].
//
//  This is what makes two user programs mutually invisible: previously the
//  user window lived in the single kernel CR3, so "isolation" only meant
//  "the pages happen to be mapped right now".
struct USpace {
    uint64_t* pml4;
    uint64_t  cr3;
};

static uint64_t* g_kroot = 0;          // the kernel's own PML4 (slot 0 source)

static int space_create(USpace* s){
    if (!s) return -1;
    s->pml4 = 0; s->cr3 = 0;
    if (!g_kroot) g_kroot = cur_root();
    uint64_t pa = alloc_low_frame();
    if (!pa) return -1;
    uint64_t* p = (uint64_t*)pa;
    // Copy the ENTIRE kernel PML4 so that the process, when it runs in ring 3
    // and traps into ring 0 (syscall, fault, interrupt), can still reach the
    // kernel's high-half mappings (kernel text, data, stacks, device MMIO).
    // Previously only index 0 was copied (the identity map), so a process's
    // CR3 had no valid high-half entries → the first interrupt taken while the
    // process was current would page-fault on the kernel stack address.
    for (int i = 0; i < 512; i++) p[i] = g_kroot[i];
    // But the user subtree (PML4[1]) must be PRIVATE per process, not shared.
    // Clear it here; user64_res_map() will build a fresh one for this slot.
    p[1] = 0;
    s->pml4 = p;
    s->cr3  = pa;
    return 0;
}

static void space_switch(uint64_t cr3){
    __asm__ __volatile__("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

// Free everything a space owns: every frame under PML4[1] plus the
// intermediate tables plus the PML4 itself.  PML4[0] is shared and is
// never touched here.
static void space_destroy(USpace* s){
    if (!s || !s->pml4) return;
    uint64_t e = s->pml4[1];
    if ((e & PG_PRESENT) && !(e & PG_PS)){
        uint64_t* pdpt = (uint64_t*)(e & PG_MASK);
        for (int i = 0; i < 512; i++){
            uint64_t e1 = pdpt[i];
            if (!(e1 & PG_PRESENT)) continue;
            if (e1 & PG_PS){ pmm_free_page((uint32_t)(e1 & PG_MASK)); continue; }
            uint64_t* pd = (uint64_t*)(e1 & PG_MASK);
            for (int j = 0; j < 512; j++){
                uint64_t e2 = pd[j];
                if (!(e2 & PG_PRESENT)) continue;
                if (e2 & PG_PS){ pmm_free_page((uint32_t)(e2 & PG_MASK)); continue; }
                uint64_t* pt = (uint64_t*)(e2 & PG_MASK);
                for (int k = 0; k < 512; k++){
                    uint64_t e3 = pt[k];
                    if (e3 & PG_PRESENT) pmm_free_page((uint32_t)(e3 & PG_MASK));
                }
                pmm_free_page((uint32_t)(e2 & PG_MASK));
            }
            pmm_free_page((uint32_t)(e1 & PG_MASK));
        }
        pmm_free_page((uint32_t)(e & PG_MASK));
    }
    pmm_free_page((uint32_t)s->cr3);
    s->pml4 = 0; s->cr3 = 0;
}

// ---------------------------------------------------------------------
//  Fork support: deep-copy a USpace (page tables + data pages).
//  Returns 0 on success, -1 on OOM.  Both src and dst must be valid
//  USpace objects (src already populated, dst zeroed).  The copy runs
//  with dst CR3 active so writes land in the new address space.
// ---------------------------------------------------------------------
static int space_copy(USpace* dst, USpace* src){
    if (!dst || !src) return -1;
    if (!src->pml4) return -1;
    if (space_create(dst) != 0) return -1;

    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(dst->cr3);

    // Walk src's user subtree (PML4[1]) and replicate every present leaf.
    // We must preserve the exact leaf PTE flags (W^X: LEAF_CODE vs LEAF_DATA)
    // so that code pages stay executable and data pages stay NX.
    uint64_t src_e = src->pml4[1];
    if ((src_e & PG_PRESENT) && !(src_e & PG_PS)){
        uint64_t* src_pdpt = (uint64_t*)(src_e & PG_MASK);
        uint64_t* dst_pdpt = next_level(dst->pml4, 1, PG_PRESENT | PG_RW | PG_USER);
        if (!dst_pdpt){ space_switch(kernel_cr3); space_destroy(dst); return -1; }

        for (int i = 0; i < 512; i++){
            uint64_t src_e1 = src_pdpt[i];
            if (!(src_e1 & PG_PRESENT)) continue;
            if (src_e1 & PG_PS){ space_switch(kernel_cr3); space_destroy(dst); return -1; } // no 2MiB in user window

            uint64_t* src_pd = (uint64_t*)(src_e1 & PG_MASK);
            uint64_t* dst_pd = next_level(dst_pdpt, i, PG_PRESENT | PG_RW | PG_USER);
            if (!dst_pd){ space_switch(kernel_cr3); space_destroy(dst); return -1; }

            for (int j = 0; j < 512; j++){
                uint64_t src_e2 = src_pd[j];
                if (!(src_e2 & PG_PRESENT)) continue;
                if (src_e2 & PG_PS){ space_switch(kernel_cr3); space_destroy(dst); return -1; }

                uint64_t* src_pt = (uint64_t*)(src_e2 & PG_MASK);
                uint64_t* dst_pt = next_level(dst_pd, j, PG_PRESENT | PG_RW | PG_USER);
                if (!dst_pt){ space_switch(kernel_cr3); space_destroy(dst); return -1; }

                for (int k = 0; k < 512; k++){
                    uint64_t src_e3 = src_pt[k];
                    if (!(src_e3 & PG_PRESENT)) continue;
                    if (src_e3 & PG_PS){ space_switch(kernel_cr3); space_destroy(dst); return -1; }

                    uint64_t src_pa = src_e3 & PG_MASK;
                    uint64_t leaf_flags = src_e3 & 0xFFFull;  // preserve W^X flags

                    // Check if page content is all zeros (zero page / .bss / heap)
                    // If so, leave child PTE not-present; demand paging will zero-fill on first access.
                    uint8_t* src_ptr = (uint8_t*)(uintptr_t)src_pa;
                    bool is_zero_page = true;
                    for (int b = 0; b < 4096; b++){
                        if (src_ptr[b] != 0){ is_zero_page = false; break; }
                    }

                    if (is_zero_page){
                        // Zero page: leave child PTE not-present (0).
                        // First access will #PF -> paging64_page_fault -> zero-fill with LEAF_DATA.
                        uint64_t* dst_pt = next_level(dst_pd, j, PG_PRESENT | PG_RW | PG_USER);
                        if (!dst_pt){ space_switch(kernel_cr3); space_destroy(dst); return -1; }
                        dst_pt[k] = 0;  // not present
                        continue;
                    }

                    // Mask leaf_flags to permission bits only (drop A/D/PAT bits)
                    uint64_t perm_flags = leaf_flags & 0xFFFull;

                    // Non-zero page: allocate fresh frame and copy
                    uint64_t dst_pa = alloc_low_frame();
                    if (!dst_pa){ space_switch(kernel_cr3); space_destroy(dst); return -1; }

                    // Map in the child's page tables with permission flags only
                    uint64_t page_va = USER_BASE64 | (((uint64_t)i << 30) | ((uint64_t)j << 21) | ((uint64_t)k << 12));
                    if (map_in(dst->pml4, page_va, dst_pa, perm_flags) != 0){
                        pmm_free_page((uint32_t)dst_pa);
                        space_switch(kernel_cr3); space_destroy(dst); return -1;
                    }

                    // Copy page content via identity mapping (CPL0 writes bypass RW)
                    uint8_t* dst_ptr = (uint8_t*)(uintptr_t)dst_pa;
                    for (int b = 0; b < 4096; b++) dst_ptr[b] = src_ptr[b];
                }
            }
        }
    }

    // Also copy the stack page (USER_STACK_VA)
    // It's always LEAF_DATA. Check if present in src and replicate.
    if (mapped_in(src->pml4, USER_STACK_VA)){
        uint64_t src_pa = 0;
        // Walk to get the PA
        uint64_t e = src->pml4[1];
        uint64_t* pdpt = (uint64_t*)(e & PG_MASK);
        e = pdpt[(USER_STACK_VA >> 30) & 511];
        uint64_t* pd = (uint64_t*)(e & PG_MASK);
        e = pd[(USER_STACK_VA >> 21) & 511];
        uint64_t* pt = (uint64_t*)(e & PG_MASK);
        src_pa = pt[(USER_STACK_VA >> 12) & 511] & PG_MASK;

        uint64_t dst_pa = alloc_low_frame();
        if (!dst_pa){ space_switch(kernel_cr3); space_destroy(dst); return -1; }
        if (map_in(dst->pml4, USER_STACK_VA, dst_pa, LEAF_DATA) != 0){
            pmm_free_page((uint32_t)dst_pa);
            space_switch(kernel_cr3); space_destroy(dst); return -1;
        }
        uint8_t* src_ptr = (uint8_t*)(uintptr_t)src_pa;
        uint8_t* dst_ptr = (uint8_t*)(uintptr_t)dst_pa;
        for (int b = 0; b < 4096; b++) dst_ptr[b] = src_ptr[b];
    }

    space_switch(kernel_cr3);
    tlb_flush_all();
    return 0;
}

// ---------------------------------------------------------------------
//  Lazy init: TSS.RSP0 (the ring-transition kernel stack), now PER CPU.
// ---------------------------------------------------------------------
static uint64_t g_kstack_top[MAX_CPUS];       // default RSP0 stack per CPU
static uint64_t g_shell_kstack_top[MAX_CPUS]; // shell tick stack per CPU

static uint64_t u64_alloc_kstack(void){
    uint8_t* st = (uint8_t*)kmalloc(16384);
    return st ? (((uint64_t)(uintptr_t)st + 16384) & ~15ull) : 0;
}

extern "C" void user64_init_cpu(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    // Only latch success.  An early call before heap_init() must not burn
    // the flag: a later call has to be able to allocate the stacks.
    if (g_u64_init[cpu] && g_kstack_top[cpu]) return;

    // Allocate every CPU's stacks on the FIRST call that has a heap.  An AP arrives
    // on a 4 KiB trampoline stack with interrupts already enabled; making
    // it enter kmalloc would put a second allocator caller on a stack that
    // was never sized for it.  Heap, not .bss: 8 CPUs x 2 x 16 KiB would
    // push .bss over HEAP_START (a real failure from the IPI-stack work).
    if (!g_kstack_top[0]){
        int allocated = 0;
        for (int c = 0; c < MAX_CPUS; c++){
            g_kstack_top[c]       = u64_alloc_kstack();
            g_shell_kstack_top[c] = u64_alloc_kstack();
            g_ap_main_stack[c]    = u64_alloc_kstack();
            if (g_kstack_top[c]) allocated++;
        }
        u64_serial("[user64] per-CPU RSP0 stacks=");
        u64_dec((uint64_t)allocated);
        u64_serial("/"); u64_dec(MAX_CPUS); u64_serial("\n");
        if (!allocated) return;         // heap still not up; retry later
    }

    if (g_kstack_top[cpu]){
        g_u64_init[cpu] = 1;
        // Architectural RSP0 lives at TSS base + 4 (see the layout note in
        // entry64.asm and the IST1 note in kernel64.cpp::fault_ist_setup).
        *(uint64_t*)(gdt64_tss + cpu * USER64_TSS_STRIDE + 4) = g_kstack_top[cpu];
        u64_serial("[user64] cpu"); u64_dec((uint64_t)cpu);
        u64_serial(" TSS.RSP0 = "); u64_hex(g_kstack_top[cpu]);
        u64_serial(" (ring3 kernel stack)\n");
    } else {
        u64_serial("[user64] WARN: no RSP0 stack for cpu");
        u64_dec((uint64_t)cpu); u64_serial("\n");
    }
}

extern "C" void user64_init(void){ user64_init_cpu(u64_cpu()); }

// Stack the AP switches to BEFORE it starts ticking processes.  RSP0 stays
// the per-CPU trap stack; reusing it here would let the next syscall from
// ring3 overwrite ap_sched_loop's own frames.
extern "C" uint64_t user64_ap_stack_top(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    return g_ap_main_stack[cpu];
}

extern "C" uint64_t user64_ring3_entries(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    return g_ring3_entries[cpu];
}
extern "C" uint64_t user64_sys_exits(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    return g_sys_exits[cpu];
}

extern "C" void user64_shell_set_tss_rsp0(void){
    const int cpu = u64_cpu();
    if (!g_shell_kstack_top[cpu]) user64_init();
    if (!g_shell_kstack_top[cpu]) return;
    *(uint64_t*)(gdt64_tss + cpu * USER64_TSS_STRIDE + 4) =
        g_shell_kstack_top[cpu];
}

extern "C" void user64_set_tss_rsp0(uint64_t kstack_top){
    const int cpu = u64_cpu();
    *(uint64_t*)(gdt64_tss + cpu * USER64_TSS_STRIDE + 4) = kstack_top;
}

// Diagnostics consumed by the IPI dispatcher / smpstat.  Reading the TSS
// itself (rather than the cached top) shows the CURRENT RSP0, including a
// scheduled process's stack installed by user64_set_tss_rsp0().
extern "C" int user64_debug_cpu(void){ return u64_cpu(); }
extern "C" int user64_debug_ctxsp(void){
    const int cpu = u64_cpu();
    return g_uctx_sp[cpu];
}
extern "C" uint64_t user64_rsp0_of(int cpu){
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    return *(uint64_t*)(gdt64_tss + cpu * USER64_TSS_STRIDE + 4);
}

// Package syscall segment handler (src/pkg/pkgexec.cpp).  Borrowed
// integration: per channel M-021 the package side asked for exactly this
// hook; the Stage 22 owner was busy with the D0-D4 compat work, so the
// package session landed the three lines itself.  The gate, Sys64Regs,
// core numbers and every other line in this file remain untouched.
extern "C" int64_t pkg_syscall(uint64_t nr, uint64_t a0, uint64_t a1,
                               uint64_t a2);
// COM1 is shared with the BSP console.  A payload on an AP must take the
// same lock as serial_puts(), otherwise its bytes interleave with `[sh] done`.
extern "C" void serial_lock_acquire(void);
extern "C" void serial_lock_release(void);

// ---------------------------------------------------------------------
//  sys64_dispatch -- C side of the int 0x80 stub
// ---------------------------------------------------------------------
struct Sys64Regs {                    // built by sys64_entry (entry64.asm)
    // The stub pushes rax first, and push walks DOWN the stack, so the
    // first-pushed register lands at the HIGHEST address.  Field order
    // here is therefore low->high memory, i.e. the reverse of the push
    // order: r15 first, rax last.  Getting this backwards is silent and
    // fatal -- every syscall would read the syscall number out of r15
    // (obs: "unknown syscall 4128", i.e. the byte count left there by
    // the loader) and take its arguments from the wrong registers.
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rdi, rsi, rbp, rbx, rdx, rcx, rax;
    uint64_t rip, cs, rflags, rsp, ss; // CPU frame (informational)
};

// ---------------------------------------------------------------------
//  Resident process table (procsys64 fork/wait support).
//  Must be declared before sys64_dispatch because the fork/wait syscalls
//  access these variables directly.
// ---------------------------------------------------------------------
#define RES_MAX 12
static USpace g_res_sp[RES_MAX];
static int    g_res_live[RES_MAX];
static int    g_res_exit_code[RES_MAX];
static uint8_t g_res_state[RES_MAX];  // 0=free, 1=live, 2=exited, 3=reaped

// Forward declarations for syscalls
extern "C" int user64_res_alloc(void);
extern "C" void user64_res_free(int slot);
extern "C" long user64_res_tick(int slot);

extern "C" void sys64_dispatch(Sys64Regs* r){
    const int cpu = u64_cpu();   // syscall unwinds THIS CPU's exec stack
    switch (r->rax){
    case SYS64_EXIT:
        // Proof that a payload reached a syscall ON THIS CPU.  A CPU that
        // never ran ring3 stays at zero even if the BSP ticks everything.
        g_sys_exits[cpu]++;
        // Scheduled process (P2d): SYS_EXIT is a YIELD -- the tick is
        // over, the process stays resident.  Unwind with context value 2
        // and leave g_exit_code untouched (the scheduler distinguishes
        // yield (rc == -2) from a real exit by exactly this sentinel).
        if (g_exit_mode[cpu]){
            longjmp64_asm(&g_uctx[cpu][g_uctx_sp[cpu] - 1], 2);
            /* not reached */
        }
        g_exit_code[cpu] = (long)r->rdi;
        if (!g_exit_quiet[cpu]){
            u64_serial("\n[usys64] exit code ");
            u64_dec((uint64_t)g_exit_code[cpu]);
            u64_serial("\n");
        }
        // unwind the innermost exec level (shell tick nesting, P2c)
        longjmp64_asm(&g_uctx[cpu][g_uctx_sp[cpu] - 1], 1);
        /* not reached */

    case SYS64_WRITE: {
        uint64_t fd   = r->rdi;
        uint64_t ubuf = r->rsi;
        uint64_t cnt  = r->rdx;
        // Bad syscall pointers must be REFUSED here, not fault: anything
        // outside the mapped user window returns -EFAULT (-1).
        if (fd != 1 && fd != 2){
            r->rax = (uint64_t)-1;
            u64_serial("[usys64] write: bad fd refused\n");
            return;
        }
        if (ubuf < USER_BASE64 || ubuf + cnt > USER_LIMIT64 || cnt > 4096){
            r->rax = (uint64_t)-1;
            u64_serial("[usys64] write: bad user pointer refused (buf=");
            u64_hex(ubuf);
            u64_serial(" count=");
            u64_dec(cnt);
            u64_serial(")\n");
            return;
        }
        // Range is inside the window -- but that only proves the ADDRESS
        // is plausible, not that a page is really there.  Walk the user
        // subtree so an in-window unmapped buffer is refused here instead
        // of faulting inside the kernel below.
        if (!user_range_mapped(ubuf, cnt)){
            r->rax = (uint64_t)-1;
            u64_serial("[usys64] write: unmapped user buffer refused (buf=");
            u64_hex(ubuf);
            u64_serial(" count=");
            u64_dec(cnt);
            u64_serial(")\n");
            return;
        }
        const char* p = (const char*)ubuf;
        serial_lock_acquire();
        for (uint64_t i = 0; i < cnt; i++){
            uint8_t ls;
            for (int w = 0; w < 20000; w++){
                __asm__ __volatile__("inb %1,%0" : "=a"(ls) : "Nd"((uint16_t)0x3FD));
                if (ls & 0x20) break;
            }
            u64_outb(0x3F8, (uint8_t)p[i]);
        }
        serial_lock_release();
        r->rax = cnt;
        return;
    }

    case SYS64_GETPID:
        r->rax = 4242;                  // stable marker value for tests
        return;

    case SYS64_YIELD:
        // Explicit yield from a ring-3 process.  In preemptive mode this
        // immediately gives up the rest of the time slice; in cooperative
        // mode it returns -2 so the scheduler treats it as a yield.
        longjmp64_asm(&g_uctx[u64_cpu()][g_uctx_sp[u64_cpu()] - 1], 2);
        /* not reached */

    case SYS64_FORK: {
        // Fork (Phase 1 serial execution model):
        // 1. Allocate child slot and copy CURRENT address space (page tables + data).
        // 2. Allocate a kernel stack for the child.
        // 3. Copy parent's Sys64Regs (on TSS.RSP0 stack) to child's kernel stack, set rax=0.
        // 4. Push a setjmp context for the child into g_uctx.
        // 5. Switch to child CR3 and child RSP0, then iretq to user mode with child's regs.
        // 6. Child runs to completion; its SYS_EXIT longjmps back to our setjmp (v=1).
        // 7. We capture child's exit code, restore parent CR3/RSP0, return child_slot to parent.
        const int cpu = u64_cpu();
        int child_slot = user64_res_alloc();
        if (child_slot < 0){
            r->rax = (uint64_t)-12;  // -ENOMEM
            return;
        }
        uint64_t cur_cr3 = u64_cr3();
        uint64_t* cur_pml4 = (uint64_t*)(cur_cr3 & PG_MASK);
        // Create a temporary USpace pointing to current PML4 for copying
        USpace tmp_src = { cur_pml4, cur_cr3 };
        if (space_copy(&g_res_sp[child_slot], &tmp_src) != 0){
            user64_res_free(child_slot);
            r->rax = (uint64_t)-12;  // -ENOMEM
            return;
        }
        // Allocate child kernel stack
        uint64_t child_kstack = u64_alloc_kstack();
        if (!child_kstack){
            user64_res_free(child_slot);
            r->rax = (uint64_t)-12;
            return;
        }
        // Copy parent's Sys64Regs to child stack, set rax=0 (child return value)
        Sys64Regs* child_regs = (Sys64Regs*)(child_kstack - sizeof(Sys64Regs));
        *child_regs = *r;
        child_regs->rax = 0;
        // Push a setjmp frame for child into g_uctx
        if (g_uctx_sp[cpu] >= UCTX_MAX){
            pmm_free_page((uint32_t)(child_kstack & PG_MASK));
            user64_res_free(child_slot);
            r->rax = (uint64_t)-11;  // -EAGAIN (nesting overflow)
            return;
        }
        UCtx child_uctx;
        int v = setjmp64_asm(&child_uctx);
        if (v == 0){
            // First time: install child's uctx, switch to child CR3/RSP0, iretq to user mode
            g_uctx[cpu][g_uctx_sp[cpu]] = child_uctx;
            g_uctx_sp[cpu]++;
            u64_serial("[fork] switching to child CR3\n");
            space_switch(g_res_sp[child_slot].cr3);
            user64_set_tss_rsp0(child_kstack);
            // The user iret frame is on the KERNEL stack ABOVE Sys64Regs (at r+160).
            // Sys64Regs layout: r15..rax (15 regs = 120 bytes), then CPU frame space (5 regs = 40 bytes).
            // The CPU's actual iret frame is at &r->r15 + 15 = r + 120 bytes.
            uint64_t* iret_src = (uint64_t*)((uint8_t*)r + sizeof(Sys64Regs) - 40);
            uint64_t user_ss  = iret_src[0];
            uint64_t user_rsp = iret_src[1];
            uint64_t user_rflags = iret_src[2];
            uint64_t user_cs  = iret_src[3];
            uint64_t user_rip = iret_src[4];
            // Build child stack frame on child_kstack:
            // [high addr] iret frame: ss, rsp, rflags, cs, rip
            //              Sys64Regs: r15..rax (15 regs)
            // [low addr]  rsp points here (child_regs_stack)
            uint64_t* iret_frame = (uint64_t*)(child_kstack - 40);  // 5*8=40
            iret_frame[0] = user_ss;
            iret_frame[1] = user_rsp;
            iret_frame[2] = user_rflags | 0x2;  // ensure reserved bit 1
            iret_frame[3] = user_cs;
            iret_frame[4] = user_rip;
            // child_regs just below iret_frame
            Sys64Regs* child_regs_stack = (Sys64Regs*)((uint8_t*)iret_frame - sizeof(Sys64Regs));
            *child_regs_stack = *r;  // copy all regs including kernel ones (child will use user iret frame)
            child_regs_stack->rax = 0;  // fork returns 0 in child
            // Switch to child stack and iretq
            __asm__ __volatile__(
                "mov %0, %%rsp\n"        // rsp = child_regs_stack
                "popq %%r15\n"
                "popq %%r14\n"
                "popq %%r13\n"
                "popq %%r12\n"
                "popq %%r11\n"
                "popq %%r10\n"
                "popq %%r9\n"
                "popq %%r8\n"
                "popq %%rdi\n"
                "popq %%rsi\n"
                "popq %%rbp\n"
                "popq %%rbx\n"
                "popq %%rdx\n"
                "popq %%rcx\n"
                "popq %%rax\n"
                "iretq\n"
                :: "r"(child_regs_stack)
                : "memory");
            __builtin_unreachable();
        }
        // v == 1: child SYS_EXIT longjmp'd back here
        // g_exit_code[cpu] holds child's exit code
        g_res_exit_code[child_slot] = (int)g_exit_code[cpu];
        g_res_state[child_slot] = 2;  // exited, waitable
        // Restore parent CR3 and RSP0
        space_switch(cur_cr3);
        user64_set_tss_rsp0(*(uint64_t*)(gdt64_tss + cpu * USER64_TSS_STRIDE + 4));
        g_uctx_sp[cpu]--;  // pop child's uctx
        // Free child's kernel stack
        pmm_free_page((uint32_t)(child_kstack & PG_MASK));
        // Parent returns child slot (>0)
        r->rax = (uint64_t)child_slot;
        return;
    }

    case SYS64_WAIT: {
        // wait(slot): if child already exited (state 2), return exit code immediately.
        // Encoding: low 32 bits = exit code (sign-extended), high 32 bits = state.
        uint64_t slot = r->rdi;
        if (slot >= (uint64_t)RES_MAX || !g_res_live[slot]){
            r->rax = (uint64_t)-10;  // -ECHILD
            return;
        }
        if (g_res_state[slot] != 2){
            // Child not yet exited (should not happen in serial model)
            r->rax = (uint64_t)0xFFFFFFFFFFFFFFFFull;
            return;
        }
        int code = g_res_exit_code[slot];
        uint64_t state = (uint64_t)g_res_state[slot];
        u64_serial("\n");
        r->rax = (state << 32) | (uint64_t)(uint32_t)code;
        // Reap the slot
        user64_res_free((int)slot);
        return;
    }

    case SYS64_EXEC: {
        // exec(path): replace current process image with new blob from SFS.
        // Phase 1: not implemented, return -ENOSYS.
        r->rax = (uint64_t)-38;  // -ENOSYS
        return;
    }

    default:
        // ---- Package segment (0x0100-0x01FF): dispatched to pkgexec ----
        if (r->rax >= 0x0100 && r->rax < 0x0200){
            r->rax = (uint64_t)pkg_syscall((uint64_t)r->rax,
                                           r->rdi, r->rsi, r->rdx);
            return;
        }
        u64_serial("[usys64] unknown syscall ");
        u64_dec(r->rax);
        u64_serial("\n");
        r->rax = (uint64_t)-38;         // -ENOSYS
        return;
    }
}

// ---------------------------------------------------------------------
//  User fault -> terminate the user process, kernel survives
//  (called from fault_common when the saved CS has RPL == 3)
// ---------------------------------------------------------------------
extern "C" void user64_fault_exit(uint32_t vec){
    const int cpu = u64_cpu();
    g_exit_code[cpu] = 0xF000 + (long)vec;
    u64_serial("[usys64] user fault vec=");
    u64_dec(vec);
    u64_serial(" -> exit code ");
    u64_hex((uint64_t)g_exit_code[cpu]);
    u64_serial("\n");
    longjmp64_asm(&g_uctx[cpu][g_uctx_sp[cpu] - 1], 1); // this CPU's innermost
    /* not reached */
}

// NEX_SYS_PROC_EXIT (P2d): cooperative exit of a RESIDENT process with a
// payload-chosen code.  Same unwind as a real SYS_EXIT -- the scheduler
// reaps the slot when the tick returns anything but the yield sentinel.
extern "C" __attribute__((noreturn)) void user64_exit_request(long code){
    const int cpu = u64_cpu();
    g_exit_code[cpu] = code;
    longjmp64_asm(&g_uctx[cpu][g_uctx_sp[cpu] - 1], 1);
    /* not reached */
}

// ---------------------------------------------------------------------
//  Ring switch
// ---------------------------------------------------------------------
extern "C" long user64_exec(uint64_t entry, uint64_t stack_top){
    const int cpu = u64_cpu();
    if (g_uctx_sp[cpu] >= UCTX_MAX){
        u64_serial("[usys64] exec nesting overflow\n");
        return -1;
    }
    const int my = g_uctx_sp[cpu]++;    // LIFO slot (PKG_RUN nesting, P2c)
    g_exit_code[cpu] = -1;
    const int v = setjmp64_asm(&g_uctx[cpu][my]);
    if (v == 0){
        // Count the real ring switch on THIS CPU, immediately before iretq.
        // Read by `smpstat`; the AP's value can only grow if an AP-owned
        // process was executed by ap_sched_loop(), not by the BSP frame loop.
        g_ring3_entries[cpu]++;
        // Build the iretq frame and drop to ring 3.  In 64-bit mode
        // DS/ES are ignored for data accesses, so only SS/CS need user
        // selectors.  IF stays 0 (the kernel is fully polled).
        // Nothing on this (shell) stack is touched while the user runs:
        // faults and syscalls happen on the TSS IST1 / RSP0 stacks, and
        // both unwind with longjmp64_asm back to this setjmp site.
        __asm__ __volatile__(
            "pushq %3\n"               // ss   = user data | RPL3
            "pushq %0\n"               // rsp  = user stack top
            "pushq $0x2\n"             // rflags (reserved bit, IF=0)
            "pushq %1\n"               // cs   = user code | RPL3
            "pushq %2\n"               // rip  = entry
            "iretq\n"
            :: "r"(stack_top), "r"((uint64_t)SEL_USER_CODE),
               "r"(entry), "r"((uint64_t)SEL_USER_DATA)
            : "memory");
        __builtin_unreachable();
    }
    // Unwound via SYS_EXIT / a scheduled YIELD (P2d) / a user fault.
    g_uctx_sp[cpu]--;                   // my slot is dead, pop it
    if (v == 2) return -2;              // yield sentinel: process stays resident
    return g_exit_code[cpu];
}

// ---------------------------------------------------------------------
//  NXB2 trailer parsing (shared by probe64_run and user64_res_map)
// ---------------------------------------------------------------------
//  tools/pkg/payload_pages.py appends a trailer to every package
//  payload:
//    legacy  (8 B) : magic u32 | window_bytes u32
//    current (12 B): magic u32 | window_bytes u32 | code_bytes u32
//  window_bytes = ELF window size (code + .data + .bss) page-rounded;
//  code_bytes   = offset where the executable sections end (NOT rounded).
//
//  The W^X policy maps blob FILE pages RX and the zero-filled tail
//  (.bss/heap) RW+NX.  With only the file size to go on, file-backed
//  .data landed in an RX page and any payload writing a global died
//  with #PF err=7 (observed: hello_win, rc=0xF00E at cr2=0x80000002EC0
//  -- "a user fault escaped" in test_pkgexec).  code_bytes splits the
//  file: pages below it stay CODE, everything above (.rodata tail,
//  .data) becomes DATA.  Raw fixtures without a trailer keep the old
//  all-file-pages-CODE behaviour.
// ---------------------------------------------------------------------
static void parse_nxb2(const uint8_t* sbuf, uint64_t n,
                       uint64_t* win_out, uint64_t* code_bytes_out){
    // Defaults = no trailer: map the file, all of it CODE (RX).
    *win_out = n;
    *code_bytes_out = n;
    if (n < 12) return;

    // Current 12-byte form first.
    const uint8_t* t = sbuf + n - 12;
    uint32_t m = (uint32_t)t[0] | ((uint32_t)t[1] << 8) |
                 ((uint32_t)t[2] << 16) | ((uint32_t)t[3] << 24);
    if (m == 0x3242584Eull){                            // "NXB2"
        uint32_t w = (uint32_t)t[4] | ((uint32_t)t[5] << 8) |
                     ((uint32_t)t[6] << 16) | ((uint32_t)t[7] << 24);
        uint32_t c = (uint32_t)t[8] | ((uint32_t)t[9] << 8) |
                     ((uint32_t)t[10] << 16) | ((uint32_t)t[11] << 24);
        if (w >= n - 12 && w <= (uint32_t)(USER_STACK_VA - USER_BASE64)){
            *win_out = w;
            *code_bytes_out = (c <= w) ? c : w;
        }
        return;
    }

    // Legacy 8-byte form: magic + window_bytes, no code_bytes.
    if (n >= 12){
        const uint8_t* t8 = sbuf + n - 8;
        uint32_t m8 = (uint32_t)t8[0] | ((uint32_t)t8[1] << 8) |
                      ((uint32_t)t8[2] << 16) | ((uint32_t)t8[3] << 24);
        if (m8 == 0x3242584Eull){
            uint32_t w8 = (uint32_t)t8[4] | ((uint32_t)t8[5] << 8) |
                          ((uint32_t)t8[6] << 16) | ((uint32_t)t8[7] << 24);
            if (w8 >= n && w8 <= (uint32_t)(USER_STACK_VA - USER_BASE64))
                *win_out = w8;                          // code stays = n
        }
    }
}

// ---------------------------------------------------------------------
//  Shell command:  probe64 <sfs-file>
// ---------------------------------------------------------------------
//  Loads a flat 64-bit blob from SFS into the user window, maps its
//  pages + a stack page with PG_USER, drops to ring 3 at USER_BASE64 and
//  reports the exit code.  Faults inside the blob are turned into exit
//  codes by user64_fault_exit (fault_common); the shell always survives.
// ---------------------------------------------------------------------
// Body of `probe64`: returns the payload's exit code, or a NEGATIVE
// sentinel (-11..-18) when the blob never got to run.  Kept separate from
// the shell command so the package executor can report a real rc instead
// of the placeholder -1 it used to print.
static long probe64_run(const char* name){
    user64_init();                      // idempotent (TSS.RSP0)

    if (!name || !name[0]){
        u64_serial("[probe64] usage: probe64 <sfs-file>\n");
        return -11;
    }

    uint8_t* buf = (uint8_t*)kmalloc(BLOB_MAX);
    if (!buf){
        u64_serial("[probe64] no memory for load buffer\n");
        return -12;
    }
    int n = kern_fs_read(name, buf, (int)BLOB_MAX);
    if (n <= 0){
        u64_serial("[probe64] file not found in SFS: ");
        u64_serial(name);
        u64_serial("\n");
        return -13;
    }
    u64_serial("[probe64] loaded ");
    u64_serial(name);
    u64_serial(" bytes=");
    u64_dec((uint64_t)n);
    u64_serial("\n");

    // Map the blob (zero-filled tail up to a page boundary).
    uint64_t pages = ((uint64_t)n + 4095) / 4096;
    if (USER_BASE64 + pages * 4096 > USER_STACK_VA){
        u64_serial("[probe64] blob too large\n");
        return -14;
    }

    // W^X code/data split point (see parse_nxb2 above): pages below
    // code_pages are CODE (RX), pages above are DATA (RW+NX).  Raw
    // fixtures without an NXB2 12-byte trailer keep the old
    // every-file-page-is-CODE behaviour (code_bytes defaults to n).
    uint64_t nxb_win = 0, code_bytes = 0;
    parse_nxb2(buf, (uint64_t)n, &nxb_win, &code_bytes);
    const uint64_t code_pages = (code_bytes + 4095) / 4096;

    // ---- give this run its OWN address space -------------------------
    // The payload no longer shares the kernel CR3 with every other run, so
    // whatever it maps dies with it and nothing it leaves behind is
    // reachable from the next program.
    USpace sp;
    if (space_create(&sp) != 0){
        u64_serial("[probe64] out of memory for a private address space\n");
        return -15;
    }
    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(sp.cr3);               // copy below lands in THIS space

    // Map the WHOLE user window below the stack: blob pages first, then
    // zeroed pages for the payload's .bss / heap.  The old loop mapped
    // only the blob itself, so any payload with a static buffer larger
    // than the blob's tail-page rounding (#e.g. a 470 KiB frame array)
    // page-faulted the moment it touched it -- .bss is not part of the
    // blob file, it is empty space the program expects to exist.  The
    // window is 2 MiB total; 512 pages minus the stack page, zero-filled,
    // is cheap per run and gives every payload the same contract: code
    // (<= BLOB_MAX) at the base, writable memory above it, stack on top.
    {
        const uint64_t win_pages = (USER_STACK_VA - USER_BASE64) / 4096;
        uint64_t mapped = 0;
        for (uint64_t i = 0; i < win_pages; i++){
            uint64_t pa = alloc_low_frame();
            if (!pa) break;                 //失控保护: partial heap is
            // W^X split: executable pages are CODE (RX); the file's
            // data tail (.rodata tail, .data) and the zero-filled
            // window above the file (.bss / heap) are DATA (RW+NX).
            // The split point comes from the NXB2 code_bytes field
            // (payload_pages.py) so file-backed globals stay writable.
            uint64_t leaf = (i < code_pages) ? LEAF_CODE : LEAF_DATA;
            if (map_in(sp.pml4, USER_BASE64 + i * 4096, pa, leaf) != 0) break;
            uint8_t* dst = (uint8_t*)(USER_BASE64 + i * 4096);
            for (int k = 0; k < 4096; k++)
                dst[k] = ((uint64_t)(i * 4096 + k) < (uint64_t)n) ? buf[i * 4096 + k] : 0;
            mapped++;
        }
        if (mapped < pages){                // could not even fit the blob
            u64_serial("[probe64] out of low frames\n");
            space_switch(kernel_cr3); space_destroy(&sp);
            return -16;
        }
        u64_serial("[probe64] window pages mapped=");
        u64_dec(mapped);
        u64_serial("\n");
    }
    // One stack page at the top of the window.
    uint64_t spa = alloc_low_frame();
    if (!spa || map_in(sp.pml4, USER_STACK_VA, spa, LEAF_DATA) != 0){
        u64_serial("[probe64] stack map failed\n");
        space_switch(kernel_cr3); space_destroy(&sp);
        return -18;
    }
    for (int k = 0; k < 4096; k++) ((uint8_t*)USER_STACK_VA)[k] = 0;
    tlb_flush_all();

    u64_serial("[probe64] exec entry=");
    u64_hex(USER_BASE64);
    u64_serial(" stack=");
    u64_hex(USER_STACK_TOP);
    u64_serial(" cr3=");
    u64_hex(sp.cr3);
    u64_serial("\n");

    long rc = user64_exec(USER_BASE64, USER_STACK_TOP);

    // A fault unwound us back here with the payload's CR3 still loaded;
    // PML4[0] is shared so the kernel kept running throughout.
    space_switch(kernel_cr3);

    u64_serial("[probe64] returned rc=");
    u64_hex((uint64_t)rc);
    u64_serial("\n");

    space_destroy(&sp);                 // unmaps AND frees every frame
    tlb_flush_all();
    return rc;
}

extern "C" void cmd_probe64(const char* name){ (void)probe64_run(name); }

// ---------------------------------------------------------------------
//  probe64p <sfs-file> <pages>  — demand-paging test variant
// ---------------------------------------------------------------------
//  Same as probe64 but maps ONLY the first <pages> pages of the user
//  window (plus the stack page).  Pages beyond that are left unmapped,
//  so a user-mode access beyond <pages> triggers #PF -> demand fill.
//  This is the minimal change to create a demand-paging opportunity
//  without altering the existing probe64 contract (used by ring64ok,
//  badptr64_*, etc.).
// ---------------------------------------------------------------------
static long probe64p_run(const char* name, uint64_t max_mapped_pages){
    user64_init();

    if (!name || !name[0]){
        u64_serial("[probe64p] usage: probe64p <sfs-file> <pages>\n");
        return -11;
    }
    if (max_mapped_pages == 0 || max_mapped_pages > 511){
        u64_serial("[probe64p] <pages> must be 1..511\n");
        return -12;
    }

    uint8_t* buf = (uint8_t*)kmalloc(BLOB_MAX);
    if (!buf){
        u64_serial("[probe64p] no memory for load buffer\n");
        return -13;
    }
    int n = kern_fs_read(name, buf, (int)BLOB_MAX);
    if (n <= 0){
        u64_serial("[probe64p] file not found in SFS: ");
        u64_serial(name);
        u64_serial("\n");
        return -14;
    }
    u64_serial("[probe64p] loaded ");
    u64_serial(name);
    u64_serial(" bytes=");
    u64_dec((uint64_t)n);
    u64_serial("\n");

    uint64_t blob_pages = ((uint64_t)n + 4095) / 4096;
    if (blob_pages > max_mapped_pages){
        u64_serial("[probe64p] blob needs "); u64_dec(blob_pages);
        u64_serial(" pages but max_mapped="); u64_dec(max_mapped_pages); u64_serial("\n");
        return -15;
    }

    USpace sp;
    if (space_create(&sp) != 0){
        u64_serial("[probe64p] out of memory for a private address space\n");
        return -16;
    }
    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(sp.cr3);

    // Map ONLY the first max_mapped_pages pages (plus stack page).
    // Zero-fill the rest up to max_mapped_pages.
    // W^X (agent: harden64): file-backed pages are CODE (RX), the zeroed
    // tail is DATA (RW+NX).  Code pages are always eagerly mapped here
    // (blob_pages <= max_mapped_pages is enforced above), so the demand
    // fill only ever serves DATA pages -- paging64.cpp's zero-fill path
    // maps RW|U|NX, which keeps the policy consistent end to end.
    uint64_t mapped = 0;
    for (uint64_t i = 0; i < max_mapped_pages; i++){
        uint64_t pa = alloc_low_frame();
        if (!pa) break;
        uint64_t leaf = ((uint64_t)i * 4096 < (uint64_t)n)
                            ? LEAF_CODE : LEAF_DATA;
        if (map_in(sp.pml4, USER_BASE64 + i * 4096, pa, leaf) != 0) break;
        uint8_t* dst = (uint8_t*)(USER_BASE64 + i * 4096);
        for (int k = 0; k < 4096; k++)
            dst[k] = ((uint64_t)(i * 4096 + k) < (uint64_t)n) ? buf[i * 4096 + k] : 0;
        mapped++;
    }
    if (mapped < blob_pages){
        u64_serial("[probe64p] out of low frames\n");
        space_switch(kernel_cr3); space_destroy(&sp);
        return -17;
    }
    u64_serial("[probe64p] window pages mapped=");
    u64_dec(mapped);
    u64_serial(" (demand-fill beyond this)\n");

    // One stack page at the top of the window (DATA: RW+NX under W^X).
    uint64_t spa = alloc_low_frame();
    if (!spa || map_in(sp.pml4, USER_STACK_VA, spa, LEAF_DATA) != 0){
        u64_serial("[probe64p] stack map failed\n");
        space_switch(kernel_cr3); space_destroy(&sp);
        return -18;
    }
    for (int k = 0; k < 4096; k++) ((uint8_t*)USER_STACK_VA)[k] = 0;
    tlb_flush_all();

    u64_serial("[probe64p] exec entry=");
    u64_hex(USER_BASE64);
    u64_serial(" stack=");
    u64_hex(USER_STACK_TOP);
    u64_serial(" cr3=");
    u64_hex(sp.cr3);
    u64_serial("\n");

    long rc = user64_exec(USER_BASE64, USER_STACK_TOP);

    space_switch(kernel_cr3);

    u64_serial("[probe64p] returned rc=");
    u64_hex((uint64_t)rc);
    u64_serial("\n");

    space_destroy(&sp);
    tlb_flush_all();
    return rc;
}

// Shell command: probe64p <blob> <pages>
extern "C" void cmd_probe64p(const char* args){
    char name[64] = {0};
    char pages_str[16] = {0};
    int i = 0;
    while (args[i] && args[i] == ' ') i++;
    int j = 0;
    while (args[i] && args[i] != ' ' && j < 63){ name[j++] = args[i++]; }
    name[j] = 0;
    while (args[i] && args[i] == ' ') i++;
    j = 0;
    while (args[i] && args[i] != ' ' && j < 15){ pages_str[j++] = args[i++]; }
    pages_str[j] = 0;

    uint64_t pages = 0;
    if (pages_str[0]){
        char* end = pages_str;
        while (*end >= '0' && *end <= '9'){
            pages = pages * 10 + (*end - '0');
            end++;
        }
    }
    (void)probe64p_run(name, pages);
}

// Package-side entry (M-021 request #2): same trip through the Stage 22
// gate, but the caller gets the exit code.  pkgexec_run() forwards it so
// `pkgs run` prints what the payload actually returned.
extern "C" long user64_run_blob(const char* name){ return probe64_run(name); }

// ---------------------------------------------------------------------
//  Resident ring-3 spaces (P2d): the scheduler's process slots
// ---------------------------------------------------------------------
//  A RESIDENT process keeps its address space mapped across frames; the
//  scheduler (pkg_sched_tick, src/pkg/pkgexec.cpp) gives each live slot
//  ONE user64_exec() round trip per frame and treats the SYS_EXIT that
//  ends it as a YIELD (context value 2) rather than a real exit.  Slot 0
//  is the desktop shell (the user64_shell_* wrappers keep the P2c
//  contract); slots 1..3 are scheduler processes.
//
//  The shell payload originally lived in a dedicated g_shell_sp.  With
//  more than one resident payload that does not scale: the scheduler
//  needs N interchangeable slots, so the machinery became a table and
//  the shell became slot 0.  Same mapping contract as probe64_run:
//  whole 2 MiB window mapped (blob at the base, zeroed .bss/heap above
//  it), one stack page on top.
//  M-061: a package may run several instances, so the resident table is
//  sized for the scheduler's slot count (SCHED_MAX 8) plus slot 0 (shell)
//  plus headroom for a one-shot foreground probe.  Each slot is a 2 MiB
//  user window (see space_create) backed by lazily mapped pages.
// procsys64: fork/wait support - exit code + state per resident slot.
// State: 0=free, 1=live (running/scheduled), 2=exited (waitable), 3=reaped.
// (table declarations are above sys64_dispatch)

extern "C" int user64_res_alloc(void){
    user64_init();                      // idempotent (TSS.RSP0)
    // Slot 0 is reserved for the desktop shell; fork children start from 1.
    for (int i = 1; i < RES_MAX; i++){
        if (g_res_live[i]) continue;
        if (space_create(&g_res_sp[i]) != 0) return -1;
        g_res_live[i] = 1;
        g_res_state[i] = 1;  // live
        g_res_exit_code[i] = 0;
        return i;
    }
    u64_serial("[res64] no free resident slot\n");
    return -1;
}

// Load the entry blob from SFS and map the 2 MiB window into `slot`.
// Must be called from KERNEL CR3 context (it briefly switches into the
// target space to fill the pages, then switches back).
extern "C" int user64_res_map(int slot, const char* name){
    user64_init();                      // idempotent (TSS.RSP0)
    if (slot < 0 || slot >= RES_MAX || !g_res_live[slot]) return -1;
    if (!name || !name[0]){
        u64_serial("[res64] no entry name\n");
        return -1;
    }
    static uint8_t sbuf[BLOB_MAX];      // shared staging buffer (kernel CR3)
    int n = kern_fs_read(name, sbuf, (int)BLOB_MAX);
    if (n <= 0){
        u64_serial("[res64] blob not found in SFS: ");
        u64_serial(name);
        u64_serial("\n");
        return -1;
    }
    u64_serial("[res64] blob ");
    u64_serial(name);
    u64_serial(" bytes=");
    u64_dec((uint64_t)n);
    u64_serial("\n");

    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(g_res_sp[slot].cr3);
    // How much of the window does this payload need?  The flat blob only
    // contains the file-backed LOAD bytes -- .bss is filesz==0 in the ELF
    // and dropped by objcopy, yet the payload expects it mapped and
    // zeroed (static buffers live there).  The build appends an NXB2
    // trailer (8-byte legacy: magic + window_bytes; 12-byte current:
    // + code_bytes -- see parse_nxb2 above, tools/pkg/payload_pages.py)
    // carrying the ELF window size; with it we map
    // exactly code+bss (+ the stack page) instead of the whole 2 MiB
    // window, which exhausted the sub-32-MiB frame pool at the third
    // scheduler slot.  No trailer (legacy fixtures) -> file size only.
    uint64_t win_bytes = (uint64_t)n;
    uint64_t code_bytes = (uint64_t)n;      // no trailer -> all file pages CODE
    parse_nxb2(sbuf, (uint64_t)n, &win_bytes, &code_bytes);
    uint64_t pages = ((uint64_t)win_bytes + 4095) / 4096;
    uint64_t mapped = 0;
    for (uint64_t i = 0; i < pages; i++){
        uint64_t pa = alloc_low_frame();
        if (!pa) break;
        // Same W^X policy as probe64: executable pages are CODE (RX),
        // the file's data tail and the zero-filled NXB2 window
        // (.bss/heap) are DATA (RW+NX).  The split point comes from the
        // NXB2 code_bytes field so file-backed globals stay writable.
        const uint64_t code_pages = (code_bytes + 4095) / 4096;
        uint64_t leaf = (i < code_pages) ? LEAF_CODE : LEAF_DATA;
        if (map_in(g_res_sp[slot].pml4, USER_BASE64 + i * 4096, pa, leaf) != 0) break;
        uint8_t* dst = (uint8_t*)(USER_BASE64 + i * 4096);
        for (int k = 0; k < 4096; k++)
            dst[k] = ((uint64_t)(i * 4096 + k) < (uint64_t)n) ? sbuf[i * 4096 + k] : 0;
        mapped++;
    }
    uint64_t spa = (mapped >= pages) ? alloc_low_frame() : 0;
    if (mapped < pages || !spa ||
        map_in(g_res_sp[slot].pml4, USER_STACK_VA, spa, LEAF_DATA) != 0){
        u64_serial("[res64] window map failed\n");
        space_switch(kernel_cr3);
        tlb_flush_all();
        return -1;
    }
    for (int k = 0; k < 4096; k++) ((uint8_t*)USER_STACK_VA)[k] = 0;
    tlb_flush_all();
    space_switch(kernel_cr3);
    tlb_flush_all();                    // CR3 writes above already flush;
                                        // keep it explicit and symmetric
    return 0;
}

// One scheduler tick: one ring-3 round trip on `slot`'s space.  Returns
// the payload's exit code, -2 for a YIELD (scheduled SYS_EXIT), or the
// fault sentinel 0xF000+vec.  The space stays mapped either way -- the
// caller decides when to free it.
extern "C" long user64_res_tick(int slot){
    if (slot < 0 || slot >= RES_MAX || !g_res_live[slot]) return -1;
    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(g_res_sp[slot].cr3);
    long rc = user64_exec(USER_BASE64, USER_STACK_TOP);
    space_switch(kernel_cr3);
    return rc;
}

extern "C" void user64_res_free(int slot){
    if (slot < 0 || slot >= RES_MAX || !g_res_live[slot]) return;
    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(kernel_cr3);
    space_destroy(&g_res_sp[slot]);
    tlb_flush_all();
    g_res_live[slot] = 0;
    g_res_state[slot] = 0;
    g_res_exit_code[slot] = 0;
}

extern "C" int user64_res_live(int slot){
    return (slot >= 0 && slot < RES_MAX) ? g_res_live[slot] : 0;
}

// ---- P2c wrappers (slot 0 = the desktop shell) -----------------------
extern "C" int user64_shell_boot(const char* name){
    if (g_res_live[0]) return 0;        // already resident
    if (space_create(&g_res_sp[0]) != 0){
        u64_serial("[shell64] shell space create failed\n");
        return -1;
    }
    g_res_live[0] = 1;
    if (user64_res_map(0, name) != 0){
        user64_res_free(0);
        return -1;
    }
    u64_serial("[shell64] shell resident cr3=");
    u64_hex(g_res_sp[0].cr3);
    u64_serial("\n");
    return 0;
}

extern "C" long user64_shell_tick(void){
    return user64_res_tick(0);
}

extern "C" void user64_shell_teardown(void){
    user64_res_free(0);
}

// ---------------------------------------------------------------------
//  Shell command:  ringspace
// ---------------------------------------------------------------------
//  Proves the isolation property that a shared kernel CR3 could never
//  provide: two address spaces, a page mapped in one of them, and the
//  other one unable to see it.
// ---------------------------------------------------------------------
extern "C" void cmd_ringspace(const char*){
    user64_init();

    USpace a, b;
    if (space_create(&a) != 0){ u64_serial("[ringspace] space A alloc failed\n"); return; }
    if (space_create(&b) != 0){ u64_serial("[ringspace] space B alloc failed\n"); space_destroy(&a); return; }

    const uint64_t va = USER_BASE64;
    uint64_t pa = alloc_low_frame();
    if (!pa){ u64_serial("[ringspace] frame alloc failed\n"); space_destroy(&b); space_destroy(&a); return; }

    // The magic page is plain DATA (RW+NX): nothing executes from it.
    int mapA = (map_in(a.pml4, va, pa, LEAF_DATA) == 0);
    int inA  = mapped_in(a.pml4, va);
    int inB  = mapped_in(b.pml4, va);
    int kshared   = (a.pml4[0] == b.pml4[0]) && (a.pml4[0] != 0);
    int tdistinct = (a.pml4[1] != b.pml4[1]);

    // Write a magic through A's mapping with A loaded, then switch to B and
    // confirm the same VA is not translated there (kernel-side check, so a
    // missing page does not become a fatal fault).
    const uint64_t kernel_cr3 = u64_cr3();
    space_switch(a.cr3);
    *(volatile uint32_t*)va = 0xC0DE1234u;
    uint32_t back = *(volatile uint32_t*)va;
    space_switch(kernel_cr3);

    int writeback = (back == 0xC0DE1234u);

    u64_serial("[ringspace] mapA=");      u64_dec((uint64_t)mapA);
    u64_serial(" A_mapped=");             u64_dec((uint64_t)inA);
    u64_serial(" B_mapped=");             u64_dec((uint64_t)inB);
    u64_serial(" kernel_shared=");        u64_dec((uint64_t)kshared);
    u64_serial(" tables_distinct=");      u64_dec((uint64_t)tdistinct);
    u64_serial(" writeback=");            u64_dec((uint64_t)writeback);
    u64_serial("\n");

    int ok = mapA && inA && !inB && kshared && tdistinct && writeback;
    u64_serial("[ringspace] RESULT: ");
    u64_serial(ok ? "PASS" : "FAIL");
    u64_serial("\n");

    space_destroy(&b);
    space_destroy(&a);                  // frees `pa` through A's tables
    tlb_flush_all();
}
