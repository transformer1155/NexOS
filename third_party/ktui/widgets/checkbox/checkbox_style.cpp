#include <ktui/widgets/checkbox/checkbox_style.hpp>
#include <ktui/presentation/text_measure.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ktui {

ResolvedCheckboxStyle CheckboxStyleResolver::resolve(const CheckboxData& data,
                                                     const CheckboxInteractiveState& state,
                                                     const CheckboxStyleConfig& cfg,
                                                     const Theme& theme) {
    ResolvedCheckboxStyle style;

    style.box_size = cfg.custom_box_size ? *cfg.custom_box_size : (cfg.box_size > 0.0f ? cfg.box_size : 18.0f);
    style.corner_radius = cfg.custom_radius ? *cfg.custom_radius : (cfg.corner_radius >= 0.0f ? cfg.corner_radius : 3.0f);
    style.font_size = cfg.custom_font_size ? *cfg.custom_font_size : (cfg.font_size > 0.0f ? cfg.font_size : 13.0f);
    style.gap = cfg.gap > 0.0f ? cfg.gap : 8.0f;
    style.border_width = 1.2f;

    const float scale = style.box_size / 18.0f;
    style.stroke_width = std::max(1.2f, 1.9f * scale);

    Color idle_unchecked_bg, hover_unchecked_bg;
    Color idle_unchecked_border, hover_unchecked_border;
    Color checked_bg, checked_hover_bg;
    Color idle_text, disabled_text;

    if (theme.is_dark) {
        idle_unchecked_bg      = Color{0.14f, 0.14f, 0.16f, 0.40f};
        hover_unchecked_bg     = Color{0.18f, 0.18f, 0.22f, 0.70f};
        idle_unchecked_border  = Color{1.0f, 1.0f, 1.0f, 0.45f};
        hover_unchecked_border = Color{1.0f, 1.0f, 1.0f, 0.75f};

        checked_bg             = Color{0.0f, 0.525f, 0.941f, 1.0f};
        checked_hover_bg       = Color{0.10f, 0.58f, 0.96f, 1.0f};

        style.check_mark       = Color::white();
        idle_text              = Color{0.95f, 0.95f, 0.98f, 1.0f};
        disabled_text          = Color{0.50f, 0.50f, 0.53f, 0.60f};
        style.focus_ring       = Color{0.0f, 0.525f, 0.941f, 1.0f};
    } else {
        idle_unchecked_bg      = Color{1.0f, 1.0f, 1.0f, 1.0f};
        hover_unchecked_bg     = Color{0.96f, 0.96f, 0.98f, 1.0f};
        idle_unchecked_border  = Color{0.0f, 0.0f, 0.0f, 0.40f};
        hover_unchecked_border = Color{0.0f, 0.0f, 0.0f, 0.70f};

        checked_bg             = Color{0.0f, 0.47f, 0.84f, 1.0f};
        checked_hover_bg       = Color{0.08f, 0.54f, 0.92f, 1.0f};

        style.check_mark       = Color::white();
        idle_text              = Color{0.12f, 0.12f, 0.15f, 1.0f};
        disabled_text          = Color{0.65f, 0.65f, 0.70f, 0.65f};
        style.focus_ring       = Color{0.0f, 0.47f, 0.84f, 1.0f};
    }

    if (cfg.custom_bg_normal) idle_unchecked_bg = *cfg.custom_bg_normal;
    if (cfg.custom_bg_checked) checked_bg = *cfg.custom_bg_checked;
    if (cfg.custom_border) idle_unchecked_border = *cfg.custom_border;
    if (cfg.custom_check_mark) style.check_mark = *cfg.custom_check_mark;
    if (cfg.custom_text) idle_text = *cfg.custom_text;

    const bool is_checked_or_ind = (data.state != CheckState::Unchecked);

    if (state.is_disabled) {
        style.box_background = is_checked_or_ind
            ? Color{checked_bg.r, checked_bg.g, checked_bg.b, 0.40f}
            : Color{idle_unchecked_bg.r, idle_unchecked_bg.g, idle_unchecked_bg.b, 0.30f};
        style.box_border = is_checked_or_ind
            ? Color{checked_bg.r, checked_bg.g, checked_bg.b, 0.40f}
            : Color{idle_unchecked_border.r, idle_unchecked_border.g, idle_unchecked_border.b, 0.20f};
        style.check_mark = Color{style.check_mark.r, style.check_mark.g, style.check_mark.b, 0.45f};
        style.text = disabled_text;
    } else if (state.is_hovered) {
        style.box_background = is_checked_or_ind ? checked_hover_bg : hover_unchecked_bg;
        style.box_border = is_checked_or_ind ? checked_hover_bg : hover_unchecked_border;
        style.text = idle_text;
    } else {
        style.box_background = is_checked_or_ind ? checked_bg : idle_unchecked_bg;
        style.box_border = is_checked_or_ind ? checked_bg : idle_unchecked_border;
        style.text = idle_text;
    }

    return style;
}

void FluentCheckboxStyle::on_event(const CheckboxStyleEvent& ev,
                                   const CheckboxData&,
                                   const CheckboxInteractiveState&,
                                   const CheckboxStyleConfig&,
                                   const Theme&,
                                   StyleHost& host) {
    if (ev.kind == CheckboxStyleEvent::Kind::StateChanged) {
        const float fill_val = (ev.state == CheckState::Unchecked) ? 0.0f : 1.0f;
        const float check_val = (ev.state == CheckState::Checked) ? 1.0f : 0.0f;
        const float ind_val = (ev.state == CheckState::Indeterminate) ? 1.0f : 0.0f;

        if (ev.animate) {
            m_fill_tween.start(m_fill_tween.current_value(), fill_val, 0.16f, Easing::EaseOutQuad);
            m_check_tween.start(m_check_tween.current_value(), check_val, 0.22f, Easing::EaseOutCubic);
            m_indeterminate_tween.start(m_indeterminate_tween.current_value(), ind_val, 0.18f, Easing::EaseOutQuad);
        } else {
            m_fill_tween.start(fill_val, fill_val, 0.0001f); m_fill_tween.stop();
            m_check_tween.start(check_val, check_val, 0.0001f); m_check_tween.stop();
            m_indeterminate_tween.start(ind_val, ind_val, 0.0001f); m_indeterminate_tween.stop();
        }
        m_last_tick_time = std::chrono::steady_clock::now();
    }
    host.request_paint();
}

Vec2 FluentCheckboxStyle::measure(const CheckboxData& data,
                                  const CheckboxInteractiveState& state,
                                  const CheckboxStyleConfig& cfg,
                                  const BoxConstraints& constraints,
                                  const Theme& theme) {
    const auto style = resolve_tokens(data, state, cfg, theme);
    m_wrapped_lines.clear();
    float label_w = 0.0f;
    float label_h = style.font_size * 1.35f;

    if (!data.label.empty()) {
        const Vec2 label_sz = TextMeasure::measure(data.label, style.font_size);
        const float avail_label_w = constraints.has_bounded_width()
            ? std::max(40.0f, constraints.max_width - style.box_size - style.gap)
            : std::numeric_limits<float>::infinity();
        if (std::isfinite(avail_label_w) && label_sz.x > avail_label_w) {
            m_wrapped_lines = TextMeasure::wrap_lines(data.label, style.font_size, avail_label_w);
            float max_lw = 0.0f;
            for (const auto& ln : m_wrapped_lines) {
                max_lw = std::max(max_lw, TextMeasure::measure_width(ln, style.font_size));
            }
            const float line_h = std::max(style.font_size * 1.35f, label_sz.y);
            label_w = max_lw + style.gap;
            label_h = static_cast<float>(m_wrapped_lines.size()) * line_h;
        } else {
            label_w = label_sz.x + style.gap;
            label_h = label_sz.y > 0.0f ? label_sz.y : style.font_size * 1.35f;
        }
    }
    const float desired_w = style.box_size + label_w;
    const float desired_h = std::max(style.box_size, label_h);
    return constraints.constrain(Vec2{desired_w, desired_h});
}

void FluentCheckboxStyle::paint(PaintContext& context,
                                const Rect& bounds,
                                const CheckboxData& data,
                                const CheckboxInteractiveState& state,
                                const CheckboxStyleConfig& cfg,
                                const Theme& theme,
                                StyleHost& host) {
    const bool has_active = m_fill_tween.is_active() || m_check_tween.is_active() || m_indeterminate_tween.is_active();
    if (has_active) {
        const auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - m_last_tick_time).count();
        m_last_tick_time = now;
        if (dt > 0.0f) {
            dt = std::min(dt, 0.1f);
            if (m_fill_tween.is_active()) m_fill_tween.tick(dt);
            if (m_check_tween.is_active()) m_check_tween.tick(dt);
            if (m_indeterminate_tween.is_active()) m_indeterminate_tween.tick(dt);
        }
        if (m_fill_tween.is_active() || m_check_tween.is_active() || m_indeterminate_tween.is_active()) {
            host.request_paint();
        }
    }

    const auto style = resolve_tokens(data, state, cfg, theme);
    const float box_h = bounds.height();

    const float box_y = (box_h - style.box_size) * 0.5f;
    const Rect box_rect = Rect::from_xywh(0.0f, box_y, style.box_size, style.box_size);

    if (style.box_background.a > 0.001f) {
        context.draw_rect(box_rect, style.box_background, style.corner_radius, 0.0f);
    }
    if (style.box_border.a > 0.001f && style.border_width > 0.0f) {
        context.draw_rect(box_rect, style.box_border, style.corner_radius, style.border_width);
    }

    const float check_factor = m_check_tween.current_value();
    if (check_factor > 0.001f) {
        const float scale = style.box_size / 18.0f;
        const PointF p1{box_rect.min_x + 4.6f * scale, box_rect.min_y + 9.4f * scale};
        const PointF p2{box_rect.min_x + 7.6f * scale, box_rect.min_y + 12.3f * scale};
        const PointF p3{box_rect.min_x + 13.4f * scale, box_rect.min_y + 6.0f * scale};

        const float len1 = std::hypot(p2.x - p1.x, p2.y - p1.y);
        const float len2 = std::hypot(p3.x - p2.x, p3.y - p2.y);
        const float total = len1 + len2;
        const float draw_len = total * check_factor;

        if (check_factor >= 0.999f) {
            PaintContext::OffsetScope scope(context, Vec2{box_rect.min_x, box_rect.min_y});
            Path path;
            path.move_to(4.6f * scale, 9.4f * scale);
            path.line_to(7.6f * scale, 12.3f * scale);
            path.line_to(13.4f * scale, 6.0f * scale);
            context.draw_path_stroke(path, style.check_mark, style.stroke_width);
        } else if (draw_len <= len1) {
            const float seg_t = len1 > 0.0f ? draw_len / len1 : 1.0f;
            const PointF cur_pt{p1.x + (p2.x - p1.x) * seg_t, p1.y + (p2.y - p1.y) * seg_t};
            context.draw_line(p1, cur_pt, style.check_mark, style.stroke_width);
        } else {
            context.draw_line(p1, p2, style.check_mark, style.stroke_width);
            const float remain = draw_len - len1;
            const float seg_t = len2 > 0.0f ? remain / len2 : 1.0f;
            const PointF cur_pt{p2.x + (p3.x - p2.x) * seg_t, p2.y + (p3.y - p2.y) * seg_t};
            context.draw_line(p2, cur_pt, style.check_mark, style.stroke_width);
        }
    }

    const float ind_factor = m_indeterminate_tween.current_value();
    if (ind_factor > 0.001f) {
        const float scale = style.box_size / 18.0f;
        const float half_w = 4.5f * scale * ind_factor;
        const float cx = box_rect.min_x + box_rect.width() * 0.5f;
        const float cy = box_rect.min_y + box_rect.height() * 0.5f;
        const float bar_h = std::max(2.0f, 3.0f * scale);
        context.draw_rect(Rect::from_xywh(cx - half_w, cy - bar_h * 0.5f, half_w * 2.0f, bar_h),
                          style.check_mark, 1.0f, 0.0f);
    }

    if (!data.label.empty()) {
        const float text_x = style.box_size + style.gap;
        context.push_clip(bounds, 0.0f);
        if (m_wrapped_lines.size() > 1) {
            const float line_h = std::max(style.font_size * 1.35f, TextMeasure::measure("Hg", style.font_size).y);
            const float total_h = static_cast<float>(m_wrapped_lines.size()) * line_h;
            float y = std::max(0.0f, (box_h - total_h) * 0.5f);
            for (const auto& ln : m_wrapped_lines) {
                context.draw_text(ln, PointF{text_x, y}, style.font_size, style.text);
                y += line_h;
            }
        } else {
            const float text_y = std::max(0.0f, (box_h - style.font_size * 1.35f) * 0.5f);
            context.draw_text(data.label, PointF{text_x, text_y}, style.font_size, style.text);
        }
        context.pop_clip();
    }
}

} // namespace ktui
