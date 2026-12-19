#include <ktui/widgets/button/button_style.hpp>
#include <ktui/animation/frame_clock.hpp>
#include <ktui/material/material_painter.hpp>
#include <ktui/presentation/svg_engine.hpp>
#include <ktui/presentation/text_measure.hpp>
#include <ktui/tree/render_box.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace ktui {

namespace {

enum class ButtonGraphicKind {
    None,
    Bitmap,
    SvgFile,
    SvgXml,
    SvgPath,
    TextIcon
};

struct ButtonGraphicMetrics {
    ButtonGraphicKind kind{ButtonGraphicKind::None};
    float width{0.0f};
    float height{0.0f};
};

ButtonGraphicMetrics compute_graphic_metrics(const ButtonData& data,
                                             bool has_text,
                                             float custom_image_size,
                                             float font_size) {
    ButtonGraphicMetrics m;
    if (data.image && data.image->valid()) {
        m.kind = ButtonGraphicKind::Bitmap;
        const float target = (custom_image_size > 0.0f) ? custom_image_size : (has_text ? 18.0f : 22.0f);
        const float iw = static_cast<float>(data.image->width);
        const float ih = static_cast<float>(data.image->height);
        const float scale = std::min(target / iw, target / ih);
        m.width = std::max(1.0f, iw * scale);
        m.height = std::max(1.0f, ih * scale);
    } else if (!data.svg_file.empty()) {
        m.kind = ButtonGraphicKind::SvgFile;
        const float sz = (custom_image_size > 0.0f) ? custom_image_size : 15.0f;
        m.width = sz;
        m.height = sz;
    } else if (!data.svg_xml.empty()) {
        m.kind = ButtonGraphicKind::SvgXml;
        const float sz = (custom_image_size > 0.0f) ? custom_image_size : 15.0f;
        m.width = sz;
        m.height = sz;
    } else if (!data.svg_path.empty()) {
        m.kind = ButtonGraphicKind::SvgPath;
        const float sz = (custom_image_size > 0.0f) ? custom_image_size : 15.0f;
        m.width = sz;
        m.height = sz;
    } else if (!data.icon.empty()) {
        m.kind = ButtonGraphicKind::TextIcon;
        const float sz = (custom_image_size > 0.0f) ? custom_image_size : (font_size + 2.0f);
        m.width = sz;
        m.height = sz;
    }
    return m;
}

EdgeInsets resolve_effective_padding(const ResolvedButtonStyle& style,
                                     bool has_custom_padding,
                                     bool has_child,
                                     bool has_graphic,
                                     bool has_text) {
    EdgeInsets pad = style.padding;
    if (!has_custom_padding && !has_child && has_graphic && !has_text) {
        const float hpad = std::max(style.padding.top + 3.0f, 8.0f);
        const float vpad = std::max(style.padding.top, 5.0f);
        pad = EdgeInsets(vpad, hpad, vpad, hpad);
    }
    return pad;
}

} // namespace

// ==============================================================================
// ButtonStyleResolver — WinUI 3 / Fluent 2 令牌解析
// ==============================================================================
ResolvedButtonStyle ButtonStyleResolver::resolve(const ButtonStyleConfig& cfg,
                                                 const ButtonInteractiveState& state,
                                                 const Theme& theme) {
    ResolvedButtonStyle style;

    // 1. WinUI 3 尺寸度量 (Standard Button = 32px)
    switch (cfg.size) {
        case ButtonSize::Compact:
            style.height = 26.0f;
            style.font_size = 12.0f;
            style.padding = EdgeInsets(3.0f, 9.0f);
            break;
        case ButtonSize::Normal:
        default:
            style.height = 32.0f;
            style.font_size = 13.5f;
            style.padding = EdgeInsets(5.0f, 12.0f);
            break;
        case ButtonSize::Large:
            style.height = 36.0f;
            style.font_size = 14.5f;
            style.padding = EdgeInsets(6.0f, 16.0f);
            break;
    }

    style.corner_radius = 4.0f;
    style.border_width = (cfg.variant == ButtonVariant::Subtle) ? 0.0f : 1.0f;
    style.icon_gap = 6.0f;
    style.ripple_duration = 0.55f;
    style.elevation_on_top = theme.is_dark;

    // 2. WinUI 3 / Fluent 2 官方配色表
    Color idle_bg, hover_bg, pressed_bg, disabled_bg;
    Color idle_border, hover_border, pressed_border, disabled_border;
    Color idle_text, pressed_text, disabled_text;
    Color elev_edge = Color::transparent();

    if (theme.is_dark) {
        switch (cfg.variant) {
            case ButtonVariant::Accent:
                idle_bg         = Color{96.0f / 255.0f, 205.0f / 255.0f, 255.0f / 255.0f, 1.0f};
                hover_bg        = Color{88.0f / 255.0f, 188.0f / 255.0f, 235.0f / 255.0f, 1.0f};
                pressed_bg      = Color{78.0f / 255.0f, 168.0f / 255.0f, 212.0f / 255.0f, 1.0f};
                idle_border     = Color{1.0f, 1.0f, 1.0f, 0.08f};
                hover_border    = Color{1.0f, 1.0f, 1.0f, 0.08f};
                pressed_border  = Color{1.0f, 1.0f, 1.0f, 0.04f};
                elev_edge       = Color{1.0f, 1.0f, 1.0f, 0.14f};
                idle_text       = Color{0.0f, 0.0f, 0.0f, 0.90f};
                pressed_text    = Color{0.0f, 0.0f, 0.0f, 0.55f};
                disabled_bg     = Color{1.0f, 1.0f, 1.0f, 0.158f};
                disabled_border = Color::transparent();
                disabled_text   = Color{1.0f, 1.0f, 1.0f, 0.53f};
                style.ripple    = Color{0.0f, 0.0f, 0.0f, 0.14f};
                break;
            case ButtonVariant::Subtle:
                idle_bg         = Color::transparent();
                hover_bg        = Color{1.0f, 1.0f, 1.0f, 0.0605f};
                pressed_bg      = Color{1.0f, 1.0f, 1.0f, 0.0419f};
                idle_border     = Color::transparent();
                hover_border    = Color::transparent();
                pressed_border  = Color::transparent();
                idle_text       = Color{1.0f, 1.0f, 1.0f, 0.96f};
                pressed_text    = Color{1.0f, 1.0f, 1.0f, 0.78f};
                disabled_bg     = Color::transparent();
                disabled_border = Color::transparent();
                disabled_text   = Color{1.0f, 1.0f, 1.0f, 0.36f};
                style.ripple    = Color{1.0f, 1.0f, 1.0f, 0.10f};
                break;
            case ButtonVariant::Danger:
                idle_bg         = Color{196.0f / 255.0f, 43.0f / 255.0f, 28.0f / 255.0f, 1.0f};
                hover_bg        = Color{209.0f / 255.0f, 52.0f / 255.0f, 38.0f / 255.0f, 1.0f};
                pressed_bg      = Color{168.0f / 255.0f, 36.0f / 255.0f, 23.0f / 255.0f, 1.0f};
                idle_border     = Color{1.0f, 1.0f, 1.0f, 0.08f};
                hover_border    = Color{1.0f, 1.0f, 1.0f, 0.12f};
                pressed_border  = Color{1.0f, 1.0f, 1.0f, 0.04f};
                elev_edge       = Color{1.0f, 1.0f, 1.0f, 0.14f};
                idle_text       = Color::white();
                pressed_text    = Color{1.0f, 1.0f, 1.0f, 0.76f};
                disabled_bg     = Color{1.0f, 1.0f, 1.0f, 0.0419f};
                disabled_border = Color{1.0f, 1.0f, 1.0f, 0.053f};
                disabled_text   = Color{1.0f, 1.0f, 1.0f, 0.36f};
                style.ripple    = Color{1.0f, 1.0f, 1.0f, 0.16f};
                break;
            case ButtonVariant::Standard:
            default:
                idle_bg         = Color{1.0f, 1.0f, 1.0f, 0.0605f};
                hover_bg        = Color{1.0f, 1.0f, 1.0f, 0.0837f};
                pressed_bg      = Color{1.0f, 1.0f, 1.0f, 0.0326f};
                idle_border     = Color{1.0f, 1.0f, 1.0f, 0.070f};
                hover_border    = Color{1.0f, 1.0f, 1.0f, 0.090f};
                pressed_border  = Color{1.0f, 1.0f, 1.0f, 0.070f};
                elev_edge       = Color{1.0f, 1.0f, 1.0f, 0.095f};
                idle_text       = Color{1.0f, 1.0f, 1.0f, 0.96f};
                pressed_text    = Color{1.0f, 1.0f, 1.0f, 0.78f};
                disabled_bg     = Color{1.0f, 1.0f, 1.0f, 0.0419f};
                disabled_border = Color{1.0f, 1.0f, 1.0f, 0.053f};
                disabled_text   = Color{1.0f, 1.0f, 1.0f, 0.36f};
                style.ripple    = Color{1.0f, 1.0f, 1.0f, 0.12f};
                break;
        }
        style.focus_ring = Color{96.0f / 255.0f, 205.0f / 255.0f, 255.0f / 255.0f, 1.0f};
    } else {
        switch (cfg.variant) {
            case ButtonVariant::Accent:
                idle_bg         = Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 1.0f};
                hover_bg        = Color{25.0f / 255.0f, 110.0f / 255.0f, 191.0f / 255.0f, 1.0f};
                pressed_bg      = Color{49.0f / 255.0f, 124.0f / 255.0f, 198.0f / 255.0f, 1.0f};
                idle_border     = Color{1.0f, 1.0f, 1.0f, 0.08f};
                hover_border    = Color{1.0f, 1.0f, 1.0f, 0.08f};
                pressed_border  = Color::transparent();
                elev_edge       = Color{0.0f, 0.0f, 0.0f, 0.36f};
                idle_text       = Color::white();
                pressed_text    = Color{1.0f, 1.0f, 1.0f, 0.72f};
                disabled_bg     = Color{0.0f, 0.0f, 0.0f, 0.217f};
                disabled_border = Color::transparent();
                disabled_text   = Color::white();
                style.ripple    = Color{1.0f, 1.0f, 1.0f, 0.18f};
                break;
            case ButtonVariant::Subtle:
                idle_bg         = Color::transparent();
                hover_bg        = Color{0.0f, 0.0f, 0.0f, 0.0373f};
                pressed_bg      = Color{0.0f, 0.0f, 0.0f, 0.0241f};
                idle_border     = Color::transparent();
                hover_border    = Color::transparent();
                pressed_border  = Color::transparent();
                idle_text       = Color{0.0f, 0.0f, 0.0f, 0.90f};
                pressed_text    = Color{0.0f, 0.0f, 0.0f, 0.61f};
                disabled_bg     = Color::transparent();
                disabled_border = Color::transparent();
                disabled_text   = Color{0.0f, 0.0f, 0.0f, 0.36f};
                style.ripple    = Color{0.0f, 0.0f, 0.0f, 0.07f};
                break;
            case ButtonVariant::Danger:
                idle_bg         = Color{196.0f / 255.0f, 43.0f / 255.0f, 28.0f / 255.0f, 1.0f};
                hover_bg        = Color{209.0f / 255.0f, 52.0f / 255.0f, 38.0f / 255.0f, 1.0f};
                pressed_bg      = Color{168.0f / 255.0f, 36.0f / 255.0f, 23.0f / 255.0f, 1.0f};
                idle_border     = Color{0.0f, 0.0f, 0.0f, 0.08f};
                hover_border    = Color{0.0f, 0.0f, 0.0f, 0.10f};
                pressed_border  = Color::transparent();
                elev_edge       = Color{0.0f, 0.0f, 0.0f, 0.30f};
                idle_text       = Color::white();
                pressed_text    = Color{1.0f, 1.0f, 1.0f, 0.72f};
                disabled_bg     = Color{0.0f, 0.0f, 0.0f, 0.217f};
                disabled_border = Color::transparent();
                disabled_text   = Color::white();
                style.ripple    = Color{1.0f, 1.0f, 1.0f, 0.18f};
                break;
            case ButtonVariant::Standard:
            default:
                idle_bg         = Color{1.0f, 1.0f, 1.0f, 0.35f};
                hover_bg        = Color{249.0f / 255.0f, 249.0f / 255.0f, 249.0f / 255.0f, 0.25f};
                pressed_bg      = Color{249.0f / 255.0f, 249.0f / 255.0f, 249.0f / 255.0f, 0.30f};
                idle_border     = Color{0.0f, 0.0f, 0.0f, 0.058f};
                hover_border    = Color{0.0f, 0.0f, 0.0f, 0.058f};
                pressed_border  = Color{0.0f, 0.0f, 0.0f, 0.058f};
                elev_edge       = Color{0.0f, 0.0f, 0.0f, 0.16f};
                idle_text       = Color{0.0f, 0.0f, 0.0f, 0.90f};
                pressed_text    = Color{0.0f, 0.0f, 0.0f, 0.61f};
                disabled_bg     = Color{249.0f / 255.0f, 249.0f / 255.0f, 249.0f / 255.0f, 0.30f};
                disabled_border = Color{0.0f, 0.0f, 0.0f, 0.058f};
                disabled_text   = Color{0.0f, 0.0f, 0.0f, 0.36f};
                style.ripple    = Color{0.0f, 0.0f, 0.0f, 0.07f};
                break;
        }
        style.focus_ring = Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 1.0f};
    }

    // 3. 覆盖自定义参数 (若外部显式指定则优先采用)
    if (cfg.custom_bg) idle_bg = *cfg.custom_bg;
    if (cfg.custom_hover) hover_bg = *cfg.custom_hover;
    if (cfg.custom_active) pressed_bg = *cfg.custom_active;
    if (cfg.custom_border) idle_border = *cfg.custom_border;
    if (cfg.custom_text) {
        idle_text = *cfg.custom_text;
        pressed_text = *cfg.custom_text;
    }
    if (cfg.custom_height) style.height = *cfg.custom_height;
    if (cfg.custom_radius) style.corner_radius = *cfg.custom_radius;
    if (cfg.custom_padding) style.padding = *cfg.custom_padding;
    if (cfg.custom_font_size) style.font_size = *cfg.custom_font_size;
    if (cfg.border_width_explicit) style.border_width = cfg.border_width;

    // 4. 根据当前交互状态选取最终色值
    if (state.is_disabled || state.is_loading) {
        style.background = disabled_bg;
        style.border = disabled_border;
        style.text = disabled_text;
        style.elevation_edge = Color::transparent();
    } else if (state.is_pressed) {
        style.background = pressed_bg;
        style.border = pressed_border;
        style.text = pressed_text;
        style.elevation_edge = Color::transparent();
    } else if (state.is_hovered) {
        style.background = hover_bg;
        style.border = hover_border;
        style.text = idle_text;
        style.elevation_edge = elev_edge;
    } else {
        style.background = idle_bg;
        style.border = idle_border;
        style.text = idle_text;
        style.elevation_edge = elev_edge;
    }

    return style;
}

// ==============================================================================
// FluentButtonStyle — 框架内置默认 WinUI 3 / Fluent 2 样式实现
// ==============================================================================

void FluentButtonStyle::sync_tactile_config(const ButtonStyleConfig& cfg) {
    m_tactile_press.set_tuning(cfg.tactile_press_scale, cfg.tactile_tilt_shift);
    m_tactile_press.set_enabled(cfg.tactile_press);
}

void FluentButtonStyle::begin_ripple(Vec2 local_pt, Vec2 bounds_size,
                                     const ButtonStyleConfig& cfg,
                                     const ButtonInteractiveState& state,
                                     const Theme& theme,
                                     StyleHost& host) {
    if (!cfg.enable_ripple || state.is_disabled || state.is_loading) {
        m_ripple_active = false;
        return;
    }
    m_ripple_center = local_pt;

    const float corner_x = (local_pt.x > bounds_size.x * 0.5f) ? 0.0f : bounds_size.x;
    const float corner_y = (local_pt.y > bounds_size.y * 0.5f) ? 0.0f : bounds_size.y;
    const float dx = local_pt.x - corner_x;
    const float dy = local_pt.y - corner_y;
    const float max_radius = std::sqrt(dx * dx + dy * dy);

    const auto style = resolve_tokens(cfg, state, theme);
    const float duration = style.ripple_duration > 0.0f ? style.ripple_duration : 0.65f;

    m_ripple_radius_tween.start(4.0f, max_radius, duration, Easing::EaseOutCubic);
    m_ripple_opacity_tween.start(style.ripple.a, 0.0f, duration, Easing::Linear);
    m_ripple_radius = 4.0f;
    m_ripple_opacity = style.ripple.a;
    m_ripple_active = true;
    host.request_paint();
}

void FluentButtonStyle::on_event(const ButtonStyleEvent& ev,
                                 const ButtonData& data,
                                 const ButtonInteractiveState& state,
                                 const ButtonStyleConfig& cfg,
                                 const Theme& theme,
                                 StyleHost& host) {
    (void)data;
    sync_tactile_config(cfg);

    switch (ev.kind) {
        case ButtonStyleEvent::Kind::PointerEnter:
            if (!state.is_disabled && !state.is_loading) {
                m_tactile_press.on_enter();
                host.request_paint();
            }
            break;

        case ButtonStyleEvent::Kind::PointerHover:
            if (!ev.is_touch && !state.is_disabled && !state.is_loading) {
                bool need_paint = false;
                if (m_tactile_press.enabled()) {
                    m_tactile_press.on_move(ev.local_pos, ev.bounds_size);
                    need_paint = true;
                }
                if (theme.resolve_pointer_reveal(cfg.enable_pointer_reveal) &&
                    (!m_reveal_active ||
                     std::abs(m_reveal_pos.x - ev.local_pos.x) >= 1.5f ||
                     std::abs(m_reveal_pos.y - ev.local_pos.y) >= 1.5f)) {
                    m_reveal_active = true;
                    m_reveal_pos = ev.local_pos;
                    need_paint = true;
                }
                if (need_paint) {
                    host.request_paint();
                }
            }
            break;

        case ButtonStyleEvent::Kind::PointerExit:
        case ButtonStyleEvent::Kind::PointerCancel: {
            const bool had_fx = m_reveal_active || m_tactile_press.is_active();
            m_reveal_active = false;
            m_tactile_press.on_exit();
            if (had_fx) {
                host.request_paint();
            }
            break;
        }

        case ButtonStyleEvent::Kind::PressDown:
            if (!state.is_disabled && !state.is_loading) {
                m_tactile_press.on_down(ev.local_pos, ev.bounds_size);
                if (cfg.enable_ripple && MotionSettings::animations_enabled()) {
                    begin_ripple(ev.local_pos, ev.bounds_size, cfg, state, theme, host);
                }
                host.request_paint();
            }
            break;

        case ButtonStyleEvent::Kind::PressUp:
            m_tactile_press.on_up();
            host.request_paint();
            break;

        case ButtonStyleEvent::Kind::Activate:
            if (!state.is_disabled && !state.is_loading && cfg.enable_ripple && MotionSettings::animations_enabled()) {
                begin_ripple(Vec2{ev.bounds_size.x * 0.5f, ev.bounds_size.y * 0.5f},
                             ev.bounds_size, cfg, state, theme, host);
            }
            host.request_paint();
            break;

        case ButtonStyleEvent::Kind::DoubleClick:
        case ButtonStyleEvent::Kind::FocusChanged:
            host.request_paint();
            break;

        case ButtonStyleEvent::Kind::StateReset:
            if (state.is_disabled) {
                m_ripple_active = false;
                m_reveal_active = false;
                m_ripple_radius_tween.stop();
                m_ripple_opacity_tween.stop();
                m_tactile_press.on_exit();
            } else if (state.is_loading || !theme.resolve_pointer_reveal(cfg.enable_pointer_reveal)) {
                m_reveal_active = false;
            }
            host.request_paint();
            break;
    }
}

Vec2 FluentButtonStyle::measure(const ButtonData& data,
                                const ButtonInteractiveState& state,
                                const ButtonStyleConfig& cfg,
                                const BoxConstraints& constraints,
                                const Theme& theme,
                                RenderBox* child_box) {
    m_wrapped_lines.clear();
    m_cached_line_height = 0.0f;

    const auto style = resolve_tokens(cfg, state, theme);
    BoxConstraints effective = constraints;
    if (cfg.max_width >= 0.0f) {
        effective.max_width = std::max(effective.min_width, std::min(effective.max_width, cfg.max_width));
    }

    const float bw2 = style.border_width * 2.0f;

    // 1. 自定义 child 内容模式
    if (child_box) {
        const EdgeInsets pad = style.padding;
        const EdgeInsets total_inset(pad.top + style.border_width, pad.right + style.border_width,
                                     pad.bottom + style.border_width, pad.left + style.border_width);
        BoxConstraints child_constraints = effective.deflate(total_inset).loosen();
        if (cfg.custom_height) {
            const float inner_h = std::max(0.0f, *cfg.custom_height - pad.vertical() - bw2);
            child_constraints.max_height = std::min(child_constraints.max_height, inner_h);
        }
        child_box->layout(child_constraints, true);
        const Vec2 child_sz = child_box->size();

        const float desired_w = child_sz.x + pad.horizontal() + bw2;
        const float desired_h = cfg.custom_height
            ? style.height
            : std::max(style.height, child_sz.y + pad.vertical() + bw2);
        const Vec2 final_size = effective.constrain(Vec2{desired_w, desired_h});

        const float inner_w = std::max(0.0f, final_size.x - pad.horizontal() - bw2);
        const float inner_h = std::max(0.0f, final_size.y - pad.vertical() - bw2);
        const float ox = pad.left + style.border_width + std::max(0.0f, (inner_w - child_sz.x) * 0.5f);
        const float oy = pad.top + style.border_width + std::max(0.0f, (inner_h - child_sz.y) * 0.5f);
        child_box->set_offset(Vec2{std::round(ox), std::round(oy)});
        return final_size;
    }

    // 2. 内置图形 + 文字模式（支持 4 方向排布与长文本自动折行）
    const bool has_text = !data.text.empty();
    const auto graphic = compute_graphic_metrics(data, has_text, cfg.image_size, style.font_size);
    const bool has_graphic = (graphic.kind != ButtonGraphicKind::None);
    const EdgeInsets pad = resolve_effective_padding(
        style, cfg.custom_padding.has_value(), false, has_graphic, has_text);

    const float eff_gap = (has_graphic && has_text)
        ? ((cfg.icon_gap >= 0.0f) ? cfg.icon_gap : style.icon_gap)
        : 0.0f;
    const bool vertical = (cfg.icon_placement == ButtonIconPlacement::Top ||
                           cfg.icon_placement == ButtonIconPlacement::Bottom);

    float text_w = 0.0f;
    float text_h = 0.0f;
    if (has_text) {
        const Vec2 single = TextMeasure::measure(data.text, style.font_size);
        const bool has_newline = (data.text.find('\n') != std::string::npos ||
                                  data.text.find('\r') != std::string::npos);
        const float max_avail_text_w = (effective.max_width < BoxConstraints::kInfinity)
            ? std::max(1.0f, effective.max_width - pad.horizontal() - bw2 -
                             ((!vertical && has_graphic) ? (graphic.width + eff_gap) : 0.0f))
            : BoxConstraints::kInfinity;
        const bool needs_wrap = has_newline ||
            (cfg.text_wrap && max_avail_text_w < BoxConstraints::kInfinity && single.x > max_avail_text_w);

        if (needs_wrap) {
            const float wrap_w = (max_avail_text_w < BoxConstraints::kInfinity) ? max_avail_text_w : 1e9f;
            m_wrapped_lines = TextMeasure::wrap_lines(data.text, style.font_size, wrap_w);
            m_cached_line_height = TextMeasure::measure({}, style.font_size).y;
            for (const auto& line : m_wrapped_lines) {
                if (!line.empty()) {
                    text_w = std::max(text_w, TextMeasure::measure_width(line, style.font_size));
                }
            }
            text_h = m_cached_line_height * static_cast<float>(std::max<size_t>(1, m_wrapped_lines.size()));
        } else {
            text_w = single.x;
            text_h = single.y;
            m_cached_line_height = single.y;
        }
    }

    const float content_w = vertical
        ? std::max(graphic.width, text_w)
        : (graphic.width + eff_gap + text_w);
    const float content_h = vertical
        ? (graphic.height + eff_gap + text_h)
        : std::max(graphic.height, text_h);

    const float desired_w = content_w + pad.horizontal() + bw2;
    const float desired_h = cfg.custom_height
        ? style.height
        : std::max(style.height, content_h + pad.vertical() + bw2);

    return effective.constrain(Vec2{desired_w, desired_h});
}

void FluentButtonStyle::paint(PaintContext& context,
                              const Rect& bounds,
                              const ButtonData& data,
                              const ButtonInteractiveState& state,
                              const ButtonStyleConfig& cfg,
                              const Theme& theme,
                              const SurfaceMaterial* material_override,
                              RenderBox* child_box,
                              StyleHost& host) {
    sync_tactile_config(cfg);

    // 1. 推进水波纹与触感按压弹簧动效
    if (m_ripple_active) {
        if (!MotionSettings::animations_enabled()) {
            m_ripple_active = false;
            m_ripple_opacity = 0.0f;
        } else {
            const float dt = std::clamp(FrameClock::global().dt(), 1.0f / 240.0f, 0.1f);
            const bool r_active = m_ripple_radius_tween.tick(dt);
            const bool o_active = m_ripple_opacity_tween.tick(dt);
            m_ripple_radius = m_ripple_radius_tween.current_value();
            m_ripple_opacity = m_ripple_opacity_tween.current_value();
            m_ripple_active = r_active || o_active;
            if (m_ripple_active) {
                host.request_paint();
            }
        }
    }
    if (m_tactile_press.update()) {
        host.request_paint();
    }

    const bool tactile_active = m_tactile_press.is_active();
    const Rect paint_rect = tactile_active ? m_tactile_press.transform_rect(bounds) : bounds;
    const float tactile_scale = tactile_active ? m_tactile_press.current_scale() : 1.0f;

    const auto style = resolve_tokens(cfg, state, theme);
    const float r_tl = (cfg.custom_radii ? (*cfg.custom_radii)[0] : style.corner_radius) * tactile_scale;
    const float r_tr = (cfg.custom_radii ? (*cfg.custom_radii)[1] : style.corner_radius) * tactile_scale;
    const float r_br = (cfg.custom_radii ? (*cfg.custom_radii)[2] : style.corner_radius) * tactile_scale;
    const float r_bl = (cfg.custom_radii ? (*cfg.custom_radii)[3] : style.corner_radius) * tactile_scale;
    const float clip_r = std::max({r_tl, r_tr, r_br, r_bl});

    // 2. 绘制按钮表面材质（支持外部 material_override 注入）
    SurfaceMaterial default_mat;
    default_mat.kind = SurfaceKind::Solid;
    default_mat.fill = style.background;
    default_mat.border = style.border;
    default_mat.border_width = style.border_width;
    default_mat.corner_radii = {r_tl, r_tr, r_br, r_bl};
    default_mat.elevation_edge = (style.border_width > 0.0f) ? style.elevation_edge : Color{0.0f, 0.0f, 0.0f, 0.0f};
    default_mat.elevation_on_top = style.elevation_on_top;
    default_mat.is_dark = theme.is_dark;

    const SurfaceMaterial mat = material_override ? *material_override : default_mat;
    MaterialPainter::paint_surface(context, paint_rect, mat);

    // 3. 点击涟漪微动效 (裁剪于圆角边界内)
    if (m_ripple_active && m_ripple_opacity > 0.001f) {
        context.push_clip(paint_rect, clip_r);
        Color ripple_col = style.ripple;
        ripple_col.a = m_ripple_opacity;
        Rect ripple_rect = Rect::from_xywh(
            m_ripple_center.x - m_ripple_radius,
            m_ripple_center.y - m_ripple_radius,
            m_ripple_radius * 2.0f,
            m_ripple_radius * 2.0f
        );
        context.draw_rect(ripple_rect, ripple_col, m_ripple_radius, 0.0f);
        context.pop_clip();
    }

    // 4. 触感按压倾斜高光描边
    if (tactile_active && m_tactile_press.enabled() && !state.is_disabled) {
        const float bw = (style.border_width > 0.0f) ? style.border_width : 1.0f;
        const float press_w = std::clamp(0.35f + 0.65f * m_tactile_press.press_amount(), 0.25f, 1.0f);
        context.draw_directional_rim(
            paint_rect,
            Color{1.0f, 1.0f, 1.0f, 0.28f * press_w},
            Color{0.0f, 0.0f, 0.0f, 0.18f * press_w},
            clip_r, bw, m_tactile_press.tilted_light_dir(), 0.22f * press_w);
    }

    // 4.5 Fluent Pointer Reveal
    if (theme.resolve_pointer_reveal(cfg.enable_pointer_reveal) &&
        m_reveal_active && !state.is_disabled && !state.is_loading) {
        const bool use_light_sheen = theme.is_dark ||
            cfg.variant == ButtonVariant::Accent ||
            cfg.variant == ButtonVariant::Danger;
        const Color surface = use_light_sheen
            ? Color{1.0f, 1.0f, 1.0f, 0.11f}
            : Color{0.0f, 0.0f, 0.0f, 0.06f};
        const Color edge = use_light_sheen
            ? Color{1.0f, 1.0f, 1.0f, 0.34f}
            : Color{0.0f, 0.0f, 0.0f, 0.24f};
        const float reveal_bw = (style.border_width > 0.0f) ? style.border_width : 1.0f;
        context.draw_pointer_reveal_rounded(paint_rect, m_reveal_pos, 64.0f, surface, edge,
                                            r_tl, r_tr, r_br, r_bl, reveal_bw);
    }

    // 5. 内容绘制：优先自定义 child 插槽，其次内置图形/图标/单行或多行文字
    const auto graphic = compute_graphic_metrics(data, !data.text.empty(), cfg.image_size, style.font_size);
    const bool has_graphic = (graphic.kind != ButtonGraphicKind::None);
    const bool has_text = !data.text.empty();

    if (child_box || has_graphic || has_text) {
        context.push_clip(paint_rect, clip_r);
        const float rs = std::max(1.0f, context.render_scale());
        const float dx = tactile_active ? ((paint_rect.min_x + paint_rect.max_x) * 0.5f - (bounds.min_x + bounds.max_x) * 0.5f) : 0.0f;
        const float dy = tactile_active ? ((paint_rect.min_y + paint_rect.max_y) * 0.5f - (bounds.min_y + bounds.max_y) * 0.5f) : 0.0f;
        const Vec2 content_shift{std::round(dx * rs) / rs, std::round(dy * rs) / rs};
        std::optional<PaintContext::OffsetScope> content_offset;
        if (tactile_active && (std::abs(content_shift.x) > 0.001f || std::abs(content_shift.y) > 0.001f)) {
            content_offset.emplace(context, content_shift);
        }

        if (child_box) {
            PaintContext::OffsetScope child_scope(context, child_box->offset());
            child_box->paint(context);
        } else {
            const float box_w = bounds.width();
            const float box_h = bounds.height();
            const EdgeInsets pad = resolve_effective_padding(
                style, cfg.custom_padding.has_value(), false, has_graphic, has_text);
            const float eff_gap = (has_graphic && has_text)
                ? ((cfg.icon_gap >= 0.0f) ? cfg.icon_gap : style.icon_gap)
                : 0.0f;
            const bool vertical = (cfg.icon_placement == ButtonIconPlacement::Top ||
                                   cfg.icon_placement == ButtonIconPlacement::Bottom);
            const float color_opacity = (state.is_disabled || state.is_loading) ? 0.38f : 1.0f;

            const bool multi_line = !m_wrapped_lines.empty();
            float text_w = 0.0f;
            float text_h = 0.0f;
            float line_h = m_cached_line_height;
            if (has_text) {
                if (multi_line) {
                    if (line_h <= 0.0f) {
                        line_h = TextMeasure::measure({}, style.font_size).y;
                    }
                    for (const auto& line : m_wrapped_lines) {
                        if (!line.empty()) {
                            text_w = std::max(text_w, TextMeasure::measure_width(line, style.font_size));
                        }
                    }
                    text_h = line_h * static_cast<float>(m_wrapped_lines.size());
                } else {
                    const Vec2 measured = TextMeasure::measure(data.text, style.font_size);
                    text_w = measured.x;
                    text_h = measured.y;
                    line_h = measured.y;
                }
            }

            const float total_w = vertical
                ? std::max(graphic.width, text_w)
                : (graphic.width + eff_gap + text_w);
            const float total_h = vertical
                ? (graphic.height + eff_gap + text_h)
                : std::max(graphic.height, text_h);

            const float avail_left = pad.left + style.border_width;
            const float avail_top = pad.top + style.border_width;
            const float avail_w = std::max(0.0f, box_w - pad.horizontal() - style.border_width * 2.0f);
            const float avail_h = std::max(0.0f, box_h - pad.vertical() - style.border_width * 2.0f);

            const float block_x = (avail_w >= total_w)
                ? (avail_left + (avail_w - total_w) * 0.5f)
                : std::max(2.0f, (box_w - total_w) * 0.5f);
            const float block_y = (avail_h >= total_h)
                ? (avail_top + (avail_h - total_h) * 0.5f)
                : std::max(2.0f, (box_h - total_h) * 0.5f);

            float gx = block_x;
            float gy = block_y;
            float tx = block_x;
            float ty = block_y;

            if (vertical) {
                gx = block_x + (total_w - graphic.width) * 0.5f;
                tx = block_x + (total_w - text_w) * 0.5f;
                if (cfg.icon_placement == ButtonIconPlacement::Top) {
                    gy = block_y;
                    ty = block_y + (has_graphic ? (graphic.height + eff_gap) : 0.0f);
                } else {
                    ty = block_y;
                    gy = block_y + (has_text ? (text_h + eff_gap) : 0.0f);
                }
            } else {
                gy = block_y + (total_h - graphic.height) * 0.5f;
                ty = block_y + (total_h - text_h) * 0.5f;
                if (cfg.icon_placement == ButtonIconPlacement::Leading) {
                    gx = block_x;
                    tx = block_x + (has_graphic ? (graphic.width + eff_gap) : 0.0f);
                } else {
                    tx = block_x;
                    gx = block_x + (has_text ? (text_w + eff_gap) : 0.0f);
                }
            }

            // 绘制图形/图标
            if (has_graphic) {
                const Rect ir = Rect::from_xywh(std::round(gx), std::round(gy), graphic.width, graphic.height);
                switch (graphic.kind) {
                    case ButtonGraphicKind::Bitmap: {
                        const uint64_t draw_key = data.image->cache_key;
                        const uint8_t* draw_pixels = data.image->pixels.data();
                        uint32_t frame_rev = 0;
                        if (!data.image->frames.empty()) {
                            size_t frame_idx = 0;
                            if (data.image->is_animated()) {
                                frame_idx = data.image->sample_frame_index(std::chrono::steady_clock::now());
                                host.request_paint();
                            }
                            draw_pixels = data.image->frames[frame_idx].pixels.data();
                            frame_rev = static_cast<uint32_t>(frame_idx);
                        }
                        if (draw_pixels) {
                            context.draw_image(draw_key, ir, data.image->width, data.image->height,
                                               draw_pixels, cfg.image_corner_radius,
                                               Color{1.0f, 1.0f, 1.0f, color_opacity},
                                               Rect{0.0f, 0.0f, 1.0f, 1.0f}, frame_rev);
                        }
                        break;
                    }
                    case ButtonGraphicKind::SvgFile:
                        if (cfg.svg_preserve_color) {
                            SvgEngine::draw_svg_file_color(context, data.svg_file, ir, color_opacity);
                        } else {
                            SvgEngine::draw_svg_file(context, data.svg_file, ir, style.text);
                        }
                        break;
                    case ButtonGraphicKind::SvgXml:
                        if (cfg.svg_preserve_color) {
                            SvgEngine::draw_svg_xml_color(context, data.svg_xml, ir, color_opacity);
                        } else {
                            SvgEngine::draw_svg_xml(context, data.svg_xml, ir, style.text);
                        }
                        break;
                    case ButtonGraphicKind::SvgPath:
                        SvgEngine::draw_svg_path(context, data.svg_path, 24.0f, 24.0f, ir, style.text);
                        break;
                    case ButtonGraphicKind::TextIcon: {
                        const float icon_fs = (cfg.image_size > 0.0f) ? cfg.image_size : style.font_size;
                        const Vec2 icon_m = TextMeasure::measure(data.icon, icon_fs);
                        const float ix = std::round(gx + (graphic.width - icon_m.x) * 0.5f);
                        const float iy = std::round(gy + (graphic.height - icon_m.y) * 0.5f);
                        context.draw_text(data.icon, PointF{ix, iy}, icon_fs, style.text);
                        break;
                    }
                    case ButtonGraphicKind::None:
                        break;
                }
            }

            // 绘制单行或多行文字
            if (has_text) {
                if (multi_line) {
                    const bool center_lines = !has_graphic || vertical;
                    for (size_t i = 0; i < m_wrapped_lines.size(); ++i) {
                        const std::string& line = m_wrapped_lines[i];
                        if (line.empty()) continue;
                        float lx = tx;
                        if (center_lines) {
                            const float lw = TextMeasure::measure_width(line, style.font_size);
                            lx = tx + (text_w - lw) * 0.5f;
                        }
                        const float ly = ty + static_cast<float>(i) * line_h;
                        context.draw_text(line, PointF{std::round(lx), std::round(ly)}, style.font_size, style.text);
                    }
                } else {
                    context.draw_text(data.text, PointF{std::round(tx), std::round(ty)}, style.font_size, style.text);
                }
            }
        }

        context.pop_clip();
    }
}

float FluentButtonStyle::surface_corner_radius(const ButtonStyleConfig& cfg,
                                               const ButtonInteractiveState& state,
                                               const Theme& theme) const noexcept {
    return resolve_tokens(cfg, state, theme).corner_radius;
}

float FluentButtonStyle::resolved_font_size(const ButtonStyleConfig& cfg,
                                            const ButtonInteractiveState& state,
                                            const Theme& theme) const noexcept {
    return cfg.custom_font_size.value_or(resolve_tokens(cfg, state, theme).font_size);
}

Color FluentButtonStyle::resolved_text_color(const ButtonStyleConfig& cfg,
                                             const ButtonInteractiveState& state,
                                             const Theme& theme) const noexcept {
    return cfg.custom_text.value_or(resolve_tokens(cfg, state, theme).text);
}

ResolvedButtonStyle FluentButtonStyle::resolve_tokens(const ButtonStyleConfig& cfg,
                                                      const ButtonInteractiveState& state,
                                                      const Theme& theme) const {
    return ButtonStyleResolver::resolve(cfg, state, theme);
}

} // namespace ktui
