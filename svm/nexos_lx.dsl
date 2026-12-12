/*
 * nexos_lx.dsl -- ACPI DSDT source for the NexOS Linux guest.
 *
 * The guest kernel has virtio_mmio built as a module but
 * CONFIG_VIRTIO_MMIO_CMDLINE_DEVICES=n, so "virtio_mmio.device=..." on the
 * command line does nothing: ACPI is the only way to instantiate the
 * devices on x86.
 *
 *   VIO0  0xC0200000  size 0x200  IRQ 5   virtio-blk  (guest root disk)
 *   VIO1  0xC0200200  size 0x200  IRQ 6   virtio-net
 *   VIO2  0xC0200400  size 0x200  IRQ 7   virtio-9p   (host file share)
 *
 * All three windows live inside the same not-present 2 MiB PDE at
 * 0xC0200000, so a new device costs no extra NPT work.
 *
 * Interrupts are Edge/ActiveHigh on purpose: irq4 (ttyS0), which works,
 * is edge, and Level never produced an EOI in this VMM.
 *
 * Regenerate the embedded array in svm/acpi_tables.h with:
 *     iasl -tc nexos_lx.dsl
 *     python3 tools/lx/aml_to_header.py nexos_lx.aml
 */
DefinitionBlock ("", "DSDT", 2, "NEXOS", "NEXLX", 1) {
    Scope (\_SB_) {
        Device (VIO0) {
            Name (_HID, "LNRO0005")
            Name (_UID, 0)
            Name (_CRS, ResourceTemplate () {
                Memory32Fixed (ReadWrite, 0xC0200000, 0x200)
                Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) {5}
            })
        }
        Device (VIO1) {
            Name (_HID, "LNRO0005")
            Name (_UID, 1)
            Name (_CRS, ResourceTemplate () {
                Memory32Fixed (ReadWrite, 0xC0200200, 0x200)
                Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) {6}
            })
        }
        Device (VIO2) {
            Name (_HID, "LNRO0005")
            Name (_UID, 2)
            Name (_CRS, ResourceTemplate () {
                Memory32Fixed (ReadWrite, 0xC0200400, 0x200)
                Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) {7}
            })
        }
    }
}
