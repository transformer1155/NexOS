#include <ktui/widgets/toggle_switch/toggle_switch_logic.hpp>
#include <ktui/app/window.hpp>

#include <algorithm>

namespace ktui {

InputMessageResult RenderToggleSwitch::handle_input_message(const InputMessage& msg) {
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

void RenderToggleSwitch::set_checked(bool checked, bool animate) {
    if (m_data.checked == checked && m_checked_initialized) return;
    m_data.checked = checked;
    const bool should_anim = animate && m_checked_initialized;
    m_checked_initialized = true;
    dispatch_style_event(ToggleSwitchStyleEvent{
        ToggleSwitchStyleEvent::Kind::CheckedChanged,
        checked,
        should_anim,
        checked ? 1.0f : 0.0f
    });
    mark_needs_paint();
}

void RenderToggleSwitch::set_track_size(float width, float height) {
    bool changed = false;
    if (width > 0.0f && m_style_config.track_width != width) {
        m_style_config.track_width = width;
        changed = true;
    }
    if (height > 0.0f && m_style_config.track_height != height) {
        m_style_config.track_height = height;
        changed = true;
    }
    if (changed) mark_needs_layout();
}

void RenderToggleSwitch::perform_layout() {
    if (!m_style) {
        m_style = StyleRegistry::create<IToggleSwitchStyle, FluentToggleSwitchStyle>();
    }
    m_size = m_style->measure(m_data, m_state, m_style_config, m_constraints, ThemeContext::current());
}

void RenderToggleSwitch::paint(PaintContext& ctx) {
    if (!m_style) {
        m_style = StyleRegistry::create<IToggleSwitchStyle, FluentToggleSwitchStyle>();
    }
    m_style->paint(ctx, bounds(), m_data, m_state, m_style_config, ThemeContext::current(), *this);
}

void RenderToggleSwitch::dispatch_style_event(const ToggleSwitchStyleEvent& ev) {
    if (m_style) {
        m_style->on_event(ev, m_data, m_state, m_style_config, ThemeContext::current(), *this);
    }
}

void RenderToggleSwitch::setup_behavior() {
    on_pointer_enter = [this](PointerEvent&) {
        if (!m_state.is_disabled) {
            m_state.is_hovered = true;
            is_hovered = true;
            dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::PointerEnter, m_data.checked, true, 0.0f});
            mark_needs_paint();
        }
    };

    on_pointer_exit = [this](PointerEvent&) {
        if (!m_state.is_disabled) {
            m_state.is_hovered = false;
            m_state.is_pressed = false;
            is_hovered = false;
            dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::PointerExit, m_data.checked, true, 0.0f});
            mark_needs_paint();
        }
    };

    m_touch_drag.touch_only = true;
    m_touch_drag.slop_override = 8.0f;
    m_touch_drag.allow_pointer_predicate = [this](const PointerEvent& ev) {
        return !m_state.is_disabled && ev.button == PointerButton::Primary;
    };
    m_touch_drag.on_start = [this](const DragStartDetails& d) {
        m_state.is_dragging = true;
        m_state.drag_progress = m_data.checked ? 1.0f : 0.0f;
        m_touch_start_x = d.global_position.x;
        m_state.is_pressed = true;
        mark_needs_paint();
    };
    m_touch_drag.on_update = [this](const DragUpdateDetails& d) {
        if (m_state.is_disabled || !m_state.is_dragging) return;
        const float dx = d.global_position.x - m_touch_start_x;
        const float base = m_data.checked ? 1.0f : 0.0f;
        const float travel = std::max(12.0f, m_style_config.track_width - m_style_config.track_height);
        const float norm = std::clamp(base + dx / travel, 0.0f, 1.0f);
        m_state.drag_progress = norm;
        dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::DragUpdate, m_data.checked, false, norm});
        mark_needs_paint();
    };
    m_touch_drag.on_end = [this](const DragEndDetails&) {
        if (!m_state.is_dragging) return;
        const float final_progress = m_state.drag_progress;
        m_state.is_dragging = false;
        m_state.is_pressed = false;
        m_state.is_hovered = false;
        is_hovered = false;
        const bool want = (final_progress >= 0.5f);
        if (want != m_data.checked) {
            toggle();
        } else {
            dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::CheckedChanged, m_data.checked, true, m_data.checked ? 1.0f : 0.0f});
            mark_needs_paint();
        }
    };
    m_touch_drag.on_cancel = [this]() {
        m_state.is_dragging = false;
        m_state.is_pressed = false;
        dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::DragCancel, m_data.checked, false, 0.0f});
        mark_needs_paint();
    };
    add_recognizer(&m_touch_drag);

    m_tap.allow_pointer_predicate = [this](const PointerEvent& ev) {
        return !m_state.is_disabled && ev.button == PointerButton::Primary;
    };
    m_tap.on_tap_down = [this](const PointerEvent&) {
        if (m_state.is_disabled) return;
        m_state.is_pressed = true;
        mark_needs_paint();
    };
    m_tap.on_tap = [this](const PointerEvent& ev) {
        m_state.is_pressed = false;
        if (ev.device_kind == PointerDeviceKind::Touch) {
            m_state.is_hovered = false;
            is_hovered = false;
        }
        if (!m_state.is_disabled && bounds().contains(ev.local_position)) {
            if (ev.is_touch()) Window::trigger_haptic_global(HapticFeedbackKind::SelectionClick);
            toggle();
        }
    };
    m_tap.on_tap_cancel = [this]() {
        m_state.is_pressed = false;
        mark_needs_paint();
    };
    add_recognizer(&m_tap);

    on_pointer_cancel = [this](PointerEvent&) {
        m_state.is_dragging = false;
        m_state.is_hovered = false;
        m_state.is_pressed = false;
        is_hovered = false;
        dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::DragCancel, m_data.checked, false, 0.0f});
        mark_needs_paint();
    };

    on_focus = [this](FocusEvent& ev) {
        m_state.is_focused = ev.gained_focus;
        dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::FocusChanged, m_data.checked, true, 0.0f});
        mark_needs_paint();
    };

    on_key_event = [this](const KeyEvent& ev) -> KeyEventResult {
        if (ev.is_down() && !m_state.is_disabled) {
            if (ev.logical_key == LogicalKey::space ||
                ev.logical_key == LogicalKey::enter ||
                ev.logical_key == LogicalKey::numpad_enter) {
                toggle();
                return KeyEventResult::Handled;
            }
        }
        return KeyEventResult::Ignored;
    };
}

} // namespace ktui
