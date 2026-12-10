// =====================================================================
//  smp64.h  -  SMP (multiprocessor) support for the 64-bit NexOS kernel.
//              Provides:
//                * LAPIC detection / init / EOI / IPI send
//                * AP bring-up via INIT-SIPI-SIPI (real-mode trampoline)
//                * per-CPU info table + per-CPU runqueues
//                * spinlocks (xchg-based) + atomic ops
//                * IPI-driven reschedule + TLB-shootdown hooks
//                * periodic load balancing (pull-based, BSP tick)
// =====================================================================
#ifndef NEXOS_SMP64_H
#define NEXOS_SMP64_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_CPUS 8
#define SMP_RQ_MAX 8          // per-CPU runqueue capacity (SchedProc slots)

// ---------------------------------------------------------------------
//  Per-CPU bookkeeping.  Indexed by logical APIC id order (0..n-1).
// ---------------------------------------------------------------------
typedef struct {
    int      present;         // 1 if this CPU came online
    uint32_t apic_id;         // local APIC id
    uint64_t stack_top;       // per-CPU kernel stack top
    uint64_t ticks;           // LAPIC ticks counted on this CPU
    uint64_t ipi_resched;     // RESCHED IPIs received
    uint64_t ipi_tlb;         // TLB-shootdown IPIs received
    uint64_t idle_halt;       // times this CPU parked in its idle loop
    // Stage 5 user64 per-CPU proof, latched in the IPI dispatcher while
    // running ON that CPU (so smpstat on the BSP cannot mistake a global
    // variable for CPU-local state).
    uint16_t tr_sel;          // TR selector observed on this CPU
    int      u64_cpu;         // cpu index user64 sees on this CPU
    int      u64_ctxsp;       // user64 unwind-stack depth on this CPU
    uint64_t u64_rsp0;        // this CPU's TSS.RSP0
    char     name[8];
} cpu_info_t;

// Per-CPU runqueue: slot indexes into the shared scheduler table
// (g_sched in src/pkg/pkgexec.cpp) -- the queue only stores indexes so
// the single source of truth for process state stays in one place.
typedef struct {
    int      head;            // current slot index, -1 = none
    int      nproc;           // queue length
    volatile uint32_t lock;   // xchg spinlock, protects q/nproc/current
    int      current;         // slot last dispatched by a RESCHED IPI, -1 = none
    uint64_t pushed;          // diagnostics: successful enqueues
    uint64_t popped;          // diagnostics: dequeues (local or stolen)
    uint64_t stolen;          // diagnostics: entries moved in by load balancing
    int      q[SMP_RQ_MAX];   // g_sched indexes, FIFO order
} cpu_rq_t;

extern cpu_info_t g_cpu[MAX_CPUS];
extern cpu_rq_t   g_rq[MAX_CPUS];
extern int        g_ncpus;          // total CPUs online (BSP + APs)
extern int        g_my_cpu;         // logical index of THIS CPU (BSP = 0)
extern volatile int g_aps_done;     // count of APs that reached ap_main
extern uint32_t g_smp_last_esr;     // last IPI send error status register

// ---- LAPIC / SMP bring-up ----
void lapic_init(void);              // map & enable local APIC on BSP
uint32_t lapic_read(uint32_t reg);
void     lapic_write(uint32_t reg, uint32_t val);
uint32_t lapic_id(void);            // this CPU's APIC id
void     smp_init(void);            // BSP: detect & wake all APs

// ---- AP entry (called from ap_trampoline.asm) ----
void ap_main(int idx);                 // runs on each Application Processor

// ---- per-CPU helpers ----
int  cpu_index(void);               // logical index of current CPU (BSP=0)
uint32_t smp_current_apic_id(void); // raw LAPIC id of the current CPU

// ---- IPIs ----
// Vector 0x50 = SMP_RESCHED_IPI: target re-enters its scheduler loop.
// Vector 0x51 = SMP_TLB_IPI:     target drops its self-page + reloads CR3.
#define SMP_RESCHED_IPI 0x50
#define SMP_TLB_IPI     0x51
int  smp_send_ipi(uint8_t apic_id, uint8_t vector);   // 0 = ok
int  smp_send_resched(uint8_t apic_id);
int  smp_send_tlb_shootdown(void);   // to all CPUs except self

// ---- per-CPU runqueues ----
// slot_idx indexes the shared SchedProc table (pkgexec.cpp); rq_idx is a
// logical CPU index 0..g_ncpus-1.
void smp_rq_init(void);                       // boot: head/current = -1
int  smp_rq_push(int rq_idx, int slot_idx);   // 0 = ok, -1 = full/duplicate
int  smp_rq_pop(int rq_idx);                  // slot index or -1 (empty)
int  smp_rq_pick_target(int hint_slot);       // least-loaded online CPU
void smp_rq_remove(int rq_idx, int slot_idx); // remove a dead slot
int  smp_rq_len(int rq_idx);                  // lock-protected length
int  smp_rq_slot_cpu(int slot_idx);           // CPU currently owning a slot
int  smp_rq_steal(int from_idx, int to_idx);  // 0 = moved one slot

// ---- load balancing ----
// Rebalances processes from busy runqueues to idle CPUs and IPIs the
// targets.  Called from the BSP clock tick (k64_clock_tick path).
void smp_load_balance(void);

// ---- IDT / TSS wiring (provided by kernel64.cpp) ----
void k64_ipi_gate_install(void);   // route vectors 0x50/0x51 to the IPI stubs
void k64_ap_idt_load(void);        // load the shared IDT on an AP (lidt + sti)
void k64_ap_tss_load(int cpu);     // reload BSP GDT + ltr THIS CPU's TSS
uint16_t k64_current_tr(void);     // str, for the IPI-latched diagnostics
int  k64_ap_irq_dispatch_c(uint32_t vec);  // reserved: AP PIC-IRQ dispatcher
/* IPI entry from entry64.asm.  Returns an alternate frame pointer or 0;
   frame_rsp points at the saved r15 of the interrupted context. */
uint64_t k64_ipi_dispatch_c(uint32_t vec, uint64_t frame_rsp);

// ---- user64 per-CPU state (provided by user64.cpp) ----
void     user64_init(void);        // idempotent per CPU; preallocates stacks
void     user64_init_cpu(int cpu); // AP boot: g_ncpus is still 1, pass idx
int      user64_debug_cpu(void);   // cpu index user64 computes for THIS CPU
int      user64_debug_ctxsp(void); // current unwind depth on THIS CPU
uint64_t user64_rsp0_of(int cpu);  // TSS.RSP0 of a given logical CPU
uint64_t user64_ap_stack_top(int cpu);      // AP scheduler loop stack (not RSP0)
uint64_t user64_ring3_entries(int cpu);     // iretq-to-ring3 count on that CPU
uint64_t user64_sys_exits(int cpu);         // SYS_EXIT count on that CPU
void     pkg_sched_tick_cpu(int cpu);       // run this CPU's resident processes
int      pkg_sched_has_work(int cpu);       // idle predicate for the AP loop
void     pkg_sched_on_move(int slot, int cpu); // runqueue ownership changed
void     k64_ap_enter(uint64_t stack_top, uint64_t target, int cpu_idx);

// ---- spinlocks ----
typedef volatile uint32_t spinlock_t;
static inline void spin_init(spinlock_t* l){ *l = 0; }
static inline void spin_lock(spinlock_t* l){
    while (__sync_lock_test_and_set((volatile int*)l, 1)) {
        // relax: hint the CPU we are spinning
        __asm__ __volatile__("pause" ::: "memory");
    }
    __asm__ __volatile__("" ::: "memory");
}
static inline void spin_unlock(spinlock_t* l){
    __asm__ __volatile__("" ::: "memory");
    __sync_lock_release((volatile int*)l);
}

// ---- atomic ops ----
static inline int atomic_inc(volatile int* p){
    return __sync_add_and_fetch(p, 1);
}
static inline int atomic_dec(volatile int* p){
    return __sync_sub_and_fetch(p, 1);
}

// ---- serial helpers used by smp code (provided by kernel64.cpp) ----
void serial_puts(const char* s);
void serial_putc(char c);
void serial_dec(uint32_t v);
void serial_hex(uint32_t v);
void serial_hex64(uint64_t v);

// ---- symbols defined in ap_trampoline.asm ----
extern uint8_t  ap_trampoline_start[];
extern uint8_t  ap_trampoline_end[];
extern uint32_t tramp_cr3;
extern uint32_t tramp_cpu;

#ifdef __cplusplus
}
#endif

#endif // NEXOS_SMP64_H
