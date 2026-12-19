/* ============================================================================
 * usb_driver.c - USB driver for NexOS hot-load framework
 * ----------------------------------------------------------------------------
 * Exposes a USB bus Enumerator driver that the kernel can use to discover
 * USB devices on the root hub.  Also provides HID and MSC class capabilities.
 * ==========================================================================*/

#include "usb.h"
#include "driver_contract.h"
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ locals ---- */

/* Static instance for the USB bus enumerator driver */
typedef struct UsbBusDriver {
    const DriverKernelAPI *api;

    /* refcount */
    volatile int users;
    volatile int dying;

    /* device list - filled during enumeration */
    struct UsbDevice *devices[MAX_USB_DEVICES];
    int num_devices;
} UsbBusDriver;

static UsbBusDriver g_usb_bus;

/* ------------------------------------------------------------------ lifecycle hooks ---- */

/* USB bus enumerator init */
static int usb_bus_init(const DriverKernelAPI *api, void *ctx)
{
    (void)ctx;

    if (!api) return DRIVER_ERR_INVALID_ARG;
    if (api->abi_version != DRV_ABI_VERSION) return DRIVER_ERR_ABI_MISMATCH;

    g_usb_bus.api = api;
    g_usb_bus.users = 0;
    g_usb_bus.dying = 0;
    g_usb_bus.num_devices = 0;

    /* Zero the device table */
    for (int i = 0; i < MAX_USB_DEVICES; i++) {
        g_usb_bus.devices[i] = nullptr;
    }

    /* Initialise the USB core (enumerates root hub, etc.) */
    int rc = usb_init();
    if (rc < 0) {
        api->printk("[usb] usb_init failed\n");
        return rc;
    }

    /* TODO: Full enumeration of root hub ports would happen here.
     * For now, just mark as inited. */

    api->printk("[usb] bus init complete, %d devices found\n", g_usb_bus.num_devices);
    return DRIVER_OK;
}

/* USB bus enumerator unload */
static void usb_bus_unload(void *ctx)
{
    (void)ctx;

    /* Mark dying so no new users can enter */
    g_usb_bus.dying = 1;

    /* Wait for in-flight callers to drain */
    uint32_t spins = 0;
    while (g_usb_bus.users > 0 && spins < 1000000u) {
        spins++;
        __asm__ __volatile__("pause");
    }

    /* Free all enumerated devices */
    for (int i = 0; i < g_usb_bus.num_devices; i++) {
        if (g_usb_bus.devices[i]) {
            usb_device_release(g_usb_bus.devices[i]);
            g_usb_bus.devices[i] = nullptr;
        }
    }
    g_usb_bus.num_devices = 0;

    g_usb_bus.api = nullptr;
    api->printk("[usb] bus unloaded\n");
}

/* USB bus enumerator suspend */
static int usb_bus_suspend(void *ctx)
{
    (void)ctx;
    g_usb_bus.dying = 1;
    return DRIVER_OK;
}

/* USB bus enumerator resume */
static int usb_bus_resume(void *ctx)
{
    (void)ctx;
    g_usb_bus.dying = 0;
    return DRIVER_OK;
}

/* ------------------------------------------------------------------ class driver hooks ---- */

/* HID class init - very lightweight, just initialises internal state */
static int hid_class_init(const DriverKernelAPI *api, void *ctx)
{
    (void)ctx;
    hid_init();
    return DRIVER_OK;
}

/* MSC class init - initialise MSC state */
static int msc_class_init(const DriverKernelAPI *api, void *ctx)
{
    (void)ctx;
    /* MSC init is per-device; called after device attachment */
    return DRIVER_OK;
}

/* ------------------------------------------------------------------ driver symbols ----
 * The framework looks for these exported symbols to resolve kernel
 * dependencies.  We need kmalloc, kfree, printk at minimum. */
static DriverSymbolReq g_usb_symbols[] = {
    { "kmalloc", 0 },
    { "kfree", 0 },
    { "printk", 0 },
    { 0, 0 }
};

/* ------------------------------------------------------------------ driver descriptor ----

 * Version 1: USB bus enumerator driver.
 * This is the primary driver that provides USB discovery services.
 * Later versions can add HID and MSC class support. */
#define USB_BUS_DRIVER_VERSION  0x00010000u  /* 1.0 */

DriverHeader usb_bus_driver_v1 = {
    DRV_MAGIC,
    DRV_ABI_VERSION,
    USB_BUS_DRIVER_VERSION,
    sizeof(DriverHeader),
    "usb_bus",                          /* unique name */
    "USB bus enumerator and core driver",
    /* deps */ (const char* const[]) { 0 },   /* NULL-terminated */
    /* symbols */ g_usb_symbols,
    /* symbol_count */ 3,
    /* init */ usb_bus_init,
    /* unload */ usb_bus_unload,
    /* suspend */ usb_bus_suspend,
    /* resume */ usb_bus_resume,
    /* flags */ 0,
    /* reserved */ { 0, 0, 0, 0 }
};

/* Version 2: Add HID class support */
#define USB_HID_DRIVER_VERSION  0x00020000u  /* 2.0 */

DriverHeader usb_hid_driver_v1 = {
    DRV_MAGIC,
    DRV_ABI_VERSION,
    USB_HID_DRIVER_VERSION,
    sizeof(DriverHeader),
    "usb_hid",                          /* unique name */
    "USB HID class driver (keyboard/mouse)",
    /* deps */ (const char* const[]) { "usb_bus", 0 },   /* depends on bus */
    /* symbols */ g_usb_symbols,
    /* symbol_count */ 3,
    /* init */ hid_class_init,
    /* unload */ nullptr,               /* no special unload needed */
    /* suspend */ nullptr,              /* optional */
    /* resume */ nullptr,               /* optional */
    /* flags */ DRV_FLAG_IRQ_SAFE,      /* may handle interrupt endpoints */
    /* reserved */ { 0, 0, 0, 0 }
};

/* Version 3: Add MSC class support */
#define USB_MSC_DRIVER_VERSION  0x00030000u  /* 3.0 */

DriverHeader usb_msc_driver_v1 = {
    DRV_MAGIC,
    DRV_ABI_VERSION,
    USB_MSC_DRIVER_VERSION,
    sizeof(DriverHeader),
    "usb_msc",                          /* unique name */
    "USB Mass Storage class driver (BOT protocol)",
    /* deps */ (const char* const[]) { "usb_bus", 0 },   /* depends on bus */
    /* symbols */ g_usb_symbols,
    /* symbol_count */ 3,
    /* init */ msc_class_init,
    /* unload */ nullptr,
    /* suspend */ nullptr,
    /* resume */ nullptr,
    /* flags */ 0,
    /* reserved */ { 0, 0, 0, 0 }
};

/* Exported symbols the loader looks for. */
const DriverHeader *nexos_driver_header_v1 = &usb_bus_driver_v1;
const DriverHeader *nexos_driver_header_v2 = &usb_hid_driver_v1;
const DriverHeader *nexos_driver_header_v3 = &usb_msc_driver_v1;

/* ------------------------------------------------------------------ utility functions exported for other drivers ---- */

/* Find a USB device by vendor/product ID */
struct UsbDevice *usb_find_device_by_vid_pid(uint16_t vid, uint16_t pid)
{
    return usb_find_device(vid, pid);
}

/* Get the number of enumerated devices */
int usb_get_device_count(void)
{
    return g_usb_bus.num_devices;
}

/* Get a device by index in the enumeration */
struct UsbDevice *usb_get_device_at(int idx)
{
    if (idx < 0 || idx >= g_usb_bus.num_devices) return nullptr;
    return g_usb_bus.devices[idx];
}