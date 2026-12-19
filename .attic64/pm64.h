// =====================================================================
//  pm64.h  -  minimal ACPI power management for the 64-bit NexOS kernel.
//
//  Scope
//  -----
//  * Locates the RSDP (EBDA hint first, then the legacy 0xE0000..0xFFFFF
//    scan window), walks RSDT/XSDT to the FADT, and caches PM1a_CNT_BLK
//    plus the S3/S5 SLP_TYPa values obtained from the DSDT's _S3_/_S5_
//    objects (with conventional fallbacks when AML is absent).
//  * S5 soft-off is fully implemented: write SLP_TYPa | SLP_EN to PM1a_CNT.
//  * S3 is an ENTRY-ONLY skeleton: there is no real-mode wakeup vector and
//    no register/context restore path, so a resumed machine is not supported.
//  * Reboot uses the 8042 keyboard controller (0x64, 0xFE) with an ICH 0xCF9
//    fallback.
//
//  Every routine is `extern "C"` so kernel64.cpp / the shell can call it
//  without name-mangling surprises.  This translation unit is completely
//  self-contained: it owns its UART output, port I/O and physical reads.
// =====================================================================
#ifndef NEXOS_PM64_H
#define NEXOS_PM64_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Return codes ----------------------------------------------------
#define PM64_OK              0
#define PM64_ERR_NO_RSDP    (-1)   // no valid RSDP in EBDA or legacy window
#define PM64_ERR_NO_FADT    (-2)   // RSDT/XSDT present but no usable FADT
#define PM64_ERR_NO_PM1A    (-3)   // FADT has no PM1a_CNT_BLK (fallback used)
#define PM64_ERR_NOT_IMPL   (-4)   // S3 restore path not implemented yet

// ---- Public status snapshot (diagnostics / shell commands) -----------
typedef struct {
    uint64_t rsdp_phys;     // physical address of RSDP, 0 if not found
    uint64_t fadt_phys;     // physical address of FADT, 0 if not found
    uint64_t dsdt_phys;     // physical address of DSDT, 0 if not found
    uint8_t  fadt_rev;      // FADT header revision byte (offset 8)
    uint8_t  pm1a_space;    // GAS AddressSpace: 1 = System I/O, 0 = memory
    uint64_t pm1a_addr;     // full PM1a_CNT_BLK address from GAS / FADT
    uint16_t pm1a_port;     // low 16 bits, meaningful when pm1a_space == 1
    uint8_t  pm1a_len;      // PM1_CNT_LEN from FADT offset 89 (usually 2)
    uint8_t  slp_typ_s3;    // SLP_TYPa for S3 (5 when _S3_ is unavailable)
    uint8_t  slp_typ_s5;    // SLP_TYPa for S5 (7 when _S5_ is unavailable)
    uint16_t slp_en_mask;   // mask of the SLP_EN bit in PM1_CNT (1 << 13)
    uint8_t  ready;         // 1 when RSDP + FADT were parsed successfully
} pm64_info_t;

// ---- S3 context skeleton (save only; resume NOT implemented) --------
// Core CPU state snapshot for future real S3 resume work. A real resume
// also needs a <1MiB wakeup trampoline, FACS wiring, APIC/chipset/device
// context save and a kernel resume path; none of that exists yet.
typedef struct {
    uint64_t cr0, cr3, cr4, efer;
    uint64_t gdt_base, idt_base;
    uint16_t gdt_limit, idt_limit;
    uint64_t rsp, rip;
    uint32_t apic_id;
    uint64_t wakeup_vector;   // 0 = no trampoline implemented
    uint32_t saved;           // 1 after pm64_save_context succeeded
} pm64_s3_context_t;

// Optional hint equivalent to the boot-loader "RSDP environment variable":
// set this to the physical address of an RSDP before calling pm64_init().
// Zero (the default) means auto-scan EBDA then 0xE0000..0xFFFFF.
extern uint64_t pm64_rsdp_hint;

// ---- Public API ------------------------------------------------------
int  pm64_init(void);            // parse tables, cache registers; 0 = success
int  pm64_shutdown(void);        // S5 soft-off; DOES NOT RETURN
int  pm64_suspend(void);         // S3 entry only; DOES NOT RETURN (skeleton)
int  pm64_reboot(void);          // 8042 / 0xCF9 reset; DOES NOT RETURN
void pm64_selftest(void);        // serial dump only; never powers the machine off
int  pm64_available(void);       // 1 when init found usable ACPI tables
void pm64_info(pm64_info_t* out);// snapshot of the cached state
int  pm64_save_context(pm64_s3_context_t* ctx);        // S3 skeleton; core CPU state
int  pm64_restore_context(const pm64_s3_context_t* ctx);// S3 stub; returns PM64_ERR_NOT_IMPL

#ifdef __cplusplus
}
#endif

#endif /* NEXOS_PM64_H */
