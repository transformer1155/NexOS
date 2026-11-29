// =====================================================================
//  lx_boot.h  -  Linux bzImage parsing + boot_params zeropage construction
// ---------------------------------------------------------------------
//  AUTHORITATIVE SOURCES
//    Linux Documentation/x86/boot.rst        ("THE REAL-MODE KERNEL HEADER",
//                                             "THE ZERO PAGE",
//                                             "64-bit BOOT PROTOCOL")
//    Linux arch/x86/include/asm/bootparam.h  (struct boot_params)
//
//  WHY THIS IS A HEADER
//    Two very different consumers need byte-identical results:
//      1. the freestanding 64-bit kernel (kernel64.cpp), which has no libc
//         and must not link another translation unit, and
//      2. a host-side unit test (svm/test_lx_boot.cpp) that pins every
//         offset against the static_assert'ed structs in svm_boot_params.h.
//    Keeping the logic `static inline` in a header gives both the same code
//    with no duplicate source of truth.
//
//  NO EXECUTABLE VM LOGIC.  Nothing here runs guest code; it only fills
//  ordinary memory and reads a boot header.
// =====================================================================
#ifndef NEXOS_SVM_LX_BOOT_H
#define NEXOS_SVM_LX_BOOT_H

#include <stdint.h>

// ---- bzImage boot-sector / setup-header offsets (file-relative) -------
#define LX_OFF_BOOT_FLAG        0x1FEu   // 0xAA55
#define LX_OFF_SETUP_SECTS      0x1F1u   // u8  ; 0 means 4
#define LX_HDR_COPY_OFF         0x1F1u   // setup_header copy starts here
#define LX_HDR_COPY_LEN         123u     // sizeof(struct setup_header)
#define LX_OFF_HEADER           0x202u   // "HdrS" (0x53726448)
#define LX_OFF_VERSION          0x206u   // u16 ; 0x020F == 2.15
#define LX_OFF_TYPE_OF_LOADER   0x210u   // u8
#define LX_OFF_LOADFLAGS        0x211u   // u8
#define LX_OFF_CODE32_START     0x214u   // u32
#define LX_OFF_CMDLINE_PTR      0x228u   // u32
#define LX_OFF_KERNEL_ALIGN     0x230u   // u32
#define LX_OFF_RELOCATABLE      0x234u   // u8
#define LX_OFF_MIN_ALIGN        0x235u   // u8 (power of two)
#define LX_OFF_XLOADFLAGS       0x236u   // u16
#define LX_OFF_PREF_ADDRESS     0x258u   // u64
#define LX_OFF_INIT_SIZE        0x260u   // u32

#define LX_HDR_MAGIC            0x53726448u
#define LX_HEADER_MIN_LEN       0x264u    // we must see up to init_size

// loadflags bits we care about
#define LX_LOADFLAG_LOADED_HIGH (1u << 0)
#define LX_LOADFLAG_KEEP_SEGS   (1u << 6)

// xloadflags (boot.rst "xloadflags")
#define LX_XLF_KERNEL_64        (1u << 0)
#define LX_XLF_LOAD_ABOVE_4G    (1u << 1)

// The 64-bit entry point lives 0x200 bytes past code32_start; the first
// 0x200 bytes are the 32-bit `startup_32` trampoline.
#define LX_ENTRY64_DELTA        0x200u

// ---- errors ----------------------------------------------------------
#define LX_OK                   0
#define LX_ERR_SHORT_HEADER    -1   // fewer than LX_HEADER_MIN_LEN bytes
#define LX_ERR_NO_BOOT_FLAG    -2   // 0xAA55 missing at 0x1FE
#define LX_ERR_NO_MAGIC        -3   // "HdrS" missing at 0x202
#define LX_ERR_BAD_SETUP       -4   // setup_sects out of range
#define LX_ERR_PROTOCOL        -5   // protocol older than 2.00
#define LX_ERR_NO_INIT_SIZE    -6   // init_size == 0 (pre-2.10 kernel)
#define LX_ERR_NO_64BIT        -7   // XLF_KERNEL_64 clear: cannot enter 64-bit
#define LX_ERR_BAD_CODE32      -8   // code32_start not 2 MiB aligned / absurd

typedef struct {
    uint16_t setup_sects;
    uint32_t payload_off;      // file offset of the protected-mode kernel
    uint32_t payload_len;      // syssize * 16 bytes
    uint32_t code32_start;     // == entry GPa of startup_32 (0x100000)
    uint32_t entry64;          // code32_start + 0x200
    uint32_t init_size;        // bytes the decompressor may touch
    uint32_t kernel_alignment; // required alignment of the load address
    uint64_t pref_address;     // preferred (non-relocatable) load address
    uint16_t version;          // 0x020F == "2.15"
    uint16_t xloadflags;
    uint8_t  loadflags;
    uint8_t  relocatable;
} lx_bzimage;

static inline uint16_t lx_rd16(const uint8_t* p, uint32_t o){
    return (uint16_t)((uint16_t)p[o] | ((uint16_t)p[o + 1] << 8));
}
static inline uint32_t lx_rd32(const uint8_t* p, uint32_t o){
    return (uint32_t)p[o] | ((uint32_t)p[o + 1] << 8) |
           ((uint32_t)p[o + 2] << 16) | ((uint32_t)p[o + 3] << 24);
}
static inline uint64_t lx_rd64(const uint8_t* p, uint32_t o){
    return (uint64_t)lx_rd32(p, o) | ((uint64_t)lx_rd32(p, o + 4) << 32);
}
static inline void lx_wr16(uint8_t* p, uint32_t o, uint16_t v){
    p[o] = (uint8_t)v; p[o + 1] = (uint8_t)(v >> 8);
}
static inline void lx_wr32(uint8_t* p, uint32_t o, uint32_t v){
    p[o] = (uint8_t)v;         p[o + 1] = (uint8_t)(v >> 8);
    p[o + 2] = (uint8_t)(v >> 16); p[o + 3] = (uint8_t)(v >> 24);
}
static inline void lx_wr64(uint8_t* p, uint32_t o, uint64_t v){
    lx_wr32(p, o, (uint32_t)v); lx_wr32(p, o + 4, (uint32_t)(v >> 32));
}

// ---------------------------------------------------------------------
//  Parse the first >= 0x264 bytes of a bzImage.
// ---------------------------------------------------------------------
static inline int lx_parse_bzimage(const uint8_t* h, lx_bzimage* out){
    if (!h || !out) return LX_ERR_SHORT_HEADER;

    if (lx_rd16(h, LX_OFF_BOOT_FLAG) != 0xAA55u) return LX_ERR_NO_BOOT_FLAG;
    if (lx_rd32(h, LX_OFF_HEADER) != LX_HDR_MAGIC) return LX_ERR_NO_MAGIC;

    uint16_t ver = lx_rd16(h, LX_OFF_VERSION);
    if (ver < 0x0200u) return LX_ERR_PROTOCOL;   // no 32/64-bit boot protocol

    // setup_sects counts real-mode 512-byte sectors AFTER the boot sector.
    uint8_t ss = h[LX_OFF_SETUP_SECTS];
    if (ss == 0u) ss = 4u;
    if (ss > 63u) return LX_ERR_BAD_SETUP;

    uint32_t code32 = lx_rd32(h, LX_OFF_CODE32_START);
    if (code32 == 0u) code32 = 0x100000u;
    // startup_32 sits at 0x100000 (1 MiB) in every real bzImage.  Only the
    // page alignment is load-bearing here; kernel_alignment governs where a
    // *relocatable* kernel may be placed, not the entry point.
    if ((code32 & 0xFFFu) != 0u || code32 < 0x10000u || code32 >= 0x80000000u)
        return LX_ERR_BAD_CODE32;

    uint32_t init_size = 0;
    if (ver >= 0x020Au) init_size = lx_rd32(h, LX_OFF_INIT_SIZE);
    if (init_size == 0u) return LX_ERR_NO_INIT_SIZE;

    uint16_t xlf = 0;
    if (ver >= 0x020Bu) xlf = lx_rd16(h, LX_OFF_XLOADFLAGS);
    if ((xlf & LX_XLF_KERNEL_64) == 0u) return LX_ERR_NO_64BIT;

    uint32_t align = 0;
    if (ver >= 0x0207u) align = lx_rd32(h, LX_OFF_KERNEL_ALIGN);
    if (align == 0u) align = 0x200000u;

    uint64_t pref = 0;
    if (ver >= 0x020Bu) pref = lx_rd64(h, LX_OFF_PREF_ADDRESS);

    uint32_t syssize = lx_rd32(h, 0x1F4u);   // syssize: 16-byte paragraphs

    out->setup_sects       = ss;
    out->payload_off       = ((uint32_t)ss + 1u) * 512u;
    out->payload_len       = syssize * 16u;
    out->code32_start      = code32;
    out->entry64           = code32 + LX_ENTRY64_DELTA;
    out->init_size         = init_size;
    out->kernel_alignment  = align;
    out->pref_address      = pref;
    out->version           = ver;
    out->xloadflags        = xlf;
    out->loadflags         = h[LX_OFF_LOADFLAGS];
    out->relocatable       = h[LX_OFF_RELOCATABLE];
    return LX_OK;
}

// ---------------------------------------------------------------------
//  boot_params zeropage helpers (raw offsets; see svm_boot_params.h for
//  the static_assert'ed struct these mirror).
// ---------------------------------------------------------------------
#define LX_BP_SIZE              4096u
#define LX_BP_OFF_E820_COUNT    0x1E8u
#define LX_BP_OFF_SENTINEL      0x1EFu
#define LX_BP_OFF_HDR           0x1F1u
#define LX_BP_OFF_E820_TABLE    0x2D0u
#define LX_BP_E820_MAX          128u
#define LX_BP_E820_ENTRY_SIZE   20u

// screen_info lives at 0x000 in boot_params.
#define LX_BP_OFF_ORIG_VIDEO_ISVGA 0x06u
#define LX_BP_OFF_ORIG_VIDEO_MODE  0x07u
#define LX_BP_OFF_SCREEN_INFO_LEN  0x40u

#define LX_E820_RAM             1u
#define LX_E820_RESERVED        2u
#define LX_E820_ACPI            3u
#define LX_E820_NVS             4u

static inline void lx_bp_zero(uint8_t* bp){
    for (uint32_t i = 0; i < LX_BP_SIZE; i++) bp[i] = 0u;
    bp[LX_BP_OFF_SENTINEL] = 0xFFu;   // protocol: must be 0xFF
}

// Copy the kernel's own setup_header into the zeropage and overlay the
// bootloader-owned fields.
static inline void lx_bp_copy_header(uint8_t* bp, const uint8_t* img_hdr,
                                     uint32_t cmdline_pa, uint32_t cmdline_len,
                                     uint8_t type_of_loader){
    for (uint32_t i = 0; i < LX_HDR_COPY_LEN; i++)
        bp[LX_BP_OFF_HDR + i] = img_hdr[LX_HDR_COPY_OFF + i];

    // loadflags: LOADED_HIGH is mandatory; KEEP_SEGMENTS is harmless and
    // stops the kernel from reloading segments we already set flat.
    uint8_t lf = bp[LX_BP_OFF_HDR + (LX_OFF_LOADFLAGS - LX_HDR_COPY_OFF)];
    lf |= LX_LOADFLAG_LOADED_HIGH;
    lf |= LX_LOADFLAG_KEEP_SEGS;
    bp[LX_BP_OFF_HDR + (LX_OFF_LOADFLAGS - LX_HDR_COPY_OFF)] = lf;

    bp[LX_BP_OFF_HDR + (LX_OFF_TYPE_OF_LOADER - LX_HDR_COPY_OFF)] = type_of_loader;

    if (cmdline_pa){
        // hdr.cmd_line_ptr @ +55, hdr.cmdline_size @ +71 (both u32)
        lx_wr32(bp, LX_BP_OFF_HDR + 55u, cmdline_pa);
        lx_wr32(bp, LX_BP_OFF_HDR + 71u, cmdline_len);
        // initrd_addr_max defaults to 0x37FFFFFF when unset; keep the
        // kernel's own value unless it is zero.
        if (lx_rd32(bp, LX_BP_OFF_HDR + 59u) == 0u)
            lx_wr32(bp, LX_BP_OFF_HDR + 59u, 0x37FFFFFFu);
    }
}

// Describe a simple PC memory map.  Returns the number of entries written.
static inline uint32_t lx_bp_standard_e820(uint8_t* bp, uint64_t ram_top){
    uint32_t n = 0;
    struct { uint64_t a, s; uint32_t t; } e[8];
    e[n].a = 0x000000ull;      e[n].s = 0x09FC00ull; e[n].t = LX_E820_RAM;      n++;
    e[n].a = 0x09FC00ull;      e[n].s = 0x000400ull; e[n].t = LX_E820_RESERVED; n++;
    e[n].a = 0x000F0000ull;    e[n].s = 0x010000ull; e[n].t = LX_E820_RESERVED; n++;
    if (ram_top > 0x00100000ull){
        e[n].a = 0x00100000ull;
        e[n].s = ram_top - 0x00100000ull;
        e[n].t = LX_E820_RAM;
        n++;
    }
    for (uint32_t i = 0; i < n; i++){
        uint32_t o = LX_BP_OFF_E820_TABLE + i * LX_BP_E820_ENTRY_SIZE;
        lx_wr64(bp, o,      e[i].a);
        lx_wr64(bp, o + 8u, e[i].s);
        lx_wr32(bp, o + 16u, e[i].t);
    }
    bp[LX_BP_OFF_E820_COUNT] = (uint8_t)n;
    return n;
}

// No VGA/EFI framebuffer handover: the guest boots on the serial console.
static inline void lx_bp_no_video(uint8_t* bp){
    for (uint32_t i = 0; i < LX_BP_OFF_SCREEN_INFO_LEN; i++) bp[i] = 0u;
    bp[LX_BP_OFF_ORIG_VIDEO_ISVGA] = 0u;
    bp[LX_BP_OFF_ORIG_VIDEO_MODE]  = 0xFFu;   // "unknown", per boot.rst
}

#endif // NEXOS_SVM_LX_BOOT_H
