#ifndef NEXOS_VMM_H
#define NEXOS_VMM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Minimal VMM interface for mapping pages.
 * Implementations may be no-op if kernel runs with identity-mapped physical memory.
 */

/* Set up the kernel's initial page tables.
 * Must be called before any user-mode code runs.
 * Sets up 1 GiB identity mapping (low 1 GiB via 2 MiB PDEs) and a user
 * subtree at PML4[1] for per-process address spaces.
 */
void vmm_init(void);

/* Map one physical page at virtual address va.
 * Returns 0 on success, -1 on failure.
 * The mapping is identity-mapped (va == pa) and writable in supervisor mode.
 * If the PG_COW flag is set in flags, the mapping is set up as copy-on-write.
 */
int vmm_map_page(uint32_t phys_addr, uint32_t virt_addr, uint32_t flags);

/* Remove a page mapping at virtual address va.
 * Returns 0 on success, -1 on failure.
 */
int vmm_unmap_page(uint32_t virt_addr);

/* Given a virtual address, return the physical address
 * or 0 if the address is not mapped.
 */
uint32_t vmm_get_phys(uint32_t virt);

/* Handle a CoW (Copy-on-Write) fault at virtual address va.
 * When a page mapped with PG_COW gets written to, we copy the page to a
 * new physical page so the writer can write without affecting other mappings
 * of the same page.
 * Returns 0 on success, -1 on failure.
 */
int vmm_cow_fault(uint64_t va);

/* Create a per-process user address space (PML4).
 * Returns the physical PML4 address, or 0 on failure.
 * The returned PML4 has:
 *   - PML4[0] copied from kernel (shared kernel identity-mapped low 1 GiB)
 *   - PML4[1] pointing to a user PDPT that maps USER_BASE..USER_END
 *   - All other PML4 entries copied from kernel (shared kernel data, etc.)
 * The caller must use space_switch() to activate this PML4.
 * After activation, the process has its own user address space while
 * still being able to access kernel identity-mapped memory through PML4[0].
 */
uint64_t* user64_space_create(void);

/* Free all pages associated with a process PML4.
 * pml4_phys must be the physical address returned by user64_space_create.
 * Frees the user PDPT, user PD, and PML4 pages.
 * The kernel's shared PML4 (PML4[0] identity map) is not freed.
 */
void user64_space_destroy(uint64_t* pml4_phys);

/* Switch to a new CR3 (page table root).
 * Must be called with interrupts disabled or at a point where CR3 swap is safe.
 * The old CR3 is saved by the caller.
 * After this call, all subsequent memory accesses use the new page tables.
 */
void space_switch(uint64_t new_cr3);

#ifdef __cplusplus
}
#endif

#endif // NEXOS_VMM_H