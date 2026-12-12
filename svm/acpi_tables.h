/* =====================================================================
 *  svm/acpi_tables.h -- the smallest ACPI tree that makes Linux take the
 *                       APIC/IOAPIC path instead of "virtual wire, no
 *                       configuration"
 * ---------------------------------------------------------------------
 *  Why this exists
 *  ---------------
 *  With `acpi=off` the kernel ends up in APIC_VIRTUAL_WIRE_NO_CONFIG: no
 *  MADT -> no IOAPIC -> no IRQ routing, no APIC clockevent, and the LAPIC
 *  timer is never programmed.  Everything after that is a fight against
 *  the fallback (PIT -> 8259 -> EVENTINJ), which works but is not what the
 *  user asked for.  One MADT flips all of it: apic_intr_mode_select()
 *  returns APIC_SYMMETRIC_IO, the kernel programs the 24 redirection
 *  entries it finds, and lapic_clockevent becomes a real candidate.
 *
 *  What the kernel actually requires
 *  ---------------------------------
 *   RSDP    found by ACPICA's legacy scan of 0xE0000..0xFFFFF, so it must
 *           sit in that window (we use 0xF0000, inside the e820 hole).
 *   XSDT    rev-2 RSDP with an XSDT pointer: 64-bit table pointers.
 *   FADT    mandatory -- `acpi_load_tables()` fails without it.  All of the
 *           power-management blocks are deliberately zero-length so the
 *           kernel never touches a port we do not model.
 *   MADT    the point of the exercise: one enabled local APIC, one IOAPIC
 *           at 0xFEC00000 with GSI base 0, and the ISA "IRQ0 -> GSI2"
 *           interrupt source override every PC has.
 *   DSDT    referenced from the FADT.  An empty AML stream is legal and
 *           keeps the namespace empty, which is what we want.
 *
 *  Everything is written with explicit offsets and a byte checksum, so the
 *  same builder runs in the kernel and in svm/test_mmio.cpp.
 * ===================================================================== */
#ifndef NEXOS_SVM_ACPI_TABLES_H
#define NEXOS_SVM_ACPI_TABLES_H

#include <stdint.h>

/* Tables live in the 64 KiB window the e820 map already reports as
 * reserved (0xF0000..0xFFFFF), so the kernel will never hand them out. */
#define ACPI_TABLE_GPA      0x000F0000u
#define ACPI_RSDP_OFF       0x00000000u
#define ACPI_XSDT_OFF       0x00000080u
#define ACPI_FADT_OFF       0x00000100u
#define ACPI_MADT_OFF       0x00000200u
#define ACPI_DSDT_OFF       0x00000300u
#define ACPI_TABLE_BYTES    0x00000800u

#define ACPI_FADT_LEN       244u
/* 44-byte header + 8 bytes per local APIC + 12 IOAPIC + 10 ISO. */
#define ACPI_MADT_LEN(n)    (44u + 8u * (n) + 22u)
#define ACPI_MADT_LEN_1     74u   /* the single-CPU value, for old callers */
#define ACPI_XSDT_LEN       52u

/* One MADT entry per CPU can be at most this many; the kernel's APMS table
 * and the VMM's per-vCPU array are sized from the same number. */
#define ACPI_MAX_CPU        8u

/* ---- ACPI Power Management States ------------------------------
 * S0  : Working (normal operation)
 * S1  : Power-on suspension (PSP) - deprecated, not used
 * S3  : Suspend to RAM (sleep) - deep power-down of CPU, memory retains context
 * S4  : Hibernation (soft off) - memory contents saved to disk, power off
 * S5  : Soft off (shutdown) - complete power-off
 * G1  : Generic power event alias for S4
 * G2  : Soft off with power removal
 * G3  : Mechanical off (no power)
 *----------------------------------------------------------------*/
#define ACPI_S0           0u
#define ACPI_S1           1u
#define ACPI_S3           3u
#define ACPI_S4           4u
#define ACPI_S5           5u
#define ACPI_G1           1u   /* same as S4 */
#define ACPI_G2           4u   /* same as S4 */
#define ACPI_G3           5u   /* same as S5 */

/* ---- ACPI Wake Event Sources -----------------------------------
 * Fixed-use: power button, RTC
 * Generic: generic platform event
 * Serial:  serial port wake
 *----------------------------------------------------------------*/
#define ACPI_WAKE_FIXED   0u
#define ACPI_WAKE_GENERIC 1u
#define ACPI_WAKE_SERIAL  2u

/* ---- S4 hibernation image header (simplified) ---------------- */
#define ACPI_S4_MAGIC     0x53444150  /* "SDAP" */
#define ACPI_S4_VERSION   0u

/* ---- Extended CSRT (Cache Size Record Table) for S3 ========== */
#define ACPI_S3_CSRT_VER  1u

/* DSDT: three virtio-mmio devices -- block (VIO0), net (VIO1), 9p (VIO2).
 * ------------------------------------------------------------------
 * The kernel has virtio_mmio built as a MODULE and its command-line
 * device registration is compiled out (kali sets
 * CONFIG_VIRTIO_MMIO_CMDLINE_DEVICES=n), so "virtio_mmio.device=..."
 * does nothing.  ACPI is the remaining way to instantiate the devices
 * on x86.  Source: svm/nexos_lx.dsl (compiled with `iasl -tc`, then
 * `tools/lx/aml_to_header.py`), so the blob is reproducible rather than
 * hand-edited:
 *
 *   Device (VIO0) { Name(_HID,"LNRO0005"); Name(_UID,0);
 *       Name(_CRS, ResourceTemplate() {
 *           Memory32Fixed(ReadWrite, 0xC0200000, 0x200)
 *           Interrupt(ResourceConsumer, Edge, ActiveHigh, Exclusive){5}})}
 *   Device (VIO1) { ... 0xC0200200, IRQ 6 ... }   virtio-net
 *   Device (VIO2) { ... 0xC0200400, IRQ 7 ... }   virtio-9p
 *
 * All three windows live inside the same 2 MiB not-present PDE
 * (0xC0200000), so each extra device costs no extra NPT work.
 * Edge-triggered on purpose: see the block-device chapter -- the working
 * irq4 (ttyS0) is edge, and Level never produced an EOI here.
 *
 * 224 bytes, header included, checksum already valid. */
static const uint8_t acpi_dsdt_aml[] = {
    0x44, 0x53, 0x44, 0x54, 0xE0, 0x00, 0x00, 0x00, 0x02, 0xC7, 0x4E, 0x45,
    0x58, 0x4F, 0x53, 0x00, 0x4E, 0x45, 0x58, 0x4C, 0x58, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x49, 0x4E, 0x54, 0x4C, 0x08, 0x04, 0x26, 0x20,
    0x10, 0x4B, 0x0B, 0x5F, 0x53, 0x42, 0x5F, 0x5B, 0x82, 0x3A, 0x56, 0x49,
    0x4F, 0x30, 0x08, 0x5F, 0x48, 0x49, 0x44, 0x0D, 0x4C, 0x4E, 0x52, 0x4F,
    0x30, 0x30, 0x30, 0x35, 0x00, 0x08, 0x5F, 0x55, 0x49, 0x44, 0x00, 0x08,
    0x5F, 0x43, 0x52, 0x53, 0x11, 0x1A, 0x0A, 0x17, 0x86, 0x09, 0x00, 0x01,
    0x00, 0x00, 0x20, 0xC0, 0x00, 0x02, 0x00, 0x00, 0x89, 0x06, 0x00, 0x03,
    0x01, 0x05, 0x00, 0x00, 0x00, 0x79, 0x00, 0x5B, 0x82, 0x3A, 0x56, 0x49,
    0x4F, 0x31, 0x08, 0x5F, 0x48, 0x49, 0x44, 0x0D, 0x4C, 0x4E, 0x52, 0x4F,
    0x30, 0x30, 0x30, 0x35, 0x00, 0x08, 0x5F, 0x55, 0x49, 0x44, 0x01, 0x08,
    0x5F, 0x43, 0x52, 0x53, 0x11, 0x1A, 0x0A, 0x17, 0x86, 0x09, 0x00, 0x01,
    0x00, 0x02, 0x20, 0xC0, 0x00, 0x02, 0x00, 0x00, 0x89, 0x06, 0x00, 0x03,
    0x01, 0x06, 0x00, 0x00, 0x00, 0x79, 0x00, 0x5B, 0x82, 0x3B, 0x56, 0x49,
    0x4F, 0x32, 0x08, 0x5F, 0x48, 0x49, 0x44, 0x0D, 0x4C, 0x4E, 0x52, 0x4F,
    0x30, 0x30, 0x30, 0x35, 0x00, 0x08, 0x5F, 0x55, 0x49, 0x44, 0x0A, 0x02,
    0x08, 0x5F, 0x43, 0x52, 0x53, 0x11, 0x1A, 0x0A, 0x17, 0x86, 0x09, 0x00,
    0x01, 0x00, 0x04, 0x20, 0xC0, 0x00, 0x02, 0x00, 0x00, 0x89, 0x06, 0x00,
    0x03, 0x01, 0x07, 0x00, 0x00, 0x00, 0x79, 0x00,
};
#define ACPI_DSDT_LEN  ((uint32_t)sizeof(acpi_dsdt_aml))

typedef struct {
    uint32_t rsdp_gpa;
    uint32_t xsdt_gpa;
    uint32_t fadt_gpa;
    uint32_t madt_gpa;
    uint32_t dsdt_gpa;
    uint32_t lapic_gpa;
    uint32_t ioapic_gpa;
    uint32_t ncpu;         /* local APIC entries actually emitted   */
    uint32_t bytes;        /* how much of the window we touched */
} acpi_layout;

/* ---- tiny writers ---------------------------------------------------- */
static inline void acpi_zero(uint8_t* p, uint32_t n)
{
    for (uint32_t i = 0u; i < n; i++) p[i] = 0u;
}

static inline void acpi_p8(uint8_t* p, uint32_t o, uint32_t v)
{
    p[o] = (uint8_t)v;
}

static inline void acpi_p16(uint8_t* p, uint32_t o, uint32_t v)
{
    p[o] = (uint8_t)(v & 0xFFu);
    p[o + 1u] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void acpi_p32(uint8_t* p, uint32_t o, uint32_t v)
{
    for (uint32_t i = 0u; i < 4u; i++) p[o + i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static inline void acpi_p64(uint8_t* p, uint32_t o, uint64_t v)
{
    for (uint32_t i = 0u; i < 8u; i++) p[o + i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static inline void acpi_str(uint8_t* p, uint32_t o, const char* s, uint32_t n)
{
    for (uint32_t i = 0u; i < n; i++) p[o + i] = (uint8_t)(s[i] ? s[i] : ' ');
}

/* Byte that makes sum(p[0..n-1] + byte) wrap to zero. */
static inline uint8_t acpi_ck(const uint8_t* p, uint32_t n)
{
    uint8_t s = 0u;
    for (uint32_t i = 0u; i < n; i++) s = (uint8_t)(s + p[i]);
    return (uint8_t)(0u - s);
}

/* Standard 36-byte description header. */
static inline void acpi_head(uint8_t* t, const char* sig, uint32_t len, uint8_t rev)
{
    acpi_str(t, 0u, sig, 4u);
    acpi_p32(t, 4u, len);
    acpi_p8(t, 8u, rev);
    acpi_p8(t, 9u, 0u);              /* checksum filled in by the caller */
    acpi_str(t, 10u, "NXACPI", 6u);  /* OEM ID */
    acpi_str(t, 16u, "NEXOS   ", 8u);
    acpi_p32(t, 24u, 1u);            /* OEM revision */
    acpi_str(t, 28u, "NXOS", 4u);
    acpi_p32(t, 32u, 1u);            /* creator revision */
}

/* Fill in the checksum byte of a table whose length is already set. */
static inline void acpi_seal(uint8_t* t)
{
    uint32_t len = (uint32_t)t[4] | ((uint32_t)t[5] << 8) |
                   ((uint32_t)t[6] << 16) | ((uint32_t)t[7] << 24);
    t[9] = 0u;
    t[9] = acpi_ck(t, len);
}

/* NOTE: SCI enable and sleep-state entry are RUNTIME writes to the
 * PM1a_CNT_BLK I/O register (0x604, bit 0 = SCI_EN; bits 10..12 = SLP_TYP).
 * They are NOT FADT table fields -- the FADT only *describes* where the
 * register lives.  Never edit a sealed FADT byte to "enable" a feature:
 * that corrupts the field and breaks the checksum computed by acpi_seal(),
 * causing ACPICA to reject the table.  The guest's own ACPICA driver owns
 * the runtime enable sequence; this builder's job is to hand it valid,
 * self-consistent tables. */

/* ---- the tables ------------------------------------------------------
 *
 * `ncpu` local APIC entries are emitted, ACPI processor id == APIC id ==
 * the index.  Boot firmware numbers them 0..n-1 and the kernel keeps that
 * numbering in cpu_physical_id(), so a VMM that injects to "APIC id 1" is
 * injecting to logical CPU 1.
 *
 * With ncpu > 1 Linux will try to bring the APs up with INIT-SIPI-SIPI,
 * which means the VMM has to answer the ICR write and start a second
 * VMCB.  ncpu == 1 is still the default and keeps the single-vCPU path
 * byte-for-byte what it was.
 */
static inline void acpi_build_n(void* mem, uint32_t gpa_base,
                                uint32_t lapic_base, uint32_t ioapic_base,
                                uint32_t ncpu, acpi_layout* out)
{
    uint8_t* base = (uint8_t*)mem;
    acpi_zero(base, ACPI_TABLE_BYTES);

    if (ncpu == 0u) ncpu = 1u;
    if (ncpu > ACPI_MAX_CPU) ncpu = ACPI_MAX_CPU;

    out->rsdp_gpa   = gpa_base + ACPI_RSDP_OFF;
    out->xsdt_gpa   = gpa_base + ACPI_XSDT_OFF;
    out->fadt_gpa   = gpa_base + ACPI_FADT_OFF;
    out->madt_gpa   = gpa_base + ACPI_MADT_OFF;
    out->dsdt_gpa   = gpa_base + ACPI_DSDT_OFF;
    out->lapic_gpa  = lapic_base;
    out->ioapic_gpa = ioapic_base;
    out->ncpu       = ncpu;
    out->bytes      = ACPI_TABLE_BYTES;

    /* ---- DSDT: header only, empty AML stream ------------------------- */
    {
        uint8_t* t = base + ACPI_DSDT_OFF;
        for (uint32_t i = 0u; i < ACPI_DSDT_LEN; i++) t[i] = acpi_dsdt_aml[i];
    }

    /* ---- FADT ---------------------------------------------------------
     * The PM1 event/control blocks have to be named: ACPICA treats a zero
     * address as a BIOS bug and marks the table invalid.  We name the
     * conventional QEMU ports (0x600/0x604) and emulate them in the VMM's
     * port layer, so the guest never falls through to the real chipset.
     * SMI_CMD = 0 is what makes acpi_enable() return early instead of
     * waiting for an SCI handshake we cannot produce. */
    {
        uint8_t* t = base + ACPI_FADT_OFF;
        acpi_head(t, "FACP", ACPI_FADT_LEN, 4u);
        acpi_p32(t, 36u, 0u);                    /* FIRMWARE_CTRL (FACS)  */
        acpi_p32(t, 40u, out->dsdt_gpa);         /* DSDT                  */
        acpi_p8 (t, 44u, 1u);                    /* INT_MODEL = APIC      */
        acpi_p8 (t, 45u, 0u);                    /* PM profile unspecified*/
        acpi_p16(t, 46u, 9u);                    /* SCI_INT               */
        acpi_p32(t, 48u, 0u);                    /* SMI_CMD: no handshake */
        acpi_p8 (t, 52u, 0u);                    /* ACPI_ENABLE           */
        acpi_p8 (t, 53u, 0u);                    /* ACPI_DISABLE          */
        acpi_p32(t, 56u, 0x600u);                /* PM1a_EVT_BLK          */
        acpi_p32(t, 64u, 0x604u);                /* PM1a_CNT_BLK          */
        acpi_p8 (t, 88u, 4u);                    /* PM1_EVT_LEN           */
        acpi_p8 (t, 89u, 2u);                    /* PM1_CNT_LEN           */
        acpi_p16(t, 96u, 0x0404u);               /* P_LVL2_LAT > 100: no C2 */
        acpi_p16(t, 98u, 0x03E9u);               /* P_LVL3_LAT            */
        acpi_p16(t, 109u, 0x0004u);              /* IAPC_BOOT_ARCH: no VGA */
        acpi_p32(t, 112u, 0u);                   /* FLAGS                 */
        acpi_p64(t, 140u, out->dsdt_gpa);        /* X_DSDT                */
        /* X_PM1a_EVT_BLK @148 and X_PM1a_CNT_BLK @172: generic address
         * (space 1 = system I/O, width in bits, offset, access size). */
        acpi_p8 (t, 148u, 1u); acpi_p8 (t, 149u, 32u);
        acpi_p8 (t, 151u, 3u); acpi_p64(t, 152u, 0x600u);
        acpi_p8 (t, 172u, 1u); acpi_p8 (t, 173u, 16u);
        acpi_p8 (t, 175u, 2u); acpi_p64(t, 176u, 0x604u);
        acpi_seal(t);
    }

    /* ---- MADT ---------------------------------------------------------
     * 44-byte header, then per CPU:
     *   type 0  local APIC   acpi_id i, apic_id i, enabled
     * followed by:
     *   type 1  IOAPIC       id 0, 0xFEC00000, GSI base 0
     *   type 2  IRQ0 override -> GSI 2, edge, active high */
    {
        uint8_t* t = base + ACPI_MADT_OFF;
        uint32_t len = ACPI_MADT_LEN(ncpu);
        acpi_head(t, "APIC", len, 4u);
        acpi_p32(t, 36u, lapic_base);            /* local APIC address    */
        /* PCAT_COMPAT says "there is also a working 8259 pair".  Every PC
         * sets it, and Linux uses it to install the legacy PICs *in
         * addition* to the IOAPIC -- which is exactly the fallback the
         * VMM still models. */
        acpi_p32(t, 40u, 1u);

        uint32_t o = 44u;
        for (uint32_t c = 0u; c < ncpu; c++) {
            acpi_p8 (t, o + 0u, 0u);             /* type: local APIC      */
            acpi_p8 (t, o + 1u, 8u);
            acpi_p8 (t, o + 2u, (uint8_t)c);     /* ACPI processor ID     */
            acpi_p8 (t, o + 3u, (uint8_t)c);     /* APIC ID               */
            acpi_p32(t, o + 4u, 1u);             /* enabled               */
            o += 8u;
        }
        /* IOAPIC */
        acpi_p8 (t, o + 0u, 1u);
        acpi_p8 (t, o + 1u, 12u);
        acpi_p8 (t, o + 2u, 0u);                 /* IOAPIC id             */
        acpi_p8 (t, o + 3u, 0u);                 /* reserved              */
        acpi_p32(t, o + 4u, ioapic_base);
        acpi_p32(t, o + 8u, 0u);                 /* GSI base              */
        o += 12u;
        /* IRQ0 -> GSI2, conforms to bus (edge, active high) */
        acpi_p8 (t, o + 0u, 2u);
        acpi_p8 (t, o + 1u, 10u);
        acpi_p8 (t, o + 2u, 0u);                 /* bus: ISA              */
        acpi_p8 (t, o + 3u, 0u);                 /* source IRQ 0          */
        acpi_p32(t, o + 4u, 2u);                 /* GSI 2                 */
        acpi_p16(t, o + 8u, 0u);                 /* flags: conforms       */
        o += 10u;
        /* The table length must match what we actually wrote; a mismatch
         * makes ACPICA reject it ("Invalid length in table header"). */
        acpi_p32(t, 4u, o);
        acpi_seal(t);
    }

    /* ---- XSDT: FADT + MADT ------------------------------------------- */
    {
        uint8_t* t = base + ACPI_XSDT_OFF;
        acpi_head(t, "XSDT", ACPI_XSDT_LEN, 1u);
        acpi_p64(t, 36u, out->fadt_gpa);
        acpi_p64(t, 44u, out->madt_gpa);
        acpi_seal(t);
    }

    /* ---- RSDP, revision 2 --------------------------------------------
     * rsdt_address is left 0: a rev-2 consumer uses xsdt_address, and a
     * rev-0 consumer would choke on an XSDT signature it cannot read. */
    {
        uint8_t* t = base + ACPI_RSDP_OFF;
        acpi_str(t, 0u, "RSD PTR ", 8u);
        acpi_p8 (t, 8u, 0u);                     /* checksum (20 bytes)   */
        acpi_str(t, 9u, "NXACPI", 6u);
        acpi_p8 (t, 15u, 2u);                    /* revision 2            */
        acpi_p32(t, 16u, 0u);                    /* RSDT: unused          */
        acpi_p32(t, 20u, 36u);                   /* length                */
        acpi_p64(t, 24u, out->xsdt_gpa);
        t[8] = acpi_ck(t, 20u);
        acpi_p8 (t, 32u, 0u);                    /* extended checksum     */
        t[32] = acpi_ck(t, 36u);
    }
}

/* Single-CPU form, kept so existing callers and tests read the same.
 * `lapic_id` is accepted for source compatibility; the builder now numbers
 * CPUs 0..n-1 because that is the numbering the kernel derives from the
 * MADT and the VMM has to match when it injects. */
static inline void acpi_build(void* mem, uint32_t gpa_base,
                              uint32_t lapic_base, uint32_t ioapic_base,
                              uint8_t lapic_id, acpi_layout* out)
{
    (void)lapic_id;
    acpi_build_n(mem, gpa_base, lapic_base, ioapic_base, 1u, out);
}

#endif /* NEXOS_SVM_ACPI_TABLES_H */
