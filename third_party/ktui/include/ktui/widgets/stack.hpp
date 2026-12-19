#pragma once
// L5 VStack / HStack —— 容器控件（上游 vstack_logic / hstack_logic）
#include <ktui/widgets/widget.hpp>

namespace ktui {

struct StackData { float spacing{8}; EdgeInsets padding{0}; bool main_axis_fill{false}; };

// ---- style layer (容器无绘制，只绘制可选背景) ----
class IStackStyle {
public:
    virtual ~IStackStyle() = default;
    virtual void paint(PaintContext&, Vec2, const StackData&) noexcept = 0;
};
class FluentStackStyle : public IStackStyle {
public:
    void paint(PaintContext&, Vec2, const StackData&) noexcept override;
};

// ---- logic layer ----
class RenderStack : public RenderBox {
public:
    StackData data;
    Orientation orientation{Orientation::Vertical};
    IStackStyle* style{nullptr};

    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override { if (style) style->paint(p,size(),data); }
    InputMessageResult handle_input_message(const InputMessage&) noexcept override { return InputMessageResult::Ignored; }

    // 命中测试要下沉到子节点
    bool hit_test(HitTestResult& out, Vec2 pos) noexcept override;
};

// ---- VStack ----
class VStack : public FluentWidget<VStack, RenderStack> {
public:
    StackData data;
    KTUI_FLUENT(VStack, data.spacing, spacing, float)
    KTUI_FLUENT(VStack, data.padding, padding, EdgeInsets)
    VStack& add(Widget* w) noexcept { m_children.push_back(w); mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r = static_cast<RenderStack&>(n);
        r.data=data; r.orientation=Orientation::Vertical;
        if (!r.style) { static FluentStackStyle s; r.style=&s; }
        for (Widget* w : m_children) {
            RenderBox* b = w->create_render_node();
            if (b && b->parent()==nullptr) r.append_child(b);
        }
    }
private:
    std::vector<Widget*> m_children;
};

// ---- HStack ----
class HStack : public FluentWidget<HStack, RenderStack> {
public:
    StackData data;
    KTUI_FLUENT(HStack, data.spacing, spacing, float)
    KTUI_FLUENT(HStack, data.padding, padding, EdgeInsets)
    HStack& add(Widget* w) noexcept { m_children.push_back(w); mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r = static_cast<RenderStack&>(n);
        r.data=data; r.orientation=Orientation::Horizontal;
        if (!r.style) { static FluentStackStyle s; r.style=&s; }
        for (Widget* w : m_children) {
            RenderBox* b = w->create_render_node();
            if (b && b->parent()==nullptr) r.append_child(b);
        }
    }
private:
    std::vector<Widget*> m_children;
};

void layout_stack(RenderStack&, const BoxConstraints&) noexcept;
bool hit_test_stack(RenderStack&, HitTestResult&, Vec2) noexcept;

} // namespace ktui
