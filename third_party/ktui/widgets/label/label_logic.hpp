#pragma once

#include "label_data.hpp"
#include "label_style.hpp"
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme_scope.hpp>
#include <ktui/tree/render_box.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>

namespace ktui {

// WinUI 3 语义标签渲染盒 (RenderLabel - Pure Logic Layer)
class RenderLabel : public RenderBox, public StyleHost {
public:
    RenderLabel() noexcept
        : m_style(StyleRegistry::create<ILabelStyle, FluentLabelStyle>()) {}

    ~RenderLabel() override = default;

    // StyleHost 接口实现
    void request_paint() override { mark_needs_paint(); }
    void request_layout() override { mark_needs_layout(); }

    void set_style(std::unique_ptr<ILabelStyle> style) {
        m_style = style ? std::move(style) : StyleRegistry::create<ILabelStyle, FluentLabelStyle>();
        mark_needs_layout();
        mark_needs_paint();
    }

    [[nodiscard]] ILabelStyle* style() const noexcept { return m_style.get(); }
    [[nodiscard]] const LabelData& data() const noexcept { return m_data; }

    InputMessageResult handle_input_message(const InputMessage& msg) override;

    void describe_semantics(SemanticInfo& out) const override {
        out.role = A11yRole::StaticText;
        out.name = m_data.text;
        if (m_data.disabled) out.state |= A11yState_Disabled;
    }

    void set_properties(const std::string& text,
                        LabelVariant variant,
                        bool pill,
                        bool required,
                        const std::string& svg_path,
                        float font_size_override,
                        bool disabled,
                        FontWeight font_weight = FontWeight::Regular,
                        bool bold = false,
                        bool italic = false,
                        bool underline = false,
                        bool strikethrough = false);

    void set_text(const std::string& t) { set_text_value(t); }
    void set_text_value(const std::string& t) {
        if (m_data.text != t) {
            m_data.text = t;
            mark_needs_layout();
        }
    }

    void set_variant(LabelVariant v) {
        if (m_data.variant != v) {
            m_data.variant = v;
            mark_needs_layout();
        }
    }
    void set_pill(bool p) {
        if (m_data.pill != p) {
            m_data.pill = p;
            mark_needs_layout();
        }
    }
    void set_required(bool r) {
        if (m_data.required != r) {
            m_data.required = r;
            mark_needs_layout();
        }
    }
    void set_disabled(bool d) {
        if (m_data.disabled != d) {
            m_data.disabled = d;
            mark_needs_paint();
        }
    }
    void set_font_weight(FontWeight w) {
        if (m_data.font_weight != w) {
            m_data.font_weight = w;
            mark_needs_layout();
        }
    }
    void set_bold(bool b) { set_font_weight(b ? FontWeight::Bold : FontWeight::Regular); }
    void set_italic(bool it) {
        if (m_data.italic != it) {
            m_data.italic = it;
            mark_needs_layout();
        }
    }
    void set_underline(bool ul) {
        if (m_data.underline != ul) {
            m_data.underline = ul;
            mark_needs_paint();
        }
    }
    void set_strikethrough(bool st) {
        if (m_data.strikethrough != st) {
            m_data.strikethrough = st;
            mark_needs_paint();
        }
    }

    [[nodiscard]] const std::string& text() const noexcept { return m_data.text; }

    void perform_layout() override;
    void paint(PaintContext& ctx) override;

private:
    LabelData m_data;
    std::unique_ptr<ILabelStyle> m_style;
};

struct LabelProps {
    std::string text{""};
    LabelVariant variant{LabelVariant::Body};
    bool pill{false};
    bool required{false};
    std::string svg_path{""};
    float font_size{0.0f};
    bool disabled{false};
    FontWeight font_weight{FontWeight::Regular};
    bool bold{false};
    bool italic{false};
    bool underline{false};
    bool strikethrough{false};
    std::function<std::unique_ptr<ILabelStyle>()> style_factory;
    uintptr_t style_tag{0};
};

// SwiftUI / Flutter 风格流式链式 WinUI 3 Label
class Label : public FluentMixin<Label, RenderLabel> {
public:
    Label() = default;
    explicit Label(std::string text) { m_props.text = std::move(text); }

    KTUI_FLUENT_PROP(Label, m_props.text, text, std::string) ///< 显示或编辑的文本内容
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.variant, variant, LabelVariant) ///< 控件视觉外观变体枚举
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.pill, pill, bool) ///< 是否以药丸全圆角胶囊外观渲染
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.required, required, bool) ///< 是否在标签旁显示必填标记（*）
    KTUI_FLUENT_PROP(Label, m_props.svg_path, svg_path, std::string) ///< SVG 路径 data 字符串或内置图标标识
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.font_size, font_size, float) ///< 文本字号（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.disabled, disabled, bool) ///< 是否禁用控件（禁用后不响应输入并降低对比度）
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.font_weight, font_weight, FontWeight) ///< 字体粗细字重
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.bold, bold, bool) ///< 是否以粗体显示文本
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.italic, italic, bool) ///< 是否以斜体显示文本
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.underline, underline, bool) ///< 是否添加下划线
    KTUI_FLUENT_PROP_NOEXCEPT(Label, m_props.strikethrough, strikethrough, bool) ///< 是否添加删除线

    // 方式 1: 按样式类型直接替换 (例如 Label("Title").style<CustomLabelStyle>())
    template<typename StyleT>
        requires std::derived_from<StyleT, ILabelStyle>
    Label& style() & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        m_props.style_factory = []() -> std::unique_ptr<ILabelStyle> {
            return std::make_unique<StyleT>();
        };
        m_props.style_tag = style_type_tag<StyleT>();
        return *this;
    }

    template<typename StyleT>
        requires std::derived_from<StyleT, ILabelStyle>
    Label&& style() && {
        return std::move(style<StyleT>());
    }

    // 方式 2: 传入带参数的自定义样式原型对象
    template<typename StyleT>
        requires std::derived_from<std::decay_t<StyleT>, ILabelStyle>
    Label& style(StyleT&& proto) & { ///< 为当前单控件注入自定义 I*Style 样式实现（最高优先级）
        auto shared_proto = std::make_shared<std::decay_t<StyleT>>(std::forward<StyleT>(proto));
        m_props.style_factory = [shared_proto]() -> std::unique_ptr<ILabelStyle> {
            return shared_proto->clone();
        };
        m_props.style_tag = next_instance_style_tag();
        return *this;
    }

    template<typename StyleT>
        requires std::derived_from<std::decay_t<StyleT>, ILabelStyle>
    Label&& style(StyleT&& proto) && {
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

    LabelProps m_props;
};

class LabelWidget : public Widget {
public:
    explicit LabelWidget(const LabelProps& desc) : m_desc(desc) {}
    explicit LabelWidget(LabelProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~LabelWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderLabel>();
        apply_style_to_node(node);
        apply(node);
        apply_bindings(node);
        return node;
    }

    void update_render_node(std::shared_ptr<RenderBox> node) override {
        if (auto lb = std::static_pointer_cast<RenderLabel>(node)) {
            apply_style_to_node(lb);
            apply(lb);
        }
        apply_bindings(node);
    }

private:
    void apply_style_to_node(const std::shared_ptr<RenderLabel>& node) {
        if (m_desc.style_factory && m_desc.style_tag != m_applied_style_tag) {
            node->set_style(m_desc.style_factory());
            m_applied_style_tag = m_desc.style_tag;
        }
    }

    void apply(const std::shared_ptr<RenderLabel>& lb) const {
        lb->set_properties(m_desc.text, m_desc.variant, m_desc.pill,
                           m_desc.required, m_desc.svg_path, m_desc.font_size, m_desc.disabled,
                           m_desc.font_weight, m_desc.bold, m_desc.italic,
                           m_desc.underline, m_desc.strikethrough);
    }

    LabelProps m_desc;
    uintptr_t m_applied_style_tag{0};
};

KTUI_NOINLINE inline Label::operator WidgetPtr() const& {
    return finalize_widget(make_widget<LabelWidget>(m_props));
}
KTUI_NOINLINE inline Label::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<LabelWidget>(std::move(m_props)));
}

} // namespace ktui
