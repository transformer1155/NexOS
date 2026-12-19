#pragma once

#include "vstack_data.hpp"
#include "vstack_style.hpp"
#include <initializer_list>
#include <ktui/tree/render_flex.hpp>

namespace ktui {

// 支持 Padding 的弹性容器渲染盒
class RenderFlexBox : public RenderFlex {
public:
    RenderFlexBox(FlexDirection direction,
                  JustifyContent justify = JustifyContent::FlexStart,
                  AlignItems align_items = AlignItems::FlexStart,
                  float gap = 6.0f,
                  EdgeInsets padding = EdgeInsets::zero()) noexcept
        : RenderFlex(direction, justify, align_items, gap), m_padding(padding) {}

    ~RenderFlexBox() override = default;

    InputMessageResult handle_input_message(const InputMessage& msg) override;

    void set_padding(EdgeInsets pad) noexcept {
        if (!(m_padding == pad)) {
            m_padding = pad;
            mark_needs_layout();
        }
    }

    [[nodiscard]] EdgeInsets padding() const noexcept { return m_padding; }

    void perform_layout() override;

    void set_child_boxes(std::vector<std::shared_ptr<RenderBox>> boxes);

    [[nodiscard]] const std::vector<std::shared_ptr<RenderBox>>& child_boxes() const noexcept {
        return m_child_boxes;
    }

private:
    EdgeInsets m_padding{EdgeInsets::zero()};
    std::vector<std::shared_ptr<RenderBox>> m_child_boxes;
};

struct VStackProps {
    JustifyContent justify{JustifyContent::FlexStart};
    AlignItems align_items{AlignItems::Stretch};
    float spacing{6.0f};
    EdgeInsets padding{EdgeInsets::zero()};
    bool reverse{false};
    std::vector<WidgetPtr> children{};
};

class VStackWidget;

// SwiftUI / Flutter 风格流式链式垂直弹性容器 (VStack)
// 直接 VStack { child1, child2 }.spacing(16.0f).padding(20.0f)
class VStack : public FluentMixin<VStack, RenderFlexBox> {
public:
    VStack() = default;
    VStack(std::initializer_list<WidgetPtr> items) {
        m_props.children.assign(items.begin(), items.end());
    }
    explicit VStack(std::vector<WidgetPtr> items) {
        m_props.children = std::move(items);
    }

    KTUI_FLUENT_PROP_NOEXCEPT(VStack, m_props.justify, justify, JustifyContent) ///< 主轴方向子控件的分布对齐方式
    KTUI_FLUENT_PROP_NOEXCEPT(VStack, m_props.align_items, align, AlignItems) ///< 交叉轴对齐方式（align_items 的简写）
    KTUI_FLUENT_PROP_NOEXCEPT(VStack, m_props.align_items, align_items, AlignItems) ///< 子控件在交叉轴上的对齐方式
    KTUI_FLUENT_PROP_NOEXCEPT(VStack, m_props.spacing, spacing, float) ///< 相邻子控件间距（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(VStack, m_props.reverse, reverse, bool) ///< 是否反转线性容器内子控件的排列顺序
    KTUI_FLUENT_PROP(VStack, m_props.children, children, std::vector<WidgetPtr>) ///< 子控件或子节点集合

    VStack& padding(EdgeInsets pad) & noexcept { m_props.padding = pad; return *this; } ///< 设置内边距（支持单值、双值及四边）
    VStack&& padding(EdgeInsets pad) && noexcept { m_props.padding = pad; return std::move(*this); }
    VStack& padding(float all) & noexcept { m_props.padding = EdgeInsets(all); return *this; } ///< 设置内边距（支持单值、双值及四边）
    VStack&& padding(float all) && noexcept { m_props.padding = EdgeInsets(all); return std::move(*this); }
    VStack& padding(float vertical, float horizontal) & noexcept { m_props.padding = EdgeInsets(vertical, horizontal); return *this; } ///< 设置内边距（支持单值、双值及四边）
    VStack&& padding(float vertical, float horizontal) && noexcept { m_props.padding = EdgeInsets(vertical, horizontal); return std::move(*this); }
    VStack& padding(float top, float right, float bottom, float left) & noexcept { ///< 设置内边距（支持单值、双值及四边）
        m_props.padding = EdgeInsets(top, right, bottom, left);
        return *this;
    }
    VStack&& padding(float top, float right, float bottom, float left) && noexcept {
        m_props.padding = EdgeInsets(top, right, bottom, left);
        return std::move(*this);
    }

    VStack& add(WidgetPtr child) & { ///< 追加子控件
        if (child) m_props.children.push_back(std::move(child));
        return *this;
    }
    VStack&& add(WidgetPtr child) && {
        if (child) m_props.children.push_back(std::move(child));
        return std::move(*this);
    }

    operator WidgetPtr() const&;
    operator WidgetPtr() &&;

private:
    VStackProps m_props;
};

// VStackWidget 包装实现
class VStackWidget : public Widget {
public:
    explicit VStackWidget(const VStackProps& desc) : m_desc(desc) {}
    explicit VStackWidget(VStackProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~VStackWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderFlexBox>(
            m_desc.reverse ? FlexDirection::ColumnReverse : FlexDirection::Column,
            m_desc.justify,
            m_desc.align_items,
            m_desc.spacing,
            m_desc.padding
        );

        m_child_render_boxes.clear();
        m_child_render_boxes.reserve(m_desc.children.size());

        for (auto& w : m_desc.children) {
            if (w) {
                auto child_box = w->create_render_node();
                w->set_render_node(child_box);
                m_child_render_boxes.push_back(child_box);
            }
        }
        node->set_child_boxes(m_child_render_boxes);
        apply_bindings(node);
        return node;
    }

    void update_render_node(std::shared_ptr<RenderBox> node) override {
        if (auto flex_box = std::static_pointer_cast<RenderFlexBox>(node)) {
            flex_box->set_direction(m_desc.reverse ? FlexDirection::ColumnReverse : FlexDirection::Column);
            flex_box->set_justify(m_desc.justify);
            flex_box->set_align_items(m_desc.align_items);
            flex_box->set_gap(m_desc.spacing);
            flex_box->set_padding(m_desc.padding);

            // 增量同步子节点
            m_child_render_boxes.clear();
            m_child_render_boxes.reserve(m_desc.children.size());
            for (auto& w : m_desc.children) {
                if (w) {
                    auto existing = w->render_node();
                    if (!existing) {
                        existing = w->create_render_node();
                        w->set_render_node(existing);
                    } else {
                        w->update_render_node(existing);
                    }
                    m_child_render_boxes.push_back(existing);
                }
            }
            flex_box->set_child_boxes(m_child_render_boxes);
        }
        apply_bindings(node);
    }

    [[nodiscard]] const VStackProps& desc() const noexcept { return m_desc; }

private:
    VStackProps m_desc;
    std::vector<std::shared_ptr<RenderBox>> m_child_render_boxes;
};

KTUI_NOINLINE inline VStack::operator WidgetPtr() const& {
    return finalize_widget(make_widget<VStackWidget>(m_props));
}
KTUI_NOINLINE inline VStack::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<VStackWidget>(std::move(m_props)));
}
} // namespace ktui
