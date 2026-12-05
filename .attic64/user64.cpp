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

#define SEL_USER_CODE 0x3B                     // 0x38 | RPL3
#define SEL_USER_DATA 0x43                     // 0x40 | RPL3

// Syscall numbers (int 0x80, rax = nr, rdi/rsi/rdx = args)
#define SYS64_EXIT   1
#define SYS64_WRITE  4
#define SYS64_GETPID 20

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
static UCtx      g_uctx;                 // unwind target (shell stack frame)
static long      g_exit_code = -1;
static int       g_u64_init  = 0;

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

// Physical frames MUST stay below 32 MiB so the kernel can reach them
// through its identity mapping (the long-mode identity ceiling).  Frames
// above it are freed again instead of being leaked.
static uint64_t alloc_low_frame(void){
    for (int t = 0; t < 512; t++){
        uint32_t pa = pmm_alloc_page();
        if (!pa) return 0;
        if (pa < 0x02000000u) return (uint64_t)pa;
        pmm_free_page(pa);
    }
    return 0;
}

// Get (allocating + zeroing if needed) the next-level table.  User bits
// are set at every level: the effective U/S permission is the AND of the
// whole walk, and these tables are PRIVATE to the user subtree.
static uint64_t* user_next_level(uint64_t* tbl, int idx, uint64_t flags){
    if (!(tbl[idx] & PG_PRESENT)){
        uint64_t pa = alloc_low_frame();
        if (!pa) return 0;
        uint64_t* z = (uint64_t*)pa;       // identity-reachable (< 32 MiB)
        for (int i = 0; i < 512; i++) z[i] = 0;
        tbl[idx] = pa | flags;
    }
    return (uint64_t*)(tbl[idx] & 0x000FFFFFFFFFF000ull);
}

static int user_map_page(uint64_t va, uint64_t pa){
    uint64_t* pml4 = (uint64_t*)(u64_cr3() & 0x000FFFFFFFFFF000ull);
    uint64_t f = PG_PRESENT | PG_RW | PG_USER;
    uint64_t* pdpt = user_next_level(pml4, (int)((va >> 39) & 511), f);
    if (!pdpt) return -1;
    uint64_t* pd = user_next_level(pdpt, (int)((va >> 30) & 511), f);
    if (!pd) return -1;
    uint64_t* pt = user_next_level(pd, (int)((va >> 21) & 511), f);
    if (!pt) return -1;
    pt[(va >> 12) & 511] = pa | PG_PRESENT | PG_RW | PG_USER;
    // Drop any stale translation for THIS page now, so the caller's very
    // next store to `va` cannot land in the frame this PTE just replaced.
    __asm__ __volatile__("invlpg (%0)" :: "r"(va) : "memory");
    return 0;
}

static void user_unmap_page(uint64_t va){
    uint64_t* pml4 = (uint64_t*)(u64_cr3() & 0x000FFFFFFFFFF000ull);
    if (!(pml4[(va >> 39) & 511] & PG_PRESENT)) return;
    uint64_t* pdpt = (uint64_t*)(pml4[(va >> 39) & 511] & 0x000FFFFFFFFFF000ull);
    if (!(pdpt[(va >> 30) & 511] & PG_PRESENT)) return;
    uint64_t* pd = (uint64_t*)(pdpt[(va >> 30) & 511] & 0x000FFFFFFFFFF000ull);
    if (!(pd[(va >> 21) & 511] & PG_PRESENT)) return;
    uint64_t* pt = (uint64_t*)(pd[(va >> 21) & 511] & 0x000FFFFFFFFFF000ull);
    pt[(va >> 12) & 511] = 0;
}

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

    uint64_t* pml4 = (uint64_t*)(u64_cr3() & 0x000FFFFFFFFFF000ull);
    const uint64_t PG_PS = 0x80ull;                // 1 GiB / 2 MiB leaf
    for (uint64_t p = va & ~0xFFFull; p < end; p += 4096ull){
        uint64_t e = pml4[(p >> 39) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
        uint64_t* pdpt = (uint64_t*)(e & 0x000FFFFFFFFFF000ull);
        e = pdpt[(p >> 30) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
        if (e & PG_PS) continue;
        uint64_t* pd = (uint64_t*)(e & 0x000FFFFFFFFFF000ull);
        e = pd[(p >> 21) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
        if (e & PG_PS) continue;
        uint64_t* pt = (uint64_t*)(e & 0x000FFFFFFFFFF000ull);
        e = pt[(p >> 12) & 511u];
        if ((e & (PG_PRESENT | PG_USER)) != (PG_PRESENT | PG_USER)) return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------
//  Lazy init: TSS.RSP0 (the ring-transition kernel stack)
// ---------------------------------------------------------------------
extern "C" void user64_init(void){
    if (g_u64_init) return;
    g_u64_init = 1;
    uint8_t* st = (uint8_t*)kmalloc(16384);
    if (st){
        uint64_t top = ((uint64_t)(uintptr_t)st + 16384) & ~15ull;
        // 64-bit TSS layout: +0 reserved, +4 RSP0 (the CPU loads RSP from
        // here on every CPL3 -> CPL0 transition through a gate with IST=0).
        *(uint64_t*)(gdt64_tss + 4) = top;
        u64_serial("[user64] TSS.RSP0 = "); u64_hex(top);
        u64_serial(" (ring3 kernel stack)\n");
    } else {
        u64_serial("[user64] WARN: no memory for RSP0 stack\n");
    }
}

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

extern "C" void sys64_dispatch(Sys64Regs* r){
    switch (r->rax){
    case SYS64_EXIT:
        g_exit_code = (long)r->rdi;
        u64_serial("\n[usys64] exit code ");
        u64_dec((uint64_t)g_exit_code);
        u64_serial("\n");
        longjmp64_asm(&g_uctx, 1);      // abandon the RSP0 syscall stack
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
        for (uint64_t i = 0; i < cnt; i++){
            uint8_t ls;
            for (int w = 0; w < 20000; w++){
                __asm__ __volatile__("inb %1,%0" : "=a"(ls) : "Nd"((uint16_t)0x3FD));
                if (ls & 0x20) break;
            }
            u64_outb(0x3F8, (uint8_t)p[i]);
        }
        r->rax = cnt;
        return;
    }

    case SYS64_GETPID:
        r->rax = 4242;                  // stable marker value for tests
        return;

    default:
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
    g_exit_code = 0xF000 + (long)vec;
    u64_serial("[usys64] user fault vec=");
    u64_dec(vec);
    u64_serial(" -> exit code ");
    u64_hex((uint64_t)g_exit_code);
    u64_serial("\n");
    longjmp64_asm(&g_uctx, 1);          // back into user64_exec
    /* not reached */
}

// ---------------------------------------------------------------------
//  Ring switch
// ---------------------------------------------------------------------
extern "C" long user64_exec(uint64_t entry, uint64_t stack_top){
    g_exit_code = -1;
    if (setjmp64_asm(&g_uctx) == 0){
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
    // Unwound via SYS_EXIT or a user fault (or a future kill path).
    return g_exit_code;
}

// ---------------------------------------------------------------------
//  Shell command:  probe64 <sfs-file>
// ---------------------------------------------------------------------
//  Loads a flat 64-bit blob from SFS into the user window, maps its
//  pages + a stack page with PG_USER, drops to ring 3 at USER_BASE64 and
//  reports the exit code.  Faults inside the blob are turned into exit
//  codes by user64_fault_exit (fault_common); the shell always survives.
// ---------------------------------------------------------------------
extern "C" void cmd_probe64(const char* name){
    user64_init();                      // idempotent (TSS.RSP0)

    if (!name || !name[0]){
        u64_serial("[probe64] usage: probe64 <sfs-file>\n");
        return;
    }

    uint8_t* buf = (uint8_t*)kmalloc(BLOB_MAX);
    if (!buf){
        u64_serial("[probe64] no memory for load buffer\n");
        return;
    }
    int n = kern_fs_read(name, buf, (int)BLOB_MAX);
    if (n <= 0){
        u64_serial("[probe64] file not found in SFS: ");
        u64_serial(name);
        u64_serial("\n");
        return;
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
        return;
    }
    for (uint64_t i = 0; i < pages; i++){
        uint64_t pa = alloc_low_frame();
        if (!pa){
            u64_serial("[probe64] out of low frames\n");
            return;
        }
        if (user_map_page(USER_BASE64 + i * 4096, pa) != 0){
            u64_serial("[probe64] map failed\n");
            return;
        }
        uint8_t* dst = (uint8_t*)(USER_BASE64 + i * 4096);
        for (int k = 0; k < 4096; k++)
            dst[k] = ((uint64_t)(i * 4096 + k) < (uint64_t)n) ? buf[i * 4096 + k] : 0;
    }
    // One stack page at the top of the window.
    uint64_t spa = alloc_low_frame();
    if (!spa || user_map_page(USER_STACK_VA, spa) != 0){
        u64_serial("[probe64] stack map failed\n");
        return;
    }
    for (int k = 0; k < 4096; k++) ((uint8_t*)USER_STACK_VA)[k] = 0;
    tlb_flush_all();

    u64_serial("[probe64] exec entry=");
    u64_hex(USER_BASE64);
    u64_serial(" stack=");
    u64_hex(USER_STACK_TOP);
    u64_serial("\n");

    long rc = user64_exec(USER_BASE64, USER_STACK_TOP);

    u64_serial("[probe64] returned rc=");
    u64_hex((uint64_t)rc);
    u64_serial("\n");

    // Unmap so the NEXT probe starts clean (a stale mapping would mask
    // the bad-pointer faults the test is looking for).
    for (uint64_t i = 0; i < pages; i++) user_unmap_page(USER_BASE64 + i * 4096);
    user_unmap_page(USER_STACK_VA);
    tlb_flush_all();
}
