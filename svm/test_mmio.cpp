/* =====================================================================
 *  svm/test_mmio.cpp -- host tests for the MMIO plane
 * ---------------------------------------------------------------------
 *  Covers the two halves that a wrong byte in either of would present as
 *  "the guest hung":  the instruction decoder (does it compute the same
 *  effective address the CPU would?) and the APIC models (does the kernel's
 *  own programming sequence do what the SDM says?).
 *
 *  Build:  g++ -std=c++17 -O2 -o /tmp/tmmio svm/test_mmio.cpp && /tmp/tmmio
 * ===================================================================== */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "x86_decode.h"
#include "apic_model.h"
#include "pit_model.h"
#include "acpi_tables.h"

static int g_pass = 0, g_fail = 0;

static void ck(int cond, const char* what)
{
    if (cond) { g_pass++; printf("  PASS  %s\n", what); }
    else      { g_fail++; printf("  FAIL  %s\n", what); }
}

static void ckhex(uint64_t got, uint64_t want, const char* what)
{
    if (got == want) { g_pass++; printf("  PASS  %s (0x%llx)\n", what, (unsigned long long)got); }
    else { g_fail++; printf("  FAIL  %s: got 0x%llx want 0x%llx\n",
                            what, (unsigned long long)got, (unsigned long long)want); }
}

/* A register file with a recognisable value in every GPR, so a wrong base
 * or index register shows up as a wildly different address instead of a
 * coincidentally-correct one. */
static uint64_t gpr[16];
static void fill_gpr(void)
{
    for (uint32_t i = 0; i < 16u; i++) gpr[i] = 0x1000ull * (i + 1u);
    gpr[XR_RAX] = 0xAAAAAAAAAAAAAAAAull;
    gpr[XR_RDX] = 0x2000;   /* the usual MMIO base register */
    gpr[XR_RCX] = 0x0003;
    gpr[XR_R8]  = 0xFEE00000;
}

static xdec_insn dec(const uint8_t* p, uint32_t n, uint64_t rip)
{
    xdec_insn o;
    memset(&o, 0, sizeof(o));
    xdec_mem_insn(p, n, rip, gpr, &o);
    return o;
}

static void test_decode(void)
{
    printf("\n=== instruction decoder ===\n");
    xdec_insn o;

    /* mov (%rdx),%eax -- load dword */
    { const uint8_t c[] = {0x8B, 0x02};
      o = dec(c, sizeof(c), 0x100000);
      ck(o.ok && !o.is_write && o.size == 4 && o.reg == XR_RAX && o.len == 2,
         "mov (%rdx),%eax decoded as a 4-byte load into RAX");
      ckhex(o.ea, 0x2000, "  effective address = RDX"); }

    /* mov %eax,(%rdx) -- store dword */
    { const uint8_t c[] = {0x89, 0x02};
      o = dec(c, sizeof(c), 0x100000);
      ck(o.ok && o.is_write && o.size == 4 && o.reg == XR_RAX,
         "mov %eax,(%rdx) decoded as a 4-byte store from RAX"); }

    /* mov 0x10(%rdx),%eax -- disp8 */
    { const uint8_t c[] = {0x8B, 0x42, 0x10};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.len == 3, "disp8 form length");
      ckhex(o.ea, 0x2010, "  ea = RDX + 0x10"); }

    /* mov 0x1234(%rdx),%eax -- disp32 */
    { const uint8_t c[] = {0x8B, 0x82, 0x34, 0x12, 0x00, 0x00};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.len == 6, "disp32 form length");
      ckhex(o.ea, 0x3234, "  ea = RDX + 0x1234"); }

    /* mov -0x10(%rdx),%eax -- negative disp8 must sign-extend */
    { const uint8_t c[] = {0x8B, 0x42, 0xF0};
      o = dec(c, sizeof(c), 0);
      ckhex(o.ea, 0x1FF0, "  negative disp8 sign-extends"); }

    /* mov %eax,(%rdx,%rcx,4) -- SIB with scale */
    { const uint8_t c[] = {0x89, 0x04, 0x8A};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.is_write, "SIB store decoded");
      ckhex(o.ea, 0x2000 + 0x3 * 4, "  ea = RDX + RCX*4"); }

    /* mov (%rdx,%rcx,1),%eax with no index -- SIB index==4 means none */
    { const uint8_t c[] = {0x8B, 0x04, 0x22};
      o = dec(c, sizeof(c), 0);
      ckhex(o.ea, 0x2000, "  SIB index=4 (RSP) is 'no index', not RSP*1"); }

    /* mov 0x100(%rip),%rax -- RIP-relative, REX.W */
    { const uint8_t c[] = {0x48, 0x8B, 0x05, 0x00, 0x01, 0x00, 0x00};
      o = dec(c, sizeof(c), 0x100000);
      ck(o.ok && o.size == 8, "RIP-relative 8-byte load decoded");
      ckhex(o.ea, 0x100000 + 7 + 0x100, "  ea = RIP + len + disp32"); }

    /* mov %rax,(%rdx) -- REX.W store */
    { const uint8_t c[] = {0x48, 0x89, 0x02};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.is_write && o.size == 8, "REX.W store is 8 bytes wide"); }

    /* mov (%r8),%eax -- REX.B extends the base to r8 */
    { const uint8_t c[] = {0x41, 0x8B, 0x00};
      o = dec(c, sizeof(c), 0);
      ckhex(o.ea, 0xFEE00000, "  REX.B base = R8 (LAPIC base)"); }

    /* mov %r9d,(%rdx) -- REX.R extends the source register to r9 */
    { const uint8_t c[] = {0x44, 0x89, 0x0A};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.reg == XR_R9, "  REX.R source register = R9"); }

    /* 66 8B 02 -- operand size override */
    { const uint8_t c[] = {0x66, 0x8B, 0x02};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.size == 2 && o.len == 3, "66 prefix yields a 2-byte access"); }

    /* movzbl-style 8-bit */
    { const uint8_t c[] = {0x8A, 0x02};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && !o.is_write && o.size == 1, "8-bit load decoded"); }
    { const uint8_t c[] = {0x88, 0x02};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.is_write && o.size == 1, "8-bit store decoded"); }

    /* movabs %rax,0x123456789 -- A3 moffs */
    { const uint8_t c[] = {0x48, 0xA3, 0x00, 0x00, 0x00, 0xF0, 0x00, 0x00, 0x00, 0x00};
      o = dec(c, sizeof(c), 0);
      ck(o.ok && o.is_write && o.size == 8 && o.len == 10, "moffs store decoded");
      ckhex(o.ea, 0xF0000000u, "  moffs absolute address"); }

    /* ---- rejections: guessing here corrupts guest state --------------- */
    { const uint8_t c[] = {0x8B, 0xC1};
      ck(!dec(c, sizeof(c), 0).ok, "register-to-register mov is rejected (no memory operand)"); }
    { const uint8_t c[] = {0x0F, 0xB6, 0x02};   /* movzbl */
      ck(!dec(c, sizeof(c), 0).ok, "two-byte opcode is rejected"); }
    { const uint8_t c[] = {0xC7, 0x02, 0, 0, 0, 0};  /* movl $0,(%rdx) */
      ck(!dec(c, sizeof(c), 0).ok, "C7 /0 immediate store is rejected"); }
    { const uint8_t c[] = {0xF4};
      ck(!dec(c, sizeof(c), 0).ok, "HLT is rejected"); }
    { const uint8_t c[] = {0x8B};
      ck(!dec(c, sizeof(c), 0).ok, "truncated instruction is rejected"); }
    { const uint8_t c[] = {0x8B, 0x82, 0x00, 0x00};  /* needs 4 disp bytes */
      ck(!dec(c, sizeof(c), 0).ok, "truncated disp32 is rejected"); }
}

static void test_ioapic(void)
{
    printf("\n=== IOAPIC ===\n");
    apic_ioapic d;
    ioapic_init(&d);

    ckhex(ioapic_read(&d, 0x00) & 0xFF, 0, "IOREGSEL reads back as 0");
    ckhex(ioapic_read(&d, 0x10), 0x00000000u, "window at sel=0 returns the ID");

    ioapic_write(&d, 0x00, 0x01);                 /* select VER */
    ckhex(ioapic_read(&d, 0x10), 0x00170011u, "VER = 0x11, 24 redirection entries");
    ckhex((ioapic_read(&d, 0x10) >> 16) & 0xFFu, 0x17u, "max redirection entry = 23");

    ioapic_write(&d, 0x10, 0xDEADBEEF);           /* VER is read-only */
    ckhex(ioapic_read(&d, 0x10), 0x00170011u, "VER ignores writes");

    /* disable_IO_APIC() walks every RTE and masks it. */
    for (uint32_t i = 0; i < 24u; i++) {
        ioapic_write(&d, 0x00, 0x10u + 2u * i + 1u);
        ioapic_write(&d, 0x10, 0x00010000u | (0x20u + i));
        ioapic_write(&d, 0x00, 0x10u + 2u * i);
        ioapic_write(&d, 0x10, 0x0000A0u);
    }
    ioapic_write(&d, 0x00, 0x11);
    ckhex(ioapic_read(&d, 0x10) & 0x0001FFFFu, 0x00010020u, "RTE0 high word mask+vector persists");
    ck((d.writes >= 96u), "all 24 RTE writes were accepted (no lost state)");
}

static void test_lapic_static(void)
{
    printf("\n=== LAPIC: registers ===\n");
    apic_lapic l;
    lapic_init(&l, 0);

    ckhex(lapic_read(&l, 0x020, 0), 0, "ID 0 reads back where read_apic_id() looks");
    {
        apic_lapic t1;
        lapic_init(&t1, 1u);
        ckhex(lapic_read(&t1, 0x020, 0) >> 24, 1u, "APIC id 1 is visible at bit 24..31");
        lapic_write(&t1, 0x020, 2u << 24, 0);
        ckhex(t1.id, 2u, "ID register write decodes from bit 24..31");
    }
    ckhex(lapic_read(&l, 0x030, 0), 0x00050014u, "VER = 0x14");
    ckhex(lapic_read(&l, 0x0F0, 0), 0x000000FFu, "SVR reset value = 0xFF (APIC disabled)");
    ckhex(lapic_read(&l, 0x080, 0), 0, "TPR reset value = 0");

    ck(lapic_pending(&l) == 0, "no vector pending while SVR.APIC is off");
    lapic_set_bit(l.irr, 0x30);
    ck(lapic_pending(&l) == 0, "still nothing: software-disabled APIC drops it");
    lapic_write(&l, 0x0F0, 0x000001FFu, 0);      /* enable + spurious 0xFF */
    ck(lapic_pending(&l) == 0x30, "enabling the APIC surfaces the pending vector");

    lapic_clear_bit(l.irr, 0x30);
    lapic_write(&l, 0x080, 0xF0, 0);
    ckhex(lapic_read(&l, 0x080, 0), 0xF0, "TPR stores");

    /* EOI clears the highest in-service vector and counts. */
    lapic_set_bit(l.isr, 0x30);
    lapic_set_bit(l.isr, 0xE0);
    lapic_write(&l, 0x0B0, 0, 0);
    ck(!lapic_test_bit(l.isr, 0xE0) && lapic_test_bit(l.isr, 0x30),
       "EOI clears only the highest priority in-service vector");
    ckhex(l.eoi_count, 1, "EOI counter");

    ckhex(lapic_read(&l, 0x390, 0), 0, "current count is 0 before the timer is armed");
}

/* ---- LAPIC: ICR / IPI decode ----------------------------------------
 * This is the piece the SMP path rides on.  The kernel discovers the AP
 * from the MADT, then sends INIT-SIPI-SIPI through the ICR; if the model
 * mis-decodes delivery mode or destination, the VMM starts the wrong CPU
 * (or none), or -- worse -- raises the STARTUP vector on the BSP that sent
 * it.  Older code did exactly the latter: every send self-delivered. */
static void test_lapic_icr(void)
{
    printf("\n=== LAPIC: ICR / IPI decode ===\n");

    apic_lapic l;
    uint32_t mode, vec;
    int dest;

    lapic_init(&l, 0u);
    lapic_write(&l, 0x0F0, 0x000001FFu, 0);      /* enable */

    /* 1. Self-targeted fixed IPI (shorthand = self). */
    lapic_write(&l, 0x300, (1u << 15) | (APIC_ICR_SH_SELF << 18) | 0x30u, 0);
    ckhex(l.icr_sends, 1u, "one ICR write is one IPI");
    ck(lapic_test_bit(l.irr, 0x30), "self-IPI vector lands in own IRR");
    ckhex(l.icr_last_dest, 0u, "self shorthand resolves to our own APIC id");

    /* 2. Fixed IPI aimed at another CPU must NOT be delivered locally. */
    lapic_clear_bit(l.irr, 0x30);
    lapic_write(&l, 0x310, (1u << 24), 0);       /* destination APIC id 1 */
    lapic_write(&l, 0x300, (1u << 15) | 0x40u, 0);
    dest = lapic_icr_decode(&l, (1u << 15) | 0x40u, l.icr_hi, &mode, &vec);
    ckhex((uint32_t)dest, 1u, "plain fixed IPI decodes to destination 1");
    ckhex(mode, APIC_ICR_FIXED, "  ... delivery mode FIXED");
    ckhex(vec, 0x40u, "  ... vector 0x40");
    ck(!lapic_test_bit(l.irr, 0x40), "a vector for CPU1 is not raised on CPU0");
    ckhex(l.icr_last_dest, 1u, "last destination recorded for the VMM");
    ckhex(l.icr_last_vec, 0x40u, "last vector recorded for the VMM");

    /* 3. INIT (delivery 5, all-but-self): no vector, counted. */
    lapic_write(&l, 0x300, (1u << 15) | (APIC_ICR_INIT << 8) |
                          (APIC_ICR_SH_ALL_BUT << 18), 0);
    ckhex(l.icr_init, 1u, "INIT IPI recognised");
    ckhex(l.icr_last_dest, 0xFFFFFFFFu, "broadcast reports -2 (all but self)");
    ck(!lapic_test_bit(l.irr, 0), "INIT has no vector and queues nothing");

    /* 4. STARTUP (delivery 6): the SIPI vector, destination 1. */
    lapic_write(&l, 0x310, (1u << 24), 0);
    lapic_write(&l, 0x300, (1u << 15) | (APIC_ICR_STARTUP << 8) | 0x70u, 0);
    ckhex(l.icr_sipi, 1u, "STARTUP IPI recognised");
    ckhex(l.icr_last_vec, 0x70u, "SIPI vector 0x70 recorded");
    ck(!lapic_test_bit(l.irr, 0x70), "SIPI vector is not injected into the BSP");

    /* 5. A mask-free STARTUP broadcast is what Linux actually sends when
     *    it does not know the APIC id; it must still not self-deliver. */
    lapic_write(&l, 0x300, (1u << 15) | (APIC_ICR_STARTUP << 8) |
                          (APIC_ICR_SH_ALL_BUT << 18) | 0x80u, 0);
    ckhex(l.icr_sipi, 2u, "second STARTUP counted");
    ck(!lapic_test_bit(l.irr, 0x80), "broadcast STARTUP does not re-enter the sender");

    /* 6. Vector below 0x20 cannot be a real interrupt; never queue it. */
    lapic_write(&l, 0x300, (1u << 15) | (APIC_ICR_SH_SELF << 18) | 0x10u, 0);
    ck(!lapic_test_bit(l.irr, 0x10), "self-IPI with vector < 0x20 is discarded");

    /* 7. Lowest-priority delivery is a normal vector as far as we care. */
    lapic_write(&l, 0x300, (1u << 15) | (APIC_ICR_LOWEST << 8) |
                          (APIC_ICR_SH_SELF << 18) | 0x50u, 0);
    ck(lapic_test_bit(l.irr, 0x50), "lowest-priority self-IPI delivered");

    ckhex(l.icr_sends, 6u, "every IPI transaction was counted");
}

static void test_lapic_timer(void)
{
    printf("\n=== LAPIC: periodic timer ===\n");
    apic_lapic l;
    lapic_init(&l, 0);
    lapic_write(&l, 0x0F0, 0x000001FFu, 0);      /* enable          */
    lapic_write(&l, 0x3E0, 0x0B, 0);             /* divide by 1     */
    lapic_write(&l, 0x320, 0x00020031u, 0);      /* vector 0x31, periodic */
    ckhex(l.lvt_active & 0xFFu, 0x31u, "unmasked LVT write is remembered in lvt_active");
    lapic_write(&l, 0x320, 0x00010031u, 0);      /* masked              */
    ckhex(l.lvt_active & 0xFFu, 0x31u, "masking the timer keeps the high-water mark");
    lapic_write(&l, 0x320, 0x00020031u, 0);      /* unmask again        */

    uint64_t t0 = 1000000ull;
    lapic_write(&l, 0x380, 1000u, t0);           /* initial count */
    uint64_t period = lapic_period_tsc(&l);
    ckhex(period, 1000ull * APIC_TSC_DIV, "period = initial_count * TSC_DIV");

    ckhex(lapic_ccr(&l, t0), 1000u, "CCR starts at the initial count");
    ckhex(lapic_ccr(&l, t0 + period / 2u), 500u, "CCR halves at half the period");
    ckhex(lapic_ccr(&l, t0 + period + 1u), 1000u, "periodic CCR reloads, never sits at 0");

    ck(!lapic_timer_poll(&l, t0 + period - 1u), "no interrupt just before the period ends");
    ck(lapic_timer_poll(&l, t0 + period),       "interrupt fires at the period boundary");
    ckhex(lapic_pending(&l), 0x31u, "IRR holds vector 0x31");

    ckhex(lapic_accept(&l), 0x31u, "accept moves the vector IRR -> ISR");
    ck(lapic_pending(&l) == 0, "IRR is empty once the CPU has taken it");
    ck(lapic_test_bit(l.isr, 0x31), "ISR now shows it in service");
    lapic_write(&l, 0x0B0, 0, t0 + period);      /* guest EOIs */
    ck(!lapic_test_bit(l.isr, 0x31), "EOI retires the in-service interrupt");

    /* The next period must fire on its own. */
    lapic_timer_poll(&l, t0 + 2u * period);
    ckhex(lapic_pending(&l), 0x31u, "second period fires without re-programming");
    lapic_accept(&l);
    lapic_write(&l, 0x0B0, 0, t0 + 2u * period);

    /* Long sleep must not queue a storm of ticks, just the next one. */
    lapic_timer_poll(&l, t0 + 1000u * period + 5u);
    lapic_accept(&l);
    lapic_write(&l, 0x0B0, 0, t0 + 1000u * period + 5u);
    lapic_timer_poll(&l, t0 + 1000u * period + 6u);
    ck(lapic_pending(&l) == 0, "a long gap does not produce a tick storm");

    /* Masking must stop it. */
    lapic_write(&l, 0x320, 0x00020031u | 0x10000u, t0 + 1001u * period);
    lapic_timer_poll(&l, t0 + 2000u * period);
    ck(lapic_pending(&l) == 0, "masked LVT stops the timer");

    /* One-shot must fire exactly once. */
    lapic_init(&l, 0);
    lapic_write(&l, 0x0F0, 0x1FFu, 0);
    lapic_write(&l, 0x320, 0x00000032u, 0);      /* vector 0x32, one-shot */
    lapic_write(&l, 0x380, 100u, 0);
    uint64_t p2 = lapic_period_tsc(&l);
    ck(lapic_timer_poll(&l, p2 + 1u), "one-shot fires");
    ck(lapic_pending(&l) == 0x32u, "  with its vector");
    lapic_accept(&l);
    lapic_write(&l, 0x0B0, 0, p2 + 2u);
    ck(!lapic_timer_poll(&l, p2 * 4u), "  and does not fire a second time");
}

static void test_divisors(void)
{
    printf("\n=== divide configuration ===\n");
    const uint32_t enc[8] = { 0x0, 0x1, 0x2, 0x3, 0x8, 0x9, 0xA, 0xB };
    const uint32_t exp[8] = { 2, 4, 8, 16, 32, 64, 128, 1 };
    for (int i = 0; i < 8; i++) {
        char buf[64];
        snprintf(buf, sizeof(buf), "DCR 0x%X -> divide by %u", enc[i], exp[i]);
        ckhex(lapic_div_factor(enc[i]), exp[i], buf);
    }
}

static void test_pit(void)
{
    printf("\n=== 8254 PIT ===\n");
    pit_model p;
    const uint64_t hz = 2500000000ull;      /* 2.5 GHz TSC */
    pit_init(&p, hz);

    /* The model converts TSC ticks to PIT counts by multiplying by PIT_HZ and
     * dividing by the TSC frequency, so a "N counts" instant has to be asked
     * for with a rounding margin, exactly like the real chip. */
    #define TSC_FOR(counts) (((counts) * hz) / PIT_HZ + 1u)

    /* Channel 0, mode 2, reload 1000: a 1.193 kHz IRQ0. */
    pit_write_cmd(&p, 0x34, 0);             /* ch0, LSB/MSB, mode 2 */
    pit_write_data(&p, 0, (uint8_t)(1000u & 0xFFu), 0);
    pit_write_data(&p, 0, (uint8_t)(1000u >> 8), 0);
    ckhex(p.reload[0], 1000u, "reload 1000 accepted over two byte writes");
    ck(p.mode[0] == 2u, "channel 0 is in mode 2");

    ckhex(pit_counter(&p, 0, 0), 1000u, "counter starts at the reload value");
    ckhex(pit_counter(&p, 0, TSC_FOR(250u)), 750u, "counter counts down");
    ckhex(pit_counter(&p, 0, TSC_FOR(1000u)), 1000u, "counter reloads at wrap");

    ck(!pit_poll(&p, TSC_FOR(999u)), "no expiry before the period ends");
    ck(pit_poll(&p, TSC_FOR(1000u)), "one expiry at the period boundary");
    ck(pit_poll(&p, TSC_FOR(1000u)) == 0u, "polling twice does not double-count");
    ckhex(pit_poll(&p, TSC_FOR(3500u)), 2u, "three periods yield two expiries");
    ck(!pit_poll(&p, 0), "a backwards timestamp yields nothing");

    /* Channel 2, mode 0: the OUT2 line the TSC calibration polls. */
    pit_write_cmd(&p, 0xB0, 0);             /* ch2, LSB/MSB, mode 0 */
    pit_write_data(&p, 2, 0xFF, 0);
    pit_write_data(&p, 2, 0xFF, 0);
    ckhex(p.reload[2], 65535u, "channel 2 reload 0xFFFF");
    ck(pit_out2(&p, 0) == 0u, "OUT2 low while counting");
    ck(pit_out2(&p, TSC_FOR(65535u)) == 1u, "OUT2 high once the count expires");
    ck(pit_counter(&p, 2, TSC_FOR(70000u)) == 0u, "one-shot stays at 0");

    /* Latch then read LSB/MSB -- how every calibration routine samples it.
     * At 1000 counts remaining the value is 0x03E8: LSB 0xE8, MSB 0x03. */
    pit_write_cmd(&p, 0x00, TSC_FOR(1000u));             /* latch ch0 */
    ckhex(pit_read_data(&p, 0, TSC_FOR(5000u)), 0xE8u, "latched read returns the LSB half");
    ckhex(pit_read_data(&p, 0, TSC_FOR(5000u)), 0x03u, "and then the MSB half");
    ckhex(pit_read_data(&p, 0, TSC_FOR(9000u)), 0xE8u, "a fresh latched value does not drift with time");

    /* A reload of 0 must behave as 65536, not as a stopped counter. */
    pit_write_cmd(&p, 0x34, 0);
    pit_write_data(&p, 0, 0x00, 0);
    pit_write_data(&p, 0, 0x00, 0);
    ckhex(pit_reload_of(&p, 0), 65536u, "reload 0 means 65536");
    ck(pit_poll(&p, TSC_FOR(70000u)) >= 1u, "and it still produces expiries");

    /* pit_due() is the non-consuming query the VMM spins on while a halted
     * guest waits for a tick.  If it consumed the expiry, every HLT would
     * swallow exactly one IRQ0 -- so assert both directions: it survives
     * repeated calls, and pit_poll() still sees the same expiry afterwards. */
    pit_write_cmd(&p, 0x34, 0);                          /* ch0, mode 2   */
    pit_write_data(&p, 0, 0xE8, 0);                      /* reload 1000   */
    pit_write_data(&p, 0, 0x03, 0);
    pit_poll(&p, TSC_FOR(0u));                           /* drain         */
    ck(pit_due(&p, TSC_FOR(10u)) == 0u, "pit_due is quiet before the period elapses");
    ck(pit_due(&p, TSC_FOR(1200u)) == 1u, "pit_due reports the expiry");
    ck(pit_due(&p, TSC_FOR(1300u)) == 1u, "and keeps reporting it (non-consuming)");
    ck(pit_poll(&p, TSC_FOR(1300u)) == 1u, "pit_poll then consumes exactly one");
    ck(pit_due(&p, TSC_FOR(1300u)) == 0u, "after which pit_due is quiet again");
    #undef TSC_FOR
}

/* ---- ACPI tree -------------------------------------------------------
 * A table with one wrong byte is worse than no table: the kernel either
 * rejects it (and silently falls back to the PIC path we are trying to
 * leave) or, for MADT, mis-reads an IOAPIC address.  So check the things
 * ACPICA validates plus the exact fields apic_intr_mode_select() reads. */
static void test_acpi(void)
{
    static uint8_t mem[ACPI_TABLE_BYTES + 64];
    acpi_layout L;
    memset(mem, 0xAA, sizeof(mem));
    acpi_build(mem, ACPI_TABLE_GPA, APIC_LAPIC_BASE, APIC_IOAPIC_BASE, 0u, &L);

    ckhex(L.rsdp_gpa, ACPI_TABLE_GPA, "RSDP sits in the legacy scan window");
    ckhex(L.bytes, ACPI_TABLE_BYTES, "builder reports the window it touched");

    /* RSDP: signature, rev 2, 36 bytes, both checksums valid. */
    uint8_t* rsdp = mem + ACPI_RSDP_OFF;
    ck(memcmp(rsdp, "RSD PTR ", 8) == 0, "RSDP signature");
    ckhex(rsdp[15], 2u, "RSDP revision 2 (has XSDT)");
    ckhex(*((uint32_t*)(rsdp + 20)), 36u, "RSDP length");
    {
        uint32_t s20 = 0u; for (uint32_t i = 0; i < 20u; i++) s20 += rsdp[i];
        ckhex(s20 & 0xFFu, 0u, "RSDP first-20 checksum");
        uint32_t s36 = 0u; for (uint32_t i = 0; i < 36u; i++) s36 += rsdp[i];
        ckhex(s36 & 0xFFu, 0u, "RSDP extended checksum");
    }
    ckhex(*((uint64_t*)(rsdp + 24)), (uint64_t)L.xsdt_gpa, "RSDP points at the XSDT");

    /* Every table: sane length, recomputable checksum. */
    struct { uint32_t off; const char* sig; uint32_t len; } tabs[4] = {
        { ACPI_XSDT_OFF, "XSDT", ACPI_XSDT_LEN },
        { ACPI_FADT_OFF, "FACP", ACPI_FADT_LEN },
        { ACPI_MADT_OFF, "APIC", ACPI_MADT_LEN(1u) },
        { ACPI_DSDT_OFF, "DSDT", ACPI_DSDT_LEN },
    };
    for (uint32_t i = 0; i < 4u; i++){
        uint8_t* t = mem + tabs[i].off;
        char what[96];
        snprintf(what, sizeof what, "%s signature", tabs[i].sig);
        ck(memcmp(t, tabs[i].sig, 4) == 0, what);
        snprintf(what, sizeof what, "%s length %u", tabs[i].sig, tabs[i].len);
        ckhex(*((uint32_t*)(t + 4)), tabs[i].len, what);
        uint32_t sum = 0u;
        for (uint32_t k = 0; k < tabs[i].len; k++) sum += t[k];
        snprintf(what, sizeof what, "%s checksum", tabs[i].sig);
        ckhex(sum & 0xFFu, 0u, what);
        snprintf(what, sizeof what, "%s begins 16-byte aligned", tabs[i].sig);
        ck(((ACPI_TABLE_GPA + tabs[i].off) & 15u) == 0u, what);
    }

    /* XSDT entries must be the FADT and the MADT, in that order. */
    {
        uint8_t* x = mem + ACPI_XSDT_OFF;
        ckhex(*((uint64_t*)(x + 36)), (uint64_t)L.fadt_gpa, "XSDT[0] = FADT");
        ckhex(*((uint64_t*)(x + 44)), (uint64_t)L.madt_gpa, "XSDT[1] = MADT");
    }

    /* FADT: DSDT pointer (both widths), APIC interrupt model, no SMI. */
    {
        uint8_t* f = mem + ACPI_FADT_OFF;
        ckhex(*((uint32_t*)(f + 40)), L.dsdt_gpa, "FADT DSDT pointer");
        ckhex(*((uint64_t*)(f + 140)), (uint64_t)L.dsdt_gpa, "FADT X_DSDT pointer");
        ckhex(f[44], 1u, "FADT interrupt model = APIC");
        ckhex(*((uint32_t*)(f + 48)), 0u, "FADT SMI_CMD = 0 (no handshake)");
        ckhex(*((uint32_t*)(f + 56)), 0x600u, "FADT PM1a event block");
        ckhex(*((uint32_t*)(f + 64)), 0x604u, "FADT PM1a control block");
        ckhex(f[88], 4u, "FADT PM1 event length");
        ckhex(f[89], 2u, "FADT PM1 control length");
        ckhex(*((uint64_t*)(f + 152)), 0x600ull, "FADT X_PM1a event block");
        ckhex(*((uint64_t*)(f + 176)), 0x604ull, "FADT X_PM1a control block");
        ckhex(*((uint32_t*)(f + 112)), 0u, "FADT no quirk flags");
        ckhex(f[109], 0x04u, "FADT IAPC_BOOT_ARCH says no VGA");
    }

    /* MADT: this is the table apic_intr_mode_select() gates on. */
    {
        uint8_t* m = mem + ACPI_MADT_OFF;
        ckhex(*((uint32_t*)(m + 36)), APIC_LAPIC_BASE, "MADT local APIC address");
        ckhex(*((uint32_t*)(m + 40)) & 1u, 1u, "MADT PCAT_COMPAT (8259 also present)");

        uint8_t* e = m + 44;
        ckhex(e[0], 0u, "MADT entry 0 is a local APIC");
        ckhex(e[1], 8u, "  ... with the 8-byte length");
        ckhex(e[3], 0u, "  ... apic id 0");
        ckhex(*((uint32_t*)(e + 4)) & 1u, 1u, "  ... enabled");

        e += 8;
        ckhex(e[0], 1u, "MADT entry 1 is an IOAPIC");
        ckhex(e[1], 12u, "  ... with the 12-byte length");
        ckhex(*((uint32_t*)(e + 4)), APIC_IOAPIC_BASE, "  ... at 0xFEC00000");
        ckhex(*((uint32_t*)(e + 8)), 0u, "  ... GSI base 0");

        e += 12;
        ckhex(e[0], 2u, "MADT entry 2 is an IRQ source override");
        ckhex(e[1], 10u, "  ... with the 10-byte length");
        ckhex(e[3], 0u, "  ... ISA IRQ0");
        ckhex(*((uint32_t*)(e + 4)), 2u, "  ... remapped to GSI2");
        ckhex(*((uint16_t*)(e + 8)), 0u, "  ... conforms to the bus (edge/high)");

        ckhex(44u + 8u + 12u + 10u, ACPI_MADT_LEN(1u), "MADT length covers all entries");
    }
}

/* ---- ACPI tree, N CPUs ----------------------------------------------
 * A second LAPIC entry is what makes Linux enter smp_init(): it enumerates
 * the MADT, finds two usable processors, and then tries to start the
 * second one.  Everything about that boot protocol is driven by fields in
 * these 8 bytes per CPU, so they are checked one by one. */
static void test_acpi_smp(void)
{
    printf("\n=== ACPI: multi-CPU MADT ===\n");

    static uint8_t mem[ACPI_TABLE_BYTES + 64];
    acpi_layout L;
    memset(mem, 0xAA, sizeof(mem));
    acpi_build_n(mem, ACPI_TABLE_GPA, APIC_LAPIC_BASE, APIC_IOAPIC_BASE,
                 4u, &L);

    ckhex(L.ncpu, 4u, "layout reports four CPUs");
    ckhex(L.lapic_gpa, APIC_LAPIC_BASE, "LAPIC base unchanged");

    uint8_t* m = mem + ACPI_MADT_OFF;
    uint32_t len = ACPI_MADT_LEN(4u);
    ckhex(*((uint32_t*)(m + 4)), len, "MADT length = 44 + 4*8 + 22");
    {
        uint32_t sum = 0u;
        for (uint32_t i = 0; i < len; i++) sum += m[i];
        ckhex(sum & 0xFFu, 0u, "MADT checksum still valid with 4 entries");
    }

    for (uint32_t c = 0u; c < 4u; c++) {
        uint8_t* e = m + 44u + c * 8u;
        char what[96];
        snprintf(what, sizeof what, "cpu%u: local APIC entry, 8 bytes", c);
        ck(e[0] == 0u && e[1] == 8u, what);
        snprintf(what, sizeof what, "cpu%u: ACPI processor id = %u", c, c);
        ckhex(e[2], c, what);
        snprintf(what, sizeof what, "cpu%u: APIC id = %u", c, c);
        ckhex(e[3], c, what);
        snprintf(what, sizeof what, "cpu%u: enabled", c);
        ckhex(*((uint32_t*)(e + 4)) & 1u, 1u, what);
    }

    /* IOAPIC and the IRQ0 override must still be exactly where the
     * kernel expects them, after the last LAPIC entry. */
    {
        uint8_t* e = m + 44u + 4u * 8u;
        ckhex(e[0], 1u, "IOAPIC entry follows the last CPU");
        ckhex(*((uint32_t*)(e + 4)), APIC_IOAPIC_BASE, "IOAPIC address");
        e += 12u;
        ckhex(e[0], 2u, "IRQ source override follows the IOAPIC");
        ckhex(*((uint32_t*)(e + 4)), 2u, "IRQ0 -> GSI2");
    }

    /* The table must not run into the DSDT that sits after it. */
    ck(ACPI_MADT_OFF + len <= ACPI_DSDT_OFF, "MADT fits before the DSDT");

    /* Range clamping: 0 means 1, and more than ACPI_MAX_CPU is trimmed. */
    acpi_build_n(mem, ACPI_TABLE_GPA, APIC_LAPIC_BASE, APIC_IOAPIC_BASE,
                 0u, &L);
    ckhex(L.ncpu, 1u, "ncpu = 0 is clamped to one CPU");
    acpi_build_n(mem, ACPI_TABLE_GPA, APIC_LAPIC_BASE, APIC_IOAPIC_BASE,
                 99u, &L);
    ckhex(L.ncpu, ACPI_MAX_CPU, "ncpu above the cap is clamped");
}

/* ---- IOAPIC routing --------------------------------------------------
 * Once the kernel is in APIC_SYMMETRIC_IO it delivers everything through
 * redirection entries, so the VMM has to read them back. */
static void test_ioapic_route(void)
{
    apic_ioapic d;
    ioapic_init(&d);

    ckhex(ioapic_route(&d, 2u), 0u, "reset RTE is masked: nothing routable");
    ck(!ioapic_has_routes(&d), "a fresh IOAPIC has no live route");

    /* Program GSI2 exactly the way ioapic_setup_timer()/MP tables do:
     * vector 0x30, fixed delivery, edge, high, unmasked, dest 0. */
    ioapic_write(&d, 0x00u, 0x10u + 2u * 2u);        /* IOREGSEL -> RTE2 lo */
    ioapic_write(&d, 0x10u, 0x00000030u);
    ckhex(ioapic_route(&d, 2u), 0x30u, "programmed RTE reports vector 0x30");
    ck(ioapic_has_routes(&d), "and the IOAPIC now has a live route");
    ckhex(d.unmasked, 1u, "unmasking an RTE bumps the high-water counter");
    ckhex(d.pin_seen, 2u, "high-water pin is the GSI that was unmasked");

    /* Mask bit wins over a perfectly good vector. */
    ioapic_write(&d, 0x10u, 0x00010030u);
    ckhex(ioapic_route(&d, 2u), 0u, "mask bit suppresses the route");
    ioapic_write(&d, 0x10u, 0x00000030u);

    /* NMI delivery has no "vector" to inject -- it must not be handed to
     * EVENTINJ as if it were a normal interrupt. */
    ioapic_write(&d, 0x10u, (4u << 8) | 0x30u);
    ckhex(ioapic_route(&d, 2u), 0u, "NMI delivery mode is not a vector");
    ioapic_write(&d, 0x10u, 0x00000030u);

    /* A vector below 0x20 is not an interrupt at all. */
    ioapic_write(&d, 0x10u, 0x00000010u);
    ckhex(ioapic_route(&d, 2u), 0u, "vector < 0x20 rejected");
    ioapic_write(&d, 0x10u, 0x00000030u);

    /* Out-of-range GSI must not index past the table. */
    ckhex(ioapic_route(&d, 24u), 0u, "GSI 24 does not exist");
    ckhex(ioapic_route(&d, 999u), 0u, "wild GSI is rejected");

    /* The high word carries the destination APIC id; setting it must not
     * change the vector we inject on the local CPU. */
    ioapic_write(&d, 0x00u, 0x10u + 2u * 2u + 1u);
    ioapic_write(&d, 0x10u, 0x00000000u);            /* dest id 0 */
    ckhex(ioapic_route(&d, 2u), 0x30u, "destination word leaves the vector alone");
}

int main(void)
{
    fill_gpr();
    test_decode();
    test_ioapic();
    test_ioapic_route();
    test_lapic_static();
    test_lapic_icr();
    test_lapic_timer();
    test_divisors();
    test_pit();
    test_acpi();
    test_acpi_smp();
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
