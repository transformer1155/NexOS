#pragma once
// L3 tree: RenderBox。上游 25KB 头拖进 gesture(67KB)/keyboard(51KB)/a11y/
// material；这里只保留 8 控件真正需要的 layout/paint/hit/input 四件事。
#include <ktui/tree/render_node.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/paint/paint_context.hpp>
#include <ktui/pal/types.hpp>

namespace ktui {

struct HitTestResult {
    RenderBox* target{nullptr};
    Vec2 local{0,0};
    bool hit{false};
};

class RenderBox : public RenderNode {
public:
    RenderBox* as_render_box() noexcept override { return this; }
    const RenderBox* as_render_box() const noexcept override { return this; }

    virtual void perform_layout() = 0;
    virtual void paint(PaintContext& ctx) = 0;
    virtual InputMessageResult handle_input_message(const InputMessage& msg) = 0;

    // L8 input routing: only widgets with a live pointer gesture (e.g. Slider)
    // request capture; a release/cancel outside the overlay must still reach
    // them so `dragging` cannot stick. Default: no capture, no cancel state.
    virtual bool wants_pointer_capture() const noexcept { return false; }
    virtual void cancel_pointer() noexcept {}

    virtual bool hit_test(HitTestResult& out, Vec2 pos) noexcept {
        if (!bounds().contains(pos)) return false;
        out.target = this; out.local = {pos.x - bounds().min_x, pos.y - bounds().min_y}; out.hit = true;
        return true;
    }

    Rect bounds() const noexcept { return m_bounds; }
    Vec2 size() const noexcept { return m_bounds.size(); }
    void set_bounds(Rect r) noexcept { m_bounds = r; }
    void set_position(Vec2 p) noexcept { m_bounds = Rect::from_xywh(p.x,p.y,m_bounds.width(),m_bounds.height()); }

    void mark_layout() noexcept { mark_needs_layout(); }
    void mark_paint() noexcept { mark_needs_paint(); }
    bool is_enabled() const noexcept { return m_enabled; }
    void set_enabled(bool e) noexcept { if (m_enabled != e) { m_enabled=e; mark_needs_paint(); } }
    bool is_focused() const noexcept { return m_focused; }
    void set_focused(bool f) noexcept { if (m_focused != f) { m_focused=f; mark_needs_paint(); } }

    // 递归布局：先自己，再按约束排布子节点（简单流式，L4 flex_engine 尚未搬）
    void layout_tree(const BoxConstraints& c) noexcept {
        if (needs_layout() || child_needs_layout()) {
            perform_layout();
            // 只清布局脏位，绝不能清 paint 脏位：首帧布局完成后紧接着就要绘制，
            // 上游 RenderNode 也是 clear_needs_layout()/clear_needs_paint() 分开的。
            m_needs_layout = false;
            m_child_needs_layout = false;
            for (RenderNode* n=m_first_child; n; n=n->next_sibling()) {
                if (auto* b=n->as_render_box()) b->layout_tree(c);
            }
        }
    }

    void paint_tree(PaintContext& ctx) noexcept {
        if (needs_paint() || child_needs_paint() || m_force_paint) {
            paint(ctx);
            for (RenderNode* n=m_first_child; n; n=n->next_sibling()) {
                if (auto* b=n->as_render_box()) b->paint_tree(ctx);
            }
            m_child_needs_paint = false;
        }
    }
    void force_paint(bool v=true) noexcept { m_force_paint=v; }

protected:
    Rect m_bounds{0,0,0,0};
    bool m_enabled{true}, m_focused{false}, m_force_paint{false};
};

} // namespace ktui
