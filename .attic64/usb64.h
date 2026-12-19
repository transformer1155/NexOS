// usb64.h - minimal xHCI (USB 3.0) host-controller driver, 64-bit kernel.
//
// Self-contained: this header/implementation pair does NOT call any helper
// from kernel64.cpp.  Serial output, PCI config access, MMIO and port I/O are
// all private to usb64.cpp so the translation unit can be dropped into the
// build without touching the main kernel.
//
// Scope (see usb64.cpp for the full honesty note):
//   * PCI bus-0 scan for class 0x0C0330, BAR0 MMIO, bus-master enable
//   * xHCI reset / DCBAAP / CONFIG / RUN, command ring + event ring setup
//   * port scan, port power + reset, port speed reporting
//   * event-ring polling, command-completion and transfer-event decoding
//   * best-effort HID boot-keyboard enumeration (GET_DESCRIPTOR,
//     SET_CONFIGURATION, boot protocol, interrupt-IN) and 8-byte report parse
//
// Physical addresses used in DMA structures assume the kernel's identity
// mapping (linked at 0x100000, 1 GiB pages cover 0..8 GiB), exactly like the
// existing hda64.cpp driver.

#ifndef USB64_H
#define USB64_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Scan bus 0, initialise every xHCI controller found, start port enumeration.
// Returns the number of controllers successfully brought out of reset.
int usb64_init(void);

// Drain the event ring of each controller and advance the (single-device)
// enumeration state machine.  Call from the kernel main loop / timer tick.
void usb64_poll(void);

// Serial dump: xHCI version, slot/port counts, controller BAR, port status,
// detected device speed and the current enumeration state.
void usb64_selftest(void);

// ---- Optional consumers for keyboard input --------------------------
// Number of controllers found by usb64_init().
int usb64_controller_count(void);

// Non-zero once an interrupt-IN transfer has produced a valid boot report.
int usb64_keyboard_ready(void);

// Last HID usage ID seen (0 = none).  Boot-keyboard usage IDs are 0x04..0x66
// for letters/numbers and 0xE0..0xE7 for modifiers.
int usb64_keyboard_last_key(void);

// True while the given HID usage ID is physically down.
int usb64_keyboard_key_down(uint8_t usage);

// Pop one pending key press into *out.  Returns 1 when a key was returned.
int usb64_keyboard_consume(uint8_t* out);

#ifdef __cplusplus
}
#endif

#endif // USB64_H
