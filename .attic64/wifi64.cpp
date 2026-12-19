//  wifi64.cpp  -  Wi-Fi scan/parse framework for the 64-bit NexOS kernel.
//
//  WHAT IS REAL HERE
//  -----------------
//  * self-contained COM1 serial output and PCI config-space access (port IO),
//  * PCI scan for class 0x0280 wireless controllers, with a vendor/device name
//    table, BAR and IRQ reporting,
//  * robust IEEE 802.11 beacon / probe-response parsing: radiotap presence
//    words and field alignment, length-checked tagged IEs, SSID sanitizing,
//    DS/HT channel, RSN/WPA security flags,
//  * a bounded, RSSI-sorted, BSSID-deduplicated AP table and scan/selftest.
//
//  WHAT IS NOT HERE (on purpose -- see docs/WIFI_ROADMAP.md)
//  -------------------------------------------------------
//  This module never transmits a probe request, never changes channel, never
//  loads firmware, never authenticates or encrypts. wifi64_scan() parses
//  built-in sample frames and labels them DEMO on the serial line. Treat any
//  AP it reports as a parser test vector, not as a real nearby network.
//
//  No dependency on kernel64.cpp: serial/PCI helpers below are private.

#include <stdint.h>
#include "wifi64.h"

// ---- Private port I/O (AT&T inline asm) ----------------------------------
static inline void wifi_outb(uint16_t port, uint8_t val){
    __asm__ __volatile__("outb %0,%1" :: "a"(val), "Nd"(port));
}
static inline uint8_t wifi_inb(uint16_t port){
    uint8_t val;
    __asm__ __volatile__("inb %1,%0" : "=a"(val) : "Nd"(port));
    return val;
}
static inline void wifi_outl(uint16_t port, uint32_t val){
    __asm__ __volatile__("outl %0,%1" :: "a"(val), "Nd"(port));
}
static inline uint32_t wifi_inl(uint16_t port){
    uint32_t val;
    __asm__ __volatile__("inl %1,%0" : "=a"(val) : "Nd"(port));
    return val;
}

// ---- Private serial output (COM1 @ 0x3F8, no re-init of the line speed) ---
#define WIFI_COM1 0x3F8u
static int wifi_serial_ok = -1;   // -1 = not probed yet

static void wifi_serial_probe(void){
    // LSR (0x3F8+5) reads 0xFF on a missing UART. The kernel has already
    // configured the baud rate at boot; do not touch the divisor registers.
    uint8_t lsr = wifi_inb(WIFI_COM1 + 5);
    wifi_serial_ok = (lsr == 0xFF) ? 0 : 1;
    if (wifi_serial_ok){
        wifi_outb(WIFI_COM1 + 1, 0x00);  // disable UART interrupts
        wifi_outb(WIFI_COM1 + 3, 0x03);  // 8N1, DLAB clear (line control only)
    }
}

static void wifi_putc(char c){
    if (wifi_serial_ok < 0) wifi_serial_probe();
    if (!wifi_serial_ok) return;
    for (int i = 0; i < 100000; i++){
        if (wifi_inb(WIFI_COM1 + 5) & 0x20) break;  // THRE
    }
    wifi_outb(WIFI_COM1, (uint8_t)c);
}

static void wifi_puts(const char* s){
    if (!s) return;
    while (*s) wifi_putc(*s++);
}

static void wifi_puthex8(uint8_t v){
    const char h[] = "0123456789ABCDEF";
    wifi_putc(h[(v >> 4) & 0xF]);
    wifi_putc(h[v & 0xF]);
}

static void wifi_puthex16(uint16_t v){
    wifi_puthex8((uint8_t)(v >> 8));
    wifi_puthex8((uint8_t)v);
}

static void wifi_puthex32(uint32_t v){
    wifi_puthex16((uint16_t)(v >> 16));
    wifi_puthex16((uint16_t)v);
}

static void wifi_putdec(uint32_t v){
    char buf[12]; int n = 0;
    if (v == 0) buf[n++] = '0';
    while (v && n < 11){ buf[n++] = (char)('0' + v % 10); v /= 10; }
    while (n) wifi_putc(buf[--n]);
}

static void wifi_puti8(int8_t v){
    if (v < 0){ wifi_putc('-'); wifi_putdec((uint32_t)(-(int)v)); }
    else wifi_putdec((uint32_t)v);
}

// ---- Tiny memory helpers (freestanding) ----------------------------------
static void wifi_memzero(void* dst, uint32_t n){
    uint8_t* d = (uint8_t*)dst;
    while (n--) *d++ = 0;
}
static void wifi_memcpy(void* dst, const void* src, uint32_t n){
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    while (n--) *d++ = *s++;
}
static int wifi_streq(const char* a, const char* b){
    while (*a && *b){ if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}
static int wifi_bssid_eq(const uint8_t* a, const uint8_t* b){
    for (int i = 0; i < 6; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static uint16_t wifi_le16(const uint8_t* p){
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t wifi_le32(const uint8_t* p){
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---- PCI config space (self-contained, buses 0..7) -----------------------
static uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
                    ((uint32_t)fn << 8) | (uint32_t)(reg & 0xFC);
    wifi_outl(0xCF8, addr);
    return wifi_inl(0xCFC);
}

// ---- Wireless controller ID -> human name --------------------------------
typedef struct {
    uint16_t vendor;
    uint16_t device;
    const char* name;
} wifi_id_entry_t;

// Representative IDs only; extend freely as new hardware is validated.
static const wifi_id_entry_t wifi_ids[] = {
    {0x8086, 0x4222, "Intel PRO/Wireless 3945ABG"},
    {0x8086, 0x4239, "Intel WiFi Link 4965AGN"},
    {0x8086, 0x08B1, "Intel Wireless-N 7260"},
    {0x8086, 0x08B2, "Intel Wireless-N 7260 (Half)"},
    {0x8086, 0x08B3, "Intel Wireless-N 7260 (Driver)"},
    {0x8086, 0x08B6, "Intel Wireless-N 3160"},
    {0x8086, 0x08B7, "Intel Wireless-N 3160 (Half)"},
    {0x8086, 0x095A, "Intel Wireless-N 7265"},
    {0x8086, 0x2723, "Intel Wireless-AC 9560 / AX200"},
    {0x8086, 0x2725, "Intel Wireless-AX210"},
    {0x8086, 0x2726, "Intel Wireless-AX201"},
    {0x10EC, 0x8178, "Realtek RTL8192CE"},
    {0x10EC, 0x8179, "Realtek RTL8188EE"},
    {0x10EC, 0xB723, "Realtek RTL8723BE"},
    {0x10EC, 0x8812, "Realtek RTL8821AE"},
    {0x14E4, 0x4727, "Broadcom BCM4313"},
    {0x168C, 0x002B, "Atheros AR9285"},
    {0x168C, 0x002E, "Atheros AR9287"},
    {0x168C, 0x0032, "Atheros AR9485"},
    {0x168C, 0x0036, "Qualcomm Atheros QCA9565"},
    {0x168C, 0x003E, "Qualcomm Atheros QCA6174"}
};

static const char* wifi_lookup_name(uint16_t vendor, uint16_t device){
    for (uint32_t i = 0; i < sizeof(wifi_ids)/sizeof(wifi_ids[0]); i++){
        if (wifi_ids[i].vendor == vendor && wifi_ids[i].device == device)
            return wifi_ids[i].name;
    }
    return "unknown / not in ID table";
}

typedef struct {
    uint16_t vendor, device;
    uint16_t sub_vendor, sub_device;
    uint8_t bus, dev, fn;
    uint32_t bar[6];
    uint8_t irq_line, irq_pin;
} wifi_nic_t;

#define WIFI64_MAX_NICS 8
#define WIFI64_MAX_BUS  8
static wifi_nic_t wifi_nics[WIFI64_MAX_NICS];
static uint32_t   wifi_nic_count = 0;

static void wifi_print_nic(const wifi_nic_t* n){
    wifi_puts("[WIFI64] NIC ");
    wifi_puthex8(n->bus); wifi_putc(':');
    wifi_puthex8(n->dev); wifi_putc(':');
    wifi_puthex8(n->fn);
    wifi_puts("  "); wifi_puthex16(n->vendor); wifi_putc(':');
    wifi_puthex16(n->device);
    wifi_puts("  sub "); wifi_puthex16(n->sub_vendor);
    wifi_putc(':'); wifi_puthex16(n->sub_device);
    wifi_puts("  -> "); wifi_puts(wifi_lookup_name(n->vendor, n->device));
    wifi_putc('\n');

    wifi_puts("[WIFI64]   IRQ line="); wifi_puthex8(n->irq_line);
    wifi_puts(" pin="); wifi_puthex8(n->irq_pin);
    for (int b = 0; b < 6; b++){
        uint32_t bar = n->bar[b];
        if (!bar) continue;
        wifi_puts("  BAR"); wifi_putdec((uint32_t)b); wifi_puts("=0x");
        wifi_puthex32(bar);
        if (bar & 1u) wifi_puts("[IO]");
        else if (bar & 4u) wifi_puts("[64]");
        else wifi_puts("[MEM]");
    }
    wifi_putc('\n');
}

int wifi64_init(void){
    wifi_nic_count = 0;
    wifi_puts("[WIFI64] probing PCI buses 0..7 for class 0x0280 ...\n");

    for (uint32_t bus = 0; bus < WIFI64_MAX_BUS; bus++){
        for (uint32_t dev = 0; dev < 32; dev++){
            for (uint32_t fn = 0; fn < 8; fn++){
                uint32_t idreg = pci_read32((uint8_t)bus, (uint8_t)dev,
                                            (uint8_t)fn, 0x00);
                uint16_t vendor = (uint16_t)(idreg & 0xFFFFu);
                uint16_t device = (uint16_t)((idreg >> 16) & 0xFFFFu);
                if (vendor == 0xFFFFu){
                    if (fn == 0) break;      // no device at this slot
                    continue;                // maybe a later function exists
                }
                uint32_t ccreg = pci_read32((uint8_t)bus, (uint8_t)dev,
                                            (uint8_t)fn, 0x08);
                if (((ccreg >> 16) & 0xFFFFu) != 0x0280u) continue;

                uint32_t hdr = pci_read32((uint8_t)bus, (uint8_t)dev,
                                          (uint8_t)fn, 0x0C);
                if ((hdr & 0x7Fu) != 0x00u) continue;  // type 0 endpoints only

                wifi_nic_t nic;
                wifi_memzero(&nic, sizeof(nic));
                nic.vendor = vendor;
                nic.device = device;
                nic.bus = (uint8_t)bus;
                nic.dev = (uint8_t)dev;
                nic.fn = (uint8_t)fn;

                uint32_t ss = pci_read32((uint8_t)bus, (uint8_t)dev,
                                         (uint8_t)fn, 0x2C);
                nic.sub_vendor = (uint16_t)(ss & 0xFFFFu);
                nic.sub_device = (uint16_t)((ss >> 16) & 0xFFFFu);
                for (int b = 0; b < 6; b++){
                    nic.bar[b] = pci_read32((uint8_t)bus, (uint8_t)dev,
                                            (uint8_t)fn, (uint8_t)(0x10 + 4 * b));
                }
                uint32_t icfg = pci_read32((uint8_t)bus, (uint8_t)dev,
                                           (uint8_t)fn, 0x3C);
                nic.irq_line = (uint8_t)(icfg & 0xFFu);
                nic.irq_pin  = (uint8_t)((icfg >> 8) & 0xFFu);

                if (wifi_nic_count >= WIFI64_MAX_NICS){
                    wifi_puts("[WIFI64] NIC table full (limit ");
                    wifi_putdec(WIFI64_MAX_NICS);
                    wifi_puts(")\n");
                    continue;
                }
                wifi_memcpy(&wifi_nics[wifi_nic_count], &nic, sizeof(nic));
                wifi_nic_count++;
                wifi_print_nic(&nic);
            }
        }
    }

    wifi_puts("[WIFI64] radios found: "); wifi_putdec(wifi_nic_count); wifi_putc('\n');
    if (!wifi_nic_count)
        wifi_puts("[WIFI64] no 0x0280 controller (expected in VM)\n");
    return (int)wifi_nic_count;
}

// ---- Radiotap capture header ---------------------------------------------
// Radiotap fields appear in present-bit order and use absolute alignment from
// the start of the header. This parser handles multiple present words,
// extended presence and vendor namespace, then walks bits 0..5 to locate
// DBM_ANTSIGNAL (bit 5). Flags bit 0 means a 4-byte FCS follows the 802.11
// frame body and must not be mistaken for a tagged IE.
typedef struct {
    uint32_t header_len;
    int8_t   signal;
    uint8_t  signal_valid;
    uint8_t  fcs_appended;
} wifi_radiotap_t;

// Return -1 = malformed radiotap, 0 = no radiotap prefix, 1 = valid prefix.
static int wifi_radiotap_parse(const uint8_t* f, uint32_t len,
                               wifi_radiotap_t* out){
    if (!f || !out || len < 8 || f[0] != 0 || f[1] != 0) return 0;
    uint32_t rtlen = wifi_le16(f + 2);
    if (rtlen < 8 || rtlen > len) return -1;

    wifi_memzero(out, sizeof(*out));
    out->header_len = rtlen;
    uint32_t present0 = wifi_le32(f + 4);
    uint32_t off = 8;                 // first field after the present words
    uint32_t last = present0;

    while (last & 0x80000000u){       // another 32-bit present word
        if (off + 4 > rtlen) return -1;
        last = wifi_le32(f + off);
        off += 4;
    }
    if (present0 & (1u << 29)){       // extended presence bitmaps
        uint32_t ext_words = 0;
        for (;;){
            if (off + 4 > rtlen) return -1;
            uint32_t ext = wifi_le32(f + off);
            off += 4;
            ext_words++;
            if (!(ext & 0x80000000u)) break;
            if (ext_words >= 8) return -1;
        }
    }
    if (present0 & (1u << 30)){       // vendor namespace: id, skip, data
        if (off + 4 > rtlen) return -1;
        uint32_t skip = wifi_le16(f + off + 2);
        off += 4;
        if (skip > rtlen - off) return -1;
        off += skip;
    }

    uint8_t flags = 0;
    for (uint32_t bit = 0; bit <= 5; bit++){
        if (!(present0 & (1u << bit))) continue;
        uint32_t size = 1, align = 1;
        switch (bit){
            case 0: size = 8; align = 8; break;  // TSFT
            case 3: size = 4; align = 2; break;  // Channel
            case 4: size = 2; align = 2; break;  // FHSS
            default: break;                      // Flags/Rate/DBM signal
        }
        uint32_t aligned = (off + align - 1) & ~(align - 1);
        if (aligned < off || aligned > rtlen || size > rtlen - aligned)
            return -1;
        off = aligned;
        if (bit == 1) flags = f[off];
        if (bit == 5){
            out->signal = (int8_t)f[off];
            out->signal_valid = 1;
        }
        off += size;
    }
    out->fcs_appended = (uint8_t)((flags & 0x01u) ? 1 : 0);
    return 1;
}

// ---- RSN/WPA information element parsing ---------------------------------
static int wifi_is_msft_oui(const uint8_t* s){
    return s[0] == 0x00 && s[1] == 0x50 && s[2] == 0xF2;
}

// AKM suite type -> security flags. modern_flag is WPA2 for RSN IE, WPA for
// the legacy WPA vendor IE. Unknown suites are ignored by the caller.
static uint8_t wifi_akm_flags(const uint8_t* suite, uint8_t modern_flag){
    if (!wifi_is_msft_oui(suite)) return 0;
    switch (suite[3]){
        case 1: case 3: case 5:
            return (uint8_t)(modern_flag | WIFI_SEC_ENTERPRISE);
        case 2: case 4: case 6:
            return modern_flag;
        case 8: case 9: case 11:       // SAE / FT-SAE / OWE (RSN only)
            return (uint8_t)(modern_flag == WIFI_SEC_WPA2 ? WIFI_SEC_WPA3 : 0);
        default:
            return 0;
    }
}

// RSN IE (id 48): version, group cipher, pairwise suites, AKM suites, caps.
static int wifi_parse_rsn_ie(const uint8_t* d, uint32_t len, uint8_t* sec){
    if (len < 2 || wifi_le16(d) != 1) return 0;
    uint32_t off = 2;
    if (len - off < 4) return 0;      // group cipher suite
    off += 4;
    if (len - off < 2) return 0;
    uint16_t pcount = wifi_le16(d + off); off += 2;
    if (pcount > (len - off) / 4) return 0;
    off += (uint32_t)pcount * 4;
    if (len - off < 2) return 0;
    uint16_t acount = wifi_le16(d + off); off += 2;
    if (acount == 0 || acount > (len - off) / 4) return 0;

    uint8_t flags = 0;
    for (uint16_t i = 0; i < acount; i++)
        flags |= wifi_akm_flags(d + off + (uint32_t)i * 4, WIFI_SEC_WPA2);
    off += (uint32_t)acount * 4;
    if (len - off < 2) return 0;      // RSN capabilities
    if (!flags) flags = WIFI_SEC_WPA2;
    *sec |= flags;
    return 1;
}

// WPA vendor IE (id 221): 00:50:F2 type 1, version, suites and AKMs.
// Non-WPA vendor IEs are valid and simply skipped.
static int wifi_parse_wpa_ie(const uint8_t* d, uint32_t len, uint8_t* sec){
    if (len < 4) return 0;
    if (!wifi_is_msft_oui(d) || d[3] != 0x01) return 1;
    if (len < 6 || wifi_le16(d + 4) != 1) return 0;
    uint32_t off = 6;
    if (len - off < 4) return 0;      // multicast suite
    off += 4;
    if (len - off < 2) return 0;
    uint16_t pcount = wifi_le16(d + off); off += 2;
    if (pcount > (len - off) / 4) return 0;
    off += (uint32_t)pcount * 4;
    if (len - off < 2) return 0;
    uint16_t acount = wifi_le16(d + off); off += 2;
    if (acount == 0 || acount > (len - off) / 4) return 0;

    uint8_t flags = 0;
    for (uint16_t i = 0; i < acount; i++)
        flags |= wifi_akm_flags(d + off + (uint32_t)i * 4, WIFI_SEC_WPA);
    if (!flags) flags = WIFI_SEC_WPA;
    *sec |= flags;
    return 1;
}

static const char* wifi_security_name(uint8_t sec){
    if (!sec) return "unknown";
    if (sec & WIFI_SEC_PROTECTED) return "protected?";
    if ((sec & WIFI_SEC_WPA) && (sec & WIFI_SEC_WPA2)){
        return (sec & WIFI_SEC_ENTERPRISE) ? "WPA/WPA2-ENT" : "WPA/WPA2-PSK";
    }
    if (sec & WIFI_SEC_WPA3)
        return (sec & WIFI_SEC_ENTERPRISE) ? "WPA3-ENT" : "WPA3-SAE";
    if (sec & WIFI_SEC_WPA2)
        return (sec & WIFI_SEC_ENTERPRISE) ? "WPA2-ENT" : "WPA2-PSK";
    if (sec & WIFI_SEC_WPA)
        return (sec & WIFI_SEC_ENTERPRISE) ? "WPA-ENT" : "WPA-PSK";
    if (sec & WIFI_SEC_OPEN) return "open";
    return "unknown";
}

static int wifi_valid_channel(uint8_t ch){
    return (ch >= 1 && ch <= 14) || (ch >= 36 && ch <= 196);
}

static void wifi_sanitize_ssid(char* dst, const uint8_t* src, uint32_t n){
    uint32_t limit = n > WIFI64_MAX_SSID_LEN ? WIFI64_MAX_SSID_LEN : n;
    for (uint32_t i = 0; i < limit; i++){
        uint8_t c = src[i];
        dst[i] = (c >= 0x20 && c <= 0x7E) ? (char)c : '.';
    }
    dst[limit] = 0;
}

int wifi64_parse_beacon(const uint8_t* frame, uint32_t len, wifi_ap_info_t* out){
    if (!frame || !out) return 0;
    wifi_memzero(out, sizeof(*out));

    wifi_radiotap_t rt;
    wifi_memzero(&rt, sizeof(rt));
    int rt_status = wifi_radiotap_parse(frame, len, &rt);
    if (rt_status < 0) return 0;

    const uint8_t* p = frame;
    uint32_t rem = len;
    if (rt_status > 0){
        if (rt.header_len > rem) return 0;
        p += rt.header_len;
        rem -= rt.header_len;
        if (rt.signal_valid){ out->rssi = rt.signal; out->rssi_valid = 1; }
    }
    if (rt.fcs_appended){
        if (rem < 4) return 0;         // radiotap says FCS follows the frame
        rem -= 4;
    }

    // 24-byte management MAC header + 12-byte fixed parameters.
    if (rem < sizeof(wifi_mac_header_t) + sizeof(wifi_fixed_params_t)) return 0;
    uint16_t fc = wifi_le16(p);
    uint32_t type = (fc >> 2) & 0x3;      // 0 = management
    uint32_t subtype = (fc >> 4) & 0xF;   // 8 = beacon, 5 = probe response
    if (type != 0 || (subtype != 8 && subtype != 5)) return 0;

    wifi_memcpy(out->bssid, p + 16, 6);
    out->capability = wifi_le16(p + 24 + 10);
    p += sizeof(wifi_mac_header_t) + sizeof(wifi_fixed_params_t);
    rem -= sizeof(wifi_mac_header_t) + sizeof(wifi_fixed_params_t);

    uint8_t sec = 0;
    uint32_t ssid_len = 0;
    while (rem > 0){
        if (rem < 2) return 0;         // truncated IE header
        uint8_t id = p[0];
        uint8_t ilen = p[1];
        p += 2; rem -= 2;
        if ((uint32_t)ilen > rem) return 0;  // truncated IE value
        const uint8_t* ie = p;

        if (id == 0){                  // SSID: prefer first non-empty IE
            if (ilen > 0 && ssid_len == 0){
                wifi_sanitize_ssid(out->ssid, ie, ilen);
                ssid_len = ilen > WIFI64_MAX_SSID_LEN ?
                           WIFI64_MAX_SSID_LEN : ilen;
            }
        } else if (id == 3){           // DS parameter set -> channel
            if (ilen >= 1 && wifi_valid_channel(ie[0])) out->channel = ie[0];
        } else if (id == 61 && out->channel == 0){  // HT primary channel
            if (ilen >= 1 && wifi_valid_channel(ie[0])) out->channel = ie[0];
        } else if (id == 48){          // RSN / WPA2 / WPA3
            if (!wifi_parse_rsn_ie(ie, ilen, &sec)) return 0;
        } else if (id == 221){         // vendor-specific: WPA IE or other
            if (!wifi_parse_wpa_ie(ie, ilen, &sec)) return 0;
        }

        p += ilen;
        rem -= ilen;
    }

    if (sec & (WIFI_SEC_WPA | WIFI_SEC_WPA2 | WIFI_SEC_WPA3 |
               WIFI_SEC_ENTERPRISE)){
        out->security = sec;
    } else if (out->capability & 0x0010u){
        out->security = WIFI_SEC_PROTECTED;
    } else {
        out->security = WIFI_SEC_OPEN;
    }
    return 1;
}

// ---- AP table: bounded, RSSI-sorted, deduplicated by BSSID ----------------
static wifi_ap_info_t wifi_aps[WIFI64_MAX_APS];
static uint32_t       wifi_ap_count = 0;

static int wifi_rssi_rank(const wifi_ap_info_t* ap){
    return ap->rssi_valid ? (int)ap->rssi : -128;
}

static void wifi_add_ap(const wifi_ap_info_t* ap){
    for (uint32_t i = 0; i < wifi_ap_count; i++){
        if (!wifi_bssid_eq(wifi_aps[i].bssid, ap->bssid)) continue;
        if (wifi_rssi_rank(ap) > wifi_rssi_rank(&wifi_aps[i]))
            wifi_aps[i] = *ap;
        return;                         // dedupe: one record per BSSID
    }
    if (wifi_ap_count >= WIFI64_MAX_APS) return;

    uint32_t at = wifi_ap_count;
    while (at > 0 && wifi_rssi_rank(ap) > wifi_rssi_rank(&wifi_aps[at - 1])){
        wifi_aps[at] = wifi_aps[at - 1];
        at--;
    }
    wifi_aps[at] = *ap;
    wifi_ap_count++;
}

// Test vectors, not captured frames from the air. They exercise radiotap
// alignment, DS/HT channels, RSN + WPA IEs and a non-ASCII SSID.
static const uint8_t wifi64_demo_beacon[] = {
    // radiotap: len=9, present=DBM_ANTSIGNAL(bit5), signal=-55 dBm
    0x00,0x00,0x09,0x00,0x20,0x00,0x00,0x00,0xC9,
    // 802.11 beacon: BSSID AA:BB:CC:DD:EE:FF
    0x80,0x00,0x00,0x00,
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
    0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,
    0xAA,0xBB,0xCC,0xDD,0xEE,0xFF,0x00,0x00,
    // fixed params: interval=100, capability=0x0411
    0,0,0,0,0,0,0,0,0x64,0x00,0x11,0x04,
    // IE0 SSID "NexOS", IE1 rates, IE3 DS channel 6
    0x00,0x05,'N','e','x','O','S',
    0x01,0x04,0x82,0x84,0x8B,0x96,
    0x03,0x01,0x06,
    // IE48 RSN: version 1, CCMP pairwise, AKM 00:50:F2:2 (WPA2-PSK)
    0x30,0x14,0x01,0x00,0x00,0x50,0xF2,0x04,0x01,0x00,
    0x00,0x50,0xF2,0x04,0x01,0x00,0x00,0x50,0xF2,0x02,
    0x00,0x00
};

static const uint8_t wifi64_demo_beacon2[] = {
    // radiotap len=23: TSFT(bit0)+flags(bit1)+rate(bit2)+channel(bit3)+signal(bit5)
    0x00,0x00,0x17,0x00,0x2F,0x00,0x00,0x00,
    0x10,0x20,0x30,0x40,0x50,0x60,0x70,0x80,  // TSFT @8
    0x00,                                     // flags @16
    0x02,                                     // rate @17
    0x85,0x09,0x00,0x00,                      // channel 2437 MHz @18
    0xD6,                                     // signal -42 dBm @22
    // 802.11 beacon: BSSID 02:11:22:33:44:55, open network
    0x80,0x00,0x00,0x00,
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
    0x02,0x11,0x22,0x33,0x44,0x55,
    0x02,0x11,0x22,0x33,0x44,0x55,0x00,0x00,
    0,0,0,0,0,0,0,0,0x64,0x00,0x01,0x04,
    // SSID bytes: "Caf" + UTF-8 e-acute + 0x01 -> sanitized to "Caf..."
    0x00,0x06,0x43,0x61,0x66,0xC3,0xA9,0x01,
    0x01,0x04,0x82,0x84,0x8B,0x96,
    0x03,0x01,0x0B,                            // DS channel 11
    0xDD,0x03,0x00,0x11,0x22                   // non-WPA vendor IE (skipped)
};

static const uint8_t wifi64_demo_beacon3[] = {
    // radiotap len=10: flags(bit1) + signal(bit5), signal=-71 dBm
    0x00,0x00,0x0A,0x00,0x22,0x00,0x00,0x00,0x00,0xB9,
    // 802.11 probe response: BSSID 5C:CF:7F:12:34:56
    0x50,0x00,0x00,0x00,
    0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
    0x5C,0xCF,0x7F,0x12,0x34,0x56,
    0x5C,0xCF,0x7F,0x12,0x34,0x56,0x00,0x00,
    0,0,0,0,0,0,0,0,0x64,0x00,0x11,0x04,
    // SSID "GuestNet-5G", IE1 rates, IE3 DS channel 36
    0x00,0x0B,'G','u','e','s','t','N','e','t','-','5','G',
    0x01,0x04,0x82,0x84,0x8B,0x96,
    0x03,0x01,0x24,
    // IE221 WPA: OUI 00:50:F2 type 1, AKM PSK (WPA)
    0xDD,0x16,0x00,0x50,0xF2,0x01,0x01,0x00,0x00,0x50,0xF2,0x04,
    0x01,0x00,0x00,0x50,0xF2,0x04,0x01,0x00,0x00,0x50,0xF2,0x02,
    // IE48 RSN: same AKM -> mixed WPA/WPA2
    0x30,0x14,0x01,0x00,0x00,0x50,0xF2,0x04,0x01,0x00,
    0x00,0x50,0xF2,0x04,0x01,0x00,0x00,0x50,0xF2,0x02,
    0x00,0x00
};

static void wifi_print_ap(const wifi_ap_info_t* ap){
    wifi_puts("  '"); wifi_puts(ap->ssid); wifi_puts("'  BSSID ");
    for (int i = 0; i < 6; i++){
        wifi_puthex8(ap->bssid[i]);
        if (i != 5) wifi_putc(':');
    }
    wifi_puts("  ch="); wifi_putdec(ap->channel);
    wifi_puts("  RSSI=");
    if (ap->rssi_valid) wifi_puti8(ap->rssi);
    else wifi_puts("n/a");
    wifi_puts(" dBm  sec=");
    wifi_puts(wifi_security_name(ap->security));
    wifi_putc('\n');
}

const wifi_ap_info_t* wifi64_get_aps(uint32_t* count){
    if (count) *count = wifi_ap_count;
    return wifi_aps;
}

static void wifi_print_ap_table(void){
    uint32_t n = 0;
    const wifi_ap_info_t* aps = wifi64_get_aps(&n);
    wifi_puts("[WIFI64] AP table ("); wifi_putdec(n);
    wifi_puts(", RSSI desc):\n");
    for (uint32_t i = 0; i < n; i++){
        wifi_puts("["); wifi_putdec(i); wifi_puts("]");
        wifi_print_ap(&aps[i]);
    }
}

int wifi64_scan(void){
    wifi_puts("[WIFI64] scan: probe-request TX / channel hopping NOT implemented; "
              "parsing built-in DEMO frames only\n");
    wifi_ap_count = 0;
    wifi_ap_info_t ap;
    if (wifi64_parse_beacon(wifi64_demo_beacon,
                            (uint32_t)sizeof(wifi64_demo_beacon), &ap))
        wifi_add_ap(&ap);
    if (wifi64_parse_beacon(wifi64_demo_beacon2,
                            (uint32_t)sizeof(wifi64_demo_beacon2), &ap))
        wifi_add_ap(&ap);
    if (wifi64_parse_beacon(wifi64_demo_beacon3,
                            (uint32_t)sizeof(wifi64_demo_beacon3), &ap))
        wifi_add_ap(&ap);

    wifi_print_ap_table();
    wifi_puts("[WIFI64] scan: DEMO AP count = "); wifi_putdec(wifi_ap_count);
    wifi_puts(" (not a real survey)\n");
    return (int)wifi_ap_count;
}

static int wifi_expect_ap(const wifi_ap_info_t* ap, const char* ssid,
                          const uint8_t bssid[6], uint8_t channel,
                          int8_t rssi, uint8_t security){
    if (!wifi_streq(ap->ssid, ssid)) return 0;
    if (!wifi_bssid_eq(ap->bssid, bssid)) return 0;
    if (ap->channel != channel) return 0;
    if (!ap->rssi_valid || ap->rssi != rssi) return 0;
    if (ap->security != security) return 0;
    return 1;
}

void wifi64_selftest(void){
    wifi_puts("[WIFI64] selftest: parser + AP-table checks\n");
    wifi_puts("[WIFI64] NIC count = "); wifi_putdec(wifi_nic_count); wifi_putc('\n');
    if (!wifi_nic_count)
        wifi_puts("[WIFI64] no 0x0280 controller (expected in VM)\n");

    static const uint8_t bssid1[6] = {0xAA,0xBB,0xCC,0xDD,0xEE,0xFF};
    static const uint8_t bssid2[6] = {0x02,0x11,0x22,0x33,0x44,0x55};
    static const uint8_t bssid3[6] = {0x5C,0xCF,0x7F,0x12,0x34,0x56};
    int ok = 1;
    wifi_ap_info_t ap;

    if (!wifi64_parse_beacon(wifi64_demo_beacon,
                             (uint32_t)sizeof(wifi64_demo_beacon), &ap) ||
        !wifi_expect_ap(&ap, "NexOS", bssid1, 6, -55, WIFI_SEC_WPA2))
        ok = 0;
    if (!wifi64_parse_beacon(wifi64_demo_beacon2,
                             (uint32_t)sizeof(wifi64_demo_beacon2), &ap) ||
        !wifi_expect_ap(&ap, "Caf...", bssid2, 11, -42, WIFI_SEC_OPEN))
        ok = 0;
    if (!wifi64_parse_beacon(wifi64_demo_beacon3,
                             (uint32_t)sizeof(wifi64_demo_beacon3), &ap) ||
        !wifi_expect_ap(&ap, "GuestNet-5G", bssid3, 36, -71,
                        (uint8_t)(WIFI_SEC_WPA | WIFI_SEC_WPA2)))
        ok = 0;

    // Truncated radiotap and an IE that claims more bytes than remain.
    if (wifi64_parse_beacon(wifi64_demo_beacon, 9, &ap) != 0) ok = 0;
    uint8_t bad[sizeof(wifi64_demo_beacon)];
    wifi_memcpy(bad, wifi64_demo_beacon, (uint32_t)sizeof(bad));
    bad[46] = 200;                     // SSID IE length at offset 45+1
    if (wifi64_parse_beacon(bad, (uint32_t)sizeof(bad), &ap) != 0) ok = 0;

    // Multi-AP table: sorted by RSSI, one record per BSSID.
    wifi64_scan();
    uint8_t weak[sizeof(wifi64_demo_beacon)];
    wifi_memcpy(weak, wifi64_demo_beacon, (uint32_t)sizeof(weak));
    weak[8] = 0xB0;                    // same AP/BSSID, weaker RSSI -80
    if (wifi64_parse_beacon(weak, (uint32_t)sizeof(weak), &ap)) wifi_add_ap(&ap);

    uint32_t n = 0;
    const wifi_ap_info_t* aps = wifi64_get_aps(&n);
    if (n != 3) ok = 0;
    if (n >= 1 && !wifi_expect_ap(&aps[0], "Caf...", bssid2, 11, -42,
                                  WIFI_SEC_OPEN)) ok = 0;
    if (n >= 2 && !wifi_expect_ap(&aps[1], "NexOS", bssid1, 6, -55,
                                  WIFI_SEC_WPA2)) ok = 0;
    if (n >= 3 && !wifi_expect_ap(&aps[2], "GuestNet-5G", bssid3, 36, -71,
                                  (uint8_t)(WIFI_SEC_WPA | WIFI_SEC_WPA2)))
        ok = 0;

    wifi_print_ap_table();
    if (ok)
        wifi_puts("[WIFI64] selftest: PASS (3 APs, sanitized SSID, RSN/WPA, "
                  "dedupe, malformed rejected)\n");
    else
        wifi_puts("[WIFI64] selftest: FAIL\n");
}
