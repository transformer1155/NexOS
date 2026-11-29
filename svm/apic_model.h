/* =====================================================================
 *  svm/apic_model.h -- IOAPIC + LAPIC state machines, no I/O in here
 * ---------------------------------------------------------------------
 *  These are the two devices a Linux guest insists on finding on the MMIO
 *  bus.  We model only what the kernel actually reads and writes on the
 *  ACPI-less ("virtual wire, no configuration") path:
 *
 *   IOAPIC  0xFEC00000   IOREGSEL / IOWIN, ID, VER, and 24 redirection
 *                        table entries.  `disable_IO_APIC()` walks the
 *                        whole RTE array and masks every entry, so a
 *                        model that only answers VER is not enough: it
 *                        would loop forever over a table that never
 *                        accepts its writes.
 *
 *   LAPIC   0xFEE00000   ID/VER/TPR/EOI/SVR/ISR/IRR/TMR, the LVT block,
 *                        and a periodic timer modelled against the real
 *                        TSC so the guest's own calibration produces
 *                        consistent numbers.
 *
 *  Everything here is a pure function of state plus a "now" timestamp, so
 *  `svm/test_mmio.cpp` can drive it on the host without a VM.
 * ===================================================================== */
#ifndef NEXOS_SVM_APIC_MODEL_H
#define NEXOS_SVM_APIC_MODEL_H

#include <stdint.h>

#define APIC_IOAPIC_BASE   0xFEC00000u
#define APIC_LAPIC_BASE    0xFEE00000u
#define APIC_WINDOW        0x1000u     /* both devices decode 4 KiB       */

/* LAPIC timer clock: one timer tick per APIC_TSC_DIV TSC ticks, before the
 * guest's own divide configuration is applied.
 *
 * The value is 2 on purpose.  x86 APIC timers have historically run at half
 * the core clock, and Linux carries that assumption in
 * lapic_timer_frequency.  Choosing 2 means the kernel reaches the same
 * number whether it *assumes* tsc/2 or *measures* our CCR register
 * decrementing -- there is then no way for the two to disagree, which would
 * otherwise show up as a tick rate that is off by a constant factor. */
#define APIC_TSC_DIV       2u

/* ---- IOAPIC ---------------------------------------------------------- */
typedef struct {
    uint32_t sel;          /* IOREGSEL                               */
    uint32_t reg[64];      /* 0x00..0x3F: ID, VER, ARB, RTE lo/hi    */
    uint32_t reads, writes;
    /* High-water marks.  `disable_IO_APIC()` masks every entry again on the
     * way out, so the final table says nothing about whether the kernel
     * ever used it.  These two remember that it did. */
    uint32_t unmasked;     /* times an RTE was written with MASK clear */
    uint32_t pin_seen;     /* highest GSI ever left unmasked          */
} apic_ioapic;

static void ioapic_init(apic_ioapic* d)
{
    for (uint32_t i = 0; i < 64u; i++) d->reg[i] = 0u;
    d->sel = 0u;
    d->reads = d->writes = 0u;
    d->unmasked = d->pin_seen = 0u;
    d->reg[0x00] = 0x00000000u;             /* ID 0          */
    d->reg[0x01] = 0x00170011u;             /* VER 0x11, 24 redir entries */
    /* All 24 RTEs start masked, exactly like a reset IOAPIC. */
    for (uint32_t i = 0; i < 24u; i++) d->reg[0x10u + 2u * i + 1u] = 0x00010000u;
}

static uint32_t ioapic_read(apic_ioapic* d, uint32_t off)
{
    d->reads++;
    if ((off & 0xFF0u) == 0x000u) return d->sel & 0xFFu;
    if ((off & 0xFF0u) == 0x010u) {
        uint32_t idx = d->sel & 0xFFu;
        if (idx == 0x01u) return 0x00170011u;   /* VER is read-only */
        if (idx < 64u) return d->reg[idx];
    }
    return 0u;
}

static void ioapic_write(apic_ioapic* d, uint32_t off, uint32_t val)
{
    d->writes++;
    if ((off & 0xFF0u) == 0x000u) { d->sel = val & 0xFFu; return; }
    if ((off & 0xFF0u) == 0x010u) {
        uint32_t idx = d->sel & 0xFFu;
        if (idx == 0x01u) return;               /* VER: read-only */
        if (idx < 64u) d->reg[idx] = val;
        /* Redirection low words are the even indices from 0x10 up. */
        if (idx >= 0x10u && idx < 0x40u && (idx & 1u) == 0u && !(val & 0x00010000u)) {
            d->unmasked++;
            uint32_t gsi = (idx - 0x10u) >> 1;
            if (gsi > d->pin_seen) d->pin_seen = gsi;
        }
    }
}

/* Which vector would an assertion on `gsi` deliver?  0 means "nothing to
 * deliver": the entry is masked, unrouted, or uses a delivery mode we do
 * not emulate (NMI/INIT/SMI have no vector in the low byte).
 *
 * This is the piece that only matters once a MADT exists: in
 * APIC_VIRTUAL_WIRE_NO_CONFIG Linux never programs a redirection entry, so
 * the whole table stayed at "masked" and the old code could ignore it.  In
 * APIC_SYMMETRIC_IO every leg of the timer path (PIT/IRQ0 included) is
 * delivered through this table instead of the 8259. */
static uint32_t ioapic_route(const apic_ioapic* d, uint32_t gsi)
{
    if (gsi >= 24u) return 0u;
    uint32_t lo = d->reg[0x10u + 2u * gsi];
    if (lo & 0x00010000u) return 0u;            /* MASK         */
    if (((lo >> 8) & 7u) != 0u) return 0u;      /* not Fixed    */
    uint32_t vec = lo & 0xFFu;
    if (vec < 0x20u) return 0u;
    return vec;
}

/* True when at least one RTE is live -- i.e. the guest has taken the APIC
 * path and expects I/O interrupts through the IOAPIC, not the 8259. */
static int ioapic_has_routes(const apic_ioapic* d)
{
    for (uint32_t g = 0u; g < 24u; g++)
        if (ioapic_route(d, g) != 0u) return 1;
    return 0;
}

/* ---- LAPIC ----------------------------------------------------------- */

/* ICR low-word encoding (SDM Vol 3, 10.6.1).  The delivery mode is bits
 * 8..10, the destination shorthand is bits 18..19.  Only three modes mean
 * anything to a VMM with no SMI/NMI model: FIXED and LOWEST_PRIORITY both
 * become "raise `vector` on the target", INIT and STARTUP are the two
 * halves of the MP boot protocol. */
#define APIC_ICR_FIXED        0u
#define APIC_ICR_LOWEST       1u
#define APIC_ICR_SMI          2u
#define APIC_ICR_NMI          4u
#define APIC_ICR_INIT         5u
#define APIC_ICR_STARTUP      6u

#define APIC_ICR_SH_NONE      0u   /* destination is icr_hi[31:24]  */
#define APIC_ICR_SH_SELF      1u
#define APIC_ICR_SH_ALL       2u
#define APIC_ICR_SH_ALL_BUT   3u

typedef struct {
    /* 16-byte register file, indexed by (offset >> 4) & 0xFF. */
    uint32_t id;            /* 0x020 */
    uint32_t ver;           /* 0x030 */
    uint32_t tpr;           /* 0x080 */
    uint32_t ldr;           /* 0x0D0 */
    uint32_t dfr;           /* 0x0E0 */
    uint32_t svr;           /* 0x0F0 */
    uint32_t esr;           /* 0x280 */
    uint32_t lvt_cmci;      /* 0x2F0 */
    uint32_t icr_lo;        /* 0x300 */
    uint32_t icr_hi;        /* 0x310 */
    uint32_t lvt_timer;     /* 0x320 */
    uint32_t lvt_thermal;   /* 0x330 */
    uint32_t lvt_perf;      /* 0x340 */
    uint32_t lvt_lint0;     /* 0x350 */
    uint32_t lvt_lint1;     /* 0x360 */
    uint32_t lvt_error;     /* 0x370 */
    uint32_t timer_icr;     /* 0x380 */
    uint32_t timer_dcr;     /* 0x3E0 */

    uint32_t isr[8];        /* 0x100..0x170, 256 bits */
    uint32_t irr[8];        /* 0x200..0x270           */
    uint32_t tmr[8];        /* 0x180..0x1F0           */

    /* Timer bookkeeping, all in TSC units. */
    uint64_t timer_tsc_base;
    uint64_t timer_period_tsc;   /* 0 = not armed                  */
    uint8_t  timer_periodic;
    /* TSC-deadline mode (LVT timer mode bits == 2): the guest arms the
     * timer by writing an absolute TSC expiry into MSR 0x6E0 instead of a
     * relative count into TMICT.  0 = not armed.  This matters because the
     * kernel skips the whole calibrate_APIC_clock()/verify path when the
     * CPU advertises TSC-deadline, and that verify is exactly what fails
     * under this VMM (it requires the ~100 ms calibration window to be
     * 100 ms of wall time +-8%, which nested-VMEXIT jitter breaks). */
    uint64_t timer_deadline_tsc;
    uint8_t  timer_fired_once;

    /* Counters the acceptance script reads. */
    uint32_t reads, writes, eoi_count, ticks, injected;
    /* Last LVT Timer value written with the mask bit clear.  The kernel
     * masks the timer again when it parks the clockevent at shutdown, so
     * the final lvt_timer says "masked" even after a whole run of ticks. */
    uint32_t lvt_active;

    /* ICR bookkeeping.  `icr_sends` counts writes with bit 15 set (one IPI
     * transaction each); the three below record *which* transaction, which
     * is the whole point of the SMP path: the kernel discovers the APs from
     * the MADT and then fires INIT-SIPI-SIPI at each one.  A VMM that never
     * sees icr_sipi fail to start a CPU, so these are the counters that make
     * "did we get the boot protocol drive-by" answerable from the report. */
    uint32_t icr_sends;
    uint32_t icr_init;
    uint32_t icr_sipi;
    uint32_t icr_last_dest;
    uint32_t icr_last_vec;
} apic_lapic;

/* Divide configuration encoding, per the SDM. */
static uint32_t lapic_div_factor(uint32_t dcr)
{
    switch (dcr & 0x0Bu) {
    case 0x0u: return 2u;
    case 0x1u: return 4u;
    case 0x2u: return 8u;
    case 0x3u: return 16u;
    case 0x8u: return 32u;
    case 0x9u: return 64u;
    case 0xAu: return 128u;
    case 0xBu: return 1u;
    default:   return 2u;
    }
}

static void lapic_init(apic_lapic* l, uint32_t id)
{
    l->id = id & 0xFFu;
    l->ver = 0x00050014u;        /* version 0x14, 6 LVT entries, no EOI bcast */
    l->tpr = 0u;
    l->ldr = (uint32_t)(1u << (id & 0xFFu));   /* flat model, logical id  */
    l->dfr = 0xFFFFFFFFu;                      /* flat                   */
    l->svr = 0x000000FFu;                      /* reset: APIC disabled   */
    l->esr = 0u; l->lvt_cmci = 0u; l->icr_lo = 0u; l->icr_hi = 0u;
    l->lvt_timer = 0x00010000u;   /* masked */
    l->lvt_thermal = 0x00010000u;
    l->lvt_perf = 0x00010000u;
    l->lvt_lint0 = 0x00010700u;   /* ExtINT, masked */
    l->lvt_lint1 = 0x00000400u;   /* NMI, masked    */
    l->lvt_error = 0x00010000u;
    l->timer_icr = 0u;
    l->timer_dcr = 0x0Bu;         /* divide by 1 */
    for (uint32_t i = 0; i < 8u; i++) { l->isr[i] = 0u; l->irr[i] = 0u; l->tmr[i] = 0u; }
    l->timer_tsc_base = 0u;
    l->timer_period_tsc = 0u;
    l->timer_periodic = 0u;
    l->timer_deadline_tsc = 0u;
    l->timer_fired_once = 0u;
    l->reads = l->writes = l->eoi_count = l->ticks = l->injected = 0u;
    l->lvt_active = 0u;
    l->icr_sends = l->icr_init = l->icr_sipi = 0u;
    l->icr_last_dest = l->icr_last_vec = 0u;
}

static void lapic_set_bit(uint32_t* arr, uint32_t vec)
{
    if (vec < 256u) arr[vec >> 5] |= (uint32_t)1u << (vec & 31u);
}

static void lapic_clear_bit(uint32_t* arr, uint32_t vec)
{
    if (vec < 256u) arr[vec >> 5] &= ~((uint32_t)1u << (vec & 31u));
}

static int lapic_test_bit(const uint32_t* arr, uint32_t vec)
{
    if (vec >= 256u) return 0;
    return (arr[vec >> 5] >> (vec & 31u)) & 1u;
}

/* Highest-priority pending vector.  x86 APIC priority is the *high* nibble
 * of the vector (PPR = ISRV[7:4] << 4), so a larger vector number wins --
 * the old "lowest wins" loop was exactly backwards.  That starved every
 * SMP IPI: the local APIC timer uses vector 0xEC while CALL_FUNCTION_SINGLE
 * is 0xFB and RESCHEDULE is 0xFD, so as long as the timer kept re-arming IRR
 * bit 0xEC the kernel's csd IPIs were never delivered, cpuhp never pushed
 * CPU1 to ONLINE and "CPU1 is up" never printed.  Returns 0 when nothing is
 * pending or the APIC is software-disabled. */
static uint32_t lapic_pending(const apic_lapic* l)
{
    if (!(l->svr & 0x100u)) return 0u;          /* SVR.APIC_enable */
    for (uint32_t v = 255u; v != 0u; v--)
        if (lapic_test_bit(l->irr, v)) return v;
    return 0u;
}

/* Hand the highest-priority IRR bit to the CPU: IRR -> ISR.  The VMM calls
 * this at the moment it injects the vector through V_IRQ, because that is
 * when the architectural "interrupt is in service" transition happens.
 * Without it an EOI from the guest would have nothing to clear, which shows
 * up as a guest that acknowledges interrupts but never stops seeing them. */
static uint32_t lapic_accept(apic_lapic* l)
{
    uint32_t vec = lapic_pending(l);
    if (vec == 0u) return 0u;
    lapic_clear_bit(l->irr, vec);
    lapic_set_bit(l->isr, vec);
    l->injected++;
    return vec;
}

/* Highest-priority pending vector that is NOT already in service.
 *
 * The delivery loop needs this rather than lapic_pending().  With the plain
 * version, if the highest pending vector happens to be one already in the
 * ISR, the caller's "is it in service?" guard rejects it and the function
 * returns having delivered nothing -- so every lower-priority vector sits in
 * the IRR for as long as that state lasts.  That is exactly how the virtio
 * completion (vector 0x21) was starved by the LAPIC timer (0xEC): the timer
 * re-arms its IRR bit far more often than the guest EOIs it, and the device
 * interrupt was therefore never taken. */
static uint32_t lapic_pending_deliverable(const apic_lapic* l)
{
    if (!(l->svr & 0x100u)) return 0u;
    for (uint32_t v = 255u; v != 0u; v--)
        if (lapic_test_bit(l->irr, v) && !lapic_test_bit(l->isr, v)) return v;
    return 0u;
}

/* Same transition as lapic_accept(), for a vector chosen by the caller. */
static uint32_t lapic_accept_vec(apic_lapic* l, uint32_t vec)
{
    if (vec == 0u || vec >= 256u) return 0u;
    lapic_clear_bit(l->irr, vec);
    lapic_set_bit(l->isr, vec);
    l->injected++;
    return vec;
}

/* Number of TSC ticks between two expiries of the current programming. */
static uint64_t lapic_period_tsc(const apic_lapic* l)
{
    if (l->timer_icr == 0u) return 0u;
    return (uint64_t)l->timer_icr * (uint64_t)APIC_TSC_DIV *
           (uint64_t)lapic_div_factor(l->timer_dcr);
}

static uint32_t lapic_ccr(const apic_lapic* l, uint64_t now)
{
    uint64_t per_unit;
    if (l->timer_icr == 0u) return 0u;

    per_unit = (uint64_t)APIC_TSC_DIV * (uint64_t)lapic_div_factor(l->timer_dcr);
    uint64_t units = (now > l->timer_tsc_base) ? (now - l->timer_tsc_base) : 0u;
    units /= per_unit;

    if (l->timer_periodic) {
        uint64_t rem = units % (uint64_t)l->timer_icr;
        return (uint32_t)((uint64_t)l->timer_icr - rem);
    }
    if (units >= (uint64_t)l->timer_icr) return 0u;
    return (uint32_t)((uint64_t)l->timer_icr - units);
}

static uint32_t lapic_read(apic_lapic* l, uint32_t off, uint64_t now)
{
    uint32_t idx = (off >> 4) & 0xFFu;
    l->reads++;

    if (idx >= 0x10u && idx < 0x18u) return l->isr[idx - 0x10u];
    if (idx >= 0x18u && idx < 0x20u) return l->tmr[idx - 0x18u];
    if (idx >= 0x20u && idx < 0x28u) return l->irr[idx - 0x20u];

    switch (off & 0xFF0u) {
    /* The xAPIC ID register carries the id in bits 24..31, and the kernel's
     * read_apic_id() shifts right by 24.  Returning the bare id made every
     * CPU read 0, so a booted AP could not tell itself from the BSP -- the
     * single most confusing way for an SMP bring-up to fail. */
    case 0x020u: return (l->id & 0xFFu) << 24;
    case 0x030u: return l->ver;
    case 0x080u: return l->tpr;
    case 0x0B0u: return 0u;                 /* EOI: write-only */
    case 0x0D0u: return l->ldr;
    case 0x0E0u: return l->dfr;
    case 0x0F0u: return l->svr;
    case 0x280u: return l->esr;
    case 0x2F0u: return l->lvt_cmci;
    case 0x300u: return l->icr_lo;
    case 0x310u: return l->icr_hi;
    case 0x320u: return l->lvt_timer;
    case 0x330u: return l->lvt_thermal;
    case 0x340u: return l->lvt_perf;
    case 0x350u: return l->lvt_lint0;
    case 0x360u: return l->lvt_lint1;
    case 0x370u: return l->lvt_error;
    case 0x380u: return l->timer_icr;
    case 0x390u: return lapic_ccr(l, now);
    case 0x3E0u: return l->timer_dcr;
    default:     return 0u;
    }
}

/* Decode an ICR transaction that has just been written.
 *
 * `l` is the LAPIC that issued it, so a self-targeted shorthand resolves
 * here.  The return value is the *destination APIC id* when shorthand is
 * NONE or SELF, and -1 for the two broadcast shorthands (2 = all, 3 = all
 * but self) -- the caller is the one that knows how many CPUs exist, so it
 * is the caller's job to fan those out.  `*mode` and `*vec` are the decoded
 * delivery mode and vector.
 *
 * Splitting this out of lapic_write() keeps the model free of any notion of
 * "the other CPUs": svm/test_mmio.cpp can assert on the decode without a
 * second VMCB existing, and the VMM keeps the policy. */
static int lapic_icr_decode(const apic_lapic* l, uint32_t icr_lo,
                            uint32_t icr_hi, uint32_t* mode, uint32_t* vec)
{
    uint32_t sh = (icr_lo >> 18) & 3u;
    *mode = (icr_lo >> 8) & 7u;
    *vec  = icr_lo & 0xFFu;

    if (sh == APIC_ICR_SH_SELF) return (int)l->id;
    if (sh == APIC_ICR_SH_ALL) return -1;            /* broadcast        */
    if (sh == APIC_ICR_SH_ALL_BUT) return -2;        /* broadcast - self */
    return (int)((icr_hi >> 24) & 0xFFu);
}

/* Does this transaction deliver a normal interrupt vector to a CPU?
 * INIT and STARTUP are state transitions, not vector deliveries; NMI/SMI
 * have no vector either. */
static int lapic_icr_is_vector(uint32_t mode)
{
    return mode == APIC_ICR_FIXED || mode == APIC_ICR_LOWEST;
}

/* Is this ICR-low write an IPI at all?
 *
 * The xAPIC ICR has NO "send" bit -- writing the register *is* the send,
 * and bit 15 is the trigger mode, not a doorbell.  That distinction cost a
 * debugging session: INIT is level-triggered (bit 15 set) and got through,
 * while STARTUP is edge-triggered (bit 15 clear) and was silently dropped,
 * so a guest that sent INIT-SIPI-SIPI looked like it only ever sent INIT
 * and then went quiet.  The earlier `val & 0x8000` test therefore had to go.
 *
 * What is left is a validity filter: a vector delivery needs a real vector
 * (>= 0x20, the first one the CPU can actually take), and NMI/SMI are modes
 * this model does not implement. */
static int lapic_icr_is_send(uint32_t val)
{
    uint32_t mode = (val >> 8) & 7u;
    if (mode == APIC_ICR_INIT || mode == APIC_ICR_STARTUP) return 1;
    if (lapic_icr_is_vector(mode)) return (val & 0xFFu) >= 0x20u;
    return 0;
}

static void lapic_write(apic_lapic* l, uint32_t off, uint32_t val, uint64_t now)
{
    l->writes++;
    switch (off & 0xFF0u) {
    case 0x020u: l->id = (val >> 24) & 0xFFu; break;
    case 0x080u: l->tpr = val & 0xFFu; break;
    case 0x0B0u:
        /* EOI: clear the highest in-service vector. */
        for (uint32_t v = 255u; v != 0u; v--) {
            if (lapic_test_bit(l->isr, v)) {
                lapic_clear_bit(l->isr, v);
                lapic_clear_bit(l->tmr, v);
                break;
            }
        }
        l->eoi_count++;
        break;
    case 0x0D0u: l->ldr = val; break;
    case 0x0E0u: l->dfr = val; break;
    case 0x0F0u: l->svr = val; break;
    case 0x280u: l->esr = val; break;
    case 0x2F0u: l->lvt_cmci = val; break;
    case 0x300u: l->icr_lo = val; break;
    case 0x310u: l->icr_hi = val; break;
    case 0x320u:
        l->lvt_timer = val;
        l->timer_periodic  = (uint8_t)(((val >> 17) & 3u) == 1u);
        l->timer_fired_once = 0u;
        if (!(val & 0x10000u)) l->lvt_active = val;
        break;
    case 0x330u: l->lvt_thermal = val; break;
    case 0x340u: l->lvt_perf = val; break;
    case 0x350u: l->lvt_lint0 = val; break;
    case 0x360u: l->lvt_lint1 = val; break;
    case 0x370u: l->lvt_error = val; break;
    case 0x380u:
        l->timer_icr = val;
        l->timer_tsc_base = now;
        l->timer_fired_once = 0u;
        l->timer_period_tsc = lapic_period_tsc(l);
        break;
    case 0x3E0u: l->timer_dcr = val; break;
    default: break;
    }
    /* ICR low word: every write is an IPI transaction.
     *
     * The old body self-delivered on every send, which was fine while the
     * guest had one CPU and wrong the moment a MADT advertises two: the
     * kernel's INIT-SIPI-SIPI to the AP would also raise STARTUP's vector
     * on the BSP it came from.  Now the transaction is decoded and only a
     * genuinely self-targeted vector is delivered locally; anything aimed
     * elsewhere is left for the VMM, which owns the other LAPICs. */
    if ((off & 0xFF0u) == 0x300u && lapic_icr_is_send(val)) {
        uint32_t mode, vec;
        int dest = lapic_icr_decode(l, val, l->icr_hi, &mode, &vec);

        l->icr_sends++;
        l->icr_last_vec  = vec;
        l->icr_last_dest = (dest < 0) ? 0xFFFFFFFFu : (uint32_t)dest;
        if (mode == APIC_ICR_INIT)    l->icr_init++;
        if (mode == APIC_ICR_STARTUP) l->icr_sipi++;

        if (dest == (int)l->id && lapic_icr_is_vector(mode) && vec >= 0x20u)
            lapic_set_bit(l->irr, vec);
    }
}

/* Advance the timer to NOW.  Returns 1 if it raised an interrupt. */
static int lapic_timer_poll(apic_lapic* l, uint64_t now)
{
    uint32_t vec;
    if (l->lvt_timer & 0x10000u) return 0;           /* masked            */
    if (!(l->svr & 0x100u)) return 0;                /* APIC disabled     */

    /* TSC-deadline mode (LVT timer mode bits == 2): the expiry is an
     * absolute TSC value armed through MSR 0x6E0.  One-shot by definition:
     * once it fires the guest must write the MSR again for the next tick,
     * which is exactly how Linux's lapic_timer_set_next_event works. */
    if (((l->lvt_timer >> 17) & 3u) == 2u){
        if (l->timer_deadline_tsc == 0u) return 0;
        if (now < l->timer_deadline_tsc) return 0;
        l->timer_deadline_tsc = 0u;                  /* disarm after fire */
        vec = l->lvt_timer & 0xFFu;
        if (vec == 0u) return 0;
        lapic_set_bit(l->irr, vec);
        lapic_set_bit(l->tmr, vec);
        l->ticks++;
        return 1;
    }

    if (l->timer_icr == 0u) return 0;

    vec = l->lvt_timer & 0xFFu;
    if (vec == 0u) return 0;

    if (l->timer_period_tsc == 0u) l->timer_period_tsc = lapic_period_tsc(l);
    if (l->timer_period_tsc == 0u) return 0;

    if (now - l->timer_tsc_base < l->timer_period_tsc) return 0;

    if (l->timer_periodic) {
        uint64_t periods = (now - l->timer_tsc_base) / l->timer_period_tsc;
        l->timer_tsc_base += periods * l->timer_period_tsc;
    } else {
        if (l->timer_fired_once) return 0;
        l->timer_fired_once = 1u;
    }

    lapic_set_bit(l->irr, vec);
    lapic_set_bit(l->tmr, vec);
    l->ticks++;
    return 1;
}

#endif /* NEXOS_SVM_APIC_MODEL_H */
