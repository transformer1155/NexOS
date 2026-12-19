#include <ktui/widgets/checkbox/checkbox_logic.hpp>
#include <ktui/app/window.hpp>

namespace ktui {

InputMessageResult RenderCheckbox::handle_input_message(const InputMessage& msg) {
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

void RenderCheckbox::set_properties(bool is_chk, std::string lbl, float box_sz, float radius,
                                    Color bg_norm, Color bg_chk, Color border_c,
                                    Color mark_c, Color txt_c, float font_sz,
                                    Fn<void(bool)> on_ch) {
    m_data.label = std::move(lbl);
    m_style_config.box_size = (box_sz > 0.0f) ? box_sz : 18.0f;
    m_style_config.corner_radius = (radius >= 0.0f) ? radius : 3.0f;
    m_style_config.font_size = (font_sz > 0.0f) ? font_sz : 13.0f;
    m_on_change = std::move(on_ch);

    m_style_config.custom_bg_normal = (bg_norm.r >= 0.0f) ? std::optional<Color>(bg_norm) : std::nullopt;
    m_style_config.custom_bg_checked = (bg_chk.r >= 0.0f) ? std::optional<Color>(bg_chk) : std::nullopt;
    m_style_config.custom_border = (border_c.r >= 0.0f) ? std::optional<Color>(border_c) : std::nullopt;
    m_style_config.custom_check_mark = (mark_c.r >= 0.0f) ? std::optional<Color>(mark_c) : std::nullopt;
    m_style_config.custom_text = (txt_c.r >= 0.0f) ? std::optional<Color>(txt_c) : std::nullopt;

    set_checked_internal(is_chk, false);
    mark_needs_layout();
}

void RenderCheckbox::cycle_state() {
    if (m_state.is_disabled) return;

    CheckState next;
    if (m_data.is_three_state) {
        if (m_data.state == CheckState::Unchecked) next = CheckState::Checked;
        else if (m_data.state == CheckState::Checked) next = CheckState::Indeterminate;
        else next = CheckState::Unchecked;
    } else {
        next = (m_data.state == CheckState::Checked) ? CheckState::Unchecked : CheckState::Checked;
    }

    set_state_internal(next, true);

    if (m_on_change) {
        m_on_change(m_data.state == CheckState::Checked);
    }
    if (m_on_state_change) {
        m_on_state_change(m_data.state);
    }
}

void RenderCheckbox::perform_layout() {
    if (!m_style) {
        m_style = StyleRegistry::create<ICheckboxStyle, FluentCheckboxStyle>();
    }
    m_size = m_style->measure(m_data, m_state, m_style_config, m_constraints, ThemeContext::current());
}

void RenderCheckbox::paint(PaintContext& context) {
    if (!m_style) {
        m_style = StyleRegistry::create<ICheckboxStyle, FluentCheckboxStyle>();
    }
    m_style->paint(context, bounds(), m_data, m_state, m_style_config, ThemeContext::current(), *this);
}

void RenderCheckbox::apply_custom_overrides(std::optional<Color> bg_normal,
                                            std::optional<Color> bg_checked,
                                            std::optional<Color> border,
                                            std::optional<Color> check_mark,
                                            std::optional<Color> txt,
                                            std::optional<float> box_sz,
                                            std::optional<float> radius,
                                            std::optional<float> font_sz) {
    m_style_config.custom_bg_normal = bg_normal;
    m_style_config.custom_bg_checked = bg_checked;
    m_style_config.custom_border = border;
    m_style_config.custom_check_mark = check_mark;
    m_style_config.custom_text = txt;
    m_style_config.custom_box_size = box_sz;
    m_style_config.custom_radius = radius;
    m_style_config.custom_font_size = font_sz;
}

void RenderCheckbox::dispatch_style_event(const CheckboxStyleEvent& ev) {
    if (m_style) {
        m_style->on_event(ev, m_data, m_state, m_style_config, ThemeContext::current(), *this);
    }
}

void RenderCheckbox::set_state_internal(CheckState st, bool animate) {
    if (m_data.state == st) return;
    m_data.state = st;
    dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::StateChanged, st, animate, false});
    mark_needs_paint();
}

void RenderCheckbox::setup_behavior() {
    m_tap.allow_pointer_predicate = [this](const PointerEvent& ev) {
        return !m_state.is_disabled && ev.button == PointerButton::Primary;
    };
    m_tap.on_tap_down = [this](const PointerEvent&) {
        m_arena_tap_active = true;
        m_state.is_pressed = true;
        dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PressDown, m_data.state, true, false});
        mark_needs_paint();
    };
    m_tap.on_tap = [this](const PointerEvent& ev) {
        m_arena_tap_active = false;
        m_state.is_pressed = false;
        if (ev.is_touch()) {
            m_state.is_hovered = false;
        }
        dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PressUp, m_data.state, true, false});
        if (!m_state.is_disabled) {
            if (ev.is_touch()) Window::trigger_haptic_global(HapticFeedbackKind::SelectionClick);
            cycle_state();
        } else {
            mark_needs_paint();
        }
    };
    m_tap.on_tap_cancel = [this]() {
        m_arena_tap_active = false;
        if (m_state.is_pressed) {
            m_state.is_pressed = false;
            dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PointerExit, m_data.state, true, false});
            mark_needs_paint();
        }
    };
    add_recognizer(&m_tap);

    on_pointer_enter = [this](PointerEvent&) {
        if (!m_state.is_disabled) {
            m_state.is_hovered = true;
            dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PointerEnter, m_data.state, true, false});
            mark_needs_paint();
        }
    };

    on_pointer_exit = [this](PointerEvent&) {
        m_state.is_hovered = false;
        m_state.is_pressed = false;
        dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PointerExit, m_data.state, true, false});
        mark_needs_paint();
    };

    on_pointer_cancel = [this](PointerEvent&) {
        m_arena_tap_active = false;
        m_state.is_hovered = false;
        m_state.is_pressed = false;
        dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PointerExit, m_data.state, true, false});
        mark_needs_paint();
    };

    on_pointer_down = [this](PointerEvent& ev) {
        if (m_arena_tap_active) return;
        if (ev.button == PointerButton::Primary && !m_state.is_disabled) {
            m_state.is_pressed = true;
            dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PressDown, m_data.state, true, false});
            if (ev.device_kind != PointerDeviceKind::Touch) {
                cycle_state();
            } else {
                mark_needs_paint();
            }
        }
    };

    on_pointer_up = [this](PointerEvent& ev) {
        if (m_arena_tap_active) return;
        if (ev.button == PointerButton::Primary && !m_state.is_disabled) {
            const bool was_pressed = m_state.is_pressed;
            m_state.is_pressed = false;
            dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::PressUp, m_data.state, true, false});
            if (ev.device_kind == PointerDeviceKind::Touch && was_pressed) {
                m_state.is_hovered = false;
                cycle_state();
            } else {
                mark_needs_paint();
            }
        }
    };

    on_focus = [this](FocusEvent& ev) {
        m_state.is_focused = ev.gained_focus;
        dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::FocusChanged, m_data.state, true, ev.gained_focus});
        mark_needs_paint();
    };

    on_key_event = [this](const KeyEvent& ev) -> KeyEventResult {
        if (!m_state.is_disabled && ev.is_down()) {
            if (ev.logical_key == LogicalKey::space ||
                ev.logical_key == LogicalKey::enter ||
                ev.logical_key == LogicalKey::numpad_enter) {
                cycle_state();
                return KeyEventResult::Handled;
            }
        }
        return KeyEventResult::Ignored;
    };
}

} // namespace ktui
