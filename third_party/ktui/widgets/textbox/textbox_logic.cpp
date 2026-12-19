#include <ktui/widgets/textbox/textbox_logic.hpp>

namespace ktui {

void RenderTextBox::paint(PaintContext& context) {
    if (!m_style) {
        return;
    }
    const Theme& theme = ThemeContext::current();
    auto resolved = resolve_current_style();

    // 检查光标闪烁状态 (530ms 闪烁驱动)
    update_blink_state(resolved.caret_blink_ms);

    TextBoxPaintState ps{};
    ps.display_text = composed_display_text();
    ps.preedit_start = to_display_offset(m_cursor_index);
    ps.ime_preedit = m_ime_preedit;
    ps.ime_preedit_cursor = m_ime_preedit_cursor;
    ps.has_selection = has_selection();
    if (ps.has_selection) {
        ps.sel_start_display = to_display_offset(selection_start());
        ps.sel_end_display = to_display_offset(selection_end());
    }
    ps.scroll_offset_x = m_scroll_offset_x;
    ps.blink_visible = m_blink_visible;
    ps.borderless_inline = m_borderless_inline;
    ps.smooth_caret = m_smooth_caret;
    ps.inset_shadow = m_inset_shadow;
    ps.ghost_suffix = m_ghost_suffix;
    ps.ghost_badge = m_ghost_badge;
    ps.show_status_dot = m_show_status_dot;
    ps.status_dot_color = m_status_dot_color;
    ps.surface_override = material_override();

    m_style->paint(context, bounds(), m_data, m_state, resolved, ps, theme, *this);
}

} // namespace ktui

namespace ktui {

KeyEventResult RenderTextBox::handle_text_key(const KeyEvent& ev) {
    if (!m_state.is_focused || m_state.is_disabled) return KeyEventResult::Ignored;

    if (ev.is_down_or_repeat()) {
        if (m_show_touch_handles) {
            m_show_touch_handles = false;
            m_touch_handles.hide();
        }
        const LogicalKeyboardKey lk = ev.logical_key;

        // Ctrl / macOS Cmd 快捷键
        if (ev.modifiers.primary_shortcut()) {
            if (lk == LogicalKey::key_a) {
                select_all();
                return KeyEventResult::Handled;
            } else if (lk == LogicalKey::key_c) {
                if (has_selection() && (!m_data.is_password || m_data.is_password_revealed)) {
                    Clipboard::set_text(selected_text());
                }
                return KeyEventResult::Handled;
            } else if (lk == LogicalKey::key_x) {
                if (has_selection() && !m_state.is_read_only && (!m_data.is_password || m_data.is_password_revealed)) {
                    push_undo_snapshot();
                    Clipboard::set_text(selected_text());
                    delete_selection_internal();
                    notify_changed();
                }
                return KeyEventResult::Handled;
            } else if (lk == LogicalKey::key_v) {
                if (!m_state.is_read_only) {
                    std::string clip = Clipboard::get_text();
                    std::string filtered;
                    for (char c : clip) {
                        if (c != '\r' && c != '\n') filtered += c;
                    }
                    if (!filtered.empty()) {
                        insert_text_internal(filtered);
                    }
                }
                return KeyEventResult::Handled;
            } else if (lk == LogicalKey::key_z) {
                if (ev.modifiers.shift) redo();
                else undo();
                return KeyEventResult::Handled;
            } else if (lk == LogicalKey::key_y) {
                redo();
                return KeyEventResult::Handled;
            }
        }

        bool consumed = false;
        if (lk == LogicalKey::backspace) {
            consumed = true;
            if (m_state.is_read_only) return KeyEventResult::Handled;
            if (has_selection()) {
                push_undo_snapshot();
                delete_selection_internal();
                notify_changed();
            } else if (m_cursor_index > 0) {
                push_undo_snapshot();
                size_t prev = prev_utf8_char_index(m_data.text, m_cursor_index);
                m_data.text.erase(prev, m_cursor_index - prev);
                m_cursor_index = prev;
                m_selection_anchor = m_cursor_index;
                notify_changed();
            }
        } else if (lk == LogicalKey::del) {
            consumed = true;
            if (m_state.is_read_only) return KeyEventResult::Handled;
            if (has_selection()) {
                push_undo_snapshot();
                delete_selection_internal();
                notify_changed();
            } else if (m_cursor_index < m_data.text.length()) {
                push_undo_snapshot();
                size_t next = next_utf8_char_index(m_data.text, m_cursor_index);
                m_data.text.erase(m_cursor_index, next - m_cursor_index);
                notify_changed();
            }
        } else if (lk == LogicalKey::arrow_left) {
            consumed = true;
            if (ev.modifiers.shift) {
                if (m_cursor_index > 0) {
                    m_cursor_index = prev_utf8_char_index(m_data.text, m_cursor_index);
                }
            } else {
                if (has_selection()) {
                    m_cursor_index = selection_start();
                    m_selection_anchor = m_cursor_index;
                } else if (m_cursor_index > 0) {
                    m_cursor_index = prev_utf8_char_index(m_data.text, m_cursor_index);
                    m_selection_anchor = m_cursor_index;
                }
            }
        } else if (lk == LogicalKey::arrow_right) {
            consumed = true;
            if (ev.modifiers.shift) {
                if (m_cursor_index < m_data.text.length()) {
                    m_cursor_index = next_utf8_char_index(m_data.text, m_cursor_index);
                }
            } else {
                if (has_selection()) {
                    m_cursor_index = selection_end();
                    m_selection_anchor = m_cursor_index;
                } else if (m_cursor_index < m_data.text.length()) {
                    m_cursor_index = next_utf8_char_index(m_data.text, m_cursor_index);
                    m_selection_anchor = m_cursor_index;
                }
            }
        } else if (lk == LogicalKey::home) {
            consumed = true;
            m_cursor_index = 0;
            if (!ev.modifiers.shift) m_selection_anchor = 0;
        } else if (lk == LogicalKey::end) {
            consumed = true;
            m_cursor_index = m_data.text.length();
            if (!ev.modifiers.shift) m_selection_anchor = m_cursor_index;
        } else if (lk == LogicalKey::enter || lk == LogicalKey::numpad_enter) {
            consumed = true;
            if (m_data.on_submit) m_data.on_submit(m_data.text);
        }

        if (consumed) {
            m_blink_visible = true;
            m_last_blink_time = std::chrono::steady_clock::now();
            if (m_style) m_style->on_caret_activity();
            if (m_show_touch_handles) {
                m_show_touch_handles = false;
                m_touch_handles.hide();
            }
            ensure_cursor_visible();
            mark_needs_paint();
            return KeyEventResult::Handled;
        }
    }
    return KeyEventResult::Ignored;
}

void RenderTextBox::setup_behavior() {
    on_focus = [this](FocusEvent& ev) {
        m_state.is_focused = ev.gained_focus;
        trigger_focus_animations(ev.gained_focus);
        mark_needs_paint();
    };

    on_pointer_enter = [this](PointerEvent&) {
        if (!m_state.is_disabled) {
            m_state.is_hovered = true;
            is_hovered = true;
            mark_needs_paint();
        }
    };

    on_pointer_exit = [this](PointerEvent&) {
        if (!m_state.is_disabled) {
            m_state.is_hovered = false;
            is_hovered = false;
            mark_needs_paint();
        }
    };

    m_touch_tap.allow_pointer_predicate = [this](const PointerEvent& ev) {
        if (m_state.is_disabled || !ev.is_touch() || ev.button != PointerButton::Primary) return false;
        if (m_touch_tap_exclude_predicate && m_touch_tap_exclude_predicate(ev)) return false;
        return true;
    };
    m_touch_tap.on_tap_down = [this](const PointerEvent& ev) {
        m_arena_tap_active = true;
        if (!m_ghost_suggestions.empty() || m_ghost_predictor) {
            m_ghost_touch_swiping = true;
            m_ghost_touch_accepted = false;
            m_ghost_touch_start_x = ev.local_position.x;
            m_ghost_touch_start_y = ev.local_position.y;
        }
    };
    m_touch_tap.on_tap = [this](const PointerEvent& ev) {
        m_arena_tap_active = false;
        m_ghost_touch_swiping = false;
        m_ghost_touch_accepted = false;
        if (m_state.is_disabled) return;

        // 密码显示/隐藏眼睛按钮命中测试
        const float reveal_w = (m_data.is_password && m_data.show_reveal_button) ? 40.0f : 0.0f;
        if (m_data.is_password && m_data.show_reveal_button) {
            float eye_x = bounds().max_x - 40.0f;
            if (ev.local_position.x >= eye_x) {
                m_data.is_password_revealed = !m_data.is_password_revealed;
                mark_needs_paint();
                return;
            }
        }
        // 右侧清空 (×) 按钮命中测试
        if (m_data.show_clear_button && !m_data.text.empty() && !m_data.is_read_only) {
            const float clear_right = bounds().max_x - reveal_w;
            const float clear_left = clear_right - 36.0f;
            if (ev.local_position.x >= clear_left && ev.local_position.x < clear_right) {
                set_text("", true);
                if (Window* win = Window::active_window()) {
                    win->focus_manager().request_focus(this);
                }
                return;
            }
        }

        // 延迟至手势确认轻点后才请求焦点（防止滑屏经过文本输入框误弹软键盘）
        if (Window* win = Window::active_window()) {
            win->focus_manager().request_focus(this);
            win->request_show_ime();
        }

        auto now = std::chrono::steady_clock::now();
        const bool has_prev = (m_last_click_time.time_since_epoch().count() != 0);
        const float dt_ms = has_prev
            ? std::chrono::duration<float, std::milli>(now - m_last_click_time).count()
            : 1e6f;
        const float click_dist = std::hypot(ev.local_position.x - m_last_click_pos.x,
                                            ev.local_position.y - m_last_click_pos.y);
        if (has_prev && dt_ms < 400.0f && click_dist <= 18.0f) {
            m_click_count = (m_click_count % 3) + 1;
        } else {
            m_click_count = 1;
        }
        m_last_click_time = now;
        m_last_click_pos = ev.local_position;

        auto style = resolve_current_style();
        float start_x = style.padding.left - m_scroll_offset_x;
        float click_x = ev.local_position.x - start_x;
        std::string_view display_text = get_display_text();

        if (m_click_count == 2) {
            m_pending_touch_collapse = false;
            select_word_at(click_x, display_text, style.font_size);
            if (has_selection()) {
                Window::trigger_haptic_global(HapticFeedbackKind::SelectionClick);
                m_show_touch_handles = true;
                sync_touch_handles();
                open_context_menu(ev.position, true);
            }
        } else if (m_click_count == 3) {
            m_pending_touch_collapse = false;
            select_all();
            if (has_selection()) {
                Window::trigger_haptic_global(HapticFeedbackKind::SelectionClick);
                m_show_touch_handles = true;
                sync_touch_handles();
                open_context_menu(ev.position, true);
            }
        } else {
            m_pending_touch_collapse = false;
            m_cursor_index = get_char_index_at(click_x, display_text, style.font_size);
            m_selection_anchor = m_cursor_index;
            if (m_state.is_focused && !m_data.text.empty()) {
                m_show_touch_handles = true;
                sync_touch_handles();
            } else {
                m_show_touch_handles = false;
                m_touch_handles.hide();
            }
        }
        m_blink_visible = true;
        m_last_blink_time = now;
        ensure_cursor_visible();
        mark_needs_paint();
    };
    m_touch_tap.on_tap_cancel = [this]() {
        m_arena_tap_active = false;
        m_pending_touch_collapse = false;
    };
    add_recognizer(&m_touch_tap);

    on_pointer_down = [this](PointerEvent& ev) {
        if (m_state.is_disabled) return;
        if (ev.button == PointerButton::Secondary) {
            m_pending_touch_collapse = false;
            m_state.is_dragging_selection = false;
            m_drag_threshold_passed = false;
            const bool is_touch = (ev.device_kind == PointerDeviceKind::Touch);
            if (is_touch && !has_selection() && !m_data.text.empty()) {
                auto style = resolve_current_style();
                float start_x = style.padding.left - m_scroll_offset_x;
                float click_x = ev.local_position.x - start_x;
                select_word_at(click_x, get_display_text(), style.font_size);
            }
            if (is_touch) {
                m_show_touch_handles = true;
                sync_touch_handles();
            }
            open_context_menu(ev.position, is_touch);
            ev.stop_propagation();
            return;
        }
        if (ev.button != PointerButton::Primary) return;

        const bool is_touch = (ev.device_kind == PointerDeviceKind::Touch);
        if (is_touch && m_arena_tap_active) return; // Touch 由 m_touch_tap / m_touch_long_press 经 GestureArena 处理
        if (is_touch && (!m_ghost_suggestions.empty() || m_ghost_predictor)) {
            m_ghost_touch_swiping = true;
            m_ghost_touch_accepted = false;
            m_ghost_touch_start_x = ev.local_position.x;
            m_ghost_touch_start_y = ev.local_position.y;
        }
        auto now = std::chrono::steady_clock::now();
        const bool has_prev = (m_last_click_time.time_since_epoch().count() != 0);
        const float dt_ms = has_prev
            ? std::chrono::duration<float, std::milli>(now - m_last_click_time).count()
            : 1e6f;
        const float click_dist = std::hypot(ev.local_position.x - m_last_click_pos.x,
                                            ev.local_position.y - m_last_click_pos.y);
        const float max_multi_dist = is_touch ? 18.0f : 6.0f;
        if (has_prev && dt_ms < 400.0f && click_dist <= max_multi_dist) {
            m_click_count = (m_click_count % 3) + 1;
        } else {
            m_click_count = 1;
        }
        m_last_click_time = now;
        m_last_click_pos = ev.local_position;

        // 密码显示/隐藏眼睛按钮命中测试
        const float reveal_hit_w = (m_data.is_password && m_data.show_reveal_button) ? (ev.is_touch() ? 40.0f : 24.0f) : 0.0f;
        if (m_data.is_password && m_data.show_reveal_button) {
            float eye_x = bounds().max_x - reveal_hit_w;
            if (ev.local_position.x >= eye_x) {
                m_data.is_password_revealed = !m_data.is_password_revealed;
                mark_needs_paint();
                ev.stop_propagation();
                return;
            }
        }
        // 右侧清空 (×) 按钮命中测试
        if (m_data.show_clear_button && !m_data.text.empty() && !m_data.is_read_only) {
            const float clear_w = ev.is_touch() ? 36.0f : 24.0f;
            const float clear_right = bounds().max_x - reveal_hit_w;
            const float clear_left = clear_right - clear_w;
            if (ev.local_position.x >= clear_left && ev.local_position.x < clear_right) {
                set_text("", true);
                if (Window* win = Window::active_window()) {
                    win->focus_manager().request_focus(this);
                }
                ev.stop_propagation();
                return;
            }
        }

        auto style = resolve_current_style();
        float start_x = style.padding.left - m_scroll_offset_x;
        float click_x = ev.local_position.x - start_x;
        std::string_view display_text = get_display_text();

        if (!is_touch) {
            m_show_touch_handles = false;
            m_touch_handles.hide();
        }

        if (m_click_count == 2) {
            m_pending_touch_collapse = false;
            m_state.is_dragging_selection = false;
            m_drag_threshold_passed = false;
            select_word_at(click_x, display_text, style.font_size);
            if (is_touch && has_selection()) {
                m_show_touch_handles = true;
                sync_touch_handles();
                open_context_menu(ev.position, true);
            }
        } else if (m_click_count == 3) {
            m_pending_touch_collapse = false;
            m_state.is_dragging_selection = false;
            m_drag_threshold_passed = false;
            select_all();
            if (is_touch && has_selection()) {
                m_show_touch_handles = true;
                sync_touch_handles();
                open_context_menu(ev.position, true);
            }
        } else {
            size_t new_index = get_char_index_at(click_x, display_text, style.font_size);
            if (is_touch) {
                if (has_selection()) {
                    m_pending_touch_collapse = true;
                    m_pending_touch_collapse_index = new_index;
                } else {
                    m_pending_touch_collapse = false;
                    m_cursor_index = new_index;
                    m_selection_anchor = m_cursor_index;
                }
                m_state.is_dragging_selection = false;
                m_drag_threshold_passed = false;
            } else {
                m_pending_touch_collapse = false;
                m_cursor_index = new_index;
                if (!ev.modifiers.shift) {
                    m_selection_anchor = m_cursor_index;
                }
                m_state.is_dragging_selection = true;
                m_drag_start_local = ev.local_position;
                m_drag_threshold_passed = false;
            }
        }

        m_blink_visible = true;
        m_last_blink_time = std::chrono::steady_clock::now();
        ensure_cursor_visible();
        mark_needs_paint();
    };

    on_pointer_move = [this](PointerEvent& ev) {
        if (ev.is_touch() && m_ghost_touch_swiping && !m_ghost_touch_accepted && !m_ghost_suffix.empty()) {
            float dx = ev.local_position.x - m_ghost_touch_start_x;
            float dy = ev.local_position.y - m_ghost_touch_start_y;
            if (dx > 28.0f && touch::is_horizontal_drag(dx, dy)) {
                m_ghost_touch_accepted = accept_next_word();
                if (m_ghost_touch_accepted) {
                    ev.stop_propagation();
                    return;
                }
            }
        }
        if (m_state.is_dragging_selection && !m_state.is_disabled) {
            if (!m_drag_threshold_passed) {
                float d = std::hypot(ev.local_position.x - m_drag_start_local.x,
                                     ev.local_position.y - m_drag_start_local.y);
                if (d < 3.5f) {
                    ev.stop_propagation();
                    return;
                }
                m_drag_threshold_passed = true;
            }
            auto style = resolve_current_style();
            float start_x = style.padding.left - m_scroll_offset_x;
            float click_x = ev.local_position.x - start_x;
            std::string_view display_text = get_display_text();
            m_cursor_index = get_char_index_at(click_x, display_text, style.font_size);
            ensure_cursor_visible();
            mark_needs_paint();
            ev.stop_propagation();
        }
    };

    on_pointer_up = [this](PointerEvent& ev) {
        m_ghost_touch_swiping = false;
        m_ghost_touch_accepted = false;
        const bool was_dragging = m_state.is_dragging_selection;
        m_state.is_dragging_selection = false;
        m_drag_threshold_passed = false;
        if (m_pending_touch_collapse) {
            m_pending_touch_collapse = false;
            m_cursor_index = std::min(m_pending_touch_collapse_index, m_data.text.size());
            m_selection_anchor = m_cursor_index;
            ensure_cursor_visible();
            mark_needs_paint();
        }
        if (ev.device_kind == PointerDeviceKind::Touch && m_state.is_focused && !m_state.is_disabled) {
            if (!m_data.text.empty()) {
                m_show_touch_handles = true;
                sync_touch_handles();
            } else {
                m_show_touch_handles = false;
                m_touch_handles.hide();
            }
        }
        if (was_dragging) {
            ev.stop_propagation();
        }
    };

    on_pointer_cancel = [this](PointerEvent&) {
        m_arena_tap_active = false;
        m_ghost_touch_swiping = false;
        m_ghost_touch_accepted = false;
        m_state.is_hovered = false;
        is_hovered = false;
        m_pending_touch_collapse = false;
        m_state.is_dragging_selection = false;
        m_drag_threshold_passed = false;
        mark_needs_paint();
    };

    on_key_event = [this](const KeyEvent& ev) -> KeyEventResult {
        if (m_key_intercept) {
            const KeyEventResult r = m_key_intercept(ev);
            if (r != KeyEventResult::Ignored) return r;
        }
        if ((!m_ghost_suggestions.empty() || m_ghost_predictor) &&
            !m_ghost_suffix.empty() && ev.is_down_or_repeat()) {
            if (ev.logical_key == LogicalKey::tab) { // Tab 逐词补全
                if (accept_next_word()) {
                    return KeyEventResult::Handled;
                }
            } else if (ev.logical_key == LogicalKey::arrow_right && m_cursor_index >= m_data.text.size()) {
                if (accept_next_word()) {
                    return KeyEventResult::Handled;
                }
            } else if (ev.logical_key == LogicalKey::escape) { // Esc 忽略本次建议
                dismiss_ghost();
                return KeyEventResult::Handled;
            }
        }
        return handle_text_key(ev);
    };

    m_touch_long_press.touch_only = true;
    m_touch_long_press.on_long_press_start = [this](const PointerEvent& ev) {
        if (m_state.is_disabled) return;
        m_arena_tap_active = false;
        m_pending_touch_collapse = false;
        m_state.is_dragging_selection = false;
        m_drag_threshold_passed = false;
        if (Window* win = Window::active_window()) {
            win->focus_manager().request_focus(this);
            win->request_show_ime();
        }
        const bool had_selection = has_selection();
        if (!had_selection && !m_data.text.empty()) {
            auto style = resolve_current_style();
            float start_x = style.padding.left - m_scroll_offset_x;
            float click_x = ev.local_position.x - start_x;
            select_word_at(click_x, get_display_text(), style.font_size);
        }
        m_lp_anchor_start = selection_start();
        m_lp_anchor_end = selection_end();
        m_lp_dragging = !had_selection && !m_data.text.empty();
        m_lp_moved = false;
        Window::trigger_haptic_global(HapticFeedbackKind::SelectionClick);
        m_show_touch_handles = true;
        sync_touch_handles();
        open_context_menu(ev.position, true);
        mark_needs_paint();
    };
    m_touch_long_press.on_long_press_move_update = [this](const PointerEvent& ev) {
        if (!m_lp_dragging || m_state.is_disabled || m_data.text.empty()) return;
        m_lp_moved = true;
        if (Window* win = Window::active_window()) {
            win->overlay_manager().dismiss_non_modal();
        }
        auto style = resolve_current_style();
        float start_x = style.padding.left - m_scroll_offset_x;
        float cur_x = ev.local_position.x - start_x;
        const size_t char_idx = get_char_index_at(cur_x, get_display_text(), style.font_size);
        const auto [ws, we] = find_word_boundaries(char_idx);
        if (ws < m_lp_anchor_start) {
            m_selection_anchor = m_lp_anchor_end;
            m_cursor_index = ws;
        } else if (we > m_lp_anchor_end) {
            m_selection_anchor = m_lp_anchor_start;
            m_cursor_index = we;
        } else {
            m_selection_anchor = m_lp_anchor_start;
            m_cursor_index = m_lp_anchor_end;
        }
        sync_touch_handles();
        ensure_cursor_visible();
        mark_needs_paint();
    };
    m_touch_long_press.on_long_press_end = [this](const PointerEvent& ev) {
        const bool was_moved = m_lp_moved;
        m_lp_dragging = false;
        m_lp_moved = false;
        if (m_state.is_disabled) return;
        if (was_moved && has_selection()) {
            m_show_touch_handles = true;
            sync_touch_handles();
            open_context_menu(ev.position, true);
        }
        mark_needs_paint();
    };
    add_recognizer(&m_touch_long_press);

    m_text_scroll_drag.touch_only = true;
    m_text_scroll_drag.allow_pointer_predicate = [this](const PointerEvent& ev) {
        if (m_state.is_disabled || !ev.is_touch() || ev.button != PointerButton::Primary) return false;
        if (!m_ghost_suggestions.empty() || m_ghost_predictor) return false;
        if (m_touch_tap_exclude_predicate && m_touch_tap_exclude_predicate(ev)) return false;
        return compute_max_scroll_x() > 0.5f;
    };
    m_text_scroll_drag.on_start = [this](const DragStartDetails&) {
        m_arena_tap_active = false;
        m_ghost_touch_swiping = false;
        if (m_show_touch_handles) {
            m_show_touch_handles = false;
            m_touch_handles.hide();
        }
    };
    m_text_scroll_drag.on_update = [this](const DragUpdateDetails& d) {
        const float max_s = compute_max_scroll_x();
        if (max_s <= 0.0f) return;
        const float next = std::clamp(m_scroll_offset_x - d.delta.x, 0.0f, max_s);
        if (std::abs(next - m_scroll_offset_x) > 0.01f) {
            m_scroll_offset_x = next;
            mark_needs_paint();
        }
    };
    add_recognizer(&m_text_scroll_drag);
}

} // namespace ktui

namespace ktui {

InputMessageResult RenderTextBox::handle_input_message(const InputMessage& msg) {
    switch (msg.kind) {
        case InputMessageKind::Pointer:    return route_pointer_input(msg);
        case InputMessageKind::Keyboard:   return route_keyboard_input(msg);
        case InputMessageKind::TextInput: {
            if (msg.text_input_kind == TextInputMessageKind::ViewInsetsChanged) {
                if (m_state.is_focused) {
                    ensure_cursor_visible();
                    for (RenderNode* p = parent(); p != nullptr; p = p->parent()) {
                        if (auto* pbox = p->as_render_box()) pbox->scroll_child_into_view(this);
                    }
                    return InputMessageResult::Handled;
                }
                return InputMessageResult::Ignored;
            }
            return route_text_input(msg);
        }
        case InputMessageKind::Focus:      return route_focus_input(msg);
        case InputMessageKind::Semantics:  return route_semantics_input(msg);
        case InputMessageKind::SystemBack: {
            if (on_system_back) {
                const InputMessageResult custom = on_system_back(msg);
                if (custom != InputMessageResult::Ignored) return custom;
            }
            if (msg.back_phase == SystemBackPhase::Commit) {
                if (has_selection() || m_show_touch_handles) {
                    m_selection_anchor = m_cursor_index;
                    m_show_touch_handles = false;
                    m_touch_handles.hide();
                    mark_needs_paint();
                    return InputMessageResult::Handled;
                }
                if (m_state.is_focused) {
                    if (Window* win = Window::active_window()) {
                        win->focus_manager().clear_focus();
                    }
                    return InputMessageResult::Handled;
                }
            }
            return InputMessageResult::Ignored;
        }
        case InputMessageKind::DragDrop: {
            const InputMessageResult base = route_drag_drop_input(msg);
            if (base != InputMessageResult::Ignored) return base;
            if (msg.drag_event && msg.drag_event->type == DragEventType::Drop &&
                !m_state.is_read_only && !m_state.is_disabled) {
                std::string to_insert = msg.drag_event->payload.data;
                if (to_insert.empty() && !msg.drag_event->payload.files.empty()) {
                    for (size_t i = 0; i < msg.drag_event->payload.files.size(); ++i) {
                        if (i > 0) to_insert += ' ';
                        to_insert += msg.drag_event->payload.files[i];
                    }
                }
                std::string filtered;
                for (char c : to_insert) {
                    if (c != '\r' && c != '\n') filtered += c;
                }
                if (!filtered.empty()) {
                    insert_text_internal(filtered);
                    msg.drag_event->accepted = true;
                    return InputMessageResult::Handled;
                }
            }
            return InputMessageResult::Ignored;
        }
    }
    return InputMessageResult::Ignored;
}

void RenderTextBox::set_properties(std::string text, std::string placeholder,
                        float h, float radius, EdgeInsets pad,
                        Color bg, Color border_normal, Color border_focus,
                        Color txt_col, Color ph_col, float font_sz,
                        Fn<void(const std::string&)> on_ch,
                        Fn<void(const std::string&)> on_sub) {
    if (m_data.text != text) {
        m_data.text = std::move(text);
        m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, m_cursor_index);
        m_selection_anchor = SingleLineTextEditCore::clamp_utf8(m_data.text, m_selection_anchor);
    }
    m_data.placeholder = std::move(placeholder);
    m_custom_height = (h > 0.0f) ? std::optional<float>(h) : std::nullopt;
    m_custom_radius = (radius > 0.0f) ? std::optional<float>(radius) : std::nullopt;
    m_custom_padding = (pad.left >= 0.0f) ? std::optional<EdgeInsets>(pad) : std::nullopt;
    m_custom_bg = (bg.r >= 0.0f) ? std::optional<Color>(bg) : std::nullopt;
    m_custom_border = (border_normal.r >= 0.0f) ? std::optional<Color>(border_normal) : std::nullopt;
    m_custom_focused_border = (border_focus.r >= 0.0f) ? std::optional<Color>(border_focus) : std::nullopt;
    m_custom_text = (txt_col.r >= 0.0f) ? std::optional<Color>(txt_col) : std::nullopt;
    m_custom_placeholder = (ph_col.r >= 0.0f) ? std::optional<Color>(ph_col) : std::nullopt;
    m_custom_font_size = (font_sz > 0.0f) ? std::optional<float>(font_sz) : std::nullopt;
    m_data.on_change = std::move(on_ch);
    m_data.on_submit = std::move(on_sub);

    mark_needs_layout();
}

void RenderTextBox::describe_semantics(SemanticInfo& out) const {
    out.role = m_data.is_password ? A11yRole::PasswordField : A11yRole::TextField;
    out.name = m_data.placeholder;
    out.value = (m_data.is_password && !m_data.is_password_revealed) ? "" : m_data.text;
    if (m_state.is_disabled) out.state |= A11yState_Disabled;
    if (m_state.is_read_only) out.state |= A11yState_ReadOnly;
    if (m_data.is_password) out.state |= A11yState_Password;
    out.selection_start = selection_start();
    out.selection_end = selection_end();
}

bool RenderTextBox::perform_a11y_action(const A11yAction& action) {
    if (m_state.is_disabled) return false;
    if (action.kind == A11yActionKind::SetValue && !m_state.is_read_only) {
        set_text(action.text_value, true);
        return true;
    }
    if (action.kind == A11yActionKind::SetSelection) {
        m_selection_anchor = SingleLineTextEditCore::clamp_utf8(m_data.text, action.selection_start);
        m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, action.selection_end);
        ensure_cursor_visible();
        mark_needs_paint();
        return true;
    }
    return false;
}

void RenderTextBox::set_text(std::string text, bool notify) {
    if (m_data.text != text) {
        m_data.text = std::move(text);
        m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, m_cursor_index);
        m_selection_anchor = m_cursor_index;
        ensure_cursor_visible();
        if (m_show_touch_handles) sync_touch_handles();
        if (!m_ghost_suggestions.empty() || m_ghost_predictor) {
            m_ghost_dismissed = false;
            recompute_ghost();
        }
        mark_needs_paint();
        if (notify && m_data.on_change) {
            m_data.on_change(m_data.text);
        }
    }
}

std::pair<size_t, size_t> RenderTextBox::find_word_boundaries(size_t index) const {
    const std::string& str = m_data.text;
    if (str.empty()) return {0, 0};
    if (index >= str.length()) index = str.length() - 1;

    char target = str[index];
    if (target == ' ' || target == '\t') {
        size_t s = index;
        while (s > 0 && (str[s - 1] == ' ' || str[s - 1] == '\t')) s--;
        size_t e = index;
        while (e < str.length() && (str[e] == ' ' || str[e] == '\t')) e++;
        return {s, e};
    }

    if (is_word_char(target)) {
        size_t s = index;
        while (s > 0 && is_word_char(str[s - 1])) s--;
        size_t e = index;
        while (e < str.length() && is_word_char(str[e])) e++;
        return {s, e};
    }

    size_t s = prev_utf8_char_index(str, index + 1);
    size_t e = next_utf8_char_index(str, index);
    return {s, e};
}

void RenderTextBox::set_disabled(bool disabled) {
    if (m_state.is_disabled != disabled) {
        m_state.is_disabled = disabled;
        m_data.disabled = disabled;
        is_focusable = !m_state.is_disabled;
        cursor_shape = m_state.is_disabled ? CursorShape::Forbidden : CursorShape::IBeam;
        if (m_state.is_disabled) {
            m_state.is_focused = false;
            trigger_focus_animations(false);
        }
        mark_needs_paint();
    }
}

void RenderTextBox::undo() {
    if (m_undo_stack.empty() || m_state.is_read_only || m_state.is_disabled) return;
    m_is_undoing = true;
    m_redo_stack.push_back({m_data.text, m_cursor_index, m_selection_anchor});
    auto state = m_undo_stack.back();
    m_undo_stack.pop_back();

    m_data.text = state.text;
    m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, state.cursor_pos);
    m_selection_anchor = SingleLineTextEditCore::clamp_utf8(m_data.text, state.selection_anchor);
    m_is_undoing = false;

    notify_changed();
    ensure_cursor_visible();
    if (m_show_touch_handles) sync_touch_handles();
    mark_needs_paint();
}

void RenderTextBox::redo() {
    if (m_redo_stack.empty() || m_state.is_read_only || m_state.is_disabled) return;
    m_is_undoing = true;
    m_undo_stack.push_back({m_data.text, m_cursor_index, m_selection_anchor});
    auto state = m_redo_stack.back();
    m_redo_stack.pop_back();

    m_data.text = state.text;
    m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, state.cursor_pos);
    m_selection_anchor = SingleLineTextEditCore::clamp_utf8(m_data.text, state.selection_anchor);
    m_is_undoing = false;

    notify_changed();
    ensure_cursor_visible();
    if (m_show_touch_handles) sync_touch_handles();
    mark_needs_paint();
}

TextInputConfiguration RenderTextBox::get_text_input_configuration() const noexcept {
    TextInputConfiguration cfg = m_input_config;
    if (m_data.is_password) {
        cfg.input_type = TextInputType::VisiblePassword;
        cfg.obscure_text = !m_data.is_password_revealed;
        cfg.autocorrect = false;
        cfg.enable_suggestions = false;
    }
    return cfg;
}

TextEditingValue RenderTextBox::current_editing_value() const {
    TextEditingValue v;
    v.text = m_data.text;
    v.selection = TextSelection{static_cast<int32_t>(m_selection_anchor),
                                static_cast<int32_t>(m_cursor_index)};
    if (!m_ime_preedit.empty()) {
        v.composing = TextRange{static_cast<int32_t>(m_cursor_index),
                                static_cast<int32_t>(m_cursor_index + m_ime_preedit.size())};
    }
    return v;
}

void RenderTextBox::update_editing_value(const TextEditingValue& value) {
    if (m_state.is_read_only || m_state.is_disabled) return;
    const bool text_changed = (m_data.text != value.text);
    if (text_changed) push_undo_snapshot();
    m_data.text = value.text;
    const size_t n = m_data.text.size();
    m_selection_anchor = value.selection.is_valid()
        ? SingleLineTextEditCore::clamp_utf8(m_data.text, static_cast<size_t>(std::max<int32_t>(0, value.selection.base_offset))) : n;
    m_cursor_index = value.selection.is_valid()
        ? SingleLineTextEditCore::clamp_utf8(m_data.text, static_cast<size_t>(std::max<int32_t>(0, value.selection.extent_offset))) : n;
    m_blink_visible = true;
    m_last_blink_time = std::chrono::steady_clock::now();
    if (m_style) m_style->on_caret_activity();
    if (text_changed) notify_changed();
    if (m_show_touch_handles) sync_touch_handles();
    ensure_cursor_visible();
    mark_needs_paint();
}

void RenderTextBox::on_text_input_action(TextInputAction action) {
    if (m_state.is_disabled) return;
    if (action == TextInputAction::Next || action == TextInputAction::Previous) {
        if (Window* win = Window::active_window()) {
            win->focus_manager().focus_next(win->root_render_box(), action == TextInputAction::Previous);
        }
        return;
    }
    if (action == TextInputAction::Done || action == TextInputAction::Search ||
        action == TextInputAction::Send || action == TextInputAction::Go) {
        if (m_show_touch_handles) {
            m_show_touch_handles = false;
            m_touch_handles.hide();
        }
        if (m_data.on_submit) m_data.on_submit(m_data.text);
    }
}

Rect RenderTextBox::get_ime_cursor_rect() const {
    auto style = resolve_current_style();
    const std::string display_text = composed_display_text();
    float font_sz = style.font_size;
    float start_x = bounds().min_x + style.padding.left - m_scroll_offset_x;
    const size_t cursor = to_display_offset(m_cursor_index) + std::min(m_ime_preedit_cursor, m_ime_preedit.size());
    float cursor_x = start_x + TextMeasure::cursor_x(display_text, font_sz, cursor);
    float caret_h = font_sz + 2.0f;
    float caret_y = bounds().min_y + (bounds().height() - caret_h) * 0.5f;
    return Rect::from_xywh(cursor_x, caret_y, style.caret_width, caret_h);
}

void RenderTextBox::on_ime_preedit(const std::string& text, size_t cursor_byte_pos) {
    if (m_state.is_read_only || m_state.is_disabled) return;
    m_ime_preedit = text;
    m_ime_preedit_cursor = cursor_byte_pos;
    if (!m_ime_preedit.empty() && m_show_touch_handles) {
        m_show_touch_handles = false;
        m_touch_handles.hide();
    }
    ensure_cursor_visible();
    mark_needs_paint();
}

void RenderTextBox::apply_custom_overrides(std::optional<Color> bg,
                                std::optional<Color> border,
                                std::optional<Color> focus_border,
                                std::optional<Color> txt,
                                std::optional<Color> ph,
                                std::optional<float> h,
                                std::optional<float> radius,
                                std::optional<EdgeInsets> pad,
                                std::optional<float> font_sz) {
    m_custom_bg = bg;
    m_custom_border = border;
    m_custom_focused_border = focus_border;
    m_custom_text = txt;
    m_custom_placeholder = ph;
    m_custom_height = h;
    m_custom_radius = radius;
    m_custom_padding = pad;
    m_custom_font_size = font_sz;
}

bool RenderTextBox::tick_cursor_blink() {
    if (!m_state.is_focused) {
        if (m_blink_visible) {
            m_blink_visible = false;
            mark_needs_paint();
            return true;
        }
        return false;
    }
    auto style = resolve_current_style();
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_blink_time).count();
    if (elapsed >= style.caret_blink_ms) {
        m_blink_visible = !m_blink_visible;
        m_last_blink_time = now;
        mark_needs_paint();
        return true;
    }
    if (m_smooth_caret && !m_state.is_disabled) {
        mark_needs_paint();
        return true;
    }
    return false;
}

void RenderTextBox::update_password_mask_cache() const {
    size_t count = kernetile::text::grapheme_boundaries(m_data.text).size() - 1;
    if (m_cached_password_mask.size() != count * 3) {
        m_cached_password_mask.clear();
        m_cached_password_mask.reserve(count * 3);
        for (size_t i = 0; i < count; ++i) {
            m_cached_password_mask += "\xE2\x80\xA2";
        }
    }
}

void RenderTextBox::insert_text_internal(const std::string& str) {
    push_undo_snapshot();
    delete_selection_internal();
    m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, m_cursor_index);
    m_data.text.insert(m_cursor_index, str);
    m_cursor_index += str.length();
    m_selection_anchor = m_cursor_index;
    if (m_show_touch_handles) {
        m_show_touch_handles = false;
        m_touch_handles.hide();
    }
    notify_changed();
    ensure_cursor_visible();
    mark_needs_paint();
}

void RenderTextBox::ensure_cursor_visible() {
    auto style = resolve_current_style();
    if (m_size.x <= 1.0f) { m_scroll_offset_x = 0.0f; return; }
    float font_sz = style.font_size;
    float reveal_btn_w = (m_data.is_password && m_data.show_reveal_button) ? 22.0f : 0.0f;
    float clear_btn_w = (m_data.show_clear_button && !m_data.text.empty() && !m_data.is_read_only) ? 22.0f : 0.0f;
    float avail_w = std::max(10.0f, m_size.x - style.padding.horizontal() - reveal_btn_w - clear_btn_w);

    const auto display_text = composed_display_text();
    const size_t cursor = to_display_offset(m_cursor_index) + std::min(m_ime_preedit_cursor, m_ime_preedit.size());
    const float max_scroll = std::max(0.0f, TextMeasure::measure_width(display_text, font_sz) - avail_w + 12.0f);
    m_scroll_offset_x = std::clamp(m_scroll_offset_x, 0.0f, max_scroll);
    float cursor_rel_x = TextMeasure::cursor_x(display_text, font_sz, cursor);
    if (cursor_rel_x - m_scroll_offset_x > avail_w - 4.0f) {
        m_scroll_offset_x = cursor_rel_x - avail_w + 12.0f;
    } else if (cursor_rel_x - m_scroll_offset_x < 0.0f) {
        m_scroll_offset_x = std::max(0.0f, cursor_rel_x - 12.0f);
    }
}

void RenderTextBox::select_word_at(float click_x, std::string_view str, float font_sz) {
    size_t idx = get_char_index_at(click_x, str, font_sz);
    str = m_data.text;
    if (str.empty()) return;
    if (idx >= str.length() && idx > 0) {
        idx = prev_utf8_char_index(str, idx);
    }

    size_t start = idx;
    while (start > 0 && is_word_char(str[start - 1])) {
        start--;
    }
    size_t end = idx;
    while (end < str.length() && is_word_char(str[end])) {
        end++;
    }
    if (start == end && idx < str.length()) {
        end = next_utf8_char_index(str, idx);
    }
    m_selection_anchor = start;
    m_cursor_index = end;
}

void RenderTextBox::trigger_focus_animations(bool focused) {
    if (focused) {
        m_blink_visible = true;
        m_last_blink_time = std::chrono::steady_clock::now();
    } else {
        m_blink_visible = false;
        m_ime_preedit.clear();
        m_show_touch_handles = false;
        m_touch_handles.hide();
        m_state.is_dragging_selection = false;
        m_drag_threshold_passed = false;
        m_pending_touch_collapse = false;
        m_click_count = 0;
        m_last_click_time = {};
    }
    if (m_style) {
        m_style->on_focus_changed(focused, *this);
    }
}

TouchSelectionHandlesState RenderTextBox::query_touch_handles_state() const {
    TouchSelectionHandlesState st;
    if (!m_show_touch_handles || !m_state.is_focused || m_state.is_disabled ||
        !m_ime_preedit.empty() || m_data.text.empty()) {
        return st;
    }
    Window* win = Window::active_window();
    if (!win) return st;

    auto style = resolve_current_style();
    float reveal_btn_w = (m_data.is_password && m_data.show_reveal_button) ? 22.0f : 0.0f;
    float clear_btn_w = (m_data.show_clear_button && !m_data.text.empty() && !m_data.is_read_only) ? 22.0f : 0.0f;
    Rect content_rect = Rect::from_xywh(
        bounds().min_x + style.padding.left,
        bounds().min_y + style.padding.top,
        std::max(0.0f, bounds().width() - style.padding.horizontal() - reveal_btn_w - clear_btn_w),
        std::max(0.0f, bounds().height() - style.padding.vertical())
    );
    const std::string_view display_text = get_display_text();
    const float font_sz = style.font_size;
    const float line_h = TextMeasure::measure(display_text, font_sz).y;
    const float sel_h = std::min(content_rect.height(), std::max(line_h + 2.0f, font_sz + 4.0f));
    const float sel_y = content_rect.min_y + (content_rect.height() - sel_h) * 0.5f;
    const float start_x = content_rect.min_x - m_scroll_offset_x;

    const Vec2 g = global_offset();
    const float tb = win->titlebar_height();
    auto to_win = [&](PointF lp) -> PointF {
        return PointF{g.x + lp.x, g.y + lp.y + tb};
    };
    auto in_view = [&](float lx, float ly) -> bool {
        return lx >= content_rect.min_x - 2.0f && lx <= content_rect.max_x + 2.0f &&
               is_local_point_visible_in_ancestors(this, PointF{lx, ly});
    };

    st.active = true;
    st.has_selection = has_selection();
    if (st.has_selection) {
        const float x1 = start_x + TextMeasure::cursor_x(display_text, font_sz, to_display_offset(selection_start()));
        const float x2 = start_x + TextMeasure::cursor_x(display_text, font_sz, to_display_offset(selection_end()));
        const float bot_y = std::max(sel_y + sel_h, bounds().max_y - 2.0f);
        st.start_top = to_win(PointF{x1, sel_y});
        st.start_bottom = to_win(PointF{x1, bot_y});
        st.end_top = to_win(PointF{x2, sel_y});
        st.end_bottom = to_win(PointF{x2, bot_y});
        st.show_start = in_view(x1, bot_y);
        st.show_end = in_view(x2, bot_y);
    } else {
        const float cx = start_x + TextMeasure::cursor_x(display_text, font_sz, to_display_offset(m_cursor_index));
        const float bot_y = std::max(sel_y + sel_h, bounds().max_y - 2.0f);
        st.caret_top = to_win(PointF{cx, sel_y});
        st.caret_bottom = to_win(PointF{cx, bot_y});
        st.show_caret = in_view(cx, bot_y);
    }
    return st;
}

void RenderTextBox::sync_touch_handles() {
    const bool should_show = m_show_touch_handles && m_state.is_focused && !m_state.is_disabled &&
                             m_ime_preedit.empty() && !m_data.text.empty();
    if (!should_show) {
        m_touch_handles.hide();
        return;
    }
    m_touch_handles.ensure_shown(
        [this]() { return query_touch_handles_state(); },
        [this](TouchHandleKind kind, PointF) {
            m_pending_touch_collapse = false;
            m_state.is_dragging_selection = false;
            m_click_count = 0;
            if (kind == TouchHandleKind::Start) {
                m_handle_fixed_index = selection_end();
            } else if (kind == TouchHandleKind::End) {
                m_handle_fixed_index = selection_start();
            } else {
                m_handle_fixed_index = m_cursor_index;
            }
        },
        [this](TouchHandleKind kind, PointF win_pos) {
            if (m_state.is_disabled) return;
            auto style = resolve_current_style();
            const Vec2 g = global_offset();
            const float local_x = win_pos.x - g.x;
            const float start_x = style.padding.left - m_scroll_offset_x;
            const float click_x = local_x - start_x;
            const size_t idx = get_char_index_at(click_x, get_display_text(), style.font_size);
            if (kind == TouchHandleKind::Caret) {
                m_cursor_index = idx;
                m_selection_anchor = idx;
            } else if (idx != m_handle_fixed_index) {
                m_selection_anchor = m_handle_fixed_index;
                m_cursor_index = idx;
            }
            m_blink_visible = true;
            m_last_blink_time = std::chrono::steady_clock::now();
            ensure_cursor_visible();
            mark_needs_paint();
        },
        [this](TouchHandleKind) {
            mark_needs_paint();
        });
}

void RenderTextBox::open_context_menu(Vec2 client_pos, bool is_touch) {
    m_click_count = 0;
    m_last_click_time = {};
    if (is_touch && has_selection()) {
        m_show_touch_handles = true;
        sync_touch_handles();
    }
    const bool allow_copy_secret = (!m_data.is_password || m_data.is_password_revealed);
    TextContextMenuActions actions;
    actions.owner_alive = alive_token();
    actions.can_undo = can_undo() && !m_state.is_read_only;
    actions.can_redo = can_redo() && !m_state.is_read_only;
    actions.can_cut = has_selection() && !m_state.is_read_only && allow_copy_secret;
    actions.can_copy = has_selection() && allow_copy_secret;
    actions.can_paste = !m_state.is_read_only && !Clipboard::get_text().empty();
    actions.can_delete = has_selection() && !m_state.is_read_only;
    actions.can_select_all = !m_data.text.empty();
    actions.on_undo = [this]() { undo(); };
    actions.on_redo = [this]() { redo(); };
    actions.on_cut = [this]() {
        if (has_selection() && !m_state.is_read_only) {
            push_undo_snapshot();
            Clipboard::set_text(selected_text());
            delete_selection_internal();
            notify_changed();
            ensure_cursor_visible();
            sync_touch_handles();
            mark_needs_paint();
        }
    };
    actions.on_copy = [this]() {
        if (has_selection()) Clipboard::set_text(selected_text());
    };
    actions.on_paste = [this]() {
        if (!m_state.is_read_only) {
            std::string clip = Clipboard::get_text();
            std::string filtered;
            for (char c : clip) {
                if (c != '\r' && c != '\n') filtered += c;
            }
            if (!filtered.empty()) insert_text_internal(filtered);
        }
    };
    actions.on_delete = [this]() {
        if (has_selection() && !m_state.is_read_only) {
            push_undo_snapshot();
            delete_selection_internal();
            notify_changed();
            ensure_cursor_visible();
            sync_touch_handles();
            mark_needs_paint();
        }
    };
    actions.on_select_all = [this, client_pos, is_touch]() {
        select_all();
        // Telegram 风格：移动端点击“全选”后直接刷新弹出菜单（此时剪切/复制/删除全部可用），无需再次长按
        if (is_touch && has_selection()) {
            m_show_touch_handles = true;
            sync_touch_handles();
            open_context_menu(client_pos, true);
        }
    };
    Vec2 menu_pos = client_pos;
    if (is_touch) {
        const Vec2 g = global_offset();
        const float handles_clear_y = g.y + bounds().max_y + 26.0f;
        menu_pos.y = std::max(menu_pos.y, handles_clear_y);
    }
    m_context_popup.close();
    auto alive = alive_token();
    Window* win = Window::active_window();
    uint64_t overlay_id = show_winui_text_context_menu(menu_pos, actions, [this, alive]() {
        if (alive.expired()) return;
        m_context_popup.reset_tracking();
    });
    if (overlay_id != 0 && win) {
        m_context_popup.attach_external(win, overlay_id);
    }
}

bool RenderTextBox::accept_next_word() {
    if (m_ghost_suffix.empty()) return false;
    size_t pos = 0;
    const size_t n = m_ghost_suffix.size();
    while (pos < n && m_ghost_suffix[pos] == ' ') ++pos;
    while (pos < n && m_ghost_suffix[pos] != ' ') ++pos;
    if (pos < n && m_ghost_suffix[pos] == ' ') ++pos;
    std::string next_text = m_data.text + m_ghost_suffix.substr(0, pos);
    set_text(next_text);
    set_cursor_index(next_text.size());
    m_ghost_dismissed = false;
    recompute_ghost();
    if (m_data.on_change) m_data.on_change(next_text);
    if (m_on_ghost_accepted) m_on_ghost_accepted(next_text);
    return true;
}

bool RenderTextBox::accept_ghost() {
    if (m_ghost_suffix.empty()) return false;
    std::string next_text = m_data.text + m_ghost_suffix;
    set_text(next_text);
    set_cursor_index(next_text.size());
    m_ghost_dismissed = false;
    recompute_ghost();
    if (m_data.on_change) m_data.on_change(next_text);
    if (m_on_ghost_accepted) m_on_ghost_accepted(next_text);
    return true;
}

void RenderTextBox::recompute_ghost() {
    if (m_ghost_suggestions.empty() && !m_ghost_predictor) return;
    auto starts_with_icase = [](const std::string& full, const std::string& prefix) -> bool {
        if (prefix.empty() || full.size() <= prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            unsigned char a = static_cast<unsigned char>(full[i]);
            unsigned char b = static_cast<unsigned char>(prefix[i]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) return false;
        }
        return true;
    };
    std::string next_ghost;
    if (!m_ghost_dismissed && !m_data.text.empty()) {
        if (m_ghost_predictor) {
            std::string pred = m_ghost_predictor(m_data.text);
            if (starts_with_icase(pred, m_data.text)) {
                next_ghost = pred.substr(m_data.text.size());
            } else if (!pred.empty() && pred != m_data.text) {
                next_ghost = std::move(pred);
            }
        }
        if (next_ghost.empty()) {
            for (const auto& s : m_ghost_suggestions) {
                if (starts_with_icase(s, m_data.text)) {
                    next_ghost = s.substr(m_data.text.size());
                    break;
                }
            }
        }
    }
    set_ghost_suffix(std::move(next_ghost));
}

} // namespace ktui
