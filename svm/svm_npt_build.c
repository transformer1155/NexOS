// =====================================================================
//  svm_npt_build.c  -  NPT construction (see header for the safety note)
// ---------------------------------------------------------------------
//  NOTHING PRIVILEGED HERE.  Pure stores into three ordinary pages.
//
//  Because the tables are at known physical addresses and, in NexOS's
//  flat identity-mapped model, PA is directly dereferenceable, we write
//  through the same address.  On a host with a real MMU offset the
//  caller must supply an alias -- that is the caller's contract, not
//  something this file can hide.
// =====================================================================
#include "svm_npt_build.h"

// ---------------------------------------------------------------------
//  Local helpers (no libc in the freestanding kernel build)
// ---------------------------------------------------------------------
static void npt_zero(void* p, uint64_t n)
{
    uint8_t* d = (uint8_t*)p;
    for (uint64_t i = 0; i < n; i++) d[i] = 0;
}

static void npt_store_entry(uint64_t table_pa, uint32_t index, uint64_t value)
{
    // Tables are written through their physical address (flat model).
    uint64_t* t = (uint64_t*)(uintptr_t)table_pa;
    t[index] = value;
}

// ---------------------------------------------------------------------
int npt_build(const npt_layout* lay)
{
    if (!lay) return NPTBUILD_ERR_NULL;

    // ---- validate alignment (low 12 bits must be clear) ----
    if ((lay->pml4_pa        & 0xFFFull) != 0) return NPTBUILD_ERR_ALIGN;
    if ((lay->pdpte_pa       & 0xFFFull) != 0) return NPTBUILD_ERR_ALIGN;
    if ((lay->pde_pa         & 0xFFFull) != 0) return NPTBUILD_ERR_ALIGN;
    // A 2 MiB large page must start on a 2 MiB boundary.
    if ((lay->guest_phys_base & (NPT_LARGE_PAGE_SIZE - 1)) != 0)
        return NPTBUILD_ERR_ALIGN;

    if (lay->guest_size < NPT_PAGE_SIZE) return NPTBUILD_ERR_TOO_SMALL;

    // ---- how many 2 MiB PDEs are needed ----
    uint64_t count = (lay->guest_size + NPT_LARGE_PAGE_SIZE - 1)
                     / NPT_LARGE_PAGE_SIZE;

    // A single nPDPTE covers 512 * 2 MiB = 1 GiB.  Beyond that a deeper
    // tree would be required; refuse rather than silently mis-map.
    if (count > NPT_ENTRIES_PER_TABLE) return NPTBUILD_ERR_TOO_LARGE;

    // ---- clear all three pages ----
    npt_zero((void*)(uintptr_t)lay->pml4_pa,  NPT_PAGE_SIZE);
    npt_zero((void*)(uintptr_t)lay->pdpte_pa, NPT_PAGE_SIZE);
    npt_zero((void*)(uintptr_t)lay->pde_pa,   NPT_PAGE_SIZE);

    // ---- nPML4E[0] -> nPDPTE ----
    //   A table-pointer entry carries the next table's PA plus flags.
    //   NPT tables are walked by the CPU in host physical space, and
    //   nested paging permissions do NOT use the U/S or R/W bits the way
    //   normal paging does: the guest's own page tables already decide
    //   user/supervisor, so the NPT leaf controls only physical access.
    //   We mark tables present + writable so the guest may write its RAM.
    npt_store_entry(lay->pml4_pa, 0,
                    NPT_ENTRY_PFN(lay->pdpte_pa) | NPT_PRESENT | NPT_WRITE);

    // ---- nPDPTE[0] -> nPDE ----
    npt_store_entry(lay->pdpte_pa, 0,
                    NPT_ENTRY_PFN(lay->pde_pa) | NPT_PRESENT | NPT_WRITE);

    // ---- nPDE[i]: 2 MiB large pages covering the guest ----
    for (uint64_t i = 0; i < count; i++) {
        uint64_t hpa = lay->guest_phys_base + i * NPT_LARGE_PAGE_SIZE;
        // PS=1 (NPT_LARGE) marks this as a leaf mapping 2 MiB.
        npt_store_entry(lay->pde_pa, (uint32_t)i,
                        NPT_ENTRY_PFN(hpa) | NPT_PRESENT | NPT_WRITE | NPT_LARGE);
    }

    return NPTBUILD_OK;
}

// ---------------------------------------------------------------------
//  npt_map_mmio_uc -- Route B stage 1: map a PCI MMIO BAR into the guest
//  physical address space as Uncacheable (PCD=1, PWT=1, PAT leaf bit).
//
//  Reuses the nPML4E[0] / nPDPTE[0] installed by npt_build().  The 2 MiB
//  PDE that covers `gpa_base` is replaced by a table pointer (PS cleared)
//  to `pte_pa`; the affected 4 KiB nPTEs are written as UC leaves.
// ---------------------------------------------------------------------
int npt_map_mmio_uc(const npt_layout* lay, const mmio_map_desc* m)
{
    if (!lay || !m) return NPTMAP_ERR_NULL;

    /* Every address must be page aligned. */
    if ((lay->pml4_pa  & 0xFFFull) || (lay->pdpte_pa & 0xFFFull) ||
        (lay->pde_pa   & 0xFFFull) || (m->pte_pa      & 0xFFFull) ||
        (m->gpa_base   & 0xFFFull) || (m->hpa_base    & 0xFFFull))
        return NPTMAP_ERR_ALIGN;

    /* Length: at least one page, at most one 2 MiB PDE's worth (512 PTEs). */
    if (m->len < NPT_PAGE_SIZE || m->len > NPT_LARGE_PAGE_SIZE)
        return NPTMAP_ERR_RANGE;
    if ((m->len & (NPT_PAGE_SIZE - 1)) != 0) return NPTMAP_ERR_RANGE;

    /* A 4 KiB mapping must not straddle a 2 MiB PDE boundary. */
    uint64_t pde_off = m->gpa_base & (NPT_LARGE_PAGE_SIZE - 1);
    if (pde_off + m->len > NPT_LARGE_PAGE_SIZE) return NPTMAP_ERR_RANGE;

    /* Guard against 48-bit canonical overflow. */
    const uint64_t CANON_MAX = 0x0000FFFFFFFFFFFFull;
    if (m->gpa_base > CANON_MAX || m->hpa_base > CANON_MAX ||
        m->gpa_base + m->len > CANON_MAX || m->hpa_base + m->len > CANON_MAX)
        return NPTMAP_ERR_RANGE;

    /* npt_build() must have installed the root and the PDPTE already. */
    uint64_t* pml4  = (uint64_t*)(uintptr_t)lay->pml4_pa;
    uint64_t* pdpt  = (uint64_t*)(uintptr_t)lay->pdpte_pa;
    uint64_t* pde   = (uint64_t*)(uintptr_t)lay->pde_pa;
    if (!(pml4[0] & NPT_PRESENT) || !(pdpt[0] & NPT_PRESENT))
        return NPTMAP_ERR_NOBASE;

    uint32_t pml4_i = NPT_IDX_PML4(m->gpa_base);
    uint32_t pdpt_i = NPT_IDX_PDPTE(m->gpa_base);
    if (pml4_i != 0 || pdpt_i != 0)
        return NPTMAP_ERR_RANGE;   /* this builder only owns the low 1 GiB */

    uint32_t pde_i  = NPT_IDX_PDE(m->gpa_base);
    uint32_t pte0_i = NPT_IDX_PTE(m->gpa_base);
    uint32_t npages = (uint32_t)(m->len / NPT_PAGE_SIZE);
    if (pte0_i + npages > NPT_ENTRIES_PER_TABLE) return NPTMAP_ERR_RANGE;

    /* Clear the nPTE page, then write UC leaves.
     * UC encoding (AMD APM2 / Intel SDM PAT):
     *   PCD=1 (bit4), PWT=1 (bit3), PAT=1 (bit7) -> PAT entry 7 = UC.
     * Present + writable; NX clear so the guest can execute from the page
     * if a loader ever maps code there (MMIO itself ignores execute). */
    uint64_t* pte = (uint64_t*)(uintptr_t)m->pte_pa;
    for (uint32_t i = 0; i < NPT_ENTRIES_PER_TABLE; i++) pte[i] = 0;

    const uint64_t uc_flags = NPT_PRESENT | NPT_WRITE |
                              NPT_PCD | NPT_PWT | NPT_PAT;
    for (uint32_t i = 0; i < npages; i++) {
        uint64_t hpa = m->hpa_base + (uint64_t)i * NPT_PAGE_SIZE;
        pte[pte0_i + i] = NPT_ENTRY_PFN(hpa) | uc_flags;
    }

    /* Replace the (possibly large-page) PDE with a pointer to the nPTE
     * table.  PS bit is naturally clear because we OR a 4K-aligned PA with
     * PRESENT|WRITE only -- bit 7 is not set. */
    pde[pde_i] = NPT_ENTRY_PFN((uint64_t)m->pte_pa) | NPT_PRESENT | NPT_WRITE;

    return NPTMAP_OK;
}

const char* nptmap_str(int rc)
{
    switch (rc) {
        case NPTMAP_OK:           return "ok";
        case NPTMAP_ERR_NULL:     return "null layout or map pointer";
        case NPTMAP_ERR_ALIGN:    return "address not 4 KiB aligned";
        case NPTMAP_ERR_RANGE:    return "length/range outside one 2 MiB PDE";
        case NPTMAP_ERR_NOBASE:   return "npt_build() root not present";
        default:                  return "unrecognised map result";
    }
}

const char* nptbuild_str(int rc)
{
    switch (rc) {
        case NPTBUILD_OK:              return "ok";
        case NPTBUILD_ERR_NULL:        return "null layout pointer";
        case NPTBUILD_ERR_ALIGN:       return "table base or guest base misaligned";
        case NPTBUILD_ERR_TOO_SMALL:   return "guest memory smaller than one page";
        case NPTBUILD_ERR_TOO_LARGE:   return "guest memory exceeds one nPDPTE (1 GiB)";
        default:                       return "unrecognised result";
    }
}