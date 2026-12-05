/* ============================================================================
 * drvtest_driver.c - the hot-reload test fixture (NexOS)
 * ----------------------------------------------------------------------------
 * WHY THIS EXISTS
 *   driver_hot_reload() refuses a reload unless the incoming image has the
 *   SAME driver name and a HIGHER version.  That rule is correct (a reload
 *   must not silently change what a name means, and reloading an identical
 *   build is a no-op that hides bugs), but it means a single .drv can never
 *   exercise the path.  This file is compiled TWICE to produce the minimum
 *   legal pair:
 *
 *       drvtest_v1.drv   name "drvtest"  version 0x00010000
 *       drvtest_v2.drv   name "drvtest"  version 0x00010001
 *
 *   The driver does nothing privileged on purpose: no MSR, no CPUID, no
 *   port I/O.  It exists to be loaded, replaced and unloaded from a running
 *   kernel on ANY machine, and to make each of those steps say so on the
 *   serial console.
 *
 * WHAT IT PROVES WHEN IT RUNS
 *   1. runtime load   - an ELF64 ET_REL image is relocated, symbols bound,
 *                       init() called, after the kernel is already up;
 *   2. hot reload     - a new version is staged, init()ed and swapped in
 *                       while the old one is still registered;
 *   3. clean unload   - unload() runs, the record disappears, and (with the
 *                       loader's image_bytes_live counter) not one byte of
 *                       image memory is left behind.
 *
 * Each init() allocates a small block and each unload() frees it, so a
 * driver-side leak would also show up rather than being masked by the
 * framework's own accounting.
 * ==========================================================================*/
#include "driver_contract.h"

/* Supplied by the Makefile: one value per build of this file. */
#ifndef DRVTEST_VERSION
#define DRVTEST_VERSION 0x00010000u
#endif
#ifndef DRVTEST_TAG
#define DRVTEST_TAG "v1"
#endif

static const DriverKernelAPI* g_api;
static void*  g_scratch;
static int    g_inited;

static int drvtest_init(const DriverKernelAPI* api, void* ctx)
{
    if (!api || !api->kmalloc || !api->kfree || !api->printk) {
        return DRIVER_ERR_INVALID_ARG;
    }
    g_api = api;

    if (g_inited) {
        /* init() must be idempotent-safe: a hot reload calls the NEW init()
         * while this record may still be referenced.  Refuse a double init
         * rather than leaking the first block. */
        api->printk("[drvtest] init refused: already inited\n");
        return DRIVER_ERR_INIT_FAILED;
    }

    g_scratch = api->kmalloc(64);
    if (!g_scratch) {
        api->printk("[drvtest] init failed: no memory\n");
        return DRIVER_ERR_NO_MEMORY;
    }

    if (api->register_device("drvtest", g_scratch) != DRIVER_OK) {
        api->kfree(g_scratch);
        g_scratch = 0;
        api->printk("[drvtest] init failed: register_device\n");
        return DRIVER_ERR_INIT_FAILED;
    }

    (void)ctx;
    g_inited = 1;
    api->printk("[drvtest] init " DRVTEST_TAG " ok\n");
    return DRIVER_OK;
}

static void drvtest_unload(void* ctx)
{
    (void)ctx;
    if (!g_api) return;
    if (g_inited && g_api->unregister_device) g_api->unregister_device("drvtest");
    if (g_scratch && g_api->kfree) g_api->kfree(g_scratch);
    g_scratch = 0;
    g_inited = 0;
    g_api->printk("[drvtest] unload " DRVTEST_TAG " done\n");
}

/* No kernel imports: this driver only uses the service vtable, so the image
 * stays linkable against any kernel that speaks ABI 1.0. */
static DriverSymbolReq g_drvtest_symbols[] = { { 0, 0 } };
static const char* const g_drvtest_deps[] = { 0 };

/* The loader picks the first symbol whose name begins with
 * "nexos_driver_header" -- keep this the only one. */
DriverHeader nexos_driver_header = {
    DRV_MAGIC,
    DRV_ABI_VERSION,
    DRVTEST_VERSION,
    sizeof(DriverHeader),
    "drvtest",
    "Hot-reload test driver (same name, two versions)",
    g_drvtest_deps,
    g_drvtest_symbols,
    0,
    drvtest_init,
    drvtest_unload,
    0,
    0,
    0,
    { 0, 0, 0, 0 }
};
