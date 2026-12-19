#ifndef WIFI64_H
#define WIFI64_H

// wifi64.h - Wi-Fi scan/parse framework for the 64-bit NexOS kernel.
//
// Scope (deliberately bounded): PCI/PCIe radio discovery, robust IEEE 802.11
// management frame parsing (beacon / probe response), and a bounded AP table.
// The parser accepts optional radiotap capture headers and validates tagged
// IEs before use. Real association (firmware, Tx/Rx rings, auth/assoc, WPA2
// 4-way handshake, CCMP, netif/DHCP) is NOT implemented here. See
// docs/WIFI_ROADMAP.md for the honest gap analysis.
//
// Freestanding: only <stdint.h>. No STL, no libc stdio, no new/delete.
// Everything this module needs (serial, port I/O, PCI config access) is
// implemented privately in wifi64.cpp -- no link dependency on kernel64.cpp
// static helpers.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI64_MAX_SSID_LEN 32
#define WIFI64_MAX_APS      16

// Security bits derived from capability + RSN/WPA information elements.
#define WIFI_SEC_UNKNOWN    0u
#define WIFI_SEC_OPEN       (1u << 0)
#define WIFI_SEC_PROTECTED  (1u << 1)  // privacy bit, no recognized RSN/WPA IE
#define WIFI_SEC_WPA        (1u << 2)
#define WIFI_SEC_WPA2       (1u << 3)
#define WIFI_SEC_WPA3       (1u << 4)
#define WIFI_SEC_ENTERPRISE (1u << 5)

// One discovered access point. RSSI is RF metadata (radiotap), NOT a field
// inside an 802.11 frame; when no radiotap signal is present rssi_valid = 0.
typedef struct {
    char    ssid[WIFI64_MAX_SSID_LEN + 1];  // NUL-terminated, printable ASCII
    uint8_t bssid[6];                       // MAC address, network byte order
    uint8_t channel;                        // DS IE (id 3) or HT primary channel
    int8_t  rssi;                           // dBm, negative; valid iff rssi_valid
    uint8_t rssi_valid;
    uint16_t capability;                    // 802.11 capability info field
    uint8_t security;                       // OR of WIFI_SEC_* bits
} wifi_ap_info_t;

// IEEE 802.11 management MAC header (24 bytes, no QoS/order).
typedef struct {
    uint8_t frame_control[2];
    uint8_t duration[2];
    uint8_t addr1[6];   // DA; broadcast in beacons / probe responses
    uint8_t addr2[6];   // SA; the transmitting AP's address
    uint8_t addr3[6];   // BSSID in infrastructure BSS
    uint8_t sequence[2];
} __attribute__((packed)) wifi_mac_header_t;

// Beacon / probe-response fixed parameters that follow the MAC header (12 B).
typedef struct {
    uint8_t timestamp[8];
    uint8_t beacon_interval[2];
    uint8_t capability[2];
} __attribute__((packed)) wifi_fixed_params_t;

// Parse a captured frame into an AP record. The frame may start with an
// optional radiotap header (RSSI from DBM_ANTSIGNAL, bit 5). Tagged IEs are
// length-checked; malformed or truncated frames are rejected without reading
// past the buffer. SSID bytes outside printable ASCII are printed as '.'.
// Returns 1 on success, 0 on failure. Output is zeroed on failure.
int wifi64_parse_beacon(const uint8_t* frame, uint32_t len, wifi_ap_info_t* out);

// Probe PCI buses for class 0x0280 wireless controllers. Returns the number
// of controllers stored in the private NIC table (BARs and IRQ are recorded).
int wifi64_init(void);

// Request a scan. Real probe-request TX / channel hopping is NOT implemented:
// wifi64_scan() parses built-in DEMO frames into the bounded AP table and
// prints them on COM1. Returned APs are parser test vectors, not a survey.
int wifi64_scan(void);

// Feed built-in multi-frame samples through the parser, exercise the AP table
// (sorting, BSSID dedupe, malformed-frame rejection) and print PASS/FAIL.
void wifi64_selftest(void);

// Access the cached AP table. *count receives the number of valid entries.
const wifi_ap_info_t* wifi64_get_aps(uint32_t* count);

#ifdef __cplusplus
}
#endif

#endif // WIFI64_H
