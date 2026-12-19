#include <ktui/widgets/textbox/textbox_style.hpp>
#include <ktui/presentation/text_measure.hpp>

#include <algorithm>
#include <cmath>

namespace ktui {

ResolvedTextBoxStyle TextBoxStyleResolver::resolve(const TextBoxData& data,
                                        const TextBoxInteractiveState& state,
                                        const Theme& theme,
                                        std::optional<Color> custom_bg,
                                        std::optional<Color> custom_border,
                                        std::optional<Color> custom_focused_border,
                                        std::optional<Color> custom_text,
                                        std::optional<Color> custom_placeholder,
                                        std::optional<float> custom_height,
                                        std::optional<float> custom_radius,
                                        std::optional<EdgeInsets> custom_padding,
                                        std::optional<float> custom_font_size) {
    ResolvedTextBoxStyle style;

    style.height = 28.0f;
    style.corner_radius = 5.0f;
    style.border_width = 0.0f;
    style.underline_height = 1.0f;
    style.focus_line_height = 2.0f;
    style.padding = EdgeInsets(4.0f, 8.0f);
    style.font_size = data.font_size > 0.0f ? data.font_size : 13.0f;
    style.caret_width = 1.5f;
    style.caret_blink_ms = 530;

    Color idle_bg       = theme.colors.control_fill_default;
    Color hover_bg      = theme.colors.control_fill_secondary;
    Color focus_bg      = theme.colors.control_fill_input_active;
    Color disabled_bg   = theme.colors.control_fill_disabled;

    Color idle_text     = theme.colors.text_primary;
    Color disabled_text = theme.colors.text_disabled;

    style.border           = Color::transparent();
    style.underline        = theme.colors.control_stroke_bottom;
    style.focus_indicator  = theme.colors.primary;
    style.placeholder      = theme.colors.text_muted;
    style.caret            = theme.colors.primary;
    style.selection        = theme.colors.primary;
    style.selection_text   = theme.colors.on_primary;

    // 覆盖自定义显式参数 (若外部显式传入边框，才启用四周描边)
    if (custom_bg) {
        idle_bg  = *custom_bg;
        hover_bg = *custom_bg;
        focus_bg = *custom_bg;
        hover_bg.a = std::min(1.0f, hover_bg.a + 0.06f);
        focus_bg.a = std::min(1.0f, focus_bg.a + 0.12f);
    }
    if (custom_border) {
        style.border = *custom_border;
        style.border_width = 1.0f;
    }
    if (custom_focused_border) {
        style.focus_indicator = *custom_focused_border;
        style.caret = *custom_focused_border;
    }
    if (custom_text) idle_text = *custom_text;
    if (custom_placeholder) style.placeholder = *custom_placeholder;
    if (custom_height) style.height = *custom_height;
    if (custom_radius) style.corner_radius = *custom_radius;
    if (custom_padding) style.padding = *custom_padding;
    if (custom_font_size) style.font_size = *custom_font_size;

    // 根据状态选取最终颜色
    if (state.is_disabled) {
        style.background = disabled_bg;
        style.text = disabled_text;
        style.underline = Color::transparent();
    } else if (state.is_focused) {
        style.background = focus_bg;
        style.text = idle_text;
    } else if (state.is_hovered) {
        style.background = hover_bg;
        style.text = idle_text;
    } else {
        style.background = idle_bg;
        style.text = idle_text;
    }

    return style;
}

Color FluentTextBoxStyle::lerp_color(const Color& a, const Color& b, float t) noexcept {
    const float c = std::clamp(t, 0.0f, 1.0f);
    const float aa = a.a;
    const float ba = b.a;
    const float out_a = aa + (ba - aa) * c;
    if (out_a <= 0.0001f) {
        return Color{0.0f, 0.0f, 0.0f, 0.0f};
    }
    const float pr = a.r * aa + (b.r * ba - a.r * aa) * c;
    const float pg = a.g * aa + (b.g * ba - a.g * aa) * c;
    const float pb = a.b * aa + (b.b * ba - a.b * aa) * c;
    return Color{pr / out_a, pg / out_a, pb / out_a, out_a};
}

Vec2 FluentTextBoxStyle::measure(const TextBoxData& /*data*/,
                                 const TextBoxInteractiveState& /*state*/,
                                 const ResolvedTextBoxStyle& resolved,
                                 float preferred_width,
                                 const BoxConstraints& constraints,
                                 const Theme& /*theme*/) const {
    return constraints.constrain(Vec2{preferred_width, resolved.height});
}

void FluentTextBoxStyle::on_focus_changed(bool focused, StyleHost& host) {
    if (focused) {
        m_focus_line_tween.start(m_focus_line_tween.current_value(), 1.0f, kAfterDurationSec, Easing::EaseOutCubic);
        m_before_from = m_before_progress;
        m_before_to = 1.0f;
        m_after_from = m_after_scale;
        m_after_to = 1.0f;
        m_placeholder_from = m_placeholder_opacity;
        m_placeholder_to = 0.0f;
    } else {
        m_focus_line_tween.start(m_focus_line_tween.current_value(), 0.0f, kBeforeDurationSec, Easing::EaseOutCubic);
        m_before_from = m_before_progress;
        m_before_to = 0.0f;
        m_after_from = m_after_scale;
        m_after_to = 0.0f;
        m_placeholder_from = m_placeholder_opacity;
        m_placeholder_to = 1.0f;
    }
    if (!MotionSettings::animations_enabled()) {
        m_before_progress = m_before_to;
        m_before_elapsed = kBeforeDurationSec;
        m_after_scale = m_after_to;
        m_after_elapsed = kAfterDurationSec;
        m_placeholder_opacity = m_placeholder_to;
        m_placeholder_elapsed = kPlaceholderDurationSec;
    } else {
        m_before_elapsed = 0.0f;
        m_after_elapsed = 0.0f;
        m_placeholder_elapsed = 0.0f;
    }
    m_last_tick_time = std::chrono::steady_clock::now();
    host.request_paint();
}

void FluentTextBoxStyle::on_caret_activity() {
    m_spring_caret.notify_activity();
}

void FluentTextBoxStyle::on_reset_caret() {
    m_spring_caret.reset();
}

void FluentTextBoxStyle::paint(PaintContext& context,
                               const Rect& bounds,
                               const TextBoxData& data,
                               const TextBoxInteractiveState& state,
                               const ResolvedTextBoxStyle& style,
                               const TextBoxPaintState& ps,
                               const Theme& theme,
                               StyleHost& host) {
    auto now = std::chrono::steady_clock::now();
    float dt = 0.0f;
    if (m_last_tick_time.time_since_epoch().count() != 0) {
        dt = std::clamp(std::chrono::duration<float>(now - m_last_tick_time).count(), 0.0f, 0.033f);
    }
    m_last_tick_time = now;

    if (!m_bg_initialized || !MotionSettings::animations_enabled()) {
        m_bg_initialized = true;
        m_bg_from = style.background;
        m_bg_to = style.background;
        m_bg_current = style.background;
        m_bg_elapsed = kBgDurationSec;
    } else if (m_bg_to.r != style.background.r || m_bg_to.g != style.background.g ||
               m_bg_to.b != style.background.b || m_bg_to.a != style.background.a) {
        m_bg_from = m_bg_current;
        m_bg_to = style.background;
        m_bg_elapsed = 0.0f;
    }

    bool any_anim_active = false;
    if (!MotionSettings::animations_enabled()) {
        m_bg_current = m_bg_to;
        m_bg_elapsed = kBgDurationSec;
        m_before_progress = m_before_to;
        m_before_elapsed = kBeforeDurationSec;
        m_after_scale = m_after_to;
        m_after_elapsed = kAfterDurationSec;
        m_placeholder_opacity = m_placeholder_to;
        m_placeholder_elapsed = kPlaceholderDurationSec;
    } else {
        if (m_bg_elapsed < kBgDurationSec) {
            m_bg_elapsed = std::min(kBgDurationSec, m_bg_elapsed + dt);
            float t = kCurveBg.evaluate(m_bg_elapsed / kBgDurationSec);
            m_bg_current = lerp_color(m_bg_from, m_bg_to, t);
            if (m_bg_elapsed < kBgDurationSec) any_anim_active = true;
        } else {
            m_bg_current = m_bg_to;
        }

        if (m_focus_line_tween.is_active()) {
            if (dt > 0.0f) m_focus_line_tween.tick(dt);
            if (m_focus_line_tween.is_active()) any_anim_active = true;
        }

        if (m_before_elapsed < kBeforeDurationSec) {
            m_before_elapsed = std::min(kBeforeDurationSec, m_before_elapsed + dt);
            float t = kCurveBefore.evaluate(m_before_elapsed / kBeforeDurationSec);
            m_before_progress = m_before_from + (m_before_to - m_before_from) * t;
            if (m_before_elapsed < kBeforeDurationSec) any_anim_active = true;
        } else {
            m_before_progress = m_before_to;
        }

        if (m_after_elapsed < kAfterDurationSec) {
            m_after_elapsed = std::min(kAfterDurationSec, m_after_elapsed + dt);
            float t = kCurveAfter.evaluate(m_after_elapsed / kAfterDurationSec);
            m_after_scale = m_after_from + (m_after_to - m_after_from) * t;
            if (m_after_elapsed < kAfterDurationSec) any_anim_active = true;
        } else {
            m_after_scale = m_after_to;
        }

        if (m_placeholder_elapsed < kPlaceholderDurationSec) {
            m_placeholder_elapsed = std::min(kPlaceholderDurationSec, m_placeholder_elapsed + dt);
            float t = kCurveAfter.evaluate(m_placeholder_elapsed / kPlaceholderDurationSec);
            m_placeholder_opacity = m_placeholder_from + (m_placeholder_to - m_placeholder_from) * t;
            if (m_placeholder_elapsed < kPlaceholderDurationSec) any_anim_active = true;
        } else {
            m_placeholder_opacity = m_placeholder_to;
        }
    }

    if (any_anim_active) {
        host.request_paint();
    }

    // 输入框表面材质绘制
    SurfaceMaterial default_mat;
    default_mat.kind = SurfaceKind::Solid;
    default_mat.fill = m_bg_current;
    default_mat.border = style.border;
    default_mat.border_width = style.border_width;
    default_mat.corner_radii = {style.corner_radius, style.corner_radius, 0.0f, 0.0f};
    default_mat.is_dark = theme.is_dark;
    MaterialPainter::paint_surface(context, bounds, ps.surface_override ? *ps.surface_override : default_mat);

    // 底部全宽 1px 底线 (:before)
    float resting_line_y = bounds.max_y - style.underline_height;
    Color before_col = state.is_disabled
        ? style.underline
        : lerp_color(style.underline, style.focus_indicator, m_before_progress);
    if (!ps.borderless_inline && before_col.a > 0.001f && style.underline_height > 0.0f) {
        context.draw_rect(Rect::from_xywh(bounds.min_x, resting_line_y, bounds.width(), style.underline_height),
                          before_col, 0.0f, 0.0f);
    }

    // 文本内容区域裁剪
    float reveal_btn_w = (data.is_password && data.show_reveal_button) ? 22.0f : 0.0f;
    float clear_btn_w = (data.show_clear_button && !data.text.empty() && !data.is_read_only && !state.is_disabled) ? 22.0f : 0.0f;
    Rect content_rect = Rect::from_xywh(
        bounds.min_x + style.padding.left,
        bounds.min_y + style.padding.top,
        std::max(0.0f, bounds.width() - style.padding.horizontal() - reveal_btn_w - clear_btn_w),
        std::max(0.0f, bounds.height() - style.padding.vertical())
    );

    context.push_clip(content_rect, 0.0f);

    const std::string& display_text = ps.display_text;
    float font_sz = style.font_size;
    float line_height = TextMeasure::measure(display_text, font_sz).y;
    float text_y = content_rect.min_y + (content_rect.height() - line_height) * 0.5f;
    float start_x = content_rect.min_x - ps.scroll_offset_x;

    // 主体文字或占位符
    if (!display_text.empty()) {
        context.draw_text(display_text, PointF{start_x, text_y}, font_sz, style.text);

        if (state.is_focused && ps.has_selection && ps.ime_preedit.empty()) {
            float sel_x1 = start_x + TextMeasure::cursor_x(display_text, font_sz, ps.sel_start_display);
            float sel_x2 = start_x + TextMeasure::cursor_x(display_text, font_sz, ps.sel_end_display);
            float sel_h = std::min(content_rect.height(), std::max(line_height + 2.0f, font_sz + 4.0f));
            float sel_y = content_rect.min_y + (content_rect.height() - sel_h) * 0.5f;
            Rect sel_rect = Rect::from_xywh(
                std::min(sel_x1, sel_x2),
                sel_y,
                std::abs(sel_x2 - sel_x1),
                sel_h
            );
            if (sel_rect.width() > 0.0f) {
                context.draw_rect(sel_rect, style.selection, 0.0f, 0.0f);
                context.push_clip(sel_rect, 0.0f);
                context.draw_text(display_text, PointF{start_x, text_y}, font_sz, style.selection_text);
                context.pop_clip();
            }
        }
    } else if (!data.placeholder.empty() && ps.ime_preedit.empty() && m_placeholder_opacity > 0.005f) {
        Color ph_col = style.placeholder;
        ph_col.a *= m_placeholder_opacity;
        context.draw_text(data.placeholder, PointF{start_x, text_y}, font_sz, ph_col);
    }

    // 幽灵补全后缀
    if (!ps.ghost_suffix.empty() && ps.ime_preedit.empty() && !display_text.empty()) {
        float ghost_x = start_x + TextMeasure::measure_width(display_text, font_sz);
        Color ghost_col = style.placeholder;
        ghost_col.a = std::min(ghost_col.a, 0.45f);
        context.draw_text(std::string(ps.ghost_suffix), PointF{ghost_x, text_y}, font_sz, ghost_col);
    }

    // IME 预编辑下划线
    if (!ps.ime_preedit.empty()) {
        float preedit_start_x = start_x + TextMeasure::cursor_x(display_text, font_sz, ps.preedit_start);
        float preedit_end_x = start_x + TextMeasure::cursor_x(display_text, font_sz, ps.preedit_start + ps.ime_preedit.size());
        float underline_y = bounds.max_y - style.padding.bottom - 1.0f;
        context.draw_rect(Rect::from_xywh(std::min(preedit_start_x, preedit_end_x), underline_y, std::abs(preedit_end_x - preedit_start_x), 1.5f), style.focus_indicator, 0.0f, 0.0f);
    }

    // 精致 1.5px 闪烁光标
    if (state.is_focused && !state.is_disabled) {
        size_t visual_cursor = ps.preedit_start + std::min(ps.ime_preedit_cursor, ps.ime_preedit.size());
        float cursor_x = start_x + TextMeasure::cursor_x(display_text, font_sz, visual_cursor);
        float caret_h = font_sz + 2.0f;
        float caret_y = bounds.min_y + (bounds.height() - caret_h) * 0.5f;
        if (ps.smooth_caret) {
            auto frame = m_spring_caret.evaluate(cursor_x, caret_y, style.caret_width, caret_h, true, state.is_disabled);
            if (frame.visible) {
                Color caret_col = style.caret;
                caret_col.a *= frame.opacity;
                if (caret_col.a > 0.01f) {
                    context.draw_rect(frame.rect, caret_col, style.caret_width * 0.5f, 0.0f);
                }
            }
            if (frame.animating) host.request_paint();
        } else if (ps.blink_visible) {
            context.draw_rect(Rect::from_xywh(cursor_x, caret_y, style.caret_width, caret_h), style.caret, 0.0f, 0.0f);
        }
    } else if (ps.smooth_caret) {
        m_spring_caret.reset();
    }

    context.pop_clip();

    // 底部 2px 动态聚焦展开条 (:after)
    if (!ps.borderless_inline && m_after_scale > 0.001f && !state.is_disabled) {
        float active_w = bounds.width() * m_after_scale;
        float active_x = bounds.min_x + (bounds.width() - active_w) * 0.5f;
        float line_y = bounds.max_y - style.focus_line_height;
        context.draw_rect(Rect::from_xywh(active_x, line_y, active_w, style.focus_line_height), style.focus_indicator, 0.0f, 0.0f);
    }

    // 幽灵补全右侧按键提示胶囊或状态指示圆点
    if (!ps.ghost_suffix.empty() && !ps.ghost_badge.empty()) {
        std::string badge_str(ps.ghost_badge);
        Vec2 bs = TextMeasure::measure(badge_str, 10.5f, FontWeight::Medium);
        float bw = bs.x + 12.0f;
        Rect br = Rect::from_xywh(bounds.max_x - bw - 6.0f, (bounds.height() - 20.0f) * 0.5f, bw, 20.0f);
        context.draw_rect(br, theme.is_dark ? Color{1, 1, 1, 0.08f} : Color{0, 0, 0, 0.05f}, 4.0f, 0.0f);
        context.draw_rect(br, theme.is_dark ? Color{1, 1, 1, 0.14f} : Color{0, 0, 0, 0.12f}, 4.0f, 1.0f);
        context.draw_text(badge_str,
                          PointF{std::round(br.min_x + 6.0f), std::round(br.min_y + (20.0f - bs.y) * 0.5f)},
                          10.5f, style.placeholder, FontWeight::Medium);
    } else if (ps.show_status_dot) {
        float r = 3.5f;
        float cx = bounds.max_x - 11.0f;
        float cy = bounds.min_y + bounds.height() * 0.5f;
        context.draw_rect(Rect::from_xywh(cx - r, cy - r, r * 2.0f, r * 2.0f), ps.status_dot_color, r, 0.0f);
    }

    // 右侧清空 (×) 按钮
    if (data.show_clear_button && !data.text.empty() && !data.is_read_only && !state.is_disabled) {
        const float cx = bounds.max_x - reveal_btn_w - 13.0f;
        const float cy = bounds.min_y + bounds.height() * 0.5f;
        const Color x_col = state.is_hovered ? style.text : style.placeholder;
        context.draw_line(PointF{cx - 3.5f, cy - 3.5f}, PointF{cx + 3.5f, cy + 3.5f}, x_col, 1.35f);
        context.draw_line(PointF{cx + 3.5f, cy - 3.5f}, PointF{cx - 3.5f, cy + 3.5f}, x_col, 1.35f);
    }

    // 密码模式显隐切换眼睛图标
    if (data.is_password && data.show_reveal_button) {
        float eye_cx = bounds.max_x - 12.0f;
        float eye_cy = bounds.min_y + bounds.height() * 0.5f;
        Color eye_col = style.placeholder;
        Rect eye_rect = Rect::from_xywh(eye_cx - 6.0f, eye_cy - 4.0f, 12.0f, 8.0f);
        context.draw_rect(eye_rect, eye_col, 4.0f, 1.0f);
        context.draw_rect(Rect::from_xywh(eye_cx - 2.0f, eye_cy - 2.0f, 4.0f, 4.0f), eye_col, 2.0f, 0.0f);
        if (!data.is_password_revealed) {
            context.draw_rect(Rect::from_xywh(eye_cx - 5.0f, eye_cy - 1.0f, 10.0f, 1.2f), eye_col, 0.0f, 0.0f);
        }
    }
}

} // namespace ktui
