/* ============================================================================
 * usb.h - USB core definitions for NexOS
 * ----------------------------------------------------------------------------
 * Freestanding C.  No libc, no exceptions, no RTTI.  Used by both the
 * USB bus driver and class drivers (HID, MSC).
 * ==========================================================================*/

#ifndef NEXOS_USB_H
#define NEXOS_USB_H

#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------------ USB basics ---- */

/* USB request types (bmRequestType bit fields) */
#define USB_REQ_DIR_IN     (1u << 7)   /* 0 = host-to-device, 1 = device-to-host */
#define USB_REQ_DIR_OUT    (0u << 7)
#define USB_REQ_TYPE_STANDARD (0u << 5)
#define USB_REQ_TYPE_CLASS    (1u << 5)
#define USB_REQ_TYPE_VENDOR   (2u << 5)
#define USB_REQ_TYPE_RESERVED (3u << 5)
#define USB_REQ_RECIPIENT_DEVICE (0u << 0)
#define USB_REQ_RECIPIENT_INTERFACE (1u << 0)
#define USB_REQ_RECIPIENT_ENDPOINT (2u << 0)
#define USB_REQ_RECIPIENT_OTHER   (3u << 0)

/* Standard requests */
#define USB_REQ_GET_STATUS      0x00
#define USB_REQ_CLEAR_FEATURE     0x01
#define USB_REQ_SET_FEATURE       0x03
#define USB_REQ_SET_ADDRESS       0x00   /* actually sets device address later in enumeration */
#define USB_REQ_GET_DESCRIPTOR    0x06
#define USB_REQ_SET_DESCRIPTOR    0x07
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_REQ_GET_INTERFACE     0x0A
#define USB_REQ_SET_INTERFACE     0x0B

/* Descriptor types */
#define USB_DT_DEVICE            1
#define USB_DT_CONFIG            2
#define USB_DT_STRING            3
#define USB_DT_INTERFACE        4
#define USB_DT_ENDPOINT         5
#define USB_DT_DEVICE_QUALIFIER 6
#define USB_DT_OTHER_SPEED_CFG   7
#define USB_DT_INTERFACE_POWER    8
#define USB_DT_HID               0x21
#define USB_DT_REPORT            0x22
#define USB_DT_PHYSICAL         0x23
#define USB_DT_CS_INTERFACE      0x24
#define USB_DT_CS_ENDPOINT        0x25

/* USB endpoint transfer types */
#define USB_EP_TYPE_CONTROL     0
#define USB_EP_TYPE_ISOCHRONOUS 1
#define USB_EP_TYPE_BULK        2
#define USB_EP_TYPE_INTERRUPT   3

/* USB device states */
#define USB_STATE_DEFAULT       1
#define USB_STATE_ADDRESS       2
#define USB_STATE_CONFIGURED    3

/* Max packet sizes */
#define USB_MAX_PACKET_8        8
#define USB_MAX_PACKET_16       16
#define USB_MAX_PACKET_32       32
#define USB_MAX_PACKLET_64      64
#define USB_MAX_PACKET_512     512

/* Maximum string descriptor length */
#define USB_MAX_STRING_LEN      256

/* URB (USB Request Block) - submitted to USB core for processing */
typedef struct Urb {
    uint8_t        setup[8];       /* setup packet for control requests */
    uint8_t        *data;          /* data buffer */
    uint32_t        data_len;      /* data transfer length */
    uint8_t         status;        /* completion status */
    uint32_t        actual;        /* actual bytes transferred */
    void           *priv;          /* driver-private data */
    void           (*complete)(struct Urb *urb); /* completion callback */
} Urb;

/* USB device information */
typedef struct UsbDevice {
    uint8_t         address;       /* device address assigned by host */
    uint8_t         state;         /* USB_STATE_* */
    uint16_t        vendor_id;
    uint16_t        product_id;
    uint16_t        bcd_device;
    uint8_t         max_pkt_ep0;   /* max packet size for endpoint 0 */
    uint8_t         num_configs;
    uint8_t         *config_desc;  /* configuration descriptor */
    uint8_t         *string_desc[3]; /* manufacturer, product, serial */
} UsbDevice;

/* USB configuration descriptor parsing */
typedef struct UsbConfigDesc {
    uint8_t  *desc;
    uint16_t  desc_len;
    uint8_t   num_interfaces;
    uint8_t   *interface_descs;    /* packed interface descs */
} UsbConfigDesc;

/* USB interface information */
typedef struct UsbInterface {
    uint8_t  interface_num;
    uint8_t  alternate_setting;
    uint8_t  num_endpoints;
    uint8_t  class_code;
    uint8_t  subclass_code;
    uint8_t  protocol_code;
    uint8_t  *endpoint_descs;      /* packed endpoint descs */
} UsbInterface;

/* USB endpoint information */
typedef struct UsbEndpoint {
    uint8_t  bEndpointAddress;   /* bit 7 = direction, bits 3:0 = number */
    uint8_t  bmAttributes;       /* transfer type */
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} UsbEndpoint;

/* HID class-specific requests */
#define HID_REQ_GET_REPORT      0x01
#define HID_REQ_GET_IDLE        0x02
#define HID_REQ_GET_PROTOCOL    0x03
#define HID_REQ_SET_REPORT      0x09
#define HID_REQ_SET_IDLE        0x0A
#define HID_REQ_SET_PROTOCOL    0x01

/* HID descriptor sub-types and sizes */
#define HID_DESC_HID            0x00
#define HID_DESC_REPORT         0x01
#define HID_DESC_PHYSICAL       0x02
#define HID_DESC_COUNTRY        0x03
#define HID_DESC_SIZE           9

/* HID class requests bmRequestType */
#define USB_REQ_HID_DIR_IN     (1u << 7)
#define USB_REQ_HID_TYPE       (1u << 5)
#define USB_REQ_HID_RECIPIENT  (1u << 0)

/* MSC (Mass Storage Class) requests */
#define MSC_REQ_RESET            0xFF
#define MSC_REQ_GET_MAX_LUN      0xFE
#define MSC_REQ_BOT_RESET        0xFF   /* BOT-specific reset */
#define MSC_REQ_BOT_GET_MAX_LUN  0x10    /* BOT get max LUN */

/* BOT (Bulk-Only Transport) command block wrapper */
typedef struct BotCommandBlock {
    uint32_t  dSignature;     /* 0x43425355 = 'USBC' */
    uint8_t   bLUN;
    uint8_t   bCBWLength;     /* 0x1f (must be 1f for valid) */
    uint8_t   bReserved;
    uint32_t  dwTransferLength;
    uint8_t   bmFlags;        /* 1 = host to device, 0 = device to host */
    uint8_t   bCBWCBLength;
    uint8_t   CBWCB[16];      /* command (10-16 bytes) */
} BotCommandBlock;

/* BOT data transfer wrapper */
typedef struct BotDataTransfer {
    uint32_t  dSignature;     /* 0x53425355 = 'USBS' */
    uint8_t   bLUN;
    uint8_t   bDataLen[4];
    uint8_t   wReserved[2];
    uint8_t   Data[1];          /* flexible array member */
} BotDataTransfer;

/* BOT command status wrapper */
typedef struct BotCommandStatus {
    uint32_t  dSignature;     /* 0x53425355 = 'USC' */
    uint8_t   bStatus;
    uint8_t   bResidue[3];
    uint8_t   bCSWLength;
} BotCommandStatus;

/* MSC status values */
#define MSC_STATUS_PASS         0x00
#define MSC_STATUS_FAIL         0x01
#define MSC_STATUS_PHASE_ERROR  0x02

/* USB error codes */
#define USB_ERR_NONE            0
#define USB_ERR_TIMEOUT       1
#define USB_ERR_NO_DEVICE     2
#define USB_ERR_NOT_FOUND     3
#define USB_ERR_IO            4
#define USB_ERR_STALLED       5

/* Function declarations */

uint8_t usb_init(void);
struct UsbDevice* usb_device_enumerate(uint8_t address);
void usb_device_free(struct UsbDevice *dev);

struct UsbInterface* usb_device_get_interface(struct UsbDevice *dev, uint8_t iface_num);
struct UsbEndpoint* usb_interface_get_endpoint(struct UsbInterface *iface, uint8_t ep_num);

struct UsbDevice* usb_find_device(uint16_t vid, uint16_t pid);
void usb_device_release(struct UsbDevice *dev);

int hid_parse_descriptor(uint8_t *desc, uint16_t desc_len, uint8_t *report_desc, uint16_t report_max);
int hid_read_report(struct UsbDevice *dev, uint8_t iface, uint8_t report_type, uint8_t *data, uint16_t max_len);
int hid_set_idle(struct UsbDevice *dev, uint8_t iface, uint8_t duration, uint8_t report_id);

int msc_init(struct UsbDevice *dev);
int msc_get_max_lun(struct UsbDevice *dev);
int msc_read_sectors(struct UsbDevice *dev, uint8_t lun, uint32_t lba, uint8_t *buf, uint32_t count);
int msc_write_sectors(struct UsbDevice *dev, uint8_t lun, uint32_t lba, const uint8_t *buf, uint32_t count);
int msc_inquiry(struct UsbDevice *dev, uint8_t lun, uint8_t *data, uint16_t max_len);
int msc_read_capacity(struct UsbDevice *dev, uint8_t lun, uint32_t *lba, uint32_t *block_size);

#endif /* NEXOS_USB_H */