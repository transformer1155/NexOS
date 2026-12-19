#pragma once

#include "checkbox_data.hpp"
#include "checkbox_style.hpp"
#include "../widget.hpp"
#include <ktui/binding/binding.hpp>
#include <ktui/core/fn.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme_scope.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace ktui {

// ==============================================================================
// RenderCheckbox (Logic Layer)
// 职责：只负责两态/三态状态流转、点击/键盘/焦点/无障碍事件处理
// 视觉绘制、折行排版、对勾生长动画 100% 委托给可插拔的 ICheckboxStyle！
// ==============================================================================
class RenderCheckbox : public RenderBox, public StyleHost {
public:
    RenderCheckbox()
        : m_style(StyleRegistry::create<ICheckboxStyle, FluentCheckboxStyle>()) {
        is_focusable = true;
        cursor_shape = CursorShape::PointingHand;
        setup_behavior();
    }

    ~RenderCheckbox() override = default;

    void request_paint() override { mark_needs_paint(); }
    void request_layout() override { mark_needs_layout(); }

    void set_style(std::unique_ptr<ICheckboxStyle> style, uintptr_t tag = 0) {
        if (!style) {
            style = StyleRegistry::create<ICheckboxStyle, FluentCheckboxStyle>();
            tag = 0;
        }
        m_style = std::move(style);
        m_style_tag = tag;
        dispatch_style_event(CheckboxStyleEvent{CheckboxStyleEvent::Kind::StateChanged, m_data.state, false, false});
        mark_needs_layout();
        mark_needs_paint();
    }

    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, ICheckboxStyle> && std::default_initializable<ConcreteStyle>
    void set_style() {
        set_style(std::make_unique<ConcreteStyle>(), style_type_tag<ConcreteStyle>());
    }

    [[nodiscard]] ICheckboxStyle* style() const noexcept { return m_style.get(); }
    [[nodiscard]] uintptr_t style_tag() const noexcept { return m_style_tag; }

    template <typename T>
    [[nodiscard]] static uintptr_t style_type_tag() noexcept {
        static const char s_anchor = 0;
        return reinterpret_cast<uintptr_t>(&s_anchor);
    }

    [[nodiscard]] static uintptr_t next_instance_style_tag() noexcept {
        static std::atomic<uintptr_t> s_counter{1};
        return (s_counter.fetch_add(1, std::memory_order_relaxed) << 1) | 1u;
    }

    InputMessageResult handle_input_message(const InputMessage& msg) override;

    // 向后兼容历史接口 (Legacy Setter)
    void set_properties(bool is_chk, std::string lbl, float box_sz, float radius,
                        Color bg_norm, Color bg_chk, Color border_c,
                        Color mark_c, Color txt_c, float font_sz,
                        Fn<void(bool)> on_ch);

    // ==================== 数据读写 ====================
    [[nodiscard]] const CheckboxData& data() const noexcept { return m_data; }
    [[nodiscard]] const CheckboxInteractiveState& interactive_state() const noexcept { return m_state; }
    [[nodiscard]] const CheckboxStyleConfig& style_config() const noexcept { return m_style_config; }

    [[nodiscard]] bool checked() const noexcept { return m_data.state == CheckState::Checked; }
    void set_checked(bool is_chk) { set_checked_internal(is_chk, true); }

    [[nodiscard]] CheckState state() const noexcept { return m_data.state; }
    void set_state(CheckState st) { set_state_internal(st, true); }

    [[nodiscard]] bool is_three_state() const noexcept { return m_data.is_three_state; }
    void set_three_state(bool three) noexcept { m_data.is_three_state = three; }

    [[nodiscard]] const std::string& label() const noexcept { return m_data.label; }
    void set_label(std::string lbl) {
        if (m_data.label != lbl) {
            m_data.label = std::move(lbl);
            mark_needs_layout();
        }
    }

    [[nodiscard]] bool is_disabled() const noexcept { return m_state.is_disabled; }
    [[nodiscard]] bool is_focus_disabled() const noexcept override { return m_state.is_disabled; }

    void set_disabled(bool dis) noexcept {
        if (m_state.is_disabled != dis) {
            m_state.is_disabled = dis;
            m_data.disabled = dis;
            is_focusable = !dis;
            cursor_shape = dis ? CursorShape::Arrow : CursorShape::PointingHand;
            if (dis) {
                m_state.is_hovered = false;
                m_state.is_pressed = false;
                is_hovered = false;
            }
            mark_needs_paint();
        }
    }

    // ==================== 逻辑层回调 ====================
    void set_change_handler(Fn<void(bool)> cb) { m_on_change = std::move(cb); }
    void set_state_change_handler(Fn<void(CheckState)> cb) { m_on_state_change = std::move(cb); }
    [[nodiscard]] const Fn<void(bool)>& change_handler() const noexcept { return m_on_change; }
    [[nodiscard]] const Fn<void(CheckState)>& state_change_handler() const noexcept { return m_on_state_change; }

    void toggle() { cycle_state(); }
    void cycle_state();

    // ==================== 无障碍语义 ====================
    void describe_semantics(SemanticInfo& out) const override {
        out.role = A11yRole::CheckBox;
        out.name = m_data.label;
        if (m_state.is_disabled) out.state |= A11yState_Disabled;
        if (m_data.state == CheckState::Checked) out.state |= A11yState_Checked;
        else if (m_data.state == CheckState::Indeterminate) out.state |= A11yState_Mixed;
    }

    bool perform_a11y_action(const A11yAction& action) override {
        if (m_state.is_disabled) return false;
        if (action.kind == A11yActionKind::Invoke || action.kind == A11yActionKind::Toggle) {
            toggle();
            return true;
        }
        return false;
    }

    // ==================== 样式配置转发与布局绘制委托 ====================
    [[nodiscard]] ResolvedCheckboxStyle resolve_current_style() const {
        const Theme& theme = ThemeContext::current();
        return m_style ? m_style->resolve_tokens(m_data, m_state, m_style_config, theme)
                       : CheckboxStyleResolver::resolve(m_data, m_state, m_style_config, theme);
    }

    void perform_layout() override;
    void paint(PaintContext& context) override;

    bool hit_test_touch(HitTestResult& result, PointF position) override {
        if (touch::expand_hit_rect_for_touch(bounds(), touch::kMinTargetSize).contains(position)) {
            result.add(this, position);
            return true;
        }
        return false;
    }

    void apply_custom_overrides(std::optional<Color> bg_normal,
                                std::optional<Color> bg_checked,
                                std::optional<Color> border,
                                std::optional<Color> check_mark,
                                std::optional<Color> txt,
                                std::optional<float> box_sz,
                                std::optional<float> radius,
                                std::optional<float> font_sz);

    void set_custom_background(Color c) { m_style_config.custom_bg_normal = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_checked_background(Color c) { m_style_config.custom_bg_checked = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_border_color(Color c) { m_style_config.custom_border = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_check_mark_color(Color c) { m_style_config.custom_check_mark = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_text_color(Color c) { m_style_config.custom_text = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_box_size(float sz) { m_style_config.custom_box_size = (sz > 0.0f) ? std::optional<float>(sz) : std::nullopt; mark_needs_layout(); }
    void set_custom_corner_radius(float r) { m_style_config.custom_radius = (r >= 0.0f) ? std::optional<float>(r) : std::nullopt; mark_needs_paint(); }
    void set_custom_font_size(float fs) { m_style_config.custom_font_size = (fs > 0.0f) ? std::optional<float>(fs) : std::nullopt; mark_needs_layout(); }

private:
    void set_checked_internal(bool is_chk, bool animate) {
        set_state_internal(is_chk ? CheckState::Checked : CheckState::Unchecked, animate);
    }
    void set_state_internal(CheckState st, bool animate);
    void dispatch_style_event(const CheckboxStyleEvent& ev);
    void setup_behavior();

    TapGestureRecognizer m_tap{nullptr};
    bool m_arena_tap_active{false};

    CheckboxData m_data;
    CheckboxInteractiveState m_state;
    CheckboxStyleConfig m_style_config;
    std::unique_ptr<ICheckboxStyle> m_style;
    uintptr_t m_style_tag{0};

    Fn<void(bool)> m_on_change{nullptr};
    Fn<void(CheckState)> m_on_state_change{nullptr};
};

class CheckboxWidget;

struct CheckboxProps {
    bool checked{false};
    CheckState state{CheckState::Unchecked};
    bool state_explicit{false};
    bool is_three_state{false};
    std::string label{""};
    bool disabled{false};

    Fn<void(bool)> on_change{nullptr};
    Fn<void(CheckState)> on_state_change{nullptr};

    StyleFactory<ICheckboxStyle> style_factory{nullptr};
    uintptr_t style_tag{0};

    float size{0.0f};
    float corner_radius{-1.0f};
    Color background_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color checked_background_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color border_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color check_mark_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color text_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    float font_size{0.0f};
};

class Checkbox : public FluentMixin<Checkbox, RenderCheckbox> {
public:
    Checkbox() = default;
    explicit Checkbox(std::string label) { m_props.label = std::move(label); }

    KTUI_FLUENT_PROP(Checkbox, m_props.label, label, std::string) ///< 旁侧说明标签文本
    Checkbox& checked(bool c) & noexcept { ///< 当前是否处于勾选/选中状态
        m_props.checked = c;
        m_props.state = c ? CheckState::Checked : CheckState::Unchecked;
        m_props.state_explicit = true;
        return *this;
    }
    Checkbox&& checked(bool c) && noexcept {
        checked(c);
        return std::move(*this);
    }
    Checkbox& state(CheckState st) & noexcept { ///< 当前状态枚举（未选/选中/半选，显式设置优先于 checked）
        m_props.state = st;
        m_props.checked = (st == CheckState::Checked);
        m_props.state_explicit = true;
        return *this;
    }
    Checkbox&& state(CheckState st) && noexcept {
        state(st);
        return std::move(*this);
    }
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.is_three_state, three_state, bool) ///< 是否开启三态模式
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.is_three_state, is_three_state, bool) ///< 是否启用未选/选中/半选三态切换
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.size, size, float) ///< 预设尺寸规格或控件宽高
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.corner_radius, corner_radius, float) ///< 统一圆角半径（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.background_color, background_color, Color) ///< 背景填充颜色
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.checked_background_color, checked_background_color, Color) ///< 选中状态下的填充背景色
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.border_color, border_color, Color) ///< 边框颜色
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.check_mark_color, check_mark_color, Color) ///< 勾选对勾图标颜色
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.text_color, text_color, Color) ///< 文字前景色
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.font_size, font_size, float) ///< 文本字号（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(Checkbox, m_props.disabled, disabled, bool) ///< 是否禁用控件（禁用后不响应输入并降低对比度）
    KTUI_FLUENT_PROP(Checkbox, m_props.on_change, on_change, Fn<void(bool)>) ///< 值或选中状态发生变化时触发的回调
    KTUI_FLUENT_PROP(Checkbox, m_props.on_state_change, on_state_change, Fn<void(CheckState)>) ///< 三态复选框状态（未选/选中/半选）变更回调

    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, ICheckboxStyle> && std::default_initializable<ConcreteStyle>
    Checkbox& style() & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        m_props.style_factory = []() -> std::unique_ptr<ICheckboxStyle> {
            return std::make_unique<ConcreteStyle>();
        };
        m_props.style_tag = RenderCheckbox::style_type_tag<ConcreteStyle>();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, ICheckboxStyle> && std::default_initializable<ConcreteStyle>
    Checkbox&& style() && {
        style<ConcreteStyle>();
        return std::move(*this);
    }

    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, ICheckboxStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    Checkbox& style(ConcreteStyle&& prototype) & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        using T = std::decay_t<ConcreteStyle>;
        m_props.style_factory = [proto = T(std::forward<ConcreteStyle>(prototype))]() -> std::unique_ptr<ICheckboxStyle> {
            return std::make_unique<T>(proto);
        };
        m_props.style_tag = RenderCheckbox::next_instance_style_tag();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, ICheckboxStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    Checkbox&& style(ConcreteStyle&& prototype) && {
        style(std::forward<ConcreteStyle>(prototype));
        return std::move(*this);
    }

    operator WidgetPtr() const&;
    operator WidgetPtr() &&;

private:
    CheckboxProps m_props;
};

inline void ktui_bind_two_way(const std::shared_ptr<RenderCheckbox>& node, Property<bool>& prop, BindingGroup& bg) {
    auto guard = std::make_shared<bool>(false);
    node->set_checked(prop.get());
    std::weak_ptr<RenderCheckbox> weak = node;
    bg.subscribe(prop, [weak, guard](bool val) {
        if (!*guard) {
            if (auto n = weak.lock()) n->set_checked(val);
        }
    });
    auto prev = node->change_handler();
    Property<bool>* p = &prop;
    auto alive = prop.alive_token();
    node->set_change_handler([prev = std::move(prev), p, guard, alive](bool is_chk) {
        *guard = true;
        if (auto ag = alive.lock(); ag && *ag) { p->set(is_chk); }
        if (prev) prev(is_chk);
        *guard = false;
    });
}

inline void ktui_bind_two_way(const std::shared_ptr<RenderCheckbox>& node, Property<CheckState>& prop, BindingGroup& bg) {
    auto guard = std::make_shared<bool>(false);
    node->set_state(prop.get());
    std::weak_ptr<RenderCheckbox> weak = node;
    bg.subscribe(prop, [weak, guard](CheckState st) {
        if (!*guard) {
            if (auto n = weak.lock()) n->set_state(st);
        }
    });
    auto prev = node->state_change_handler();
    Property<CheckState>* p = &prop;
    auto alive = prop.alive_token();
    node->set_state_change_handler([prev = std::move(prev), p, guard, alive](CheckState st) {
        *guard = true;
        if (auto ag = alive.lock(); ag && *ag) { p->set(st); }
        if (prev) prev(st);
        *guard = false;
    });
}

class CheckboxWidget : public Widget {
public:
    explicit CheckboxWidget(const CheckboxProps& desc) : m_desc(desc) {}
    explicit CheckboxWidget(CheckboxProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~CheckboxWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderCheckbox>();
        if (m_desc.style_factory) {
            node->set_style(m_desc.style_factory(), m_desc.style_tag);
        }
        apply_desc_to_node(node);
        apply_bindings(node);
        return node;
    }

    void update_render_node(std::shared_ptr<RenderBox> node) override {
        if (auto box = std::static_pointer_cast<RenderCheckbox>(node)) {
            if (m_desc.style_factory && box->style_tag() != m_desc.style_tag) {
                box->set_style(m_desc.style_factory(), m_desc.style_tag);
            }
            apply_desc_to_node(box);
        }
        apply_bindings(node);
    }

    [[nodiscard]] const CheckboxProps& desc() const noexcept { return m_desc; }

private:
    void apply_desc_to_node(const std::shared_ptr<RenderCheckbox>& node) {
        node->set_three_state(m_desc.is_three_state);
        node->set_label(m_desc.label);

        if (!has_bindings()) {
            CheckState init_state = m_desc.state_explicit
                ? m_desc.state
                : (m_desc.checked ? CheckState::Checked : m_desc.state);
            node->set_state(init_state);
        }
        node->set_disabled(m_desc.disabled);

        std::optional<Color> bg_norm = (m_desc.background_color.r >= 0.0f) ? std::optional<Color>(m_desc.background_color) : std::nullopt;
        std::optional<Color> bg_chk = (m_desc.checked_background_color.r >= 0.0f) ? std::optional<Color>(m_desc.checked_background_color) : std::nullopt;
        std::optional<Color> border = (m_desc.border_color.r >= 0.0f) ? std::optional<Color>(m_desc.border_color) : std::nullopt;
        std::optional<Color> mark = (m_desc.check_mark_color.r >= 0.0f) ? std::optional<Color>(m_desc.check_mark_color) : std::nullopt;
        std::optional<Color> txt = (m_desc.text_color.r >= 0.0f) ? std::optional<Color>(m_desc.text_color) : std::nullopt;
        std::optional<float> sz = (m_desc.size > 0.0f) ? std::optional<float>(m_desc.size) : std::nullopt;
        std::optional<float> radius = (m_desc.corner_radius >= 0.0f) ? std::optional<float>(m_desc.corner_radius) : std::nullopt;
        std::optional<float> font_sz = (m_desc.font_size > 0.0f) ? std::optional<float>(m_desc.font_size) : std::nullopt;

        node->apply_custom_overrides(bg_norm, bg_chk, border, mark, txt, sz, radius, font_sz);
        node->set_change_handler(m_desc.on_change);
        node->set_state_change_handler(m_desc.on_state_change);
    }

    CheckboxProps m_desc;
};

inline Checkbox::operator WidgetPtr() const& {
    return finalize_widget(make_widget<CheckboxWidget>(m_props));
}
inline Checkbox::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<CheckboxWidget>(std::move(m_props)));
}

} // namespace ktui
