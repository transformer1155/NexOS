#pragma once

#include "toggle_switch_data.hpp"
#include "toggle_switch_style.hpp"
#include <ktui/binding/binding.hpp>
#include <ktui/core/fn.hpp>
#include <ktui/event/event_types.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme_scope.hpp>
#include <ktui/tree/render_box.hpp>
#include <ktui/widgets/widget.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace ktui {

// ==============================================================================
// RenderToggleSwitch (Logic Layer)
// 职责：只负责点击/触控横拖/键盘/焦点/无障碍事件处理与开关状态切换
// 胶囊轨道、弹性回弹曲线、尾随高光、×/✓动画及文字排版 100% 委托给 IToggleSwitchStyle！
// ==============================================================================
class RenderToggleSwitch : public RenderBox, public StyleHost {
public:
    RenderToggleSwitch()
        : m_style(StyleRegistry::create<IToggleSwitchStyle, FluentToggleSwitchStyle>()) {
        is_focusable = true;
        cursor_shape = CursorShape::PointingHand;
        setup_behavior();
    }

    ~RenderToggleSwitch() override = default;

    void request_paint() override { mark_needs_paint(); }
    void request_layout() override { mark_needs_layout(); }

    void set_style(std::unique_ptr<IToggleSwitchStyle> style, uintptr_t tag = 0) {
        if (!style) {
            style = StyleRegistry::create<IToggleSwitchStyle, FluentToggleSwitchStyle>();
            tag = 0;
        }
        m_style = std::move(style);
        m_style_tag = tag;
        dispatch_style_event(ToggleSwitchStyleEvent{ToggleSwitchStyleEvent::Kind::CheckedChanged, m_data.checked, false, 0.0f});
        mark_needs_layout();
        mark_needs_paint();
    }

    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IToggleSwitchStyle> && std::default_initializable<ConcreteStyle>
    void set_style() {
        set_style(std::make_unique<ConcreteStyle>(), style_type_tag<ConcreteStyle>());
    }

    [[nodiscard]] IToggleSwitchStyle* style() const noexcept { return m_style.get(); }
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

    // ==================== 数据读写 ====================
    [[nodiscard]] bool checked() const noexcept { return m_data.checked; }
    [[nodiscard]] const std::string& label() const noexcept { return m_data.label; }
    [[nodiscard]] bool disabled() const noexcept { return m_state.is_disabled; }
    [[nodiscard]] const ToggleSwitchData& data() const noexcept { return m_data; }
    [[nodiscard]] const ToggleSwitchInteractiveState& state() const noexcept { return m_state; }
    [[nodiscard]] const ToggleSwitchStyleConfig& style_config() const noexcept { return m_style_config; }

    void set_checked(bool checked, bool animate = true);

    void toggle() {
        if (m_state.is_disabled) return;
        set_checked(!m_data.checked, true);
        if (m_on_change) {
            m_on_change(m_data.checked);
        }
    }

    [[nodiscard]] bool is_focus_disabled() const noexcept override { return m_state.is_disabled; }

    void describe_semantics(SemanticInfo& out) const override {
        out.role = A11yRole::Switch;
        out.name = !m_data.header.empty() ? m_data.header : m_data.label;
        if (m_state.is_disabled) out.state |= A11yState_Disabled;
        if (m_data.checked) out.state |= A11yState_Checked;
    }

    bool perform_a11y_action(const A11yAction& action) override {
        if (m_state.is_disabled) return false;
        if (action.kind == A11yActionKind::Invoke || action.kind == A11yActionKind::Toggle) {
            toggle();
            return true;
        }
        return false;
    }

    void set_label(std::string label) {
        if (m_data.label != label) {
            m_data.label = std::move(label);
            mark_needs_layout();
        }
    }

    void set_disabled(bool disabled) {
        if (m_state.is_disabled != disabled) {
            m_state.is_disabled = disabled;
            m_data.disabled = disabled;
            is_focusable = !disabled;
            cursor_shape = disabled ? CursorShape::Arrow : CursorShape::PointingHand;
            if (disabled) {
                m_state.is_hovered = false;
                m_state.is_pressed = false;
                is_hovered = false;
            }
            mark_needs_paint();
        }
    }

    void set_header(std::string header) {
        if (m_data.header != header) {
            m_data.header = std::move(header);
            mark_needs_layout();
        }
    }

    void set_on_content(std::string content) {
        if (m_data.on_content != content) {
            m_data.on_content = std::move(content);
            mark_needs_layout();
        }
    }

    void set_off_content(std::string content) {
        if (m_data.off_content != content) {
            m_data.off_content = std::move(content);
            mark_needs_layout();
        }
    }

    // ==================== 样式配置转发 ====================
    void set_track_size(float width, float height);

    void set_font_size(float fs) {
        if (fs > 0.0f && m_style_config.font_size != fs) {
            m_style_config.font_size = fs;
            mark_needs_layout();
        }
    }

    void set_gap(float gap) {
        if (m_style_config.gap != gap) {
            m_style_config.gap = gap;
            mark_needs_layout();
        }
    }

    void set_inset_shadow(bool enabled) {
        if (m_style_config.inset_shadow != enabled) {
            m_style_config.inset_shadow = enabled;
            mark_needs_paint();
        }
    }

    // ==================== 逻辑层回调 ====================
    void set_on_change(Fn<void(bool)> cb) { m_on_change = std::move(cb); }
    [[nodiscard]] const Fn<void(bool)>& on_change_handler() const noexcept { return m_on_change; }

    // ==================== 布局与绘制（完全委托给 Style 层） ====================
    void perform_layout() override;
    void paint(PaintContext& ctx) override;

    bool hit_test_touch(HitTestResult& result, PointF position) override {
        if (touch::expand_hit_rect_for_touch(bounds(), touch::kMinTargetSize).contains(position)) {
            result.add(this, position);
            return true;
        }
        return false;
    }

private:
    void dispatch_style_event(const ToggleSwitchStyleEvent& ev);
    void setup_behavior();

    ToggleSwitchData m_data;
    ToggleSwitchInteractiveState m_state;
    ToggleSwitchStyleConfig m_style_config;
    std::unique_ptr<IToggleSwitchStyle> m_style;
    uintptr_t m_style_tag{0};
    bool m_checked_initialized{false};

    float m_touch_start_x{0.0f};
    HorizontalDragGestureRecognizer m_touch_drag;
    TapGestureRecognizer m_tap;
    Fn<void(bool)> m_on_change{nullptr};
};

struct ToggleSwitchProps {
    bool checked{false};
    std::string label{""};
    bool disabled{false};
    std::string header{""};
    std::string on_content{""};
    std::string off_content{""};

    Fn<void(bool)> on_change{nullptr};

    StyleFactory<IToggleSwitchStyle> style_factory{nullptr};
    uintptr_t style_tag{0};

    float track_width{40.0f};
    float track_height{20.0f};
    float font_size{13.0f};
    float gap{8.0f};
    bool inset_shadow{false};
};

class ToggleSwitch : public FluentMixin<ToggleSwitch, RenderToggleSwitch> {
public:
    ToggleSwitch() = default;
    explicit ToggleSwitch(std::string header) { m_props.header = std::move(header); }

    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.checked, checked, bool) ///< 当前是否处于勾选/选中状态
    KTUI_FLUENT_PROP(ToggleSwitch, m_props.label, label, std::string) ///< 旁侧说明标签文本
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.disabled, disabled, bool) ///< 是否禁用控件（禁用后不响应输入并降低对比度）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.track_width, track_width, float) ///< 开关轨道宽度
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.track_height, track_height, float) ///< 滑动条或进度条轨道高度
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.font_size, font_size, float) ///< 文本字号（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.gap, gap, float) ///< 图标与文字或控件内部元素的间距（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleSwitch, m_props.inset_shadow, inset_shadow, bool) ///< 是否启用凹槽内阴影质感
    KTUI_FLUENT_PROP(ToggleSwitch, m_props.on_change, on_change, Fn<void(bool)>) ///< 值或选中状态发生变化时触发的回调
    KTUI_FLUENT_PROP(ToggleSwitch, m_props.header, header, std::string) ///< 控件上方的标题文案或头部自定义控件
    KTUI_FLUENT_PROP(ToggleSwitch, m_props.on_content, on_content, std::string) ///< 开关开启状态旁显示的辅助文案
    KTUI_FLUENT_PROP(ToggleSwitch, m_props.off_content, off_content, std::string) ///< 开关关闭状态旁显示的辅助文案

    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IToggleSwitchStyle> && std::default_initializable<ConcreteStyle>
    ToggleSwitch& style() & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        m_props.style_factory = []() -> std::unique_ptr<IToggleSwitchStyle> {
            return std::make_unique<ConcreteStyle>();
        };
        m_props.style_tag = RenderToggleSwitch::style_type_tag<ConcreteStyle>();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IToggleSwitchStyle> && std::default_initializable<ConcreteStyle>
    ToggleSwitch&& style() && {
        style<ConcreteStyle>();
        return std::move(*this);
    }

    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IToggleSwitchStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    ToggleSwitch& style(ConcreteStyle&& prototype) & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        using T = std::decay_t<ConcreteStyle>;
        m_props.style_factory = [proto = T(std::forward<ConcreteStyle>(prototype))]() -> std::unique_ptr<IToggleSwitchStyle> {
            return std::make_unique<T>(proto);
        };
        m_props.style_tag = RenderToggleSwitch::next_instance_style_tag();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IToggleSwitchStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    ToggleSwitch&& style(ConcreteStyle&& prototype) && {
        style(std::forward<ConcreteStyle>(prototype));
        return std::move(*this);
    }

    ToggleSwitch& track_size(float w, float h) & noexcept { ///< 同时设置开关轨道宽度与高度
        m_props.track_width = w;
        m_props.track_height = h;
        return *this;
    }
    ToggleSwitch&& track_size(float w, float h) && noexcept {
        m_props.track_width = w;
        m_props.track_height = h;
        return std::move(*this);
    }

    operator WidgetPtr() const&;
    operator WidgetPtr() &&;

private:
    ToggleSwitchProps m_props;
};

inline void ktui_bind_two_way(const std::shared_ptr<RenderToggleSwitch>& node, Property<bool>& prop, BindingGroup& bg) {
    auto guard = std::make_shared<bool>(false);
    node->set_checked(prop.get(), false);
    std::weak_ptr<RenderToggleSwitch> weak = node;
    bg.subscribe(prop, [weak, guard](bool v) {
        if (!*guard) {
            if (auto n = weak.lock()) n->set_checked(v, true);
        }
    });
    auto prev = node->on_change_handler();
    Property<bool>* p = &prop;
    auto alive = prop.alive_token();
    node->set_on_change([prev = std::move(prev), p, guard, alive](bool val) {
        *guard = true;
        if (auto ag = alive.lock(); ag && *ag) { p->set(val); }
        if (prev) prev(val);
        *guard = false;
    });
}

class ToggleSwitchWidget : public Widget {
public:
    explicit ToggleSwitchWidget(const ToggleSwitchProps& desc) : m_desc(desc) {}
    explicit ToggleSwitchWidget(ToggleSwitchProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~ToggleSwitchWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderToggleSwitch>();
        if (m_desc.style_factory) {
            node->set_style(m_desc.style_factory(), m_desc.style_tag);
        }
        apply_desc_to_node(node, false);
        apply_bindings(node);
        return node;
    }

    void update_render_node(std::shared_ptr<RenderBox> node) override {
        if (auto sw = std::static_pointer_cast<RenderToggleSwitch>(node)) {
            if (m_desc.style_factory && sw->style_tag() != m_desc.style_tag) {
                sw->set_style(m_desc.style_factory(), m_desc.style_tag);
            }
            apply_desc_to_node(sw, true);
        }
        apply_bindings(node);
    }

private:
    void apply_desc_to_node(const std::shared_ptr<RenderToggleSwitch>& node, bool animate) {
        if (!has_bindings()) {
            node->set_checked(m_desc.checked, animate);
        }
        node->set_label(m_desc.label);
        node->set_disabled(m_desc.disabled);
        node->set_track_size(m_desc.track_width, m_desc.track_height);
        node->set_font_size(m_desc.font_size);
        node->set_gap(m_desc.gap);
        node->set_inset_shadow(m_desc.inset_shadow);
        node->set_header(m_desc.header);
        node->set_on_content(m_desc.on_content);
        node->set_off_content(m_desc.off_content);
        node->set_on_change(m_desc.on_change);
    }

    ToggleSwitchProps m_desc;
};

inline ToggleSwitch::operator WidgetPtr() const& {
    return finalize_widget(make_widget<ToggleSwitchWidget>(m_props));
}
inline ToggleSwitch::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<ToggleSwitchWidget>(std::move(m_props)));
}

} // namespace ktui
