// =====================================================================
//  test_npt_mmio.cpp - independent verification of npt_map_mmio_uc()
// ---------------------------------------------------------------------
//  Route B stage 1.  This test checks, WITHOUT reusing the builder's
//  macros, that a PCI MMIO BAR mapped into guest physical space:
//    1. resolves GPA -> the expected host physical address (HPA),
//    2. carries Uncacheable attributes (PCD=1, PWT=1, PAT=1),
//    3. uses a 4 KiB leaf (no accidental 2 MiB over-map),
//    4. rejects unaligned / out-of-range maps before writing any byte.
// =====================================================================
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "svm/svm_npt.h"

extern "C" {
#include "svm/svm_npt_build.h"
}

static int g_fail = 0;
#define CHECK(cond, msg)                                     \
    do {                                                     \
        if (!(cond)) { printf("FAIL: %s\n", msg); g_fail++; }  \
        else { printf("ok  : %s\n", msg); }                   \
    } while (0)

static uint64_t rd64(uint64_t pa, uint32_t idx) {
    return ((const uint64_t*)(uintptr_t)pa)[idx];
}

// Independent 4-level walk for a 4 KiB leaf.
typedef struct {
    uint64_t hpa;
    int present, writable, leaf4k, leaf2mb, uc, nx;
} walk_t;

static walk_t walk4k(uint64_t ncr3, uint64_t gpa) {
    walk_t r; memset(&r, 0, sizeof(r));
    uint64_t e = rd64(ncr3, (gpa >> 39) & 0x1FF);
    if (!(e & 1)) return r;
    e = rd64(e & 0x000FFFFFFFFFF000ull, (gpa >> 30) & 0x1FF);
    if (!(e & 1)) return r;
    uint64_t epde = rd64(e & 0x000FFFFFFFFFF000ull, (gpa >> 21) & 0x1FF);
    if (!(epde & 1)) return r;
    r.present = 1;
    if (epde & (1ull << 7)) { r.leaf2mb = 1; return r; }  // 2 MiB large page
    uint64_t epte = rd64(epde & 0x000FFFFFFFFFF000ull, (gpa >> 12) & 0x1FF);
    if (!(epte & 1)) return r;
    r.writable = (epte & 2) ? 1 : 0;
    r.leaf4k   = 1;
    r.uc       = ((epte & (1ull<<4)) && (epte & (1ull<<3)) && (epte & (1ull<<7))) ? 1 : 0;
    r.nx       = (epte & (1ull<<63)) ? 1 : 0;
    r.hpa      = (epte & 0x000FFFFFFFFFF000ull) + (gpa & 0xFFFull);
    return r;
}

static uint8_t  g_pml4[4096] __attribute__((aligned(4096)));
static uint8_t  g_pdpt[4096] __attribute__((aligned(4096)));
static uint8_t  g_pde [4096] __attribute__((aligned(4096)));
static uint8_t  g_pte [4096] __attribute__((aligned(4096)));
static uint8_t  g_ram [2*1024*1024] __attribute__((aligned(2*1024*1024)));

int main(void) {
    printf("=== npt_map_mmio_uc independent verification ===\n\n");

    npt_layout lay;
    lay.pml4_pa = (uint64_t)(uintptr_t)g_pml4;
    lay.pdpte_pa = (uint64_t)(uintptr_t)g_pdpt;
    lay.pde_pa = (uint64_t)(uintptr_t)g_pde;
    lay.guest_phys_base = (uint64_t)(uintptr_t)g_ram;
    lay.guest_size = 2*1024*1024;

    int rc = npt_build(&lay);
    CHECK(rc == NPTBUILD_OK, "base npt_build succeeded");

    // Map a 4 KiB AHCI ABAR-style window: GPA 0x30000000 <- HPA 0xFC000000.
    // The GUEST physical address is ours to choose and kept within the low
    // 1 GiB the base builder covers; the HOST physical address is the real
    // PCI BAR.  This is exactly how passthrough presents a BAR to a guest.
    const uint64_t GPA = 0x30000000ull;   // pdpt_i=0, pde_i=0x180
    const uint64_t HPA = 0xFC000000ull;
    mmio_map_desc m;
    m.pte_pa = (uint64_t)(uintptr_t)g_pte;
    m.gpa_base = GPA;
    m.hpa_base = HPA;
    m.len = 8192;   // two pages, so the contiguity assertion is meaningful

    rc = npt_map_mmio_uc(&lay, &m);
    CHECK(rc == NPTMAP_OK, "npt_map_mmio_uc accepted a valid MMIO window");

    walk_t w = walk4k(lay.pml4_pa, GPA);
    CHECK(w.present, "mapped GPA is present");
    CHECK(w.leaf4k, "mapping is a 4 KiB leaf (not a broad 2 MiB page)");
    CHECK(w.hpa == HPA, "GPA resolves to the physical BAR address");
    CHECK(w.uc, "leaf carries UC attributes (PCD/PWT/PAT all set)");
    CHECK(w.writable, "MMIO leaf is writable");
    CHECK(!w.nx, "NX clear on MMIO leaf");

    // Second page in the same 2 MiB PDE must also map, contiguous in HPA.
    walk_t w2 = walk4k(lay.pml4_pa, GPA + 4096);
    CHECK(w2.present && w2.hpa == HPA + 4096 && w2.uc,
          "contiguous second page maps to HPA+4096 with UC");

    // A GPA inside the RAM region must remain a 2 MiB large page (untouched).
    walk_t wr = walk4k(lay.pml4_pa, 0x0ull);
    CHECK(wr.present && !wr.leaf4k, "guest RAM mapping is still a 2 MiB leaf");

    // --- rejection paths (must not write): snapshot PTE before attempts ---
    uint64_t before = rd64(lay.pde_pa, (GPA >> 21) & 0x1FF);
    m.gpa_base = GPA + 1;                       // unaligned
    CHECK(npt_map_mmio_uc(&lay, &m) == NPTMAP_ERR_ALIGN, "unaligned GPA rejected");
    m.gpa_base = GPA; m.len = 4097;             // non-page multiple
    CHECK(npt_map_mmio_uc(&lay, &m) == NPTMAP_ERR_RANGE, "non-page-multiple len rejected");
    m.len = 3*1024*1024;                        // > one PDE
    CHECK(npt_map_mmio_uc(&lay, &m) == NPTMAP_ERR_RANGE, "oversize map rejected");
    m.gpa_base = 0x1FF000ull; m.len = 8192;      // crosses a 2 MiB PDE boundary
    CHECK(npt_map_mmio_uc(&lay, &m) == NPTMAP_ERR_RANGE, "2 MiB-boundary overrun rejected");
    uint64_t after = rd64(lay.pde_pa, (GPA >> 21) & 0x1FF);
    CHECK(before == after, "rejected maps wrote nothing");

    printf("\n==> %s (%d failure(s))\n", g_fail ? "FAIL" : "PASS", g_fail);
    return g_fail ? 1 : 0;
}
