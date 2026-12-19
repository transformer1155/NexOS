#pragma once
// L5 widgets: 公共基类 + 链式 DSL。对应上游 widgets/widget.hpp。
#include <ktui/tree/render_box.hpp>
#include <ktui/theme/style_registry.hpp>

#define KTUI_FLUENT(Derived, Member, Method, T) \
    Derived& Method(T v) noexcept { Member = v; mark_dirty(); return *this; }

namespace ktui {

// 声明式描述对象：负责"链式 DSL"，不持有渲染节点（对应上游 Widget）。
class Widget {
public:
    virtual ~Widget() = default;
    virtual void sync(RenderBox&) noexcept {}
    virtual RenderBox* create_render_node() noexcept = 0;
    virtual void update_render_node(RenderBox* node) noexcept = 0;
    RenderBox* render_node() const noexcept { return m_node; }
    void set_render_node(RenderBox* n) noexcept { m_node = n; }
protected:
    void mark_dirty() noexcept { if (m_node) { m_node->mark_needs_layout(); m_node->mark_needs_paint(); } }
    RenderBox* m_node{nullptr};
};

template <typename W, typename B> class FluentWidget : public Widget {
public:
    RenderBox* create_render_node() noexcept override {
        if (!m_node) { m_node = kt_new<B>(); if (m_node) static_cast<W*>(this)->sync(*static_cast<B*>(m_node)); }
        return m_node;
    }
    void update_render_node(RenderBox* n) noexcept override {
        m_node = n;
        if (n) static_cast<W*>(this)->sync(*static_cast<B*>(n));
    }
};

template <typename W, typename B>
W* make_widget() noexcept { return kt_new<W>(); }

} // namespace ktui
