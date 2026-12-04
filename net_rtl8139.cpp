// =====================================================================
//  net_rtl8139.cpp - RTL8139 PCI Fast Ethernet driver for NexOS
// ---------------------------------------------------------------------
//  Stage-21B real-hardware NIC transport.  This file is #include'd at the
//  very end of net.cpp (which is itself compiled into both net.o and
//  net64.o), so it shares that translation unit's stdint/kmalloc/net_log
//  declarations and needs NO Makefile changes.
//
//  Scope: polling only, no IRQ, no link-status polling.  The NIC DMAs
//  packets into one 8 KiB RX ring and out of four TX buffers; all DMA
//  addresses are 32-bit physical, so every buffer is checked to live
//  below 4 GiB (the kernel's kmalloc currently returns identity-mapped
//  low memory -- see net_virtio.cpp:118-120).
//
//  Register map (offsets from PCI BAR0 I/O base):
//    0x00..0x05  MAC0..MAC5        (RO, six bytes)
//    0x10..0x1C  TSD0..TSD3        (TX status/command, 4 x u32)
//    0x20..0x2C  TSAD0..TSAD3      (TX start address, 4 x u32)
//    0x30        RBSTART           (RX ring physical base, u32)
//    0x37        CMD               (RE=0x04 TE=0x08 RST=0x10)
//    0x38        CAPR              (RX consumer hint, u16)
//    0x3C        IMR               (interrupt mask, u16)
//    0x3E        ISR               (interrupt status, W1C, u16)
//    0x44        RCR               (receive config, u32)
//    0x52        CONFIG1           (power management, u8)
//
//  References (concepts only; all code below written from scratch):
//    * OSDev Wiki "RTL8139" https://wiki.osdev.org/RTL8139
//      --- PCI ID 0x10EC:0x8139, soft-reset, RBSTART, RCR, CAPR sequence.
//    * Linux drivers/net/ethernet/realtek/8139too.c, rtl8139_rx()
//      --- CAPR kept 16 bytes behind the consumer, dword-aligned advance.
//  The upper stack already ignores trailing Ethernet CRC via IP total_len
//  (net.cpp:2674-2680), so RX length is handed over verbatim.
// =====================================================================

// ---- PCI identity -----------------------------------------------------
#define RTL_VENDOR_ID        0x10ECu
#define RTL_DEVICE_ID        0x8139u
#define RTL_IO_BASE_MASK     0xFFFCu     // I/O BAR: bits 0=space, 1 reserved

// ---- Register offsets / bit masks -------------------------------------
#define RTL_MAC0             0x00u
#define RTL_TSD0             0x10u
#define RTL_TSAD0            0x20u
#define RTL_RBSTART          0x30u
#define RTL_CMD              0x37u
#define RTL_CAPR             0x38u
#define RTL_IMR              0x3Cu
#define RTL_ISR              0x3Eu
#define RTL_RCR              0x44u
#define RTL_CONFIG1          0x52u

#define RTL_CMD_RE           0x04u
#define RTL_CMD_TE           0x08u
#define RTL_CMD_RST          0x10u
#define RTL_TSD_OWN          0x00002000u   // bit 13: 1 = NIC idle, 0 = start DMA
#define RTL_RCR_ACCEPT_ALL   0x0000000Fu   // AB|AM|APM|AAP; broad filter for bring-up

// ---- Buffer geometry --------------------------------------------------
#define RTL_RX_RING          8192u         // RCR default 8 KiB ring
#define RTL_RX_ALLOC         (RTL_RX_RING + 16u + 1514u + 8u)
#define RTL_TX_SLOTS         4u
#define RTL_TX_FRAME_MAX     1514u
#define RTL_TX_ALLOC         1522u         // 1514 + slack

// ---- Module state -----------------------------------------------------
static uint16_t g_rtl_io    = 0;            // BAR0 I/O base; 0 = not present
static uint8_t  g_rtl_mac[6] = {0,0,0,0,0,0};
static bool     g_rtl_active = false;
static uint8_t* g_rtl_rxbuf  = 0;           // identity-mapped physical DMA buffer
static uint8_t* g_rtl_txpool[RTL_TX_SLOTS] = {0,0,0,0};
static uint32_t g_rtl_rxpos  = 0;           // offset of next packet header in ring
static uint32_t g_rtl_txslot = 0;           // round-robin 0..3

// ---- Self-contained I/O helpers (rtl_* prefix avoids collisions with
//      net.cpp's ninb/noutb and net_virtio.cpp's io_inb/io_outb) --------
static inline uint8_t rtl_inb(uint16_t p){
    uint8_t v; __asm__ __volatile__("inb %1,%0":"=a"(v):"Nd"(p)); return v;
}
static inline uint16_t rtl_inw(uint16_t p){
    uint16_t v; __asm__ __volatile__("inw %1,%0":"=a"(v):"Nd"(p)); return v;
}
static inline uint32_t rtl_inl(uint16_t p){
    uint32_t v; __asm__ __volatile__("inl %1,%0":"=a"(v):"Nd"(p)); return v;
}
static inline void rtl_outb(uint16_t p, uint8_t v){
    __asm__ __volatile__("outb %0,%1"::"a"(v),"Nd"(p));
}
static inline void rtl_outw(uint16_t p, uint16_t v){
    __asm__ __volatile__("outw %0,%1"::"a"(v),"Nd"(p));
}
static inline void rtl_outl(uint16_t p, uint32_t v){
    __asm__ __volatile__("outl %0,%1"::"a"(v),"Nd"(p));
}

// ---- Self-contained PCI config space access (0xCF8 / 0xCFC) -----------
static uint32_t rtl_pci_r32(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off){
    uint32_t a = 0x80000000u | ((uint32_t)bus << 16) |
                 ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFCu);
    rtl_outl(0xCF8u, a);
    return rtl_inl(0xCFCu);
}
static void rtl_pci_w32(uint8_t bus, uint8_t slot, uint8_t fn, uint8_t off, uint32_t v){
    uint32_t a = 0x80000000u | ((uint32_t)bus << 16) |
                 ((uint32_t)slot << 11) | ((uint32_t)fn << 8) | (off & 0xFCu);
    rtl_outl(0xCF8u, a);
    rtl_outl(0xCFCu, v);
}

// ---- Logging helpers (same TU: net_serial/net_serial_dec are visible) -
static void rtl_log_hex16(uint16_t v){
    char b[5];
    const char* h = "0123456789ABCDEF";
    b[0] = h[(v >> 12) & 0xF]; b[1] = h[(v >> 8) & 0xF];
    b[2] = h[(v >> 4) & 0xF];  b[3] = h[v & 0xF]; b[4] = 0;
    net_serial(b);
}

// ---- DMA address guard ------------------------------------------------
// RTL8139 is a 32-bit bus master: RBSTART/TSADn are 32-bit physical
// addresses.  Reject buffers above 4 GiB instead of silently truncating.
static bool rtl_dma_ok(const void* p){
#if defined(__x86_64__)
    return ((uint64_t)(uintptr_t)p < 0x100000000ULL);
#else
    (void)p;                               // 32-bit pointers are already < 4 GiB
    return true;
#endif
}

// ---- Unaligned / wrap-safe small reads from the RX DMA ring -----------
static inline uint16_t rtl_rx_rd16(uint32_t off){
    const volatile uint8_t* b = (const volatile uint8_t*)g_rtl_rxbuf;
    return (uint16_t)(b[off & (RTL_RX_RING - 1u)]) |
           ((uint16_t)(b[(off + 1u) & (RTL_RX_RING - 1u)]) << 8);
}
static inline void rtl_rx_wr16(uint32_t off, uint16_t v){
    volatile uint8_t* b = (volatile uint8_t*)g_rtl_rxbuf;
    b[off & (RTL_RX_RING - 1u)] = (uint8_t)v;
    b[(off + 1u) & (RTL_RX_RING - 1u)] = (uint8_t)(v >> 8);
}

// =====================================================================
//  Probe / init.  Returns 1 on success, 0 if no supported NIC found.
// =====================================================================
extern "C" int rtl8139_probe(void){
    for (uint8_t slot = 0; slot < 32; slot++){
        uint32_t id = rtl_pci_r32(0, slot, 0, 0x00);
        if (id != ((RTL_DEVICE_ID << 16) | RTL_VENDOR_ID)) continue;

        // IO-space decode + bus-master DMA (same two bits virtio uses,
        // net_virtio.cpp:246-248).
        uint32_t cmd = rtl_pci_r32(0, slot, 0, 0x04);
        rtl_pci_w32(0, slot, 0, 0x04, cmd | 0x05u);

        uint32_t bar0 = rtl_pci_r32(0, slot, 0, 0x10);
        if (!(bar0 & 1u)) continue;                       // need an I/O BAR
        uint16_t io = (uint16_t)(bar0 & RTL_IO_BASE_MASK);
        if (io == 0 || io == 0xFFFFu) continue;

        net_serial("[RTL] found 0x10EC:0x8139 io=0x");
        rtl_log_hex16(io);
        net_serial("\n");

        // CONFIG1: power on / LWAKE active-high (OSDev recommended first).
        rtl_outb((uint16_t)(io + RTL_CONFIG1), 0x00u);

        // Software reset, bounded poll (QEMU can briefly report RST high).
        rtl_outb((uint16_t)(io + RTL_CMD), RTL_CMD_RST);
        for (int i = 0; i < 100000 && (rtl_inb((uint16_t)(io + RTL_CMD)) & RTL_CMD_RST); i++){ }

        // MAC is exposed directly in I/O registers 0x00..0x05.
        for (int i = 0; i < 6; i++) g_rtl_mac[i] = rtl_inb((uint16_t)(io + RTL_MAC0 + i));
        bool mac_zero = true;
        for (int i = 0; i < 6; i++) if (g_rtl_mac[i]) mac_zero = false;
        if (mac_zero){
            // Same fallback the NE2000 path uses (net.cpp:277-283).
            g_rtl_mac[0]=0x52; g_rtl_mac[1]=0x54; g_rtl_mac[2]=0x00;
            g_rtl_mac[3]=0x12; g_rtl_mac[4]=0x34; g_rtl_mac[5]=0x56;
        }

        // RX ring: zero-filled so a zero-length header means "no packet".
        g_rtl_rxbuf = (uint8_t*)kmalloc(RTL_RX_ALLOC);
        if (!g_rtl_rxbuf || !rtl_dma_ok(g_rtl_rxbuf)){
            net_serial("[RTL] RX buffer alloc/DMA guard failed\n");
            g_rtl_rxbuf = 0;
            continue;
        }
        for (uint32_t i = 0; i < RTL_RX_RING; i++) g_rtl_rxbuf[i] = 0;

        // Four static TX buffers, one per hardware descriptor pair.
        bool tx_alloc_failed = false;
        for (uint32_t i = 0; i < RTL_TX_SLOTS; i++){
            g_rtl_txpool[i] = (uint8_t*)kmalloc(RTL_TX_ALLOC);
            if (!g_rtl_txpool[i] || !rtl_dma_ok(g_rtl_txpool[i])){
                tx_alloc_failed = true;
                break;
            }
        }
        if (tx_alloc_failed){
            net_serial("[RTL] TX buffer alloc/DMA guard failed\n");
            for (uint32_t j = 0; j < RTL_TX_SLOTS; j++){
                if (g_rtl_txpool[j]){ kfree(g_rtl_txpool[j]); g_rtl_txpool[j] = 0; }
            }
            kfree(g_rtl_rxbuf); g_rtl_rxbuf = 0;
            continue;                                      // try next PCI slot
        }

        g_rtl_io = io;
        rtl_outl((uint16_t)(io + RTL_RBSTART), (uint32_t)(uintptr_t)g_rtl_rxbuf);
        rtl_outw((uint16_t)(io + RTL_ISR), 0xFFFFu);       // W1C: clear pending
        rtl_outw((uint16_t)(io + RTL_IMR), 0x0000u);       // polling: no IRQ
        rtl_outl((uint16_t)(io + RTL_RCR), RTL_RCR_ACCEPT_ALL);
        rtl_outb((uint16_t)(io + RTL_CMD), RTL_CMD_RE | RTL_CMD_TE);
        g_rtl_rxpos = 0;
        g_rtl_txslot = 0;
        g_rtl_active = true;
        net_log("[RTL] RTL8139 initialized\n");
        return 1;
    }
    return 0;
}

// =====================================================================
//  Transmit: four-slot round robin matching the NIC's own TSDn/TSADn
//  pairs.  Never frees the DMA buffer -- it is reused after OWN returns 1.
// =====================================================================
extern "C" void rtl8139_send(const uint8_t* data, int len){
    if (!g_rtl_active || !data || len <= 0) return;
    if (len > (int)RTL_TX_FRAME_MAX) len = (int)RTL_TX_FRAME_MAX;
    if (len < 60) len = 60;                                // Ethernet minimum

    uint32_t slot = g_rtl_txslot++ & (RTL_TX_SLOTS - 1u);
    uint16_t tsd_port = (uint16_t)(g_rtl_io + RTL_TSD0 + slot * 4u);

    // Wait for the NIC to release this descriptor (bounded, never infinite).
    for (int i = 0; i < 100000; i++){
        if (rtl_inl(tsd_port) & RTL_TSD_OWN) break;
    }
    if (!(rtl_inl(tsd_port) & RTL_TSD_OWN)) return;         // stuck: drop frame

    uint8_t* dst = g_rtl_txpool[slot];
    for (int i = 0; i < len; i++) dst[i] = data[i];

    rtl_outl((uint16_t)(g_rtl_io + RTL_TSAD0 + slot * 4u), (uint32_t)(uintptr_t)dst);
    rtl_outl(tsd_port, (uint32_t)len);                     // OWN=0 -> DMA start
}

// =====================================================================
//  Receive: one frame per call, exactly like nic_receive().  A zero
//  header length at g_rtl_rxpos means the NIC has not written a packet
//  there yet.  CAPR is advanced 16 bytes behind our consumer pointer.
// =====================================================================
extern "C" int rtl8139_recv(uint8_t* buf, int maxlen){
    if (!g_rtl_active || !buf || maxlen <= 0) return 0;

    for (int guard = 0; guard < 16; guard++){
        uint32_t p = g_rtl_rxpos;
        uint16_t status = rtl_rx_rd16(p);
        uint16_t hwlen  = rtl_rx_rd16(p + 2u);
        if (hwlen == 0) return 0;                          // no frame available

        // RTL8139 length includes the trailing 4-byte FCS; the upper stack
        // trusts IP total_len (net.cpp:2674-2680), so pass it verbatim.
        uint32_t next = (p + 4u + hwlen + 3u) & ~3u;
        if (next >= RTL_RX_RING) next -= RTL_RX_RING;

        if ((status & 0x0001u) && hwlen >= 14u && hwlen <= (1514u + 4u)){
            int n = (int)hwlen;
            if (n > maxlen) n = maxlen;
            const volatile uint8_t* src = (const volatile uint8_t*)g_rtl_rxbuf;
            for (int i = 0; i < n; i++)
                buf[i] = src[(p + 4u + (uint32_t)i) & (RTL_RX_RING - 1u)];
            // Zero BOTH header words: when the ring later wraps back to p,
            // hwlen must read 0 or this frame would be delivered twice.
            rtl_rx_wr16(p, 0);
            rtl_rx_wr16(p + 2u, 0);
            g_rtl_rxpos = next;
            uint16_t capr = (uint16_t)((next + RTL_RX_RING - 16u) & (RTL_RX_RING - 1u));
            rtl_outw((uint16_t)(g_rtl_io + RTL_CAPR), capr);
            return n;
        }

        // Bad frame: skip it and keep looking within this poll.  Clear its
        // length too, so a later ring wrap cannot resurrect it.
        rtl_rx_wr16(p + 2u, 0);
        g_rtl_rxpos = next;
        rtl_outw((uint16_t)(g_rtl_io + RTL_CAPR),
                 (uint16_t)((next + RTL_RX_RING - 16u) & (RTL_RX_RING - 1u)));
    }
    return 0;
}

// ---- MAC accessor used by net_init() ----------------------------------
extern "C" const uint8_t* rtl8139_mac(void){ return g_rtl_mac; }
