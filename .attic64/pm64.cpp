// =====================================================================
//  pm64.cpp  -  minimal ACPI power management for the 64-bit NexOS kernel.
//
//  Self-contained by design: this file owns its own port I/O, physical
//  memory reads and serial writer.  It deliberately does NOT call
//  serial_puts / serial_hex from kernel64.cpp -- those are plain C++
//  (mangled) functions, and mixing them with an extern "C" module has
//  previously produced address-0 bindings that triple-faulted the kernel.
//  Everything here is freestanding: <stdint.h>, inline asm, no libc/STL.
//
//  Physical addresses are dereferenced directly: switch32to64.asm installs
//  1 GiB pages covering 0..8 GiB with VA == PA, so ACPI tables in the
//  0xE0000..0xFFFFF window (and the FADT/DSDT they point at) are readable
//  without any mapping work.
// =====================================================================
#include "pm64.h"
#include <stdint.h>

// ---- port I/O (AT&T syntax) -----------------------------------------
static inline void pm_outb(uint16_t port, uint8_t val){
    __asm__ __volatile__("outb %0,%1" : : "a"(val), "Nd"(port) : "memory");
}
static inline uint8_t pm_inb(uint16_t port){
    uint8_t v;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}
static inline void pm_outw(uint16_t port, uint16_t val){
    __asm__ __volatile__("outw %0,%1" : : "a"(val), "Nd"(port) : "memory");
}
static inline uint16_t pm_inw(uint16_t port){
    uint16_t v;
    __asm__ __volatile__("inw %1,%0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

// ---- fw_cfg: QEMU's authoritative S-state table ---------------------
// SeaBIOS ships _S5_ = Package(4){0,0,0,0} as a placeholder and patches
// the real SLP_TYP at boot from fw_cfg "etc/system-states". When the DSDT
// is read before that patch (or on machine types without it) the parsed
// S5 is legitimately 0; fw_cfg is the reliable source on QEMU.
#define PM_FWCFG_SEL  0x510u
#define PM_FWCFG_DAT  0x511u

static int pm_streq(const char* a, const char* b){
    while (*a && *a == *b){ a++; b++; }
    return *a == *b;
}
static void pm_fwcfg_sel(uint16_t idx){ pm_outw(PM_FWCFG_SEL, idx); }
static uint8_t pm_fwcfg_byte(void){ return pm_inb(PM_FWCFG_DAT); }

static int pm_fwcfg_present(void){
    pm_fwcfg_sel(0u);                       // FW_CFG_SIGNATURE
    uint8_t a = pm_fwcfg_byte(), b = pm_fwcfg_byte();
    uint8_t c = pm_fwcfg_byte(), d = pm_fwcfg_byte();
    return a == 'Q' && b == 'E' && c == 'M' && d == 'U';
}

static int pm_fwcfg_find(const char* name, uint16_t* idx, uint16_t* size){
    pm_fwcfg_sel(0x19u);                    // FW_CFG_FILE_DIR
    uint8_t b0 = pm_fwcfg_byte(), b1 = pm_fwcfg_byte();
    uint8_t b2 = pm_fwcfg_byte(), b3 = pm_fwcfg_byte();
    uint32_t cnt = ((uint32_t)b0 << 24) | ((uint32_t)b1 << 16) |
                   ((uint32_t)b2 << 8) | (uint32_t)b3;
    if (cnt == 0u || cnt > 4096u) return 0;
    for (uint32_t i = 0u; i < cnt; i++){
        uint8_t s0 = pm_fwcfg_byte(), s1 = pm_fwcfg_byte();
        uint16_t sz = (uint16_t)(((uint16_t)s0 << 8) | s1);
        uint8_t x0 = pm_fwcfg_byte(), x1 = pm_fwcfg_byte();
        uint16_t ix = (uint16_t)(((uint16_t)x0 << 8) | x1);
        char nm[64];
        for (int k = 0; k < 64; k++) nm[k] = (char)pm_fwcfg_byte();
        nm[63] = 0;
        if (pm_streq(nm, name)){ *idx = ix; *size = sz; return 1; }
    }
    return 0;
}

// Six bytes: bit 7 per state = supported, bits 6:0 = SLP_TYPa.
static int pm_fwcfg_sstates(uint8_t* s3, uint8_t* s5){
    if (!pm_fwcfg_present()) return 0;
    uint16_t idx = 0u, size = 0u;
    if (!pm_fwcfg_find("etc/system-states", &idx, &size) || size < 6u) return 0;
    pm_fwcfg_sel(idx);
    uint8_t st[6];
    for (int i = 0; i < 6; i++) st[i] = pm_fwcfg_byte();
    int ok = 0;
    if (st[3] & 0x80u){ *s3 = (uint8_t)(st[3] & 0x7Fu); ok = 1; }
    if (st[5] & 0x80u){ *s5 = (uint8_t)(st[5] & 0x7Fu); ok = 1; }
    return ok;
}

// ---- physical reads -------------------------------------------------
static inline uint8_t pm_r8(uint64_t pa){ return *(volatile uint8_t*)(uintptr_t)pa; }
static inline uint16_t pm_r16(uint64_t pa){
    return (uint16_t)((uint16_t)pm_r8(pa) | (uint16_t)((uint16_t)pm_r8(pa + 1u) << 8));
}
static inline uint32_t pm_r32(uint64_t pa){
    uint32_t v = 0;
    for (uint32_t i = 0u; i < 4u; i++) v |= (uint32_t)pm_r8(pa + i) << (i * 8u);
    return v;
}
static inline uint64_t pm_r64(uint64_t pa){
    uint64_t v = 0;
    for (uint32_t i = 0u; i < 8u; i++) v |= (uint64_t)pm_r8(pa + i) << (i * 8u);
    return v;
}

// ---- serial writer (COM1 / 0x3F8, polled, no interrupts) -------------
#define PM64_COM1 0x3F8u
static int pm_uart_ready = 0;

static void pm_uart_init(void){
    if (pm_uart_ready) return;
    // The kernel uses 115200 8N1 (divisor 1) on the same port; reproduce
    // that configuration so this module can also run before kernel init.
    pm_outb((uint16_t)(PM64_COM1 + 3u), 0x80);
    pm_outb((uint16_t)(PM64_COM1 + 0u), 0x01);
    pm_outb((uint16_t)(PM64_COM1 + 1u), 0x00);
    pm_outb((uint16_t)(PM64_COM1 + 3u), 0x03u);   // 8N1, DLAB clear
    pm_outb((uint16_t)(PM64_COM1 + 1u), 0x00);   // no UART interrupts
    pm_outb((uint16_t)(PM64_COM1 + 4u), 0x03);   // DTR | RTS
    pm_uart_ready = 1;
}

static void pm_putc(char c){
    pm_uart_init();
    // Bounded wait for "transmitter holding register empty" (LSR bit 5).
    // A bounded spin keeps a dead UART from hanging the whole selftest.
    for (int i = 0; i < 4096; i++)
        if (pm_inb((uint16_t)(PM64_COM1 + 5u)) & 0x20u) break;
    pm_outb((uint16_t)PM64_COM1, (uint8_t)c);
}

static void pm_puts(const char* s){
    if (!s) return;
    while (*s) pm_putc(*s++);
}

static void pm_puthex(uint64_t v, int digits){
    static const char hx[] = "0123456789ABCDEF";
    char b[17];
    int p = 0;
    if (digits <= 0 || digits > 16) digits = 16;
    for (int i = digits - 1; i >= 0; i--) b[p++] = hx[(v >> (i * 4)) & 0xFull];
    b[p] = 0;
    pm_puts(b);
}

static void pm_putdec(uint32_t v){
    char b[12];
    int p = 0;
    if (v == 0u){ pm_putc('0'); return; }
    while (v != 0u && p < 11){ b[p++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (p > 0) pm_putc(b[--p]);
}

// ---- ACPI table validation ------------------------------------------
static int pm_checksum_ok(uint64_t pa, uint32_t len){
    // A table length is a 32-bit field from firmware; reject anything that
    // cannot be a real ACPI table before walking it byte by byte.
    if (!pa || len < 4u || len > 65536u) return 0;
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < len; i++) sum = (uint8_t)(sum + pm_r8(pa + i));
    return sum == 0u;
}

static int pm_sig4(uint64_t pa, const char* sig){
    for (uint32_t i = 0u; i < 4u; i++)
        if (pm_r8(pa + i) != (uint8_t)sig[i]) return 0;
    return 1;
}

static int pm_rsdp_ok(uint64_t pa){
    // The legacy signature is the 8-byte "RSD PTR " (not "RSDT+").
    static const char sig[8] = { 'R','S','D',' ','P','T','R',' ' };
    if (!pa) return 0;
    for (uint32_t i = 0u; i < 8u; i++)
        if (pm_r8(pa + i) != (uint8_t)sig[i]) return 0;
    uint8_t sum = 0u;
    for (uint32_t i = 0u; i < 20u; i++) sum = (uint8_t)(sum + pm_r8(pa + i));
    if (sum != 0u) return 0;                       // v1 checksum
    if (pm_r8(pa + 15u) >= 2u){
        sum = 0u;
        for (uint32_t i = 0u; i < 36u; i++) sum = (uint8_t)(sum + pm_r8(pa + i));
        if (sum != 0u) return 0;                   // rev-2 extended checksum
    }
    return 1;
}

static uint64_t pm_find_rsdp(void){
    // Optional hint: a boot stage can publish the RSDP address here, which
    // is the freestanding equivalent of an "RSDP environment variable".
    if (pm64_rsdp_hint && pm_rsdp_ok(pm64_rsdp_hint)) return pm64_rsdp_hint;

    // BIOS Data Area 0x040E holds the EBDA segment; the RSDP may live in the
    // first KiB of that 16-bit real-mode segment.
    uint16_t ebda_seg = pm_r16(0x040Eu);
    uint64_t ebda = (uint64_t)ebda_seg << 4;
    if (ebda >= 0x400u && ebda < 0xA0000u){
        for (uint64_t p = ebda; p + 36u <= ebda + 0x400u; p += 16u)
            if (pm_rsdp_ok(p)) return p;
    }

    // Legacy ACPI scan window: 16-byte aligned, 0xE0000..0xFFFFF.
    for (uint64_t p = 0xE0000u; p + 36u <= 0x100000u; p += 16u)
        if (pm_rsdp_ok(p)) return p;
    return 0;
}

static uint64_t pm_find_fadt(uint64_t rsdp, uint8_t* rev_out){
    uint8_t rev = pm_r8(rsdp + 15u);
    uint64_t table = 0;
    int wide = 0;

    if (rev >= 2u){
        uint64_t x = pm_r64(rsdp + 24u);
        if (x && pm_sig4(x, "XSDT") && pm_checksum_ok(x, pm_r32(x + 4u))){
            table = x;
            wide = 1;
        }
    }
    if (!table){
        uint32_t r = pm_r32(rsdp + 16u);
        if (r && pm_sig4(r, "RSDT") && pm_checksum_ok(r, pm_r32(r + 4u)))
            table = r;
    }
    if (!table) return 0;

    uint32_t len = pm_r32(table + 4u);
    if (len < 44u || len > 65536u) return 0;
    uint32_t step = wide ? 8u : 4u;

    for (uint32_t off = 36u; off + step <= len; off += step){
        uint64_t e = wide ? pm_r64(table + off) : (uint64_t)pm_r32(table + off);
        // Entries outside the identity-mapped low 4 GiB are not reachable in
        // this minimal kernel; skip rather than fault on a bogus pointer.
        if (e < 0x1000u || e > 0xFFFFFFFFu) continue;
        if (pm_sig4(e, "FACP") && pm_checksum_ok(e, pm_r32(e + 4u))){
            *rev_out = pm_r8(e + 8u);
            return e;
        }
    }
    return 0;
}

// ---- minimal AML decoder (enough for _S3_ / _S5_) -------------------
// PkgLength is a compact length field, NOT an integer object: bits 7:6
// count the following bytes; when that is zero bits 5:0 are the length,
// otherwise bits 3:0 are the high nibble and each extra byte adds 8 bits.
static int pm_aml_pkglen(const uint8_t* p, uint32_t n, uint32_t* at, uint32_t* out){
    uint32_t i = *at;
    if (i >= n) return 0;
    uint8_t b0 = p[i++];
    uint32_t count = (uint32_t)(b0 >> 6) & 3u;
    uint32_t len;
    if (count == 0u){
        len = (uint32_t)(b0 & 0x3Fu);
    } else {
        if (i + count > n) return 0;
        len = (uint32_t)(b0 & 0x0Fu);
        for (uint32_t k = 0u; k < count; k++) len = (len << 8) | p[i + k];
        i += count;
    }
    *at = i;
    *out = len;
    return 1;
}

// Integer objects: ZeroOp, OneOp, OnesOp and fixed-width prefixes.
static int pm_aml_int(const uint8_t* p, uint32_t n, uint32_t* at, uint32_t* out){
    uint32_t i = *at;
    if (i >= n) return 0;
    uint8_t op = p[i++];
    switch (op){
        case 0x00u: *out = 0u; break;           // ZeroOp
        case 0x01u: *out = 1u; break;           // OneOp
        case 0xFFu: *out = 0xFFFFFFFFu; break;  // OnesOp
        case 0x0Au:
            if (i >= n) return 0;
            *out = p[i++]; break;               // BytePrefix
        case 0x0Bu:
            if (i + 2u > n) return 0;
            *out = (uint32_t)p[i] | ((uint32_t)p[i + 1u] << 8); i += 2u; break;
        case 0x0Cu:
            if (i + 4u > n) return 0;
            *out = (uint32_t)p[i] | ((uint32_t)p[i + 1u] << 8) |
                   ((uint32_t)p[i + 2u] << 16) | ((uint32_t)p[i + 3u] << 24);
            i += 4u; break;                     // DWordPrefix
        case 0x0Eu:
            if (i + 8u > n) return 0;
            *out = (uint32_t)p[i] | ((uint32_t)p[i + 1u] << 8) |
                   ((uint32_t)p[i + 2u] << 16) | ((uint32_t)p[i + 3u] << 24);
            i += 8u; break;                     // QWordPrefix, low dword only
        default: return 0;
    }
    *at = i;
    return 1;
}

// Parse a PackageDef at *at (0x12). NumElements is a raw ByteData; the
// first two elements are SLP_TYPa / SLP_TYPb. SeaBIOS emits
// 08 5F 53 35 5F 12 06 04 00 00 00 00 (_S5_ with four elements).
static int pm_aml_sx_package(const uint8_t* p, uint32_t n, uint32_t* at,
                             uint32_t* typa, uint32_t* typb){
    uint32_t i = *at;
    if (i >= n || p[i] != 0x12u) return 0;
    i++;
    uint32_t len_at = i;
    uint32_t len = 0;
    if (!pm_aml_pkglen(p, n, &i, &len)) return 0;
    if (len < 2u || len > 128u) return 0;
    uint32_t end = len_at + len;
    if (end > n || i >= end) return 0;
    uint8_t nelem = p[i++];                     // raw ByteData, no prefix
    if (nelem < 1u || nelem > 8u) return 0;
    uint32_t v = 0;
    if (!pm_aml_int(p, end, &i, &v)) return 0;
    *typa = v;
    *typb = 0;
    if (nelem >= 2u && i < end){
        uint32_t v2 = 0;
        if (pm_aml_int(p, end, &i, &v2)) *typb = v2;
    }
    *at = i;
    return 1;
}

// Find _S3_/_S5_ and decode SLP_TYPa. Handles Name(_Sx_, Package(...))
// and Method(_Sx_){ Name(...)/Return(Package(...)) } layouts.
static int pm_dsdt_slp(uint64_t dsdt, uint32_t len, char which,
                       uint8_t* typ_out, uint8_t* en_out){
    if (!dsdt || len < 44u) return 0;
    if (len > (1u << 20)) len = 1u << 20;       // sanity cap
    const uint8_t* p = (const uint8_t*)(uintptr_t)dsdt;
    const uint8_t want[4] = { 0x5Fu, 0x53u, (uint8_t)which, 0x5Fu };

    for (uint32_t i = 0u; i + 4u <= len; i++){
        if (p[i] != want[0] || p[i + 1u] != want[1] ||
            p[i + 2u] != want[2] || p[i + 3u] != want[3]) continue;

        // Accept only real objects: a NameOp just before the NameSeg, or a
        // MethodOp whose one-byte PkgLength ends right before the NameSeg.
        int named = (i > 0u && p[i - 1u] == 0x08u);
        uint32_t begin = i + 4u;
        if (!named){
            int ok = 0;
            for (uint32_t b = 1u; b <= 3u && i > b; b++){
                if (p[i - b - 1u] != 0x14u) continue;
                uint32_t at = i - b, plen = 0;
                if (pm_aml_pkglen(p, len, &at, &plen) && at == i){
                    begin = i + 1u;             // skip MethodFlags byte
                    ok = 1;
                    break;
                }
            }
            if (!ok) continue;                  // stray ASCII, not an object
        }

        uint32_t limit = begin + 96u;
        if (limit > len) limit = len;
        int found = 0;
        for (uint32_t j = begin; j + 3u < limit; j++){
            if (p[j] != 0x12u) continue;
            // A genuine PackageOp follows NameOp+NameSeg or ReturnOp.
            // This rejects PkgLength bytes that merely equal 0x12.
            if (!((j >= 5u && p[j - 5u] == 0x08u) ||
                  (j >= 1u && p[j - 1u] == 0xA4u))) continue;
            uint32_t at = j, a = 0, b = 0;
            if (!pm_aml_sx_package(p, len, &at, &a, &b)) continue;
            if ((a & 0x07u) != a) continue;      // SLP_TYPa is 3 bits
            *typ_out = (uint8_t)a;
            *en_out = (uint8_t)(b & 1u);
            found = 1;
            break;
        }
        if (found) return 1;
    }
    return 0;
}

// ---- cached state ---------------------------------------------------
uint64_t pm64_rsdp_hint = 0;                       // optional boot-stage hint

static uint64_t g_rsdp   = 0;
static uint64_t g_fadt   = 0;
static uint64_t g_dsdt   = 0;
static uint8_t  g_fadt_rev = 0;
static uint64_t g_pm1a_addr = 0;
static uint16_t g_pm1a_port = 0x0604u;             // conventional QEMU default
static int      g_pm1a_is_io = 1;
static uint8_t  g_s3 = 5u;                         // conventional fallback
static uint8_t  g_s5 = 7u;                         // QEMU _S5_ value fallback
static uint16_t g_slp_en = (uint16_t)(1u << 13);   // PM1_CNT SLP_EN bit
static uint8_t  g_dsdt_s5 = 0u;                    // raw _S5_ from DSDT AML
static uint8_t  g_fwcfg_s5 = 0u;                   // raw S5 from fw_cfg (0 = n/a)
static int      g_s5_forced = 0;                   // placeholder 0 replaced by 7
static int      g_ready  = 0;
static int      g_inited = 0;

int pm64_available(void){ return g_ready ? 1 : 0; }

void pm64_info(pm64_info_t* out){
    if (!out) return;
    out->rsdp_phys  = g_rsdp;
    out->fadt_phys  = g_fadt;
    out->dsdt_phys  = g_dsdt;
    out->fadt_rev   = g_fadt_rev;
    out->pm1a_port  = g_pm1a_port;
    out->pm1a_space = (uint8_t)(g_pm1a_is_io ? 1u : 0u);
    out->pm1a_addr  = g_pm1a_addr;
    out->pm1a_len   = 2u;
    out->slp_typ_s3 = g_s3;
    out->slp_typ_s5 = g_s5;
    out->slp_en_mask = g_slp_en;
    out->ready      = (uint8_t)(g_ready ? 1u : 0u);
}

int pm64_init(void){
    if (g_inited) return g_ready ? PM64_OK : PM64_ERR_NO_RSDP;
    g_inited = 1;

    g_rsdp = pm_find_rsdp();
    if (!g_rsdp){
        pm_puts("[PM64] no RSDP in EBDA or 0xE0000..0xFFFFF\n");
        return PM64_ERR_NO_RSDP;
    }
    g_fadt = pm_find_fadt(g_rsdp, &g_fadt_rev);
    if (!g_fadt){
        pm_puts("[PM64] RSDT/XSDT has no valid FADT (FACP)\n");
        return PM64_ERR_NO_FADT;
    }

    // PM1a_CNT_BLK: FADT rev >= 3 supplies a 12-byte generic address
    // structure at offset 172.  Prefer it when it names a real register;
    // otherwise fall back to the 32-bit I/O address at offset 64.
    uint64_t gas = 0;
    int use_gas = 0;
    if (g_fadt_rev >= 3u && pm_r32(g_fadt + 4u) >= 184u){
        uint8_t space = pm_r8(g_fadt + 172u);
        uint64_t addr = pm_r64(g_fadt + 176u);
        if ((space == 0u || space == 1u) && addr != 0u){
            gas = addr;
            g_pm1a_is_io = (space == 1u);
            use_gas = 1;
        }
    }
    if (use_gas){
        g_pm1a_addr = gas;
        if (g_pm1a_is_io) g_pm1a_port = (uint16_t)gas;
    } else {
        uint32_t blk = pm_r32(g_fadt + 64u);
        if (blk != 0u){
            g_pm1a_is_io = 1;
            g_pm1a_addr = blk;
            g_pm1a_port = (uint16_t)blk;
        } else {
            pm_puts("[PM64] FADT has no PM1a_CNT_BLK; using 0x604 default\n");
            g_pm1a_is_io = 1;
            g_pm1a_addr = 0x604u;
            g_pm1a_port = 0x0604u;
        }
    }

    // SLP_TYPa values live in AML, not in the FADT.  Try X_DSDT (offset 140)
    // then DSDT (offset 40); keep conventional defaults if AML has no _Sx_.
    uint8_t s3typ = 0u, s3en = 0u, s5typ = 0u, s5en = 0u;
    uint32_t flen = pm_r32(g_fadt + 4u);
    if (flen >= 148u) g_dsdt = pm_r64(g_fadt + 140u);   // X_DSDT (rev >= 3)
    if (!g_dsdt || !pm_checksum_ok(g_dsdt, pm_r32(g_dsdt + 4u)))
        g_dsdt = pm_r32(g_fadt + 40u);                  // legacy DSDT
    if (g_dsdt && pm_checksum_ok(g_dsdt, pm_r32(g_dsdt + 4u))){
        uint32_t dlen = pm_r32(g_dsdt + 4u);
        if (dlen <= 36u) dlen = 36u;                    // no AML body
        if (pm_dsdt_slp(g_dsdt + 36u, dlen - 36u, '3', &s3typ, &s3en))
            g_s3 = s3typ;
        if (pm_dsdt_slp(g_dsdt + 36u, dlen - 36u, '5', &s5typ, &s5en)){
            g_dsdt_s5 = s5typ;
            g_s5 = s5typ;
        }
        (void)s3en;
        (void)s5en;
    }

    // fw_cfg "etc/system-states" is authoritative on QEMU: SeaBIOS may
    // leave _S5_ = Package(4){0,0,0,0} as a placeholder and supply the
    // real SLP_TYP through fw_cfg at boot. Prefer it when available.
    uint8_t f3 = 0u, f5 = 0u;
    if (pm_fwcfg_sstates(&f3, &f5)){
        if (f3 <= 7u) g_s3 = f3;
        if (f5 <= 7u){ g_fwcfg_s5 = f5; g_s5 = f5; }
    }
    // SLP_TYPa = 0 cannot power the machine off on piix4/QEMU (it expects
    // 7). Treat a remaining zero as "unspecified" and use the QEMU value.
    if (g_s5 == 0u || g_s5 > 7u){ g_s5 = 7u; g_s5_forced = 1; }

    g_ready = 1;
    return PM64_OK;
}

// ---- sleep-state register write -------------------------------------
static void pm_write_pm1a(uint16_t value){
    if (g_pm1a_is_io) pm_outw(g_pm1a_port, value);
    else *(volatile uint16_t*)(uintptr_t)g_pm1a_addr = value;
}

static void pm_hang(void){
    // After SLP_EN the machine either powers off or enters S3; if the
    // platform ignores the write, halt here instead of running random code.
    for (;;) __asm__ __volatile__("hlt");
}

// ---- public power operations ----------------------------------------
int pm64_shutdown(void){
    if (!g_inited) pm64_init();
    // SLP_TYPa occupies PM1_CNT bits 10..12; SLP_EN is bit 13. Program the
    // type with SLP_EN clear first, then assert SLP_EN. g_s5 is guaranteed
    // non-zero by pm64_init() (SeaBIOS placeholder 0 -> QEMU's S5 = 7).
    uint16_t typ = g_s5;
    if (typ == 0u || typ > 7u) typ = 7u;
    uint16_t v = (uint16_t)(((uint16_t)typ << 10) | g_slp_en);
    pm_write_pm1a((uint16_t)(typ << 10));
    pm_write_pm1a(v);

    // Fallback: legacy QEMU / Bochs poweroff port. It accepts SLP_EN with
    // SLP_TYPa = 0 and is what older SeaBIOS firmware expects on 0xB004.
    pm_outw(0xB004u, 0u);
    pm_outw(0xB004u, g_slp_en);
    // Cover the two remaining combinations: type 7 on the legacy port, and
    // type 0 on PM1a (a few QEMU versions match the DSDT placeholder).
    pm_outw(0xB004u, (uint16_t)(typ << 10));
    pm_outw(0xB004u, v);
    pm_write_pm1a(g_slp_en);

    pm_hang();
    return 0;                                     // unreachable
}

int pm64_suspend(void){
    if (!g_inited) pm64_init();
    // SKELETON -- S3 ENTRY ONLY.
    // This writes the S3 sleep value, but NexOS has no real-mode wakeup
    // vector, no _S3_ device-power-down ordering, and no code to restore
    // CPU / APIC / chipset / page-table context after a wake event.  A real
    // S3 resume requires a trampoline in the below-1MiB BIOS region and a
    // kernel-side resume handler; both are out of scope here.  Consequently
    // a machine that honours this write will appear to hang (it is asleep).
    uint16_t v = (uint16_t)(((uint16_t)(g_s3 & 0x07u) << 10) | g_slp_en);
    pm_write_pm1a(v);
    pm_hang();
    return 0;                                     // unreachable
}

// ---- S3 context skeleton --------------------------------------------
// Only core CPU state is snapshotted. A real S3 resume additionally needs
// a <1MiB wakeup trampoline, FACS wiring, APIC/chipset/device power-down
// ordering and a kernel resume path. None of that exists yet: the wakeup
// vector stays 0 and restore_context() is a deliberate stub.
int pm64_save_context(pm64_s3_context_t* ctx){
    if (!ctx) return PM64_ERR_NOT_IMPL;
    struct pm64_gdtr { uint16_t limit; uint64_t base; } __attribute__((packed)) gd, id;
    uint32_t lo = 0u, hi = 0u;
    __asm__ __volatile__("mov %%cr0, %0" : "=r"(ctx->cr0) : : "memory");
    __asm__ __volatile__("mov %%cr3, %0" : "=r"(ctx->cr3) : : "memory");
    __asm__ __volatile__("mov %%cr4, %0" : "=r"(ctx->cr4) : : "memory");
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000080u) : "memory");
    __asm__ __volatile__("sgdt %0" : "=m"(gd) : : "memory");
    __asm__ __volatile__("sidt %0" : "=m"(id) : : "memory");
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(ctx->rsp) : : "memory");
    __asm__ __volatile__("lea 0(%%rip), %0" : "=r"(ctx->rip) : : "memory");
    ctx->efer      = ((uint64_t)hi << 32) | lo;
    ctx->gdt_limit = gd.limit;
    ctx->gdt_base  = gd.base;
    ctx->idt_limit = id.limit;
    ctx->idt_base  = id.base;
    ctx->apic_id   = 0u;                          // filled by SMP layer later
    ctx->wakeup_vector = 0u;                      // NOT IMPLEMENTED
    ctx->saved     = 1u;
    return PM64_OK;
}

int pm64_restore_context(const pm64_s3_context_t* ctx){
    (void)ctx;
    // No trampoline / resume path: restoring CR3 here would crash instead
    // of resuming. Deliberately a stub until the wakeup vector exists.
    return PM64_ERR_NOT_IMPL;
}

int pm64_reboot(void){
    // 8042 keyboard controller: 0xFE = pulse the system reset line.
    for (int i = 0; i < 200000; i++){
        if ((pm_inb(0x64u) & 0x02u) == 0u) break;  // input buffer empty
    }
    pm_outb(0x64u, 0xFEu);
    // ICH-style reset control register as a second chance (0x06 = reset).
    for (volatile int i = 0; i < 100000; i++) { }
    pm_outb(0xCF9u, 0x06u);
    pm_hang();
    return 0;                                     // unreachable
}

// ---- selftest: print detected values, DO NOT change power state ------
void pm64_selftest(void){
    pm_puts("[PM64] selftest begin\n");
    if (!g_inited) pm64_init();

    pm_puts("[PM64] RSDP=0x"); pm_puthex(g_rsdp, 16);
    pm_puts(" FADT=0x");       pm_puthex(g_fadt, 16);
    pm_puts(" DSDT=0x");       pm_puthex(g_dsdt, 16);
    pm_puts("\n[PM64] FADT rev="); pm_putdec(g_fadt_rev);
    pm_puts(" PM1a_CNT=");
    if (g_pm1a_is_io){
        pm_puts("I/O 0x"); pm_puthex(g_pm1a_port, 4);
    } else {
        pm_puts("MMIO 0x"); pm_puthex(g_pm1a_addr, 16);
    }
    pm_puts("\n[PM64] SLP_TYPa S3="); pm_putdec(g_s3);
    pm_puts(" S5="); pm_putdec(g_s5);
    pm_puts(" SLP_EN=0x"); pm_puthex(g_slp_en, 4);
    pm_puts(" (bit 13) ready="); pm_putdec((uint32_t)(g_ready ? 1u : 0u));
    // Diagnostics: SeaBIOS leaves DSDT _S5_ = 0 as a placeholder; fw_cfg
    // supplies the real value. Show all three so the source is obvious.
    pm_puts("\n[PM64] S5 sources: DSDT="); pm_putdec(g_dsdt_s5);
    pm_puts(" fw_cfg="); pm_putdec(g_fwcfg_s5);
    pm_puts(" forced="); pm_putdec((uint32_t)(g_s5_forced ? 1u : 0u));
    // S3 skeleton: entry only. Report the vector as unimplemented.
    pm_puts("\n[PM64] S3 wakeup vector=0 (NOT IMPLEMENTED; save/restore skeleton only)\n");
    pm_puts("[PM64] selftest done (no shutdown/suspend performed)\n");
}
