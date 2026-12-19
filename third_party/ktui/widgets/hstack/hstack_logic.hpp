#pragma once

#include "hstack_data.hpp"
#include "hstack_style.hpp"
#include "../vstack/vstack_logic.hpp"

namespace ktui {

struct HStackProps {
    JustifyContent justify{JustifyContent::FlexStart};
    AlignItems align_items{AlignItems::Center}; // 水平栏桌面默认垂直居中
    float spacing{6.0f};
    EdgeInsets padding{EdgeInsets::zero()};
    bool reverse{false};
    std::vector<WidgetPtr> children{};
};

class HStackWidget;

// SwiftUI / Flutter 风格流式链式水平弹性容器 (HStack)
// 直接 HStack { child1, child2 }.spacing(8.0f).align(AlignItems::Center)
class HStack : public FluentMixin<HStack, RenderFlexBox> {
public:
    HStack() = default;
    HStack(std::initializer_list<WidgetPtr> items) {
        m_props.children.assign(items.begin(), items.end());
    }
    explicit HStack(std::vector<WidgetPtr> items) {
        m_props.children = std::move(items);
    }

    KTUI_FLUENT_PROP_NOEXCEPT(HStack, m_props.justify, justify, JustifyContent) ///< 主轴方向子控件的分布对齐方式
    KTUI_FLUENT_PROP_NOEXCEPT(HStack, m_props.align_items, align, AlignItems) ///< 交叉轴对齐方式（align_items 的简写）
    KTUI_FLUENT_PROP_NOEXCEPT(HStack, m_props.align_items, align_items, AlignItems) ///< 子控件在交叉轴上的对齐方式
    KTUI_FLUENT_PROP_NOEXCEPT(HStack, m_props.spacing, spacing, float) ///< 相邻子控件间距（逻辑像素）
    KTUI_FLUENT_PROP_NOEXCEPT(HStack, m_props.reverse, reverse, bool) ///< 是否反转线性容器内子控件的排列顺序
    KTUI_FLUENT_PROP(HStack, m_props.children, children, std::vector<WidgetPtr>) ///< 子控件或子节点集合

    HStack& padding(EdgeInsets pad) & noexcept { m_props.padding = pad; return *this; } ///< 设置内边距（支持单值、双值及四边）
    HStack&& padding(EdgeInsets pad) && noexcept { m_props.padding = pad; return std::move(*this); }
    HStack& padding(float all) & noexcept { m_props.padding = EdgeInsets(all); return *this; } ///< 设置内边距（支持单值、双值及四边）
    HStack&& padding(float all) && noexcept { m_props.padding = EdgeInsets(all); return std::move(*this); }
    HStack& padding(float vertical, float horizontal) & noexcept { m_props.padding = EdgeInsets(vertical, horizontal); return *this; } ///< 设置内边距（支持单值、双值及四边）
    HStack&& padding(float vertical, float horizontal) && noexcept { m_props.padding = EdgeInsets(vertical, horizontal); return std::move(*this); }
    HStack& padding(float top, float right, float bottom, float left) & noexcept { ///< 设置内边距（支持单值、双值及四边）
        m_props.padding = EdgeInsets(top, right, bottom, left);
        return *this;
    }
    HStack&& padding(float top, float right, float bottom, float left) && noexcept {
        m_props.padding = EdgeInsets(top, right, bottom, left);
        return std::move(*this);
    }

    HStack& add(WidgetPtr child) & { ///< 追加子控件
        if (child) m_props.children.push_back(std::move(child));
        return *this;
    }
    HStack&& add(WidgetPtr child) && {
        if (child) m_props.children.push_back(std::move(child));
        return std::move(*this);
    }

    operator WidgetPtr() const&;
    operator WidgetPtr() &&;

private:
    HStackProps m_props;
};

// HStackWidget 包装实现
class HStackWidget : public Widget {
public:
    explicit HStackWidget(const HStackProps& desc) : m_desc(desc) {}
    explicit HStackWidget(HStackProps&& desc) noexcept : m_desc(std::move(desc)) {}
    ~HStackWidget() override = default;

    std::shared_ptr<RenderBox> create_render_node() override {
        auto node = make_render_node<RenderFlexBox>(
            m_desc.reverse ? FlexDirection::RowReverse : FlexDirection::Row,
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
            flex_box->set_direction(m_desc.reverse ? FlexDirection::RowReverse : FlexDirection::Row);
            flex_box->set_justify(m_desc.justify);
            flex_box->set_align_items(m_desc.align_items);
            flex_box->set_gap(m_desc.spacing);
            flex_box->set_padding(m_desc.padding);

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

    [[nodiscard]] const HStackProps& desc() const noexcept { return m_desc; }

private:
    HStackProps m_desc;
    std::vector<std::shared_ptr<RenderBox>> m_child_render_boxes;
};

KTUI_NOINLINE inline HStack::operator WidgetPtr() const& {
    return finalize_widget(make_widget<HStackWidget>(m_props));
}
KTUI_NOINLINE inline HStack::operator WidgetPtr() && {
    return std::move(*this).finalize_widget(make_widget<HStackWidget>(std::move(m_props)));
}
} // namespace ktui
