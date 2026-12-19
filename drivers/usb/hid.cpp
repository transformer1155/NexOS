/* ============================================================================
 * hid.cpp - HID class driver for NexOS
 * ----------------------------------------------------------------------------
 * Supports boot protocol keyboard and mouse, report descriptor parsing,
 * and HID class-specific control requests.
 * ==========================================================================*/

#include "usb.h"
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ locals ---- */

/* Maximum report descriptor size we'll parse */
#define MAX_REPORT_DESC 256

/* Key state tracking for keyboard */
typedef struct KeyboardState {
    uint8_t  keys[6];         /* up to 6 simultaneous key presses */
    uint8_t  modifiers;       /* modifier keys (Ctrl, Shift, Alt) */
    bool     leds;            /* NumLock/CapLock/ScrollLock */
} KeyboardState;

static KeyboardState g_kb_state;

/* Mouse state tracking */
typedef struct MouseState {
    int8_t  dx;               /* delta X */
    int8_t  dy;               /* delta Y */
    int8_t  dz;               /* delta Z (wheel) */
    uint8_t buttons;         /* button bits: 0x01=left, 0x02=right, 0x04=middle */
} MouseState;

static MouseState g_mouse_state;

/* ------------------------------------------------------------------ hid_init --
 * Initialise the HID subsystem.
 * Called once during USB core initialisation.
 * Returns 0 on success. */
int hid_init(void)
{
    memset(&g_kb_state, 0, sizeof(g_kb_state));
    memset(&g_mouse_state, 0, sizeof(g_mouse_state));
    return 0;
}

/* ------------------------------------------------------------------ hid_parse_report_desc --
 * Parse a HID report descriptor into a simpler format.
 * report_desc: raw report descriptor from device
 * report_desc_len: length of report descriptor
 * out_parsed: output parsed report structure
 * Returns 0 on success, negative on error. */
int hid_parse_report_desc(const uint8_t *report_desc, uint16_t report_desc_len,
                          uint8_t *out_parsed, uint16_t out_max)
{
    if (!report_desc || !out_parsed || out_max == 0) return -1;

    /* Simple linear copy for now; a full parser would decode
     * the tag-based structure to extract fields, limits, etc.
     * This is sufficient for basic keyboard/mouse operation. */
    uint16_t copy_len = report_desc_len < out_max ? report_desc_len : out_max;
    memcpy(out_parsed, report_desc, copy_len);

    return 0;
}

/* ------------------------------------------------------------------ hid_process_report --
 * Process an incoming HID report report.
 * report_id: optional report ID byte (0 if not used)
 * data: report data bytes
 * data_len: number of data bytes
 * Returns 0 on success. */
int hid_process_report(uint8_t report_id, const uint8_t *data, uint16_t data_len)
{
    if (!data || data_len == 0) return -1;

    /* First byte is typically the report ID (if not implicit) */
    uint8_t *payload = (uint8_t *)data;
    uint16_t payload_len = data_len;

    if (report_id && data_len > 0) {
        /* Skip the report ID byte */
        payload++;
        payload_len--;
        if (payload_len == 0) return 0;
    }

    /* Determine report type from the parsed descriptor.
     * For now, we just handle the standard boot protocol formats. */

    /* Check if this looks like a keyboard report (typical: 8 bytes:
     * 1 byte modifiers, 1 byte reserved, 6 bytes key codes) */
    if (payload_len >= 8) {
        /* Keyboard report */
        g_kb_state.modifiers = payload[0];
        memcpy(g_kb_state.keys, payload + 1, 6);
        return 0;
    }

    /* Check if this looks like a mouse report (typical: 4-5 bytes:
     * 1 byte buttons, 1 byte X, 1 byte Y, [1 byte Z wheel]) */
    if (payload_len >= 4) {
        g_mouse_state.buttons = payload[0];
        g_mouse_state.dx = (int8_t)payload[1];
        g_mouse_state.dy = (int8_t)payload[2];
        if (payload_len >= 5) {
            g_mouse_state.dz = (int8_t)payload[3]; /* wheel often at byte 3 */
        } else {
            g_mouse_state.dz = 0;
        }
        return 0;
    }

    /* Unknown report format - just consume it */
    (void)payload;
    (void)payload_len;

    return 0;
}

/* ------------------------------------------------------------------ hid_get_keyboard_state --
 * Get current keyboard state.
 * Returns pointer to KeyboardState structure. */
const KeyboardState* hid_get_keyboard_state(void)
{
    return &g_kb_state;
}

/* ------------------------------------------------------------------ hid_get_mouse_state --
 * Get current mouse state.
 * Returns pointer to MouseState structure. */
const MouseState* hid_get_mouse_state(void)
{
    return &g_mouse_state;
}

/* ------------------------------------------------------------------ hid_set_leds --
 * Set HID LEDs (NumLock, CapLock, ScrollLock).
 * called from keyboard driver when toggle state changes.
 * leds: bit 0 = NumLock, bit 1 = CapLock, bit 2 = ScrollLock
 * Returns 0 on success, negative on error. */
int hid_set_leds(uint8_t leds)
{
    if (!dev) return -1;

    g_kb_state.leds = (leds != 0);

    /* HID SET_REPORT request with report type = LED (0x03)
     * bmRequestType: 0x01 (host-to-device, class, interface)
     * bRequest: SET_REPORT (0x09)
     * wValue: (report_type << 8) | report_id = (0x03 << 8) | 0 = 0x0300
     * wIndex: interface number
     * wLength: 1 (LED report)
     * data: &leds (1 byte)
     *
     * TODO: Submit actual URB.
     * For now, just update internal state. */
    (void)dev;

    return 0;
}

/* ------------------------------------------------------------------ Internal device pointer for hid_set_leds --
 * We need a device pointer. For now, use a global or pass it through.
 * In a full implementation, the keyboard driver would pass the interface. */
static struct UsbDevice *g_hid_dev = nullptr;

/* Set the global HID device (called during enumeration) */
void hid_set_device(struct UsbDevice *dev)
{
    g_hid_dev = dev;
}

/* ------------------------------------------------------------------ hid_set_leds with device --
 * Updated version that takes a device parameter. */
int hid_set_leds_dev(struct UsbDevice *dev, uint8_t leds)
{
    if (!dev) return -1;

    g_kb_state.leds = (leds != 0);

    /* TODO: Send SET_REPORT control transfer to device.
     * bmRequestType: 0x01
     * bRequest: SET_REPORT (0x09)
     * wValue: (0x03 << 8) | 0 = 0x0300 (LED report, report ID 0)
     * wIndex: interface number
     * wLength: 1
     * data: &leds
     *
     * For now, just update internal state. */
    return 0;
}