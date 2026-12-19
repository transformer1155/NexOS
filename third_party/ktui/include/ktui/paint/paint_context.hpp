#pragma once
// L2 paint: 把控件绘制调用编译成 80B UiPrimitive，交给 L0 KerneTile 光栅器。
// 上游 PaintContext 53KB 里 90% 是 scroll_blit / 缓存图 / path mutex / a11y，
// 这里只保留 8 控件实际用到的 5 个方法（实测：draw_rect/draw_text/draw_line/
// draw_inset_shadow/draw_path_stroke）。
#include <ktui/pal/types.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/theme/theme.hpp>
#include <ktui/paint/font_engine.hpp>
#include <ktui/paint/font_atlas.hpp>
#include <kernetile/core/primitives.hpp>
#include <vector>

namespace ktui {

// linear -> sRGB，M-067 硬约束：KerneTile 实心图元输出线性光，
// NexOS 帧缓冲按 sRGB 解释，不补这一步整个桌面会偏暗。
inline float linear_to_srgb(float c) noexcept {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    // 64 段线性插值 LUT：避免引入 powf（内核不链 libm）。
    // 节点值来自精确公式 1.055*c^(1/2.4)-0.055，UI 色值精度足够。
    static constexpr float kLut[65] = {
        0.000000f,0.131499f,0.193947f,0.239766f,0.277304f,0.309683f,0.338466f,0.364567f,
        0.388573f,0.410885f,0.431793f,0.451514f,0.470214f,0.488026f,0.505055f,0.521389f,
        0.537099f,0.552246f,0.566882f,0.581050f,0.594790f,0.608135f,0.621115f,0.633754f,
        0.646077f,0.658103f,0.669853f,0.681341f,0.692584f,0.703595f,0.714387f,0.724970f,
        0.735357f,0.745556f,0.755576f,0.765426f,0.775112f,0.784643f,0.794025f,0.803264f,
        0.812366f,0.821336f,0.830179f,0.838901f,0.847505f,0.855995f,0.864376f,0.872652f,
        0.880825f,0.888900f,0.896879f,0.904765f,0.912562f,0.920272f,0.927897f,0.935441f,
        0.942905f,0.950291f,0.957603f,0.964841f,0.972008f,0.979106f,0.986136f,0.993100f,
        1.000000f
    };
    const float x = c * 64.0f;
    const int i = static_cast<int>(x);
    const float f = x - static_cast<float>(i);
    return kLut[i] + (kLut[i+1] - kLut[i]) * f;
}

// ---- M-072：旧的 TextRun 直写桥已删除 -------------------------------------
// 曾经 draw_text 把文本记成 TextRun，L7 合成后在 surface 上用 ttf_render
// 直写真字形并手动清上一帧。现在字形走 R8 atlas -> IsGlyph 图元（见
// font_atlas.hpp），文字与普通图元一样进 TileBinner/DirtyTracker/CpuTile
// Rasterizer 的脏瓦片路径，直写与清帧两处补丁随之删除。

class PaintContext {
public:
    explicit PaintContext(std::vector<kernetile::core::UiPrimitive>* out) noexcept : m_out(out) {}

    void set_offset(Vec2 o) noexcept { m_off = o; }
    void set_opacity(float a) noexcept { m_opacity = a; }
    Vec2 offset() const noexcept { return m_off; }

    void draw_rect(Rect r, Color c, float radius = 0.0f, float border = 0.0f) noexcept {
        if (m_out == nullptr || r.is_empty() || c.a <= 0.0f) return;
        kernetile::core::UiPrimitive p{};
        p.min_x = r.min_x + m_off.x; p.min_y = r.min_y + m_off.y;
        p.max_x = r.max_x + m_off.x; p.max_y = r.max_y + m_off.y;
        p.radius_top_left = p.radius_top_right = p.radius_bottom_right = p.radius_bottom_left = radius;
        const float a = clamp01(c.a * m_opacity);
        p.color_r = linear_to_srgb(c.r) * a;
        p.color_g = linear_to_srgb(c.g) * a;
        p.color_b = linear_to_srgb(c.b) * a;
        p.color_a = a;
        p.border_width = border;
        p.flags = static_cast<uint16_t>(kernetile::core::PrimitiveFlags::HasLinearColor);
        p.clip_index = kernetile::core::INVALID_INDEX_U16;
        m_out->push_back(p);
    }

    void draw_line(PointF a, PointF b, Color c, float w = 1.0f) noexcept {
        // 用极扁的旋转无关矩形近似；KerneTile 无 dedicated line primitive。
        const float x0 = a.x < b.x ? a.x : b.x, x1 = a.x < b.x ? b.x : a.x;
        const float y0 = a.y < b.y ? a.y : b.y, y1 = a.y < b.y ? b.y : a.y;
        draw_rect(Rect{x0, y0 - w*0.5f, x1 + (x1-x0<0.01f?w:0), y1 + w*0.5f}, c, w*0.5f);
    }

    void draw_inset_shadow(Rect r, Color c, float blur = 4.0f, float radius = 4.0f) noexcept {
        // 内阴影 = 四条半透明边；blur 只影响 alpha（上游有解析式，这里够用）。
        const float a = c.a * 0.5f;
        Color e = c; e.a = a;
        draw_rect(Rect{r.min_x, r.min_y, r.max_x, r.min_y + blur}, e, radius);
        draw_rect(Rect{r.min_x, r.max_y - blur, r.max_x, r.max_y}, e, radius);
        draw_rect(Rect{r.min_x, r.min_y, r.min_x + blur, r.max_y}, e, radius);
        draw_rect(Rect{r.max_x - blur, r.min_y, r.max_x, r.max_y}, e, radius);
    }

    // 文本：优先走 R8 atlas（font_atlas.hpp），把整串字形打包进图集并发射一条
    // IsGlyph 图元 —— 从而进入 TileBinner / DirtyTracker / CpuTileRasterizer
    // 的脏瓦片路径，文字变化与普通图形一样只重绘脏瓦片。图集未就绪 / 已满 /
    // 光栅化失败时退化为半透明占用带（仍参与脏瓦片追踪，仅视觉上是模糊块）。
    void draw_text(const char* text, PointF pos, float size, Color color,
                   FontWeight weight = FontWeight::Regular) noexcept {
        if (m_out == nullptr || text == nullptr || text[0] == '\0') return;
        int px = size < 1 ? 1 : (size > 72 ? 72 : static_cast<int>(size + 0.5f));

        font_atlas::GlyphRegion reg{};
        if (font_atlas::ensure_glyph(text, px, reg)) {
            const float w = static_cast<float>(reg.content_w);
            const float h = static_cast<float>(reg.content_h);
            const float gx = pos.x + m_off.x, gy = pos.y + m_off.y;
            const float a = clamp01(color.a * m_opacity);
            if (a <= 0.0f) return;
            kernetile::core::UiPrimitive p{};
            p.min_x = gx; p.min_y = gy;
            p.max_x = gx + w; p.max_y = gy + h;
            // color 存 sRGB 预乘值；IsGlyph 光栅器用它作前景色。
            p.color_r = linear_to_srgb(color.r) * a;
            p.color_g = linear_to_srgb(color.g) * a;
            p.color_b = linear_to_srgb(color.b) * a;
            p.color_a = a;
            p.border_width = 0.0f;   // glyph 无描边；StemDarkening 未启用，gamma 关
            p.atlas_u0 = static_cast<uint16_t>(reg.u0 * 65535.0f + 0.5f);
            p.atlas_v0 = static_cast<uint16_t>(reg.v0 * 65535.0f + 0.5f);
            p.atlas_u1 = static_cast<uint16_t>(reg.u1 * 65535.0f + 0.5f);
            p.atlas_v1 = static_cast<uint16_t>(reg.v1 * 65535.0f + 0.5f);
            p.flags = static_cast<uint16_t>(
                kernetile::core::PrimitiveFlags::IsGlyph |
                kernetile::core::PrimitiveFlags::HasLinearColor);
            p.clip_index = kernetile::core::INVALID_INDEX_U16;
            m_out->push_back(p);
            return;
        }

        // 无字体 / 图集不可用：半透明占用带标记文本位置（自测仍可判断布局）
        IFontEngine* fe = font_engine();
        float aw = size * 0.62f * static_cast<float>(strlen_(text));
        if (fe != nullptr && fe->ready()) {
            const GlyphMetrics m = fe->measure_utf8(text, size, weight);
            if (m.advance > 0.0f && m.advance < 4096.0f) aw = m.advance;
        }
        draw_rect(Rect::from_xywh(pos.x, pos.y, aw, size * 1.25f),
                  Color{color.r, color.g, color.b, color.a * 0.18f}, 0.0f);
    }

    size_t primitive_count() const noexcept { return m_out ? m_out->size() : 0; }

private:
    static float clamp01(float v) noexcept { return v < 0 ? 0 : (v > 1 ? 1 : v); }
    static size_t strlen_(const char* s) noexcept { size_t n=0; while (s[n]) ++n; return n; }

    std::vector<kernetile::core::UiPrimitive>* m_out{nullptr};
    Vec2 m_off{0,0};
    float m_opacity{1.0f};
};

} // namespace ktui
