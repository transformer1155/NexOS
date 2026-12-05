// host_pe_fiber_test.cpp -- host-side proof of the D0 cooperative PE fiber.
//
// WHY: the kernel's PE execution path (compat_pe_start / _tick / _resume /
// _finish) uses setjmp/longjmp over a hand-built stack, which is exactly the
// kind of code that "compiles fine and is wrong at runtime".  QEMU can only
// reach it through the GUI, which is slow and mouse-dependent, so this test
// exercises the machinery directly on the host:
//
//   * a fake "PE" is a plain C function (the fiber only needs an address and
//     a stack; compat_fiber_switch jumps to it, and its `ret` lands in the
//     naked entry trampoline),
//   * each call to compat_pe_tick() is a suspension point, exactly like
//     GetMessage/Sleep in the real API shims,
//   * the assertions pin down: the number of suspensions, the resume address,
//     the exit code recovered from the trampoline, the fault path, and that
//     a PE with no suspension point still runs to completion in one slice.
//
// Build/run:  bash tools/verify/test_pe_fiber_host.sh
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "nexos_compat.h"

// ---- stub the kernel services the layer borrows ----------------------
extern "C" {
void*  kmalloc(uint32_t size){ return calloc(1, size ? size : 1); }
void   kfree(void* p){ free(p); }
static uint8_t g_pool[COMPAT_STACK_SIZE * COMPAT_PE_MAX * 2 + 4096];
static size_t  g_pool_used = 0;
uint32_t pmm_alloc_page(void){ return 0; }
void   pmm_free_page(uint32_t){ }
uint32_t pmm_alloc_range(uint32_t count){
    size_t need = (size_t)count * 4096u;
    if (g_pool_used + need > sizeof(g_pool)) return 0;
    uint32_t pa = (uint32_t)(uintptr_t)(g_pool + g_pool_used);
    g_pool_used += need;
    return pa;
}
void   pmm_free_range(uint32_t pa, uint32_t pages){ (void)pa; (void)pages; }
int    kern_fs_create(const char*, const unsigned char*, int){ return -1; }
void   apms_event(int, const char*, const char*){ }
void   pm_serial(const char* s){ fputs(s, stdout); }
void*  compat_resolve_builtin(const char*, const char*){ return 0; }

// osapi shims.  handle_kind_counts/mem_stats are inside extern "C" in
// osapi.h; set_last_error is not -- mixing the two up gives a link error
// that looks like a missing function.
void osapi_handle_kind_counts(uint32_t* out){ for (int i = 0; i < 24; i++) out[i] = 0; }
void osapi_mem_stats(uint32_t* hb, uint32_t* ha, uint32_t* pf){
    if (hb) *hb = 0; if (ha) *ha = 0; if (pf) *pf = 0;
}
}
int osapi_set_last_error(int){ return 0; }

static int g_fail = 0;
#define CHECK(cond, what) do { \
    if (cond) { printf("  [ok]   %s\n", what); } \
    else      { printf("  [FAIL] %s\n", what); g_fail++; } } while (0)

// ---- the fake payloads ----------------------------------------------
// A PE that suspends twice and returns 0x42.
static int g_stage = 0;
static int fake_pe_two_yields(void){
    g_stage = 1; compat_pe_tick();
    g_stage = 2; compat_pe_tick();
    g_stage = 3;
    return 0x42;
}
// A PE with no suspension point at all.
static int fake_pe_no_yield(void){ g_stage = 99; return 0x7; }
// A PE that takes a fault: the fault handler calls compat_abort_pe().
static int fake_pe_faults(void){ compat_abort_pe(); return 0; }

int main(void){
    compat_init();
    printf("=== D0 cooperative PE fiber (host) ===\n");

    // ---- 1. two suspension points, exit code recovered ----------------
    g_stage = 0;
    int sess = compat_pe_start(0, (uint64_t)(uintptr_t)&fake_pe_two_yields);
    CHECK(sess > 0, "start() returns a session id");
    CHECK(compat_pe_state() == PE_STATE_RUNNING, "state is RUNNING before the first slice");

    compat_pe_resume(1);
    CHECK(g_stage == 1, "slice 1 ran up to the first tick");
    CHECK(compat_pe_state() == PE_STATE_RUNNING, "suspended, not finished");
    CHECK(compat_in_pe() == 0, "kernel context restored (in_pe == 0)");

    compat_pe_resume(1);
    CHECK(g_stage == 2, "slice 2 resumed right after the first tick");
    CHECK(compat_pe_state() == PE_STATE_RUNNING, "suspended again at the second tick");

    compat_pe_resume(4);
    CHECK(g_stage == 3, "slice 3 ran the payload to completion");
    CHECK(compat_pe_state() == PE_STATE_EXITED, "state is EXITED");
    CHECK(compat_pe_retval() == 0x42, "exit code survives the trampoline (0x42)");

    // ---- 2. a PE that never suspends finishes in one slice ------------
    g_stage = 0;
    sess = compat_pe_start(0, (uint64_t)(uintptr_t)&fake_pe_no_yield);
    CHECK(sess > 0, "second session starts (slot reuse)");
    compat_pe_resume(1);
    CHECK(compat_pe_state() == PE_STATE_EXITED, "no-tick payload exits in one slice");
    CHECK(compat_pe_retval() == 0x7, "its exit code is 0x7");

    // ---- 3. the fault path -------------------------------------------
    sess = compat_pe_start(0, (uint64_t)(uintptr_t)&fake_pe_faults);
    CHECK(sess > 0, "third session starts");
    compat_pe_resume(1);
    CHECK(compat_pe_state() == PE_STATE_ABORTED, "abort_pe parks the session as ABORTED");
    CHECK(compat_in_pe() == 0, "kernel context restored after the fault");

    printf("=== %s ===\n", g_fail ? "PE FIBER TEST FAIL" : "PE FIBER TEST PASS");
    return g_fail ? 1 : 0;
}
