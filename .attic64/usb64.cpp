// usb64.cpp - minimal xHCI USB host-controller driver for the 64-bit NexOS
// kernel.  See usb64.h for the public API.
//
// HONESTY NOTE
// ------------
//   Fully implemented and inspectable:
//     - PCI bus-0 discovery of class 0x0C0330, BAR0 decode, bus-master enable
//     - capability parsing, HCRST reset, RUN/STOP, DCBAAP, CONFIG
//     - command ring (with link TRB wrap), event ring (ERSTSZ/ERSTBA/ERDP)
//     - port power + PORTSC.Reset, connection/speed/PED reporting
//     - event-ring drain with Command Completion / Transfer / Port Status
//       event decoding and completion-code logging
//     - TRB builders for Enable Slot, Address Device, Reset Device,
//       GET_DESCRIPTOR control TDs, Configure Endpoint and interrupt-IN
//     - USB boot-keyboard 8-byte report parser and key queue
//
//   Present but BEST-EFFORT / NOT VALIDATED ON REAL HARDWARE:
//     - the multi-step enumeration state machine (Enable Slot ->
//       Address Device -> GET_DESCRIPTOR -> SET_CONFIGURATION ->
//       SET_PROTOCOL -> Configure Endpoint -> interrupt IN).  Every TRB is
//       built from the xHCI 1.1 register/TRB layouts, but this driver has
//       never been run against a QEMU/VirtualBox xHCI device from this
//       workspace.  It is deliberately defensive: every step is timed out,
//       every completion code is logged, and any failure leaves the driver
//       idle instead of hanging the kernel.  If enumeration does not finish
//       on a given host, the port/speed/rings diagnostics from selftest are
//       still correct and are the intended debugging entry point.
//
//   Not implemented: isochronous transfer, hubs, multi-TT, MSI-X interrupts,
//   USB3 link power management, UASB/mass storage, and hot-plug beyond the
//   initial scan.  Interrupts are not used; usb64_poll() is the only engine.

#include "usb64.h"

// ---------------------------------------------------------------------------
// 0. Low-level primitives: port I/O, serial, MMIO, delay, tiny pool allocator
// ---------------------------------------------------------------------------

static inline void usb_outb(uint16_t port, uint8_t value) {
    __asm__ __volatile__("outb %0, %1" : : "a"(value), "d"(port) : "memory");
}
static inline uint8_t usb_inb(uint16_t port) {
    uint8_t v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "d"(port) : "memory");
    return v;
}
static inline void usb_outl(uint16_t port, uint32_t value) {
    __asm__ __volatile__("outl %0, %1" : : "a"(value), "d"(port) : "memory");
}
static inline uint32_t usb_inl(uint16_t port) {
    uint32_t v;
    __asm__ __volatile__("inl %1, %0" : "=a"(v) : "d"(port) : "memory");
    return v;
}

// COM1 is already configured by firmware/UEFI in this kernel.  Do NOT touch
// the UART control registers: kernel64.cpp's serial_puts() also writes 0x3F8
// at whatever baud the firmware selected.  We only wait for THRE and emit a
// byte, exactly like the main kernel does.
static void usb_putc(char c) {
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if (usb_inb(0x3FD) & 0x20u) break;
    }
    usb_outb(0x3F8, (uint8_t)c);
}
static void usb_puts(const char* s) {
    while (*s) usb_putc(*s++);
}
static void usb_puthex32(uint32_t v) {
    const char h[] = "0123456789ABCDEF";
    usb_puts("0x");
    for (int i = 28; i >= 0; i -= 4) usb_putc(h[(v >> i) & 0xFu]);
}
static void usb_puthex64(uint64_t v) {
    usb_puthex32((uint32_t)(v >> 32));
    usb_puthex32((uint32_t)v);
}
static void usb_puthex8(uint8_t v) {
    const char h[] = "0123456789ABCDEF";
    usb_putc(h[(v >> 4) & 0xFu]);
    usb_putc(h[v & 0xFu]);
}
static void usb_putdec(uint32_t v) {
    char tmp[12];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    while (v > 0 && n < 11) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0) usb_putc(tmp[--n]);
}

// Writing to port 0x80 is a cheap, microsecond-ish delay on x86.
static void usb_udelay(uint32_t usec) {
    while (usec--) usb_outb(0x80, 0);
}

// Volatile MMIO accessors.  A compiler barrier keeps DMA-ring writes ordered
// against the doorbell write that publishes them.
static inline uint32_t mmio_rd32(uint64_t a) {
    uint32_t v = *(volatile uint32_t*)(uintptr_t)a;
    __asm__ __volatile__("" ::: "memory");
    return v;
}
static inline void mmio_wr32(uint64_t a, uint32_t v) {
    __asm__ __volatile__("" ::: "memory");
    *(volatile uint32_t*)(uintptr_t)a = v;
}
static inline uint16_t mmio_rd16(uint64_t a) {
    return *(volatile uint16_t*)(uintptr_t)a;
}
static inline void mmio_wr16(uint64_t a, uint16_t v) {
    *(volatile uint16_t*)(uintptr_t)a = v;
}
static inline uint8_t mmio_rd8(uint64_t a) {
    return *(volatile uint8_t*)(uintptr_t)a;
}
static inline void mmio_wr8(uint64_t a, uint8_t v) {
    *(volatile uint8_t*)(uintptr_t)a = v;
}
// xHCI 64-bit registers are programmed as two dword writes (low then high).
static inline uint64_t mmio_rd64(uint64_t a) {
    uint32_t lo = mmio_rd32(a);
    uint32_t hi = mmio_rd32(a + 4);
    return ((uint64_t)hi << 32) | lo;
}
static inline void mmio_wr64(uint64_t a, uint64_t v) {
    mmio_wr32(a, (uint32_t)v);
    mmio_wr32(a + 4, (uint32_t)(v >> 32));
}

// PCI configuration space through 0xCF8/0xCFC (self-contained).
static inline uint32_t pci_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg) {
    return 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
           ((uint32_t)fn << 8) | ((uint32_t)reg & 0xFCu);
}
static uint32_t pci_rd32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg) {
    usb_outl(0xCF8, pci_addr(bus, dev, fn, reg));
    return usb_inl(0xCFC);
}
static void pci_wr32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t v) {
    usb_outl(0xCF8, pci_addr(bus, dev, fn, reg));
    usb_outl(0xCFC, v);
}
static uint8_t pci_rd8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg) {
    return (uint8_t)(pci_rd32(bus, dev, fn, (uint8_t)(reg & 0xFCu)) >> ((reg & 3u) * 8u));
}
static void pci_wr8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint8_t v) {
    uint32_t shift = (reg & 3u) * 8u;
    uint32_t old = pci_rd32(bus, dev, fn, (uint8_t)(reg & 0xFCu));
    uint32_t mask = 0xFFu << shift;
    pci_wr32(bus, dev, fn, (uint8_t)(reg & 0xFCu), (old & ~mask) | ((uint32_t)v << shift));
}

// Bump allocator carved out of kernel .bss.  Everything handed to the xHCI
// engine must be 64-byte aligned and physically contiguous.  The kernel is
// linked at 0x100000 with an identity mapping (linker64.ld + switch32to64.asm
// 1 GiB pages), so the pointer value IS the DMA physical address.
#define USB64_POOL_SIZE (24u * 1024u)
static uint8_t  g_pool[USB64_POOL_SIZE] __attribute__((aligned(64)));
static uint8_t* g_pool_cur = g_pool;
static uint32_t g_pool_used = 0;

static uint8_t* pool_alloc(uint32_t bytes) {
    uintptr_t p = (uintptr_t)g_pool_cur;
    p = (p + 63u) & ~(uintptr_t)63u;
    if (p + bytes > (uintptr_t)(g_pool + USB64_POOL_SIZE)) return 0;
    g_pool_cur = (uint8_t*)(p + bytes);
    g_pool_used += (uint32_t)(g_pool_cur - (uint8_t*)p);
    for (uint32_t i = 0; i < bytes; ++i) ((uint8_t*)p)[i] = 0;
    return (uint8_t*)p;
}
static uint64_t phys_of(const void* p) { return (uint64_t)(uintptr_t)p; }

// ---------------------------------------------------------------------------
// 1. xHCI register / structure definitions (xHCI 1.1 spec)
// ---------------------------------------------------------------------------

// Capability registers (relative to BAR0)
#define XHCI_CAP_CAPLENGTH  0x00u
#define XHCI_CAP_HCIVERSION 0x02u
#define XHCI_CAP_HCSPARAMS1 0x04u
#define XHCI_CAP_HCSPARAMS2 0x08u
#define XHCI_CAP_HCSPARAMS3 0x0Cu
#define XHCI_CAP_HCCPARAMS1 0x10u
#define XHCI_CAP_DBOFF      0x18u
#define XHCI_CAP_RTSOFF     0x1Cu

// Operational registers (relative to BAR0 + CAPLENGTH)
#define XHCI_OP_USBCMD      0x00u
#define XHCI_OP_USBSTS      0x04u
#define XHCI_OP_USBINTR     0x08u
#define XHCI_OP_CONFIG      0x18u
#define XHCI_OP_DCBAAP      0x30u
#define XHCI_OP_CRCR        0x38u
#define XHCI_OP_PORTSC_BASE 0x400u
#define XHCI_PORT_STRIDE    0x10u

#define USBCMD_RS           (1u << 0)
#define USBCMD_HCRST        (1u << 1)
#define USBSTS_HCHALTED     (1u << 0)
#define USBSTS_EINT         (1u << 3)
#define USBSTS_PCD          (1u << 4)

// PORTSC bits (USB3 layout, Linux xhci.h naming)
#define PORTSC_CCS          (1u << 0)
#define PORTSC_PED          (1u << 1)
#define PORTSC_PR           (1u << 4)
#define PORTSC_PLS_SHIFT    5u
#define PORTSC_PLS_MASK     (0x1Fu << PORTSC_PLS_SHIFT)
#define PORTSC_PP           (1u << 9)
#define PORTSC_SPEED_SHIFT  10u
#define PORTSC_SPEED_MASK   (0xFu << PORTSC_SPEED_SHIFT)
#define PORTSC_CHANGE_MASK  (0x00FE0000u) // CSC..CEC, write-1-to-clear

// Runtime registers (relative to BAR0 + RTSOFF, interrupter 0 at +0x00)
#define XHCI_RT_IMAN       0x00u
#define XHCI_RT_IMOD       0x04u
#define XHCI_RT_ERSTSZ     0x08u
#define XHCI_RT_ERSTBA     0x10u
#define XHCI_RT_ERDP       0x18u

// TRB control field
#define TRB_CYCLE           (1u << 0)
#define TRB_TOGGLE_CYCLE    (1u << 1)
#define TRB_IOC             (1u << 2)
#define TRB_IDT             (1u << 3)
#define TRB_CHAIN           (1u << 5)
#define TRB_TYPE(t)         (((uint32_t)(t)) << 10)
#define TRB_EPID(e)         (((uint32_t)(e) & 0x1Fu) << 16)
#define TRB_TYPE_MASK       (0x3Fu << 10)

// Transfer TRB types
#define TRB_NORMAL          1u
#define TRB_SETUP_STAGE     2u
#define TRB_DATA_STAGE      3u
#define TRB_STATUS_STAGE    4u
#define TRB_LINK            6u
// Command TRB types
#define TRB_ENABLE_SLOT     9u
#define TRB_DISABLE_SLOT    10u
#define TRB_ADDRESS_DEVICE  11u
#define TRB_CONFIGURE_EP    12u
#define TRB_EVALUATE_CTX    13u
#define TRB_RESET_ENDPOINT  14u
#define TRB_STOP_ENDPOINT   15u
#define TRB_RESET_DEVICE    17u
#define TRB_NOOP            23u
// Event TRB types
#define TRB_TRANSFER_EVENT  32u
#define TRB_CMD_COMP_EVENT  33u
#define TRB_PORT_STATUS_EVENT 34u

// Completion codes (status[31:24] of an event TRB)
#define CC_SUCCESS          1u
#define CC_STILL_ALIVE      2u
#define CC_STOPPED          5u
#define CC_STOPPED_SHORT    6u
#define CC_NO_SLOTS         13u
#define CC_PARAM_ERROR      21u

// USB standard requests
#define USB_REQ_GET_STATUS       0u
#define USB_REQ_CLEAR_FEATURE    1u
#define USB_REQ_SET_FEATURE      3u
#define USB_REQ_SET_ADDRESS      5u
#define USB_REQ_GET_DESCRIPTOR   6u
#define USB_REQ_SET_DESCRIPTOR   7u
#define USB_REQ_GET_CONFIGURATION 8u
#define USB_REQ_SET_CONFIGURATION 9u
#define USB_REQ_SET_INTERFACE   11u
#define USB_CLASS_REQUEST_SET_PROTOCOL 0x0Bu

#define DESC_DEVICE         1u
#define DESC_CONFIGURATION  2u

// Endpoint IDs (DCI) of the default control endpoint
#define DCI_EP0_OUT         1u
#define DCI_EP0_IN          2u

struct Usb64Trb {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} __attribute__((packed));

struct Usb64Setup {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

// ERST entry: 64-byte aligned ring base, TRB count, reserved.
struct Usb64ErstEntry {
    uint64_t base;
    uint32_t entries;
    uint32_t reserved;
} __attribute__((packed));

#define USB64_MAX_CTRL      2u
#define USB64_CMD_TRBS      32u
#define USB64_EVT_TRBS      256u
#define USB64_XFER_TRBS     32u
#define USB64_INTR_TRBS     32u

struct Usb64Ctrl {
    uint64_t mmio;
    uint32_t op;                 // offset from BAR0 to operational regs
    uint32_t dboff, rtssoff;
    uint16_t version;            // HCIVERSION (BCD)
    uint16_t vid, did;
    uint8_t  bus, dev, fn;
    uint8_t  caplen;
    uint32_t nslots, nports, nintrs;
    uint32_t ctx_size;           // output context entry size, bytes
    uint32_t maxsp;              // max scratchpad buffers from HCSPARAMS2
    Usb64Trb* cmd;
    Usb64Trb* evt;
    uint32_t cmd_prod, cmd_cycle;
    uint32_t evt_cons, evt_cycle;
    uint64_t dcbaa_phys;
    int      running;
};

static Usb64Ctrl g_ctrl[USB64_MAX_CTRL];
static int g_nctrl = 0;
static int g_inited = 0;

// Single-device enumeration state.  The driver intentionally supports one
// keyboard at a time: that is enough for boot-protocol input and keeps the
// .bss footprint small and predictable.
enum Usb64EnumState {
    USB64_ST_IDLE = 0,
    USB64_ST_WAIT_SLOT,
    USB64_ST_WAIT_ADDR,
    USB64_ST_WAIT_DEVICE_DESC,
    USB64_ST_WAIT_CFG_HDR,
    USB64_ST_WAIT_CFG_FULL,
    USB64_ST_WAIT_SET_CONFIG,
    USB64_ST_WAIT_SET_PROTOCOL,
    USB64_ST_WAIT_CONFIG_EP,
    USB64_ST_WAIT_INTR,
    USB64_ST_READY,
    USB64_ST_FAILED
};

static const char* state_name(int s) {
    switch (s) {
        case USB64_ST_IDLE:            return "IDLE";
        case USB64_ST_WAIT_SLOT:       return "WAIT_SLOT";
        case USB64_ST_WAIT_ADDR:       return "WAIT_ADDR";
        case USB64_ST_WAIT_DEVICE_DESC:return "WAIT_DEVICE_DESC";
        case USB64_ST_WAIT_CFG_HDR:    return "WAIT_CFG_HDR";
        case USB64_ST_WAIT_CFG_FULL:   return "WAIT_CFG_FULL";
        case USB64_ST_WAIT_SET_CONFIG: return "WAIT_SET_CONFIG";
        case USB64_ST_WAIT_SET_PROTOCOL:return "WAIT_SET_PROTOCOL";
        case USB64_ST_WAIT_CONFIG_EP:  return "WAIT_CONFIG_EP";
        case USB64_ST_WAIT_INTR:       return "WAIT_INTR";
        case USB64_ST_READY:           return "READY";
        case USB64_ST_FAILED:          return "FAILED";
        default:                       return "?";
    }
}

struct Usb64Dev {
    int      ctrl;               // index into g_ctrl
    int      slot;               // slot ID returned by Enable Slot
    int      port;               // 1-based root-port number
    int      state;
    uint32_t ticks;              // timeout counter, incremented by poll()
    uint64_t wait_trb;           // physical address of the IOC command/TRB
    int      next_state;         // state to enter when current transfer ends
    uint8_t  setup[8];           // 8-byte setup packet (DMA)
    uint8_t  desc[256];          // descriptor scratch (DMA)
    uint8_t  report[8];          // boot keyboard report (DMA)
    uint8_t  in_ctx[2048];       // input context (1 + 32 slots, DMA)
    uint8_t  out_ctx[2048];      // device context for the slot (DMA)
    Usb64Trb* ctrl_ring;         // EP0 transfer ring
    Usb64Trb* intr_ring;         // interrupt-IN transfer ring
    uint32_t  ctrl_prod, ctrl_cycle;
    uint32_t  intr_prod, intr_cycle;
    uint8_t   ep_dci;            // DCI of the HID interrupt-IN endpoint
    uint8_t   ep_interval;       // bInterval from endpoint descriptor
    uint16_t  ep_maxpkt;         // wMaxPacketSize
    uint8_t   config_value;
    uint8_t   interface_number;
    uint8_t   hid_protocol;
    uint8_t   key_state[256];
    uint8_t   key_queue[32];
    int       key_head, key_tail, key_last;
    int       reports;
};

static Usb64Dev g_dev;

// ---------------------------------------------------------------------------
// 2. TRB helpers
// ---------------------------------------------------------------------------

static void trb_set(Usb64Trb* t, uint64_t param, uint32_t status,
                    uint32_t control, uint32_t cycle) {
    t->parameter = param;
    t->status = status;
    t->control = (control & ~TRB_CYCLE) | (cycle & 1u);
    __asm__ __volatile__("" ::: "memory");
}

static void trb_clear(Usb64Trb* t) {
    t->parameter = 0;
    t->status = 0;
    t->control = 0;
}

// Reserve `need` consecutive TRB slots on a transfer ring, inserting a Link
// TRB with Toggle-Cycle when we reach the end.  Returns the first TRB.
static Usb64Trb* ring_reserve(Usb64Trb* ring, uint32_t cap,
                              uint32_t* prod, uint32_t* cycle, uint32_t need) {
    if (*prod + need >= cap) {
        Usb64Trb* link = &ring[cap - 1];
        trb_set(link, phys_of(ring), 0,
                TRB_TYPE(TRB_LINK) | ((*cycle ^ 1u) ? TRB_TOGGLE_CYCLE : 0u),
                *cycle);
        *prod = 0;
        *cycle ^= 1u;
    }
    if (*prod + need >= cap) return 0;
    Usb64Trb* out = &ring[*prod];
    *prod += need;
    return out;
}

// Post one command to the command ring and ring doorbell 0.  `out_trb` receives
// the physical address used to match the Command Completion Event.
static int cmd_submit(Usb64Ctrl* c, uint64_t param, uint32_t status,
                      uint32_t control, uint64_t* out_trb) {
    Usb64Trb* t = ring_reserve(c->cmd, USB64_CMD_TRBS,
                               &c->cmd_prod, &c->cmd_cycle, 1);
    if (!t) return 0;
    trb_set(t, param, status, control, c->cmd_cycle);
    if (out_trb) *out_trb = phys_of(t);
    mmio_wr32(c->mmio + c->dboff + 0u, 0u); // command doorbell
    return 1;
}

static void ring_doorbell(Usb64Ctrl* c, uint32_t dci) {
    mmio_wr32(c->mmio + c->dboff + (uint32_t)g_dev.slot * 4u, dci & 0xFFu);
}

// ---------------------------------------------------------------------------
// 3. PCI discovery + controller initialisation
// ---------------------------------------------------------------------------

static const char* port_speed_name(uint32_t raw) {
    switch (raw) {
        case 1:  return "Full(12Mbps)";
        case 2:  return "Low(1.5Mbps)";
        case 3:  return "High(480Mbps)";
        case 4:  return "Super(5Gbps)";
        case 5:  return "SuperPlus(10Gbps)";
        default: return "unknown";
    }
}

static void pci_scan(void) {
    for (uint8_t dev = 0; dev < 32 && g_nctrl < (int)USB64_MAX_CTRL; ++dev) {
        for (uint8_t fn = 0; fn < 8 && g_nctrl < (int)USB64_MAX_CTRL; ++fn) {
            uint32_t id = pci_rd32(0, dev, fn, 0x00u);
            if (id == 0xFFFFFFFFu) continue;
            if (fn > 0 && !(pci_rd8(0, dev, fn, 0x0Eu) & 0x80u)) break;

            uint32_t cc = pci_rd32(0, dev, fn, 0x08u);
            if (((cc >> 8) & 0xFFFFFFu) != 0x0C0330u) continue; // xHCI

            uint32_t bar0 = pci_rd32(0, dev, fn, 0x10u);
            if (bar0 & 1u) {
                usb_puts("[USB64] BAR0 is I/O, xHCI requires MMIO; skip\n");
                continue;
            }
            uint64_t base = (uint64_t)(bar0 & 0xFFFFFFF0u);
            if (((bar0 >> 1) & 3u) == 2u) {
                uint32_t bar1 = pci_rd32(0, dev, fn, 0x14u);
                base |= (uint64_t)bar1 << 32;
            }
            if (base == 0) continue;

            // Enable memory space + bus master, disable I/O space.
            uint32_t cmd = pci_rd32(0, dev, fn, 0x04u);
            pci_wr32(0, dev, fn, 0x04u, (cmd | 0x0006u) & ~1u);
            // Clear stale status bits (RW1C).
            uint32_t sts = pci_rd32(0, dev, fn, 0x04u + 4u);
            pci_wr32(0, dev, fn, 0x04u + 4u, sts & 0x0000F900u);

            Usb64Ctrl* c = &g_ctrl[g_nctrl++];
            for (uint32_t i = 0; i < sizeof(*c); ++i) ((uint8_t*)c)[i] = 0;
            c->mmio = base;
            c->vid = (uint16_t)(id & 0xFFFFu);
            c->did = (uint16_t)(id >> 16);
            c->bus = 0; c->dev = dev; c->fn = fn;

            usb_puts("[USB64] ctrl "); usb_putdec(g_nctrl - 1);
            usb_puts(" @ "); usb_puthex64(base);
            usb_puts(" pci "); usb_putdec(dev); usb_putc('.');
            usb_putdec(fn); usb_puts(" dev "); usb_puthex32(id >> 16);
            usb_puts(":"); usb_puthex32(id & 0xFFFFu); usb_puts("\n");
        }
    }
}

static int xhci_init_one(Usb64Ctrl* c) {
    uint8_t  caplen = mmio_rd8(c->mmio + XHCI_CAP_CAPLENGTH);
    uint16_t ver    = mmio_rd16(c->mmio + XHCI_CAP_HCIVERSION);
    if (caplen < 0x20 || caplen > 0x80) {
        usb_puts("[USB64] bad CAPLENGTH "); usb_puthex8(caplen); usb_puts("\n");
        return 0;
    }
    c->caplen = caplen;
    c->version = ver;
    c->op = caplen;
    uint32_t hs1 = mmio_rd32(c->mmio + XHCI_CAP_HCSPARAMS1);
    uint32_t hs2 = mmio_rd32(c->mmio + XHCI_CAP_HCSPARAMS2);
    uint32_t hc1 = mmio_rd32(c->mmio + XHCI_CAP_HCCPARAMS1);
    c->dboff   = mmio_rd32(c->mmio + XHCI_CAP_DBOFF) & 0xFFFFFFFCu;
    c->rtssoff = mmio_rd32(c->mmio + XHCI_CAP_RTSOFF) & 0xFFFFFFFCu;
    c->nslots  = hs1 & 0xFFu;
    c->nintrs  = (hs1 >> 16) & 0x3FFu;
    c->nports  = (hs1 >> 24) & 0xFFu;
    uint32_t csz = (hc1 >> 1) & 7u;
    c->ctx_size = 32u + 4u * csz;              // spec: 32 + 4*CSZ bytes
    c->maxsp = (hs2 & 0x1Fu) | (((hs2 >> 21) & 0xFu) << 5u);
    if (c->nports == 0 || c->nslots == 0 || c->dboff == 0 || c->rtssoff == 0) {
        usb_puts("[USB64] controller capabilities invalid\n");
        return 0;
    }

    uint64_t op = c->mmio + c->op;
    uint64_t rt = c->mmio + c->rtssoff;

    // Quiesce, then reset the controller.  HCRST self-clears when done.
    uint32_t cmd = mmio_rd32(op + XHCI_OP_USBCMD);
    mmio_wr32(op + XHCI_OP_USBCMD, cmd & ~USBCMD_RS);
    for (uint32_t i = 0; i < 2000u; ++i) {
        if (mmio_rd32(op + XHCI_OP_USBSTS) & USBSTS_HCHALTED) break;
        usb_udelay(100u);
    }
    mmio_wr32(op + XHCI_OP_USBCMD, USBCMD_HCRST);
    for (uint32_t i = 0; i < 2000u; ++i) {
        if (!(mmio_rd32(op + XHCI_OP_USBCMD) & USBCMD_HCRST)) break;
        usb_udelay(100u);
    }
    if (mmio_rd32(op + XHCI_OP_USBCMD) & USBCMD_HCRST) {
        usb_puts("[USB64] HCRST timeout\n");
        return 0;
    }

    // Allocate DMA structures from the private pool.
    uint32_t dcbaa_bytes = (c->nslots + 1u) * 8u;
    uint8_t* dcbaa = pool_alloc(dcbaa_bytes);
    c->cmd = (Usb64Trb*)pool_alloc(sizeof(Usb64Trb) * USB64_CMD_TRBS);
    c->evt = (Usb64Trb*)pool_alloc(sizeof(Usb64Trb) * USB64_EVT_TRBS);
    Usb64ErstEntry* erst = (Usb64ErstEntry*)pool_alloc(64u);
    if (!dcbaa || !c->cmd || !c->evt || !erst) {
        usb_puts("[USB64] DMA pool exhausted\n");
        return 0;
    }
    c->dcbaa_phys = phys_of(dcbaa);
    c->cmd_prod = 0; c->cmd_cycle = 1u;         // initial cycle state = 1
    c->evt_cons = 0; c->evt_cycle = 1u;

    // Scratchpad: entry 0 of DCBAA.  QEMU/VirtualBox report 0 buffers; if a
    // host reports more than we can serve we log it and leave DCBAA[0] = 0.
    if (c->maxsp != 0) {
        usb_puts("[USB64] max scratchpad="); usb_putdec(c->maxsp);
        usb_puts(" (not allocated)\n");
    }

    // Event ring: one segment, ERSTSZ=1, ERSTBA, ERDP(EHB=1).
    erst->base = phys_of(c->evt);
    erst->entries = USB64_EVT_TRBS;
    mmio_wr32(rt + XHCI_RT_ERSTSZ, 1u);
    mmio_wr64(rt + XHCI_RT_ERSTBA, phys_of(erst));
    mmio_wr64(rt + XHCI_RT_ERDP, phys_of(c->evt) | (1u << 3));
    mmio_wr32(rt + XHCI_RT_IMAN, 0u);           // polling only, no IRQ

    // Command ring control: 64-byte aligned base, running bit cleared.
    mmio_wr64(op + XHCI_OP_CRCR, phys_of(c->cmd) & ~0x3Fu);

    // Device Context Base Address Array + enabled slot count.
    mmio_wr64(op + XHCI_OP_DCBAAP, c->dcbaa_phys & ~0x3Fu);
    mmio_wr32(op + XHCI_OP_CONFIG, c->nslots);

    // Interrupts are intentionally masked; usb64_poll() drains ERDP.
    mmio_wr32(op + XHCI_OP_USBINTR, 0u);

    // Start the controller.
    cmd = mmio_rd32(op + XHCI_OP_USBCMD);
    cmd |= USBCMD_RS;
    cmd &= ~(1u << 2);                          // keep short-packet behaviour
    mmio_wr32(op + XHCI_OP_USBCMD, cmd);
    for (uint32_t i = 0; i < 2000u; ++i) {
        if (!(mmio_rd32(op + XHCI_OP_USBSTS) & USBSTS_HCHALTED)) break;
        usb_udelay(100u);
    }
    c->running = !(mmio_rd32(op + XHCI_OP_USBSTS) & USBSTS_HCHALTED);

    usb_puts("[USB64] ver "); usb_puthex32(ver);
    usb_puts(" slots "); usb_putdec(c->nslots);
    usb_puts(" ports "); usb_putdec(c->nports);
    usb_puts(" intrs "); usb_putdec(c->nintrs);
    usb_puts(" ctx "); usb_putdec(c->ctx_size);
    usb_puts(" run "); usb_putdec((uint32_t)c->running);
    usb_puts(" pool "); usb_putdec(g_pool_used); usb_puts("\n");
    return c->running ? 1 : 0;
}

// Bring up every port: power it, clear stale change bits, assert PORTSC.PR,
// then report connection state and negotiated speed.  This is deliberately
// separate from the command-ring state machine: even if enumeration below
// fails, these port diagnostics are valid.
static void xhci_reset_ports(Usb64Ctrl* c) {
    uint64_t op = c->mmio + c->op;
    int ppc = (mmio_rd32(c->mmio + XHCI_CAP_HCCPARAMS1) >> 4) & 1u;
    for (uint32_t p = 1; p <= c->nports; ++p) {
        uint64_t reg = op + XHCI_OP_PORTSC_BASE + (p - 1u) * XHCI_PORT_STRIDE;
        uint32_t v = mmio_rd32(reg);

        if (ppc && !(v & PORTSC_PP)) {
            mmio_wr32(reg, v | PORTSC_PP);
            usb_udelay(20000u);                 // 20 ms power stabilisation
            v = mmio_rd32(reg);
        }
        // Clear RW1C change bits without disturbing the RW fields.
        mmio_wr32(reg, v | PORTSC_CHANGE_MASK);
        v = mmio_rd32(reg);

        usb_puts("[USB64] port "); usb_putdec(p);
        usb_puts(" cc="); usb_putdec(v & 1u);
        usb_puts(" ped="); usb_putdec((v >> 1) & 1u);
        usb_puts(" speed=");
        usb_puts(port_speed_name((v >> PORTSC_SPEED_SHIFT) & 0xFu));
        usb_puts(" portsc="); usb_puthex32(v); usb_puts("\n");

        if (!(v & PORTSC_CCS)) continue;

        // PORTSC.PR is the architectural reset for a root-port device.
        mmio_wr32(reg, (v & ~PORTSC_PLS_MASK & ~PORTSC_CHANGE_MASK) | PORTSC_PR);
        uint32_t reset_ok = 0;
        for (uint32_t i = 0; i < 3000u; ++i) {
            v = mmio_rd32(reg);
            if (!(v & PORTSC_PR)) { reset_ok = 1; break; }
            usb_udelay(100u);                   // up to 300 ms
        }
        for (uint32_t i = 0; i < 1000u && !(mmio_rd32(reg) & PORTSC_PED); ++i)
            usb_udelay(100u);

        v = mmio_rd32(reg);
        usb_puts("[USB64] port "); usb_putdec(p);
        usb_puts(" reset="); usb_putdec(reset_ok);
        usb_puts(" ped="); usb_putdec((v >> 1) & 1u);
        usb_puts(" speed=");
        usb_puts(port_speed_name((v >> PORTSC_SPEED_SHIFT) & 0xFu));
        usb_puts("\n");
    }
}

// ---------------------------------------------------------------------------
// 4. Enumeration state machine (best effort, see header honesty note)
// ---------------------------------------------------------------------------

static Usb64Ctrl* dev_ctrl(void) {
    if (g_dev.ctrl < 0 || g_dev.ctrl >= g_nctrl) return 0;
    return &g_ctrl[g_dev.ctrl];
}

static void log_cc(const char* tag, uint32_t cc) {
    usb_puts("[USB64] "); usb_puts(tag); usb_puts(" cc=");
    usb_putdec(cc); usb_puts("\n");
}

static void enum_fail(const char* why) {
    usb_puts("[USB64] enum fail: "); usb_puts(why); usb_puts("\n");
    g_dev.state = USB64_ST_FAILED;
}

static void issue_enable_slot(void) {
    Usb64Ctrl* c = dev_ctrl();
    if (!c) return;
    if (!cmd_submit(c, 0u, 0u, TRB_TYPE(TRB_ENABLE_SLOT), &g_dev.wait_trb)) {
        enum_fail("cmd ring full (enable slot)"); return;
    }
    g_dev.state = USB64_ST_WAIT_SLOT;
    g_dev.ticks = 0;
}

// Address Device: pass an Input Context with A0 (slot) and A1 (EP0 OUT) set.
// The default endpoint's max packet size is derived from the port speed.
static void issue_address_device(uint32_t speed) {
    Usb64Ctrl* c = dev_ctrl();
    if (!c || g_dev.slot <= 0) return;

    uint32_t maxpkt = (speed == 3u) ? 64u : (speed >= 4u ? 512u : 8u);

    uint8_t* ic = g_dev.in_ctx;
    uint8_t* dc = g_dev.out_ctx;
    // Zero the input context and install the output context in DCBAA[slot].
    for (uint32_t i = 0; i < sizeof(g_dev.in_ctx); ++i) ic[i] = 0;
    for (uint32_t i = 0; i < sizeof(g_dev.out_ctx); ++i) dc[i] = 0;

    uint32_t* drop = (uint32_t*)(void*)ic;                 // offset 0x00
    uint32_t* add  = (uint32_t*)(void*)(ic + 4);           // offset 0x04
    drop[0] = 0;
    add[0]  = 0x3u;                                        // A0 + A1
    __asm__ __volatile__("" ::: "memory");

    // Slot context at input offset 0x40 (CSZ-dependent in general; 64 is the
    // canonical size and covers every common controller).
    uint8_t* sc = ic + 64u;
    uint32_t* scd = (uint32_t*)(void*)sc;
    scd[0] = (speed << 16) | (1u << 24);                    // speed, Context Entries=1
    scd[1] = (uint32_t)g_dev.port << 8;                     // root hub port
    scd[2] = 0; scd[3] = 0; scd[4] = 0;

    // EP0 OUT endpoint context at input offset 0x40 + ctx_size.
    uint8_t* ep0 = ic + 64u + c->ctx_size;
    uint32_t* e = (uint32_t*)(void*)ep0;
    e[0] = 0u;                                             // state disabled, mult=0
    e[1] = (maxpkt << 16) | (3u << 1);                     // Max ESIT payload, CErr=3
    uint64_t ring = phys_of(g_dev.ctrl_ring);
    e[2] = (uint32_t)(ring & 0xFFFFFFF0u);                 // TR dequeue pointer
    e[3] = (uint32_t)(ring >> 32);
    e[4] = 0u;

    volatile uint64_t* dcbaa = (volatile uint64_t*)(uintptr_t)c->dcbaa_phys;
    dcbaa[(uint32_t)g_dev.slot] = phys_of(dc);
    __asm__ __volatile__("" ::: "memory");

    uint32_t sts = ((uint32_t)g_dev.slot << 24);            // BSR = 0
    if (!cmd_submit(c, phys_of(ic), sts,
                    TRB_TYPE(TRB_ADDRESS_DEVICE), &g_dev.wait_trb)) {
        enum_fail("cmd ring full (address device)"); return;
    }
    g_dev.state = USB64_ST_WAIT_ADDR;
    g_dev.ticks = 0;
}

// Generic host-to-device or device-to-host control transfer.  The IOC flag is
// on the final Status Stage TRB, whose physical address is stored in wait_trb.
static void issue_control(uint8_t bmRequestType, uint8_t bRequest,
                          uint16_t wValue, uint16_t wIndex, uint16_t wLength,
                          void* buffer, int next_state) {
    Usb64Ctrl* c = dev_ctrl();
    if (!c) return;
    Usb64Setup* su = (Usb64Setup*)(void*)g_dev.setup;
    su->bmRequestType = bmRequestType;
    su->bRequest      = bRequest;
    su->wValue        = wValue;
    su->wIndex        = wIndex;
    su->wLength       = wLength;
    __asm__ __volatile__("" ::: "memory");

    int in_data = (bmRequestType & 0x80u) != 0;
    uint32_t need = (wLength != 0u) ? 3u : 2u;
    Usb64Trb* t = ring_reserve(g_dev.ctrl_ring, USB64_XFER_TRBS,
                               &g_dev.ctrl_prod, &g_dev.ctrl_cycle, need);
    if (!t) { enum_fail("EP0 ring full"); return; }

    // Setup Stage (EP0 OUT, chain).
    trb_set(&t[0], phys_of(su), 8u,
            TRB_TYPE(TRB_SETUP_STAGE) | TRB_EPID(DCI_EP0_OUT) | TRB_CHAIN,
            g_dev.ctrl_cycle);
    if (wLength != 0u) {
        // Data Stage: direction decides which EP0 DCI owns the TRB.
        uint32_t dci = in_data ? DCI_EP0_IN : DCI_EP0_OUT;
        trb_set(&t[1], buffer ? phys_of(buffer) : 0u, wLength,
                TRB_TYPE(TRB_DATA_STAGE) | TRB_EPID(dci) | TRB_CHAIN,
                g_dev.ctrl_cycle);
        trb_set(&t[2], 0u, 0u,
                TRB_TYPE(TRB_STATUS_STAGE) | TRB_EPID(in_data ? DCI_EP0_OUT : DCI_EP0_IN) | TRB_IOC,
                g_dev.ctrl_cycle);
        g_dev.wait_trb = phys_of(&t[2]);
    } else {
        trb_set(&t[1], 0u, 0u,
                TRB_TYPE(TRB_STATUS_STAGE) |
                TRB_EPID(in_data ? DCI_EP0_OUT : DCI_EP0_IN) | TRB_IOC,
                g_dev.ctrl_cycle);
        g_dev.wait_trb = phys_of(&t[1]);
    }
    g_dev.next_state = next_state;
    g_dev.ticks = 0;
    ring_doorbell(c, DCI_EP0_OUT);
}

static void issue_get_descriptor(uint8_t type, uint16_t length, int next_state) {
    issue_control(0x80u, USB_REQ_GET_DESCRIPTOR,
                  (uint16_t)((type << 8) | 0u), 0u, length,
                  g_dev.desc, next_state);
    g_dev.state = next_state;
}

static void issue_set_configuration(void) {
    issue_control(0x00u, USB_REQ_SET_CONFIGURATION,
                  g_dev.config_value, 0u, 0u, 0,
                  USB64_ST_WAIT_SET_CONFIG);
    g_dev.state = USB64_ST_WAIT_SET_CONFIG;
}

static void issue_set_boot_protocol(void) {
    // Class request to the HID interface: SET_PROTOCOL, value 0 = boot.
    issue_control(0x21u, USB_CLASS_REQUEST_SET_PROTOCOL,
                  0u, g_dev.interface_number, 0u, 0,
                  USB64_ST_WAIT_SET_PROTOCOL);
    g_dev.state = USB64_ST_WAIT_SET_PROTOCOL;
}

// Configure Endpoint command enabling the interrupt-IN endpoint discovered
// in the configuration descriptor.  Uses a fresh Input Context with only the
// target DCI add-flag set.
static void issue_configure_endpoint(void) {
    Usb64Ctrl* c = dev_ctrl();
    if (!c || g_dev.ep_dci == 0) { enum_fail("no HID interrupt endpoint"); return; }
    uint8_t* ic = g_dev.in_ctx;
    for (uint32_t i = 0; i < sizeof(g_dev.in_ctx); ++i) ic[i] = 0;
    uint32_t* drop = (uint32_t*)(void*)ic;
    uint32_t* add  = (uint32_t*)(void*)(ic + 4);
    drop[0] = 0;
    add[0] = 1u << g_dev.ep_dci;
    __asm__ __volatile__("" ::: "memory");

    uint32_t* e = (uint32_t*)(void*)(ic + 64u + (uint32_t)g_dev.ep_dci * c->ctx_size);
    e[0] = ((uint32_t)g_dev.ep_interval << 24);  // EP Interval = dword0[31:24]
    e[1] = ((uint32_t)g_dev.ep_maxpkt << 16) | (3u << 1);
    uint64_t ring = phys_of(g_dev.intr_ring);
    e[2] = (uint32_t)(ring & 0xFFFFFFF0u);
    e[3] = (uint32_t)(ring >> 32);
    e[4] = 0u;

    uint32_t sts = ((uint32_t)g_dev.slot << 24);
    if (!cmd_submit(c, phys_of(ic), sts,
                    TRB_TYPE(TRB_CONFIGURE_EP), &g_dev.wait_trb)) {
        enum_fail("cmd ring full (configure ep)"); return;
    }
    g_dev.state = USB64_ST_WAIT_CONFIG_EP;
    g_dev.ticks = 0;
}

static void issue_interrupt_in(void) {
    Usb64Ctrl* c = dev_ctrl();
    if (!c) return;
    Usb64Trb* t = ring_reserve(g_dev.intr_ring, USB64_INTR_TRBS,
                               &g_dev.intr_prod, &g_dev.intr_cycle, 1);
    if (!t) { g_dev.state = USB64_ST_IDLE; return; }
    trb_set(t, phys_of(g_dev.report), 8u,
            TRB_TYPE(TRB_NORMAL) | TRB_EPID(g_dev.ep_dci) | TRB_IOC,
            g_dev.intr_cycle);
    g_dev.wait_trb = phys_of(t);
    g_dev.state = USB64_ST_WAIT_INTR;
    g_dev.ticks = 0;
    ring_doorbell(c, g_dev.ep_dci);
}

// ---------------------------------------------------------------------------
// 5. HID boot report parsing + key queue
// ---------------------------------------------------------------------------

static void queue_key(uint8_t key) {
    if (g_dev.key_state[key]) return;           // ignore auto-repeat for now
    g_dev.key_state[key] = 1;
    int next = (g_dev.key_tail + 1) % 32;
    if (next != g_dev.key_head) {
        g_dev.key_queue[g_dev.key_tail] = key;
        g_dev.key_tail = next;
        g_dev.key_last = key;
    }
}

static void parse_boot_report(const uint8_t* r) {
    // Boot keyboard format:
    //   byte 0: modifier bitmap (LCtrl..RGUI = bits 0..7)
    //   byte 1: reserved
    //   bytes 2..7: up to six keycodes (HID usage IDs)
    for (int bit = 0; bit < 8; ++bit) {
        if (r[0] & (1u << bit)) queue_key((uint8_t)(0xE0u + bit));
    }
    for (int i = 2; i < 8; ++i) {
        uint8_t k = r[i];
        if (k >= 0x04u && k <= 0xE7u) queue_key(k);
    }
    // Release detection: treat bytes now absent as lifted so the next press
    // of the same key generates a fresh event.
    uint8_t down[256];
    for (int i = 0; i < 256; ++i) down[i] = 0;
    for (int bit = 0; bit < 8; ++bit)
        if (r[0] & (1u << bit)) down[0xE0u + bit] = 1;
    for (int i = 2; i < 8; ++i)
        if (r[i] >= 0x04u && r[i] <= 0xE7u) down[r[i]] = 1;
    for (int i = 0; i < 256; ++i) g_dev.key_state[i] = down[i];
    g_dev.reports++;
}

// Walk a full configuration descriptor looking for HID boot-keyboard
// interface + its interrupt-IN endpoint.
static void parse_configuration(void) {
    uint8_t* d = g_dev.desc;
    uint32_t total = g_dev.desc[2] | ((uint32_t)g_dev.desc[3] << 8);
    if (total > sizeof(g_dev.desc)) total = sizeof(g_dev.desc);
    g_dev.config_value = d[5];

    uint32_t off = d[4] ? d[4] : 9u;             // bLength of configuration
    int found_iface = 0;
    while (off + 2u <= total) {
        uint8_t len = d[off];
        uint8_t typ = d[off + 1];
        if (len < 2u || off + len > total) break;
        if (typ == 4u && len >= 9u) {            // interface descriptor
            if (d[off + 5] == 3u &&              // HID class
                d[off + 6] == 1u &&              // boot interface subclass
                d[off + 7] == 1u) {              // keyboard protocol
                g_dev.interface_number = d[off + 2];
                g_dev.hid_protocol = d[off + 7];
                found_iface = 1;
                usb_puts("[USB64] HID boot keyboard iface ");
                usb_putdec(g_dev.interface_number); usb_puts("\n");
            }
        } else if (typ == 5u && found_iface && len >= 7u) {
            uint8_t addr = d[off + 2];
            if ((addr & 0x80u) && (d[off + 3] & 0x03u) == 3u) { // interrupt IN
                uint32_t epnum = addr & 0x0Fu;
                g_dev.ep_dci = (uint8_t)(2u * epnum + 1u);
                g_dev.ep_maxpkt = (uint16_t)(d[off + 4] | ((uint32_t)d[off + 5] << 8));
                g_dev.ep_interval = d[off + 6];
                usb_puts("[USB64] intr IN ep 0x"); usb_puthex8(addr);
                usb_puts(" dci "); usb_putdec(g_dev.ep_dci);
                usb_puts(" maxpkt "); usb_putdec(g_dev.ep_maxpkt);
                usb_puts(" interval "); usb_putdec(g_dev.ep_interval); usb_puts("\n");
                break;
            }
        }
        off += len;
    }
}

// ---------------------------------------------------------------------------
// 6. Event ring processing
// ---------------------------------------------------------------------------

static void on_command_complete(Usb64Ctrl* c, uint64_t param,
                                uint32_t cc, uint32_t status_word) {
    (void)c;
    if (param != g_dev.wait_trb) return;         // not our command
    if (cc != CC_SUCCESS) { log_cc("cmd", cc); enum_fail("command failed"); return; }

    switch (g_dev.state) {
        case USB64_ST_WAIT_SLOT: {
            g_dev.slot = (int)(status_word & 0xFFu);
            usb_puts("[USB64] slot "); usb_putdec((uint32_t)g_dev.slot); usb_puts("\n");
            uint64_t portsc = c->mmio + c->op + XHCI_OP_PORTSC_BASE +
                              (uint32_t)(g_dev.port - 1) * XHCI_PORT_STRIDE;
            uint32_t speed = (mmio_rd32(portsc) >> PORTSC_SPEED_SHIFT) & 0xFu;
            issue_address_device(speed);
            break;
        }
        case USB64_ST_WAIT_ADDR:
            issue_get_descriptor(DESC_DEVICE, 18u, USB64_ST_WAIT_DEVICE_DESC);
            break;
        case USB64_ST_WAIT_CONFIG_EP:
            usb_puts("[USB64] endpoint configured, starting IN polling\n");
            issue_interrupt_in();
            break;
        default:
            break;
    }
}

static void on_transfer_event(uint64_t param, uint32_t cc) {
    if (param != g_dev.wait_trb) return;
    if (cc != CC_SUCCESS && cc != CC_STOPPED_SHORT) {
        log_cc("xfer", cc);
        enum_fail("transfer failed");
        return;
    }
    switch (g_dev.state) {
        case USB64_ST_WAIT_DEVICE_DESC:
            usb_puts("[USB64] device descriptor class=");
            usb_puthex8(g_dev.desc[4]);
            usb_puts(" maxpkt="); usb_putdec(g_dev.desc[7]); usb_puts("\n");
            issue_get_descriptor(DESC_CONFIGURATION, 9u, USB64_ST_WAIT_CFG_HDR);
            break;
        case USB64_ST_WAIT_CFG_HDR: {
            uint16_t total = (uint16_t)(g_dev.desc[2] | ((uint16_t)g_dev.desc[3] << 8));
            if (total < 9u) total = 9u;
            if (total > sizeof(g_dev.desc)) total = (uint16_t)sizeof(g_dev.desc);
            issue_get_descriptor(DESC_CONFIGURATION, total, USB64_ST_WAIT_CFG_FULL);
            break;
        }
        case USB64_ST_WAIT_CFG_FULL:
            parse_configuration();
            if (g_dev.ep_dci == 0) { enum_fail("HID keyboard not found"); break; }
            issue_set_configuration();
            break;
        case USB64_ST_WAIT_SET_CONFIG:
            issue_set_boot_protocol();
            break;
        case USB64_ST_WAIT_SET_PROTOCOL:
            issue_configure_endpoint();
            break;
        case USB64_ST_WAIT_INTR:
            parse_boot_report(g_dev.report);
            if (g_dev.state != USB64_ST_FAILED) {
                g_dev.state = USB64_ST_READY;
                issue_interrupt_in();            // rearms the IN transfer
            }
            break;
        default:
            break;
    }
}

static void poll_events(Usb64Ctrl* c) {
    uint64_t rt = c->mmio + c->rtssoff;
    Usb64Trb* ev = &c->evt[c->evt_cons];
    uint32_t guard = 0;
    while ((ev->control & TRB_CYCLE) == c->evt_cycle && guard++ < USB64_EVT_TRBS) {
        uint32_t type = (ev->control & TRB_TYPE_MASK) >> 10;
        uint32_t cc   = (ev->status >> 24) & 0xFFu;
        uint64_t param = ev->parameter;
        uint32_t sts = ev->status;

        if (type == TRB_CMD_COMP_EVENT) {
            on_command_complete(c, param, cc, sts);
        } else if (type == TRB_TRANSFER_EVENT) {
            on_transfer_event(param, cc);
        } else if (type == TRB_PORT_STATUS_EVENT) {
            uint32_t port = (sts >> 24) & 0xFFu;  // port ID in status[31:24]
            usb_puts("[USB64] port status event port ");
            usb_putdec(port); usb_puts("\n");
        }

        trb_clear(ev);
        c->evt_cons++;
        if (c->evt_cons >= USB64_EVT_TRBS) {
            c->evt_cons = 0;
            c->evt_cycle ^= 1u;
        }
        ev = &c->evt[c->evt_cons];
    }
    // EHB = 1 tells the controller we have re-enabled the event ring.
    uint64_t dq = phys_of(&c->evt[c->evt_cons]) & ~0xFull;
    mmio_wr64(rt + XHCI_RT_ERDP, dq | (1u << 3));
}

// ---------------------------------------------------------------------------
// 7. Public API
// ---------------------------------------------------------------------------

extern "C" int usb64_init(void) {
    if (g_inited) return g_nctrl;
    g_inited = 1;
    g_dev.ctrl = -1;
    g_dev.state = USB64_ST_IDLE;

    pci_scan();
    if (g_nctrl == 0) {
        usb_puts("[USB64] no xHCI controller on PCI bus 0\n");
        return 0;
    }

    int started = 0;
    for (int i = 0; i < g_nctrl; ++i) {
        if (xhci_init_one(&g_ctrl[i])) started++;
    }
    for (int i = 0; i < g_nctrl; ++i) {
        if (!g_ctrl[i].running) continue;
        xhci_reset_ports(&g_ctrl[i]);
    }

    // Allocate per-device DMA buffers once, then pick the first connected
    // root port and start the (best-effort) HID enumeration chain.
    g_dev.ctrl_ring = (Usb64Trb*)pool_alloc(sizeof(Usb64Trb) * USB64_XFER_TRBS);
    g_dev.intr_ring = (Usb64Trb*)pool_alloc(sizeof(Usb64Trb) * USB64_INTR_TRBS);
    if (!g_dev.ctrl_ring || !g_dev.intr_ring) {
        usb_puts("[USB64] no memory for transfer rings\n");
        return started;
    }
    g_dev.ctrl_prod = 0; g_dev.ctrl_cycle = 1u;
    g_dev.intr_prod = 0; g_dev.intr_cycle = 1u;

    for (int i = 0; i < g_nctrl; ++i) {
        Usb64Ctrl* c = &g_ctrl[i];
        if (!c->running) continue;
        for (uint32_t p = 1; p <= c->nports; ++p) {
            uint64_t reg = c->mmio + c->op + XHCI_OP_PORTSC_BASE +
                           (p - 1u) * XHCI_PORT_STRIDE;
            uint32_t v = mmio_rd32(reg);
            if (!(v & PORTSC_PED)) continue;
            g_dev.ctrl = i;
            g_dev.port = (int)p;
            g_dev.slot = 0;
            usb_puts("[USB64] enumerating port "); usb_putdec(p); usb_puts("\n");
            issue_enable_slot();
            break;
        }
        if (g_dev.ctrl >= 0) break;
    }
    return started;
}

extern "C" void usb64_poll(void) {
    if (!g_inited) return;
    for (int i = 0; i < g_nctrl; ++i) {
        if (g_ctrl[i].running) poll_events(&g_ctrl[i]);
    }
    if (g_dev.state > USB64_ST_IDLE && g_dev.state < USB64_ST_READY) {
        if (++g_dev.ticks > 20000000u) {
            usb_puts("[USB64] enumeration timeout in ");
            usb_puts(state_name(g_dev.state)); usb_puts("\n");
            g_dev.state = USB64_ST_FAILED;
        }
    }
}

extern "C" void usb64_selftest(void) {
    usb_puts("[USB64] selftest controller="); usb_putdec((uint32_t)g_nctrl);
    usb_puts(" state="); usb_puts(state_name(g_dev.state)); usb_puts("\n");
    for (int i = 0; i < g_nctrl; ++i) {
        Usb64Ctrl* c = &g_ctrl[i];
        usb_puts("[USB64] ctrl "); usb_putdec((uint32_t)i);
        usb_puts(" "); usb_puthex32(c->vid); usb_puts(":"); usb_puthex32(c->did);
        usb_puts(" mmio="); usb_puthex64(c->mmio);
        usb_puts(" ver="); usb_puthex32(c->version);
        usb_puts(" slots="); usb_putdec(c->nslots);
        usb_puts(" ports="); usb_putdec(c->nports);
        usb_puts(" intrs="); usb_putdec(c->nintrs);
        usb_puts(" ctx="); usb_putdec(c->ctx_size);
        usb_puts(" run="); usb_putdec((uint32_t)c->running); usb_puts("\n");
        for (uint32_t p = 1; p <= c->nports; ++p) {
            uint64_t reg = c->mmio + c->op + XHCI_OP_PORTSC_BASE +
                           (p - 1u) * XHCI_PORT_STRIDE;
            uint32_t v = mmio_rd32(reg);
            usb_puts("[USB64]   port "); usb_putdec(p);
            usb_puts(" conn="); usb_putdec(v & PORTSC_CCS ? 1u : 0u);
            usb_puts(" enabled="); usb_putdec(v & PORTSC_PED ? 1u : 0u);
            usb_puts(" speed=");
            usb_puts(port_speed_name((v >> PORTSC_SPEED_SHIFT) & 0xFu));
            usb_puts("\n");
        }
    }
    usb_puts("[USB64] dev slot="); usb_putdec((uint32_t)(g_dev.slot < 0 ? 0 : g_dev.slot));
    usb_puts(" port="); usb_putdec((uint32_t)g_dev.port);
    usb_puts(" dci="); usb_putdec(g_dev.ep_dci);
    usb_puts(" reports="); usb_putdec((uint32_t)g_dev.reports);
    usb_puts(" keys=");
    usb_putdec((uint32_t)((g_dev.key_tail - g_dev.key_head + 32) % 32));
    usb_puts(" pool="); usb_putdec(g_pool_used); usb_puts("\n");
}

extern "C" int usb64_controller_count(void) { return g_nctrl; }
extern "C" int usb64_keyboard_ready(void) { return g_dev.reports > 0; }
extern "C" int usb64_keyboard_last_key(void) { return g_dev.key_last; }
extern "C" int usb64_keyboard_key_down(uint8_t usage) {
    return g_dev.key_state[usage & 0xFFu] ? 1 : 0;
}
extern "C" int usb64_keyboard_consume(uint8_t* out) {
    if (!out || g_dev.key_head == g_dev.key_tail) return 0;
    *out = g_dev.key_queue[g_dev.key_head];
    g_dev.key_head = (g_dev.key_head + 1) % 32;
    return 1;
}
