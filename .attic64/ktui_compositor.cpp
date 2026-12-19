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
//  两个刻意的取舍（别当成完整 DWM）：
//   1. 字形不走 KerneTile IsGlyph atlas：内核没有 R8 atlas 打包器。PaintContext
//      把文本记成 TextRun，本层在瓦片合成后用内核 ttf_render 直接写真字形到
//      surface。占用带图元仍参与脏瓦片追踪，所以文字区域的变化会被发现。
//   2. surface 一律紧凑 (pitch == w, origin 0,0)；贴到桌面 backbuffer 的
//      偏移由 overlay() 负责，这样 ttf_render_set_surface 不必支持 pitch。
//
//  约束：单线程（KT_THREAD_LOCAL=static，线程池关闭）；kt_alloc 16B 对齐。
// =============================================================================
#include <ktui.h>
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
int   ttf_measure(const char* text, int font_size);
void  ttf_render_set_surface(const void* srf);
int   render_text_ttf(const char* text, int x, int y, int font_size,
                      uint32_t color);
}
extern "C" void* kt_alloc(size_t bytes) noexcept;
extern "C" void  kt_free(void* p) noexcept;

// 与 ttf_render.h 的 TtfSurface 二进制同构（C ABI，不 include 它的 C++ 头）。
struct TtfSurfaceBridge {
    uint32_t* pixels;
    int       w;
    int       h;
};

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

struct PrevText {
    int x, y, w, h;
};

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
    PrevText prev[16];
    int prev_n{0};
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

// 清掉上一帧字形留下的像素（字形直接写 surface，不经过瓦片路径）。
void clear_prev_text(View& v) noexcept {
    if (!v.dst) return;
    for (int i = 0; i < v.prev_n; ++i)
        fill_rect(v.dst, v.w, v.h,
                  v.prev[i].x, v.prev[i].y, v.prev[i].w, v.prev[i].h, v.bg);
    v.prev_n = 0;
}

void paint_text(View& v) noexcept {
    if (!v.dst || !ttf_render_ready()) return;
    const int n = ktui::text_run_count();
    TtfSurfaceBridge srf{v.dst, v.w, v.h};
    ttf_render_set_surface(&srf);
    for (int i = 0; i < n; ++i) {
        const ktui::TextRun& t = ktui::text_run_at(i);
        if (!t.text || !t.text[0]) continue;
        const int x = clamp_i(static_cast<int>(t.x), 0, v.w - 1);
        const int y = clamp_i(static_cast<int>(t.y), 0, v.h - 1);
        const int adv = ttf_measure(t.text, t.px);
        const int w = adv > 0 ? adv : t.px * 2;
        const int h = t.px + 4;
        render_text_ttf(t.text, x, y, t.px, t.color);
        if (v.prev_n < 16) {
            PrevText& p = v.prev[v.prev_n++];
            p.x = x - 2; p.y = y - 2; p.w = w + 6; p.h = h + 6;
        }
    }
}

// 把 RGBA8 光栅结果按脏瓦片写回 0x00RRGGBB surface。
// 只碰 dirty ids 覆盖的瓦片 —— 这是整层存在的理由。
void blit_dirty_tiles(View& v) noexcept {
    if (!v.dst || !v.rgba || !v.dirty) return;
    const uint32_t nx = v.grid.get_num_tiles_x();
    const uint32_t total = static_cast<uint32_t>(v.dirty->size());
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
                const uint32_t r = s[0], g = s[1], b = s[2];
                if (a >= 250) { *d = (r << 16) | (g << 8) | b; continue; }
                const uint32_t ob = *d;
                const uint32_t br = (ob >> 16) & 0xFFu;
                const uint32_t bg = (ob >> 8) & 0xFFu;
                const uint32_t bb = ob & 0xFFu;
                const uint32_t rr = (r * a + br * (255u - a)) / 255u;
                const uint32_t gg = (g * a + bg * (255u - a)) / 255u;
                const uint32_t bbb = (b * a + bb * (255u - a)) / 255u;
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
    v.prev_n = 0;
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

extern "C" int ktui_comp_frame(int id) {
    if (id < 1 || id > kMaxViews) return -1;
    View& v = g_views[id - 1];
    if (!v.used || !v.dst || !v.binner || !v.tracker) return -1;

    // 1. 控件树 -> 图元列表（含文本占用带 + TextRun）
    ktui::reset_text_runs();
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
    kernetile::cpu::CpuTileRasterizer::render(rp, v.rgba);

    clear_prev_text(v);
    blit_dirty_tiles(v);
    paint_text(v);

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
