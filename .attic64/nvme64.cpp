// nvme64.cpp - minimal NVMe over PCIe driver for the x86_64 NexOS kernel.
//
// Design goals, in the order that mattered:
//   * Completely self-contained.  COM1 output, PCI config space, port I/O,
//     MMIO and delays are all private static helpers here; no calls into
//     kernel64.cpp's static functions (those have internal linkage anyway).
//   * No interrupts.  The 64-bit kernel never executes STI, so every command
//     is completed by polling the CQE phase bit.  A doorbell write is always
//     preceded by mfence so the SQE is visible before the controller sees it.
//   * Identity-mapped MMIO.  switch32to64.asm builds 8 x 1 GiB identity
//     pages, so a BAR0 below 8 GiB can be used directly as a virtual address.
//
// Specification references for the magic numbers below (NVM Express spec):
//   PCI config 0x04 Command, 0x08 Class Code, 0x10 BAR0 (PCIe spec).
//   Controller registers: CAP 0x00, VS 0x08, CCC 0x14, CSTS 0x1C,
//     AQA 0x24, ASQ 0x28, ACQ 0x30, doorbells start at 0x1000
//     (NVMe spec figures 3/4/5, section 2).
//   Admin opcodes: Create IOCQ 0x04, Create IOSQ 0x05, Identify 0x06
//     (NVMe spec section 5).  I/O opcodes: Write 0x01, Read 0x02.
//   SQE is 64 bytes / CQE is 16 bytes (CCC.IOSQES=6, CCC.IOCQES=4).

#include "nvme64.h"
#include <stdint.h>

// ---------------------------------------------------------------------------
// Tunables / spec constants
// ---------------------------------------------------------------------------
#define NVME64_MAX_CTRLRS   1       // 64-bit kernel .bss is capped at HEAP_START (0x800000);
                                    // each controller costs ~30 KiB of page-aligned static
                                    // buffers.  read/write already target controller 0.
#define NVME64_QSIZE        16      // queue depth, must be a power of two
#define NVME64_PAGE         4096u   // we force CCC.MPS=0 => 4 KiB pages
#define NVME64_TIMEOUT_SPIN 40000000u

// PCI configuration space (type-1 through 0xCF8/0xCFC)
#define PCI_CFG_COMMAND     0x04
#define PCI_CFG_CLASSCODE   0x08
#define PCI_CFG_BAR0        0x10
#define PCI_CLASS_NVME      0x010802u  // base 0x01, sub 0x08, prog-if 0x02
#define PCI_CMD_MEM_MASTER  0x0006u    // bit1 memory space | bit2 bus master

// NVMe controller register offsets
#define NVME_CAP            0x00    // 64-bit capabilities
#define NVME_VS             0x08    // version
#define NVME_CCC            0x14    // controller configuration
#define NVME_CSTS           0x1C    // controller status
#define NVME_AQA            0x24    // admin queue attributes
#define NVME_ASQ            0x28    // admin submission queue base (64-bit)
#define NVME_ACQ            0x30    // admin completion queue base (64-bit)
#define NVME_DB_BASE        0x1000

// CCC bit fields (NVMe spec figure 75)
#define CCC_EN              (1u << 0)
#define CCC_MPS_SHIFT       7       // bits 10:7; 0 => 4 KiB host pages
#define CCC_SHN_NORMAL      (1u << 14) // bits 15:14
#define CCC_IOSQES_64B      (6u << 16) // bits 19:16, log2(64)=6
#define CCC_IOCQES_16B      (4u << 20) // bits 23:20, log2(16)=4
#define CCC_ENABLE_VALUE    (CCC_EN | CCC_IOSQES_64B | CCC_IOCQES_16B)
#define CCC_SHUTDOWN_VALUE  (CCC_EN | CCC_SHN_NORMAL | CCC_IOSQES_64B | CCC_IOCQES_16B)

// CSTS bits (NVMe spec figure 76)
#define CSTS_RDY            (1u << 0)
#define CSTS_SHST_SHIFT     2       // bits 3:2, 2b10 = shutdown complete

// Admin/IO opcodes (NVMe spec section 5)
#define OP_ADMIN_CREATE_CQ  0x04
#define OP_ADMIN_CREATE_SQ  0x05
#define OP_ADMIN_IDENTIFY   0x06
#define OP_IO_WRITE         0x01
#define OP_IO_READ          0x02

// CQE (16 bytes) field positions inside DW3 -- NVMe spec figure 11 / QEMU's
// NvmeCqe: DW0=command-specific result, DW1=reserved,
// DW2=SQ head[15:0]|SQID[31:16], DW3=CID[15:0]|Status[31:16].
// Phase Tag is DW3 bit16; the status code is the 15-bit field at DW3 bits
// 31:17 (QEMU writes (status << 1) | phase into the status halfword).
#define NVME_CQE_PHASE_SHIFT    16
#define NVME_CQE_STATUS_SHIFT   17

// ---------------------------------------------------------------------------
// Private port I/O and MMIO access (AT&T inline assembly, -m64)
// ---------------------------------------------------------------------------
static inline void nvme_outb(uint16_t port, uint8_t val){
    __asm__ __volatile__("outb %0,%1" :: "a"(val), "Nd"(port));
}
static inline void nvme_outl(uint16_t port, uint32_t val){
    __asm__ __volatile__("outl %0,%1" :: "a"(val), "Nd"(port));
}
static inline uint8_t nvme_inb(uint16_t port){
    uint8_t v;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline uint32_t nvme_inl(uint16_t port){
    uint32_t v;
    __asm__ __volatile__("inl %1,%0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void nvme_fence(void){ __asm__ __volatile__("mfence" ::: "memory"); }
static inline void nvme_pause(void){ __asm__ __volatile__("pause"); }

// Approximate microsecond delay.  No calibrated TSC is needed: the controller
// ready timeout below is generous and the UART THRE wait is bounded.
static void nvme_udelay(uint32_t us){
    while (us--){
        for (volatile uint32_t i = 0; i < 128; i++) nvme_pause();
    }
}

static inline uint32_t mmio_rd32(volatile uint8_t *base, uint32_t off){
    return *(volatile uint32_t *)(base + off);
}
static inline void mmio_wr32(volatile uint8_t *base, uint32_t off, uint32_t val){
    *(volatile uint32_t *)(base + off) = val;
}
static inline uint64_t mmio_rd64(volatile uint8_t *base, uint32_t off){
    uint64_t lo = mmio_rd32(base, off);
    uint64_t hi = mmio_rd32(base, off + 4);
    return lo | (hi << 32);
}
static inline void mmio_wr64(volatile uint8_t *base, uint32_t off, uint64_t val){
    mmio_wr32(base, off, (uint32_t)val);
    mmio_wr32(base, off + 4, (uint32_t)(val >> 32));
}

static uint32_t pci_rd32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg){
    nvme_outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
                     ((uint32_t)fn << 8) | (uint32_t)(reg & 0xFC));
    return nvme_inl(0xCFC);
}
static void pci_wr32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg, uint32_t val){
    nvme_outl(0xCF8, 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
                     ((uint32_t)fn << 8) | (uint32_t)(reg & 0xFC));
    nvme_outl(0xCFC, val);
}

// ---------------------------------------------------------------------------
// Self-contained COM1 (0x3F8) logging.  The kernel also writes to this port;
// a few interleaved boot characters are harmless, but everything printed here
// is prefixed with "[NVMe]" so it can be picked out of a serial capture.
// ---------------------------------------------------------------------------
static void nvme_putc(char c){
    // Wait for transmit-holding-register empty (LTSR bit 5) with a bound.
    for (uint32_t i = 0; i < 200000u; i++){
        if (nvme_inb(0x3FD) & 0x20u) break;
        nvme_pause();
    }
    nvme_outb(0x3F8, (uint8_t)c);
}
static void nvme_puts(const char *s){
    if (!s) return;
    while (*s) nvme_putc(*s++);
}
static void nvme_puthex(uint64_t v, int nibbles){
    static const char hx[] = "0123456789ABCDEF";
    char t[18]; int p = 0;
    t[p++] = '0'; t[p++] = 'x';
    if (nibbles <= 0 || nibbles > 16) nibbles = 16;
    for (int i = (nibbles - 1) * 4; i >= 0; i -= 4)
        t[p++] = hx[(v >> i) & 0xF];
    t[p] = 0;
    nvme_puts(t);
}
static void nvme_putdec(uint64_t v){
    char t[24]; int p = 0;
    if (v == 0) t[p++] = '0';
    else {
        char b[20]; int n = 0;
        while (v > 0 && n < 20){ b[n++] = (char)('0' + (v % 10)); v /= 10; }
        while (n > 0) t[p++] = b[--n];
    }
    t[p] = 0;
    nvme_puts(t);
}

// ---------------------------------------------------------------------------
// Queue structures
// ---------------------------------------------------------------------------
struct NvmeCqe { uint32_t d[4]; };   // 16-byte completion queue entry

struct NvmeQueue {
    uint8_t  *sq;                   // virtual == physical (identity map)
    uint8_t  *cq;
    uint32_t sq_doorbell;           // offset from BAR0
    uint32_t cq_doorbell;
    uint16_t tail;                  // monotonically increasing SQ tail
    uint16_t head;                  // monotonically increasing CQ head
    uint16_t phase;                 // expected CQE phase (1 on reset)
    uint16_t next_cid;
};

// All queue/PRP buffers are statically allocated and page aligned.  No heap,
// no page allocator, hence no dependency on kernel64.cpp's PMM.
struct NvmeBuffers {
    alignas(NVME64_PAGE) uint8_t asq[NVME64_QSIZE * 64];
    alignas(NVME64_PAGE) uint8_t acq[NVME64_QSIZE * 16];
    alignas(NVME64_PAGE) uint8_t iosq[NVME64_QSIZE * 64];
    alignas(NVME64_PAGE) uint8_t iocq[NVME64_QSIZE * 16];
    alignas(NVME64_PAGE) uint8_t identify[NVME64_PAGE];
    alignas(NVME64_PAGE) uint64_t prp_list[NVME64_PAGE / 8]; // up to 512 pages
    alignas(NVME64_PAGE) uint8_t testbuf[NVME64_PAGE];
};

struct NvmeController {
    uint8_t  bus, dev, fn;
    uint32_t bdf;
    volatile uint8_t *mmio;
    uint32_t version;               // raw VS register
    uint32_t db_stride;             // CAP.DSTRD: 4 << DSTRD bytes
    uint64_t nsze;                  // namespace size in logical blocks
    uint32_t block_size;            // bytes per logical block
    uint32_t last_status;           // last nonzero NVMe completion status
    uint8_t  nsid;                  // namespace used by read/write
    uint8_t  ready;
    NvmeQueue admin;
    NvmeQueue io;
};

static NvmeBuffers   g_nvme_buf[NVME64_MAX_CTRLRS];
static NvmeController g_nvme_ctrl[NVME64_MAX_CTRLRS];
static int            g_nvme_count = -1;   // -1 = not probed yet

// ---------------------------------------------------------------------------
// SQE construction.  Fields follow NVMe spec figure 10 (64-byte SQE):
//   DW0 opcode[7:0] / CID[31:16], DW1 NSID, DW2-3 MPTR, DW4-7 PRP1/PRP2,
//   DW8-13 CDW10..CDW15.
// ---------------------------------------------------------------------------
static void nvme_build_sqe(uint8_t *sqe, uint8_t opcode, uint16_t cid,
                           uint32_t nsid, uint64_t prp1, uint64_t prp2,
                           uint32_t cdw10, uint32_t cdw11, uint32_t cdw12){
    uint32_t *d = (uint32_t *)sqe;
    for (int i = 0; i < 16; i++) d[i] = 0;
    d[0]  = ((uint32_t)cid << 16) | opcode;
    d[1]  = nsid;
    // d[2], d[3] = MPTR = 0 (no metadata)
    d[4]  = (uint32_t)prp1;
    d[5]  = (uint32_t)(prp1 >> 32);
    d[6]  = (uint32_t)prp2;
    d[7]  = (uint32_t)(prp2 >> 32);
    d[8]  = cdw10;
    d[9]  = cdw11;
    d[10] = cdw12;
}

// Submit one command to 'q' and wait for its completion by polling the CQE
// phase bit.  Commands are strictly serialised (one outstanding per queue),
// so a CID check is enough to reject stale/mismatched completions.
// Returns 0 on success, -3 CID mismatch, -4 status error, -6 timeout,
// -7 queue full.
static int nvme_submit(NvmeController *c, NvmeQueue &q, uint8_t opcode,
                       uint32_t nsid, uint64_t prp1, uint64_t prp2,
                       uint32_t cdw10, uint32_t cdw11, uint32_t cdw12,
                       NvmeCqe *out){
    if (q.tail - q.head >= NVME64_QSIZE) return -7;

    uint16_t cid = q.next_cid++;
    if (q.next_cid == 0) q.next_cid = 1;

    uint8_t *sqe = q.sq + (uint32_t)(q.tail & (NVME64_QSIZE - 1)) * 64;
    nvme_build_sqe(sqe, opcode, cid, nsid, prp1, prp2, cdw10, cdw11, cdw12);
    q.tail++;
    nvme_fence();                                     // SQE before doorbell
    mmio_wr32(c->mmio, q.sq_doorbell, q.tail);

#ifdef NVME64_DEBUG
    {
        const uint32_t *d = (const uint32_t *)sqe;
        nvme_puts("[NVMe] submit op="); nvme_puthex(opcode, 2);
        nvme_puts(" cid="); nvme_putdec(cid);
        nvme_puts(" nsid="); nvme_putdec(nsid);
        nvme_puts(" q="); nvme_putdec(q.sq_doorbell);
        nvme_puts(" tail="); nvme_putdec(q.tail);
        nvme_putc('\n');
        nvme_puts("[NVMe] SQE:");
        for (int i = 0; i < 16; i++){
            nvme_putc(' '); nvme_puthex(d[i], 8);
        }
        nvme_putc('\n');
    }
#endif

    volatile NvmeCqe *cqe = (volatile NvmeCqe *)
        (q.cq + (uint32_t)(q.head & (NVME64_QSIZE - 1)) * 16);
    for (uint32_t spin = 0; spin < NVME64_TIMEOUT_SPIN; spin++){
        uint32_t d3 = cqe->d[3];                      // volatile read
        // Phase Tag lives in DW3 bit16, not bit0.  Firmware initializes the
        // CQ memory to 0 and flips this bit to 1 on the first completion,
        // which is why q.phase starts at 1.
        if (((d3 >> NVME_CQE_PHASE_SHIFT) & 1u) == q.phase){
            NvmeCqe tmp;
            tmp.d[0] = cqe->d[0]; tmp.d[1] = cqe->d[1];
            tmp.d[2] = cqe->d[2]; tmp.d[3] = cqe->d[3];
            // CID is DW3[15:0] (DW0 is the command-specific result).
            uint16_t got_cid = (uint16_t)(tmp.d[3] & 0xFFFFu);
            // Status code is the 15-bit field in DW3[31:17] (SCT:SC).
            uint32_t status = (tmp.d[3] >> NVME_CQE_STATUS_SHIFT) & 0x7FFFu;

#ifdef NVME64_DEBUG
            nvme_puts("[NVMe] CQE:");
            for (int i = 0; i < 4; i++){
                nvme_putc(' '); nvme_puthex(tmp.d[i], 8);
            }
            nvme_puts(" cid="); nvme_putdec(got_cid);
            nvme_puts(" want="); nvme_putdec(cid);
            nvme_puts(" status="); nvme_puthex(status, 4);
            nvme_puts(" head="); nvme_putdec(q.head);
            nvme_puts(" tail="); nvme_putdec(q.tail);
            nvme_putc('\n');
#endif

            q.head++;
            if ((q.head & (NVME64_QSIZE - 1)) == 0) q.phase ^= 1;
            nvme_fence();                             // CQE read before DB
            mmio_wr32(c->mmio, q.cq_doorbell, q.head);

            if (got_cid != cid) return -3;
            if (status != 0){ c->last_status = status; return -4; }
            c->last_status = 0;
            if (out) *out = tmp;
            return 0;
        }
        if ((spin & 0x3FFu) == 0) nvme_udelay(1);
        nvme_pause();
    }
#ifdef NVME64_DEBUG
    nvme_puts("[NVMe] submit timeout op="); nvme_puthex(opcode, 2);
    nvme_puts(" cid="); nvme_putdec(cid);
    nvme_puts(" d3="); nvme_puthex(cqe->d[3], 8);
    nvme_puts(" phase="); nvme_putdec(q.phase);
    nvme_putc('\n');
#endif
    return -6;
}

// ---------------------------------------------------------------------------
// Controller bring-up.  Order follows NVMe spec section 7.6.1:
//   shutdown if RDY, clear EN and wait RDY=0, program AQA/ASQ/ACQ,
//   set CCC.EN and wait RDY=1.
// ---------------------------------------------------------------------------
static bool nvme_start_controller(NvmeController *c, NvmeBuffers *b){
    volatile uint8_t *mmio = c->mmio;

    uint64_t cap = mmio_rd64(mmio, NVME_CAP);
    c->version = mmio_rd32(mmio, NVME_VS);
    c->db_stride = 4u << ((uint32_t)(cap >> 32) & 0xFu); // CAP.DSTRD bits 35:32

    // Graceful shutdown only makes sense if the controller is currently ready.
    if (mmio_rd32(mmio, NVME_CSTS) & CSTS_RDY){
        mmio_wr32(mmio, NVME_CCC, CCC_SHUTDOWN_VALUE);
        for (uint32_t i = 0; i < 2000; i++){
            if (((mmio_rd32(mmio, NVME_CSTS) >> CSTS_SHST_SHIFT) & 3u) == 2) break;
            nvme_udelay(500);
        }
    }
    // Disable, then wait for RDY=0.
    mmio_wr32(mmio, NVME_CCC, 0);
    for (uint32_t i = 0; i < 2000; i++){
        if (!(mmio_rd32(mmio, NVME_CSTS) & CSTS_RDY)) break;
        nvme_udelay(500);
    }
    if (mmio_rd32(mmio, NVME_CSTS) & CSTS_RDY){
        nvme_puts("[NVMe] disable timeout\n");
        return false;
    }

    // AQA: ASQS[11:0] and ACQS[27:16] hold queue size minus one.
    uint32_t qsz_minus_1 = NVME64_QSIZE - 1;
    mmio_wr32(mmio, NVME_AQA, (qsz_minus_1 << 16) | qsz_minus_1);
    mmio_wr64(mmio, NVME_ASQ, (uint64_t)(uintptr_t)b->asq);
    mmio_wr64(mmio, NVME_ACQ, (uint64_t)(uintptr_t)b->acq);
    nvme_fence();                   // queue setup must land before CCC.EN

#ifdef NVME64_DEBUG
    nvme_puts("[NVMe] CAP="); nvme_puthex(cap, 16);
    nvme_puts(" VS="); nvme_puthex(c->version, 8);
    nvme_puts(" stride="); nvme_putdec(c->db_stride);
    nvme_putc('\n');
    nvme_puts("[NVMe] AQA="); nvme_puthex(mmio_rd32(mmio, NVME_AQA), 8);
    nvme_puts(" ASQ="); nvme_puthex(mmio_rd64(mmio, NVME_ASQ), 16);
    nvme_puts(" ACQ="); nvme_puthex(mmio_rd64(mmio, NVME_ACQ), 16);
    nvme_putc('\n');
    nvme_puts("[NVMe] asq="); nvme_puthex((uint64_t)(uintptr_t)b->asq, 16);
    nvme_puts(" acq="); nvme_puthex((uint64_t)(uintptr_t)b->acq, 16);
    nvme_puts(" CSTS="); nvme_puthex(mmio_rd32(mmio, NVME_CSTS), 8);
    nvme_putc('\n');
#endif

    // Admin queues are QID 0: SQ doorbell at 0x1000, CQ at 0x1000+stride.
    c->admin.sq = b->asq; c->admin.cq = b->acq;
    c->admin.sq_doorbell = NVME_DB_BASE;
    c->admin.cq_doorbell = NVME_DB_BASE + c->db_stride;
    c->admin.tail = c->admin.head = 0;
    c->admin.phase = 1;             // firmware sets phase=1 in fresh CQEs
    c->admin.next_cid = 1;

    // Enable with 4 KiB host pages (MPS=0), 64-byte IOSQEs, 16-byte IOCQEs.
    mmio_wr32(mmio, NVME_CCC, CCC_ENABLE_VALUE);
    for (uint32_t i = 0; i < 2000; i++){
        if (mmio_rd32(mmio, NVME_CSTS) & CSTS_RDY) break;
        nvme_udelay(500);
    }
    if (!(mmio_rd32(mmio, NVME_CSTS) & CSTS_RDY)){
        nvme_puts("[NVMe] ready timeout\n");
        return false;
    }
#ifdef NVME64_DEBUG
    nvme_puts("[NVMe] ready CCC="); nvme_puthex(mmio_rd32(mmio, NVME_CCC), 8);
    nvme_puts(" CSTS="); nvme_puthex(mmio_rd32(mmio, NVME_CSTS), 8);
    nvme_putc('\n');
#endif
    return true;
}

// Identify (admin opcode 0x06): CDW10 = CNS (1 = controller, 0 = namespace).
// The 4096-byte Identify Controller / Namespace payload lands in b->identify.
static int nvme_identify(NvmeController *c, uint32_t nsid, uint32_t cns){
    NvmeBuffers *b = &g_nvme_buf[c - g_nvme_ctrl];
    return nvme_submit(c, c->admin, OP_ADMIN_IDENTIFY, nsid,
                       (uint64_t)(uintptr_t)b->identify, 0,
                       cns, 0, 0, 0);
}

// Create I/O CQ (opcode 0x04) and I/O SQ (opcode 0x05) with QID 1.
// CDW11 bit0 PC=1 means physically contiguous; CDW11[31:16] of Create SQ
// names CQID=1.  IEN stays 0 because we poll, not interrupt.
static bool nvme_create_io_queues(NvmeController *c, NvmeBuffers *b){
    uint32_t qcfg = 1u | ((NVME64_QSIZE - 1u) << 16); // QID=1, QSIZE-1
    NvmeCqe cqe;
    int r = nvme_submit(c, c->admin, OP_ADMIN_CREATE_CQ, 0,
                        (uint64_t)(uintptr_t)b->iocq, 0, qcfg, 1u, 0, &cqe);
    if (r != 0) return false;
    r = nvme_submit(c, c->admin, OP_ADMIN_CREATE_SQ, 0,
                    (uint64_t)(uintptr_t)b->iosq, 0, qcfg,
                    (1u << 16) | 1u, 0, &cqe);        // PC=1, CQID=1
    if (r != 0) return false;

    // I/O queue 1 doorbells: SQ at 0x1000+2*stride, CQ at 0x1000+3*stride.
    c->io.sq = b->iosq; c->io.cq = b->iocq;
    c->io.sq_doorbell = NVME_DB_BASE + 2u * c->db_stride;
    c->io.cq_doorbell = NVME_DB_BASE + 3u * c->db_stride;
    c->io.tail = c->io.head = 0;
    c->io.phase = 1;
    c->io.next_cid = 1;
    return true;
}

// Figure out namespace geometry from the Identify Namespace payload:
//   NSZE @0x00 (8B), NLBAF @0x19, FLBAS @0x1A (low 4 bits = selected LBAF),
//   LBAF0..15 @0x20 + 4*i; LBA data size = 1 << LBAF[23:16].
static void nvme_parse_namespace(NvmeController *c, NvmeBuffers *b){
    uint8_t *id = b->identify;
    c->nsze = *(uint64_t *)(void *)id;
    uint8_t nlba = id[0x19];
    uint8_t flba = (uint8_t)(id[0x1A] & 0x0Fu);
    uint32_t lbaf = 0;
    if (flba < nlba && nlba != 0)
        lbaf = *(uint32_t *)(void *)(id + 0x20 + 4u * flba);
    uint32_t bs = 1u << ((lbaf >> 16) & 0xFFu);
    if (bs < 512 || bs > 65536) bs = 512;             // sane fallback
    c->block_size = bs;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
extern "C" int nvme64_init(void){
    if (g_nvme_count >= 0) return g_nvme_count;
    g_nvme_count = 0;

    nvme_puts("[NVMe] scan PCI bus 0 (class 010802h)\n");
    for (uint8_t dev = 0; dev < 32 && g_nvme_count < NVME64_MAX_CTRLRS; dev++){
        for (uint8_t fn = 0; fn < 8 && g_nvme_count < NVME64_MAX_CTRLRS; fn++){
            uint32_t vid = pci_rd32(0, dev, fn, 0x00);
            if ((vid & 0xFFFFu) == 0xFFFFu) continue;   // no function here
            uint32_t cc = pci_rd32(0, dev, fn, PCI_CFG_CLASSCODE);
            // Config 0x08..0x0B = Revision(08) ProgIF(09) SubClass(0A) BaseClass(0B).
            // Shift off Revision so the 24-bit value is Base<<16|Sub<<8|ProgIF.
            if (((cc >> 8) & 0x00FFFFFFu) != PCI_CLASS_NVME) continue;

            uint32_t bar0lo = pci_rd32(0, dev, fn, PCI_CFG_BAR0);
            if (bar0lo & 1u){                           // I/O BAR: not NVMe MMIO
                nvme_puts("[NVMe] BAR0 is I/O space, skip\n");
                continue;
            }
            uint64_t bar = (uint64_t)(bar0lo & 0xFFFFFFF0u);
            if ((bar0lo & 0x6u) == 0x4u){               // 64-bit BAR: BAR1 holds hi
                uint32_t bar0hi = pci_rd32(0, dev, fn, PCI_CFG_BAR0 + 4);
                bar |= (uint64_t)bar0hi << 32;
            }
            // Long-mode identity map is 0..8 GiB; anything above is unusable.
            if (bar >= 0x200000000ull){
                nvme_puts("[NVMe] BAR0 above identity map, skip\n");
                continue;
            }

            // Memory space + bus mastering (PCI Command register bit1/bit2).
            uint32_t cmd = pci_rd32(0, dev, fn, PCI_CFG_COMMAND);
            pci_wr32(0, dev, fn, PCI_CFG_COMMAND,
                     (cmd & 0x0000FFFFu) | PCI_CMD_MEM_MASTER);

            int idx = g_nvme_count;
            NvmeController *c = &g_nvme_ctrl[idx];
            NvmeBuffers *b = &g_nvme_buf[idx];
            c->bus = 0; c->dev = dev; c->fn = fn; // bus 0 only
            c->bdf = ((uint32_t)dev << 8) | ((uint32_t)fn << 4);
            c->mmio = (volatile uint8_t *)(uintptr_t)bar;
            c->nsze = 0; c->block_size = 512; c->last_status = 0;
            c->nsid = 0; c->ready = 0;

            nvme_puts("[NVMe] found 00:");
            nvme_puthex(dev, 2); nvme_putc(':'); nvme_puthex(fn, 1);
            nvme_puts(" BAR0="); nvme_puthex(bar, 16); nvme_putc('\n');

            if (!nvme_start_controller(c, b)) continue;
            int idrc = nvme_identify(c, 0, 1);          // CNS=1: controller
            if (idrc != 0){
                nvme_puts("[NVMe] Identify Controller failed\n");
#ifdef NVME64_DEBUG
                nvme_puts("[NVMe] identify rc="); nvme_putdec((uint32_t)idrc);
                nvme_puts(" status="); nvme_puthex(c->last_status, 4);
                nvme_putc('\n');
#endif
                continue;
            }
            // Namespace ID 1 is the common case; try a few IDs on odd
            // controllers before giving up on the geometry.
            bool ns_ok = false;
            for (uint32_t nsid = 1; nsid <= 8; nsid++){
                if (nvme_identify(c, nsid, 0) == 0){   // CNS=0: namespace
                    c->nsid = (uint8_t)nsid;
                    nvme_parse_namespace(c, b);
                    ns_ok = true;
                    break;
                }
            }
            if (!ns_ok){
                nvme_puts("[NVMe] no Identify Namespace reply\n");
                continue;
            }
            if (!nvme_create_io_queues(c, b)){
                nvme_puts("[NVMe] create I/O queues failed\n");
                continue;
            }
            c->ready = 1;
            g_nvme_count++;
            nvme_puts("[NVMe] controller ready, nsze=");
            nvme_putdec(c->nsze);
            nvme_puts(" block=");
            nvme_putdec(c->block_size);
            nvme_putc('\n');
        }
    }
    nvme_puts("[NVMe] init count=");
    nvme_putdec((uint32_t)g_nvme_count);
    nvme_putc('\n');
    return g_nvme_count;
}

// Common I/O path.  PRP1 always points to the first page of the buffer; when
// the transfer crosses a page boundary PRP2 points to a list of the remaining
// page addresses (see NVMe spec section 4.4, Physical Region Page).
static int nvme64_io(uint8_t opcode, uint64_t lba, void *buf, uint32_t n){
    if (g_nvme_count <= 0 || !buf || n == 0) return -1;
    NvmeController *c = &g_nvme_ctrl[0];
    NvmeBuffers *b = &g_nvme_buf[0];
    if (!c->ready || c->nsid == 0) return -1;

    uint64_t bytes = (uint64_t)n * c->block_size;
    if (bytes == 0 || bytes > (uint64_t)(NVME64_PAGE / 8) * NVME64_PAGE)
        return -5;                                   // > 512 PRP entries
    uintptr_t p = (uintptr_t)buf;
    uint64_t prp1 = (uint64_t)p;
    uint64_t prp2 = 0;
    if (bytes > NVME64_PAGE){
        if (p & (NVME64_PAGE - 1)) return -2;        // PRP list needs aligned buf
        uint32_t pages = (uint32_t)((bytes + NVME64_PAGE - 1) / NVME64_PAGE);
        for (uint32_t i = 1; i < pages; i++)
            b->prp_list[i - 1] = prp1 + (uint64_t)i * NVME64_PAGE;
        prp2 = (uint64_t)(uintptr_t)b->prp_list;
    }

    // Read/Write: CDW10/11 = 64-bit LBA, CDW12 = number of blocks minus one.
    return nvme_submit(c, c->io, opcode, c->nsid, prp1, prp2,
                       (uint32_t)lba, (uint32_t)(lba >> 32), n - 1, 0);
}

extern "C" int nvme64_read(uint64_t lba, void *buf, uint32_t n){
    return nvme64_io(OP_IO_READ, lba, buf, n);
}
extern "C" int nvme64_write(uint64_t lba, const void *buf, uint32_t n){
    return nvme64_io(OP_IO_WRITE, lba, (void *)buf, n);
}

extern "C" void nvme64_selftest(void){
    nvme_puts("[NVMe] ---- selftest ----\n");
    nvme64_init();
    if (g_nvme_count <= 0){
        nvme_puts("[NVMe] no controller (normal in QEMU without -drive nvme)\n");
        return;
    }
    for (int i = 0; i < g_nvme_count; i++){
        NvmeController *c = &g_nvme_ctrl[i];
        NvmeBuffers *b = &g_nvme_buf[i];
        if (!c->ready) continue;

        uint32_t vs = c->version;                     // VS: major/minor/tertiary
        nvme_puts("[NVMe] ctrl"); nvme_putdec((uint32_t)i);
        nvme_puts(" BDF=00:"); nvme_puthex(c->dev, 2);
        nvme_putc(':'); nvme_puthex(c->fn, 1);
        nvme_puts(" BAR0="); nvme_puthex((uint64_t)(uintptr_t)c->mmio, 16);
        nvme_puts(" VS="); nvme_putdec((vs >> 16) & 0xFF);
        nvme_putc('.'); nvme_putdec((vs >> 8) & 0xFF);
        nvme_putc('.'); nvme_putdec(vs & 0xFF);
        nvme_putc('\n');
        nvme_puts("[NVMe] NSID="); nvme_putdec(c->nsid);
        nvme_puts(" NSZE="); nvme_putdec(c->nsze);
        nvme_puts(" block="); nvme_putdec(c->block_size);
        nvme_putc('\n');

        // Use the LAST logical block for the round trip so a boot-time sanity
        // check cannot destroy the MBR/GPT at LBA 0 on a real disk.
        uint64_t lba = c->nsze > 1 ? c->nsze - 1 : 0;
        uint8_t *t = b->testbuf;
        for (uint32_t k = 0; k < c->block_size && k < NVME64_PAGE; k++)
            t[k] = (uint8_t)(0xA5u ^ (uint8_t)(k * 31u));
        int wr = nvme64_write(lba, t, 1);
        for (uint32_t k = 0; k < NVME64_PAGE; k++) t[k] = 0;
        int rd = nvme64_read(lba, t, 1);
        bool same = true;
        for (uint32_t k = 0; k < c->block_size && k < NVME64_PAGE; k++){
            if (t[k] != (uint8_t)(0xA5u ^ (uint8_t)(k * 31u))){ same = false; break; }
        }
        nvme_puts("[NVMe] LBA="); nvme_putdec(lba);
        nvme_puts(" write="); nvme_putdec((uint32_t)wr);
        nvme_puts(" read="); nvme_putdec((uint32_t)rd);
        nvme_puts(" data="); nvme_puts(same ? "PASS" : "FAIL");
        if (c->last_status){
            nvme_puts(" status="); nvme_puthex(c->last_status, 4);
        }
        nvme_putc('\n');
        // Show the first bytes actually returned by the DMA read so a
        // successful transfer is visible even when the backing store is 0.
        nvme_puts("[NVMe] read[0..7]=");
        for (uint32_t k = 0; k < 8; k++){
            nvme_puthex(t[k], 2); nvme_putc(' ');
        }
        nvme_putc('\n');
    }
    nvme_puts("[NVMe] ---- selftest done ----\n");
}
