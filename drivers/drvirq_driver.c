/* ============================================================================
 * drvirq_driver.c - hardware IRQ takeover test driver (NexOS)
 * ----------------------------------------------------------------------------
 * WHY THIS EXISTS
 *   driver_loader.c used to answer request_irq() with "noted, ownership
 *   recorded" and nothing else: no IDT gate, no PIC unmask, no handler call.
 *   That is indistinguishable from working code until the day a driver really
 *   needs an interrupt, at which point the line is silently dead.
 *
 *   This driver closes that gap in the only way worth trusting: it asks the
 *   kernel for real IRQ line 0 (the 8254 PIT, which the kernel programs to
 *   100 Hz), and its handler increments a counter.  Nothing else.  No port
 *   I/O, no memory allocation, no printing from interrupt context.
 *
 * WHAT IT PROVES WHEN IT RUNS
 *   irqstat shows the line moving from "handler=-" / "imr=1" (masked, deaf)
 *   to "handler=drvirq" / "imr=0" with a rising `fired` counter.  unload()
 *   then reports how many times its own handler actually ran -- a number the
 *   driver counted itself, in interrupt context, not the kernel's bookkeeping
 *   of how many times it *tried* to deliver.  Those two numbers agreeing is
 *   what "the driver owns the hardware" means.
 *
 * INTERRUPT-CONTEXT RULE
 *   The handler must never call printk: serial_puts() takes a test-and-set
 *   lock, and an IRQ arriving while the interrupted code holds it would spin
 *   forever with interrupts disabled.  Hence counters only, printed later
 *   from unload(), which runs in process context.
 * ==========================================================================*/
#include "driver_contract.h"

/* IRQ line 0 = the PIT, the only line the kernel guarantees is ticking. */
#define DRVIRQ_LINE   0u

static const DriverKernelAPI* g_api;
static volatile uint32_t      g_ticks;
static int                    g_inited;

/* Interrupt context: increment and leave.  `ctx` is unused on purpose -- a
 * handler that dereferences a pointer the framework owns is one unload away
 * from a use-after-free. */
static void drvirq_handler(void* ctx)
{
    (void)ctx;
    g_ticks++;
}

/* Freestanding u32 -> decimal.  unload() is the only place with a stack and
 * process context to spare, and the vtable's printk takes a string only. */
static char* u32_to_dec(uint32_t v, char* end)
{
    *--end = 0;
    if (!v) *--end = '0';
    while (v) {
        *--end = (char)('0' + (v % 10u));
        v /= 10u;
    }
    return end;
}

static int drvirq_init(const DriverKernelAPI* api, void* ctx)
{
    if (!api || !api->printk || !api->request_irq) return DRIVER_ERR_INVALID_ARG;
    g_api = api;

    if (g_inited) {
        api->printk("[drvirq] init refused: already inited\n");
        return DRIVER_ERR_INIT_FAILED;
    }

    /* Ask for the line.  On a kernel with a run-time IRQ table this programs
     * the IDT gate and unmasks the PIC; on a build without one it degrades to
     * a booking, and the loader says so in its own log line. */
    if (api->request_irq((uint8_t)DRVIRQ_LINE, drvirq_handler, 0) != DRIVER_OK) {
        api->printk("[drvirq] init failed: request_irq(0)\n");
        return DRIVER_ERR_INIT_FAILED;
    }

    (void)ctx;
    g_ticks  = 0;
    g_inited = 1;
    api->printk("[drvirq] irq0 attached; counting PIT ticks in interrupt context\n");
    return DRIVER_OK;
}

static void drvirq_unload(void* ctx)
{
    (void)ctx;
    char buf[16];
    if (!g_api) return;

    /* Free the line first: after this returns no more ticks can arrive, so
     * the number printed below is final rather than a snapshot. */
    if (g_api->free_irq) g_api->free_irq((uint8_t)DRVIRQ_LINE);

    g_inited = 0;
    if (g_api->printk) {
        g_api->printk("[drvirq] served ");
        g_api->printk(u32_to_dec(g_ticks, buf + sizeof(buf)));
        g_api->printk(" irq0 ticks\n");
    }
}

/* No kernel imports: everything goes through the service vtable, so the image
 * stays linkable against any kernel that speaks ABI 1.0. */
static DriverSymbolReq g_drvirq_symbols[] = { { 0, 0 } };
static const char* const g_drvirq_deps[] = { 0 };

DriverHeader nexos_driver_header = {
    DRV_MAGIC,
    DRV_ABI_VERSION,
    0x00010000u,
    sizeof(DriverHeader),
    "drvirq",
    "Hardware IRQ takeover test driver (claims PIC line 0)",
    g_drvirq_deps,
    g_drvirq_symbols,
    0,
    drvirq_init,
    drvirq_unload,
    0,
    0,
    DRV_FLAG_IRQ_SAFE,      /* declares: my handler runs in interrupt context */
    { 0, 0, 0, 0 }
};
