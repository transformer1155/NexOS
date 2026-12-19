#pragma once

#include "button_data.hpp"
#include "button_style.hpp"
#include <ktui/binding/binding.hpp>
#include <ktui/core/fn.hpp>
#include <ktui/event/event_types.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme_scope.hpp>
#include <ktui/tree/render_box.hpp>
#include <ktui/widgets/widget.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace ktui {

// ==============================================================================
// RenderButton (Logic Layer)
// 职责：只负责按钮的行为、交互状态机、事件处理（按下、抬起、单击、双击、键盘、焦点、无障碍）
// 视觉呈现、图文排版、水波纹、弹簧动效 100% 委托给可插拔的 IButtonStyle！
// ==============================================================================
class RenderButton : public RenderBox, public StyleHost {
public:
    RenderButton()
        : m_style(StyleRegistry::create<IButtonStyle, FluentButtonStyle>()) {
        cursor_shape = CursorShape::PointingHand;
        is_focusable = true;
        setup_behavior();
    }

    ~RenderButton() override = default;

    // ==================== StyleHost 回调 ====================
    void request_paint() override { mark_needs_paint(); }
    void request_layout() override { mark_needs_layout(); }

    // ==================== 可插拔样式管理 ====================
    void set_style(std::unique_ptr<IButtonStyle> style, uintptr_t tag = 0) {
        if (!style) {
            style = StyleRegistry::create<IButtonStyle, FluentButtonStyle>();
            tag = 0;
        }
        m_style = std::move(style);
        m_style_tag = tag;
        mark_needs_layout();
        mark_needs_paint();
    }

    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IButtonStyle> && std::default_initializable<ConcreteStyle>
    void set_style() {
        set_style(std::make_unique<ConcreteStyle>(), style_type_tag<ConcreteStyle>());
    }

    [[nodiscard]] IButtonStyle* style() const noexcept { return m_style.get(); }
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

    // ==================== 输入事件路由 ====================
    InputMessageResult handle_input_message(const InputMessage& msg) override;

    // 向后兼容历史接口 (Legacy Setter)
    void set_properties(std::string text, float h, float radius, EdgeInsets pad,
                        Color bg, Color hover, Color active, Color txt_col,
                        Color border_col, float border_w, float font_sz,
                        Fn<void()> click_cb, bool is_disabled);

    // ==================== 数据层读写 (Data Layer) ====================
    [[nodiscard]] const ButtonData& data() const noexcept { return m_data; }
    [[nodiscard]] const ButtonInteractiveState& state() const noexcept { return m_state; }
    [[nodiscard]] const ButtonStyleConfig& style_config() const noexcept { return m_style_config; }

    [[nodiscard]] const std::string& text() const noexcept { return m_data.text; }
    void set_text(std::string text) {
        if (m_data.text != text) {
            m_data.text = std::move(text);
            mark_needs_layout();
        }
    }

    [[nodiscard]] const std::string& icon() const noexcept { return m_data.icon; }
    void set_icon(std::string icon) {
        if (m_data.icon != icon) {
            m_data.icon = std::move(icon);
            mark_needs_layout();
        }
    }

    [[nodiscard]] const std::string& svg_path() const noexcept { return m_data.svg_path; }
    void set_svg_path(std::string path) {
        if (m_data.svg_path != path) {
            m_data.svg_path = std::move(path);
            mark_needs_layout();
        }
    }

    [[nodiscard]] const std::string& svg_xml() const noexcept { return m_data.svg_xml; }
    void set_svg_xml(std::string xml) {
        if (m_data.svg_xml != xml) {
            m_data.svg_xml = std::move(xml);
            mark_needs_layout();
        }
    }

    [[nodiscard]] const std::string& svg_file() const noexcept { return m_data.svg_file; }
    void set_svg_file(std::string file) {
        if (m_data.svg_file != file) {
            m_data.svg_file = std::move(file);
            mark_needs_layout();
        }
    }

    [[nodiscard]] const std::shared_ptr<ImageBuffer>& image() const noexcept { return m_data.image; }
    void set_image(std::shared_ptr<ImageBuffer> img) {
        if (m_data.image != img) {
            m_data.image = std::move(img);
            m_data.image_src.clear();
            mark_needs_layout();
            mark_needs_paint();
        }
    }

    [[nodiscard]] const std::string& image_src() const noexcept { return m_data.image_src; }
    void set_image_src(std::string path);

    void set_child_box(std::shared_ptr<RenderBox> child);
    [[nodiscard]] const std::shared_ptr<RenderBox>& child_box() const noexcept { return m_child_box; }

    [[nodiscard]] bool disabled() const noexcept { return m_state.is_disabled; }
    void set_disabled(bool disabled);

    [[nodiscard]] bool loading() const noexcept { return m_state.is_loading; }
    void set_loading(bool loading);

    void set_focusable(bool f) { m_data.focusable = f; is_focusable = f; }

    void set_toggleable(bool toggleable) {
        m_data.toggleable = toggleable;
        if (m_data.toggleable) {
            m_style_config.variant = m_data.checked ? ButtonVariant::Accent : ButtonVariant::Standard;
        }
        mark_needs_paint();
    }

    void set_checked(bool v) {
        if (m_data.checked != v || (m_data.toggleable && m_style_config.variant != (v ? ButtonVariant::Accent : ButtonVariant::Standard))) {
            m_data.checked = v;
            if (m_data.toggleable) {
                m_style_config.variant = m_data.checked ? ButtonVariant::Accent : ButtonVariant::Standard;
            }
            mark_needs_paint();
        }
    }

    [[nodiscard]] bool checked() const noexcept { return m_data.checked; }
    [[nodiscard]] bool is_toggleable() const noexcept { return m_data.toggleable; }

    // ==================== 通用样式配置转发 (转发给 Style Layer) ====================
    [[nodiscard]] ButtonVariant variant() const noexcept { return m_style_config.variant; }
    void set_variant(ButtonVariant v) {
        if (m_style_config.variant != v) {
            m_style_config.variant = v;
            mark_needs_paint();
        }
    }

    [[nodiscard]] ButtonSize size_mode() const noexcept { return m_style_config.size; }
    void set_size_mode(ButtonSize s) {
        if (m_style_config.size != s) {
            m_style_config.size = s;
            mark_needs_layout();
        }
    }

    [[nodiscard]] bool svg_preserve_color() const noexcept { return m_style_config.svg_preserve_color; }
    void set_svg_preserve_color(bool preserve) {
        if (m_style_config.svg_preserve_color != preserve) {
            m_style_config.svg_preserve_color = preserve;
            mark_needs_paint();
        }
    }

    [[nodiscard]] float image_size() const noexcept { return m_style_config.image_size; }
    void set_image_size(float sz) {
        const float clamped = (sz > 0.0f) ? sz : 0.0f;
        if (std::abs(m_style_config.image_size - clamped) > 0.001f) {
            m_style_config.image_size = clamped;
            mark_needs_layout();
        }
    }

    [[nodiscard]] float image_corner_radius() const noexcept { return m_style_config.image_corner_radius; }
    void set_image_corner_radius(float r) {
        const float clamped = std::max(0.0f, r);
        if (std::abs(m_style_config.image_corner_radius - clamped) > 0.001f) {
            m_style_config.image_corner_radius = clamped;
            mark_needs_paint();
        }
    }

    [[nodiscard]] ButtonIconPlacement icon_placement() const noexcept { return m_style_config.icon_placement; }
    void set_icon_placement(ButtonIconPlacement placement) {
        if (m_style_config.icon_placement != placement) {
            m_style_config.icon_placement = placement;
            mark_needs_layout();
        }
    }

    [[nodiscard]] float custom_icon_gap() const noexcept { return m_style_config.icon_gap; }
    void set_icon_gap(float gap) {
        if (std::abs(m_style_config.icon_gap - gap) > 0.001f) {
            m_style_config.icon_gap = gap;
            mark_needs_layout();
        }
    }

    [[nodiscard]] bool text_wrap() const noexcept { return m_style_config.text_wrap; }
    void set_text_wrap(bool wrap) {
        if (m_style_config.text_wrap != wrap) {
            m_style_config.text_wrap = wrap;
            mark_needs_layout();
        }
    }

    [[nodiscard]] float max_width() const noexcept { return m_style_config.max_width; }
    void set_max_width(float max_w) {
        if (std::abs(m_style_config.max_width - max_w) > 0.001f) {
            m_style_config.max_width = max_w;
            mark_needs_layout();
        }
    }

    void set_corner_radii(float tl, float tr, float br, float bl) {
        m_style_config.custom_radii = {tl, tr, br, bl};
        mark_needs_paint();
    }

    void set_border_width(float bw) {
        m_style_config.border_width = bw;
        m_style_config.border_width_explicit = true;
        mark_needs_paint();
    }

    void set_forced_pressed(bool forced) {
        if (m_forced_pressed != forced) {
            m_forced_pressed = forced;
            mark_needs_paint();
        }
    }

    [[nodiscard]] bool pointer_reveal_enabled() const noexcept {
        return ThemeContext::current().resolve_pointer_reveal(m_style_config.enable_pointer_reveal);
    }
    void set_pointer_reveal_enabled(std::optional<bool> enabled) {
        if (m_style_config.enable_pointer_reveal != enabled) {
            m_style_config.enable_pointer_reveal = enabled;
            if (!pointer_reveal_enabled()) {
                dispatch_style_event(ButtonStyleEvent{ButtonStyleEvent::Kind::StateReset});
            }
            mark_needs_paint();
        }
    }

    void set_enable_ripple(bool e) { m_style_config.enable_ripple = e; }

    void set_tactile_press(bool enabled, float press_scale = 0.962f, float tilt_shift = 3.0f) {
        m_style_config.tactile_press = enabled;
        m_style_config.tactile_press_scale = press_scale;
        m_style_config.tactile_tilt_shift = tilt_shift;
        mark_needs_paint();
    }
    [[nodiscard]] bool tactile_press_enabled() const noexcept { return m_style_config.tactile_press; }

    void apply_custom_overrides(std::optional<Color> bg,
                                std::optional<Color> hover,
                                std::optional<Color> active,
                                std::optional<Color> txt,
                                std::optional<Color> border,
                                std::optional<float> h,
                                std::optional<float> radius,
                                std::optional<EdgeInsets> pad,
                                std::optional<float> font_sz,
                                float border_w,
                                bool border_w_explicit);

    void set_custom_height(float h) { m_style_config.custom_height = (h > 0.0f) ? std::optional<float>(h) : std::nullopt; mark_needs_layout(); }
    void set_custom_corner_radius(float r) { m_style_config.custom_radius = (r > 0.0f) ? std::optional<float>(r) : std::nullopt; mark_needs_paint(); }
    void set_custom_padding(EdgeInsets pad) { m_style_config.custom_padding = (pad.left >= 0.0f) ? std::optional<EdgeInsets>(pad) : std::nullopt; mark_needs_layout(); }
    void set_custom_background(Color c) { m_style_config.custom_bg = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_hover_color(Color c) { m_style_config.custom_hover = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_active_color(Color c) { m_style_config.custom_active = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_text_color(Color c) { m_style_config.custom_text = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_border_color(Color c) { m_style_config.custom_border = (c.r >= 0.0f) ? std::optional<Color>(c) : std::nullopt; mark_needs_paint(); }
    void set_custom_border_width(float bw) { m_style_config.border_width = bw; m_style_config.border_width_explicit = (bw >= 0.0f); mark_needs_layout(); }
    void set_custom_font_size(float fs) { m_style_config.custom_font_size = (fs > 0.0f) ? std::optional<float>(fs) : std::nullopt; mark_needs_layout(); }

    // ==================== 样式查询转发 ====================
    [[nodiscard]] ResolvedButtonStyle resolve_current_style() const;

    [[nodiscard]] float font_size() const noexcept {
        return m_style ? m_style->resolved_font_size(m_style_config, effective_state(), ThemeContext::current()) : 13.5f;
    }

    [[nodiscard]] Color text_color() const noexcept {
        return m_style ? m_style->resolved_text_color(m_style_config, effective_state(), ThemeContext::current()) : Color::white();
    }

    [[nodiscard]] float surface_corner_radius() const noexcept override {
        return m_style ? m_style->surface_corner_radius(m_style_config, effective_state(), ThemeContext::current()) : 4.0f;
    }

    // ==================== 布局与绘制（完全委托给 Style 层） ====================
    void perform_layout() override;
    void paint(PaintContext& context) override;

    // ==================== 命中测试 ====================
    bool hit_test(HitTestResult& result, PointF position) override {
        if (bounds().contains(position)) {
            result.add(this, position);
            return true;
        }
        return false;
    }

    bool hit_test_touch(HitTestResult& result, PointF position) override {
        if (touch::expand_hit_rect_for_touch(bounds(), touch::kMinTargetSize).contains(position)) {
            result.add(this, position);
            return true;
        }
        return false;
    }

    // ==================== 逻辑层事件回调 ====================
    void set_click_handler(Fn<void()> cb) { m_on_click = std::move(cb); }
    void set_double_click_handler(Fn<void()> cb) { m_on_double_click = std::move(cb); }
    void set_press_handler(Fn<void()> cb) { m_on_press = std::move(cb); }
    void set_release_handler(Fn<void()> cb) { m_on_release = std::move(cb); }
    void set_on_checked_change(Fn<void(bool)> cb) { m_on_checked_change = std::move(cb); }

    void wrap_on_change(Fn<void(bool)> extra) {
        auto prev = std::move(m_on_checked_change);
        m_on_checked_change = [prev = std::move(prev), extra = std::move(extra)](bool v) {
            if (extra) extra(v);
            if (prev) prev(v);
        };
    }

    void toggle();
    void trigger_activate();

    // ==================== 焦点与无障碍语义 ====================
    [[nodiscard]] bool is_focus_disabled() const noexcept override {
        return m_state.is_disabled || m_state.is_loading;
    }

    void describe_semantics(SemanticInfo& out) const override {
        out.role = m_data.toggleable ? A11yRole::ToggleButton : A11yRole::Button;
        out.name = m_data.text.empty() ? m_data.icon : m_data.text;
        if (m_state.is_disabled || m_state.is_loading) out.state |= A11yState_Disabled;
        if (m_data.toggleable && m_data.checked) out.state |= A11yState_Checked;
    }

    bool perform_a11y_action(const A11yAction& action) override {
        if (m_state.is_disabled || m_state.is_loading) return false;
        if (action.kind == A11yActionKind::Invoke || action.kind == A11yActionKind::Toggle) {
            trigger_activate();
            return true;
        }
        return false;
    }

private:
    void setup_behavior();
    void dispatch_style_event(const ButtonStyleEvent& ev);
    void handle_click_and_double_click(PointF local_pos);
    [[nodiscard]] ButtonInteractiveState effective_state() const noexcept;

    // 逻辑层状态与手势
    TapGestureRecognizer m_tap_recognizer{nullptr};
    bool m_arena_tap_active{false};
    bool m_forced_pressed{false};
    bool m_has_last_click{false};
    std::chrono::steady_clock::time_point m_last_click_time{};
    PointF m_last_click_pos{0.0f, 0.0f};

    // 三层分离：纯数据 + 交互状态 + 样式配置 + 可插拔样式实例
    ButtonData m_data;
    ButtonInteractiveState m_state;
    ButtonStyleConfig m_style_config;
    std::unique_ptr<IButtonStyle> m_style;
    uintptr_t m_style_tag{0};
    std::shared_ptr<RenderBox> m_child_box{};

    // 纯逻辑层事件回调
    Fn<void()> m_on_click{nullptr};
    Fn<void()> m_on_double_click{nullptr};
    Fn<void()> m_on_press{nullptr};
    Fn<void()> m_on_release{nullptr};
    Fn<void(bool)> m_on_checked_change{nullptr};
};

class ButtonWidget;

// ==============================================================================
// Button DSL 描述与流式包装
// ==============================================================================
struct ButtonProps {
    // 数据字段
    std::string text{""};
    std::string icon{""};
    std::string svg_path{""};
    std::string svg_xml{""};
    std::string svg_file{""};
    std::shared_ptr<ImageBuffer> image{};
    std::string image_src{""};
    bool disabled{false};
    bool loading{false};
    bool focusable{true};
    bool toggleable{false};
    bool checked{false};
    WidgetPtr child{nullptr};

    // 逻辑事件回调
    Fn<void()> on_click{nullptr};
    Fn<void()> on_double_click{nullptr};
    Fn<void()> on_press{nullptr};
    Fn<void()> on_release{nullptr};
    Fn<void(bool)> on_checked_change{nullptr};

    // 可插拔样式工厂（为空时自动走 StyleScope > StyleRegistry > FluentButtonStyle）
    StyleFactory<IButtonStyle> style_factory{nullptr};
    uintptr_t style_tag{0};

    // 通用样式覆写参数
    ButtonVariant variant{ButtonVariant::Standard};
    ButtonSize size{ButtonSize::Normal};
    float height{0.0f};
    float corner_radius{-1.0f};
    EdgeInsets padding{EdgeInsets(-1.0f, -1.0f)};
    Color background_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color hover_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color active_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color text_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    Color border_color{Color{-1.0f, -1.0f, -1.0f, -1.0f}};
    float border_width{-1.0f};
    float font_size{0.0f};
    bool enable_ripple{true};
    std::optional<bool> enable_pointer_reveal{std::nullopt};
    bool tactile_press{false};
    float tactile_press_scale{0.962f};
    float tactile_tilt_shift{3.0f};
    bool svg_preserve_color{false};
    float image_size{0.0f};
    float image_corner_radius{0.0f};
    ButtonIconPlacement icon_placement{ButtonIconPlacement::Leading};
    float icon_gap{-1.0f};
    bool text_wrap{false};
    float max_width{-1.0f};
};

// SwiftUI / Flutter 风格流式链式按钮控件 (Button)
class Button : public FluentMixin<Button, RenderButton> {
public:
    Button() = default;
    explicit Button(std::string text) { m_props.text = std::move(text); }

    KTUI_FLUENT_PROP(Button, m_props.text, text, std::string) ///< 显示或编辑的文本内容
    KTUI_FLUENT_PROP(Button, m_props.icon, icon, std::string) ///< 图标字符或图标标识
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.variant, variant, ButtonVariant) ///< 控件视觉外观变体枚举
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.size, size, ButtonSize) ///< 预设尺寸规格或控件宽高
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.height, height, float) ///< 显式高度（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.corner_radius, corner_radius, float) ///< 统一圆角半径（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.background_color, background_color, Color) ///< 背景填充颜色
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.hover_color, hover_color, Color) ///< 鼠标悬停态背景色
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.active_color, active_color, Color) ///< 鼠标按压激活态背景色
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.text_color, text_color, Color) ///< 文字前景色
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.border_color, border_color, Color) ///< 边框颜色
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.border_width, border_width, float) ///< 边框描边宽度（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.font_size, font_size, float) ///< 文本字号（逻辑像素）
    KTUI_FLUENT_PROP(Button, m_props.on_click, on_click, Fn<void()>) ///< 点击或键盘激活（Space/Enter）时触发的回调
    KTUI_FLUENT_PROP(Button, m_props.on_double_click, on_double_click, Fn<void()>) ///< 鼠标双击时触发的回调
    KTUI_FLUENT_PROP(Button, m_props.on_press, on_press, Fn<void()>) ///< 指针按下瞬间触发的回调
    KTUI_FLUENT_PROP(Button, m_props.on_release, on_release, Fn<void()>) ///< 指针按压释放时触发的回调
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.disabled, disabled, bool) ///< 是否禁用控件（禁用后不响应输入并降低对比度）
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.loading, loading, bool) ///< 是否处于加载中状态（禁用点击并显示加载指示）
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.focusable, focusable, bool) ///< 是否允许通过 Tab 键或点击获得键盘焦点
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.enable_ripple, enable_ripple, bool) ///< 是否启用点击水波纹动效
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.tactile_press, tactile_press, bool) ///< 是否启用触感按压弹簧缩放与倾斜微动效
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.tactile_press_scale, tactile_press_scale, float) ///< 按压瞬间缩放比例
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.tactile_tilt_shift, tactile_tilt_shift, float) ///< 按压点偏移倾斜幅度
    KTUI_FLUENT_PROP(Button, m_props.svg_path, svg_path, std::string) ///< SVG 路径 data 字符串或内置图标标识
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.toggleable, toggleable, bool) ///< 是否允许作为开关锁存按钮切换选中态
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.checked, checked, bool) ///< 当前是否处于勾选/选中状态
    KTUI_FLUENT_PROP(Button, m_props.on_checked_change, on_checked_change, Fn<void(bool)>) ///< 勾选/选中状态变化时触发的回调
    KTUI_FLUENT_PROP(Button, m_props.svg_xml, svg_xml, std::string) ///< 完整 SVG XML 字符串
    KTUI_FLUENT_PROP(Button, m_props.svg_file, svg_file, std::string) ///< SVG 矢量图标文件路径
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.svg_preserve_color, svg_preserve_color, bool) ///< 是否保留 SVG 原始多色不被主题覆盖
    KTUI_FLUENT_PROP(Button, m_props.image, image, std::shared_ptr<ImageBuffer>) ///< 已解码的内存图像缓冲区（ImageBuffer）
    KTUI_FLUENT_PROP(Button, m_props.image_src, image_src, std::string) ///< 图片文件路径或资源标识
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.image_size, image_size, float) ///< 按钮内配图显示尺寸
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.image_corner_radius, image_corner_radius, float) ///< 内部配图圆角半径
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.icon_placement, icon_placement, ButtonIconPlacement) ///< 图标相对按钮文字的排布方位（左/右/上/下）
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.icon_gap, icon_gap, float) ///< 图标与文本之间的像素间距
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.text_wrap, text_wrap, bool) ///< 按钮文字过长时是否允许自动换行
    KTUI_FLUENT_PROP_NOEXCEPT(Button, m_props.max_width, max_width, float) ///< 最大宽度约束（逻辑像素）
    KTUI_FLUENT_PROP(Button, m_props.child, child, WidgetPtr) ///< 嵌套的单个子控件

    // 单控件样式注入：Button("OK").style<MaterialButtonStyle>()
    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IButtonStyle> && std::default_initializable<ConcreteStyle>
    Button& style() & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        m_props.style_factory = []() -> std::unique_ptr<IButtonStyle> {
            return std::make_unique<ConcreteStyle>();
        };
        m_props.style_tag = RenderButton::style_type_tag<ConcreteStyle>();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IButtonStyle> && std::default_initializable<ConcreteStyle>
    Button&& style() && {
        style<ConcreteStyle>();
        return std::move(*this);
    }

    // 单控件带参样式注入：Button("OK").style(MaterialButtonStyle{.elevation = 4.0f})
    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IButtonStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    Button& style(ConcreteStyle&& prototype) & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        using T = std::decay_t<ConcreteStyle>;
        m_props.style_factory = [proto = T(std::forward<ConcreteStyle>(prototype))]() -> std::unique_ptr<IButtonStyle> {
            return std::make_unique<T>(proto);
        };
        m_props.style_tag = RenderButton::next_instance_style_tag();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IButtonStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    Button&& style(ConcreteStyle&& prototype) && {
        style(std::forward<ConcreteStyle>(prototype));
        return std::move(*this);
    }

    Button& style_factory(StyleFactory<IButtonStyle> factory) & { ///< 为当前单控件注入自定义样式工厂函数
        m_props.style_factory = std::move(factory);
        m_props.style_tag = RenderButton::next_instance_style_tag();
        return *this;
    }
    Button&& style_factory(StyleFactory<IButtonStyle> factory) && {
        style_factory(std::move(factory));
        return std::move(*this);
    }

    Button& padding(EdgeInsets pad) & noexcept { m_props.padding = pad; return *this; } ///< 设置内边距（支持单值、双值及四边）
    Button&& padding(EdgeInsets pad) && noexcept { m_props.padding = pad; return std::move(*this); }
    Button& padding(float all) & noexcept { m_props.padding = EdgeInsets(all); return *this; } ///< 设置内边距（支持单值、双值及四边）
    Button&& padding(float all) && noexcept { m_props.padding = EdgeInsets(all); return std::move(*this); }
    Button& padding(float v, float h) & noexcept { m_props.padding = EdgeInsets(v, h); return *this; } ///< 设置内边距（支持单值、双值及四边）
    Button&& padding(float v, float h) && noexcept { m_props.padding = EdgeInsets(v, h); return std::move(*this); }
    Button& padding(float t, float r, float b, float l) & noexcept { m_props.padding = EdgeInsets(t, r, b, l); return *this; } ///< 设置内边距（支持单值、双值及四边）
    Button&& padding(float t, float r, float b, float l) && noexcept { m_props.padding = EdgeInsets(t, r, b, l); return std::move(*this); }

    Button& pointer_reveal(bool enabled) & noexcept { m_props.enable_pointer_reveal = enabled; return *this; } ///< 开启/关闭鼠标光晕跟随效果（Pointer Reveal）
    Button&& pointer_reveal(bool enabled) && noexcept { m_props.enable_pointer_reveal = enabled; return std::move(*this); }

    operator WidgetPtr() const&;
    operator WidgetPtr() &&;

private:
    ButtonProps m_props;
};

// ButtonWidget 声明式包装组件
class ButtonWidget : public Widget {
public:
    explicit ButtonWidget(const ButtonProps& desc) : m_desc(desc) {}
    explicit ButtonWidget(ButtonProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~ButtonWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderButton>();
        if (m_desc.style_factory) {
            node->set_style(m_desc.style_factory(), m_desc.style_tag);
        }
        auto cb = m_desc.child ? m_desc.child->create_render_node() : nullptr;
        if (m_desc.child && cb) {
            m_desc.child->set_render_node(cb);
        }
        node->set_child_box(std::move(cb));
        apply_desc_to_node(node);
        apply_bindings(node);
        return node;
    }

    void update_render_node(std::shared_ptr<RenderBox> node) override {
        if (auto btn = std::static_pointer_cast<RenderButton>(node)) {
            if (m_desc.style_factory && btn->style_tag() != m_desc.style_tag) {
                btn->set_style(m_desc.style_factory(), m_desc.style_tag);
            }
            reconcile_single_child(
                m_desc.child, *btn,
                [](const RenderButton& n) -> const std::shared_ptr<RenderBox>& { return n.child_box(); },
                [](RenderButton& n, std::shared_ptr<RenderBox> c) { n.set_child_box(std::move(c)); });
            apply_desc_to_node(btn);
        }
        apply_bindings(node);
    }

    [[nodiscard]] const ButtonProps& desc() const noexcept { return m_desc; }

private:
    void apply_desc_to_node(const std::shared_ptr<RenderButton>& node) {
        node->set_text(m_desc.text);
        node->set_icon(m_desc.icon);
        node->set_svg_path(m_desc.svg_path);
        node->set_svg_xml(m_desc.svg_xml);
        node->set_svg_file(m_desc.svg_file);
        node->set_svg_preserve_color(m_desc.svg_preserve_color);
        if (m_desc.image) {
            node->set_image(m_desc.image);
        } else if (!m_desc.image_src.empty()) {
            node->set_image_src(m_desc.image_src);
        } else {
            node->set_image(nullptr);
        }
        node->set_image_size(m_desc.image_size);
        node->set_image_corner_radius(m_desc.image_corner_radius);
        node->set_icon_placement(m_desc.icon_placement);
        node->set_icon_gap(m_desc.icon_gap);
        node->set_text_wrap(m_desc.text_wrap);
        node->set_max_width(m_desc.max_width);
        node->set_variant(m_desc.variant);
        node->set_size_mode(m_desc.size);
        node->set_click_handler(m_desc.on_click);
        node->set_double_click_handler(m_desc.on_double_click);
        node->set_press_handler(m_desc.on_press);
        node->set_release_handler(m_desc.on_release);
        node->set_toggleable(m_desc.toggleable);
        if (m_desc.toggleable) {
            if (!has_bindings()) node->set_checked(m_desc.checked);
            node->set_on_checked_change(m_desc.on_checked_change);
        }
        node->set_loading(m_desc.loading);
        node->set_disabled(m_desc.disabled);
        node->set_focusable(m_desc.focusable);
        node->set_enable_ripple(m_desc.enable_ripple);
        node->set_pointer_reveal_enabled(m_desc.enable_pointer_reveal);
        node->set_tactile_press(m_desc.tactile_press, m_desc.tactile_press_scale, m_desc.tactile_tilt_shift);

        std::optional<Color> bg = (m_desc.background_color.r >= 0.0f) ? std::optional<Color>(m_desc.background_color) : std::nullopt;
        std::optional<Color> hover = (m_desc.hover_color.r >= 0.0f) ? std::optional<Color>(m_desc.hover_color) : std::nullopt;
        std::optional<Color> active = (m_desc.active_color.r >= 0.0f) ? std::optional<Color>(m_desc.active_color) : std::nullopt;
        std::optional<Color> txt = (m_desc.text_color.r >= 0.0f) ? std::optional<Color>(m_desc.text_color) : std::nullopt;
        std::optional<Color> border = (m_desc.border_color.r >= 0.0f) ? std::optional<Color>(m_desc.border_color) : std::nullopt;
        std::optional<float> h = (m_desc.height > 0.0f) ? std::optional<float>(m_desc.height) : std::nullopt;
        std::optional<float> radius = (m_desc.corner_radius >= 0.0f) ? std::optional<float>(m_desc.corner_radius) : std::nullopt;
        std::optional<EdgeInsets> pad = (m_desc.padding.left >= 0.0f) ? std::optional<EdgeInsets>(m_desc.padding) : std::nullopt;
        std::optional<float> font_sz = (m_desc.font_size > 0.0f) ? std::optional<float>(m_desc.font_size) : std::nullopt;
        bool border_w_explicit = (m_desc.border_width >= 0.0f);

        node->apply_custom_overrides(bg, hover, active, txt, border, h, radius, pad, font_sz, m_desc.border_width, border_w_explicit);
        node->mark_needs_layout();
    }

    ButtonProps m_desc;
};

KTUI_NOINLINE inline Button::operator WidgetPtr() const& {
    return finalize_widget(make_widget<ButtonWidget>(m_props));
}
KTUI_NOINLINE inline Button::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<ButtonWidget>(std::move(m_props)));
}

// ==================== 双向绑定与 ToggleButton 轻量语法糖 ====================
using RenderToggleButton = RenderButton;

inline void ktui_bind_two_way(const std::shared_ptr<RenderButton>& node, Property<bool>& prop, BindingGroup& bg) {
    auto guard = std::make_shared<bool>(false);
    node->set_toggleable(true);
    node->set_checked(prop.get());
    std::weak_ptr<RenderButton> weak = node;
    bg.subscribe(prop, [weak, guard](bool v) {
        if (!*guard) {
            if (auto n = weak.lock()) n->set_checked(v);
        }
    });
    Property<bool>* p = &prop;
    auto alive = prop.alive_token();
    node->wrap_on_change([p, guard, alive](bool v) {
        *guard = true;
        if (auto ag = alive.lock(); ag && *ag) { p->set(v); }
        *guard = false;
    });
}

class ToggleButton : public FluentMixin<ToggleButton, RenderButton> {
public:
    ToggleButton() = default;
    explicit ToggleButton(std::string text) { m_props.text = std::move(text); }

    KTUI_FLUENT_PROP(ToggleButton, m_props.text, text, std::string) ///< 显示或编辑的文本内容
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.checked, checked, bool) ///< 当前是否处于勾选/选中状态
    KTUI_FLUENT_PROP(ToggleButton, m_props.svg_path, svg_path, std::string) ///< SVG 路径 data 字符串或内置图标标识
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.disabled, disabled, bool) ///< 是否禁用控件（禁用后不响应输入并降低对比度）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.tactile_press, tactile_press, bool) ///< 是否启用触感按压弹簧缩放与倾斜微动效
    KTUI_FLUENT_PROP(ToggleButton, m_props.on_checked_change, on_change, Fn<void(bool)>) ///< 值或选中状态发生变化时触发的回调
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.size, size, ButtonSize) ///< 预设尺寸规格或控件宽高
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.height, height, float) ///< 显式高度（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.corner_radius, corner_radius, float) ///< 统一圆角半径（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.font_size, font_size, float) ///< 文本字号（逻辑像素）
    KTUI_FLUENT_PROP(ToggleButton, m_props.svg_xml, svg_xml, std::string) ///< 完整 SVG XML 字符串
    KTUI_FLUENT_PROP(ToggleButton, m_props.svg_file, svg_file, std::string) ///< SVG 矢量图标文件路径
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.svg_preserve_color, svg_preserve_color, bool) ///< 是否保留 SVG 原始多色不被主题覆盖
    KTUI_FLUENT_PROP(ToggleButton, m_props.image, image, std::shared_ptr<ImageBuffer>) ///< 已解码的内存图像缓冲区（ImageBuffer）
    KTUI_FLUENT_PROP(ToggleButton, m_props.image_src, image_src, std::string) ///< 图片文件路径或资源标识
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.image_size, image_size, float) ///< 按钮内配图显示尺寸
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.image_corner_radius, image_corner_radius, float) ///< 内部配图圆角半径
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.icon_placement, icon_placement, ButtonIconPlacement) ///< 图标相对按钮文字的排布方位（左/右/上/下）
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.icon_gap, icon_gap, float) ///< 图标与文本之间的像素间距
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.text_wrap, text_wrap, bool) ///< 按钮文字过长时是否允许自动换行
    KTUI_FLUENT_PROP_NOEXCEPT(ToggleButton, m_props.max_width, max_width, float) ///< 最大宽度约束（逻辑像素）
    KTUI_FLUENT_PROP(ToggleButton, m_props.child, child, WidgetPtr) ///< 嵌套的单个子控件

    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IButtonStyle> && std::default_initializable<ConcreteStyle>
    ToggleButton& style() & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        m_props.style_factory = []() -> std::unique_ptr<IButtonStyle> {
            return std::make_unique<ConcreteStyle>();
        };
        m_props.style_tag = RenderButton::style_type_tag<ConcreteStyle>();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IButtonStyle> && std::default_initializable<ConcreteStyle>
    ToggleButton&& style() && {
        style<ConcreteStyle>();
        return std::move(*this);
    }

    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IButtonStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    ToggleButton& style(ConcreteStyle&& prototype) & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        using T = std::decay_t<ConcreteStyle>;
        m_props.style_factory = [proto = T(std::forward<ConcreteStyle>(prototype))]() -> std::unique_ptr<IButtonStyle> {
            return std::make_unique<T>(proto);
        };
        m_props.style_tag = RenderButton::next_instance_style_tag();
        return *this;
    }
    template <typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IButtonStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    ToggleButton&& style(ConcreteStyle&& prototype) && {
        style(std::forward<ConcreteStyle>(prototype));
        return std::move(*this);
    }

    ToggleButton& padding(EdgeInsets pad) & noexcept { m_props.padding = pad; return *this; } ///< 设置内边距（支持单值、双值及四边）
    ToggleButton&& padding(EdgeInsets pad) && noexcept { m_props.padding = pad; return std::move(*this); }
    ToggleButton& padding(float all) & noexcept { m_props.padding = EdgeInsets(all); return *this; } ///< 设置内边距（支持单值、双值及四边）
    ToggleButton&& padding(float all) && noexcept { m_props.padding = EdgeInsets(all); return std::move(*this); }
    ToggleButton& padding(float v, float h) & noexcept { m_props.padding = EdgeInsets(v, h); return *this; } ///< 设置内边距（支持单值、双值及四边）
    ToggleButton&& padding(float v, float h) && noexcept { m_props.padding = EdgeInsets(v, h); return std::move(*this); }

    ToggleButton& pointer_reveal(bool enabled) & noexcept { m_props.enable_pointer_reveal = enabled; return *this; } ///< 开启/关闭鼠标光晕跟随效果（Pointer Reveal）
    ToggleButton&& pointer_reveal(bool enabled) && noexcept { m_props.enable_pointer_reveal = enabled; return std::move(*this); }

    operator WidgetPtr() const& {
        ButtonProps b = m_props;
        b.toggleable = true;
        return finalize_widget(make_widget<ButtonWidget>(std::move(b)));
    }

    operator WidgetPtr() && {
        m_props.toggleable = true;
        return std::move(*this).finalize_widget(make_widget<ButtonWidget>(std::move(m_props)));
    }

private:
    ButtonProps m_props;
};

} // namespace ktui
