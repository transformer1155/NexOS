/* =====================================================================
 *  svm/pit_model.h -- 8254 programmable interval timer, TSC-driven
 * ---------------------------------------------------------------------
 *  Why a PIT is not optional here: with `acpi=off` there is no HPET and no
 *  PM timer, and `calibrate_APIC_clock()` needs *some* physical reference
 *  before it will program the LAPIC timer.  Without one the kernel boots
 *  with a clocksource (our tsc_early_khz) but no clock event device, so
 *  nothing ever arms the LAPIC and an idle guest sleeps forever in HLT --
 *  which is exactly what the serial log showed.
 *
 *  Modelling it is also how the legacy path works at all: channel 0 in
 *  mode 2/3 is the IRQ0 source, and `pit_calibrate_tsc()` uses channel 2
 *  in mode 0 with the counter latch command.
 *
 *  The counter is derived from the TSC rather than from a real 1.193182 MHz
 *  oscillator, because that is the only clock we can read.  That makes the
 *  guest's notion of a second equal to `tsc_early_khz` TSC ticks, which is
 *  self-consistent by construction: whatever frequency we tell the kernel,
 *  the PIT it measures back agrees.
 * ===================================================================== */
#ifndef NEXOS_SVM_PIT_MODEL_H
#define NEXOS_SVM_PIT_MODEL_H

#include <stdint.h>

#define PIT_HZ          1193182u

typedef struct {
    uint32_t reload[3];
    uint32_t mode[3];          /* 0..5                                        */
    uint32_t rw[3];            /* 0 = latch cmd, 1 = LSB, 2 = MSB, 3 = LSB/MSB */
    uint8_t  wr_hi_next[3];    /* 1 = the next data write is the MSB half      */
    uint8_t  rd_hi_next[3];    /* 1 = the next data read is the MSB half       */
    uint8_t  pending_lo[3];
    uint8_t  has_latch[3];
    uint32_t latch[3];
    uint64_t base[3];          /* TSC at the most recent reload                */
    uint64_t tsc_hz;
    uint64_t wraps;            /* channel-0 expiries counted so far            */
    uint32_t writes, reads;
} pit_model;

static void pit_init(pit_model* p, uint64_t tsc_hz)
{
    for (uint32_t i = 0; i < 3u; i++){
        p->reload[i] = 0u;
        p->mode[i] = 0u;
        p->rw[i] = 3u;
        p->wr_hi_next[i] = 0u;
        p->rd_hi_next[i] = 0u;
        p->pending_lo[i] = 0u;
        p->has_latch[i] = 0u;
        p->latch[i] = 0u;
        p->base[i] = 0u;
    }
    p->tsc_hz = tsc_hz ? tsc_hz : 2500000000ull;
    p->wraps = 0u;
    p->writes = p->reads = 0u;
}

static uint32_t pit_reload_of(const pit_model* p, uint32_t ch)
{
    /* A reload of 0 means 65536 on real hardware. */
    return p->reload[ch] ? p->reload[ch] : 65536u;
}

/* Number of PIT counts elapsed since the channel was (re)loaded. */
static uint64_t pit_elapsed(const pit_model* p, uint32_t ch, uint64_t now)
{
    if (now <= p->base[ch]) return 0u;
    return ((now - p->base[ch]) * (uint64_t)PIT_HZ) / p->tsc_hz;
}

static uint32_t pit_counter(const pit_model* p, uint32_t ch, uint64_t now)
{
    uint32_t reload = pit_reload_of(p, ch);
    uint64_t n = pit_elapsed(p, ch, now);

    if (p->mode[ch] == 0u || p->mode[ch] == 1u){
        /* One-shot: counts down once and stops at 0. */
        if (n >= (uint64_t)reload) return 0u;
        return (uint32_t)((uint64_t)reload - n);
    }
    /* Mode 2 (rate generator) / 3 (square wave): periodic. */
    return (uint32_t)((uint64_t)reload - (n % (uint64_t)reload));
}

/* Channel 2 output state, which port 0x61 bit 5 reports.  Mode 0 drives it
 * high when the count expires -- that is what pit_calibrate_tsc() polls. */
static uint32_t pit_out2(const pit_model* p, uint64_t now)
{
    uint32_t reload = pit_reload_of(p, 2u);
    if (p->mode[2] == 0u || p->mode[2] == 1u)
        return pit_elapsed(p, 2u, now) >= (uint64_t)reload ? 1u : 0u;
    return (uint32_t)((pit_elapsed(p, 2u, now) % (uint64_t)reload) < ((uint64_t)reload / 2u));
}

/* How many times channel 0 has expired since the last call.  The VMM turns
 * each one into an IRQ0. */
static uint32_t pit_poll(pit_model* p, uint64_t now)
{
    uint32_t reload, m = p->mode[0];
    uint64_t n, wraps, delta;

    if (m != 2u && m != 3u) return 0u;
    reload = pit_reload_of(p, 0u);
    n = pit_elapsed(p, 0u, now);
    wraps = n / (uint64_t)reload;
    if (wraps <= p->wraps) return 0u;
    delta = wraps - p->wraps;
    p->wraps = wraps;
    return (uint32_t)delta;
}

/* Non-consuming variant: "would pit_poll() report something right now?"
 * The VMM needs this while it waits for a halted guest to become runnable
 * again -- calling pit_poll() there would swallow the tick it is waiting
 * for, and the guest would then miss exactly one IRQ per HLT. */
static uint32_t pit_due(const pit_model* p, uint64_t now)
{
    uint32_t reload, m = p->mode[0];
    if (m != 2u && m != 3u) return 0u;
    reload = pit_reload_of(p, 0u);
    return (pit_elapsed(p, 0u, now) / (uint64_t)reload) > p->wraps ? 1u : 0u;
}

/* Write to the mode/command register (port 0x43). */
static void pit_write_cmd(pit_model* p, uint8_t c, uint64_t now)
{
    uint32_t ch = (uint32_t)(c >> 6) & 3u;
    uint32_t rw = (uint32_t)((c >> 4) & 3u);

    p->writes++;
    if (ch == 3u){
        /* Read-back command (8254 only): latch one or more counters. */
        for (uint32_t i = 0; i < 3u; i++){
            if (c & (uint8_t)(2u << i)){
                p->latch[i] = pit_counter(p, i, now);
                p->has_latch[i] = 1u;
                p->rd_hi_next[i] = 0u;
            }
        }
        return;
    }
    if (rw == 0u){
        /* Counter latch: freeze the current count, leave the mode alone. */
        p->latch[ch] = pit_counter(p, ch, now);
        p->has_latch[ch] = 1u;
        p->rd_hi_next[ch] = 0u;
        return;
    }
    p->rw[ch]          = rw;
    p->mode[ch]        = (uint32_t)((c >> 1) & 7u);
    p->wr_hi_next[ch]  = 0u;      /* the next data byte is the low half */
    p->rd_hi_next[ch]  = 0u;      /* as is the next data byte we return */
}

/* Write to a data port (0x40..0x42). */
static void pit_write_data(pit_model* p, uint32_t ch, uint8_t v, uint64_t now)
{
    p->writes++;
    if (ch > 2u) return;

    if (p->rw[ch] == 1u){
        p->reload[ch] = (uint32_t)v;
    } else if (p->rw[ch] == 2u){
        p->reload[ch] = (uint32_t)v << 8;
    } else if (!p->wr_hi_next[ch]){
        p->pending_lo[ch] = v;
        p->wr_hi_next[ch] = 1u;
        return;                    /* wait for the high half */
    } else {
        p->reload[ch] = (uint32_t)p->pending_lo[ch] | ((uint32_t)v << 8);
        p->wr_hi_next[ch] = 0u;
    }
    p->base[ch] = now;
    if (ch == 0u) p->wraps = 0u;
}

/* Read a data port (0x40..0x42). */
static uint8_t pit_read_data(pit_model* p, uint32_t ch, uint64_t now)
{
    uint32_t v;
    uint8_t  out;

    p->reads++;
    if (ch > 2u) return 0xFFu;

    v = p->has_latch[ch] ? p->latch[ch] : pit_counter(p, ch, now);

    if (p->rw[ch] == 1u) return (uint8_t)(v & 0xFFu);
    if (p->rw[ch] == 2u) return (uint8_t)((v >> 8) & 0xFFu);

    if (!p->rd_hi_next[ch]){
        out = (uint8_t)(v & 0xFFu);
        p->rd_hi_next[ch] = 1u;
    } else {
        out = (uint8_t)((v >> 8) & 0xFFu);
        p->rd_hi_next[ch] = 0u;
        p->has_latch[ch] = 0u;     /* both halves consumed */
    }
    return out;
}

#endif /* NEXOS_SVM_PIT_MODEL_H */
