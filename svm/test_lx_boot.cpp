// =====================================================================
//  test_lx_boot.cpp  -  host unit test for svm/lx_boot.h
// ---------------------------------------------------------------------
//  Pins the bzImage parser and the boot_params writer against the
//  static_assert'ed layouts in svm_boot_params.h, so a drift in either
//  place fails here instead of producing an unbootable guest.
//
//  Also parses a REAL bzImage when one is supplied:
//      ./test_lx_boot /tmp/kimg/vmlinuz
// =====================================================================
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "lx_boot.h"
#include "svm_boot_params.h"

static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  PASS  %s\n", msg); } \
    else      { g_fail++; printf("  FAIL  %s\n", msg); } \
} while (0)

// Build a synthetic but protocol-correct bzImage header for 2.15.
static void make_synth_hdr(uint8_t* h, uint32_t init_size){
    memset(h, 0, LX_HEADER_MIN_LEN);
    h[LX_OFF_BOOT_FLAG] = 0x55; h[LX_OFF_BOOT_FLAG + 1] = 0xAA;
    h[LX_OFF_SETUP_SECTS] = 39;
    lx_wr32(h, LX_OFF_HEADER, LX_HDR_MAGIC);
    lx_wr16(h, LX_OFF_VERSION, 0x020F);
    h[LX_OFF_LOADFLAGS] = LX_LOADFLAG_LOADED_HIGH;
    lx_wr32(h, LX_OFF_CODE32_START, 0x100000);
    lx_wr32(h, LX_OFF_KERNEL_ALIGN, 0x200000);
    h[LX_OFF_RELOCATABLE] = 1;
    lx_wr16(h, LX_OFF_XLOADFLAGS, LX_XLF_KERNEL_64 | LX_XLF_LOAD_ABOVE_4G);
    lx_wr64(h, LX_OFF_PREF_ADDRESS, 0x1000000ull);
    lx_wr32(h, LX_OFF_INIT_SIZE, init_size);
    lx_wr32(h, 0x1F4, 900000u);   // syssize paragraphs -> 14.4 MB
}

static void test_parse(void){
    printf("[parse] synthetic 2.15 bzImage\n");
    uint8_t h[LX_HEADER_MIN_LEN];
    make_synth_hdr(h, 63234048u);

    lx_bzimage b;
    memset(&b, 0, sizeof(b));
    CHECK(lx_parse_bzimage(h, &b) == LX_OK, "parses a valid header");
    CHECK(b.setup_sects == 39, "setup_sects read from 0x1F1");
    CHECK(b.payload_off == 40u * 512u, "payload offset = (setup_sects+1)*512");
    CHECK(b.payload_len == 900000u * 16u, "payload length = syssize*16");
    CHECK(b.code32_start == 0x100000, "code32_start = 1 MiB");
    CHECK(b.entry64 == 0x100200, "64-bit entry = code32_start + 0x200");
    CHECK(b.init_size == 63234048u, "init_size read from 0x260");
    CHECK(b.kernel_alignment == 0x200000, "kernel_alignment = 2 MiB");
    CHECK(b.pref_address == 0x1000000ull, "pref_address = 16 MiB");
    CHECK(b.version == 0x020F, "protocol version 2.15");
    CHECK((b.xloadflags & LX_XLF_KERNEL_64) != 0, "XLF_KERNEL_64 present");
}

static void test_reject(void){
    printf("[parse] rejection paths\n");
    uint8_t h[LX_HEADER_MIN_LEN];
    lx_bzimage b;

    make_synth_hdr(h, 0x100000);
    h[LX_OFF_BOOT_FLAG + 1] = 0x00;
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_NO_BOOT_FLAG, "rejects bad boot flag");

    make_synth_hdr(h, 0x100000);
    lx_wr32(h, LX_OFF_HEADER, 0x12345678u);
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_NO_MAGIC, "rejects missing HdrS");

    make_synth_hdr(h, 0x100000);
    h[LX_OFF_SETUP_SECTS] = 200;
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_BAD_SETUP, "rejects absurd setup_sects");

    make_synth_hdr(h, 0x100000);
    lx_wr16(h, LX_OFF_VERSION, 0x0100);
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_PROTOCOL, "rejects protocol < 2.00");

    make_synth_hdr(h, 0x100000);
    lx_wr32(h, LX_OFF_INIT_SIZE, 0);
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_NO_INIT_SIZE, "rejects init_size=0");

    make_synth_hdr(h, 0x100000);
    lx_wr16(h, LX_OFF_XLOADFLAGS, 0);
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_NO_64BIT, "rejects non-64-bit kernel");

    make_synth_hdr(h, 0x100000);
    lx_wr32(h, LX_OFF_CODE32_START, 0x100800);
    CHECK(lx_parse_bzimage(h, &b) == LX_ERR_BAD_CODE32, "rejects unaligned code32_start");
}

static void test_boot_params(void){
    printf("[boot_params] zeropage layout vs svm_boot_params.h\n");
    static uint8_t bp[LX_BP_SIZE];
    uint8_t h[LX_HEADER_MIN_LEN];
    make_synth_hdr(h, 63234048u);

    lx_bp_zero(bp);
    lx_bp_copy_header(bp, h, 0x00080000u, 2048u, 0xFFu);
    lx_bp_standard_e820(bp, 256ull * 1024 * 1024);
    lx_bp_no_video(bp);

    const struct svm_boot_params* s = (const struct svm_boot_params*)bp;

    CHECK(s->sentinel == 0xFF, "sentinel @0x1EF is 0xFF");
    CHECK(s->hdr.header == LX_HDR_MAGIC, "hdr.header is HdrS");
    CHECK(s->hdr.version == 0x020F, "hdr.version copied verbatim");
    CHECK((s->hdr.loadflags & LX_LOADFLAG_LOADED_HIGH) != 0, "LOADED_HIGH set");
    CHECK(s->hdr.code32_start == 0x100000, "hdr.code32_start = 1 MiB");
    CHECK(s->hdr.cmd_line_ptr == 0x00080000u, "cmd_line_ptr written @+55");
    CHECK(s->hdr.cmdline_size == 2048u, "cmdline_size written @+71");
    CHECK(s->hdr.type_of_loader == 0xFF, "type_of_loader = 0xFF (undefined)");
    CHECK(s->e820_entries == 4, "four e820 entries");
    CHECK(s->e820_table[0].addr == 0 && s->e820_table[0].size == 0x9FC00 &&
          s->e820_table[0].type == LX_E820_RAM, "e820[0] conventional RAM");
    CHECK(s->e820_table[1].type == LX_E820_RESERVED, "e820[1] reserved EBDA");
    CHECK(s->e820_table[2].addr == 0xF0000, "e820[2] BIOS ROM @0xF0000");
    CHECK(s->e820_table[3].addr == 0x100000 &&
          s->e820_table[3].size == 255ull * 1024 * 1024,
          "e820[3] high RAM 1 MiB..256 MiB");
    CHECK((uint32_t)offsetof(struct svm_boot_params, e820_table) == LX_BP_OFF_E820_TABLE,
          "e820 table offset matches LX_BP_OFF_E820_TABLE");
}

static int test_real_image(const char* path){
    printf("[real] %s\n", path);
    FILE* f = fopen(path, "rb");
    if (!f){ printf("  SKIP  cannot open\n"); return 0; }
    static uint8_t h[LX_HEADER_MIN_LEN];
    size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    if (n < sizeof(h)){ printf("  SKIP  short read\n"); return 0; }

    lx_bzimage b;
    memset(&b, 0, sizeof(b));
    int rc = lx_parse_bzimage(h, &b);
    CHECK(rc == LX_OK, "real bzImage parses");
    if (rc != LX_OK){
        printf("  rc=%d\n", rc);
        return 1;
    }
    printf("  setup_sects=%u payload_off=%u len=%u code32=0x%X entry64=0x%X\n",
           b.setup_sects, b.payload_off, b.payload_len, b.code32_start, b.entry64);
    printf("  init_size=%u align=0x%X pref=0x%llX version=%u.%u xlf=0x%X\n",
           b.init_size, b.kernel_alignment,
           (unsigned long long)b.pref_address,
           b.version >> 8, b.version & 0xFF, b.xloadflags);
    CHECK(b.entry64 == b.code32_start + 0x200, "entry64 = code32+0x200");
    CHECK(b.init_size >= 8u * 1024 * 1024, "init_size >= 8 MiB");
    CHECK((b.kernel_alignment & (b.kernel_alignment - 1)) == 0,
          "kernel_alignment is a power of two");
    return 0;
}

int main(int argc, char** argv){
    printf("=== lx_boot.h unit test ===\n");
    test_parse();
    test_reject();
    test_boot_params();
    if (argc > 1) test_real_image(argv[1]);

    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
