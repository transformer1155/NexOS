// =====================================================================
//  net_virtio.cpp - virtio-net PCI driver for NexOS
// ---------------------------------------------------------------------
//  Stage-1 transport upgrade from docs/PERFORMANCE.md: replace the 10 Mbps
//  NE2000 ISA polling NIC with a virtio-net PCI device (>=1 Gbps) when one
//  is present.  This file is PROBE-GATED: net.cpp only switches to it after
//  virtio_net_probe() finds a real virtio-net PCI device.  With the default
//  QEMU "-net nic,model=ne2k_isa" config no such device exists, so the
//  existing NE2000 path is used unchanged.  See PERFORMANCE.md for caveats.
//
//  Targets the QEMU legacy virtio-pci IO BAR layout (VIRTIO_PCI_*) and
//  accepts both device id 0x1000 (legacy) and 0x1041 (modern pci id, still
//  served through the legacy IO BAR).  Compiles into both 32-bit net.o and
//  64-bit net64.o: only kmalloc/net_log and port-IO intrinsics are used.
//  All rings live in DMA memory reached through volatile pointers.
//
//  Legacy virtio-pci IO-region register offsets (QEMU hw/virtio/virtio-pci.c):
//    0x00 HOST_FEATURES   (RO u32)
//    0x04 GUEST_FEATURES  (RW u32)
//    0x08 QUEUE_PFN       (RW u32, page frame << 12)
//    0x0C QUEUE_SIZE      (RO u16)
//    0x0E QUEUE_SEL       (RW u16)
//    0x10 QUEUE_NOTIFY    (RW u16, queue index)
//    0x12 STATUS          (RW u8)
//    0x13 ISR             (RO u8)
//    0x14 CONFIG          (device-specific; MAC at +0 for virtio-net)
// =====================================================================
#include <stdint.h>
#include <stddef.h>

// ---- kernel exports used here (present in both 32/64 builds) ----
extern "C" void* kmalloc(uint32_t size);
extern "C" void  kfree(void* ptr);
extern "C" void  net_log(const char* s);

// ---- port IO ----
static inline uint8_t  io_inb(uint16_t p){ uint8_t v; __asm__ __volatile__("inb %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint16_t io_inw(uint16_t p){ uint16_t v; __asm__ __volatile__("inw %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline uint32_t io_inl(uint16_t p){ uint32_t v; __asm__ __volatile__("inl %1,%0":"=a"(v):"Nd"(p)); return v; }
static inline void     io_outb(uint16_t p, uint8_t  v){ __asm__ __volatile__("outb %0,%1"::"a"(v),"Nd"(p)); }
static inline void     io_outw(uint16_t p, uint16_t v){ __asm__ __volatile__("outw %0,%1"::"a"(v),"Nd"(p)); }
static inline void     io_outl(uint16_t p, uint32_t v){ __asm__ __volatile__("outl %0,%1"::"a"(v),"Nd"(p)); }

// ---- PCI config access (0xCF8/0xCFC) ----
static uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off){
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFC);
    io_outl(0xCF8, addr);
    return io_inl(0xCFC);
}
static void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t val){
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) |
                    ((uint32_t)slot << 11) | ((uint32_t)func << 8) | (off & 0xFC);
    io_outl(0xCF8, addr);
    io_outl(0xCFC, val);
}

// ---- virtio register window (IO BAR of the virtio-net device) ----
static uint16_t g_vio_base = 0;          // IO BAR base (0 = not mapped)
static uint8_t  g_vio_mac[6];
static bool     g_vio_present = false;

static inline uint8_t  vio_rb(uint16_t o){ return io_inb((uint16_t)(g_vio_base + o)); }
static inline uint16_t vio_rw(uint16_t o){ return io_inw((uint16_t)(g_vio_base + o)); }
static inline uint32_t vio_rl(uint16_t o){ return io_inl((uint16_t)(g_vio_base + o)); }
static inline void     vio_wb(uint16_t o, uint8_t  v){ io_outb((uint16_t)(g_vio_base + o), v); }
static inline void     vio_ww(uint16_t o, uint16_t v){ io_outw((uint16_t)(g_vio_base + o), v); }
static inline void     vio_wl(uint16_t o, uint32_t v){ io_outl((uint16_t)(g_vio_base + o), v); }

// ---- legacy virtio_net_hdr ------------------------------------------
// Every buffer handed to/from a virtio-net device is prefixed with a header.
// Without VIRTIO_NET_F_MRG_RXBUF the header is exactly 10 bytes:
//   u8 flags; u8 gso_type; u16 hdr_len; u16 gso_size; u16 csum_start; u16 csum_off;
// We negotiate nothing, so all fields stay zero and the payload follows at +10.
#define VIO_NET_HDR_LEN 10
#define VIO_FRAME_MAX   1514
#define VIO_BUF_SZ      (VIO_FRAME_MAX + VIO_NET_HDR_LEN)   // 1524

// ---- virtqueue: byte-offset view of the legacy vring layout ----
// desc[i] : addr:u64 @0, len:u32 @8, flags:u16 @12, next:u16 @14  (16 bytes)
// avail   : flags:u16 @0, idx:u16 @2, ring[num]:u16 @4, used_event:u16
// used    : flags:u16 @0, idx:u16 @2, elem[num]:{id:u32,len:u32} @4, avail_event:u16
// desc is 4K-aligned, avail follows desc immediately, used is on its own 4K page.
struct VioQueue {
    volatile uint8_t* desc;       // descriptor table (num * 16 bytes)
    volatile uint8_t* avail;      // driver area
    volatile uint8_t* used;       // device area (own page)
    void*             alloc;      // original kmalloc pointer (for bookkeeping)
    uint32_t          phys;       // physical base of descriptor table
    uint16_t          num;        // queue size (clamped to VIO_Q_NUM)
    uint16_t          free_head;  // next free descriptor, num == list end
    uint16_t          avail_idx;  // producer index
    uint16_t          used_idx;   // consumer index into used ring
};

#define VIO_Q_RX 0
#define VIO_Q_TX 1
#define VIO_Q_NUM 256
#define VQ_ALIGN 4096

#define VIRTIO_DESC_F_NEXT  1u
#define VIRTIO_DESC_F_WRITE 2u
#define VIRTIO_NET_F_MAC    (1u << 5)

// STATUS bits
#define VIO_S_ACK       0x01u
#define VIO_S_DRIVER    0x02u
#define VIO_S_FEAT_OK   0x04u
#define VIO_S_DRIVER_OK 0x08u

static VioQueue g_vrxq, g_vtxq;
static uint8_t* g_rx_buf[VIO_Q_NUM];          // RX packet buffers (kmalloc'd)
static uint8_t* g_tx_pool[VIO_Q_NUM];         // TX packet buffers (kmalloc'd)
static bool     g_vio_active = false;
static bool     g_tx_recycled_logged = false;
static bool     g_rx_logged = false;

// NOTE: kmalloc in this kernel returns an identity-mapped low-memory address;
// the 64-bit heap sits near 0x610000, so a 32-bit physical frame number is
// safe. Descriptor addresses are still written as full 64-bit values.

// Local memcpy (kernel has no libc); defined below.
static void net_memcpy_local(void* d, const void* s, int n);

// net_log() only takes a string; build a compact hex suffix on the stack.
static void vio_log_hex(const char* prefix, uint32_t val){
    char buf[64];
    int i = 0;
    while (i < 48 && prefix[i]){ buf[i] = prefix[i]; i++; }
    const char hx[] = "0123456789abcdef";
    bool started = false;
    for (int shift = 28; shift >= 0; shift -= 4){
        uint32_t nib = (val >> shift) & 0xFu;
        if (nib || started || shift == 0){
            buf[i++] = hx[nib];
            started = true;
        }
    }
    buf[i++] = '\n';
    buf[i] = 0;
    net_log(buf);
}

static void vq_init(VioQueue* q, uint16_t num, volatile uint8_t* desc,
                    volatile uint8_t* avail, volatile uint8_t* used, uint32_t phys){
    q->num = num;
    q->phys = phys;
    q->desc = desc;
    q->avail = avail;
    q->used = used;
    q->free_head = 0;
    q->avail_idx = 0;
    q->used_idx = 0;
    // Chain every descriptor into a free list; num marks the end.
    for (uint16_t i = 0; i < num; i++){
        volatile uint8_t* d = desc + (uint32_t)i * 16u;
        *(volatile uint64_t*)(d + 0)  = 0;
        *(volatile uint32_t*)(d + 8)  = 0;
        *(volatile uint16_t*)(d + 12) = 0;
        *(volatile uint16_t*)(d + 14) = (i + 1 < num) ? (uint16_t)(i + 1) : num;
    }
    *(volatile uint16_t*)(avail + 0) = 0;
    *(volatile uint16_t*)(avail + 2) = 0;
    *(volatile uint16_t*)(used + 0) = 0;
    *(volatile uint16_t*)(used + 2) = 0;
}

// Reclaim TX descriptors the device has already consumed. Called only when
// the free list is empty; never spins waiting for the device.
static void vio_recycle_tx(VioQueue* q){
    volatile uint8_t* used = q->used;
    uint16_t used_idx = *(volatile uint16_t*)(used + 2);
    uint16_t last = q->used_idx;
    uint16_t before = q->free_head;
    while (last != used_idx && q->free_head < q->num){
        volatile uint8_t* e = used + 4u + (uint32_t)(last % q->num) * 8u;
        uint16_t id = (uint16_t)(*(volatile uint32_t*)(e + 0));
        if (id < q->num){
            volatile uint8_t* d = q->desc + (uint32_t)id * 16u;
            *(volatile uint16_t*)(d + 14) = q->free_head;
            q->free_head = id;
        }
        last++;
    }
    q->used_idx = last;
    if (q->free_head != before && !g_tx_recycled_logged){
        g_tx_recycled_logged = true;
        net_log("[VIO] tx desc recycled\n");
    }
}

// Allocate one descriptor. TX free-list exhaustion triggers used-ring reclaim.
static int vq_alloc_desc(VioQueue* q){
    if (q->free_head >= q->num){
        vio_recycle_tx(q);
        if (q->free_head >= q->num) return -1;   // device too slow: drop packet
    }
    int idx = (int)q->free_head;
    volatile uint8_t* d = q->desc + (uint32_t)idx * 16u;
    q->free_head = *(volatile uint16_t*)(d + 14);
    return idx;
}

static bool vio_setup_queue(uint16_t sel, VioQueue* q){
    vio_ww(0x0E, sel);                       // QUEUE_SEL
    uint16_t sz = vio_rw(0x0C);               // QUEUE_SIZE (legacy u16)
    if (sz == 0 || sz > VIO_Q_NUM) sz = VIO_Q_NUM;
    q->num = sz;

    uint32_t desc_sz  = (uint32_t)sz * 16u;
    uint32_t avail_sz = 4u + (uint32_t)sz * 2u + 2u;  // flags + idx + ring + used_event
    uint32_t used_sz  = 4u + (uint32_t)sz * 8u + 2u;  // flags + idx + elems + avail_event

    // One extra page of slack so the base can be rounded up to 4K.
    uint32_t need = desc_sz + avail_sz + VQ_ALIGN + used_sz + 16u;
    void* raw = kmalloc(need + VQ_ALIGN);
    if (!raw){ net_log("[VIO] ring alloc fail\n"); return false; }
    uint32_t base = ((uint32_t)(uintptr_t)raw + (VQ_ALIGN - 1)) & ~(VQ_ALIGN - 1);
    volatile uint8_t* desc = (volatile uint8_t*)(uintptr_t)base;
    volatile uint8_t* avail = desc + desc_sz;
    uint32_t used_phys = (base + desc_sz + avail_sz + (VQ_ALIGN - 1)) & ~(VQ_ALIGN - 1);
    volatile uint8_t* used = (volatile uint8_t*)(uintptr_t)used_phys;

    // Zero the whole DMA region before handing it to the device.
    uint32_t end = used_phys + used_sz + 16u;
    for (uint32_t p = base; p < end; p++) *(volatile uint8_t*)(uintptr_t)p = 0;

    q->alloc = raw;
    vq_init(q, sz, desc, avail, used, base);
    vio_wl(0x08, base >> 12);                // QUEUE_PFN = desc_phys >> 12
    return true;
}

// ---- probe + init ----
static int virtio_net_probe_and_init(void){
    // Scan PCI bus 0 for a virtio-net device (vendor 0x1AF4).
    for (uint8_t slot = 0; slot < 32; slot++){
        uint32_t id = pci_cfg_read32(0, slot, 0, 0x00);
        uint16_t vendor = (uint16_t)(id & 0xFFFF);
        uint16_t device = (uint16_t)(id >> 16);
        if (vendor != 0x1AF4) continue;
        if (device != 0x1000 && device != 0x1041) continue;
        vio_log_hex("[VIO] PCI dev=", device);

        // Without IO space + bus master the device never sees our MMIO/IO writes.
        uint32_t cmd = pci_cfg_read32(0, slot, 0, 0x04);
        cmd |= 0x01u | 0x04u;
        pci_cfg_write32(0, slot, 0, 0x04, cmd);

        uint32_t bar0 = pci_cfg_read32(0, slot, 0, 0x10);
        if ((bar0 & 0x01) == 0){ net_log("[VIO] BAR0 not IO\n"); continue; }
        g_vio_base = (uint16_t)(bar0 & 0xFFFC);
        if (g_vio_base == 0) continue;

        // Full legacy status machine: reset -> ACK -> DRIVER -> FEATURES_OK...
        vio_wb(0x12, 0x00);                   // reset
        vio_wb(0x12, VIO_S_ACK);              // ACKNOWLEDGE
        vio_wb(0x12, VIO_S_ACK | VIO_S_DRIVER);
        uint32_t host_feat = vio_rl(0x00);
        vio_wl(0x04, host_feat & VIRTIO_NET_F_MAC);  // negotiate MAC only
        vio_wb(0x12, VIO_S_ACK | VIO_S_DRIVER | VIO_S_FEAT_OK);
        if ((vio_rb(0x12) & VIO_S_FEAT_OK) == 0){
            net_log("[VIO] features failed\n");
            g_vio_base = 0;
            return 0;
        }

        // Device-specific config: MAC is the first six bytes.
        for (int i = 0; i < 6; i++) g_vio_mac[i] = vio_rb((uint16_t)(0x14 + i));

        // Both queues must be configured before DRIVER_OK.
        if (!vio_setup_queue(VIO_Q_RX, &g_vrxq)){ net_log("[VIO] rxq fail\n"); g_vio_base = 0; return 0; }
        if (!vio_setup_queue(VIO_Q_TX, &g_vtxq)){ net_log("[VIO] txq fail\n"); g_vio_base = 0; return 0; }
        vio_log_hex("[VIO] rings qsz=", g_vrxq.num);

        // Pre-post one buffer per RX descriptor. The device always writes the
        // 10-byte legacy virtio_net_hdr first, so the descriptor covers
        // header + max frame (VIO_BUF_SZ) and the frame starts at +10.
        for (uint16_t i = 0; i < g_vrxq.num; i++){
            g_rx_buf[i] = (uint8_t*)kmalloc(VIO_BUF_SZ + 8);
            if (!g_rx_buf[i]){ net_log("[VIO] rxbuf fail\n"); g_vio_base = 0; return 0; }
        }
        for (uint16_t i = 0; i < g_vrxq.num; i++){
            volatile uint8_t* d = g_vrxq.desc + (uint32_t)i * 16u;
            *(volatile uint64_t*)(d + 0)  = (uint64_t)(uintptr_t)g_rx_buf[i];
            *(volatile uint32_t*)(d + 8)  = VIO_BUF_SZ;
            *(volatile uint16_t*)(d + 12) = VIRTIO_DESC_F_WRITE;
            *(volatile uint16_t*)(d + 14) = 0;
            *(volatile uint16_t*)(g_vrxq.avail + 4u + (uint32_t)i * 2u) = i;
        }
        *(volatile uint16_t*)(g_vrxq.avail + 0) = 0;
        g_vrxq.avail_idx = g_vrxq.num;
        *(volatile uint16_t*)(g_vrxq.avail + 2) = g_vrxq.avail_idx;
        vio_ww(0x10, VIO_Q_RX);               // notify RX queue

        // TX scratch buffers: header + max frame.
        for (uint16_t i = 0; i < g_vtxq.num; i++){
            g_tx_pool[i] = (uint8_t*)kmalloc(VIO_BUF_SZ + 8);
            if (!g_tx_pool[i]){ net_log("[VIO] txbuf fail\n"); g_vio_base = 0; return 0; }
        }

        vio_wb(0x12, VIO_S_ACK | VIO_S_DRIVER | VIO_S_FEAT_OK | VIO_S_DRIVER_OK);
        vio_ww(0x10, VIO_Q_RX);               // re-notify after DRIVER_OK
        g_vio_active = true;
        g_vio_present = true;
        net_log("[VIO] virtio-net initialized\n");
        return 1;
    }
    return 0;
}

extern "C" int  virtio_net_active(void){ return g_vio_active ? 1 : 0; }
extern "C" bool virtio_net_present(void){ return g_vio_present; }
extern "C" const uint8_t* virtio_net_mac(void){ return g_vio_mac; }

// ---- send ----
extern "C" void virtio_net_send(const uint8_t* data, int len){
    if (!g_vio_active || len <= 0) return;
    if (len > VIO_FRAME_MAX) len = VIO_FRAME_MAX;
    int di = vq_alloc_desc(&g_vtxq);
    if (di < 0) return;                        // no descriptor: drop, never spin
    int orig = len;
    int txlen = (orig < 60) ? 60 : orig;       // Ethernet minimum payload+header
    uint8_t* b = g_tx_pool[di];
    // Zero the virtio_net_hdr (all six fields mean "no offload") and the frame
    // padding tail, then copy the frame right after the header.
    for (int i = 0; i < VIO_NET_HDR_LEN; i++) b[i] = 0;
    for (int i = orig; i < txlen; i++) b[VIO_NET_HDR_LEN + i] = 0;
    for (int i = 0; i < orig; i++) b[VIO_NET_HDR_LEN + i] = data[i];
    volatile uint8_t* d = g_vtxq.desc + (uint32_t)di * 16u;
    *(volatile uint64_t*)(d + 0)  = (uint64_t)(uintptr_t)b;
    *(volatile uint32_t*)(d + 8)  = (uint32_t)(txlen + VIO_NET_HDR_LEN);
    *(volatile uint16_t*)(d + 12) = 0;         // device reads: no NEXT, no WRITE
    *(volatile uint16_t*)(d + 14) = 0;
    uint16_t a = g_vtxq.avail_idx;
    *(volatile uint16_t*)(g_vtxq.avail + 4u + (uint32_t)(a % g_vtxq.num) * 2u) = (uint16_t)di;
    g_vtxq.avail_idx = (uint16_t)(a + 1);
    *(volatile uint16_t*)(g_vtxq.avail + 2) = g_vtxq.avail_idx;
    vio_ww(0x10, VIO_Q_TX);                    // notify TX queue
}

// Local memcpy (kernel has no libc); defined here to avoid pulling net.cpp's.
static void net_memcpy_local(void* d, const void* s, int n){
    uint8_t* dp = (uint8_t*)d; const uint8_t* sp = (const uint8_t*)s;
    for (int i = 0; i < n; i++) dp[i] = sp[i];
}

// ---- receive (polling) ----
extern "C" int virtio_net_recv(uint8_t* buf, int maxlen){
    if (!g_vio_active) return 0;
    volatile uint8_t* used = g_vrxq.used;
    uint16_t used_idx = *(volatile uint16_t*)(used + 2);
    uint16_t last = g_vrxq.used_idx;
    if (used_idx == last) return 0;

    // Consume exactly one used element; leave the rest for the next call.
    volatile uint8_t* e = used + 4u + (uint32_t)(last % g_vrxq.num) * 8u;
    uint16_t id = (uint16_t)(*(volatile uint32_t*)(e + 0));
    uint32_t plen = *(volatile uint32_t*)(e + 4);
    g_vrxq.used_idx = (uint16_t)(last + 1);

    int n = (int)plen - VIO_NET_HDR_LEN;       // strip the legacy net header
    if (n > maxlen) n = maxlen;
    if (n > VIO_FRAME_MAX) n = VIO_FRAME_MAX;
    if (n < 14) n = 0;                         // not a complete Ethernet frame

    if (id < g_vrxq.num){
        if (n > 0) net_memcpy_local(buf, g_rx_buf[id] + VIO_NET_HDR_LEN, n);
        // Re-post the same buffer so the device can use it again.
        volatile uint8_t* d = g_vrxq.desc + (uint32_t)id * 16u;
        *(volatile uint64_t*)(d + 0)  = (uint64_t)(uintptr_t)g_rx_buf[id];
        *(volatile uint32_t*)(d + 8)  = VIO_BUF_SZ;
        *(volatile uint16_t*)(d + 12) = VIRTIO_DESC_F_WRITE;
        *(volatile uint16_t*)(d + 14) = 0;
        uint16_t a = g_vrxq.avail_idx;
        *(volatile uint16_t*)(g_vrxq.avail + 4u + (uint32_t)(a % g_vrxq.num) * 2u) = id;
        g_vrxq.avail_idx = (uint16_t)(a + 1);
        *(volatile uint16_t*)(g_vrxq.avail + 2) = g_vrxq.avail_idx;
        vio_ww(0x10, VIO_Q_RX);
    }

    if (n > 0 && !g_rx_logged){
        g_rx_logged = true;
        net_log("[VIO] rx packet\n");
    }
    return n;
}

// Called once from net.cpp's net_init() BEFORE the NE2000 init path. Returns
// nonzero if a virtio-net device was found and brought up; net.cpp then routes
// NIC traffic through this driver instead of NE2000.
extern "C" int virtio_net_probe(void){
    return virtio_net_probe_and_init();
}
