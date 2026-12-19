#include <ktui/widgets/toggle_switch/toggle_switch_style.hpp>
#include <ktui/animation/motion.hpp>
#include <ktui/presentation/text_measure.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ktui {

ResolvedToggleSwitchStyle ToggleSwitchStyleResolver::resolve(const ToggleSwitchStyleConfig& cfg,
                                                             const ToggleSwitchInteractiveState& state,
                                                             const Theme& theme) {
    ResolvedToggleSwitchStyle style;

    style.track_width = cfg.track_width > 0.0f ? cfg.track_width : 40.0f;
    style.track_height = cfg.track_height > 0.0f ? cfg.track_height : 20.0f;
    style.thumb_diameter = std::max(8.0f, style.track_height - 6.0f);
    style.thumb_offset = (style.track_height - style.thumb_diameter) * 0.5f;
    style.font_size = cfg.font_size > 0.0f ? cfg.font_size : 13.0f;
    style.gap = cfg.gap;

    if (theme.is_dark) {
        style.track_off = state.is_hovered
            ? Color{1.0f, 1.0f, 1.0f, 0.28f}
            : Color{1.0f, 1.0f, 1.0f, 0.20f};
        style.track_on = state.is_hovered
            ? Color{0.08f, 0.58f, 0.98f, 1.0f}
            : Color{0.0f, 0.525f, 0.941f, 1.0f};
        style.thumb = Color::white();
        style.cross_color = Color{0.26f, 0.28f, 0.32f, 0.92f};
        style.check_color = style.track_on;
        style.label_color = Color{0.95f, 0.95f, 0.98f, 1.0f};
    } else {
        style.track_off = state.is_hovered
            ? Color{0.0f, 0.0f, 0.0f, 0.28f}
            : Color{0.0f, 0.0f, 0.0f, 0.20f};
        style.track_on = state.is_hovered
            ? Color{0.06f, 0.53f, 0.90f, 1.0f}
            : Color{0.0f, 0.47f, 0.84f, 1.0f};
        style.thumb = Color::white();
        style.cross_color = Color{0.40f, 0.42f, 0.46f, 0.92f};
        style.check_color = style.track_on;
        style.label_color = Color{0.12f, 0.12f, 0.15f, 1.0f};
    }

    if (state.is_disabled) {
        style.track_off.a *= 0.45f;
        style.track_on.a *= 0.45f;
        style.thumb.a = 0.72f;
        style.cross_color.a *= 0.45f;
        style.check_color.a *= 0.45f;
        style.label_color.a *= 0.50f;
    }

    return style;
}

void FluentToggleSwitchStyle::on_event(const ToggleSwitchStyleEvent& ev,
                                       const ToggleSwitchData& data,
                                       const ToggleSwitchInteractiveState&,
                                       const ToggleSwitchStyleConfig&,
                                       const Theme&,
                                       StyleHost& host) {
    switch (ev.kind) {
        case ToggleSwitchStyleEvent::Kind::CheckedChanged: {
            const float target = ev.checked ? 1.0f : 0.0f;
            if (!ev.animate || !m_anim_initialized || !MotionSettings::animations_enabled()) {
                m_anim_initialized = true;
                m_from = target;
                m_to = target;
                m_bounce_val = target;
                m_effect_val = target;
                m_elapsed = kDurationSec;
            } else {
                m_from = std::clamp(m_bounce_val, 0.0f, 1.0f);
                m_to = target;
                m_elapsed = 0.0f;
                m_last_tick_time = std::chrono::steady_clock::now();
            }
            host.request_paint();
            break;
        }
        case ToggleSwitchStyleEvent::Kind::DragUpdate:
            m_anim_initialized = true;
            m_bounce_val = std::clamp(ev.drag_progress, 0.0f, 1.0f);
            m_effect_val = m_bounce_val;
            host.request_paint();
            break;
        case ToggleSwitchStyleEvent::Kind::DragCancel: {
            const float rest = data.checked ? 1.0f : 0.0f;
            m_anim_initialized = true;
            m_from = rest;
            m_to = rest;
            m_bounce_val = rest;
            m_effect_val = rest;
            m_elapsed = kDurationSec;
            host.request_paint();
            break;
        }
        default:
            host.request_paint();
            break;
    }
}

Vec2 FluentToggleSwitchStyle::measure(const ToggleSwitchData& data,
                                      const ToggleSwitchInteractiveState& state,
                                      const ToggleSwitchStyleConfig& cfg,
                                      const BoxConstraints& constraints,
                                      const Theme& theme) {
    const auto style = ToggleSwitchStyleResolver::resolve(cfg, state, theme);
    float row_w = style.track_width;
    float row_h = style.track_height;
    m_wrapped_lines.clear();

    const bool has_state_content = data.label.empty() && (!data.on_content.empty() || !data.off_content.empty());
    if (!data.label.empty()) {
        const Vec2 txt_sz = TextMeasure::measure(data.label, style.font_size);
        const float avail_label_w = constraints.has_bounded_width()
            ? std::max(40.0f, constraints.max_width - style.track_width - style.gap)
            : std::numeric_limits<float>::infinity();
        if (std::isfinite(avail_label_w) && txt_sz.x > avail_label_w) {
            m_wrapped_lines = TextMeasure::wrap_lines(data.label, style.font_size, avail_label_w);
            float max_lw = 0.0f;
            for (const auto& ln : m_wrapped_lines) {
                max_lw = std::max(max_lw, TextMeasure::measure_width(ln, style.font_size));
            }
            const float line_h = std::max(style.font_size * 1.35f, txt_sz.y);
            row_w += style.gap + max_lw;
            row_h = std::max(row_h, static_cast<float>(m_wrapped_lines.size()) * line_h);
        } else {
            row_w += style.gap + txt_sz.x;
            row_h = std::max(row_h, txt_sz.y);
        }
    } else if (has_state_content) {
        const Vec2 on_sz = data.on_content.empty() ? Vec2{0.0f, 0.0f} : TextMeasure::measure(data.on_content, style.font_size);
        const Vec2 off_sz = data.off_content.empty() ? Vec2{0.0f, 0.0f} : TextMeasure::measure(data.off_content, style.font_size);
        row_w += style.gap + std::max(on_sz.x, off_sz.x);
        row_h = std::max(row_h, std::max(on_sz.y, off_sz.y));
    }

    float desired_w = row_w;
    float desired_h = row_h;
    if (!data.header.empty()) {
        const Vec2 hdr_sz = TextMeasure::measure(data.header, style.font_size);
        desired_w = std::max(desired_w, hdr_sz.x);
        desired_h = hdr_sz.y + 6.0f + row_h;
    }

    return constraints.constrain(Vec2{desired_w, desired_h});
}

void FluentToggleSwitchStyle::paint(PaintContext& ctx,
                                    const Rect& bounds,
                                    const ToggleSwitchData& data,
                                    const ToggleSwitchInteractiveState& state,
                                    const ToggleSwitchStyleConfig& cfg,
                                    const Theme& theme,
                                    StyleHost& host) {
    const auto style = ToggleSwitchStyleResolver::resolve(cfg, state, theme);

    if (!m_anim_initialized) {
        const float target = data.checked ? 1.0f : 0.0f;
        m_anim_initialized = true;
        m_from = target;
        m_to = target;
        m_bounce_val = target;
        m_effect_val = target;
        m_elapsed = kDurationSec;
    }

    const auto now = std::chrono::steady_clock::now();
    float dt = 0.0f;
    if (m_last_tick_time.time_since_epoch().count() != 0) {
        dt = std::clamp(std::chrono::duration<float>(now - m_last_tick_time).count(), 0.0f, 0.1f);
    }
    m_last_tick_time = now;

    if (!state.is_dragging) {
        if (!MotionSettings::animations_enabled()) {
            m_elapsed = kDurationSec;
            m_bounce_val = m_to;
            m_effect_val = m_to;
        } else if (m_elapsed < kDurationSec) {
            m_elapsed = std::min(kDurationSec, m_elapsed + dt);
            const float norm = m_elapsed / kDurationSec;
            const float b_t = kBounceCurve.evaluate(norm);
            const float e_t = kEffectCurve.evaluate(norm);
            m_bounce_val = m_from + (m_to - m_from) * b_t;
            m_effect_val = m_from + (m_to - m_from) * e_t;
            if (m_elapsed < kDurationSec) {
                host.request_paint();
            }
        } else {
            m_bounce_val = m_to;
            m_effect_val = m_to;
        }
    }

    float row_top = bounds.min_y;
    float row_h = bounds.height();
    if (!data.header.empty()) {
        const Vec2 hdr_sz = TextMeasure::measure(data.header, style.font_size);
        ctx.draw_text(data.header, PointF{bounds.min_x, bounds.min_y}, style.font_size, style.label_color);
        const float hdr_offset = hdr_sz.y + 6.0f;
        row_top += hdr_offset;
        row_h = std::max(style.track_height, bounds.height() - hdr_offset);
    }

    const float track_x = bounds.min_x;
    const float track_y = row_top + (row_h - style.track_height) * 0.5f;
    const float track_r = style.track_height * 0.5f;

    const Color track_col = Motion::lerp(style.track_off, style.track_on, std::clamp(m_bounce_val, 0.0f, 1.0f));
    const Rect track_rect = Rect::from_xywh(track_x, track_y, style.track_width, style.track_height);
    ctx.draw_rect(track_rect, track_col, track_r, 0.0f);
    if (cfg.inset_shadow) {
        const Color inner_shadow = theme.is_dark ? Color{0.0f, 0.0f, 0.0f, 0.28f} : Color{0.0f, 0.04f, 0.12f, 0.16f};
        ctx.draw_inset_shadow(track_rect, inner_shadow, track_r, 1.8f, -0.2f, Vec2{0.0f, 1.5f});
    }

    const float effect_w = style.thumb_diameter * 0.5f;
    const float effect_h = std::max(2.0f, effect_w * 0.5f - 1.0f);
    const float effect_left_off = style.thumb_offset + effect_w * 0.5f;
    const float effect_left_on = style.track_width - effect_w - effect_w * 0.5f - style.thumb_offset;
    const float effect_x = track_x + effect_left_off + (effect_left_on - effect_left_off) * m_effect_val;
    const float effect_y = track_y + (style.track_height - effect_h) * 0.5f;

    const float thumb_left_off = style.thumb_offset;
    const float thumb_left_on = style.track_width - style.thumb_diameter - style.thumb_offset;
    const float thumb_x = track_x + thumb_left_off + (thumb_left_on - thumb_left_off) * m_bounce_val;
    const float thumb_y = track_y + style.thumb_offset;
    const float thumb_r = style.thumb_diameter * 0.5f;
    const Rect thumb_rect = Rect::from_xywh(thumb_x, thumb_y, style.thumb_diameter, style.thumb_diameter);

    ctx.draw_rect(Rect::from_xywh(effect_x, effect_y, effect_w, effect_h), style.thumb, 1.0f, 0.0f);
    ctx.draw_rect(thumb_rect, style.thumb, thumb_r, 0.0f);

    const float cx = thumb_x + thumb_r;
    const float cy = thumb_y + thumb_r;

    const float cross_scale = std::max(0.0f, 1.0f - m_bounce_val);
    if (cross_scale > 0.04f) {
        const float half = (style.thumb_diameter * 0.17f) * cross_scale;
        const float stroke = std::max(1.0f, 1.35f * std::min(1.1f, cross_scale));
        if (cross_scale >= 0.999f) {
            PaintContext::OffsetScope scope(ctx, Vec2{cx, cy});
            Path path;
            path.move_to(-half, -half);
            path.line_to(half, half);
            path.move_to(half, -half);
            path.line_to(-half, half);
            ctx.draw_path_stroke(path, style.cross_color, stroke);
        } else {
            ctx.draw_line(PointF{cx - half, cy - half}, PointF{cx + half, cy + half}, style.cross_color, stroke);
            ctx.draw_line(PointF{cx + half, cy - half}, PointF{cx - half, cy + half}, style.cross_color, stroke);
        }
    }

    const float check_scale = std::max(0.0f, m_bounce_val);
    if (check_scale > 0.04f) {
        const float s = (style.thumb_diameter * 0.26f) * check_scale;
        const float stroke = std::max(1.1f, 1.45f * std::min(1.15f, check_scale));
        if (std::abs(check_scale - 1.0f) < 0.001f) {
            PaintContext::OffsetScope scope(ctx, Vec2{cx, cy});
            Path path;
            path.move_to(-s * 0.95f, s * 0.05f);
            path.line_to(-s * 0.20f, s * 0.80f);
            path.line_to(s * 1.05f, -s * 0.72f);
            ctx.draw_path_stroke(path, style.check_color, stroke);
        } else {
            const PointF p0{cx - s * 0.95f, cy + s * 0.05f};
            const PointF p1{cx - s * 0.20f, cy + s * 0.80f};
            const PointF p2{cx + s * 1.05f, cy - s * 0.72f};
            ctx.draw_line(p0, p1, style.check_color, stroke);
            ctx.draw_line(p1, p2, style.check_color, stroke);
        }
    }

    const std::string& active_label = !data.label.empty()
        ? data.label
        : (data.checked ? data.on_content : data.off_content);
    if (!active_label.empty()) {
        const float label_x = track_x + style.track_width + style.gap;
        if (!data.label.empty() && m_wrapped_lines.size() > 1) {
            const float line_h = std::max(style.font_size * 1.35f, TextMeasure::measure("Hg", style.font_size).y);
            const float total_h = static_cast<float>(m_wrapped_lines.size()) * line_h;
            float y = row_top + std::max(0.0f, (row_h - total_h) * 0.5f);
            for (const auto& ln : m_wrapped_lines) {
                ctx.draw_text(ln, PointF{label_x, y}, style.font_size, style.label_color);
                y += line_h;
            }
        } else {
            const Vec2 txt_sz = TextMeasure::measure(active_label, style.font_size);
            const float label_y = row_top + (row_h - txt_sz.y) * 0.5f;
            ctx.draw_text(active_label, PointF{label_x, label_y}, style.font_size, style.label_color);
        }
    }
}

} // namespace ktui
