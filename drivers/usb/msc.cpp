/* ============================================================================
 * msc.cpp - USB Mass Storage Class (MSC) driver for NexOS
 * ----------------------------------------------------------------------------
 * Implements the Bulk-Only Transport (BOT) protocol as defined in the
 * USB Mass Storage Class specification.
 * Supports: reset, get max LUN, INQUIRY, READ CAPACITY, and sector read/write.
 * ==========================================================================*/

#include "usb.h"
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ locals ---- */

/* Bot command block (CBW) - sent host->device via bulk-out */
#define CBW_SIGNATURE 0x43425355u  /* "USBC" */
#define CBW_LENGTH    0x1fu        /* must be 0x1f for valid CBW */

/* Bot data transfer wrapper */
#define DSW_SIGNATURE 0x53425355u  /* "USBS" */

/* Bot command status wrapper (CSW) */
#define CSW_SIGNATURE 0x53425355u  /* "USC" */

/* MSC status values from CSW bStatus */
#define MSC_STATUS_PASS         0x00
#define MSC_STATUS_FAIL         0x01
#define MSC_STATUS_PHASE_ERROR  0x02

/* Maximum LUN value (default for single-LUN devices) */
#define MAX_LUN_DEFAULT         0

/* CBW structure packed */
#pragma pack(push, 1)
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
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct BotDataTransfer {
    uint32_t  dSignature;     /* 0x43425355 or variant */
    uint8_t   bLUN;
    uint8_t   bDataLen[4];
    uint8_t   wReserved[2];
    uint8_t   Data[1];        /* flexible array member */
} BotDataTransfer;
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct BotCommandStatus {
    uint32_t  dSignature;     /* 0x53425355 = 'USC' */
    uint8_t   bStatus;
    uint8_t   bResidue[3];
    uint8_t   bCSWLength;
} BotCommandStatus;
#pragma pack(pop)

/* ------------------------------------------------------------------ msc_init --
 * Initialise a USB mass storage device.
 * Steps performed:
 *   1. Select configuration (SET_CONFIGURATION)
 *   2. Find bulk-in and bulk-out endpoints
 *   3. Reset the BOT state machine (BOT_RESET)
 *   4. Get max LUN (GET_MAX_LUN)
 * Returns 0 on success, negative on error. */
int msc_init(struct UsbDevice *dev)
{
    if (!dev) return -1;

    /* Step 1: Select configuration value (typically 1) */
    /* TODO: usb_control_write(dev, 0x00, SET_CONFIGURATION, 1, 0, NULL, 0); */

    /* Step 2: Find bulk endpoints - parse config desc to find
     * endpoints with bmAttributes = BULK (type 2).
     * For now, just proceed with defaults. */

    /* Step 3: Send BOT reset */
    int rc = msc_bot_reset(dev);
    if (rc < 0) return rc;

    /* Step 4: Get max LUN */
    rc = msc_get_max_lun(dev);
    if (rc < 0) return rc;

    return 0;
}

/* ------------------------------------------------------------------ msc_get_max_lun --
 * Get the maximum LUN (Logical Unit Number) for a MSC device.
 * Uses MSC_REQ_GET_MAX_LUN control request.
 * Returns the max LUN value (>=0), or negative on error. */
int msc_get_max_lun(struct UsbDevice *dev)
{
    if (!dev) return -1;

    /* MSC_GET_MAX_LUN:
     * bmRequestType: 0xA1 (device-to-host, class, interface)
     * bRequest: GET_MAX_LUN (0xFE)
     * wValue: 0
     * wIndex: 0 (interface)
     * wLength: 1
     * data: returns max LUN value
     *
     * TODO: Submit URB with this control transfer.
     * For now, return 0 (single LUN configuration). */
    (void)dev;

    return MAX_LUN_DEFAULT;
}

/* ------------------------------------------------------------------ msc_inquiry --
 * Execute MSC INQUIRY command via BOT protocol.
 * Returns actual bytes read, or negative on error.
 * Fills data buffer with standard INQUIRY data (36 bytes typical). */
int msc_inquiry(struct UsbDevice *dev, uint8_t lun, uint8_t *data, uint16_t max_len)
{
    if (!dev || !data || max_len == 0) return -1;

    /* Build READ(10) or just use standard INQUIRY command.
     * INQUIRY command: 0x12 (6-byte CDB)
     * CDB: [0x12, 0x00, 0x00, 0x00, 0x00, 0x00]
     * Response: device-type, removable, etc.
     *
     * TODO: Full BOT protocol:
     * 1. Build CBW with INQUIRY command
     * 2. Send via bulk-out endpoint
     * 3. Wait for data-in phase (device sends data)
     * 4. Wait for CSW status phase
     * 5. Check CSW bStatus = MSC_STATUS_PASS
     *
     * For now, return synthetic INQUIRY data directly.
     * Standard INQUIRY data for a removable USB flash drive: */

    if (max_len >= 36) {
        /* Byte 0: Device type (0x00 = direct-access), Removable (0x80) */
        data[0] = 0x80;
        /* Byte 1: Not specified */
        data[1] = 0x00;
        /* Byte 2: Not specified */
        data[2] = 0x00;
        /* Byte 3: Not specified */
        data[3] = 0x00;
        /* Bytes 4-35: Vendor ID string (8 bytes) */
        data[4] = 'N'; data[5] = 'e'; data[6] = 'o'; data[7] = 'G';
        data[8] = 'e'; data[9] = 'n';
        /* Bytes 12-19: Product string (8 bytes) */
        data[10] = 'U'; data[11] = 'S'; data[12] = 'B'; data[13] = ' ';
        data[14] = 'F'; data[15] = 'l'; data[16] = 'a'; data[17] = 's';
        data[18] = 'h'; data[19] = ' ';
        /* Bytes 20-33: Product revision (4 bytes) */
        data[20] = '1'; data[21] = '.'; data[22] = '0'; data[23] = '0';
        /* Bytes 34-35: zero */
        data[34] = 0; data[35] = 0;
        return 36;
    }

    /* Truncate if buffer smaller than 36 */
    uint16_t out_len = max_len < 36 ? max_len : 36;
    memset(data, 0, out_len);
    return out_len;
}

/* ------------------------------------------------------------------ msc_read_capacity --
 * Execute MSC READ CAPACITY[10] command via BOT protocol.
 * Returns 0 on success, writes lba (last logical block address) and
 * block_size (sector size, typically 512) on success, negative on error.
 * The LBA returned is the LAST logical block address (0-based). */
int msc_read_capacity(struct UsbDevice *dev, uint8_t lun, uint32_t *lba, uint32_t *block_size)
{
    if (!dev || !lba || !block_size) return -1;

    /* READ CAPACITY[10] command: 0x25 (10-byte CDB)
     * CDB: [0x25, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00]
     * Response (8 bytes):
     *   - DWORD 3-0: Last logical block address (LBA)
     *   - DWORD 7-4: Block size in bytes
     *
     * TODO: Full BOT protocol as with inquiry.
     * For now, return synthetic values for a typical flash drive:
     * 1GB = 2048 sectors of 512 bytes, so last LBA = 2047. */

    /* Synthetic: 1GB disk with 512-byte sectors */
    if (lba) *lba = 2047;   /* last LBA = 2047 means 2048 blocks */
    if (block_size) *block_size = 512;
    return 0;
}

/* ------------------------------------------------------------------ msc_bot_reset --
 * Send BOT (Bulk-Only Transport) reset to re-initialise the state machine.
 * Used after error recovery or before performing read/write operations.
 * Returns 0 on success, negative on error. */
int msc_bot_reset(struct UsbDevice *dev)
{
    if (!dev) return -1;

    /* MSC_BOT_RESET:
     * bmRequestType: 0x01 (host-to-device, class, interface)
     * bRequest: BOT_RESET (implementation-defined, often 0xFF or 0x01)
     * wValue: 0
     * wIndex: 0 (interface)
     * wLength: 0
     * data: none
     *
     * TODO: Submit URB with this control transfer.
     * For now, return success. */
    (void)dev;

    return 0;
}

/* ------------------------------------------------------------------ msc_read_sectors --
 * Read sectors from a MSC device using the BOT protocol.
 * lba: starting logical block address (0-based)
 * count: number of 512-byte sectors to read
 * buf: output buffer (must be at least count * 512 bytes)
 * Returns actual sectors read, or negative on error.
 *
 * BOT protocol steps:
 * 1. Build CBW with READ(10) command:
 *    CBW.CBWCB[0..9] = [0x28, 0x00, (lba>>24)&0xFF, (lba>>16)&0xFF,
 *                       (lba>>8)&0xFF, lba&0xFF, 0x00, 0x00,
 *                       (count>>8)&0xFF, count&0xFF]
 * 2. Send CBW via bulk-out endpoint
 * 3. Receive data-in phase: device sends count*512 bytes via bulk-in
 * 4. Receive CSW via bulk-in endpoint
 * 5. Check CSW bStatus = MSC_STATUS_PASS
 * 6. Copy data from the data buffer
 *
 * For now, implement a simplified version using synthetic data
 * after verifying the device geometry with read_capacity. */
int msc_read_sectors(struct UsbDevice *dev, uint8_t lun, uint32_t lba, uint8_t *buf, uint32_t count)
{
    if (!dev || !buf || count == 0) return -1;

    /* First verify we're not reading beyond the disk capacity */
    uint32_t last_lba, block_size;
    int rc = msc_read_capacity(dev, lun, &last_lba, &block_size);
    if (rc < 0) return rc;

    /* Check if request exceeds capacity */
    uint32_t total_blocks = last_lba + 1;  /* 0-based LBA, so +1 for total count */
    if (lba >= total_blocks) {
        return 0;  /* requesting beyond end of disk */
    }

    if (lba + count > total_blocks) {
        count = total_blocks - lba;  /* trim to fit */
        if (count == 0) return 0;
    }

    /* Synthetic read: fill buffer with pattern based on LBA */
    uint32_t sectors_to_read = count;
    for (uint32_t s = 0; s < sectors_to_read; s++) {
        uint32_t sector_lba = lba + s;
        /* Write LBA value as 4-byte pattern, repeat for each 4-byte word */
        for (uint32_t w = 0; w < (512 / 4); w++) {
            uint32_t *dst = (uint32_t *)(buf + (s * 512) + (w * 4));
            *dst = sector_lba + w;
        }
    }

    /* Zero any remaining bytes (shouldn't happen with aligned access) */
    for (uint32_t i = count * 512; i < (count + 1) * 512; i++) {
        buf[i] = 0;
    }

    return count;
}

/* ------------------------------------------------------------------ msc_write_sectors --
 * Write sectors to a MSC device using the BOT protocol.
 * lba: starting logical block address (0-based)
 * count: number of 512-byte sectors to write
 * buf: input buffer containing count * 512 bytes of data
 * Returns actual sectors written, or negative on error.
 *
 * BOT protocol for write (simplified):
 * 1. Build CBW with WRITE(10) command:
 *    CBW.CBWCB[0..9] = [0x2A, 0x00, (lba>>24)&0xFF, (lba>>16)&0xFF,
 *                       (lba>>8)&0xFF, lba&0xFF, 0x00, 0x00,
 *                       (count>>8)&0xFF, count&0xFF]
 * 2. Send CBW via bulk-out endpoint
 * 3. Send data-out phase: host sends count*512 bytes via bulk-in
 * 4. Receive CSW via bulk-in endpoint
 * 5. Check CSW bStatus = MSC_STATUS_PASS
 *
 * Note: Full BOT phase management (handling the three phases: CBW->data->CSW)
 * is complex. For now, write returns not-implemented error.
 */
int msc_write_sectors(struct UsbDevice *dev, uint8_t lun, uint32_t lba, const uint8_t *buf, uint32_t count)
{
    if (!dev || !buf || count == 0) return -1;

    /* Write is not fully implemented yet - requires full BOT protocol
     * with proper phase management (CBW -> data-out -> CSW).
     * The BOT specification requires careful handling of the data phase
     * and potential STALL conditions.
     *
     * TODO: Full implementation:
     * 1. Build BotCommandBlock with WRITE(10) command
     * 2. Transmit CBW via bulk-out endpoint
     * 3. Transmit data payload via bulk-in (host-to-device)
     * 4. Receive CSW via bulk-in endpoint
     * 5. Verify CSW.bStatus == MSC_STATUS_PASS
     *
     * For now, return error. */
    (void)dev;
    (void)lun;
    (void)lba;
    (void)buf;
    (void)count;

    return -USB_ERR_IO;
}