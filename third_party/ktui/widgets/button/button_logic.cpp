#include <ktui/widgets/button/button_logic.hpp>

#include <cmath>

namespace ktui {

namespace {
constexpr auto kDoubleClickInterval = std::chrono::milliseconds(400);
constexpr float kDoubleClickMaxDistSq = 36.0f; // 6px 容差
} // namespace

void RenderButton::set_image_src(std::string path) {
    if (m_data.image_src == path) return;
    m_data.image_src = std::move(path);
    m_data.image = m_data.image_src.empty() ? nullptr : ImageBuffer::load_file(m_data.image_src, 512u);
    mark_needs_layout();
    mark_needs_paint();
}

void RenderButton::set_child_box(std::shared_ptr<RenderBox> child) {
    if (m_child_box == child) return;
    if (m_child_box) {
        remove_child(m_child_box.get());
    }
    m_child_box = std::move(child);
    if (m_child_box) {
        append_child(m_child_box.get());
    }
    mark_needs_layout();
}

InputMessageResult RenderButton::handle_input_message(const InputMessage& msg) {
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

void RenderButton::set_properties(std::string text, float h, float radius, EdgeInsets pad,
                                  Color bg, Color hover, Color active, Color txt_col,
                                  Color border_col, float border_w, float font_sz,
                                  Fn<void()> click_cb, bool is_disabled) {
    m_data.text = std::move(text);
    m_style_config.custom_height = (h > 0.0f) ? std::optional<float>(h) : std::nullopt;
    m_style_config.custom_radius = (radius >= 0.0f) ? std::optional<float>(radius) : std::nullopt;
    m_style_config.custom_padding = (pad.left >= 0.0f) ? std::optional<EdgeInsets>(pad) : std::nullopt;
    m_style_config.custom_bg = (bg.r >= 0.0f) ? std::optional<Color>(bg) : std::nullopt;
    m_style_config.custom_hover = (hover.r >= 0.0f) ? std::optional<Color>(hover) : std::nullopt;
    m_style_config.custom_active = (active.r >= 0.0f) ? std::optional<Color>(active) : std::nullopt;
    m_style_config.custom_text = (txt_col.r >= 0.0f) ? std::optional<Color>(txt_col) : std::nullopt;
    m_style_config.custom_border = (border_col.r >= 0.0f) ? std::optional<Color>(border_col) : std::nullopt;
    m_style_config.border_width = border_w;
    m_style_config.border_width_explicit = (border_w >= 0.0f);
    m_style_config.custom_font_size = (font_sz > 0.0f) ? std::optional<float>(font_sz) : std::nullopt;
    m_on_click = std::move(click_cb);

    set_disabled(is_disabled);
    mark_needs_layout();
}

void RenderButton::set_disabled(bool disabled) {
    m_data.disabled = disabled;
    if (m_state.is_disabled != disabled) {
        m_state.is_disabled = disabled;
        cursor_shape = (m_state.is_disabled || m_state.is_loading) ? CursorShape::Forbidden : CursorShape::PointingHand;
        if (m_state.is_disabled) {
            m_state.is_hovered = false;
            m_state.is_pressed = false;
            is_hovered = false;
            is_active = false;
            dispatch_style_event(ButtonStyleEvent{ButtonStyleEvent::Kind::StateReset});
        }
        mark_needs_paint();
    }
}

void RenderButton::set_loading(bool loading) {
    m_data.loading = loading;
    if (m_state.is_loading != loading) {
        m_state.is_loading = loading;
        cursor_shape = (m_state.is_disabled || m_state.is_loading) ? CursorShape::Forbidden : CursorShape::PointingHand;
        if (m_state.is_loading) {
            m_state.is_hovered = false;
            m_state.is_pressed = false;
            is_hovered = false;
            is_active = false;
            dispatch_style_event(ButtonStyleEvent{ButtonStyleEvent::Kind::StateReset});
        }
        mark_needs_paint();
    }
}

ButtonInteractiveState RenderButton::effective_state() const noexcept {
    ButtonInteractiveState st = m_state;
    if (m_forced_pressed) st.is_pressed = true;
    return st;
}

ResolvedButtonStyle RenderButton::resolve_current_style() const {
    const Theme& theme = ThemeContext::current();
    const auto st = effective_state();
    return m_style ? m_style->resolve_tokens(m_style_config, st, theme)
                   : ButtonStyleResolver::resolve(m_style_config, st, theme);
}

void RenderButton::perform_layout() {
    if (!m_style) {
        m_style = StyleRegistry::create<IButtonStyle, FluentButtonStyle>();
    }
    m_size = m_style->measure(m_data, effective_state(), m_style_config,
                              m_constraints, ThemeContext::current(), m_child_box.get());
}

void RenderButton::paint(PaintContext& context) {
    if (!is_repaint_boundary()) {
        set_repaint_boundary(true);
    }
    const size_t pre_prims = context.recorded_primitive_count();
    if (!m_style) {
        m_style = StyleRegistry::create<IButtonStyle, FluentButtonStyle>();
    }
    m_style->paint(context, bounds(), m_data, effective_state(), m_style_config,
                   ThemeContext::current(), material_override(), m_child_box.get(), *this);
    context.register_local_widget_repaint(this, bounds(), pre_prims, context.recorded_primitive_count());
}

void RenderButton::apply_custom_overrides(std::optional<Color> bg,
                                          std::optional<Color> hover,
                                          std::optional<Color> active,
                                          std::optional<Color> txt,
                                          std::optional<Color> border,
                                          std::optional<float> h,
                                          std::optional<float> radius,
                                          std::optional<EdgeInsets> pad,
                                          std::optional<float> font_sz,
                                          float border_w,
                                          bool border_w_explicit) {
    m_style_config.custom_bg = bg;
    m_style_config.custom_hover = hover;
    m_style_config.custom_active = active;
    m_style_config.custom_text = txt;
    m_style_config.custom_border = border;
    m_style_config.custom_height = h;
    m_style_config.custom_radius = radius;
    m_style_config.custom_padding = pad;
    m_style_config.custom_font_size = font_sz;
    m_style_config.border_width = border_w;
    m_style_config.border_width_explicit = border_w_explicit;
}

void RenderButton::toggle() {
    if (m_state.is_disabled || m_state.is_loading) return;
    m_data.checked = !m_data.checked;
    if (m_data.toggleable) {
        m_style_config.variant = m_data.checked ? ButtonVariant::Accent : ButtonVariant::Standard;
    }
    mark_needs_paint();
    if (m_on_checked_change) {
        m_on_checked_change(m_data.checked);
    }
}

void RenderButton::trigger_activate() {
    if (m_state.is_disabled || m_state.is_loading) return;
    if (m_data.toggleable) {
        toggle();
    }
    if (m_on_click) {
        m_on_click();
    }
}

void RenderButton::dispatch_style_event(const ButtonStyleEvent& ev) {
    if (m_style) {
        m_style->on_event(ev, m_data, effective_state(), m_style_config, ThemeContext::current(), *this);
    }
}

void RenderButton::handle_click_and_double_click(PointF local_pos) {
    if (m_state.is_disabled || m_state.is_loading) return;

    const auto now = std::chrono::steady_clock::now();
    bool is_double_click = false;
    if (m_has_last_click && (now - m_last_click_time) <= kDoubleClickInterval) {
        const float dx = local_pos.x - m_last_click_pos.x;
        const float dy = local_pos.y - m_last_click_pos.y;
        if (dx * dx + dy * dy <= kDoubleClickMaxDistSq) {
            is_double_click = true;
        }
    }

    if (is_double_click) {
        m_has_last_click = false;
    } else {
        m_has_last_click = true;
        m_last_click_time = now;
        m_last_click_pos = local_pos;
    }

    trigger_activate();

    if (is_double_click) {
        ButtonStyleEvent dbl_ev;
        dbl_ev.kind = ButtonStyleEvent::Kind::DoubleClick;
        dbl_ev.local_pos = local_pos;
        dbl_ev.bounds_size = m_size;
        dispatch_style_event(dbl_ev);
        if (m_on_double_click) {
            m_on_double_click();
        }
    }
}

void RenderButton::setup_behavior() {
    m_tap_recognizer.allow_pointer_predicate = [this](const PointerEvent& ev) {
        return !m_state.is_disabled && !m_state.is_loading && ev.button == PointerButton::Primary;
    };

    m_tap_recognizer.on_tap_down = [this](const PointerEvent& ev) {
        m_arena_tap_active = true;
        m_state.is_pressed = true;
        is_active = true;

        ButtonStyleEvent sev;
        sev.kind = ButtonStyleEvent::Kind::PressDown;
        sev.local_pos = ev.local_position;
        sev.bounds_size = m_size;
        sev.is_touch = ev.is_touch();
        dispatch_style_event(sev);

        if (m_on_press) {
            m_on_press();
        }
        mark_needs_paint();
    };

    m_tap_recognizer.on_tap = [this](const PointerEvent& ev) {
        m_arena_tap_active = false;
        const bool inside = ev.is_touch()
            ? touch::expand_hit_rect_for_touch(bounds(), touch::kMinTargetSize).contains(ev.local_position)
            : bounds().contains(ev.local_position);
        m_state.is_pressed = false;
        is_active = false;
        if (ev.is_touch()) {
            m_state.is_hovered = false;
            is_hovered = false;
        }

        ButtonStyleEvent sev;
        sev.kind = ButtonStyleEvent::Kind::PressUp;
        sev.local_pos = ev.local_position;
        sev.bounds_size = m_size;
        sev.is_touch = ev.is_touch();
        dispatch_style_event(sev);

        if (m_on_release) {
            m_on_release();
        }
        mark_needs_paint();

        if (inside && !m_state.is_disabled && !m_state.is_loading) {
            handle_click_and_double_click(ev.local_position);
        }
    };

    m_tap_recognizer.on_tap_cancel = [this]() {
        m_arena_tap_active = false;
        const bool was_pressed = m_state.is_pressed || is_active;
        m_state.is_pressed = false;
        is_active = false;

        ButtonStyleEvent sev;
        sev.kind = ButtonStyleEvent::Kind::PointerCancel;
        sev.bounds_size = m_size;
        dispatch_style_event(sev);

        if (was_pressed) {
            mark_needs_paint();
        }
    };
    add_recognizer(&m_tap_recognizer);

    on_pointer_enter = [this](PointerEvent& ev) {
        if (!m_state.is_disabled && !m_state.is_loading) {
            m_state.is_hovered = true;
            is_hovered = true;

            ButtonStyleEvent sev;
            sev.kind = ButtonStyleEvent::Kind::PointerEnter;
            sev.local_pos = ev.local_position;
            sev.bounds_size = m_size;
            sev.is_touch = ev.is_touch();
            dispatch_style_event(sev);
            mark_needs_paint();
        }
    };

    on_pointer_hover = [this](PointerEvent& ev) {
        if (!m_state.is_disabled && !m_state.is_loading) {
            ButtonStyleEvent sev;
            sev.kind = ButtonStyleEvent::Kind::PointerHover;
            sev.local_pos = ev.local_position;
            sev.bounds_size = m_size;
            sev.is_touch = (ev.device_kind == PointerDeviceKind::Touch);
            dispatch_style_event(sev);
        }
    };

    on_pointer_exit = [this](PointerEvent&) {
        bool need_paint = false;
        if (!m_state.is_disabled && !m_state.is_loading) {
            if (m_state.is_hovered || m_state.is_pressed || is_hovered || is_active) {
                need_paint = true;
            }
            m_state.is_hovered = false;
            m_state.is_pressed = false;
            is_hovered = false;
            is_active = false;
        }
        ButtonStyleEvent sev;
        sev.kind = ButtonStyleEvent::Kind::PointerExit;
        sev.bounds_size = m_size;
        dispatch_style_event(sev);
        if (need_paint) {
            mark_needs_paint();
        }
    };

    on_pointer_cancel = [this](PointerEvent&) {
        m_arena_tap_active = false;
        const bool need_paint = m_state.is_pressed || m_state.is_hovered;
        m_state.is_pressed = false;
        m_state.is_hovered = false;
        is_hovered = false;
        is_active = false;

        ButtonStyleEvent sev;
        sev.kind = ButtonStyleEvent::Kind::PointerCancel;
        sev.bounds_size = m_size;
        dispatch_style_event(sev);
        if (need_paint) {
            mark_needs_paint();
        }
    };

    on_pointer_down = [this](PointerEvent& ev) {
        if (m_arena_tap_active) return; // 已由 TapGestureRecognizer + GestureArena 接管
        if (!m_state.is_disabled && !m_state.is_loading && ev.button == PointerButton::Primary) {
            m_state.is_pressed = true;
            is_active = true;

            ButtonStyleEvent sev;
            sev.kind = ButtonStyleEvent::Kind::PressDown;
            sev.local_pos = ev.local_position;
            sev.bounds_size = m_size;
            sev.is_touch = ev.is_touch();
            dispatch_style_event(sev);

            if (m_on_press) {
                m_on_press();
            }
            mark_needs_paint();
        }
    };

    on_pointer_up = [this](PointerEvent& ev) {
        if (m_arena_tap_active) return; // 交由 GestureArena::sweep() 裁决后在 on_tap 触发
        if (!m_state.is_disabled && !m_state.is_loading && ev.button == PointerButton::Primary) {
            if (!m_state.is_pressed) return; // 已由 TapGestureRecognizer::on_tap 处理，或未曾在本按钮按下
            const bool inside = ev.is_touch()
                ? touch::expand_hit_rect_for_touch(bounds(), touch::kMinTargetSize).contains(ev.local_position)
                : m_state.is_hovered;
            const bool should_click = inside;
            m_state.is_pressed = false;
            is_active = false;

            ButtonStyleEvent sev;
            sev.kind = ButtonStyleEvent::Kind::PressUp;
            sev.local_pos = ev.local_position;
            sev.bounds_size = m_size;
            sev.is_touch = ev.is_touch();
            dispatch_style_event(sev);

            if (m_on_release) {
                m_on_release();
            }
            mark_needs_paint();

            if (should_click) {
                handle_click_and_double_click(ev.local_position);
            }
        }
    };

    on_focus = [this](FocusEvent& ev) {
        m_state.is_focused = ev.gained_focus;
        ButtonStyleEvent sev;
        sev.kind = ButtonStyleEvent::Kind::FocusChanged;
        sev.gained_focus = ev.gained_focus;
        sev.bounds_size = m_size;
        dispatch_style_event(sev);
        mark_needs_paint();
    };

    on_key_event = [this](const KeyEvent& ev) -> KeyEventResult {
        if (!m_state.is_disabled && !m_state.is_loading && ev.is_down()) {
            if (ev.logical_key == LogicalKey::space ||
                ev.logical_key == LogicalKey::enter ||
                ev.logical_key == LogicalKey::numpad_enter) {
                ButtonStyleEvent sev;
                sev.kind = ButtonStyleEvent::Kind::Activate;
                sev.bounds_size = m_size;
                dispatch_style_event(sev);
                mark_needs_paint();
                trigger_activate();
                return KeyEventResult::Handled;
            }
        }
        return KeyEventResult::Ignored;
    };
}

} // namespace ktui
