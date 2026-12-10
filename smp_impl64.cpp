// Multicore SMP support for the 64-bit kernel (NexOS).
// ---------------------------------------------------------------------
// This TU owns the *implementation* behind .attic64/smp64.h:
//   * LAPIC MMIO access + physical-destination IPIs
//   * AP bring-up via the INIT-SIPI-SIPI trampoline
//   * cpu_index() and per-CPU runqueues (fifo of g_sched slot indexes)
//   * vector 0x50/0x51 IPI dispatch (reschedule + TLB shootdown)
//   * pull-based load balancing driven by the BSP clock tick
//
// Design rule: g_sched in src/pkg/pkgexec.cpp stays the single source of
// truth for process state.  g_rq only says WHICH CPU owns a slot; it never
// duplicates registers, address spaces or lifetime flags.
// ---------------------------------------------------------------------
#include "smp64.h"
#include <stddef.h>
#include <stdint.h>

#define TRAMP_PHYS 0x7000u
#define LAPIC_DEFAULT_PHYS 0xFEE00000ull

// LAPIC registers used here.
#define LAPIC_REG_ID     0x020u
#define LAPIC_REG_EOI    0x0B0u
#define LAPIC_REG_SIVR   0x0F0u
#define LAPIC_REG_ICR_LO 0x300u
#define LAPIC_REG_ICR_HI 0x310u
#define LAPIC_REG_ESR    0x280u   // 0x370 is LVT_ERROR, not the error status

static volatile uint32_t* g_lapic_smp = 0;

cpu_info_t g_cpu[MAX_CPUS];
cpu_rq_t   g_rq[MAX_CPUS];
int g_ncpus = 1;
extern "C" int g_my_cpu = 0;   // entry64.asm reads this by symbol name
volatile int g_aps_done = 0;
uint32_t g_smp_last_esr = 0;

// ---------------------------------------------------------------------
// LAPIC MMIO.  Identity mapping makes the physical base directly usable.
// ---------------------------------------------------------------------
uint32_t lapic_read(uint32_t reg){
    if (!g_lapic_smp) lapic_init();
    return g_lapic_smp[reg / 4];
}
void lapic_write(uint32_t reg, uint32_t val){
    if (!g_lapic_smp) lapic_init();
    g_lapic_smp[reg / 4] = val;
}
uint32_t lapic_id(void){ return lapic_read(LAPIC_REG_ID) >> 24; }
uint32_t smp_current_apic_id(void){ return lapic_id(); }

void lapic_init(void){
    if (!g_lapic_smp)
        g_lapic_smp = (volatile uint32_t*)(uintptr_t)LAPIC_DEFAULT_PHYS;
    // Every CPU has its OWN local APIC.  The shared MMIO pointer must not
    // turn this into a no-op on an AP just because the BSP initialized its
    // LAPIC already -- the AP's SVR still has the enable bit clear.
    uint32_t svr = g_lapic_smp[LAPIC_REG_SIVR / 4];
    svr = (svr & 0xFFu) | 0x100u | 0xFFu;
    g_lapic_smp[LAPIC_REG_SIVR / 4] = svr;
    g_lapic_smp[LAPIC_REG_EOI / 4] = 0;
}

static void smp_io_delay(uint32_t iters){
    while (iters--) __asm__ __volatile__("pause" ::: "memory");
}

static uint32_t smp_lapic_ipi(uint8_t target, uint32_t delivery, uint8_t vector){
    lapic_write(LAPIC_REG_ICR_HI, ((uint32_t)target) << 24);
    lapic_write(LAPIC_REG_ICR_LO, delivery | (uint32_t)vector);
    uint32_t t = 0;
    while (lapic_read(LAPIC_REG_ICR_LO) & (1u << 12)){
        if (++t > 2000000) break;
        smp_io_delay(10);
    }
    return lapic_read(LAPIC_REG_ESR);
}
static uint32_t smp_lapic_ipi_shorthand(uint32_t delivery, uint8_t vector){
    lapic_write(LAPIC_REG_ICR_HI, 0);
    // bit 18..19 = 10b: all CPUs except myself.
    lapic_write(LAPIC_REG_ICR_LO, delivery | (2u << 18) | (uint32_t)vector);
    uint32_t t = 0;
    while (lapic_read(LAPIC_REG_ICR_LO) & (1u << 12)){
        if (++t > 2000000) break;
        smp_io_delay(10);
    }
    return lapic_read(LAPIC_REG_ESR);
}

// Fixed-delivery IPI: delivery mode 000b, bit 14 = assert, edge trigger.
#define SMP_FIXED_IPI 0x4000u

int smp_send_ipi(uint8_t apic_id, uint8_t vector){
    if (g_ncpus <= 1) return -1;
    // ESR is write-1-to-clear and still holds the INIT/SIPI status from
    // bring-up.  Clear it so the value we report belongs to THIS send.
    lapic_write(LAPIC_REG_ESR, 0);   // W1C-clear stale errors and re-arm ESR
    lapic_write(LAPIC_REG_ICR_HI, ((uint32_t)apic_id) << 24);
    // Fixed-delivery IPI is fire-and-forget.  Waiting for ICR.PENDING here
    // used to stall the BSP inside pkg_sched_launch() when the AP was busy
    // in ring3: the echo was printed but `[sh] done` never returned, even
    // though the AP had already consumed the IPI and started the payload.
    // INIT/SIPI still wait in smp_lapic_ipi(); a reschedule does not.
    lapic_write(LAPIC_REG_ICR_LO, SMP_FIXED_IPI | (uint32_t)vector);
    g_smp_last_esr = lapic_read(LAPIC_REG_ESR);
    lapic_write(LAPIC_REG_ESR, 0);
    return (g_smp_last_esr & 0xFu) ? -1 : 0;
}
int smp_send_resched(uint8_t apic_id){ return smp_send_ipi(apic_id, SMP_RESCHED_IPI); }

int smp_send_tlb_shootdown(void){
    if (g_ncpus <= 1) return -1;
    smp_lapic_ipi_shorthand(SMP_FIXED_IPI, SMP_TLB_IPI);
    return 0;
}
// ---------------------------------------------------------------------
// IPI entry.  Called by entry64.asm on a per-CPU IPI stack with IF=0.
// It must not take the serial lock and must not call the GUI allocator.
// ---------------------------------------------------------------------
extern "C" uint64_t k64_ipi_dispatch_c(uint32_t vec, uint64_t frame_rsp){
    (void)frame_rsp;
    int cpu = cpu_index();
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;

    // Latch user64's per-CPU state WHILE RUNNING ON THIS CPU.  smpstat on
    // the BSP can then print it without mistaking a shared global for the
    // AP's state.  str/u64_cpu must both agree with the logical cpu below.
    g_cpu[cpu].tr_sel    = k64_current_tr();
    g_cpu[cpu].u64_cpu   = user64_debug_cpu();
    g_cpu[cpu].u64_ctxsp = user64_debug_ctxsp();
    g_cpu[cpu].u64_rsp0  = user64_rsp0_of(cpu);

    if (vec == SMP_RESCHED_IPI){
        g_cpu[cpu].ipi_resched++;
        // Consume one queued slot for this CPU.  The scheduler still owns
        // the process; current[] is diagnostics + the hand-off point for
        // the (separate) user64 per-CPU execution work.
        int slot = smp_rq_pop(cpu);
        if (slot >= 0 && g_rq[cpu].current < 0) g_rq[cpu].current = slot;
    } else if (vec == SMP_TLB_IPI){
        g_cpu[cpu].ipi_tlb++;
        uint64_t cr3;
        __asm__ __volatile__("mov %%cr3,%0" : "=r"(cr3));
        __asm__ __volatile__("mov %0,%%cr3" :: "r"(cr3) : "memory");
    }
    if (g_lapic_smp) lapic_write(LAPIC_REG_EOI, 0);
    return 0;   // resume the interrupted context; no user64 frame switch yet
}

// ---------------------------------------------------------------------
// Per-CPU runqueues.  Slot indexes are g_sched indexes (pkgexec.cpp).
// ---------------------------------------------------------------------
int cpu_index(void){
    // g_my_cpu is a plain global and is written by every AP; reading it on
    // the BSP after AP bring-up returned 1 in tests.  The local APIC ID is
    // genuinely per-CPU, so use it as the source of truth instead.
    if (g_ncpus <= 1) return 0;
    uint32_t id = lapic_id();
    for (int c = 0; c < MAX_CPUS; c++)
        if (g_cpu[c].present && g_cpu[c].apic_id == id) return c;
    return (id < (uint32_t)MAX_CPUS) ? (int)id : 0;
}

static int rq_valid(int rq_idx){ return rq_idx >= 0 && rq_idx < MAX_CPUS; }

void smp_rq_init(void){
    for (int c = 0; c < MAX_CPUS; c++){
        spin_init(&g_rq[c].lock);
        g_rq[c].head = -1;
        g_rq[c].nproc = 0;
        g_rq[c].current = -1;
        g_rq[c].pushed = g_rq[c].popped = g_rq[c].stolen = 0;
        for (int i = 0; i < SMP_RQ_MAX; i++) g_rq[c].q[i] = -1;
    }
    g_my_cpu = 0;
}

int smp_rq_len(int rq_idx){
    if (!rq_valid(rq_idx)) return 0;
    spin_lock(&g_rq[rq_idx].lock);
    int n = g_rq[rq_idx].nproc;
    spin_unlock(&g_rq[rq_idx].lock);
    return n;
}

int smp_rq_push(int rq_idx, int slot_idx){
    if (!rq_valid(rq_idx) || slot_idx < 0 || slot_idx >= 64) return -1;
    cpu_rq_t* q = &g_rq[rq_idx];
    spin_lock(&q->lock);
    if (q->nproc >= SMP_RQ_MAX || q->current == slot_idx){ spin_unlock(&q->lock); return -1; }
    for (int i = 0; i < q->nproc; i++){
        if (q->q[i] == slot_idx){ spin_unlock(&q->lock); return -1; }
    }
    q->q[q->nproc++] = slot_idx;
    if (q->head < 0) q->head = slot_idx;
    q->pushed++;
    spin_unlock(&q->lock);
    return 0;
}

int smp_rq_pop(int rq_idx){
    if (!rq_valid(rq_idx)) return -1;
    cpu_rq_t* q = &g_rq[rq_idx];
    spin_lock(&q->lock);
    if (q->nproc <= 0){ spin_unlock(&q->lock); return -1; }
    int slot = q->q[0];
    for (int i = 1; i < q->nproc; i++) q->q[i - 1] = q->q[i];
    q->nproc--;
    q->head = q->nproc > 0 ? q->q[0] : -1;
    q->popped++;
    spin_unlock(&q->lock);
    return slot;
}

void smp_rq_remove(int rq_idx, int slot_idx){
    if (!rq_valid(rq_idx) || slot_idx < 0) return;
    cpu_rq_t* q = &g_rq[rq_idx];
    spin_lock(&q->lock);
    for (int i = 0; i < q->nproc; i++){
        if (q->q[i] == slot_idx){
            for (int k = i + 1; k < q->nproc; k++) q->q[k - 1] = q->q[k];
            q->nproc--;
            break;
        }
    }
    if (q->current == slot_idx) q->current = -1;
    q->head = q->nproc > 0 ? q->q[0] : -1;
    spin_unlock(&q->lock);
}

int smp_rq_slot_cpu(int slot_idx){
    for (int c = 0; c < MAX_CPUS; c++){
        if (g_rq[c].current == slot_idx) return c;
        for (int i = 0; i < g_rq[c].nproc; i++)
            if (g_rq[c].q[i] == slot_idx) return c;
    }
    return -1;
}

int smp_rq_pick_target(int hint_slot){
    int best = 0;
    int best_n = 0x7FFFFFFF;
    int start = (hint_slot >= 0) ? (hint_slot % g_ncpus) : 0;
    for (int k = 0; k < g_ncpus; k++){
        int c = (start + k) % g_ncpus;
        if (c < 0 || c >= MAX_CPUS) continue;
        if (!g_cpu[c].present) continue;
        int n = smp_rq_len(c);
        if (n < best_n){ best_n = n; best = c; }
    }
    return best;
}

int smp_rq_steal(int from_idx, int to_idx){
    if (!rq_valid(from_idx) || !rq_valid(to_idx) || from_idx == to_idx) return -1;
    if (g_rq[from_idx].nproc < 2) return -1;
    if (g_rq[to_idx].nproc >= g_rq[from_idx].nproc - 1) return -1;
    int slot = smp_rq_pop(from_idx);
    if (slot < 0) return -1;
    // g_sched[slot].cpu is the ownership truth the scheduler ticks read.
    // Without this, a stolen slot would still be executed by its old CPU.
    pkg_sched_on_move(slot, to_idx);
    spin_lock(&g_rq[to_idx].lock);
    g_rq[to_idx].q[g_rq[to_idx].nproc++] = slot;
    if (g_rq[to_idx].head < 0) g_rq[to_idx].head = slot;
    g_rq[to_idx].stolen++;
    spin_unlock(&g_rq[to_idx].lock);
    return 0;
}

void smp_load_balance(void){
    if (g_ncpus <= 1) return;
    for (int dst = 0; dst < g_ncpus; dst++){
        if (!g_cpu[dst].present || smp_rq_len(dst) >= 2) continue;
        for (int src = 0; src < g_ncpus; src++){
            if (src == dst || !g_cpu[src].present) continue;
            if (smp_rq_steal(src, dst) != 0) continue;
            uint8_t apic = (uint8_t)g_cpu[dst].apic_id;
            smp_send_resched(apic);
            return;   // one migration per tick: keep IRQ context short
        }
    }
}

// ---------------------------------------------------------------------
// AP entry.  Called from ap_trampoline.asm with idx in rdi and IF=0.
// ---------------------------------------------------------------------
extern "C" void k64_ap_idt_load(void);

// AP scheduler loop.  Runs on the AP's OWN kernel stack (see k64_ap_enter),
// never on TSS.RSP0 -- a ring3 syscall loads RSP0 and would overwrite these
// frames.  Polled on purpose: the console/compositor remain BSP-only, and
// an IPI only needs to set g_cpu[].ipi_resched for diagnostics.
static void ap_sched_loop(int idx){
    for (;;){
        g_cpu[idx].ticks++;
        // A ring3 trip returns with the saved user RFLAGS (IF=0).  Restore
        // IF before halting/ticking so RESCHED and TLB IPIs can still land.
        __asm__ __volatile__("sti" ::: "memory");
        if (!pkg_sched_has_work(idx)){
            // IPI wakes this AP when a slot is queued or migrated.  Halting
            // instead of spinning keeps a slow host's BSP console responsive.
            __asm__ __volatile__("hlt" ::: "memory");
            continue;
        }
        pkg_sched_tick_cpu(idx);
        // Runaway guard, not a correctness mechanism: an unthrottled AP
        // can issue ~1000 ring3 trips/sec and starve the BSP's GUI frame
        // loop (and its polled COM1 console) on a slow host.  The budget
        // is deliberately generous: even a 10x slower CPU still gets a
        // useful tick rate, while the BSP keeps its frame cadence.
        smp_io_delay(200000);
    }
}

extern "C" void ap_main(int idx){
    serial_puts("M");
    if (idx < 0 || idx >= MAX_CPUS) idx = 0;
    if (!g_cpu[idx].present){
        g_cpu[idx].present = 1;
        g_cpu[idx].apic_id = lapic_id();
        g_my_cpu = idx;
        __sync_fetch_and_add(&g_aps_done, 1);
    } else {
        g_my_cpu = idx;
    }
    // The AP arrives with no IDT and IF=0, and with the trampoline's
    // 5-entry GDT.  Reload the BSP GDT and load THIS CPU's TSS before any
    // gate can switch to ring 0 (including the software int 0x50 below).
    lapic_init();
    serial_puts("D"); serial_hex(lapic_read(LAPIC_REG_SIVR));
    k64_ap_tss_load(idx);   // g_ncpus is still 1; use the trampoline's idx
    serial_puts("G");
    user64_init_cpu(idx);   // per-CPU RSP0; stacks were preallocated by BSP
    k64_ap_idt_load();
    serial_puts("E");
    uint64_t rflags = 0;
    // k64_ap_idt_load() installs the gates; enable IF here, in the same
    // asm block that snapshots it, so the snapshot cannot be taken before
    // the interrupt enable has actually taken effect.
    __asm__ __volatile__("sti\n\tpushfq\n\tpop %0" : "=r"(rflags));
    g_cpu[idx].idle_halt = rflags;   // diagnostics: IF bit must be set
    serial_puts("F"); serial_hex((uint32_t)rflags);
    // One-shot software IPI on the AP proves its own IDT/gate/stack path.
    __asm__ __volatile__("int $0x50");
    serial_puts("I");

    serial_puts("A");
    serial_puts("B");
    // Leave the 4 KiB trampoline stack.  user64 stacks were preallocated by
    // the BSP after heap_init(), so this is a pure lookup -- no kmalloc on
    // a stack that was never sized for the allocator.
    const uint64_t st = user64_ap_stack_top(idx);
    if (st){
        k64_ap_enter(st, (uint64_t)(uintptr_t)&ap_sched_loop, (uint64_t)(uintptr_t)idx);
    }
    // Fallback only: if the stack allocation failed, keep the old probe so
    // the AP remains alive and visible to smpstat.
    ap_sched_loop(idx);
}

// ---------------------------------------------------------------------
// BSP bring-up.  Kept as the opt-in 0x5029 probe: the default VM path is
// single-core, so this cannot regress the known-good image.
// ---------------------------------------------------------------------
static void wake_ap(uint8_t apic, uint8_t vec){
    smp_lapic_ipi(apic, 0x00000500, 0); smp_io_delay(1000000); // INIT edge
    uint32_t esr0 = lapic_read(LAPIC_REG_ESR);
    smp_lapic_ipi(apic, 0x00000600, vec); smp_io_delay(500000); // SIPI
    uint32_t esr1 = lapic_read(LAPIC_REG_ESR);
    smp_lapic_ipi(apic, 0x00000600, vec); smp_io_delay(500000); // SIPI retry
    uint32_t esr2 = lapic_read(LAPIC_REG_ESR);
    serial_puts("[SMP] apic "); serial_dec((uint32_t)apic);
    serial_puts(" ESR0="); serial_hex(esr0);
    serial_puts(" ESR1="); serial_hex(esr1);
    serial_puts(" ESR2="); serial_hex(esr2);
    serial_puts("\n");
}
static void wake_all_sipi(uint8_t vec){
    smp_lapic_ipi_shorthand(0x00000600, vec); smp_io_delay(500000);
    uint32_t esr1 = lapic_read(LAPIC_REG_ESR);
    smp_lapic_ipi_shorthand(0x00000600, vec); smp_io_delay(500000);
    uint32_t esr2 = lapic_read(LAPIC_REG_ESR);
    serial_puts("[SMP] broadcast SIPI ESR1="); serial_hex(esr1);
    serial_puts(" ESR2="); serial_hex(esr2); serial_puts("\n");
}

extern uint8_t _binary_build_ap_trampoline_bin_start[];
extern uint8_t _binary_build_ap_trampoline_bin_end[];

void smp_init(void){
    serial_puts("[SMP] init\n");
    smp_rq_init();
    {
        uint32_t a=0,b=0,c=0,d=0;
        __asm__ __volatile__("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(1));
        if (c & (1u << 31)){
            if (*(volatile uint8_t*)0x5029u != 1u){
                g_ncpus = 1;
                g_cpu[0].present = 1;
                g_cpu[0].apic_id = 0;
                g_my_cpu = 0;
                serial_puts("[SMP] VM detected - single-core (AP bring-up skipped)\n");
                return;
            }
            serial_puts("[SMP] VM detected but 0x5029=1: probing AP bring-up\n");
        }
    }
    lapic_init();
    uint32_t bsp_id = lapic_id();
    serial_puts("[SMP] SPIV="); serial_hex(lapic_read(LAPIC_REG_SIVR)); serial_puts("\n");
    serial_puts("[SMP] BSP apic_id="); serial_dec(bsp_id); serial_puts("\n");

    g_cpu[0].present = 1;
    g_cpu[0].apic_id = bsp_id;
    g_my_cpu = 0;

    uint8_t* dst = (uint8_t*)(uintptr_t)TRAMP_PHYS;
    uint8_t* src = _binary_build_ap_trampoline_bin_start;
    uint8_t* end = _binary_build_ap_trampoline_bin_end;
    uint32_t sz = (uint32_t)(end - src);
    for (uint32_t i = 0; i < sz; i++) dst[i] = src[i];

    serial_puts("[SMP] trampoline src_pa="); serial_hex((uint32_t)(uintptr_t)src);
    serial_puts(" sz="); serial_dec(sz); serial_puts("\n");

    uint64_t cr3_val;
    __asm__ __volatile__("movq %%cr3,%0" : "=r"(cr3_val));
    *(uint32_t*)&dst[2] = (uint32_t)cr3_val;
    *(uint64_t*)&dst[10] = (uint64_t)(uintptr_t)&ap_main;
    serial_puts("[SMP] patched cr3="); serial_hex((uint32_t)cr3_val);
    serial_puts(" ap_main="); serial_hex((uint32_t)(uintptr_t)&ap_main); serial_puts("\n");

    uint8_t tramp_vec = (uint8_t)((TRAMP_PHYS >> 12) & 0xFF);
    serial_puts("[SMP] trampoline vector=0x");
    { const char* h="0123456789ABCDEF"; char hb[3]; hb[0]=h[(tramp_vec>>4)&0xF]; hb[1]=h[tramp_vec&0xF]; hb[2]=0; serial_puts(hb); }
    serial_puts("\n");

    for (int ap = 0; ap < 4; ap++){
        if ((uint32_t)ap == bsp_id) continue;
        *(uint32_t*)&dst[6] = (uint32_t)ap;
        wake_ap((uint8_t)ap, tramp_vec);
    }
    wake_all_sipi(tramp_vec);

    uint32_t wait = 0;
    while (wait < 80000){
        smp_io_delay(1000); wait++;
        if (g_aps_done >= 3) break;  // fast exit on the 4-vCPU test topology
        if ((wait & 0x3FFF) == 0){
            serial_puts("[SMP] waiting aps_done="); serial_dec((uint32_t)g_aps_done); serial_puts("\n");
        }
    }
    g_ncpus = 1 + (int)g_aps_done;
    serial_puts("[SMP] online cpus="); serial_dec((uint32_t)g_ncpus); serial_puts("\n");
}
