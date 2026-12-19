#pragma once

#include <ktui/animation/frame_clock.hpp>
#include <ktui/animation/motion_settings.hpp>
#include <ktui/core/light_mutex.hpp>
#include <ktui/pal/font_resolver.hpp>
#include <ktui/pal/platform_types.hpp>
#include <kernetile/fx/vector_path.hpp>
#include <kernetile/renderer.hpp>
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>
#include <string_view>

#if !defined(KTUI_NOINLINE)
#if defined(_MSC_VER)
#define KTUI_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define KTUI_NOINLINE __attribute__((noinline))
#else
#define KTUI_NOINLINE
#endif
#endif

namespace ktui {

using Path = kernetile::fx::VectorPath;
using PathFillRule = kernetile::fx::FillRule;

// 2D 仿射变换矩阵 (x' = a*x + c*y + tx, y' = b*x + d*y + ty)
struct Mat2D {
    float a{1.0f}, b{0.0f};
    float c{0.0f}, d{1.0f};
    float tx{0.0f}, ty{0.0f};

    [[nodiscard]] static constexpr Mat2D identity() noexcept { return {}; }

    [[nodiscard]] static constexpr Mat2D translation(float x, float y) noexcept {
        return {1.0f, 0.0f, 0.0f, 1.0f, x, y};
    }

    [[nodiscard]] static constexpr Mat2D scaling(float sx, float sy) noexcept {
        return {sx, 0.0f, 0.0f, sy, 0.0f, 0.0f};
    }

    [[nodiscard]] static Mat2D rotation(float radians) noexcept {
        const float cs = std::cos(radians);
        const float sn = std::sin(radians);
        return {cs, sn, -sn, cs, 0.0f, 0.0f};
    }

    [[nodiscard]] static Mat2D scaling_around(float sx, float sy, PointF pivot) noexcept {
        return translation(pivot.x, pivot.y) * scaling(sx, sy) * translation(-pivot.x, -pivot.y);
    }

    [[nodiscard]] static Mat2D rotation_around(float radians, PointF pivot) noexcept {
        return translation(pivot.x, pivot.y) * rotation(radians) * translation(-pivot.x, -pivot.y);
    }

    [[nodiscard]] constexpr Mat2D operator*(const Mat2D& rhs) const noexcept {
        return {
            a * rhs.a + c * rhs.b,
            b * rhs.a + d * rhs.b,
            a * rhs.c + c * rhs.d,
            b * rhs.c + d * rhs.d,
            a * rhs.tx + c * rhs.ty + tx,
            b * rhs.tx + d * rhs.ty + ty
        };
    }

    [[nodiscard]] constexpr PointF map_point(PointF p) const noexcept {
        return {a * p.x + c * p.y + tx, b * p.x + d * p.y + ty};
    }

    [[nodiscard]] Rect map_rect_aabb(const Rect& r) const noexcept {
        const PointF p0 = map_point({r.min_x, r.min_y});
        const PointF p1 = map_point({r.max_x, r.min_y});
        const PointF p2 = map_point({r.max_x, r.max_y});
        const PointF p3 = map_point({r.min_x, r.max_y});
        return {
            std::min({p0.x, p1.x, p2.x, p3.x}),
            std::min({p0.y, p1.y, p2.y, p3.y}),
            std::max({p0.x, p1.x, p2.x, p3.x}),
            std::max({p0.y, p1.y, p2.y, p3.y})
        };
    }

    [[nodiscard]] bool is_identity() const noexcept {
        return a == 1.0f && b == 0.0f && c == 0.0f && d == 1.0f && tx == 0.0f && ty == 0.0f;
    }

    [[nodiscard]] float approx_scale() const noexcept {
        const float sx = std::hypot(a, b);
        const float sy = std::hypot(c, d);
        return (sx + sy) * 0.5f;
    }
};

// UI 绘制上下文 (PaintContext)
// 负责在场景树遍历过程中累加坐标变换、级联裁剪栈与组透明度，并向底层 KerneTile 引擎发射 80B 紧致图元
class PaintContext {
public:
    explicit PaintContext(kernetile::KerneTileRenderer* renderer = nullptr,
                          float render_scale = 1.0f,
                          bool pixel_snapping = true) noexcept
        : m_renderer(renderer), m_render_scale(render_scale), m_pixel_snapping(pixel_snapping) {}

    void set_pixel_snapping(bool enabled) noexcept { m_pixel_snapping = enabled; }
    [[nodiscard]] bool pixel_snapping() const noexcept { return m_pixel_snapping; }

    void set_os_popup_surface(bool enabled) noexcept { m_os_popup_surface = enabled; }
    [[nodiscard]] bool os_popup_surface() const noexcept { return m_os_popup_surface; }

    // 视口级 Scroll-Blit 增量搬移提示 (供 CPU/GDI 后端在纯垂直滚动时通过 memmove 复用 95%+ 像素)
    struct ScrollBlitHint {
        Rect viewport_px{};
        int32_t dy_px{0};
        bool valid{false};
        bool blocked{false};
    };

    void report_scroll_blit(Rect local_safe_viewport, int32_t dy_px) noexcept {
        if (m_scroll_blit.blocked || dy_px == 0 || m_has_transform || m_opacity < 0.999f) {
            m_scroll_blit.blocked = true;
            m_scroll_blit.valid = false;
            return;
        }
        if (m_scroll_blit.valid) {
            // 同帧出现多个独立滚动区移动时保守回退全量重绘
            m_scroll_blit.blocked = true;
            m_scroll_blit.valid = false;
            return;
        }
        Rect world{
            local_safe_viewport.min_x + m_current_offset.x,
            local_safe_viewport.min_y + m_current_offset.y,
            local_safe_viewport.max_x + m_current_offset.x,
            local_safe_viewport.max_y + m_current_offset.y
        };
        if (!m_clip_stack.empty()) {
            const Rect& c = m_clip_stack.back();
            world.min_x = std::max(world.min_x, c.min_x);
            world.min_y = std::max(world.min_y, c.min_y);
            world.max_x = std::min(world.max_x, c.max_x);
            world.max_y = std::min(world.max_y, c.max_y);
        }
        if (world.max_x - world.min_x < 64.0f || world.max_y - world.min_y < 64.0f) return;
        m_scroll_blit.viewport_px = Rect{
            std::ceil(world.min_x * m_render_scale),
            std::ceil(world.min_y * m_render_scale),
            std::floor(world.max_x * m_render_scale),
            std::floor(world.max_y * m_render_scale)
        };
        m_scroll_blit.dy_px = dy_px;
        m_scroll_blit.valid = (m_scroll_blit.viewport_px.max_x - m_scroll_blit.viewport_px.min_x >= 64.0f &&
                               m_scroll_blit.viewport_px.max_y - m_scroll_blit.viewport_px.min_y >= 64.0f);
    }

    void disable_scroll_blit() noexcept {
        m_scroll_blit.blocked = true;
        m_scroll_blit.valid = false;
    }

    [[nodiscard]] const ScrollBlitHint& scroll_blit_hint() const noexcept {
        return m_scroll_blit;
    }

    // 路线 1-A / 1-B: 高频控件或滚动视图直通刷新候选登记 (仅纯 CPU/GDI 模式下供 Window 绕过整树直写 DIB)
    struct DirectRepaintCandidate {
        void* box_ptr{nullptr};
        Rect screen_rect_px{};
        Rect clip_rect_px{};
        Vec2 world_origin_logical{};
        size_t pre_prim_count{0};
        size_t post_prim_count{0};
        bool is_scroll_view{false};
        bool is_generic_widget{false};
        bool valid{false};
        bool multiple{false};
    };

    void set_local_repaint_watch(void* box_ptr) noexcept {
        m_local_repaint_watch = box_ptr;
    }

    [[nodiscard]] size_t recorded_primitive_count() const noexcept {
        return m_renderer ? m_renderer->recorded_primitive_count() : 0u;
    }

    // 路线 1-C: 通用单控件纯 CPU/GDI 局部直通重绘登记 (仅命中本帧唯一脏控件时生效，其余控件 1 周期指针比较零开销)
    void register_local_widget_repaint(void* box_ptr, Rect local_rect,
                                       size_t pre_prim_count, size_t post_prim_count) noexcept {
        if (!box_ptr || box_ptr != m_local_repaint_watch || m_has_transform || m_opacity < 0.999f ||
            m_direct_repaint.valid || m_direct_repaint.multiple) {
            return;
        }
        Rect world{
            local_rect.min_x + m_current_offset.x,
            local_rect.min_y + m_current_offset.y,
            local_rect.max_x + m_current_offset.x,
            local_rect.max_y + m_current_offset.y
        };
        Rect clip_w = world;
        if (!m_clip_stack.empty()) {
            clip_w = world.intersection(m_clip_stack.back());
        }
        if (clip_w.is_empty()) return;
        m_direct_repaint.box_ptr = box_ptr;
        m_direct_repaint.world_origin_logical = m_current_offset;
        m_direct_repaint.pre_prim_count = pre_prim_count;
        m_direct_repaint.post_prim_count = post_prim_count;
        m_direct_repaint.is_scroll_view = false;
        m_direct_repaint.is_generic_widget = true;
        m_direct_repaint.screen_rect_px = Rect{
            std::floor(world.min_x * m_render_scale),
            std::floor(world.min_y * m_render_scale),
            std::ceil(world.max_x * m_render_scale),
            std::ceil(world.max_y * m_render_scale)
        };
        m_direct_repaint.clip_rect_px = Rect{
            std::floor(clip_w.min_x * m_render_scale),
            std::floor(clip_w.min_y * m_render_scale),
            std::ceil(clip_w.max_x * m_render_scale),
            std::ceil(clip_w.max_y * m_render_scale)
        };
        m_direct_repaint.valid = (m_direct_repaint.clip_rect_px.max_x > m_direct_repaint.clip_rect_px.min_x &&
                                  m_direct_repaint.clip_rect_px.max_y > m_direct_repaint.clip_rect_px.min_y);
    }

    void register_direct_repaint_candidate(void* box_ptr, Rect local_rect,
                                           bool is_scroll_view = false,
                                           size_t pre_prim_count = 0) noexcept {
        if (!box_ptr || m_has_transform || m_opacity < 0.999f || m_direct_repaint.multiple) {
            m_direct_repaint.multiple = true;
            m_direct_repaint.valid = false;
            return;
        }
        if (m_direct_repaint.valid) {
            m_direct_repaint.multiple = true;
            m_direct_repaint.valid = false;
            return;
        }
        Rect world{
            local_rect.min_x + m_current_offset.x,
            local_rect.min_y + m_current_offset.y,
            local_rect.max_x + m_current_offset.x,
            local_rect.max_y + m_current_offset.y
        };
        Rect clip_w = world;
        if (!m_clip_stack.empty()) {
            clip_w = world.intersection(m_clip_stack.back());
        }
        if (clip_w.is_empty()) return;
        m_direct_repaint.box_ptr = box_ptr;
        m_direct_repaint.world_origin_logical = m_current_offset;
        m_direct_repaint.pre_prim_count = pre_prim_count;
        m_direct_repaint.is_scroll_view = is_scroll_view;
        m_direct_repaint.screen_rect_px = Rect{
            std::floor(world.min_x * m_render_scale + 0.5f),
            std::floor(world.min_y * m_render_scale + 0.5f),
            std::floor(world.max_x * m_render_scale + 0.5f),
            std::floor(world.max_y * m_render_scale + 0.5f)
        };
        m_direct_repaint.clip_rect_px = Rect{
            std::ceil(clip_w.min_x * m_render_scale),
            std::ceil(clip_w.min_y * m_render_scale),
            std::floor(clip_w.max_x * m_render_scale),
            std::floor(clip_w.max_y * m_render_scale)
        };
        m_direct_repaint.valid = (m_direct_repaint.clip_rect_px.max_x > m_direct_repaint.clip_rect_px.min_x &&
                                  m_direct_repaint.clip_rect_px.max_y > m_direct_repaint.clip_rect_px.min_y);
    }

    [[nodiscard]] const DirectRepaintCandidate& direct_repaint_candidate() const noexcept {
        return m_direct_repaint;
    }

    // 2D 仿射变换作用域守卫 (支持 Scale / Rotate / Translate 级联)
    class TransformScope {
    public:
        TransformScope(PaintContext& ctx, const Mat2D& local_transform) noexcept
            : m_ctx(ctx), m_prev_transform(ctx.m_transform), m_prev_has_transform(ctx.m_has_transform) {
            const Mat2D lifted = Mat2D::translation(ctx.m_current_offset.x, ctx.m_current_offset.y)
                               * local_transform
                               * Mat2D::translation(-ctx.m_current_offset.x, -ctx.m_current_offset.y);
            m_ctx.m_transform = m_prev_transform * lifted;
            m_ctx.m_has_transform = !m_ctx.m_transform.is_identity();
        }

        ~TransformScope() noexcept {
            m_ctx.m_transform = m_prev_transform;
            m_ctx.m_has_transform = m_prev_has_transform;
        }

        TransformScope(const TransformScope&) = delete;
        TransformScope& operator=(const TransformScope&) = delete;

    private:
        PaintContext& m_ctx;
        Mat2D m_prev_transform;
        bool m_prev_has_transform;
    };

    // 组透明度作用域守卫 (OpacityLayer: 自动衰减并支持 alpha <= 0.001 整子树零开销剔除)
    class OpacityScope {
    public:
        OpacityScope(PaintContext& ctx, float alpha) noexcept
            : m_ctx(ctx), m_prev_opacity(ctx.m_opacity) {
            m_ctx.m_opacity = m_prev_opacity * std::clamp(alpha, 0.0f, 1.0f);
        }

        ~OpacityScope() noexcept {
            m_ctx.m_opacity = m_prev_opacity;
        }

        OpacityScope(const OpacityScope&) = delete;
        OpacityScope& operator=(const OpacityScope&) = delete;

    private:
        PaintContext& m_ctx;
        float m_prev_opacity;
    };

    [[nodiscard]] const Mat2D& current_transform() const noexcept { return m_transform; }
    [[nodiscard]] float current_opacity() const noexcept { return m_opacity; }
    [[nodiscard]] bool is_invisible() const noexcept { return m_opacity <= 0.0005f; }

    // 平移作用域守卫
    class OffsetScope {
    public:
        OffsetScope(PaintContext& ctx, Vec2 delta) noexcept
            : m_ctx(ctx), m_prev_offset(ctx.current_offset()) {
            m_ctx.set_current_offset(m_prev_offset + delta);
        }

        ~OffsetScope() noexcept {
            m_ctx.set_current_offset(m_prev_offset);
        }

        OffsetScope(const OffsetScope&) = delete;
        OffsetScope& operator=(const OffsetScope&) = delete;

    private:
        PaintContext& m_ctx;
        Vec2 m_prev_offset;
    };

    // 绘制实心或带边框矩形
    KTUI_NOINLINE void draw_rect(Rect rect, Color color, float corner_radius = 0.0f, float border_width = 0.0f) {
        if (m_opacity <= 0.0005f) return;
        color.a *= m_opacity;
        Rect abs_rect = to_absolute_rect(rect);
        if (!is_abs_rect_visible(abs_rect, border_width + 2.0f)) return;
        if (m_renderer) {
            const float eff_scale = m_has_transform ? (m_render_scale * m_transform.approx_scale()) : m_render_scale;
            Rect px = to_pixels(abs_rect);
            const float cr_px = corner_radius * eff_scale;
            const float bw_px = m_has_transform ? (border_width * eff_scale) : snap_stroke_px(border_width);
            if (m_pixel_snapping && !m_has_transform) {
                px = snap_rect_px(px, bw_px, cr_px);
            }
            m_renderer->draw_rect(px, color, cr_px, bw_px);
        }
        m_primitive_count++;
    }

    // 绘制填充 + 描边组合盒 (减少重复双调用代码体积)
    KTUI_NOINLINE void draw_box(Rect rect, Color fill, Color border, float corner_radius = 4.0f, float border_width = 1.0f) {
        if (fill.a > 0.001f) draw_rect(rect, fill, corner_radius, 0.0f);
        if (border.a > 0.001f && border_width > 0.0f) draw_rect(rect, border, corner_radius, border_width);
    }

    // 绘制四角独立圆角矩形 (支持可选柔和投影与边框，如 5px 5px 0px 0px 顶部圆角输入框或单角圆角描边)
    KTUI_NOINLINE void draw_rounded_rect(Rect rect, Color color,
                           float radius_tl, float radius_tr,
                           float radius_br, float radius_bl,
                           float shadow_blur = 0.0f,
                           Vec2 shadow_offset = Vec2{0.0f, 0.0f},
                           float border_width = 0.0f) {
        if (m_opacity <= 0.0005f) return;
        color.a *= m_opacity;
        Rect abs_rect = to_absolute_rect(rect);
        const float cull_pad = border_width + shadow_blur * 3.0f + std::max(std::abs(shadow_offset.x), std::abs(shadow_offset.y)) + 2.0f;
        if (!is_abs_rect_visible(abs_rect, cull_pad)) return;
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            const float rtl_px = radius_tl * m_render_scale;
            const float rtr_px = radius_tr * m_render_scale;
            const float rbr_px = radius_br * m_render_scale;
            const float rbl_px = radius_bl * m_render_scale;
            const float bw_px = (m_pixel_snapping && shadow_blur <= 0.0f)
                ? snap_stroke_px(border_width)
                : border_width * m_render_scale;
            if (m_pixel_snapping && shadow_blur <= 0.0f) {
                const float max_r_px = std::max({rtl_px, rtr_px, rbr_px, rbl_px});
                px = snap_rect_px(px, bw_px, max_r_px);
            }
            kernetile::core::UiPrimitive prim{};
            prim.min_x = px.min_x;
            prim.min_y = px.min_y;
            prim.max_x = px.max_x;
            prim.max_y = px.max_y;
            prim.radius_top_left = rtl_px;
            prim.radius_top_right = rtr_px;
            prim.radius_bottom_right = rbr_px;
            prim.radius_bottom_left = rbl_px;
            prim.color_r = color.r * color.a;
            prim.color_g = color.g * color.a;
            prim.color_b = color.b * color.a;
            prim.color_a = color.a;
            prim.border_width = bw_px;
            prim.shadow_blur = shadow_blur * m_render_scale;
            prim.shadow_offset_x = shadow_offset.x * m_render_scale;
            prim.shadow_offset_y = shadow_offset.y * m_render_scale;
            m_renderer->push_primitive(prim);
        }
        m_primitive_count++;
    }

    // 绘制线性渐变矩形或渐变边框 (默认启用 OkLab 感知均匀色彩空间插值，消除高饱和对比色之间的灰暗浑浊带)
    KTUI_NOINLINE void draw_linear_gradient(Rect rect, Color start_color, Color end_color,
                                            PointF start_pt, PointF end_pt,
                                            float corner_radius = 0.0f,
                                            float border_width = 0.0f,
                                            bool oklab = true) {
        Rect abs_rect = to_absolute_rect(rect);
        if (!is_abs_rect_visible(abs_rect, border_width + 2.0f)) return;
        PointF abs_start = start_pt + m_current_offset;
        PointF abs_end = end_pt + m_current_offset;
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            const float cr_px = corner_radius * m_render_scale;
            const float bw_px = snap_stroke_px(border_width);
            if (m_pixel_snapping) {
                px = snap_rect_px(px, bw_px, cr_px);
            }
            m_renderer->draw_linear_gradient(
                px, start_color, end_color,
                abs_start * m_render_scale, abs_end * m_render_scale,
                cr_px, bw_px, oklab);
        }
        m_primitive_count++;
    }

    // 绘制方向性玻璃高光内描边 (Directional Fresnel Rim Highlight)
    KTUI_NOINLINE void draw_directional_rim(Rect rect,
                                            Color top_highlight,
                                            Color bottom_shadow,
                                            float corner_radius = 8.0f,
                                            float border_width = 1.0f,
                                            Vec2 light_dir = Vec2{0.0f, -1.0f},
                                            float inner_glow = 0.35f) {
        if (rect.is_empty() || (top_highlight.a <= 0.0005f && bottom_shadow.a <= 0.0005f)) return;
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            const float cr_px = corner_radius * m_render_scale;
            const float bw_px = snap_stroke_px(border_width);
            if (m_pixel_snapping) {
                px = snap_rect_px(px, bw_px, cr_px);
            }
            m_renderer->draw_directional_rim(px, top_highlight, bottom_shadow, cr_px, bw_px, light_dir, inner_glow);
        }
        m_primitive_count++;
    }

    // 绘制带方向性玻璃高光内描边的玻璃态面板
    KTUI_NOINLINE void draw_glass_panel(Rect rect,
                                        Color fill,
                                        float corner_radius = 8.0f,
                                        bool is_dark = true,
                                        Vec2 light_dir = Vec2{-0.18f, -0.98f},
                                        float rim_intensity = 1.0f,
                                        float inner_glow = 0.35f,
                                        float border_width = 1.0f) {
        if (fill.a > 0.001f) {
            draw_rect(rect, fill, corner_radius, 0.0f);
        }
        const float k = std::clamp(rim_intensity, 0.0f, 2.0f);
        if (k > 0.001f) {
            Color top_rim = is_dark
                ? Color{1.0f, 1.0f, 1.0f, std::clamp(0.32f * k, 0.0f, 1.0f)}
                : Color{1.0f, 1.0f, 1.0f, std::clamp(0.85f * k, 0.0f, 1.0f)};
            Color bot_rim = is_dark
                ? Color{0.0f, 0.0f, 0.0f, std::clamp(0.34f * k, 0.0f, 1.0f)}
                : Color{0.0f, 0.04f, 0.12f, std::clamp(0.14f * k, 0.0f, 1.0f)};
            draw_directional_rim(rect, top_rim, bot_rim, corner_radius, border_width, light_dir, inner_glow);
        }
    }

    // 零纹理亚克力微颗粒噪点表面 (Zero-Texture Acrylic Micro-Grain)
    KTUI_NOINLINE void draw_acrylic_panel(Rect rect,
                                          Color tint,
                                          float corner_radius = 8.0f,
                                          float grain_amount = 0.028f,
                                          float grain_scale = 1.0f) {
        if (rect.is_empty() || tint.a <= 0.0005f) return;
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            const float cr_px = corner_radius * m_render_scale;
            if (m_pixel_snapping) {
                px = snap_rect_px(px, 0.0f, cr_px);
            }
            m_renderer->draw_acrylic_panel(px, tint, cr_px, grain_amount, grain_scale);
        }
        m_primitive_count++;
    }

    // 实时重度背景毛玻璃模糊表面 (Backdrop Blur Filter，纯净无微颗粒噪点)
    KTUI_NOINLINE void draw_backdrop_blur(Rect rect,
                                          Color tint,
                                          float corner_radius = 8.0f,
                                          float blur_radius = 36.0f) {
        if (rect.is_empty() || tint.a <= 0.0005f) return;
        if (m_os_popup_surface) {
            // 系统级独立弹出浮窗无宿主底图可供背景模糊，直接以不透明纯色底板绘制（保留淡入动画）
            Color opaque_tint = tint;
            opaque_tint.a = std::clamp(tint.a / 0.74f, 0.0f, 1.0f);
            draw_rect(rect, opaque_tint, corner_radius, 0.0f);
            return;
        }
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            const float cr_px = corner_radius * m_render_scale;
            if (m_pixel_snapping) {
                px = snap_rect_px(px, 0.0f, cr_px);
            }
            m_renderer->draw_backdrop_blur(px, tint, cr_px, blur_radius * m_render_scale);
        }
        m_primitive_count++;
    }

    // 解析高斯内阴影 (Analytic SDF Inset Shadow)
    KTUI_NOINLINE void draw_inset_shadow(Rect rect,
                                         Color shadow_color,
                                         float corner_radius = 6.0f,
                                         float blur_sigma = 6.0f,
                                         float spread = 0.0f,
                                         Vec2 offset = Vec2{0.0f, 2.0f}) {
        if (rect.is_empty() || shadow_color.a <= 0.0005f) return;
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            const float cr_px = corner_radius * m_render_scale;
            if (m_pixel_snapping) {
                px = snap_rect_px(px, 0.0f, cr_px);
            }
            m_renderer->draw_inset_shadow(
                px, shadow_color, cr_px,
                blur_sigma * m_render_scale, spread * m_render_scale, offset * m_render_scale);
        }
        m_primitive_count++;
    }

    // 绘制指针跟随高光 Reveal (四角独立圆角直通重载)
    KTUI_NOINLINE void draw_pointer_reveal_rounded(Rect widget_bounds, PointF cursor_pos, float radius,
                                                   Color color,
                                                   float r_tl, float r_tr, float r_br, float r_bl,
                                                   float border_width = 0.0f, float edge_intensity = 1.0f) {
        if (!MotionSettings::animations_enabled()) return;
        if (radius <= 0.001f || color.a <= 0.0005f || widget_bounds.is_empty()) return;
        Rect abs_bounds = to_absolute_rect(widget_bounds);
        PointF abs_cursor = cursor_pos + m_current_offset;
        if (m_renderer) {
            Rect px_bounds = to_pixels(abs_bounds);
            const float tl_px = r_tl * m_render_scale;
            const float tr_px = r_tr * m_render_scale;
            const float br_px = r_br * m_render_scale;
            const float bl_px = r_bl * m_render_scale;
            const float max_cr = std::max({tl_px, tr_px, br_px, bl_px});
            const float bw_px = snap_stroke_px(border_width);
            if (m_pixel_snapping) {
                px_bounds = snap_rect_px(px_bounds, bw_px, max_cr);
            }
            m_renderer->draw_pointer_reveal_rounded(
                px_bounds, abs_cursor * m_render_scale, radius * m_render_scale,
                color, tl_px, tr_px, br_px, bl_px, bw_px, edge_intensity);
        }
        m_primitive_count++;
    }

    // 绘制指针跟随高光 Reveal (四角独立圆角：表面高光 + 边框高光双层便捷重载)
    KTUI_NOINLINE void draw_pointer_reveal_rounded(Rect widget_bounds, PointF cursor_pos, float radius,
                                                   Color surface_color, Color edge_color,
                                                   float r_tl, float r_tr, float r_br, float r_bl,
                                                   float border_width = 1.0f) {
        if (radius <= 0.001f || widget_bounds.is_empty()) return;
        if (surface_color.a > 0.0005f) {
            draw_pointer_reveal_rounded(widget_bounds, cursor_pos, radius, surface_color,
                                        r_tl, r_tr, r_br, r_bl, 0.0f, 1.0f);
        }
        if (edge_color.a > 0.0005f && border_width > 0.0f) {
            draw_pointer_reveal_rounded(widget_bounds, cursor_pos, radius, edge_color,
                                        r_tl, r_tr, r_br, r_bl, border_width, 1.0f);
        }
    }

    // 绘制指针跟随高光 Reveal (单色直通重载，直接对齐 KerneTileRenderer::draw_pointer_reveal)
    KTUI_NOINLINE void draw_pointer_reveal(Rect widget_bounds, PointF cursor_pos, float radius,
                                           Color color, float corner_radius = 0.0f,
                                           float border_width = 0.0f, float edge_intensity = 1.0f) {
        draw_pointer_reveal_rounded(widget_bounds, cursor_pos, radius, color,
                                    corner_radius, corner_radius, corner_radius, corner_radius,
                                    border_width, edge_intensity);
    }

    // 绘制指针跟随高光 Reveal (表面高光 + 边框高光双层便捷重载，供交互控件使用)
    KTUI_NOINLINE void draw_pointer_reveal(Rect widget_bounds, PointF cursor_pos, float radius,
                                           Color surface_color, Color edge_color,
                                           float corner_radius = 0.0f, float border_width = 1.0f) {
        if (radius <= 0.001f || widget_bounds.is_empty()) return;
        if (surface_color.a > 0.0005f) {
            draw_pointer_reveal(widget_bounds, cursor_pos, radius, surface_color, corner_radius, 0.0f, 1.0f);
        }
        if (edge_color.a > 0.0005f && border_width > 0.0f) {
            draw_pointer_reveal(widget_bounds, cursor_pos, radius, edge_color, corner_radius, border_width, 1.0f);
        }
    }

    // 绘制带软阴影与圆角的卡片盒
    KTUI_NOINLINE void draw_shadowed_box(Rect rect, Color color, float corner_radius,
                           float shadow_blur, float shadow_spread, Vec2 shadow_offset) {
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            m_renderer->draw_shadowed_box(to_pixels(abs_rect), color, corner_radius * m_render_scale,
                                          shadow_blur * m_render_scale, shadow_spread * m_render_scale,
                                          shadow_offset * m_render_scale);
        }
        m_primitive_count += 2; // 阴影图元 + 本体图元
    }

    // 绘制 WinUI 3 / Fluent 2 双层解析高斯软阴影 (Key Shadow + Ambient Shadow)
    // 通过 KerneTile 引擎原生 erf() 解析高斯核渲染，内缩 1.5px 避免面板抗锯齿边缘黑边与圆角露角
    KTUI_NOINLINE void draw_elevation_shadow(Rect rect, float corner_radius, bool is_dark,
                               float elevation = 32.0f, float opacity_scale = 1.0f,
                               Vec2 direction_offset = Vec2{0.0f, 1.0f}) {
        if (opacity_scale <= 0.001f || elevation <= 0.0f) return;
        float w = rect.width();
        float h = rect.height();
        if (w <= 2.0f || h <= 2.0f) return;

        float inset = std::min({1.5f, w * 0.25f, h * 0.25f});
        Rect sr = Rect::from_xywh(rect.min_x + inset, rect.min_y + inset,
                                  w - inset * 2.0f, h - inset * 2.0f);
        float sr_radius = std::max(0.0f, corner_radius - inset);

        // KerneTile shadow_blur = Gaussian sigma (约为 CSS blur-radius 的 0.5x)
        float key_sigma = std::clamp(elevation * 0.28f, 4.5f, 20.0f);
        float key_dist  = std::clamp(elevation * 0.18f, 2.5f, 12.0f);
        float key_alpha = (is_dark ? 0.44f : 0.17f) * opacity_scale;

        float amb_sigma = std::clamp(elevation * 0.09f, 2.5f, 6.0f);
        float amb_dist  = std::clamp(elevation * 0.035f, 1.0f, 2.5f);
        float amb_alpha = (is_dark ? 0.24f : 0.09f) * opacity_scale;

        draw_shadowed_box(sr, Color{0.0f, 0.0f, 0.0f, key_alpha},
                          sr_radius, key_sigma, 0.0f,
                          Vec2{direction_offset.x * key_dist, direction_offset.y * key_dist});
        draw_shadowed_box(sr, Color{0.0f, 0.0f, 0.0f, amb_alpha},
                          sr_radius, amb_sigma, 0.0f,
                          Vec2{direction_offset.x * amb_dist, direction_offset.y * amb_dist});
    }

    // 绘制文本 (支持 WinUI 3 字重、斜体与自定义字体族，如 "monospace" / "Cascadia Mono" / "Consolas" 及等宽数字 tabular_nums)
    KTUI_NOINLINE void draw_text(std::string_view text, PointF pos, float font_size, Color color,
                   FontWeight weight = FontWeight::Regular, bool italic = false,
                   std::string_view font_family = "", bool tabular_nums = false,
                   bool font_gamma = true) {
        if (text.empty() || m_opacity <= 0.0005f) return;
        color.a *= m_opacity;
        PointF abs_pos = to_absolute_point(pos);
        const float eff_scale = m_has_transform ? (m_render_scale * m_transform.approx_scale()) : m_render_scale;
        const float cull_font_size = kernetile::text::adjust_font_size(font_size);
        if (!m_clip_stack.empty()) {
            const Rect& clip = m_clip_stack.back();
            if (clip.is_empty() ||
                abs_pos.y > clip.max_y + cull_font_size * 0.5f ||
                abs_pos.y + cull_font_size * 2.0f < clip.min_y ||
                abs_pos.x > clip.max_x + 4.0f) {
                return;
            }
        }
        if (m_renderer) {
            m_renderer->draw_text_scaled(text, abs_pos.x, abs_pos.y, font_size, color,
                                         eff_scale, static_cast<uint16_t>(weight), italic,
                                         font_family, tabular_nums, font_gamma);
        }
        m_primitive_count++;
    }

    [[nodiscard]] float render_scale() const noexcept { return m_render_scale; }

    [[nodiscard]] bool has_cached_mask(uint64_t cache_key) const noexcept {
        return m_renderer ? m_renderer->has_cached_mask(cache_key) : false;
    }

    // 绘制 R8 Alpha 蒙版 (供 NanoSVG 矢量图标与路径渲染使用)
    KTUI_NOINLINE void draw_alpha_mask(uint64_t cache_key, Rect dst_rect, uint32_t mask_w, uint32_t mask_h,
                         const uint8_t* alpha_pixels, Color tint) {
        if (m_opacity <= 0.0005f) return;
        tint.a *= m_opacity;
        Rect abs_rect = to_absolute_rect(dst_rect);
        if (!is_abs_rect_visible(abs_rect, 2.0f)) return;
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            if (m_pixel_snapping && !m_has_transform) {
                px.min_x = std::floor(px.min_x + 0.5f);
                px.min_y = std::floor(px.min_y + 0.5f);
                px.max_x = (std::abs((px.max_x - px.min_x) - static_cast<float>(mask_w)) <= 1.5f)
                    ? (px.min_x + static_cast<float>(mask_w))
                    : std::floor(px.max_x + 0.5f);
                px.max_y = (std::abs((px.max_y - px.min_y) - static_cast<float>(mask_h)) <= 1.5f)
                    ? (px.min_y + static_cast<float>(mask_h))
                    : std::floor(px.max_y + 0.5f);
            }
            m_renderer->draw_alpha_mask(cache_key, px, mask_w, mask_h, alpha_pixels, tint);
        }
        m_primitive_count++;
    }

    [[nodiscard]] bool has_cached_image(uint64_t cache_key) const noexcept {
        return m_renderer ? m_renderer->has_cached_image(cache_key) : false;
    }

    void invalidate_cached_image(uint64_t cache_key) {
        if (m_renderer) {
            m_renderer->invalidate_cached_image(cache_key);
        }
    }

    // 绘制彩色 RGBA8 位图/纹理 (支持圆角裁剪、着色/透明度调制、子区域 UV 裁剪与动图原地帧更新)
    KTUI_NOINLINE void draw_image(uint64_t cache_key, Rect dst_rect, uint32_t img_w, uint32_t img_h,
                    const uint8_t* rgba8_pixels, float corner_radius = 0.0f,
                    Color tint = Color{1.0f, 1.0f, 1.0f, 1.0f},
                    Rect uv_rect = Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    uint32_t frame_revision = 0) {
        if (m_opacity <= 0.0005f) return;
        tint.a *= m_opacity;
        Rect abs_rect = to_absolute_rect(dst_rect);
        if (!is_abs_rect_visible(abs_rect, 2.0f)) return;
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            if (m_pixel_snapping && !m_has_transform) {
                const float src_sub_w = std::max(1.0f, std::round(static_cast<float>(img_w) * (uv_rect.max_x - uv_rect.min_x)));
                const float src_sub_h = std::max(1.0f, std::round(static_cast<float>(img_h) * (uv_rect.max_y - uv_rect.min_y)));
                px.min_x = std::floor(px.min_x + 0.5f);
                px.min_y = std::floor(px.min_y + 0.5f);
                px.max_x = (std::abs((px.max_x - px.min_x) - src_sub_w) <= 1.5f)
                    ? (px.min_x + src_sub_w)
                    : std::floor(px.max_x + 0.5f);
                px.max_y = (std::abs((px.max_y - px.min_y) - src_sub_h) <= 1.5f)
                    ? (px.min_y + src_sub_h)
                    : std::floor(px.max_y + 0.5f);
            }
            m_renderer->draw_image(cache_key, px, img_w, img_h, rgba8_pixels,
                                   corner_radius * m_render_scale, tint, uv_rect, frame_revision);
        }
        m_primitive_count++;
    }

    // 持久化动态画布直通绘制 (CPU 模式下绕过 color_atlas 整图拷贝，直接读取调用方持久缓冲；GPU 模式自动回退 draw_image)
    KTUI_NOINLINE void draw_direct_image(uint64_t cache_key, Rect dst_rect, uint32_t img_w, uint32_t img_h,
                    const uint8_t* rgba8_pixels, float corner_radius = 0.0f,
                    Color tint = Color{1.0f, 1.0f, 1.0f, 1.0f},
                    Rect uv_rect = Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    uint32_t frame_revision = 0) {
        if (m_opacity <= 0.0005f) return;
        tint.a *= m_opacity;
        Rect abs_rect = to_absolute_rect(dst_rect);
        if (!is_abs_rect_visible(abs_rect, 2.0f)) return;
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            if (m_pixel_snapping && !m_has_transform) {
                const float src_sub_w = std::max(1.0f, std::round(static_cast<float>(img_w) * (uv_rect.max_x - uv_rect.min_x)));
                const float src_sub_h = std::max(1.0f, std::round(static_cast<float>(img_h) * (uv_rect.max_y - uv_rect.min_y)));
                px.min_x = std::floor(px.min_x + 0.5f);
                px.min_y = std::floor(px.min_y + 0.5f);
                px.max_x = (std::abs((px.max_x - px.min_x) - src_sub_w) <= 1.5f)
                    ? (px.min_x + src_sub_w)
                    : std::floor(px.max_x + 0.5f);
                px.max_y = (std::abs((px.max_y - px.min_y) - src_sub_h) <= 1.5f)
                    ? (px.min_y + src_sub_h)
                    : std::floor(px.max_y + 0.5f);
            }
            m_renderer->draw_direct_image(cache_key, px, img_w, img_h, rgba8_pixels,
                                          corner_radius * m_render_scale, tint, uv_rect, frame_revision);
        }
        m_primitive_count++;
    }

    // 绘制 2D 矢量路径填充 (支持二次/三次贝塞尔曲线、4x 超采样解析抗锯齿与 R8 图集哈希缓存)
    KTUI_NOINLINE void draw_path_fill(const Path& path, Color color, PathFillRule rule = PathFillRule::NonZero) {
        if (path.empty() || m_opacity <= 0.0005f || color.a <= 0.001f) return;
        const float eff_scale = m_has_transform ? (m_render_scale * m_transform.approx_scale()) : m_render_scale;
        const uint64_t scale_q = static_cast<uint64_t>(std::max(1L, std::lround(eff_scale * 100.0f)));
        const uint64_t cache_key = path.content_hash() ^ (scale_q << 17u) ^ (static_cast<uint64_t>(rule) << 1u) ^ 0x5041544846ULL;
        const float inv_s = 1.0f / std::max(0.001f, eff_scale);

        {
            LightLock lock(path_mask_meta_mutex());
            auto& meta_cache = path_mask_meta_cache();
            if (has_cached_mask(cache_key)) {
                auto it = meta_cache.find(cache_key);
                if (it != meta_cache.end()) {
                    const auto& m = it->second;
                    Rect dst = Rect::from_xywh(
                        static_cast<float>(m.offset_x) * inv_s,
                        static_cast<float>(m.offset_y) * inv_s,
                        static_cast<float>(m.width) * inv_s,
                        static_cast<float>(m.height) * inv_s);
                    draw_alpha_mask(cache_key, dst, m.width, m.height, nullptr, color);
                    return;
                }
            }
        }

        auto mask = path.rasterize_fill(eff_scale, rule);
        if (mask.width == 0 || mask.height == 0 || mask.r8_alpha.empty()) return;
        {
            LightLock lock(path_mask_meta_mutex());
            auto& meta_cache = path_mask_meta_cache();
            if (meta_cache.size() >= 1024) meta_cache.clear();
            meta_cache[cache_key] = PathMaskMeta{mask.offset_x, mask.offset_y, mask.width, mask.height};
        }
        Rect dst = Rect::from_xywh(
            static_cast<float>(mask.offset_x) * inv_s,
            static_cast<float>(mask.offset_y) * inv_s,
            static_cast<float>(mask.width) * inv_s,
            static_cast<float>(mask.height) * inv_s);
        draw_alpha_mask(cache_key, dst, mask.width, mask.height, mask.r8_alpha.data(), color);
    }

    // 绘制 2D 矢量路径描边 (基于解析胶囊距离场 SDF，支持任意贝塞尔曲线平滑抗锯齿描边)
    KTUI_NOINLINE void draw_path_stroke(const Path& path, Color color, float stroke_width = 1.5f) {
        if (path.empty() || m_opacity <= 0.0005f || color.a <= 0.001f || stroke_width <= 0.0f) return;
        const float eff_scale = m_has_transform ? (m_render_scale * m_transform.approx_scale()) : m_render_scale;
        const uint64_t scale_q = static_cast<uint64_t>(std::max(1L, std::lround(eff_scale * 100.0f)));
        const uint64_t sw_q = static_cast<uint64_t>(std::max(1L, std::lround(stroke_width * 100.0f)));
        const uint64_t cache_key = path.content_hash() ^ (scale_q << 17u) ^ (sw_q << 33u) ^ 0x5041544853ULL;
        const float inv_s = 1.0f / std::max(0.001f, eff_scale);

        {
            LightLock lock(path_mask_meta_mutex());
            auto& meta_cache = path_mask_meta_cache();
            if (has_cached_mask(cache_key)) {
                auto it = meta_cache.find(cache_key);
                if (it != meta_cache.end()) {
                    const auto& m = it->second;
                    Rect dst = Rect::from_xywh(
                        static_cast<float>(m.offset_x) * inv_s,
                        static_cast<float>(m.offset_y) * inv_s,
                        static_cast<float>(m.width) * inv_s,
                        static_cast<float>(m.height) * inv_s);
                    draw_alpha_mask(cache_key, dst, m.width, m.height, nullptr, color);
                    return;
                }
            }
        }

        auto mask = path.rasterize_stroke(stroke_width, eff_scale);
        if (mask.width == 0 || mask.height == 0 || mask.r8_alpha.empty()) return;
        {
            LightLock lock(path_mask_meta_mutex());
            auto& meta_cache = path_mask_meta_cache();
            if (meta_cache.size() >= 1024) meta_cache.clear();
            meta_cache[cache_key] = PathMaskMeta{mask.offset_x, mask.offset_y, mask.width, mask.height};
        }
        Rect dst = Rect::from_xywh(
            static_cast<float>(mask.offset_x) * inv_s,
            static_cast<float>(mask.offset_y) * inv_s,
            static_cast<float>(mask.width) * inv_s,
            static_cast<float>(mask.height) * inv_s);
        draw_alpha_mask(cache_key, dst, mask.width, mask.height, mask.r8_alpha.data(), color);
    }

    // 绘制线段 (支持水平/垂直轴对齐极速路径与斜向高品质圆角端点胶囊步进插值)
    KTUI_NOINLINE void draw_line(PointF p1, PointF p2, Color color, float stroke_width = 1.0f) {
        if (m_opacity <= 0.0005f || color.a <= 0.001f || stroke_width <= 0.0f) return;
        if (m_has_transform) {
            PointF tp1 = m_transform.map_point(p1 + m_current_offset) - m_current_offset;
            PointF tp2 = m_transform.map_point(p2 + m_current_offset) - m_current_offset;
            p1 = tp1;
            p2 = tp2;
        }
        float dx = p2.x - p1.x;
        float dy = p2.y - p1.y;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len <= 0.001f) {
            draw_rect(Rect::from_xywh(p1.x - stroke_width * 0.5f, p1.y - stroke_width * 0.5f, stroke_width, stroke_width), color, stroke_width * 0.5f, 0.0f);
            return;
        }

        // 水平线快速路径
        if (std::abs(dy) < 0.001f) {
            if (m_pixel_snapping) {
                const float w_phys = std::max(1.0f, std::round(stroke_width * m_render_scale));
                const int w_int = static_cast<int>(w_phys);
                const float cy_raw = (p1.y + m_current_offset.y) * m_render_scale;
                const float cy = (w_int & 1) ? (std::floor(cy_raw) + 0.5f) : std::round(cy_raw);
                const float x0 = std::round((std::min(p1.x, p2.x) + m_current_offset.x) * m_render_scale);
                float x1 = std::round((std::max(p1.x, p2.x) + m_current_offset.x) * m_render_scale);
                if (x1 - x0 < 1.0f) x1 = x0 + 1.0f;
                if (m_renderer) {
                    m_renderer->draw_rect(Rect{x0, cy - w_phys * 0.5f, x1, cy + w_phys * 0.5f}, color, 0.0f, 0.0f);
                }
                m_primitive_count++;
                return;
            }
            float min_x = std::min(p1.x, p2.x);
            float w = std::abs(dx);
            draw_rect(Rect::from_xywh(min_x, p1.y - stroke_width * 0.5f, w, stroke_width), color, 0.0f, 0.0f);
            return;
        }

        // 垂直线快速路径
        if (std::abs(dx) < 0.001f) {
            if (m_pixel_snapping) {
                const float w_phys = std::max(1.0f, std::round(stroke_width * m_render_scale));
                const int w_int = static_cast<int>(w_phys);
                const float cx_raw = (p1.x + m_current_offset.x) * m_render_scale;
                const float cx = (w_int & 1) ? (std::floor(cx_raw) + 0.5f) : std::round(cx_raw);
                const float y0 = std::round((std::min(p1.y, p2.y) + m_current_offset.y) * m_render_scale);
                float y1 = std::round((std::max(p1.y, p2.y) + m_current_offset.y) * m_render_scale);
                if (y1 - y0 < 1.0f) y1 = y0 + 1.0f;
                if (m_renderer) {
                    m_renderer->draw_rect(Rect{cx - w_phys * 0.5f, y0, cx + w_phys * 0.5f, y1}, color, 0.0f, 0.0f);
                }
                m_primitive_count++;
                return;
            }
            float min_y = std::min(p1.y, p2.y);
            float h = std::abs(dy);
            draw_rect(Rect::from_xywh(p1.x - stroke_width * 0.5f, min_y, stroke_width, h), color, 0.0f, 0.0f);
            return;
        }

        // 斜向线段高质量圆角胶囊采样 (完全规避锯齿)
        float step = std::max(0.6f, stroke_width * 0.45f);
        int steps = std::max(1, static_cast<int>(std::ceil(len / step)));
        float rad = stroke_width * 0.5f;
        for (int i = 0; i <= steps; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(steps);
            float cx = p1.x + dx * t;
            float cy = p1.y + dy * t;
            draw_rect(Rect::from_xywh(cx - rad, cy - rad, stroke_width, stroke_width), color, rad, 0.0f);
        }
    }

    // 推入局部裁剪矩形 (与父级裁剪矩形实时求交，供大页面视口剔除 O(1) 判定)
    KTUI_NOINLINE void push_clip(Rect rect, float corner_radius = 0.0f) {
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            if (m_pixel_snapping && !abs_rect.is_empty()) {
                px.min_x = std::round(px.min_x);
                px.min_y = std::round(px.min_y);
                px.max_x = std::round(px.max_x);
                px.max_y = std::round(px.max_y);
                if (px.max_x < px.min_x + 1.0f) px.max_x = px.min_x + 1.0f;
                if (px.max_y < px.min_y + 1.0f) px.max_y = px.min_y + 1.0f;
            }
            m_renderer->push_clip(px, corner_radius * m_render_scale);
        }
        Rect eff = m_clip_stack.empty() ? abs_rect : abs_rect.intersection(m_clip_stack.back());
        m_clip_stack.push_back(eff);
    }

    // 推入带上下/左右边缘渐隐羽化的裁剪矩形 (Scroll Edge Alpha Feathering)
    KTUI_NOINLINE void push_feathered_clip(Rect rect, float corner_radius = 0.0f,
                                           float top_feather = 0.0f, float bottom_feather = 0.0f,
                                           float left_feather = 0.0f, float right_feather = 0.0f) {
        Rect abs_rect = to_absolute_rect(rect);
        if (m_renderer) {
            Rect px = to_pixels(abs_rect);
            if (m_pixel_snapping && !abs_rect.is_empty()) {
                px.min_x = std::round(px.min_x);
                px.min_y = std::round(px.min_y);
                px.max_x = std::round(px.max_x);
                px.max_y = std::round(px.max_y);
                if (px.max_x < px.min_x + 1.0f) px.max_x = px.min_x + 1.0f;
                if (px.max_y < px.min_y + 1.0f) px.max_y = px.min_y + 1.0f;
            }
            m_renderer->push_feathered_clip(px, corner_radius * m_render_scale,
                                            top_feather * m_render_scale,
                                            bottom_feather * m_render_scale,
                                            left_feather * m_render_scale,
                                            right_feather * m_render_scale);
        }
        Rect eff = m_clip_stack.empty() ? abs_rect : abs_rect.intersection(m_clip_stack.back());
        m_clip_stack.push_back(eff);
    }

    // 弹出裁剪矩形
    KTUI_NOINLINE void pop_clip() {
        if (!m_clip_stack.empty()) {
            m_clip_stack.pop_back();
            if (m_renderer) {
                m_renderer->pop_clip();
            }
        }
    }

    // 视口裁剪可见性快速判定 (O(1) AABB 碰撞，供 RenderBox / ScrollView 跳过屏幕外子树)
    [[nodiscard]] bool has_clip() const noexcept { return !m_clip_stack.empty(); }

    [[nodiscard]] Rect current_clip() const noexcept {
        return m_clip_stack.empty() ? Rect{} : m_clip_stack.back();
    }

    [[nodiscard]] bool is_abs_rect_visible(const Rect& abs_rect, float margin = 0.0f) const noexcept {
        if (m_clip_stack.empty()) return true;
        const Rect& clip = m_clip_stack.back();
        if (clip.is_empty()) return false;
        return (abs_rect.max_x + margin >= clip.min_x) &&
               (abs_rect.min_x - margin <= clip.max_x) &&
               (abs_rect.max_y + margin >= clip.min_y) &&
               (abs_rect.min_y - margin <= clip.max_y);
    }

    [[nodiscard]] bool is_rect_visible(const Rect& local_rect, float margin = 0.0f) const noexcept {
        if (m_clip_stack.empty()) return true;
        return is_abs_rect_visible(to_absolute_rect(local_rect), margin);
    }

    [[nodiscard]] Vec2 current_offset() const noexcept { return m_current_offset; }
    void set_current_offset(Vec2 off) noexcept { m_current_offset = off; }

    [[nodiscard]] size_t primitive_count() const noexcept { return m_primitive_count; }
    void reset_primitive_count() noexcept { m_primitive_count = 0; }

    [[nodiscard]] double frame_time_sec() const noexcept { return FrameClock::global().frame_time_sec(); }
    [[nodiscard]] float frame_dt() const noexcept { return FrameClock::global().dt(); }

    [[nodiscard]] kernetile::KerneTileRenderer* renderer() const noexcept { return m_renderer; }

private:
    [[nodiscard]] PointF to_absolute_point(PointF p) const noexcept {
        PointF abs_p = p + m_current_offset;
        return m_has_transform ? m_transform.map_point(abs_p) : abs_p;
    }

    [[nodiscard]] Rect to_absolute_rect(const Rect& r) const noexcept {
        Rect abs_r = Rect::from_xywh(r.min_x + m_current_offset.x, r.min_y + m_current_offset.y, r.width(), r.height());
        return m_has_transform ? m_transform.map_rect_aabb(abs_r) : abs_r;
    }

    [[nodiscard]] Rect to_pixels(const Rect& rect) const noexcept {
        return {rect.min_x * m_render_scale, rect.min_y * m_render_scale,
                rect.max_x * m_render_scale, rect.max_y * m_render_scale};
    }

    [[nodiscard]] float snap_stroke_px(float logical_w) const noexcept {
        const float scaled = logical_w * m_render_scale;
        if (!m_pixel_snapping || logical_w <= 0.0f) return scaled;
        return std::max(1.0f, std::round(scaled));
    }

    [[nodiscard]] static Rect snap_rect_px(Rect px, float bw_px, float max_r_px = 0.0f) noexcept {
        const float w_orig = px.max_x - px.min_x;
        const float h_orig = px.max_y - px.min_y;
        if (w_orig <= 0.0f || h_orig <= 0.0f) return px;
        if (bw_px <= 0.0f && max_r_px >= w_orig * 0.499f && std::abs(w_orig - h_orig) < 0.01f) {
            return px; // Preserve circular dots
        }
        auto snap_axis = [&](float& a, float& b) noexcept {
            const float ext = b - a;
            if (bw_px <= 0.0f && ext < 2.0f) {
                const float w = std::max(1.0f, std::round(ext));
                const float mid = (a + b) * 0.5f;
                const int w_int = static_cast<int>(w);
                const float center = (w_int & 1) ? (std::floor(mid) + 0.5f) : std::round(mid);
                a = center - w * 0.5f;
                b = center + w * 0.5f;
            } else {
                a = std::round(a);
                b = std::round(b);
                const float min_ext = (bw_px > 0.0f) ? std::max(1.0f, bw_px) : 1.0f;
                if (b - a < min_ext) {
                    b = a + min_ext;
                }
            }
        };
        snap_axis(px.min_x, px.max_x);
        snap_axis(px.min_y, px.max_y);
        return px;
    }

    struct PathMaskMeta {
        int32_t offset_x{0};
        int32_t offset_y{0};
        uint32_t width{0};
        uint32_t height{0};
    };

    static LightMutex& path_mask_meta_mutex() noexcept {
        static LightMutex s_mtx;
        return s_mtx;
    }

    static std::unordered_map<uint64_t, PathMaskMeta>& path_mask_meta_cache() {
        static std::unordered_map<uint64_t, PathMaskMeta> s_cache;
        return s_cache;
    }

    kernetile::KerneTileRenderer* m_renderer{nullptr};
    float m_render_scale{1.0f};
    bool m_pixel_snapping{true};
    bool m_os_popup_surface{false};
    Vec2 m_current_offset{0.0f, 0.0f};
    Mat2D m_transform{};
    bool m_has_transform{false};
    float m_opacity{1.0f};
    std::vector<Rect> m_clip_stack;
    size_t m_primitive_count{0};
    ScrollBlitHint m_scroll_blit{};
    DirectRepaintCandidate m_direct_repaint{};
    void* m_local_repaint_watch{nullptr};
};

} // namespace ktui
