// =============================================================================
//  KTUI L7 —— compositor bridge (图元 -> 脏瓦片 -> 0x00RRGGBB surface)
//
//  上游：L5 widgets -> L3 RenderNode -> L2 PaintContext -> 80B UiPrimitive
//  下游：L0 KerneTile tile binner / dirty tracker / CPU rasterizer
//
//  这一层是 M-068 说的"下一层"：把控件发出来的图元真正接进帧泵。核心收益是
//  DirtyTracker 的 16x16 脏瓦片 —— 图元不变时 render() 收到 0 个脏瓦片，
//  合成阶段一块像素都不用写。
//
//  一个刻意的取舍（别当成完整 DWM）：
//   1. 字形走 KerneTile IsGlyph atlas（M-072）：PaintContext 在 paint 阶段把
//      整串文字光栅化进 R8 atlas（font_atlas.hpp，shelf 布局 + 稳定 UV），
//      发一条 IsGlyph 图元。字形与普通图形一样进 TileBinner/DirtyTracker/
//      CpuTileRasterizer 的 16x16 脏瓦片路径，文字变化只重绘相关脏瓦片；
//      不再有"直写真字形 + 清上一帧字形"补丁。
//   2. surface 一律紧凑 (pitch == w, origin 0,0)；贴到桌面 backbuffer 的
//      偏移由 overlay() 负责。
//
//  约束：单线程（KT_THREAD_LOCAL=static，线程池关闭）；kt_alloc 16B 对齐。
// =============================================================================
#include <ktui.h>
#include <ktui/paint/font_atlas.hpp>
#include <kernetile/tile/tile_grid.hpp>
#include <kernetile/tile/tile_binner.hpp>
#include <kernetile/tile/dirty_tracker.hpp>
#include <kernetile/cpu/cpu_rasterizer.hpp>
#include <new>
#include <cstdint>
#include <cstddef>
#include <cstring>

extern "C" {
void* kmalloc(unsigned int size);
void  kfree(void* p);
int   ttf_render_ready(void);
int   ttf_render_init(int (*read_file)(int fs_type, const char* name,
                                      uint8_t* buf, int bufsize));
int   ttf_measure(const char* text, int font_size);
int   ttf_raster_mask(const char* text, int font_size,
                      uint8_t* out, int out_w, int out_h, int stride,
                      int* out_advance);
int   kern_fs_read(const char* name, unsigned char* buf, int bufsize);
}
extern "C" void* kt_alloc(size_t bytes) noexcept;
extern "C" void  kt_free(void* p) noexcept;

namespace {

// M-072 自测用字体桥：headless 里 gui_init 不跑（font=NOT INIT），atlas 自测
// 需要真字形，于是经内核 kern_fs_read（SFS，镜像里带 msyh.ttf）自举
// ttf_render_init。幂等；SFS 没有字体文件时返回非 0，自测据此跳过。
int atlas_read_file_cb(int fs_type, const char* name,
                       uint8_t* buf, int bufsize) noexcept {
    (void)fs_type;
    return kern_fs_read(name, buf, bufsize);
}

// M-072 自测用 IFontEngine（与 ktui_glue.cpp 的 NexosFontEngine 同语义：全部走
// ttf_render 的 measure/raster_mask 出口）。引擎与探针盒都必须是函数内
// static —— 内核不跑 C++ 全局构造函数（见 docs/KTUI_LAYERS.md §7）。
class CompFontEngine final : public ktui::IFontEngine {
public:
    bool ready() const noexcept override { return ttf_render_ready() != 0; }
    ktui::GlyphMetrics measure_utf8(const char* text, float size,
                                    ktui::FontWeight) const noexcept override {
        ktui::GlyphMetrics m{};
        if (!text || !ready()) return m;
        const int px = size < 1 ? 1 : (size > 72 ? 72 : static_cast<int>(size + 0.5f));
        const int w = ttf_measure(text, px);
        if (w > 0) {
            m.advance = static_cast<float>(w);
            m.width = m.advance;
            m.height = static_cast<float>(px) * 1.25f;
        }
        return m;
    }
    bool rasterize_utf8(const char* text, float size, ktui::FontWeight,
                        uint8_t* out, uint32_t out_w, uint32_t out_h,
                        uint32_t& out_advance) const noexcept override {
        out_advance = 0;
        if (!ready() || !text || !out || out_w == 0 || out_h == 0) return false;
        const int px = size < 1 ? 1 : (size > 72 ? 72 : static_cast<int>(size + 0.5f));
        int adv = 0;
        const int wrote = ttf_raster_mask(text, px, out,
                                          static_cast<int>(out_w),
                                          static_cast<int>(out_h),
                                          static_cast<int>(out_w), &adv);
        out_advance = adv > 0 ? static_cast<uint32_t>(adv) : 0u;
        return wrote != 0;
    }
};

// 探针盒：只画一条文本（或等几何的实心矩形），文字内容/矩形可换，用来验证
// 脏瓦片模型与像素等价。边界外不画任何东西，保证 prims == 1。
class TextProbeBox final : public ktui::RenderBox {
public:
    const char* text{""};
    float tx{0.0f}, ty{0.0f}, fs{14.0f};
    void perform_layout() noexcept override {}
    void paint(ktui::PaintContext& p) noexcept override {
        p.draw_text(text, {tx, ty}, fs, ktui::Color{1.0f, 1.0f, 1.0f, 1.0f});
    }
    ktui::InputMessageResult handle_input_message(const ktui::InputMessage&) noexcept override {
        return ktui::InputMessageResult::Ignored;
    }
};

class RectProbeBox final : public ktui::RenderBox {
public:
    float rx{0.0f}, ry{0.0f}, rw{0.0f}, rh{0.0f};
    void perform_layout() noexcept override {}
    void paint(ktui::PaintContext& p) noexcept override {
        p.draw_rect(kernetile::math::Rect::from_xywh(rx, ry, rw, rh),
                    ktui::Color{1.0f, 1.0f, 1.0f, 1.0f}, 0.0f);
    }
    ktui::InputMessageResult handle_input_message(const ktui::InputMessage&) noexcept override {
        return ktui::InputMessageResult::Ignored;
    }
};

} // namespace

namespace {

// ---- COM1 轮询输出（沿用 M-067/068 的自包含风格）-----------------------------
constexpr uint16_t kCom1 = 0x3F8;
inline void out8(uint16_t p, uint8_t v) noexcept {
    __asm__ __volatile__("outb %0,%1" :: "a"(v), "Nd"(p) : "memory");
}
inline uint8_t in8(uint16_t p) noexcept {
    uint8_t v = 0;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(p) : "memory");
    return v;
}
void s_init() noexcept {
    out8(kCom1 + 1, 0);
    out8(kCom1 + 3, 0x80);
    out8(kCom1, 3);
    out8(kCom1 + 1, 0);
    out8(kCom1 + 3, 3);
    out8(kCom1 + 2, 0xC7);
    out8(kCom1 + 4, 0x0B);
}
void s_putc(char c) noexcept {
    for (uint32_t i = 0; i < 100000u; ++i)
        if ((in8(kCom1 + 5) & 0x20u) != 0) break;
    out8(kCom1, static_cast<uint8_t>(c));
}
void s_puts(const char* s) noexcept {
    if (!s) return;
    while (*s) { if (*s == '\n') s_putc('\r'); s_putc(*s++); }
}
void s_dec(uint64_t v) noexcept {
    char b[24]; int n = 0;
    if (!v) { s_putc('0'); return; }
    while (v && n < 23) { b[n++] = char('0' + v % 10u); v /= 10u; }
    while (n) s_putc(b[--n]);
}
int g_ser = 0, g_pass = 0, g_fail = 0;
void ensure_ser() noexcept { if (!g_ser) { s_init(); g_ser = 1; } }
void check(bool ok, const char* what) noexcept {
    if (ok) { ++g_pass; s_puts("  [ok]   "); }
    else    { ++g_fail; s_puts("  [FAIL] "); }
    s_puts(what); s_puts("\n");
}

// ---- View ------------------------------------------------------------------
constexpr int kMaxViews = 4;
constexpr uint32_t kTile = kernetile::tile::TileGrid::TILE_SIZE;
constexpr uint32_t kBg   = 0x000E1620u;   // Fluent dark background, 0x00RRGGBB

struct View {
    uint32_t* dst{nullptr};
    int w{0}, h{0};
    ktui::RenderBox* root{nullptr};
    uint8_t* rgba{nullptr};
    kernetile::tile::TileGrid grid{0, 0};
    kernetile::tile::TileBinner* binner{nullptr};
    kernetile::tile::DirtyTracker* tracker{nullptr};
    std::vector<kernetile::core::UiPrimitive>* prims{nullptr};
    std::vector<uint32_t>* dirty{nullptr};
    uint32_t bg{kBg};
    uint32_t last_dirty{0};
    uint32_t frames{0};
    int used{0};
};

View g_views[kMaxViews];
int  g_overlay_view = 0;     // 1-based; 0 = none
int  g_desktop_view = 0;     // L9: 1-based full-screen desktop view; 0 = none
int  g_desktop_dirty = 0;    // last frame's tile count, for status/selftest
int  g_overlay_x = -1, g_overlay_y = -1;
int  g_overlay_dmg[4] = {0,0,0,0};

inline int clamp_i(int v, int lo, int hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

void fill_rect(uint32_t* dst, int w, int h, int x, int y, int rw, int rh,
               uint32_t color) noexcept {
    if (!dst || rw <= 0 || rh <= 0) return;
    const int x0 = clamp_i(x, 0, w), y0 = clamp_i(y, 0, h);
    const int x1 = clamp_i(x + rw, 0, w), y1 = clamp_i(y + rh, 0, h);
    for (int yy = y0; yy < y1; ++yy) {
        uint32_t* d = dst + static_cast<size_t>(yy) * static_cast<size_t>(w) + x0;
        for (int xx = x0; xx < x1; ++xx) *d++ = color;
    }
}

// 把 RGBA8 光栅结果按脏瓦片写回 0x00RRGGBB surface。
// 只碰 dirty ids 覆盖的瓦片 —— 这是整层存在的理由。
// M-072 两个修正：
//  1. 光栅器的 RGBA8 输出是预乘 alpha（tile_r = color*cov，见
//     cpu_rasterizer.cpp 的 blend_glyph_px / store_4px_sse2），先反预乘再按
//     straight-alpha 混合。旧代码把预乘值当 straight 用，半透明像素的有效
//     alpha 被平方（0.18 的占用带实际只有 0.032），字形 AA 边缘明显偏暗。
//  2. 混合底色必须是 v.bg 而不是 surface 上的旧像素：脏瓦片的 RGBA 是整瓦片
//     从零重算的完整内容（本层帧泵没有 IsBackdropFilter 图元，render() 恒走
//     load_from_dst=false 的整瓦片重绘），旧代码把新墨水往上一帧的墨水上叠，
//     同一瓦片每重绘一次墨水就变浓一档（自测抓到：8 -> 12 -> 14）。
void blit_dirty_tiles(View& v) noexcept {
    if (!v.dst || !v.rgba || !v.dirty) return;
    const uint32_t nx = v.grid.get_num_tiles_x();
    const uint32_t total = static_cast<uint32_t>(v.dirty->size());
    const uint32_t br0 = (v.bg >> 16) & 0xFFu;
    const uint32_t bg0 = (v.bg >> 8) & 0xFFu;
    const uint32_t bb0 = v.bg & 0xFFu;
    for (uint32_t k = 0; k < total; ++k) {
        const uint32_t tid = (*v.dirty)[k];
        const uint32_t tx = tid % nx, ty = tid / nx;
        const int x0 = static_cast<int>(tx * kTile);
        const int y0 = static_cast<int>(ty * kTile);
        const int x1 = x0 + static_cast<int>(kTile);
        const int y1 = y0 + static_cast<int>(kTile);
        for (int y = y0; y < y1 && y < v.h; ++y) {
            const uint8_t* s = v.rgba + (static_cast<size_t>(y) * v.w + x0) * 4u;
            uint32_t* d = v.dst + static_cast<size_t>(y) * v.w + x0;
            for (int x = x0; x < x1 && x < v.w; ++x, s += 4, ++d) {
                const uint32_t a = s[3];
                if (a == 0) { *d = v.bg; continue; }
                if (a >= 250) {
                    *d = (static_cast<uint32_t>(s[0]) << 16) |
                         (static_cast<uint32_t>(s[1]) << 8) | s[2];
                    continue;
                }
                const uint32_t r = (static_cast<uint32_t>(s[0]) * 255u + a / 2u) / a;
                const uint32_t g = (static_cast<uint32_t>(s[1]) * 255u + a / 2u) / a;
                const uint32_t b = (static_cast<uint32_t>(s[2]) * 255u + a / 2u) / a;
                const uint32_t rr = (r * a + br0 * (255u - a)) / 255u;
                const uint32_t gg = (g * a + bg0 * (255u - a)) / 255u;
                const uint32_t bbb = (b * a + bb0 * (255u - a)) / 255u;
                *d = (rr << 16) | (gg << 8) | bbb;
            }
        }
    }
}

// L9: 桌面主体按脏瓦片贴回 backbuffer。首帧全屏脏，之后控件不动时 0 写入；
// 点击一个按钮只刷它覆盖的少数瓦片。dmg 返回脏瓦片合并 bbox，供 present 翻屏。
int desktop_blit(View& v, uint32_t* bb, int w, int h, int* dmg) noexcept {
    if (!v.dst || !v.dirty) return 0;
    const uint32_t nx = v.grid.get_num_tiles_x();
    const uint32_t total = static_cast<uint32_t>(v.dirty->size());
    if (!total) return 0;
    int bx0 = w, by0 = h, bx1 = 0, by1 = 0;
    for (uint32_t k = 0; k < total; ++k) {
        const uint32_t tid = (*v.dirty)[k];
        const uint32_t tx = tid % nx, ty = tid / nx;
        const int x0 = static_cast<int>(tx * kTile);
        const int y0 = static_cast<int>(ty * kTile);
        const int x1 = x0 + static_cast<int>(kTile);
        const int y1 = y0 + static_cast<int>(kTile);
        if (x0 < bx0) bx0 = x0;
        if (y0 < by0) by0 = y0;
        if (x1 > bx1) bx1 = x1;
        if (y1 > by1) by1 = y1;
        for (int y = y0; y < y1 && y < v.h && y < h; ++y) {
            const uint32_t* s = v.dst + static_cast<size_t>(y) * v.w + x0;
            uint32_t* d = bb + static_cast<size_t>(y) * w + x0;
            for (int x = x0; x < x1 && x < v.w && x < w; ++x) d[x] = s[x];
        }
    }
    if (dmg && bx1 > bx0 && by1 > by0) {
        dmg[0] = bx0; dmg[1] = by0;
        dmg[2] = bx1 - bx0; dmg[3] = by1 - by0;
    }
    return static_cast<int>(total);
}

} // namespace

// ---- Public C API -----------------------------------------------------------

extern "C" int ktui_comp_create(int w, int h, uint32_t* dst) {
    ensure_ser();
    if (w <= 0 || h <= 0 || w > 1024 || h > 768 || !dst) return 0;
    int slot = -1;
    for (int i = 0; i < kMaxViews; ++i)
        if (!g_views[i].used) { slot = i; break; }
    if (slot < 0) return 0;

    View& v = g_views[slot];
    const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    v.rgba = static_cast<uint8_t*>(kt_alloc(bytes));
    if (!v.rgba) return 0;
    memset(v.rgba, 0, static_cast<unsigned>(bytes));

    v.grid = kernetile::tile::TileGrid(static_cast<uint32_t>(w),
                                       static_cast<uint32_t>(h));
    const size_t cap = v.grid.get_total_tiles() + 8u;
    void* pb = kt_alloc(sizeof(kernetile::tile::TileBinner));
    void* pt = kt_alloc(sizeof(kernetile::tile::DirtyTracker));
    void* pp = kt_alloc(sizeof(std::vector<kernetile::core::UiPrimitive>));
    void* pd = kt_alloc(sizeof(std::vector<uint32_t>));
    if (!pb || !pt || !pp || !pd) {
        kt_free(pb); kt_free(pt); kt_free(pp); kt_free(pd);
        kt_free(v.rgba); v.rgba = nullptr;
        return 0;
    }
    v.binner  = new (pb) kernetile::tile::TileBinner(cap);
    v.tracker = new (pt) kernetile::tile::DirtyTracker(cap);
    v.prims   = new (pp) std::vector<kernetile::core::UiPrimitive>();
    v.dirty   = new (pd) std::vector<uint32_t>();
    v.prims->reserve(256);
    v.dirty->reserve(cap);

    v.dst = dst;
    v.w = w; v.h = h;
    v.root = nullptr;
    v.last_dirty = 0;
    v.frames = 0;
    v.used = 1;
    fill_rect(dst, w, h, 0, 0, w, h, v.bg);
    return slot + 1;
}

extern "C" void ktui_comp_attach(int id, void* root) {
    if (id < 1 || id > kMaxViews) return;
    g_views[id - 1].root = static_cast<ktui::RenderBox*>(root);
}

// M-072: 销毁视图并归还其堆资源（自测探针视图用完即回收，别占着 kMaxViews
// 的 4 个槽位 —— test_ktui_comp.py 断言 demo 后 views=2）。
extern "C" void ktui_comp_destroy(int id) {
    if (id < 1 || id > kMaxViews) return;
    View& v = g_views[id - 1];
    if (!v.used) return;
    if (g_overlay_view == id) { g_overlay_view = 0; g_overlay_x = g_overlay_y = -1; }
    if (g_desktop_view == id) g_desktop_view = 0;
    if (v.binner)   { v.binner->~TileBinner();   kt_free(v.binner); }
    if (v.tracker)  { v.tracker->~DirtyTracker(); kt_free(v.tracker); }
    if (v.prims)    { v.prims->~vector();         kt_free(v.prims); }
    if (v.dirty)    { v.dirty->~vector();         kt_free(v.dirty); }
    if (v.rgba)     kt_free(v.rgba);
    v = View{};
}

extern "C" int ktui_comp_frame(int id) {
    if (id < 1 || id > kMaxViews) return -1;
    View& v = g_views[id - 1];
    if (!v.used || !v.dst || !v.binner || !v.tracker) return -1;

    // 1. 控件树 -> 图元列表（文字已在 paint 阶段发成 IsGlyph 图元 + 打包进 R8 atlas）
    v.prims->clear();
    if (v.root) {
        v.root->layout_tree(ktui::BoxConstraints::loose(
            {static_cast<float>(v.w), static_cast<float>(v.h)}));
        ktui::PaintContext ctx(v.prims);
        v.root->paint_tree(ctx);
    }

    // 2. bin -> dirty track
    std::span<const kernetile::core::UiPrimitive> prims(
        v.prims->data(), v.prims->size());
    const auto& bin = v.binner->bin_primitives(v.grid, prims, true, {});
    const auto& trk = v.tracker->update(
        v.grid,
        std::span<const kernetile::core::TileHeader>(bin.headers.data(),
                                                      bin.headers.size()),
        std::span<const uint32_t>(bin.indices.data(), bin.indices.size()),
        prims, {});
    v.dirty->clear();
    v.dirty->reserve(trk.dirty_tiles.size());
    for (size_t i = 0; i < trk.dirty_tiles.size(); ++i)
        v.dirty->push_back(trk.dirty_tiles[i].tile_id);

    // 3. 光栅化（只有脏瓦片真正参与）+ 按脏瓦片合成
    kernetile::cpu::CpuTileRasterizer::RenderParams rp{};
    rp.width  = static_cast<uint32_t>(v.w);
    rp.height = static_cast<uint32_t>(v.h);
    rp.primitives  = prims;
    rp.tile_indices = std::span<const uint32_t>(bin.indices.data(),
                                                bin.indices.size());
    rp.tile_headers = std::span<const kernetile::core::TileHeader>(
        bin.headers.data(), bin.headers.size());
    rp.dirty_tiles = std::span<const uint32_t>(v.dirty->data(), v.dirty->size());
    rp.thread_count = 1;
    rp.output_bgra8 = false;
    rp.enable_dithering = false;
    rp.enable_font_gamma = true;
    rp.enable_acrylic_grain = false;
    // M-072: 字形 R8 atlas 进 IsGlyph 通道（PaintContext 已在 paint 阶段把
    // 图元连同 UV 一起发进 prims）。这里把图集像素交给光栅器，字形和普通
    // 图形一样只重绘脏瓦片，不再有"直写 + 清上一帧字形"补丁。
    rp.atlas_pixels = ktui::font_atlas::pixels();
    rp.atlas_width  = ktui::font_atlas::width();
    rp.atlas_height = ktui::font_atlas::height();
    kernetile::cpu::CpuTileRasterizer::render(rp, v.rgba);

    blit_dirty_tiles(v);

    v.last_dirty = static_cast<uint32_t>(v.dirty->size());
    ++v.frames;
    return static_cast<int>(v.last_dirty);
}

// 桌面 overlay：把 1 号 view 的紧凑 surface 贴到 backbuffer 右上角，
// 并把覆盖矩形作为 damage 返回（调用方 dirty_add 它）。
extern "C" int ktui_comp_overlay(uint32_t* bb, int w, int h, int* dmg) {
    if (!bb || w <= 0 || h <= 0) return 0;

    // L9: 桌面主体绑定后走全屏脏瓦片路径；未绑定时维持 L7 右上角 overlay。
    if (g_desktop_view >= 1 && g_desktop_view <= kMaxViews) {
        View& dv = g_views[g_desktop_view - 1];
        if (dv.used && dv.dst) {
            ktui_comp_frame(g_desktop_view);
            g_desktop_dirty = static_cast<int>(dv.last_dirty);
            return desktop_blit(dv, bb, w, h, dmg);
        }
    }

    if (g_overlay_view < 1 || g_overlay_view > kMaxViews) return 0;
    View& v = g_views[g_overlay_view - 1];
    if (!v.used || !v.dst) return 0;

    // 让绑定的控件树每帧前进一次；脏瓦片追踪在图元不变时会自动零写入。
    ktui_comp_frame(g_overlay_view);

    const int x0 = clamp_i(w - v.w - 12, 0, w - 1);
    const int y0 = 12;
    if (x0 != g_overlay_x || y0 != g_overlay_y) {
        // 位置变化：整块旧矩形也要翻
        if (g_overlay_x >= 0 && g_overlay_dmg[2] > 0) {
            if (dmg) { dmg[0] = g_overlay_dmg[0]; dmg[1] = g_overlay_dmg[1];
                       dmg[2] = g_overlay_dmg[2]; dmg[3] = g_overlay_dmg[3]; }
        }
        g_overlay_x = x0; g_overlay_y = y0;
    }
    const int cw = v.w < w - x0 ? v.w : w - x0;
    const int ch = v.h < h - y0 ? v.h : h - y0;
    for (int y = 0; y < ch; ++y) {
        const uint32_t* s = v.dst + static_cast<size_t>(y) * v.w;
        uint32_t* d = bb + static_cast<size_t>(y0 + y) * w + x0;
        for (int x = 0; x < cw; ++x) d[x] = s[x];
    }
    if (dmg) { dmg[0] = x0; dmg[1] = y0; dmg[2] = cw; dmg[3] = ch; }
    g_overlay_dmg[0] = x0; g_overlay_dmg[1] = y0;
    g_overlay_dmg[2] = cw; g_overlay_dmg[3] = ch;
    return 1;
}

extern "C" void ktui_comp_set_overlay(int id) {
    g_overlay_view = (id >= 1 && id <= kMaxViews) ? id : 0;
}

// L9: 桌面主体视图。绑定后 ktui_comp_overlay() 走全屏脏瓦片路径，L8 输入
// 路由也自动指向桌面控件树（overlay_rect 返回全屏矩形）。
extern "C" void ktui_comp_desktop_bind(int id) {
    g_desktop_view = (id >= 1 && id <= kMaxViews) ? id : 0;
}
extern "C" int ktui_comp_desktop_active(void) { return g_desktop_view; }

// L8 input routing：把 overlay 的屏幕矩形和控件树根交给路由层。
// out == nullptr 时只回答"当前是否有可路由的 overlay"（供热路径快速判断）。
extern "C" int ktui_comp_overlay_rect(int* out) {
    const int id = (g_desktop_view >= 1 && g_desktop_view <= kMaxViews)
                   ? g_desktop_view : g_overlay_view;
    if (id < 1 || id > kMaxViews) return 0;
    View& v = g_views[id - 1];
    if (!v.used || !v.dst) return 0;
    if (g_desktop_view >= 1) {
        // 桌面主体：左上 (0,0)，尺寸即 view 尺寸。
        if (out) { out[0] = 0; out[1] = 0; out[2] = v.w; out[3] = v.h; }
        return 1;
    }
    if (g_overlay_x < 0 || g_overlay_y < 0) return 0;
    if (out) { out[0] = g_overlay_x; out[1] = g_overlay_y;
               out[2] = v.w; out[3] = v.h; }
    return 1;
}

extern "C" void* ktui_comp_overlay_root(void) {
    const int id = (g_desktop_view >= 1 && g_desktop_view <= kMaxViews)
                   ? g_desktop_view : g_overlay_view;
    if (id < 1 || id > kMaxViews) return nullptr;
    View& v = g_views[id - 1];
    return v.used ? static_cast<void*>(v.root) : nullptr;
}

// 桌面演示：VStack(Label + Button + Checkbox + Toggle + Slider)，贴到右上角。
extern "C" int ktui_comp_demo(void) {
    ensure_ser();
    if (g_overlay_view > 0) {
        s_puts("[KTUI-COMP] demo already attached, view=");
        s_dec(static_cast<uint64_t>(g_overlay_view)); s_puts("\n");
        return g_overlay_view;
    }
    constexpr int DW = 320, DH = 200;
    uint32_t* srf = static_cast<uint32_t*>(kt_alloc(DW * DH * 4u));
    if (!srf) { s_puts("[KTUI-COMP] demo surface OOM\n"); return 0; }
    memset(srf, 0, static_cast<unsigned>(DW * DH * 4u));
    const int id = ktui_comp_create(DW, DH, srf);
    if (id <= 0) { s_puts("[KTUI-COMP] demo view OOM\n"); return 0; }

    // 控件对象必须是静态生命期：RenderNode 树在每帧 paint 时会读它们。
    static ktui::VStack stack;
    static ktui::Label label("KTUI L7");
    static ktui::Button button("OK");
    static ktui::Checkbox cb("Enabled");
    static ktui::ToggleSwitch toggle;
    static ktui::Slider slider;
    static bool built = false;
    if (!built) {
        stack.data.spacing = 8;
        stack.add(&label); stack.add(&button); stack.add(&cb);
        stack.add(&toggle); stack.add(&slider);
        built = true;
    }
    auto* root = stack.create_render_node();
    root->set_bounds(kernetile::math::Rect{0, 0, 0, 0});
    stack.sync(*root);
    ktui_comp_attach(id, root);
    ktui_comp_set_overlay(id);
    ktui_comp_frame(id);
    s_puts("[KTUI-COMP] demo attached to overlay view ");
    s_dec(static_cast<uint64_t>(id)); s_puts("\n");
    return id;
}

extern "C" void ktui_comp_stats(int* out) {
    if (!out) return;
    for (int i = 0; i < 8; ++i) out[i] = 0;
    int n = 0;
    for (int i = 0; i < kMaxViews; ++i) if (g_views[i].used) ++n;
    out[0] = n;
    out[1] = g_overlay_view;
    out[2] = g_overlay_x;
    out[3] = g_overlay_y;
    out[4] = g_desktop_view;
    out[5] = g_desktop_dirty;
}

// ---- 自测：验证脏瓦片收益 + 真实像素 ----------------------------------------
extern "C" int ktui_comp_selftest(void) {
    ensure_ser();
    g_pass = 0; g_fail = 0;
    s_puts("[KTUI-COMP] L7 compositor selftest\n");

    // 测试 surface 走堆，不进 .bss（HEAP_START 上方只有几 KiB 余量）。
    constexpr int TW = 128, TH = 96;
    uint32_t* srf = static_cast<uint32_t*>(kt_alloc(TW * TH * 4u));
    check(srf != nullptr, "test surface allocated on heap");
    if (!srf) return 0;
    memset(srf, 0, static_cast<unsigned>(TW * TH * 4u));
    const int id = ktui_comp_create(TW, TH, srf);
    check(id > 0, "view created (tile grid 8x6 = 48 tiles)");
    if (id <= 0) return 0;

    ktui::Label label("KTUI");
    ktui::Button button("OK");
    ktui::Checkbox cb("On");
    ktui::VStack stack;
    stack.data.spacing = 6;
    stack.add(&label); stack.add(&button); stack.add(&cb);
    auto* root = stack.create_render_node();
    root->set_bounds(kernetile::math::Rect{0, 0, 0, 0});
    stack.sync(*root);
    ktui_comp_attach(id, root);

    const int d1 = ktui_comp_frame(id);
    s_puts("  frame1 dirty tiles = "); s_dec(static_cast<uint64_t>(d1)); s_puts("\n");
    check(d1 > 0, "first frame rasterises dirty tiles");

    const int d2 = ktui_comp_frame(id);
    s_puts("  frame2 dirty tiles = "); s_dec(static_cast<uint64_t>(d2)); s_puts("\n");
    check(d2 == 0, "unchanged widget tree -> zero dirty tiles (core win)");

    // 改控件状态再跑一帧：脏瓦片应局部化（远小于 48）。
    auto* cr = static_cast<ktui::RenderCheckbox*>(root->first_child()
                  ->next_sibling()->next_sibling()->as_render_box());
    cr->data.checked = !cr->data.checked;
    cr->mark_needs_paint();
    const int d3 = ktui_comp_frame(id);
    s_puts("  frame3 dirty tiles = "); s_dec(static_cast<uint64_t>(d3)); s_puts(" of 48\n");
    check(d3 > 0 && d3 < 48, "one widget toggled -> local dirty tiles only");

    // 像素：Button 的描边/底色应出现在合成 surface 上。
    int nonbg = 0;
    for (int y = 0; y < TH; ++y)
        for (int x = 0; x < TW; ++x)
            if (srf[y * TW + x] != kBg) ++nonbg;
    s_puts("  non-background pixels = "); s_dec(static_cast<uint64_t>(nonbg)); s_puts("\n");
    check(nonbg > 200, "compositor wrote real pixels into surface");

    // =========================================================================
    // M-072 atlas section：IsGlyph 走脏瓦片路径的验收
    // =========================================================================
    s_puts("[KTUI-COMP] atlas selftest (M-072)\n");
    static CompFontEngine s_probe_font;
    ktui::set_font_engine(&s_probe_font);
    if (!ttf_render_ready()) ttf_render_init(&atlas_read_file_cb);
    s_puts("  atlas font=");
    s_puts(ttf_render_ready() ? "READY\n" : "UNAVAILABLE\n");
    check(ttf_render_ready() != 0, "ttf_render self-initialized from SFS (msyh.ttf)");

    if (ttf_render_ready()) {
        // ---- (a) 打包 12 个字形：无重叠 + UV 可回读 + 复请求 UV 稳定 ---------
        constexpr int kPackN = 12;
        ktui::font_atlas::GlyphRegion regs[kPackN];
        char namebuf[16];
        bool all = true;
        for (int i = 0; i < kPackN; ++i) {
            namebuf[0] = 'G'; namebuf[1] = 'L'; namebuf[2] = 'Y'; namebuf[3] = 'P';
            namebuf[4] = 'H'; namebuf[5] = char('0' + i / 10);
            namebuf[6] = char('0' + i % 10); namebuf[7] = '\0';
            if (!ktui::font_atlas::ensure_glyph(namebuf, 14, regs[i])) { all = false; break; }
        }
        check(all, "atlas packed 12 distinct strings");
        const ktui::font_atlas::Atlas* at = ktui::font_atlas::atlas_ptr();
        bool ov = false;
        if (at) {
            for (uint32_t i = 0; i < ktui::font_atlas::kMaxSlots && !ov; ++i) {
                if (!at->slots[i].key) continue;
                for (uint32_t j = i + 1; j < ktui::font_atlas::kMaxSlots && !ov; ++j) {
                    if (!at->slots[j].key) continue;
                    const auto& A = at->slots[i]; const auto& B = at->slots[j];
                    if (A.x < B.x + B.w && B.x < A.x + A.w &&
                        A.y < B.y + B.h && B.y < A.y + A.h) ov = true;
                }
            }
        }
        check(at != nullptr && !ov, "atlas slot content rects do not overlap");
        namebuf[5] = '0'; namebuf[6] = '0';
        ktui::font_atlas::GlyphRegion again{};
        const bool again_ok = ktui::font_atlas::ensure_glyph(namebuf, 14, again);
        check(again_ok && again.u0 == regs[0].u0 && again.v0 == regs[0].v0 &&
              again.u1 == regs[0].u1 && again.v1 == regs[0].v1 &&
              again.content_w == regs[0].content_w,
              "atlas UV identical across re-request (DirtyTracker needs stable UV)");

        // ---- (b)(c)(d) 探针视图：文字帧 vs 等几何纯图形帧 --------------------
        constexpr int PW = 128, PH = 96;    // 8x6 = 48 tiles
        uint32_t* srfT = static_cast<uint32_t*>(kt_alloc(PW * PH * 4u));
        uint32_t* srfR = static_cast<uint32_t*>(kt_alloc(PW * PH * 4u));
        check(srfT != nullptr && srfR != nullptr, "probe surfaces allocated on heap");
        if (srfT && srfR) {
            memset(srfT, 0, static_cast<unsigned>(PW * PH * 4u));
            memset(srfR, 0, static_cast<unsigned>(PW * PH * 4u));
            const int idT = ktui_comp_create(PW, PH, srfT);
            const int idR = ktui_comp_create(PW, PH, srfR);
            check(idT > 0 && idR > 0, "probe views created");

            static TextProbeBox s_tbox;
            static RectProbeBox s_rbox;
            s_tbox.tx = 10.0f; s_tbox.ty = 10.0f; s_tbox.fs = 14.0f;
            s_rbox.rx = 10.0f; s_rbox.ry = 10.0f;
            const int pxv = 14;
            const int chh = static_cast<int>(static_cast<float>(pxv) * 1.4f) + 4;

            s_tbox.text = "AAAA";
            const int cwA = ttf_measure("AAAA", pxv) + 4;
            s_rbox.rw = static_cast<float>(cwA);
            s_rbox.rh = static_cast<float>(chh);
            auto* rootT = &s_tbox;
            auto* rootR = &s_rbox;
            rootT->set_bounds(kernetile::math::Rect{0, 0, static_cast<float>(PW), static_cast<float>(PH)});
            rootR->set_bounds(kernetile::math::Rect{0, 0, static_cast<float>(PW), static_cast<float>(PH)});
            ktui_comp_attach(idT, rootT);
            ktui_comp_attach(idR, rootR);

            // 瓦片期望数：复刻 TileGrid::get_intersecting_tiles 的半开区间语义。
            auto tiles_of = [&](float x, float y, float w, float h) -> int {
                const float ex = x + w - 0.001f, ey = y + h - 0.001f;
                int tx0 = static_cast<int>(x) / 16, ty0 = static_cast<int>(y) / 16;
                int tx1 = static_cast<int>(ex) / 16, ty1 = static_cast<int>(ey) / 16;
                if (tx0 < 0) tx0 = 0;
                if (ty0 < 0) ty0 = 0;
                if (tx1 > 7) tx1 = 7;
                if (ty1 > 5) ty1 = 5;
                if (tx1 < tx0 || ty1 < ty0) return 0;
                return (tx1 - tx0 + 1) * (ty1 - ty0 + 1);
            };
            const int exp1 = tiles_of(10.0f, 10.0f, static_cast<float>(cwA), static_cast<float>(chh));

            const int d1t = ktui_comp_frame(idT);
            const int d1r = ktui_comp_frame(idR);
            s_puts("  atlas frame1 dirty: text="); s_dec(static_cast<uint64_t>(d1t));
            s_puts(" rect="); s_dec(static_cast<uint64_t>(d1r)); s_puts("\n");
            check(d1t == exp1 && d1r == exp1,
                  "frame1: text and rect frames dirty the same tile count (same model)");

            const int d2t = ktui_comp_frame(idT);
            const int d2r = ktui_comp_frame(idR);
            s_puts("  atlas frame2 dirty: text="); s_dec(static_cast<uint64_t>(d2t));
            s_puts(" rect="); s_dec(static_cast<uint64_t>(d2r)); s_puts("\n");
            check(d2t == 0 && d2r == 0,
                  "frame2: static text -> zero dirty tiles (UV stable end to end)");

            // (b) 单字形变化：仅相关瓦片。文字 "AAAA"->"AAAB"；矩形同步换成
            // "AAAB" 的等几何矩形 —— 两视图图元几何变化完全一致，脏瓦片数必须相等。
            s_tbox.text = "AAAB";
            s_tbox.mark_paint();
            const int cwB = ttf_measure("AAAB", pxv) + 4;
            s_rbox.rw = static_cast<float>(cwB);
            s_rbox.mark_paint();
            const float u0x = 10.0f, u1x = 10.0f + static_cast<float>(cwA > cwB ? cwA : cwB);
            const int exp3 = tiles_of(u0x, 10.0f, u1x - u0x, static_cast<float>(chh));
            const int d3t = ktui_comp_frame(idT);
            const int d3r = ktui_comp_frame(idR);
            s_puts("  atlas frame3 dirty: text="); s_dec(static_cast<uint64_t>(d3t));
            s_puts(" rect="); s_dec(static_cast<uint64_t>(d3r));
            s_puts(" expected="); s_dec(static_cast<uint64_t>(exp3)); s_puts("\n");
            check(d3t == d3r && d3t == exp3 && d3t < exp1 * 3,
                  "frame3: one glyph change dirties exactly the union tiles (same model as rect)");

            // (c) 像素等价：新路径 vs 旧直写路径的参考混合（白墨水）。
            //     先把文字换回 "AAAA" 渲染一帧（等价基准帧），mask 用同一
            //     ttf_raster_mask 源；参考按旧 L7 的 blit 语义（预乘 RGBA8 +
            //     a>=250 直写，否则反预乘后 straight 混合）逐像素计算。
            s_tbox.text = "AAAA";
            s_tbox.mark_paint();
            ktui_comp_frame(idT);
            const int cwM = cwA;
            uint8_t* mask = static_cast<uint8_t*>(kt_alloc(static_cast<size_t>(cwM) * chh));
            check(mask != nullptr, "equivalence mask allocated");
            if (mask) {
                memset(mask, 0, static_cast<size_t>(cwM) * chh);
                int advm = 0;
                ttf_raster_mask("AAAA", pxv, mask, cwM, chh, cwM, &advm);
                const uint32_t br0 = (kBg >> 16) & 0xFFu, bg0 = (kBg >> 8) & 0xFFu, bb0 = kBg & 0xFFu;
                int cmp = 0, bad = 0, worst = 0;
                uint64_t acc = 0;
                int covered = 0, cover_bad = 0;
                for (int v = 0; v < chh; ++v) {
                    for (int u = 0; u < cwM; ++u) {
                        const int m = mask[v * cwM + u];
                        if (m == 0) continue;
                        ++cmp;
                        const uint32_t act = srfT[(10 + v) * PW + (10 + u)];
                        // 参考值 = 旧直写路径的 blit 语义：光栅器 RGBA8 是预乘
                        // （白墨水时 s0..s2 = m），a>=250 直写，否则反预乘
                        // (得到 255 = 白) 再与 0x00RRGGBB 背景做 straight 混合。
                        uint32_t er, eg, eb;
                        if (m >= 250) {
                            er = eg = eb = static_cast<uint32_t>(m);
                        } else {
                            er = (255u * static_cast<uint32_t>(m) + br0 * (255u - static_cast<uint32_t>(m))) / 255u;
                            eg = (255u * static_cast<uint32_t>(m) + bg0 * (255u - static_cast<uint32_t>(m))) / 255u;
                            eb = (255u * static_cast<uint32_t>(m) + bb0 * (255u - static_cast<uint32_t>(m))) / 255u;
                        }
                        int dr2 = static_cast<int>((act >> 16) & 0xFFu) - static_cast<int>(er);
                        int dg2 = static_cast<int>((act >> 8) & 0xFFu) - static_cast<int>(eg);
                        int db2 = static_cast<int>(act & 0xFFu) - static_cast<int>(eb);
                        if (dr2 < 0) dr2 = -dr2;
                        if (dg2 < 0) dg2 = -dg2;
                        if (db2 < 0) db2 = -db2;
                        const int mx = dr2 > dg2 ? (dr2 > db2 ? dr2 : db2)
                                                 : (dg2 > db2 ? dg2 : db2);
                        if (mx > worst) worst = mx;
                        acc += static_cast<uint64_t>(mx);
                        if (mx > 8) ++bad;
                        if (m == 255) { ++covered; if (mx > 2) ++cover_bad; }
                    }
                }
                s_puts("  atlas glyph pixels="); s_dec(static_cast<uint64_t>(cmp));
                s_puts(" worst_delta="); s_dec(static_cast<uint64_t>(worst));
                s_puts(" over8="); s_dec(static_cast<uint64_t>(bad));
                s_puts(" mean_x100=");
                s_dec(cmp > 0 ? (acc * 100u) / static_cast<uint64_t>(cmp) : 0u);
                s_puts("\n");
                check(cmp > 100 && static_cast<uint64_t>(bad) * 50u <= static_cast<uint64_t>(cmp),
                      "glyph pixels match direct-write reference (>=98% within delta 8)");
                check(covered == 0 || static_cast<uint64_t>(cover_bad) * 100u <= static_cast<uint64_t>(covered),
                      "fully-covered glyph pixels match ttf_blit color (delta<=2)");
                kt_free(mask);
            }

            // (d) 清帧补丁删除后无残影：文字 "AAAA" -> "I"（更短更窄）。
            //     (c) 的基准帧已经把 "AAAA" 画在 srfT 上；记下最右非背景字形
            //     像素，切文字后它必须回到背景色。
            int gx = -1, gy = -1;
            for (int y = 10; y < 10 + chh && gx < 0; ++y) {
                for (int x = 10 + cwA - 1; x >= 10; --x) {
                    if (srfT[y * PW + x] != kBg) { gx = x; gy = y; break; }
                }
            }
            s_tbox.text = "I";
            s_tbox.mark_paint();
            const int cwI = ttf_measure("I", pxv) + 4;
            const int d4 = ktui_comp_frame(idT);
            s_puts("  atlas frame4 dirty="); s_dec(static_cast<uint64_t>(d4));
            s_puts(" ghost_probe="); s_dec(static_cast<uint64_t>(gx));
            s_puts(","); s_dec(static_cast<uint64_t>(gy)); s_puts("\n");
            bool ghost_free = gx >= 0 && srfT[gy * PW + gx] == kBg;
            // 整个旧矩形减去新矩形的部分也必须是背景色。
            for (int y = 10; y < 10 + chh && ghost_free; ++y)
                for (int x = 10 + cwI; x < 10 + cwA; ++x)
                    if (srfT[y * PW + x] != kBg) { ghost_free = false; break; }
            check(ghost_free && d4 > 0,
                  "text swap leaves no ghost pixels (clear-frame patch deleted)");
            s_puts("  atlas done\n");

            // 探针视图用完即回收：还给后续 ktui comp-demo 干净的槽位
            // （test_ktui_comp.py 断言 demo 后 views=2）。
            ktui_comp_destroy(idT);
            ktui_comp_destroy(idR);
        }
    }

    s_puts("[KTUI-COMP] selftest "); s_dec(static_cast<uint64_t>(g_pass));
    s_puts(" passed, "); s_dec(static_cast<uint64_t>(g_fail)); s_puts(" failed\n");
    return g_fail == 0 ? 1 : 0;
}

extern "C" void ktui_comp_status(void) {
    ensure_ser();
    s_puts("[KTUI-COMP] views=");
    int out[8] = {0};
    ktui_comp_stats(out);
    s_dec(static_cast<uint64_t>(out[0]));
    s_puts(" overlay="); s_dec(static_cast<uint64_t>(out[1]));
    s_puts(" font=");
    s_puts(ttf_render_ready() ? "READY" : "NOT INIT");
    s_puts("\n");
    for (int i = 0; i < kMaxViews; ++i) {
        const View& v = g_views[i];
        if (!v.used) continue;
        s_puts("  view "); s_dec(static_cast<uint64_t>(i + 1));
        s_puts(": "); s_dec(static_cast<uint64_t>(v.w)); s_puts("x");
        s_dec(static_cast<uint64_t>(v.h));
        s_puts(" tiles="); s_dec(static_cast<uint64_t>(v.grid.get_total_tiles()));
        s_puts(" last_dirty="); s_dec(static_cast<uint64_t>(v.last_dirty));
        s_puts(" frames="); s_dec(static_cast<uint64_t>(v.frames));
        s_puts("\n");
    }
}
