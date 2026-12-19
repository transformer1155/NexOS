#include <ktui/widgets/slider/slider_logic.hpp>
#include <ktui/app/window.hpp>

namespace ktui {

InputMessageResult RenderSlider::handle_input_message(const InputMessage& msg) {
    switch (msg.kind) {
        case InputMessageKind::Pointer:    return route_pointer_input(msg);
        case InputMessageKind::Keyboard:   return route_keyboard_input(msg);
        case InputMessageKind::TextInput:  return route_text_input(msg);
        case InputMessageKind::Focus:      return route_focus_input(msg);
        case InputMessageKind::Semantics:  return route_semantics_input(msg);
        case InputMessageKind::SystemBack: return route_system_back_input(msg);
        case InputMessageKind::DragDrop:   return route_drag_drop_input(msg);
    }
    return InputMessageResult::Ignored;
}

void RenderSlider::set_value(float val, bool notify) {
    const float clamped = quantize_val(val);
    const float eps = std::max(1e-7f, std::abs(m_data.max_value - m_data.min_value) * 1e-6f);
    if (std::abs(m_data.value - clamped) > eps) {
        m_data.value = clamped;
        if (notify && m_on_change) {
            m_on_change(m_data.value);
        }
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::ValueChanged});
        mark_needs_paint();
    }
}

void RenderSlider::set_range_values(float start_val, float end_val, bool notify) {
    float s = quantize_val(start_val);
    float e = quantize_val(end_val);
    if (s > e) std::swap(s, e);
    const float eps = std::max(1e-7f, std::abs(m_data.max_value - m_data.min_value) * 1e-6f);
    if (std::abs(m_data.range_start - s) > eps || std::abs(m_data.range_end - e) > eps) {
        m_data.range_start = s;
        m_data.range_end = e;
        if (notify && m_on_range_changed) {
            m_on_range_changed(m_data.range_start, m_data.range_end);
        }
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::ValueChanged});
        mark_needs_paint();
    }
}

bool RenderSlider::perform_a11y_action(const A11yAction& action) {
    if (m_state.is_disabled) return false;
    const float step = m_data.step > 0.0f ? m_data.step : (m_data.max_value - m_data.min_value) * 0.05f;
    auto apply_val = [&](float target) {
        if (m_data.range_mode) {
            if (m_state.active_thumb == 0) {
                set_range_values(std::min(target, m_data.range_end), m_data.range_end, true);
            } else {
                set_range_values(m_data.range_start, std::max(target, m_data.range_start), true);
            }
        } else {
            set_value(target, true);
        }
    };
    const float cur = m_data.range_mode
        ? ((m_state.active_thumb == 0) ? m_data.range_start : m_data.range_end)
        : m_data.value;
    if (action.kind == A11yActionKind::SetRangeValue) {
        apply_val(static_cast<float>(action.numeric_value));
        return true;
    }
    if (action.kind == A11yActionKind::Increment) {
        apply_val(cur + step);
        return true;
    }
    if (action.kind == A11yActionKind::Decrement) {
        apply_val(cur - step);
        return true;
    }
    return false;
}

void RenderSlider::set_extended_props(SliderOrientation orientation,
                                      float height,
                                      float tick_frequency,
                                      bool show_ticks,
                                      bool range_mode,
                                      float range_start,
                                      float range_end,
                                      Fn<void(float, float)> on_range_changed) {
    const bool layout_dirty = (m_data.orientation != orientation) ||
                              (std::abs(m_style_config.height - height) > 0.001f) ||
                              (m_style_config.show_ticks != show_ticks) ||
                              (std::abs(m_style_config.tick_frequency - tick_frequency) > 0.001f);
    m_data.orientation = orientation;
    if (height > 0.0f) m_style_config.height = height;
    m_style_config.tick_frequency = std::max(0.0f, tick_frequency);
    m_style_config.show_ticks = show_ticks;
    m_data.range_mode = range_mode;
    m_on_range_changed = std::move(on_range_changed);
    set_range_values(range_start, range_end, false);
    if (layout_dirty) mark_needs_layout();
    else mark_needs_paint();
}

void RenderSlider::set_track_size(float track_h, float thumb_r, float width) {
    bool changed = false;
    if (track_h > 0.0f && std::abs(m_style_config.track_height - track_h) > 0.001f) {
        m_style_config.track_height = track_h;
        changed = true;
    }
    if (thumb_r > 0.0f && std::abs(m_style_config.thumb_radius - thumb_r) > 0.001f) {
        m_style_config.thumb_radius = thumb_r;
        changed = true;
    }
    if (width > 0.0f && std::abs(m_style_config.width - width) > 0.001f) {
        m_style_config.width = width;
        changed = true;
    }
    if (changed) {
        mark_needs_layout();
    }
}

void RenderSlider::perform_layout() {
    if (!m_style) {
        m_style = StyleRegistry::create<ISliderStyle, FluentSliderStyle>();
    }
    set_size(m_style->measure(m_data, m_state, m_style_config, m_constraints, ThemeContext::current()));
}

void RenderSlider::paint(PaintContext& ctx) {
    if (!m_style) {
        m_style = StyleRegistry::create<ISliderStyle, FluentSliderStyle>();
    }
    m_style->paint(ctx, bounds(), m_data, m_state, m_style_config, ThemeContext::current(), *this);
}

void RenderSlider::dispatch_style_event(const SliderStyleEvent& ev) {
    if (m_style) {
        m_style->on_event(ev, m_data, m_state, m_style_config, ThemeContext::current(), *this);
    }
}

void RenderSlider::setup_behavior() {
    auto configure_drag = [this](DragGestureRecognizer& drag, bool is_vertical_drag) {
        drag.allow_pointer_predicate = [this, is_vertical_drag](const PointerEvent& ev) {
            if (m_state.is_disabled || ev.button != PointerButton::Primary) return false;
            const bool vertical = (m_data.orientation == SliderOrientation::Vertical);
            return vertical == is_vertical_drag;
        };
        drag.slop_override = 6.0f;
        drag.should_eager_accept_on_down = [this, is_vertical_drag](const PointerEvent& ev) {
            return !m_state.is_disabled && (!ev.is_touch() || is_vertical_drag);
        };
        drag.on_start = [this](const DragStartDetails& d) {
            if (m_state.is_disabled) return;
            m_state.is_pressed = true;
            m_state.is_dragging = true;
            if (m_data.range_mode) {
                m_state.active_thumb = pick_closest_thumb(pos_to_norm(d.local_position));
                m_state.hovered_thumb = m_state.active_thumb;
            }
            dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
            update_value_from_pos(d.local_position);
            mark_needs_paint();
        };
        drag.on_update = [this](const DragUpdateDetails& d) {
            if (m_state.is_disabled || !m_state.is_dragging) return;
            update_value_from_pos(d.local_position);
            mark_needs_paint();
        };
        drag.on_end = [this](const DragEndDetails& d) {
            if (!m_state.is_dragging && !m_state.is_pressed) return;
            m_state.is_pressed = false;
            m_state.is_dragging = false;
            if (d.device_kind == PointerDeviceKind::Touch) {
                m_state.is_hovered = false;
                m_state.hovered_thumb = -1;
            }
            dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
            if (!m_data.range_mode && m_on_change_end) {
                m_on_change_end(m_data.value);
            }
            mark_needs_paint();
        };
        drag.on_cancel = [this]() {
            m_state.is_pressed = false;
            m_state.is_dragging = false;
            dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
            mark_needs_paint();
        };
        add_recognizer(&drag);
    };
    configure_drag(m_h_drag, false);
    configure_drag(m_v_drag, true);

    m_tap.allow_pointer_predicate = [this](const PointerEvent& ev) {
        return !m_state.is_disabled && ev.is_touch() && ev.button == PointerButton::Primary;
    };
    m_tap.on_tap_down = [this](const PointerEvent&) {
        m_state.is_pressed = true;
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
        mark_needs_paint();
    };
    m_tap.on_tap = [this](const PointerEvent& ev) {
        m_state.is_pressed = false;
        m_state.is_hovered = false;
        m_state.hovered_thumb = -1;
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
        if (!m_state.is_disabled) {
            if (ev.is_touch()) Window::trigger_haptic_global(HapticFeedbackKind::SelectionClick);
            if (m_data.range_mode) {
                m_state.active_thumb = pick_closest_thumb(pos_to_norm(ev.local_position));
            }
            update_value_from_pos(ev.local_position);
            if (!m_data.range_mode && m_on_change_end) {
                m_on_change_end(m_data.value);
            }
        }
        mark_needs_paint();
    };
    m_tap.on_tap_cancel = [this]() {
        m_state.is_pressed = false;
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
        mark_needs_paint();
    };
    add_recognizer(&m_tap);

    on_pointer_enter = [this](PointerEvent& e) {
        if (m_state.is_disabled) return;
        m_state.is_hovered = true;
        if (m_data.range_mode) m_state.hovered_thumb = pick_closest_thumb(pos_to_norm(e.local_position));
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
        mark_needs_paint();
    };

    on_pointer_hover = [this](PointerEvent& e) {
        if (m_state.is_disabled) return;
        if (m_data.range_mode) {
            const int ht = pick_closest_thumb(pos_to_norm(e.local_position));
            if (ht != m_state.hovered_thumb) {
                m_state.hovered_thumb = ht;
                mark_needs_paint();
            }
        }
    };

    on_pointer_exit = [this](PointerEvent&) {
        m_state.is_hovered = false;
        m_state.hovered_thumb = -1;
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
        mark_needs_paint();
    };

    on_pointer_cancel = [this](PointerEvent&) {
        m_state.is_pressed = false;
        m_state.is_dragging = false;
        m_state.is_hovered = false;
        m_state.hovered_thumb = -1;
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::InteractionChanged});
        mark_needs_paint();
    };

    on_focus = [this](FocusEvent& e) {
        m_state.is_focused = e.gained_focus;
        dispatch_style_event(SliderStyleEvent{SliderStyleEvent::Kind::FocusChanged});
        mark_needs_paint();
    };

    on_key_event = [this](const KeyEvent& e) -> KeyEventResult {
        if (!e.is_down_or_repeat() || m_state.is_disabled) return KeyEventResult::Ignored;
        const float step_amt = m_data.step > 0.0f ? m_data.step : (m_data.max_value - m_data.min_value) * 0.02f;
        auto adjust_target = [&](float target) {
            if (m_data.range_mode) {
                if (m_state.active_thumb == 0) {
                    set_range_values(std::min(target, m_data.range_end), m_data.range_end, true);
                } else {
                    set_range_values(m_data.range_start, std::max(target, m_data.range_start), true);
                }
            } else {
                set_value(target, true);
                if (m_on_change_end) m_on_change_end(m_data.value);
            }
        };
        const float cur = m_data.range_mode
            ? ((m_state.active_thumb == 0) ? m_data.range_start : m_data.range_end)
            : m_data.value;
        if (e.logical_key == LogicalKey::arrow_left || e.logical_key == LogicalKey::arrow_down) {
            adjust_target(cur - step_amt);
            return KeyEventResult::Handled;
        }
        if (e.logical_key == LogicalKey::arrow_right || e.logical_key == LogicalKey::arrow_up) {
            adjust_target(cur + step_amt);
            return KeyEventResult::Handled;
        }
        if (e.logical_key == LogicalKey::home) {
            adjust_target(m_data.min_value);
            return KeyEventResult::Handled;
        }
        if (e.logical_key == LogicalKey::end) {
            adjust_target(m_data.max_value);
            return KeyEventResult::Handled;
        }
        return KeyEventResult::Ignored;
    };
}

void RenderSlider::update_value_from_pos(Vec2 local_pos) {
    const float norm = pos_to_norm(local_pos);
    m_state.drag_norm = norm;
    const float new_val = m_data.min_value + norm * (m_data.max_value - m_data.min_value);
    if (m_data.range_mode) {
        float q = quantize_val(new_val);
        if (m_state.active_thumb == 0) {
            if (q > m_data.range_end) q = m_data.range_end;
            m_state.drag_norm = std::min(norm, normalize_val(m_data.range_end));
            set_range_values(q, m_data.range_end, true);
        } else {
            if (q < m_data.range_start) q = m_data.range_start;
            m_state.drag_norm = std::max(norm, normalize_val(m_data.range_start));
            set_range_values(m_data.range_start, q, true);
        }
    } else {
        set_value(new_val, true);
    }
}

} // namespace ktui
