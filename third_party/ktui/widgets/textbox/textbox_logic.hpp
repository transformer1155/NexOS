#pragma once

// From Uiverse.io by WhiteNervosa - https://uiverse.io/WhiteNervosa/bad-mole-33
// MIT License, Copyright (c) WhiteNervosa (WhiteNervosa)

#include "textbox_data.hpp"
#include "textbox_style.hpp"
#include <ktui/tree/popup_handle.hpp>
#include <ktui/tree/render_box.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/presentation/text_measure.hpp>
#include <ktui/event/event_types.hpp>
#include <ktui/event/text_input_client.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>
#include <ktui/theme/theme_scope.hpp>
#include <ktui/pal/clipboard.hpp>
#include <ktui/widgets/common/text_context_menu.hpp>
#include <ktui/widgets/common/text_edit_core.hpp>
#include <ktui/widgets/common/touch_selection_handles.hpp>
#include <ktui/widgets/widget.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace ktui {

// 桌面级紧凑单行文本框渲染盒 (RenderTextBox - Pure Logic Layer)
class RenderTextBox : public RenderBox, public ITextInputClient, public StyleHost {
public:
    RenderTextBox() noexcept
        : m_style(StyleRegistry::create<ITextBoxStyle, FluentTextBoxStyle>()) {
        is_focusable = true;
        cursor_shape = CursorShape::IBeam;
        setup_behavior();
    }

    ~RenderTextBox() override {
        invalidate_alive_token();
        m_context_popup.close();
        m_touch_handles.hide();
    }

    // StyleHost 接口实现
    void request_paint() override { mark_needs_paint(); }
    void request_layout() override { mark_needs_layout(); }

    void set_style(std::unique_ptr<ITextBoxStyle> style) {
        m_style = style ? std::move(style) : StyleRegistry::create<ITextBoxStyle, FluentTextBoxStyle>();
        mark_needs_layout();
        mark_needs_paint();
    }

    [[nodiscard]] ITextBoxStyle* style() const noexcept { return m_style.get(); }

    void on_unmounted() override {
        m_context_popup.close();
        m_touch_handles.hide();
        RenderBox::on_unmounted();
    }

    bool hit_test_touch(HitTestResult& result, PointF local_position) override {
        if (!touch::expand_hit_rect(bounds()).contains(local_position)) {
            return false;
        }
        result.add(this, local_position);
        return true;
    }

    InputMessageResult handle_input_message(const InputMessage& msg) override;

    // 向后兼容历史接口 (Legacy Setter)
    void set_properties(std::string text, std::string placeholder,
                        float h, float radius, EdgeInsets pad,
                        Color bg, Color border_normal, Color border_focus,
                        Color txt_col, Color ph_col, float font_sz,
                        Fn<void(const std::string&)> on_ch,
                        Fn<void(const std::string&)> on_sub);

    // ==================== 数据与状态读写 ====================

    [[nodiscard]] const TextBoxData& data() const noexcept { return m_data; }
    [[nodiscard]] const TextBoxInteractiveState& state() const noexcept { return m_state; }
    [[nodiscard]] ITextInputClient* as_text_input_client() noexcept override { return this; }

    [[nodiscard]] const std::string& text() const noexcept { return m_data.text; }

    [[nodiscard]] bool is_focus_disabled() const noexcept override {
        return m_state.is_disabled;
    }

    void describe_semantics(SemanticInfo& out) const override;

    bool perform_a11y_action(const A11yAction& action) override;
    void set_text(std::string text, bool notify = false);

    void set_input_focused(bool focused) {
        if (m_state.is_focused != focused) {
            m_state.is_focused = focused;
            trigger_focus_animations(focused);
            mark_needs_paint();
        }
    }

    void append_chars(const std::string& str) {
        if (str.empty()) return;
        m_cursor_index = m_data.text.size();
        m_selection_anchor = m_cursor_index;
        insert_text_internal(str);
    }

    [[nodiscard]] bool can_undo() const noexcept {
        return !m_undo_stack.empty();
    }

    [[nodiscard]] bool can_redo() const noexcept {
        return !m_redo_stack.empty();
    }

    [[nodiscard]] bool is_cursor_blink_visible() const noexcept {
        return m_state.is_focused && m_blink_visible;
    }

    [[nodiscard]] std::pair<size_t, size_t> find_word_boundaries(size_t index) const;

    [[nodiscard]] const std::string& placeholder() const noexcept { return m_data.placeholder; }
    void set_placeholder(std::string ph) {
        if (m_data.placeholder != ph) {
            m_data.placeholder = std::move(ph);
            mark_needs_paint();
        }
    }

    [[nodiscard]] size_t cursor_index() const noexcept { return m_cursor_index; }
    void set_cursor_index(size_t idx) noexcept {
        m_cursor_index = std::min(idx, m_data.text.length());
        m_selection_anchor = m_cursor_index;
        ensure_cursor_visible();
        mark_needs_paint();
    }

    [[nodiscard]] bool disabled() const noexcept { return m_state.is_disabled; }
    void set_disabled(bool disabled);

    [[nodiscard]] bool is_read_only() const noexcept { return m_state.is_read_only; }
    void set_read_only(bool ro) noexcept {
        m_state.is_read_only = ro;
        m_data.is_read_only = ro;
        mark_needs_paint();
    }

    [[nodiscard]] bool is_password() const noexcept { return m_data.is_password; }
    void set_is_password(bool pass) noexcept {
        m_data.is_password = pass;
        mark_needs_paint();
    }

    [[nodiscard]] bool is_password_revealed() const noexcept { return m_data.is_password_revealed; }
    void set_password_revealed(bool revealed) noexcept {
        m_data.is_password_revealed = revealed;
        mark_needs_paint();
    }

    // ==================== 选区 (Selection) 管理 ====================

    [[nodiscard]] bool has_selection() const noexcept {
        return m_selection_anchor != m_cursor_index;
    }

    [[nodiscard]] size_t selection_start() const noexcept {
        return std::min(m_selection_anchor, m_cursor_index);
    }

    [[nodiscard]] size_t selection_end() const noexcept {
        return std::max(m_selection_anchor, m_cursor_index);
    }

    void select_all() noexcept {
        m_selection_anchor = 0;
        m_cursor_index = m_data.text.length();
        ensure_cursor_visible();
        mark_needs_paint();
    }

    void clear_selection() noexcept {
        m_selection_anchor = m_cursor_index;
        mark_needs_paint();
    }

    [[nodiscard]] std::string selected_text() const {
        if (!has_selection()) return "";
        size_t s = selection_start();
        size_t len = selection_end() - s;
        return m_data.text.substr(s, len);
    }

    // ==================== 撤销 / 重做 (Undo / Redo) 栈 ====================

    void undo();

    void redo();

    // ==================== 样式解析辅助 ====================

    [[nodiscard]] ResolvedTextBoxStyle resolve_current_style() const {
        const Theme& theme = ThemeContext::current();
        return TextBoxStyleResolver::resolve(
            m_data, m_state, theme,
            m_custom_bg, m_custom_border, m_custom_focused_border,
            m_custom_text, m_custom_placeholder,
            m_custom_height, m_custom_radius, m_custom_padding, m_custom_font_size
        );
    }

    // ==================== 布局度量 (Layout & Measure) ====================

    void perform_layout() override {
        const Theme& theme = ThemeContext::current();
        auto resolved = resolve_current_style();
        if (m_style) {
            m_size = m_style->measure(m_data, m_state, resolved, m_preferred_width, m_constraints, theme);
        } else {
            m_size = m_constraints.constrain(Vec2{m_preferred_width, resolved.height});
        }
        ensure_cursor_visible();
    }

    // ==================== 绘制管线 (Painting Pipeline) ====================

    void paint(PaintContext& context) override;

    // ==================== ITextInputClient 接口实现 (IME 支持) ====================

    [[nodiscard]] TextInputConfiguration get_text_input_configuration() const noexcept override;

    void set_text_input_configuration(TextInputConfiguration cfg) noexcept {
        m_input_config = cfg;
    }

    [[nodiscard]] TextEditingValue current_editing_value() const override;

    void update_editing_value(const TextEditingValue& value) override;

    void on_text_input_action(TextInputAction action) override;

    [[nodiscard]] float scroll_offset_x() const noexcept { return m_scroll_offset_x; }

    [[nodiscard]] float compute_max_scroll_x() const {
        if (m_size.x <= 1.0f) return 0.0f;
        auto style = resolve_current_style();
        const float reveal_btn_w = (m_data.is_password && m_data.show_reveal_button) ? 22.0f : 0.0f;
        const float clear_btn_w = (m_data.show_clear_button && !m_data.text.empty() && !m_data.is_read_only) ? 22.0f : 0.0f;
        const float avail_w = std::max(10.0f, m_size.x - style.padding.horizontal() - reveal_btn_w - clear_btn_w);
        const std::string display_text = composed_display_text();
        return std::max(0.0f, TextMeasure::measure_width(display_text, style.font_size) - avail_w + 12.0f);
    }

    [[nodiscard]] Rect get_ime_cursor_rect() const override;

    void on_ime_preedit(const std::string& text, size_t cursor_byte_pos) override;

    void on_ime_commit(const std::string& utf8_text) override {
        if (m_state.is_read_only || m_state.is_disabled || utf8_text.empty()) return;
        m_ime_preedit.clear();
        m_ime_preedit_cursor = 0;
        insert_text_internal(utf8_text);
    }

    // 外部或测试按键处理注入 (完整支持选区、快捷键、撤销、Shift导航)
    KeyEventResult handle_text_key(const KeyEvent& ev);

    void apply_custom_overrides(std::optional<Color> bg,
                                std::optional<Color> border,
                                std::optional<Color> focus_border,
                                std::optional<Color> txt,
                                std::optional<Color> ph,
                                std::optional<float> h,
                                std::optional<float> radius,
                                std::optional<EdgeInsets> pad,
                                std::optional<float> font_sz);

private:
    void setup_behavior();

    bool tick_cursor_blink() override;

    [[nodiscard]] uint32_t time_until_next_blink_ms() const noexcept override {
        if (!m_state.is_focused) return 0;
        if (m_smooth_caret && !m_state.is_disabled) return 16u;
        auto style = resolve_current_style();
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_blink_time).count();
        if (elapsed >= style.caret_blink_ms) return 0;
        return static_cast<uint32_t>(style.caret_blink_ms - elapsed);
    }

    void update_blink_state(uint32_t /*blink_rate_ms*/) {
        tick_cursor_blink();
    }

    [[nodiscard]] std::string_view get_display_text() const {
        if (m_data.is_password && !m_data.is_password_revealed) {
            update_password_mask_cache();
            return m_cached_password_mask;
        }
        return m_data.text;
    }

    size_t to_display_offset(size_t offset) const {
        if (!m_data.is_password || m_data.is_password_revealed) return offset;
        const auto stops = kernetile::text::grapheme_boundaries(m_data.text);
        return 3 * (std::upper_bound(stops.begin(), stops.end(), offset) - stops.begin() - 1);
    }

    std::string composed_display_text() const {
        std::string result(get_display_text());
        result.insert(std::min(to_display_offset(m_cursor_index), result.size()), m_ime_preedit);
        return result;
    }

    void update_password_mask_cache() const;

    void insert_text_internal(const std::string& str);

    void delete_selection_internal() {
        if (!has_selection()) return;
        size_t s = selection_start();
        size_t len = selection_end() - s;
        m_data.text.erase(s, len);
        m_cursor_index = s;
        m_selection_anchor = s;
    }

    void push_undo_snapshot() {
        if (m_is_undoing) return;
        m_undo_stack.push_back({m_data.text, m_cursor_index, m_selection_anchor});
        m_redo_stack.clear();
        if (m_undo_stack.size() > 100) {
            m_undo_stack.erase(m_undo_stack.begin());
        }
    }

    void notify_changed() {
        if (!m_ghost_suggestions.empty() || m_ghost_predictor) {
            m_ghost_dismissed = false;
            recompute_ghost();
        }
        if (m_data.on_change) {
            m_data.on_change(m_data.text);
        }
    }

    void ensure_cursor_visible();

    void select_word_at(float click_x, std::string_view str, float font_sz);

    [[nodiscard]] size_t get_char_index_at(float x, std::string_view str, float font_sz) const {
        const auto offset = TextMeasure::hit_test_cursor(str, font_sz, x);
        if (!m_data.is_password || m_data.is_password_revealed) return offset;
        const auto stops = kernetile::text::grapheme_boundaries(m_data.text);
        return stops[std::min(offset / 3, stops.size() - 1)];
    }

    static bool is_word_char(char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    }

    static size_t prev_utf8_char_index(std::string_view str, size_t index) {
        const auto stops = kernetile::text::grapheme_boundaries(str);
        const auto stop = std::lower_bound(stops.begin(), stops.end(), index);
        return stop == stops.begin() ? 0 : *std::prev(stop);
    }

    static size_t next_utf8_char_index(std::string_view str, size_t index) {
        const auto stops = kernetile::text::grapheme_boundaries(str);
        const auto stop = std::upper_bound(stops.begin(), stops.end(), index);
        return stop == stops.end() ? str.size() : *stop;
    }

    mutable std::string m_cached_password_mask{};
    TextBoxData m_data;
    TextBoxInteractiveState m_state;

    // 状态与测量
    size_t m_cursor_index{0};
    size_t m_selection_anchor{0};
    std::string m_ime_preedit{""};
    size_t m_ime_preedit_cursor{0};
    float m_scroll_offset_x{0.0f};

    std::chrono::steady_clock::time_point m_last_blink_time;
    bool m_blink_visible{true};

    std::chrono::steady_clock::time_point m_last_click_time{};
    PointF m_last_click_pos{0.0f, 0.0f};
    int m_click_count{0};
    PointF m_drag_start_local{0.0f, 0.0f};
    bool m_drag_threshold_passed{false};

    std::vector<TextBoxUndoState> m_undo_stack;
    std::vector<TextBoxUndoState> m_redo_stack;
    bool m_is_undoing{false};

    void trigger_focus_animations(bool focused);

    // 自定义覆盖属性
    std::optional<Color> m_custom_bg;
    std::optional<Color> m_custom_border;
    std::optional<Color> m_custom_focused_border;
    std::optional<Color> m_custom_text;
    std::optional<Color> m_custom_placeholder;
    std::optional<float> m_custom_height;
    std::optional<float> m_custom_radius;

    [[nodiscard]] TouchSelectionHandlesState query_touch_handles_state() const;

    void sync_touch_handles();

    void open_context_menu(Vec2 client_pos, bool is_touch);

    bool m_pending_touch_collapse{false};
    size_t m_pending_touch_collapse_index{0};
    bool m_show_touch_handles{false};
    size_t m_handle_fixed_index{0};
    TouchSelectionHandleController m_touch_handles;
    PopupHandle m_context_popup;
    std::optional<EdgeInsets> m_custom_padding;
    std::optional<float> m_custom_font_size;

public:
    void set_custom_background(Color c) { m_custom_bg = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_border_color(Color c) { m_custom_border = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_focused_border_color(Color c) { m_custom_focused_border = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_text_color(Color c) { m_custom_text = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_placeholder_color(Color c) { m_custom_placeholder = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_height(float h) { m_custom_height = (h > 0.0f) ? std::optional<float>(h) : std::nullopt; mark_needs_layout(); }
    void set_custom_corner_radius(float r) { m_custom_radius = (r > 0.0f) ? std::optional<float>(r) : std::nullopt; mark_needs_paint(); }
    void set_custom_padding(EdgeInsets pad) { m_custom_padding = (pad.left >= 0.0f) ? std::optional<EdgeInsets>(pad) : std::nullopt; mark_needs_layout(); }
    void set_custom_font_size(float fs) { m_custom_font_size = (fs > 0.0f) ? std::optional<float>(fs) : std::nullopt; mark_needs_layout(); }
    void set_show_reveal_button(bool show) { m_data.show_reveal_button = show; mark_needs_paint(); }
    void set_show_clear_button(bool show) { m_data.show_clear_button = show; mark_needs_paint(); }
    void set_on_change(Fn<void(const std::string&)> cb) { m_data.on_change = std::move(cb); }
    void set_preferred_width(float w) { m_preferred_width = std::max(40.0f, w); mark_needs_layout(); }
    void set_ghost_suffix(std::string suffix) { if (m_ghost_suffix != suffix) { m_ghost_suffix = std::move(suffix); mark_needs_paint(); } }
    void set_ghost_badge(std::string badge) { if (m_ghost_badge != badge) { m_ghost_badge = std::move(badge); mark_needs_paint(); } }
    [[nodiscard]] const std::string& ghost_suffix() const noexcept { return m_ghost_suffix; }

    void set_ghost_suggestions(std::vector<std::string> suggestions) {
        m_ghost_suggestions = std::move(suggestions);
        if (!m_ghost_suggestions.empty() && m_ghost_badge.empty()) {
            m_ghost_badge = FrameworkStrings::current().ghost_tab_badge;
        }
        m_ghost_dismissed = false;
        recompute_ghost();
    }
    void set_ghost_predictor(Fn<std::string(const std::string&)> predictor) {
        m_ghost_predictor = std::move(predictor);
        if (m_ghost_predictor && m_ghost_badge.empty()) {
            m_ghost_badge = FrameworkStrings::current().ghost_tab_badge;
        }
        m_ghost_dismissed = false;
        recompute_ghost();
    }
    void set_on_ghost_accepted(Fn<void(const std::string&)> cb) { m_on_ghost_accepted = std::move(cb); }

    bool accept_next_word();

    bool accept_ghost();

    void dismiss_ghost() {
        if (!m_ghost_suffix.empty()) {
            m_ghost_dismissed = true;
            set_ghost_suffix("");
        }
    }

    void recompute_ghost();
    void set_status_dot(bool show, Color color = Color{0.10f, 0.72f, 0.45f, 1.0f}) {
        m_show_status_dot = show;
        m_status_dot_color = color;
        mark_needs_paint();
    }
    void set_key_intercept(Fn<KeyEventResult(const KeyEvent&)> cb) { m_key_intercept = std::move(cb); }
    void set_touch_tap_exclude_predicate(Fn<bool(const PointerEvent&)> fn) {
        m_touch_tap_exclude_predicate = std::move(fn);
    }
    void set_borderless_inline(bool v) { if (m_borderless_inline != v) { m_borderless_inline = v; mark_needs_paint(); } }
    void set_smooth_caret(bool enabled) noexcept {
        if (m_smooth_caret != enabled) {
            m_smooth_caret = enabled;
            if (!enabled && m_style) m_style->on_reset_caret();
            mark_needs_paint();
        }
    }
    void set_inset_shadow(bool enabled) noexcept {
        if (m_inset_shadow != enabled) {
            m_inset_shadow = enabled;
            mark_needs_paint();
        }
    }
    void jump_caret_to(size_t index) noexcept {
        m_cursor_index = SingleLineTextEditCore::clamp_utf8(m_data.text, index);
        m_selection_anchor = m_cursor_index;
        m_state.is_focused = true;
        m_blink_visible = true;
        if (m_style) m_style->on_caret_activity();
        ensure_cursor_visible();
        mark_needs_paint();
    }

private:
    bool m_borderless_inline{false};
    bool m_smooth_caret{true};
    bool m_inset_shadow{false};
    float m_preferred_width{120.0f};
    std::string m_ghost_suffix;
    std::string m_ghost_badge;
    std::vector<std::string> m_ghost_suggestions;
    Fn<std::string(const std::string&)> m_ghost_predictor;
    Fn<void(const std::string&)> m_on_ghost_accepted;
    bool m_ghost_dismissed{false};
    bool m_ghost_touch_swiping{false};
    bool m_ghost_touch_accepted{false};
    float m_ghost_touch_start_x{0.0f};
    float m_ghost_touch_start_y{0.0f};
    bool m_show_status_dot{false};
    Color m_status_dot_color{0.10f, 0.72f, 0.45f, 1.0f};
    LongPressGestureRecognizer m_touch_long_press;
    TapGestureRecognizer m_touch_tap{nullptr};
    HorizontalDragGestureRecognizer m_text_scroll_drag{nullptr};
    bool m_arena_tap_active{false};
    size_t m_lp_anchor_start{0};
    size_t m_lp_anchor_end{0};
    bool m_lp_dragging{false};
    bool m_lp_moved{false};
    TextInputConfiguration m_input_config{};
    Fn<bool(const PointerEvent&)> m_touch_tap_exclude_predicate;
    Fn<KeyEventResult(const KeyEvent&)> m_key_intercept;
    std::unique_ptr<ITextBoxStyle> m_style;
};

} // namespace ktui

namespace ktui {

class TextBoxWidget;

struct TextBoxProps {
    std::string text{""};
    std::string placeholder{""};

    float height{0.0f};
    float corner_radius{-1.0f};
    EdgeInsets padding{EdgeInsets(-1.0f, -1.0f)};
    Color background_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color border_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color focused_border_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color text_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color placeholder_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    float font_size{0.0f};

    bool is_password{false};
    bool is_read_only{false};
    bool disabled{false};
    bool show_reveal_button{false};
    bool show_clear_button{false};
    bool smooth_caret{true};
    bool inset_shadow{false};

    Fn<void(const std::string&)> on_change{nullptr};
    Fn<void(const std::string&)> on_submit{nullptr};

    std::vector<std::string> ghost_suggestions{};
    Fn<std::string(const std::string&)> ghost_predictor{nullptr};
    Fn<void(const std::string&)> on_ghost_accepted{nullptr};
    std::function<std::unique_ptr<ITextBoxStyle>()> style_factory;
    uintptr_t style_tag{0};
};

// SwiftUI / Flutter 风格流式链式单行文本框 (TextBox)
class TextBox : public FluentMixin<TextBox, RenderTextBox> {
public:
    TextBox() = default;
    explicit TextBox(std::string text) { m_props.text = std::move(text); }

    KTUI_FLUENT_PROP(TextBox, m_props.text, text, std::string) ///< 显示或编辑的文本内容
    KTUI_FLUENT_PROP(TextBox, m_props.placeholder, placeholder, std::string) ///< 输入为空时显示的占位提示文本
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.height, height, float) ///< 显式高度（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.corner_radius, corner_radius, float) ///< 统一圆角半径（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.background_color, background_color, Color) ///< 背景填充颜色
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.border_color, border_color, Color) ///< 边框颜色
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.focused_border_color, focused_border_color, Color) ///< 获得键盘焦点时的边框高亮色
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.text_color, text_color, Color) ///< 文字前景色
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.placeholder_color, placeholder_color, Color) ///< 占位提示文本颜色
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.font_size, font_size, float) ///< 文本字号（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.is_password, is_password, bool) ///< 是否以密码掩码圆点隐藏输入字符
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.is_read_only, is_read_only, bool) ///< 是否设为只读（禁止编辑但可选中复制）
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.is_read_only, read_only, bool) ///< 是否设为只读状态
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.disabled, disabled, bool) ///< 是否禁用控件（禁用后不响应输入并降低对比度）
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.show_reveal_button, show_reveal_button, bool) ///< 密码模式下是否显示查看明文按钮
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.show_clear_button, show_clear_button, bool) ///< 非空时是否在右侧显示一键清空 (×) 按钮
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.smooth_caret, smooth_caret, bool) ///< 是否启用二阶弹簧平滑移动输入光标
    KTUI_FLUENT_PROP_NOEXCEPT(TextBox, m_props.inset_shadow, inset_shadow, bool) ///< 是否启用凹槽内阴影质感
    KTUI_FLUENT_PROP(TextBox, m_props.on_change, on_change, Fn<void(const std::string&)>) ///< 值或选中状态发生变化时触发的回调
    KTUI_FLUENT_PROP(TextBox, m_props.on_submit, on_submit, Fn<void(const std::string&)>) ///< 按下回车键提交输入时触发的回调
    KTUI_FLUENT_PROP(TextBox, m_props.ghost_suggestions, ghost_suggestions, std::vector<std::string>) ///< 预设的行内幽灵补全候选词列表
    KTUI_FLUENT_PROP(TextBox, m_props.ghost_predictor, ghost_predictor, Fn<std::string(const std::string&)>) ///< 根据当前输入返回幽灵补全建议的预测函数
    KTUI_FLUENT_PROP(TextBox, m_props.on_ghost_accepted, on_ghost_accepted, Fn<void(const std::string&)>) ///< 按 Tab 采纳行内幽灵补全文本时的回调

    TextBox& padding(EdgeInsets pad) & noexcept { m_props.padding = pad; return *this; } ///< 设置内边距（支持单值、双值及四边）
    TextBox&& padding(EdgeInsets pad) && noexcept { m_props.padding = pad; return std::move(*this); }
    TextBox& padding(float all) & noexcept { m_props.padding = EdgeInsets(all); return *this; } ///< 设置内边距（支持单值、双值及四边）
    TextBox&& padding(float all) && noexcept { m_props.padding = EdgeInsets(all); return std::move(*this); }
    TextBox& padding(float v, float h) & noexcept { m_props.padding = EdgeInsets(v, h); return *this; } ///< 设置内边距（支持单值、双值及四边）
    TextBox&& padding(float v, float h) && noexcept { m_props.padding = EdgeInsets(v, h); return std::move(*this); }

    // 方式 1: 按样式类型直接替换 (例如 TextBox().style<MaterialTextBoxStyle>())
    template<typename StyleT>
        requires std::derived_from<StyleT, ITextBoxStyle>
    TextBox& style() & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        m_props.style_factory = []() -> std::unique_ptr<ITextBoxStyle> {
            return std::make_unique<StyleT>();
        };
        m_props.style_tag = style_type_tag<StyleT>();
        return *this;
    }

    template<typename StyleT>
        requires std::derived_from<StyleT, ITextBoxStyle>
    TextBox&& style() && {
        return std::move(style<StyleT>());
    }

    // 方式 2: 传入带参数的自定义样式原型对象
    template<typename StyleT>
        requires std::derived_from<std::decay_t<StyleT>, ITextBoxStyle>
    TextBox& style(StyleT&& proto) & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        auto shared_proto = std::make_shared<std::decay_t<StyleT>>(std::forward<StyleT>(proto));
        m_props.style_factory = [shared_proto]() -> std::unique_ptr<ITextBoxStyle> {
            return shared_proto->clone();
        };
        m_props.style_tag = next_instance_style_tag();
        return *this;
    }

    template<typename StyleT>
        requires std::derived_from<std::decay_t<StyleT>, ITextBoxStyle>
    TextBox&& style(StyleT&& proto) && {
        return std::move(style(std::forward<StyleT>(proto)));
    }

    operator WidgetPtr() const&;
    operator WidgetPtr() &&;

private:
    template<typename T>
    static uintptr_t style_type_tag() noexcept {
        static const char s_anchor = 0;
        return reinterpret_cast<uintptr_t>(&s_anchor);
    }

    static uintptr_t next_instance_style_tag() noexcept {
        static std::atomic<uintptr_t> s_counter{1};
        return (s_counter.fetch_add(1, std::memory_order_relaxed) << 1) | 1u;
    }

    TextBoxProps m_props;
};

inline void ktui_bind_two_way(const std::shared_ptr<RenderTextBox>& node, Property<std::string>& prop, BindingGroup& bg) {
    auto guard = std::make_shared<bool>(false);
    node->set_text(prop.get());
    std::weak_ptr<RenderTextBox> weak = node;
    bg.subscribe(prop, [weak, guard](const std::string& v) {
        if (!*guard) {
            if (auto n = weak.lock()) n->set_text(v);
        }
    });
    auto prev = node->data().on_change;
    Property<std::string>* p = &prop;
    auto alive = prop.alive_token();
    node->set_on_change([prev = std::move(prev), p, guard, alive](const std::string& val) {
        *guard = true;
        if (auto ag = alive.lock(); ag && *ag) { p->set(val); }
        if (prev) prev(val);
        *guard = false;
    });
}

// TextBoxWidget 声明式包装组件
class TextBoxWidget : public Widget {
public:
    explicit TextBoxWidget(const TextBoxProps& desc) : m_desc(desc) {}
    explicit TextBoxWidget(TextBoxProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~TextBoxWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderTextBox>();
        apply_style_to_node(node);
        apply_desc_to_node(node);
        apply_bindings(node);
        return node;
    }

    void update_render_node(std::shared_ptr<RenderBox> node) override {
        if (auto box = std::static_pointer_cast<RenderTextBox>(node)) {
            apply_style_to_node(box);
            apply_desc_to_node(box);
        }
        apply_bindings(node);
    }

    [[nodiscard]] const TextBoxProps& desc() const noexcept { return m_desc; }

private:
    void apply_style_to_node(const std::shared_ptr<RenderTextBox>& node) {
        if (m_desc.style_factory && m_desc.style_tag != m_applied_style_tag) {
            node->set_style(m_desc.style_factory());
            m_applied_style_tag = m_desc.style_tag;
        }
    }

    void apply_desc_to_node(const std::shared_ptr<RenderTextBox>& node) {
        node->set_is_password(m_desc.is_password);
        node->set_read_only(m_desc.is_read_only);
        node->set_disabled(m_desc.disabled);
        node->set_show_reveal_button(m_desc.show_reveal_button);
        node->set_show_clear_button(m_desc.show_clear_button);
        node->set_smooth_caret(m_desc.smooth_caret);
        node->set_inset_shadow(m_desc.inset_shadow);

        std::optional<Color> bg = (m_desc.background_color.r >= 0.0f) ? std::optional<Color>(m_desc.background_color) : std::nullopt;
        std::optional<Color> border = (m_desc.border_color.r >= 0.0f) ? std::optional<Color>(m_desc.border_color) : std::nullopt;
        std::optional<Color> focus_border = (m_desc.focused_border_color.r >= 0.0f) ? std::optional<Color>(m_desc.focused_border_color) : std::nullopt;
        std::optional<Color> txt = (m_desc.text_color.r >= 0.0f) ? std::optional<Color>(m_desc.text_color) : std::nullopt;
        std::optional<Color> ph = (m_desc.placeholder_color.r >= 0.0f) ? std::optional<Color>(m_desc.placeholder_color) : std::nullopt;
        std::optional<float> h = (m_desc.height > 0.0f) ? std::optional<float>(m_desc.height) : std::nullopt;
        std::optional<float> radius = (m_desc.corner_radius >= 0.0f) ? std::optional<float>(m_desc.corner_radius) : std::nullopt;
        std::optional<EdgeInsets> pad = (m_desc.padding.left >= 0.0f) ? std::optional<EdgeInsets>(m_desc.padding) : std::nullopt;
        std::optional<float> font_sz = (m_desc.font_size > 0.0f) ? std::optional<float>(m_desc.font_size) : std::nullopt;

        node->apply_custom_overrides(bg, border, focus_border, txt, ph, h, radius, pad, font_sz);

        node->set_properties(m_desc.text, m_desc.placeholder,
                             h.value_or(28.0f), radius.value_or(5.0f),
                             pad.value_or(EdgeInsets(4.0f, 8.0f)),
                             m_desc.background_color, m_desc.border_color, m_desc.focused_border_color,
                             m_desc.text_color, m_desc.placeholder_color,
                             font_sz.value_or(13.0f), m_desc.on_change, m_desc.on_submit);
        if (!m_desc.ghost_suggestions.empty() || m_desc.ghost_predictor) {
            node->set_ghost_suggestions(m_desc.ghost_suggestions);
            node->set_ghost_predictor(m_desc.ghost_predictor);
            node->set_on_ghost_accepted(m_desc.on_ghost_accepted);
        }
    }

    TextBoxProps m_desc;
    uintptr_t m_applied_style_tag{0};
};

inline TextBox::operator WidgetPtr() const& {
    return finalize_widget(make_widget<TextBoxWidget>(m_props));
}
inline TextBox::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<TextBoxWidget>(std::move(m_props)));
}

// ==================== 100% 向后兼容别名 & 轻量语法糖 ====================
using TextInput = TextBox;
using RenderTextInput = RenderTextBox;
using TextInputWidget = TextBoxWidget;
using RenderGhostTextBox = RenderTextBox;

class GhostTextBox : public FluentMixin<GhostTextBox, RenderTextBox> {
public:
    GhostTextBox() = default;
    explicit GhostTextBox(std::string text) { m_props.text = std::move(text); }

    KTUI_FLUENT_PROP(GhostTextBox, m_props.text, text, std::string) ///< 显示或编辑的文本内容
    KTUI_FLUENT_PROP(GhostTextBox, m_props.placeholder, placeholder, std::string) ///< 输入为空时显示的占位提示文本
    KTUI_FLUENT_PROP(GhostTextBox, m_props.ghost_suggestions, suggestions, std::vector<std::string>) ///< 自动补全候选词列表
    KTUI_FLUENT_PROP(GhostTextBox, m_props.ghost_predictor, predictor, Fn<std::string(const std::string&)>) ///< 根据当前输入前缀动态预测补全文本的回调
    KTUI_FLUENT_PROP(GhostTextBox, m_props.on_change, on_change, Fn<void(const std::string&)>) ///< 值或选中状态发生变化时触发的回调
    KTUI_FLUENT_PROP(GhostTextBox, m_props.on_ghost_accepted, on_accepted, Fn<void(const std::string&)>) ///< 用户按 Tab 采纳幽灵补全建议时的回调

    GhostTextBox& suggestions(std::initializer_list<std::string> list) & { ///< 设置自动补全建议词列表
        m_props.ghost_suggestions.assign(list.begin(), list.end());
        return *this;
    }
    GhostTextBox&& suggestions(std::initializer_list<std::string> list) && {
        m_props.ghost_suggestions.assign(list.begin(), list.end());
        return std::move(*this);
    }

    operator WidgetPtr() const& {
        return finalize_widget(make_widget<TextBoxWidget>(m_props));
    }
    operator WidgetPtr() && {
        return std::move(*this).finalize_widget(make_widget<TextBoxWidget>(std::move(m_props)));
    }

private:
    TextBoxProps m_props = [] {
        TextBoxProps p;
        p.placeholder = FrameworkStrings::current().ghost_placeholder;
        return p;
    }();
};

} // namespace ktui
