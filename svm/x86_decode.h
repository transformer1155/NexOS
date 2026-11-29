/* =====================================================================
 *  svm/x86_decode.h -- minimal x86-64 decoder for MMIO #VMEXITs
 * ---------------------------------------------------------------------
 *  An NPF on an MMIO page tells us the guest physical address and *nothing
 *  else*: unlike port I/O there is no NEXT_RIP and no access size, because
 *  the fault happens while the CPU is still fetching the memory operand.
 *  To emulate the device we therefore have to decode the instruction that
 *  caused the fault ourselves.
 *
 *  This is deliberately NOT a general x86 disassembler.  It covers exactly
 *  the encodings a driver uses to touch a memory-mapped register:
 *
 *      88 /r      MOV r/m8,   r8          (store byte)
 *      89 /r      MOV r/m16/32/64, r      (store)
 *      8A /r      MOV r8,     r/m8        (load byte)
 *      8B /r      MOV r16/32/64, r/m      (load)
 *      A1         MOV rax, moffs64        (load, Linux's `mov (%abs),%eax`)
 *      A3         MOV moffs64, rax        (store, ditto)
 *
 *  plus the prefix block (66 / 67 / REX / segment / lock / rep) and full
 *  ModRM + SIB + disp8/disp32 addressing, including RIP-relative.
 *
 *  Anything else returns 0 and the caller must stop the guest rather than
 *  guess -- silently skipping an unknown instruction is how a VMM corrupts
 *  guest state in ways that surface a hundred instructions later.
 *
 *  Header-only and free of kernel dependencies so `svm/test_mmio.cpp` can
 *  exercise every addressing form on the host.
 * ===================================================================== */
#ifndef NEXOS_SVM_X86_DECODE_H
#define NEXOS_SVM_X86_DECODE_H

#include <stdint.h>

/* Guest GPR indices.  The order is the one the VMM uses for its register
 * file (see lx_run_guest in kernel64.cpp), i.e. the low three bits of the
 * x86 encoding, with REX.* folded in as bit 3. */
enum {
    XR_RAX = 0, XR_RCX = 1, XR_RDX = 2, XR_RBX = 3,
    XR_RSP = 4, XR_RBP = 5, XR_RSI = 6, XR_RDI = 7,
    XR_R8  = 8, XR_R9  = 9, XR_R10 = 10, XR_R11 = 11,
    XR_R12 = 12, XR_R13 = 13, XR_R14 = 14, XR_R15 = 15
};

typedef struct {
    uint8_t  ok;        /* 1 = a supported single-memory-operand instruction */
    uint8_t  is_write;  /* 1 = memory is the destination, 0 = the source   */
    uint8_t  size;      /* access width in bytes: 1, 2, 4 or 8             */
    uint8_t  reg;       /* XR_* index of the register operand              */
    uint8_t  len;       /* instruction length, so RIP can be advanced      */
    uint64_t ea;        /* effective linear address of the memory operand  */
} xdec_insn;

/* Decode the instruction at P (at most MAX bytes, we only need 16).
 * RIP is the linear address of the instruction itself, required for the
 * RIP-relative ModRM form.  GPR supplies the 16 architecturally visible
 * registers, indexed by the XR_* enum above.
 * Returns 1 on success and fills OUT; 0 for "not one of ours". */
static int xdec_mem_insn(const uint8_t* p, uint32_t max, uint64_t rip,
                         const uint64_t gpr[16], xdec_insn* out)
{
    uint32_t i = 0;
    uint8_t  rex = 0;
    int      opsz16 = 0;

    if (!p || !out) return 0;
    out->ok = 0;

    /* ---- prefix block ------------------------------------------------ */
    for (;;) {
        uint8_t b;
        if (i >= max) return 0;
        b = p[i];
        if (b == 0x66u) { opsz16 = 1; i++; continue; }          /* opsize 16  */
        if (b == 0x67u) { i++; continue; }                      /* addrsize 32*/
        if (b == 0xF0u || b == 0xF2u || b == 0xF3u) { i++; continue; }
        if (b == 0x2Eu || b == 0x36u || b == 0x3Eu ||
            b == 0x26u || b == 0x64u || b == 0x65u) { i++; continue; }
        if (b >= 0x40u && b <= 0x4Fu) { rex = b; i++; continue; }
        break;
    }
    if (i >= max) return 0;

    uint8_t op = p[i++];
    uint8_t is_write;
    uint8_t size;

    /* ---- moffs forms carry a 64-bit absolute address ----------------- */
    if (op == 0xA1u || op == 0xA3u) {
        if ((rex & 0x08u) == 0u) return 0;      /* only ever emitted as 64-bit */
        if (i + 8u > max) return 0;
        uint64_t addr = 0;
        for (uint32_t k = 0; k < 8u; k++)
            addr |= (uint64_t)p[i + k] << (8u * k);
        i += 8u;
        out->ok       = 1;
        out->is_write = (op == 0xA3u) ? 1u : 0u;
        out->size     = 8u;
        out->reg      = (uint8_t)XR_RAX;
        out->len      = (uint8_t)i;
        out->ea       = addr;
        return 1;
    }

    switch (op) {
    case 0x88u: is_write = 1; size = 1; break;
    case 0x8Au: is_write = 0; size = 1; break;
    case 0x89u: is_write = 1; size = (rex & 0x08u) ? 8u : (opsz16 ? 2u : 4u); break;
    case 0x8Bu: is_write = 0; size = (rex & 0x08u) ? 8u : (opsz16 ? 2u : 4u); break;
    default: return 0;
    }

    /* ---- ModRM ------------------------------------------------------- */
    if (i >= max) return 0;
    uint8_t modrm = p[i++];
    uint8_t mod = (uint8_t)(modrm >> 6);
    uint8_t reg = (uint8_t)(((modrm >> 3) & 7u) | ((rex & 0x04u) ? 8u : 0u));
    uint8_t rm  = (uint8_t)((modrm & 7u) | ((rex & 0x01u) ? 8u : 0u));

    if (mod == 3u) return 0;                    /* register form, no memory */

    uint8_t  base = rm;
    uint8_t  index = 0;
    uint8_t  scale = 0;
    int      have_index = 0;
    int      have_base  = 1;
    int      rip_rel    = 0;
    uint64_t disp       = 0;

    if (rm == 4u) {                             /* SIB present */
        if (i >= max) return 0;
        uint8_t sib = p[i++];
        scale = (uint8_t)(sib >> 6);
        uint8_t idx = (uint8_t)(((sib >> 3) & 7u) | ((rex & 0x02u) ? 8u : 0u));
        uint8_t bs  = (uint8_t)((sib & 7u) | ((rex & 0x01u) ? 8u : 0u));
        /* index == 4 (RSP) with no REX.X means "no index" */
        if (!(idx == 4u && (rex & 0x02u) == 0u)) { have_index = 1; index = idx; }
        if (bs == 5u && mod == 0u) { have_base = 0; base = 0; }
        else                        base = bs;
    } else if (rm == 5u && mod == 0u) {
        rip_rel = 1;                            /* RIP + disp32 */
        have_base = 0;
    }

    if (mod == 0u) {
        if (rip_rel || !have_base) {
            if (i + 4u > max) return 0;
            disp = (uint64_t)(uint32_t)((uint32_t)p[i] |
                                        ((uint32_t)p[i + 1u] << 8) |
                                        ((uint32_t)p[i + 2u] << 16) |
                                        ((uint32_t)p[i + 3u] << 24));
            i += 4u;
        }
    } else if (mod == 1u) {
        if (i + 1u > max) return 0;
        disp = (uint64_t)(int64_t)(int8_t)p[i];
        i += 1u;
    } else {
        if (i + 4u > max) return 0;
        disp = (uint64_t)(int64_t)(int32_t)((uint32_t)p[i] |
                                            ((uint32_t)p[i + 1u] << 8) |
                                            ((uint32_t)p[i + 2u] << 16) |
                                            ((uint32_t)p[i + 3u] << 24));
        i += 4u;
    }

    uint64_t ea;
    if (rip_rel) {
        ea = rip + (uint64_t)i + disp;          /* i is already past disp */
    } else {
        ea = disp;
        if (have_base)  ea += gpr[base];
        if (have_index) ea += gpr[index] << scale;
    }

    out->ok       = 1;
    out->is_write = is_write;
    out->size     = size;
    out->reg      = reg;
    out->len      = (uint8_t)i;
    out->ea       = ea;
    return 1;
}

#endif /* NEXOS_SVM_X86_DECODE_H */
