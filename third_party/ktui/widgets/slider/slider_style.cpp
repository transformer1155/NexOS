#include <ktui/widgets/slider/slider_style.hpp>
#include <ktui/animation/motion_settings.hpp>

#include <algorithm>
#include <cmath>

namespace ktui {

namespace {
float normalize_slider_val(const SliderData& data, float v) noexcept {
    const float span = data.max_value - data.min_value;
    if (span <= 0.0001f) return 0.0f;
    return std::clamp((v - data.min_value) / span, 0.0f, 1.0f);
}
} // namespace

ResolvedSliderStyle SliderStyleResolver::resolve(const SliderStyleConfig& cfg,
                                                 const SliderInteractiveState& state,
                                                 const Theme& theme,
                                                 float hover_progress,
                                                 float press_progress) {
    ResolvedSliderStyle style;
    style.track_height = cfg.track_height > 0.0f ? cfg.track_height : 4.0f;
    style.thumb_radius = cfg.thumb_radius > 0.0f ? cfg.thumb_radius : 10.0f;
    style.thumb_scale = 1.0f;
    style.border_width = 1.0f;

    const float rest_core = style.thumb_radius * 0.55f;
    const float hover_core = style.thumb_radius * 0.70f;
    const float press_core = style.thumb_radius * 0.45f;
    const float hovered_core = rest_core + (hover_core - rest_core) * std::clamp(hover_progress, 0.0f, 1.0f);
    style.core_radius = hovered_core + (press_core - hovered_core) * std::clamp(press_progress, 0.0f, 1.0f);

    if (theme.is_dark) {
        const Color accent_rest    = Color{96.0f / 255.0f, 205.0f / 255.0f, 255.0f / 255.0f, 1.0f};
        const Color accent_hover   = Color{108.0f / 255.0f, 210.0f / 255.0f, 255.0f / 255.0f, 1.0f};
        const Color accent_pressed = Color{76.0f / 255.0f, 180.0f / 255.0f, 229.0f / 255.0f, 1.0f};

        style.track_inactive = (state.is_pressed || state.is_dragging)
            ? Color{1.0f, 1.0f, 1.0f, 0.45f}
            : (state.is_hovered ? Color{1.0f, 1.0f, 1.0f, 0.62f} : Color{1.0f, 1.0f, 1.0f, 0.544f});
        style.track_active = (state.is_pressed || state.is_dragging)
            ? accent_pressed
            : (state.is_hovered ? accent_hover : accent_rest);

        style.thumb_fill   = Color{69.0f / 255.0f, 69.0f / 255.0f, 69.0f / 255.0f, 1.0f};
        style.thumb_border = Color{1.0f, 1.0f, 1.0f, 0.10f};
        style.thumb_core   = style.track_active;
        style.shadow_color = Color{0.0f, 0.0f, 0.0f, 0.28f};
        style.tick_color   = Color{1.0f, 1.0f, 1.0f, 0.38f};
        style.focus_ring   = Color{1.0f, 1.0f, 1.0f, 0.85f};
    } else {
        const Color accent_rest    = Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 1.0f};
        const Color accent_hover   = Color{25.0f / 255.0f, 110.0f / 255.0f, 192.0f / 255.0f, 1.0f};
        const Color accent_pressed = Color{49.0f / 255.0f, 126.0f / 255.0f, 200.0f / 255.0f, 1.0f};

        style.track_inactive = (state.is_pressed || state.is_dragging)
            ? Color{0.0f, 0.0f, 0.0f, 0.36f}
            : (state.is_hovered ? Color{0.0f, 0.0f, 0.0f, 0.52f} : Color{0.0f, 0.0f, 0.0f, 0.446f});
        style.track_active = (state.is_pressed || state.is_dragging)
            ? accent_pressed
            : (state.is_hovered ? accent_hover : accent_rest);

        style.thumb_fill   = Color::white();
        style.thumb_border = Color{0.0f, 0.0f, 0.0f, 0.14f};
        style.thumb_core   = style.track_active;
        style.shadow_color = Color{0.0f, 0.0f, 0.0f, 0.12f};
        style.tick_color   = Color{0.0f, 0.0f, 0.0f, 0.32f};
        style.focus_ring   = Color{0.0f, 0.0f, 0.0f, 0.80f};
    }

    if (state.is_disabled) {
        style.core_radius = rest_core;
        if (theme.is_dark) {
            style.track_inactive = Color{1.0f, 1.0f, 1.0f, 0.158f};
            style.track_active   = Color{1.0f, 1.0f, 1.0f, 0.158f};
            style.thumb_fill     = Color{62.0f / 255.0f, 62.0f / 255.0f, 62.0f / 255.0f, 1.0f};
            style.thumb_border   = Color{1.0f, 1.0f, 1.0f, 0.06f};
            style.thumb_core     = Color{1.0f, 1.0f, 1.0f, 0.25f};
            style.tick_color     = Color{1.0f, 1.0f, 1.0f, 0.15f};
        } else {
            style.track_inactive = Color{0.0f, 0.0f, 0.0f, 0.217f};
            style.track_active   = Color{0.0f, 0.0f, 0.0f, 0.217f};
            style.thumb_fill     = Color::white();
            style.thumb_border   = Color{0.0f, 0.0f, 0.0f, 0.08f};
            style.thumb_core     = Color{0.0f, 0.0f, 0.0f, 0.217f};
            style.tick_color     = Color{0.0f, 0.0f, 0.0f, 0.15f};
        }
        style.shadow_color.a = 0.0f;
    }

    return style;
}

void FluentSliderStyle::on_event(const SliderStyleEvent& ev,
                                 const SliderData&,
                                 const SliderInteractiveState&,
                                 const SliderStyleConfig&,
                                 const Theme&,
                                 StyleHost& host) {
    if (ev.kind == SliderStyleEvent::Kind::InteractionChanged) {
        m_last_anim_time = std::chrono::steady_clock::now();
    }
    host.request_paint();
}

void FluentSliderStyle::update_animations(const SliderInteractiveState& state, StyleHost& host) {
    const auto now = std::chrono::steady_clock::now();
    const float target_hover = (state.is_hovered || state.is_dragging) ? 1.0f : 0.0f;
    const float target_press = (state.is_pressed || state.is_dragging) ? 1.0f : 0.0f;

    if (!MotionSettings::animations_enabled()) {
        m_hover_progress = target_hover;
        m_press_progress = target_press;
        m_last_anim_time = now;
        return;
    }

    if (m_last_anim_time.time_since_epoch().count() == 0) {
        m_last_anim_time = now;
        if (std::abs(m_hover_progress - target_hover) > 0.005f ||
            std::abs(m_press_progress - target_press) > 0.005f) {
            host.request_paint();
        }
        return;
    }
    const float dt = std::clamp(std::chrono::duration<float>(now - m_last_anim_time).count(), 0.0f, 0.05f);
    m_last_anim_time = now;

    bool animating = false;
    if (std::abs(m_hover_progress - target_hover) > 0.005f) {
        m_hover_progress += (target_hover - m_hover_progress) * std::min(1.0f, dt * 18.0f);
        animating = true;
    } else {
        m_hover_progress = target_hover;
    }

    if (std::abs(m_press_progress - target_press) > 0.005f) {
        m_press_progress += (target_press - m_press_progress) * std::min(1.0f, dt * 22.0f);
        animating = true;
    } else {
        m_press_progress = target_press;
    }

    if (animating) {
        host.request_paint();
    }
}

Vec2 FluentSliderStyle::measure(const SliderData& data,
                                const SliderInteractiveState&,
                                const SliderStyleConfig& cfg,
                                const BoxConstraints& constraints,
                                const Theme&) {
    const bool has_ticks = (cfg.tick_frequency > 0.0f || cfg.show_ticks);
    if (data.orientation == SliderOrientation::Vertical) {
        const float pref_w = has_ticks ? 40.0f : 32.0f;
        const float pref_h = (cfg.height > 40.0f) ? cfg.height : 180.0f;
        return Vec2{constraints.constrain_width(pref_w), constraints.constrain_height(pref_h)};
    }
    const float pref_w = cfg.width > 0.0f ? cfg.width : 180.0f;
    const float pref_h = has_ticks ? std::max(38.0f, cfg.height) : (cfg.height > 0.0f ? cfg.height : 32.0f);
    return Vec2{constraints.constrain_width(pref_w), constraints.constrain_height(pref_h)};
}

void FluentSliderStyle::paint(PaintContext& ctx,
                              const Rect& bounds,
                              const SliderData& data,
                              const SliderInteractiveState& state,
                              const SliderStyleConfig& cfg,
                              const Theme& theme,
                              StyleHost& host) {
    update_animations(state, host);

    const float box_w = bounds.width();
    const float box_h = bounds.height();
    const bool vertical = (data.orientation == SliderOrientation::Vertical);
    const ResolvedSliderStyle style = SliderStyleResolver::resolve(cfg, state, theme, m_hover_progress, m_press_progress);

    const float thumb_r = style.thumb_radius;
    const float span = data.max_value - data.min_value;
    const bool smooth_drag = state.is_dragging && (data.step <= 0.0f || (span > 0.0f && data.step <= span * 0.02f));

    auto draw_thumb = [&](float cx, float cy, float hover_p, float press_p) {
        const ResolvedSliderStyle ts = SliderStyleResolver::resolve(cfg, state, theme, hover_p, press_p);
        const float cur_r = thumb_r * ts.thumb_scale;
        const Rect thumb_rect = Rect::from_xywh(cx - cur_r, cy - cur_r, cur_r * 2.0f, cur_r * 2.0f);

        if (!state.is_disabled && ts.shadow_color.a > 0.001f) {
            Color shadow_outer = ts.shadow_color;
            shadow_outer.a *= 0.45f;
            const float sr1 = cur_r + 1.5f;
            ctx.draw_rect(Rect::from_xywh(cx - sr1, cy - sr1 + 1.5f, sr1 * 2.0f, sr1 * 2.0f),
                          shadow_outer, sr1, 0.0f);

            Color shadow_inner = ts.shadow_color;
            shadow_inner.a *= 0.80f;
            const float sr2 = cur_r + 0.5f;
            ctx.draw_rect(Rect::from_xywh(cx - sr2, cy - sr2 + 0.8f, sr2 * 2.0f, sr2 * 2.0f),
                          shadow_inner, sr2, 0.0f);
        }

        ctx.draw_rect(thumb_rect, ts.thumb_fill, cur_r, 0.0f);
        if (ts.border_width > 0.0f && ts.thumb_border.a > 0.001f) {
            ctx.draw_rect(thumb_rect, ts.thumb_border, cur_r, ts.border_width);
        }
        if (ts.core_radius > 0.1f) {
            const Rect core_rect = Rect::from_xywh(cx - ts.core_radius, cy - ts.core_radius,
                                                   ts.core_radius * 2.0f, ts.core_radius * 2.0f);
            ctx.draw_rect(core_rect, ts.thumb_core, ts.core_radius, 0.0f);
        }
    };

    float tick_step = 0.0f;
    if (cfg.tick_frequency > 0.0f) {
        tick_step = cfg.tick_frequency;
    } else if (cfg.show_ticks && data.step > 0.0f) {
        tick_step = data.step;
    } else if (data.step > 0.0f) {
        const int sc = static_cast<int>(std::round(span / data.step));
        if (sc >= 2 && sc <= 24) tick_step = data.step;
    }

    if (!vertical) {
        const float track_x = thumb_r;
        const float track_w = std::max(0.0f, box_w - thumb_r * 2.0f);
        const float thumb_cy = (tick_step > 0.0f) ? std::max(thumb_r + 1.0f, box_h * 0.5f - 3.0f) : (box_h * 0.5f);
        const float track_y = thumb_cy - style.track_height * 0.5f;

        const Rect track_rect = Rect::from_xywh(track_x, track_y, track_w, style.track_height);
        ctx.draw_rect(track_rect, style.track_inactive, style.track_height * 0.5f, 0.0f);
        if (cfg.inset_shadow) {
            const Color sh = theme.is_dark ? Color{0.0f, 0.0f, 0.0f, 0.45f} : Color{0.0f, 0.04f, 0.12f, 0.22f};
            ctx.draw_inset_shadow(track_rect, sh, style.track_height * 0.5f, 2.5f, 0.3f, Vec2{0.0f, 1.0f});
        }

        if (data.range_mode) {
            float ns = (smooth_drag && state.active_thumb == 0) ? state.drag_norm : normalize_slider_val(data, data.range_start);
            float ne = (smooth_drag && state.active_thumb == 1) ? state.drag_norm : normalize_slider_val(data, data.range_end);
            if (ns > ne) std::swap(ns, ne);
            const float ax = track_x + track_w * ns;
            const float aw = std::max(0.0f, track_w * (ne - ns));
            if (aw > 0.5f) {
                ctx.draw_rect(Rect::from_xywh(ax, track_y, aw, style.track_height),
                              style.track_active, style.track_height * 0.5f, 0.0f);
            }

            if (tick_step > 0.0f && span > 0.0f) {
                const int tc = static_cast<int>(std::round(span / tick_step));
                if (tc >= 2 && tc <= 40) {
                    const float ty = track_y + style.track_height + 6.0f;
                    for (int i = 0; i <= tc; ++i) {
                        const float tx = track_x + track_w * (static_cast<float>(i) / static_cast<float>(tc));
                        ctx.draw_rect(Rect::from_xywh(tx - 0.5f, ty, 1.0f, 5.0f), style.tick_color, 0.5f, 0.0f);
                    }
                }
            }

            const float hp0 = (state.hovered_thumb == 0 || (state.is_dragging && state.active_thumb == 0)) ? m_hover_progress : 0.0f;
            const float pp0 = (state.is_dragging && state.active_thumb == 0) ? m_press_progress : 0.0f;
            const float hp1 = (state.hovered_thumb == 1 || (state.is_dragging && state.active_thumb == 1)) ? m_hover_progress : 0.0f;
            const float pp1 = (state.is_dragging && state.active_thumb == 1) ? m_press_progress : 0.0f;
            draw_thumb(track_x + track_w * ns, thumb_cy, hp0, pp0);
            draw_thumb(track_x + track_w * ne, thumb_cy, hp1, pp1);
        } else {
            const float norm = smooth_drag ? state.drag_norm : normalize_slider_val(data, data.value);
            if (norm > 0.001f) {
                ctx.draw_rect(Rect::from_xywh(track_x, track_y, track_w * norm, style.track_height),
                              style.track_active, style.track_height * 0.5f, 0.0f);
            }

            if (tick_step > 0.0f && span > 0.0f) {
                const int tc = static_cast<int>(std::round(span / tick_step));
                if (tc >= 2 && tc <= 40) {
                    const float ty = track_y + style.track_height + 6.0f;
                    for (int i = 0; i <= tc; ++i) {
                        const float tx = track_x + track_w * (static_cast<float>(i) / static_cast<float>(tc));
                        ctx.draw_rect(Rect::from_xywh(tx - 0.5f, ty, 1.0f, 5.0f), style.tick_color, 0.5f, 0.0f);
                    }
                }
            }

            draw_thumb(track_x + track_w * norm, thumb_cy, m_hover_progress, m_press_progress);
        }
    } else {
        const float track_y = thumb_r;
        const float track_h = std::max(0.0f, box_h - thumb_r * 2.0f);
        const float thumb_cx = (tick_step > 0.0f) ? std::max(thumb_r + 1.0f, box_w * 0.5f - 3.0f) : (box_w * 0.5f);
        const float track_x = thumb_cx - style.track_height * 0.5f;

        const Rect vtrack_rect = Rect::from_xywh(track_x, track_y, style.track_height, track_h);
        ctx.draw_rect(vtrack_rect, style.track_inactive, style.track_height * 0.5f, 0.0f);
        if (cfg.inset_shadow) {
            const Color sh = theme.is_dark ? Color{0.0f, 0.0f, 0.0f, 0.45f} : Color{0.0f, 0.04f, 0.12f, 0.22f};
            ctx.draw_inset_shadow(vtrack_rect, sh, style.track_height * 0.5f, 2.5f, 0.3f, Vec2{1.0f, 0.0f});
        }

        if (data.range_mode) {
            float ns = (smooth_drag && state.active_thumb == 0) ? state.drag_norm : normalize_slider_val(data, data.range_start);
            float ne = (smooth_drag && state.active_thumb == 1) ? state.drag_norm : normalize_slider_val(data, data.range_end);
            if (ns > ne) std::swap(ns, ne);
            const float y_top = track_y + track_h * (1.0f - ne);
            const float y_bot = track_y + track_h * (1.0f - ns);
            if (y_bot - y_top > 0.5f) {
                ctx.draw_rect(Rect::from_xywh(track_x, y_top, style.track_height, y_bot - y_top),
                              style.track_active, style.track_height * 0.5f, 0.0f);
            }

            if (tick_step > 0.0f && span > 0.0f) {
                const int tc = static_cast<int>(std::round(span / tick_step));
                if (tc >= 2 && tc <= 40) {
                    const float tx = track_x + style.track_height + 6.0f;
                    for (int i = 0; i <= tc; ++i) {
                        const float ty = track_y + track_h * (static_cast<float>(i) / static_cast<float>(tc));
                        ctx.draw_rect(Rect::from_xywh(tx, ty - 0.5f, 5.0f, 1.0f), style.tick_color, 0.5f, 0.0f);
                    }
                }
            }

            const float hp0 = (state.hovered_thumb == 0 || (state.is_dragging && state.active_thumb == 0)) ? m_hover_progress : 0.0f;
            const float pp0 = (state.is_dragging && state.active_thumb == 0) ? m_press_progress : 0.0f;
            const float hp1 = (state.hovered_thumb == 1 || (state.is_dragging && state.active_thumb == 1)) ? m_hover_progress : 0.0f;
            const float pp1 = (state.is_dragging && state.active_thumb == 1) ? m_press_progress : 0.0f;
            draw_thumb(thumb_cx, y_bot, hp0, pp0);
            draw_thumb(thumb_cx, y_top, hp1, pp1);
        } else {
            const float norm = smooth_drag ? state.drag_norm : normalize_slider_val(data, data.value);
            const float active_h = track_h * norm;
            const float thumb_cy = track_y + track_h * (1.0f - norm);
            if (active_h > 0.5f) {
                ctx.draw_rect(Rect::from_xywh(track_x, thumb_cy, style.track_height, active_h),
                              style.track_active, style.track_height * 0.5f, 0.0f);
            }

            if (tick_step > 0.0f && span > 0.0f) {
                const int tc = static_cast<int>(std::round(span / tick_step));
                if (tc >= 2 && tc <= 40) {
                    const float tx = track_x + style.track_height + 6.0f;
                    for (int i = 0; i <= tc; ++i) {
                        const float ty = track_y + track_h * (static_cast<float>(i) / static_cast<float>(tc));
                        ctx.draw_rect(Rect::from_xywh(tx, ty - 0.5f, 5.0f, 1.0f), style.tick_color, 0.5f, 0.0f);
                    }
                }
            }

            draw_thumb(thumb_cx, thumb_cy, m_hover_progress, m_press_progress);
        }
    }
}

} // namespace ktui
