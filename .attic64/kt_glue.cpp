// =============================================================================
//  KerneTile (KTUI) CPU 瓦片光栅器 —— NexOS 内核胶水层  [M-067]
//
//  上游：https://github.com/Laster-dev/KerneTile  (MIT，见 third_party/kernetile/LICENSE)
//  范围：只搬纯 CPU 路径（cpu_rasterizer / tile_binner / dirty_tracker /
//        clip_stack / dual_kawase_blur）。GPU compute 后端与平台文本引擎不搬。
//
//  本文件只做三件事：
//    1. kt64_selftest()  像素级自测：bin -> track -> raster，验证渲染正确性
//                        与"脏瓦片局部更新"这一核心收益确实成立。
//    2. kt64_status()    版本 / 布局 / 容量信息。
//    3. kt64_cmd()       串口 shell 入口（`kt [selftest|status]`）。
//
//  约定（沿用 M-066 新硬件模块的自包含风格）：自带 COM1 轮询输出，
//  不引用 kernel64.cpp 的任何 static，不参与 COM1 锁。
//
//  已知约束（不要在文档里说成"完全可用"）：
//    * NEXOS_KT_NO_THREADS=1 —— 线程池走源码自带的串行回退。
//      KerneTile 原来的多线程抢占调度（Work Stealing）在 NexOS 上尚未接线。
//    * KT_THREAD_LOCAL 展开为 static —— 内核未建立 TLS。串行执行下等价，
//      但**不可在多个 CPU 上并发调用 render()**，否则 scratch 缓冲互相踩。
//      接线进 winsrv 时必须由合成器单线程持有。
//    * UiPrimitive 颜色是线性光预乘；输出是 RGBA8 **线性光值**。
//      实测：50% 白压黑底得到 128 而非 sRGB 编码后的 ~188 —— 实心图元路径
//      不做 linear->sRGB 编码（enable_font_gamma 只管字形）。NexOS 帧缓冲是
//      0x00RRGGBB 且按 sRGB 显示，**接线时必须自己补一次 linear->sRGB + 格式
//      转换**，否则整个桌面会明显偏暗。
//    * kmalloc 是 first-fit 线性扫描 + 15.875 MiB 堆。图集尺寸必须由调用方
//      显式控制（4096x4096 RGBA = 64 MiB 会直接 OOM 停机）。
// =============================================================================
#include <cstdint>
#include <cstddef>
#include <vector>
#include <span>
#include <cstring>

#include "kernetile/core/types.hpp"
#include "kernetile/core/primitives.hpp"
#include "kernetile/core/tile_header.hpp"
#include "kernetile/tile/tile_grid.hpp"
#include "kernetile/tile/tile_binner.hpp"
#include "kernetile/tile/dirty_tracker.hpp"
#include "kernetile/cpu/cpu_rasterizer.hpp"

namespace {

// ---- 自备 COM1 轮询输出 ------------------------------------------------------
constexpr uint16_t kCom1 = 0x3F8;

inline void out8(uint16_t port, uint8_t v) noexcept {
    __asm__ __volatile__("outb %0, %1" : : "a"(v), "Nd"(port) : "memory");
}
inline uint8_t in8(uint16_t port) noexcept {
    uint8_t v = 0;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

void s_init() noexcept {
    out8(kCom1 + 1, 0x00);
    out8(kCom1 + 3, 0x80);
    out8(kCom1 + 0, 0x03);
    out8(kCom1 + 1, 0x00);
    out8(kCom1 + 3, 0x03);
    out8(kCom1 + 2, 0xC7);
    out8(kCom1 + 4, 0x0B);
}

void s_putc(char c) noexcept {
    for (uint32_t spin = 0; spin < 100000u; ++spin) {
        if ((in8(kCom1 + 5) & 0x20u) != 0u) break;
    }
    out8(kCom1, static_cast<uint8_t>(c));
}

void s_puts(const char* s) noexcept {
    if (s == nullptr) return;
    while (*s != '\0') {
        if (*s == '\n') s_putc('\r');
        s_putc(*s++);
    }
}

void s_dec(uint64_t v) noexcept {
    char buf[24];
    int n = 0;
    if (v == 0) { s_putc('0'); return; }
    while (v != 0 && n < 23) {
        buf[n++] = static_cast<char>('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) s_putc(buf[--n]);
}

void s_hex(uint64_t v) noexcept {
    s_puts("0x");
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        const uint32_t nib = static_cast<uint32_t>((v >> shift) & 0xFu);
        if (nib == 0u && !started && shift != 0) continue;
        started = true;
        s_putc(nib < 10u ? static_cast<char>('0' + nib)
                         : static_cast<char>('a' + (nib - 10u)));
    }
}

int g_ser_ready = 0;
void ensure_ser() noexcept { if (!g_ser_ready) { s_init(); g_ser_ready = 1; } }

// ---- 断言 --------------------------------------------------------------------
int g_fail = 0;
int g_pass = 0;

void check(bool cond, const char* what) noexcept {
    if (cond) {
        ++g_pass;
        s_puts("  [ok]   ");
    } else {
        ++g_fail;
        s_puts("  [FAIL] ");
    }
    s_puts(what);
    s_puts("\n");
}

// ---- 测试帧缓冲 --------------------------------------------------------------
// 故意不放 .bss：内核 .bss 端点紧贴 HEAP_START(0x820000)，加 16 KiB 有顶爆风险。
// 改为自测时用 kt_alloc 从内核堆拿，用完 kt_free。
constexpr uint32_t kW = 64;
constexpr uint32_t kH = 64;
constexpr uint32_t kTileSize = kernetile::tile::TileGrid::TILE_SIZE;

uint8_t* g_fb = nullptr;

extern "C" void* kt_alloc(size_t bytes) noexcept;
extern "C" void  kt_free(void* p) noexcept;

// 造一个纯色实心矩形图元（线性光预乘）。
kernetile::core::UiPrimitive make_rect(float x0, float y0, float x1, float y1,
                                       float r, float cr, float cg, float cb,
                                       float ca) noexcept {
    kernetile::core::UiPrimitive p{};
    p.min_x = x0;  p.min_y = y0;
    p.max_x = x1;  p.max_y = y1;
    p.radius_top_left     = r;
    p.radius_top_right    = r;
    p.radius_bottom_right = r;
    p.radius_bottom_left  = r;
    // 预乘：rgb *= a
    p.color_r = cr * ca;
    p.color_g = cg * ca;
    p.color_b = cb * ca;
    p.color_a = ca;
    p.border_width = 0.0f;
    p.shadow_blur  = 0.0f;
    p.shadow_spread = 0.0f;
    p.shadow_offset_x = 0.0f;
    p.shadow_offset_y = 0.0f;
    p.flags = static_cast<uint16_t>(kernetile::core::PrimitiveFlags::HasLinearColor);
    p.clip_index = kernetile::core::INVALID_INDEX_U16;
    return p;
}

// 把 DirtyTrackingResult 的 DirtyTileInfo 列表转成 render() 要的 tile_id 列表
void collect_dirty_ids(const kernetile::tile::DirtyTrackingResult& r,
                       std::vector<uint32_t>& out) {
    out.clear();
    const size_t n = r.dirty_tiles.size();
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(r.dirty_tiles[i].tile_id);
    }
}

// 渲染一帧：bin -> track -> raster。返回本帧脏瓦片数。
uint32_t render_frame(kernetile::tile::TileBinner& binner,
                      kernetile::tile::DirtyTracker& tracker,
                      const kernetile::tile::TileGrid& grid,
                      std::span<const kernetile::core::UiPrimitive> prims,
                      std::vector<uint32_t>& dirty_ids) {
    const auto& bin = binner.bin_primitives(grid, prims, true, {});
    const auto& trk = tracker.update(grid,
                                     std::span<const kernetile::core::TileHeader>(
                                         bin.headers.data(), bin.headers.size()),
                                     std::span<const uint32_t>(
                                         bin.indices.data(), bin.indices.size()),
                                     prims, {});
    collect_dirty_ids(trk, dirty_ids);

    kernetile::cpu::CpuTileRasterizer::RenderParams rp{};
    rp.width  = kW;
    rp.height = kH;
    rp.primitives  = prims;
    rp.tile_indices = std::span<const uint32_t>(bin.indices.data(), bin.indices.size());
    rp.tile_headers = std::span<const kernetile::core::TileHeader>(
                          bin.headers.data(), bin.headers.size());
    rp.dirty_tiles  = std::span<const uint32_t>(dirty_ids.data(), dirty_ids.size());
    rp.clip_rects   = {};
    rp.atlas_pixels = nullptr;
    rp.color_atlas_pixels = nullptr;
    rp.thread_count  = 1;      // 单线程（见文件头约束）
    rp.output_bgra8  = false;  // RGBA8
    rp.enable_dithering = false;
    rp.enable_font_gamma = true;
    rp.enable_acrylic_grain = false;

    kernetile::cpu::CpuTileRasterizer::render(rp, g_fb);
    return static_cast<uint32_t>(dirty_ids.size());
}

inline const uint8_t* px(uint32_t x, uint32_t y) noexcept {
    return &g_fb[(static_cast<size_t>(y) * kW + x) * 4u];
}
} // namespace

// =============================================================================
//  对外接口（extern "C"，供 kernel64.cpp 的 shell 注册）
// =============================================================================
extern "C" {

void kt64_status(void) {
    ensure_ser();
    s_puts("[KT] KerneTile CPU tile rasterizer (vendored, MIT)\n");
    s_puts("[KT]   upstream version : ");
    s_puts(kernetile::core::kVersionString);
    s_puts("\n");
    s_puts("[KT]   UiPrimitive      : ");
    s_dec(sizeof(kernetile::core::UiPrimitive));
    s_puts(" B (GPU-mirror layout)\n");
    s_puts("[KT]   ClipRect         : ");
    s_dec(sizeof(kernetile::core::ClipRect));
    s_puts(" B\n");
    s_puts("[KT]   TileHeader       : ");
    s_dec(sizeof(kernetile::core::TileHeader));
    s_puts(" B\n");
    s_puts("[KT]   tile size        : ");
    s_dec(kTileSize);
    s_puts(" px\n");
    s_puts("[KT]   threading        : DISABLED (NEXOS_KT_NO_THREADS, serial fallback)\n");
    s_puts("[KT]   TLS              : DISABLED (KT_THREAD_LOCAL -> static, single-CPU only)\n");
}

int kt64_selftest(void) {
    ensure_ser();
    g_fail = 0;
    g_pass = 0;

    if (g_fb == nullptr) {
        g_fb = static_cast<uint8_t*>(kt_alloc(static_cast<size_t>(kW) * kH * 4u));
        if (g_fb == nullptr) {
            s_puts("[KT] selftest: framebuffer alloc failed\n");
            return 0;
        }
    }

    s_puts("[KT] selftest: bin -> track -> raster on ");
    s_dec(kW); s_puts("x"); s_dec(kH);
    s_puts(" ("); s_dec(kW / kTileSize); s_puts("x"); s_dec(kH / kTileSize);
    s_puts(" tiles)\n");

    // 布局静态断言（上游已 static_assert，这里再确认一次编译期结果）
    static_assert(sizeof(kernetile::core::UiPrimitive) == 80, "UiPrimitive must be 80 B");
    static_assert(sizeof(kernetile::core::ClipRect)    == 32, "ClipRect must be 32 B");
    static_assert(sizeof(kernetile::core::TileHeader)  == 8,  "TileHeader must be 8 B");

    const kernetile::tile::TileGrid grid(kW, kH);
    check(grid.get_total_tiles() == (kW / kTileSize) * (kH / kTileSize),
          "TileGrid tile count == 16");

    // 容量按实际瓦片数给，避免上游默认 32400 预留吃掉 ~650 KiB 内核堆
    kernetile::tile::TileBinner    binner(grid.get_total_tiles());
    kernetile::tile::DirtyTracker  tracker(grid.get_total_tiles());

    std::vector<kernetile::core::UiPrimitive> prims;
    prims.reserve(4);
    std::vector<uint32_t> dirty_ids;

    // ---- 帧 1：全屏不透明红底 + 居中圆角蓝块 ------------------------------
    std::memset(g_fb, 0, sizeof(g_fb));
    prims.clear();
    prims.push_back(make_rect(0.0f, 0.0f, 64.0f, 64.0f, 0.0f,
                              1.0f, 0.0f, 0.0f, 1.0f));           // 红底
    prims.push_back(make_rect(16.0f, 16.0f, 48.0f, 48.0f, 8.0f,
                              0.0f, 0.0f, 1.0f, 1.0f));           // 圆角蓝块

    const uint32_t d1 = render_frame(binner, tracker, grid,
                                     std::span<const kernetile::core::UiPrimitive>(
                                         prims.data(), prims.size()),
                                     dirty_ids);
    s_puts("  frame1 dirty tiles = "); s_dec(d1); s_puts("\n");
    check(d1 == grid.get_total_tiles(), "frame1: first frame marks ALL tiles dirty");

    // 角落应仍是红底（未被圆角蓝块覆盖）
    {
        const uint8_t* p = px(2, 2);
        s_puts("  px(2,2)   = "); s_dec(p[0]); s_puts(","); s_dec(p[1]);
        s_puts(","); s_dec(p[2]); s_puts(","); s_dec(p[3]); s_puts("\n");
        check(p[0] > 200u && p[1] < 60u && p[2] < 60u,
              "corner pixel is red (outside rounded rect)");
    }
    // 中心应是蓝块
    {
        const uint8_t* p = px(32, 32);
        s_puts("  px(32,32) = "); s_dec(p[0]); s_puts(","); s_dec(p[1]);
        s_puts(","); s_dec(p[2]); s_puts(","); s_dec(p[3]); s_puts("\n");
        check(p[2] > 200u && p[0] < 60u && p[1] < 60u,
              "centre pixel is blue (inside rounded rect)");
    }
    // 圆角：蓝块左上角外侧的 (17,17) 应被 SDF 圆角切掉 → 仍是红
    {
        const uint8_t* p = px(17, 17);
        s_puts("  px(17,17) = "); s_dec(p[0]); s_puts(","); s_dec(p[1]);
        s_puts(","); s_dec(p[2]); s_puts(","); s_dec(p[3]); s_puts("\n");
        check(p[0] > 180u && p[2] < 90u,
              "rounded corner is cut by SDF (not a square corner)");
    }

    // ---- 帧 2：图元完全不变 —— 脏瓦片应归零（这是移植的核心收益）--------
    const uint32_t d2 = render_frame(binner, tracker, grid,
                                     std::span<const kernetile::core::UiPrimitive>(
                                         prims.data(), prims.size()),
                                     dirty_ids);
    s_puts("  frame2 dirty tiles = "); s_dec(d2); s_puts("\n");
    check(d2 == 0u, "frame2: identical primitives -> ZERO dirty tiles");

    // ---- 帧 3：把蓝块右移 1px —— 只有覆盖到的瓦片应变脏 --------------------
    prims[1] = make_rect(17.0f, 16.0f, 49.0f, 48.0f, 8.0f,
                         0.0f, 0.0f, 1.0f, 1.0f);
    const uint32_t d3 = render_frame(binner, tracker, grid,
                                     std::span<const kernetile::core::UiPrimitive>(
                                         prims.data(), prims.size()),
                                     dirty_ids);
    s_puts("  frame3 dirty tiles = "); s_dec(d3);
    s_puts(" (of "); s_dec(grid.get_total_tiles()); s_puts(")\n");
    check(d3 > 0u && d3 < grid.get_total_tiles(),
          "frame3: 1px move dirties only a subset of tiles");

    // 局部更新后中心仍是蓝
    {
        const uint8_t* p = px(32, 32);
        check(p[2] > 200u && p[0] < 60u, "frame3: centre still blue after partial redraw");
    }

    // ---- 帧 4：换成半透明白 —— 验证预乘 alpha 混合 ------------------------
    prims.clear();
    prims.push_back(make_rect(0.0f, 0.0f, 64.0f, 64.0f, 0.0f,
                              0.0f, 0.0f, 0.0f, 1.0f));           // 黑底
    prims.push_back(make_rect(16.0f, 16.0f, 48.0f, 48.0f, 0.0f,
                              1.0f, 1.0f, 1.0f, 0.5f));           // 50% 白
    render_frame(binner, tracker, grid,
                 std::span<const kernetile::core::UiPrimitive>(prims.data(), prims.size()),
                 dirty_ids);
    {
        const uint8_t* p = px(32, 32);
        s_puts("  px(32,32) 50% white over black = ");
        s_dec(p[0]); s_puts(","); s_dec(p[1]); s_puts(","); s_dec(p[2]);
        s_puts(","); s_dec(p[3]); s_puts("\n");
        // 预乘混合：dst = src + dst*(1-a) = 0.5 + 0*(1-0.5) = 0.5 -> 128。
        //
        // 注意：这里得到 128 而不是 sRGB 编码后的 ~188，说明 **KerneTile 的
        // 实心图元路径直接输出线性光值，不做 linear->sRGB 编码**
        // （enable_font_gamma 只管字形 gamma，不影响实心填充）。
        // 接线进 winsrv 时必须自己补一次 linear->sRGB，否则整个桌面会偏暗。
        check(p[0] >= 126u && p[0] <= 130u && p[1] >= 126u && p[1] <= 130u,
              "premultiplied alpha blend = linear 0.5 (output is LINEAR, no sRGB encode)");
    }

    s_puts("[KT] selftest ");
    s_dec(static_cast<uint64_t>(g_pass));
    s_puts(" passed, ");
    s_dec(static_cast<uint64_t>(g_fail));
    s_puts(" failed\n");
    return g_fail == 0 ? 1 : 0;
}

void kt64_cmd(const char* args) {
    ensure_ser();
    if (args == nullptr || args[0] == '\0') {
        s_puts("[KT] usage: kt [selftest|status]\n");
        return;
    }
    // 简单前缀匹配
    const char* p = args;
    while (*p == ' ') ++p;
    if (p[0] == 's' && p[1] == 't') { kt64_status(); return; }
    if (p[0] == 's' && p[1] == 'e') { kt64_selftest(); return; }
    s_puts("[KT] usage: kt [selftest|status]\n");
}

} // extern "C"
