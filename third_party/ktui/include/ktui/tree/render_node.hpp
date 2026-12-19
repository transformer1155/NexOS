#pragma once
// L3 tree: 侵入式四指针双向链表树。忠实于上游 tree/render_node.hpp，
// 只删掉 m_alive（依赖 std::weak_ptr<bool>，内核无 TLS/全局 new）。
#include <ktui/core/fn.hpp>
#include <cstddef>
#include <cstdint>

namespace ktui {

class RenderBox;

class RenderNode {
public:
    RenderNode() noexcept = default;
    virtual ~RenderNode() noexcept {
        m_destroying = true;
        while (m_first_child) remove_child(m_first_child);
        if (m_parent) m_parent->remove_child(this);
    }
    RenderNode(const RenderNode&) = delete;
    RenderNode& operator=(const RenderNode&) = delete;

    virtual void on_mounted() noexcept {}
    virtual void on_unmounted() noexcept {}
    bool is_mounted() const noexcept { return m_parent != nullptr; }

    // 零 RTTI 类型钩子（-fno-rtti）
    virtual RenderBox* as_render_box() noexcept { return nullptr; }
    virtual const RenderBox* as_render_box() const noexcept { return nullptr; }

    RenderNode* parent() const noexcept { return m_parent; }
    RenderNode* first_child() const noexcept { return m_first_child; }
    RenderNode* last_child() const noexcept { return m_last_child; }
    RenderNode* next_sibling() const noexcept { return m_next_sibling; }
    RenderNode* prev_sibling() const noexcept { return m_prev_sibling; }
    size_t child_count() const noexcept { return m_child_count; }

    void append_child(RenderNode* c) noexcept { insert_before(c, nullptr); }

    void insert_before(RenderNode* c, RenderNode* before) noexcept {
        if (!c || c == this || c->m_parent) return;
        c->m_parent = this;
        if (!m_first_child) {
            m_first_child = m_last_child = c;
            c->m_prev_sibling = c->m_next_sibling = nullptr;
        } else if (!before) {
            c->m_prev_sibling = m_last_child; c->m_next_sibling = nullptr;
            m_last_child->m_next_sibling = c; m_last_child = c;
        } else if (before == m_first_child) {
            c->m_prev_sibling = nullptr; c->m_next_sibling = m_first_child;
            m_first_child->m_prev_sibling = c; m_first_child = c;
        } else {
            c->m_prev_sibling = before->m_prev_sibling; c->m_next_sibling = before;
            if (before->m_prev_sibling) before->m_prev_sibling->m_next_sibling = c;
            before->m_prev_sibling = c;
        }
        ++m_child_count;
        c->on_mounted();
        mark_needs_layout();
    }

    void remove_child(RenderNode* c) noexcept {
        if (!c || c->m_parent != this) return;
        if (c->m_prev_sibling) c->m_prev_sibling->m_next_sibling = c->m_next_sibling;
        else m_first_child = c->m_next_sibling;
        if (c->m_next_sibling) c->m_next_sibling->m_prev_sibling = c->m_prev_sibling;
        else m_last_child = c->m_prev_sibling;
        c->m_parent = c->m_prev_sibling = c->m_next_sibling = nullptr;
        --m_child_count;
        if (!c->m_destroying) c->on_unmounted();
        if (!m_destroying) mark_needs_layout();
    }

    virtual void mark_needs_layout() noexcept {
        if (m_needs_layout) return;
        m_needs_layout = true;
        if (m_is_relayout_boundary || !m_parent) {
            for (RenderNode* a = m_parent; a && !a->m_child_needs_layout; a = a->m_parent)
                a->m_child_needs_layout = true;
        } else m_parent->mark_needs_layout();
    }
    virtual void mark_needs_paint() noexcept {
        if (m_needs_paint) return;
        m_needs_paint = true;
        if (m_is_repaint_boundary || !m_parent) {
            for (RenderNode* a = m_parent; a && !a->m_child_needs_paint; a = a->m_parent)
                a->m_child_needs_paint = true;
        } else m_parent->mark_needs_paint();
    }

    bool needs_layout() const noexcept { return m_needs_layout; }
    bool needs_paint() const noexcept { return m_needs_paint; }
    bool child_needs_layout() const noexcept { return m_child_needs_layout; }
    bool child_needs_paint() const noexcept { return m_child_needs_paint; }
    void clear_dirty() noexcept { m_needs_layout=m_needs_paint=m_child_needs_layout=m_child_needs_paint=false; }
    void clear_dirty_recursive() noexcept {
        clear_dirty();
        for (RenderNode* c=m_first_child; c; c=c->m_next_sibling) c->clear_dirty_recursive();
    }
    void set_relayout_boundary(bool b) noexcept { m_is_relayout_boundary=b; }
    void set_repaint_boundary(bool b) noexcept { m_is_repaint_boundary=b; }
    bool is_relayout_boundary() const noexcept { return m_is_relayout_boundary; }
    bool is_repaint_boundary() const noexcept { return m_is_repaint_boundary; }

protected:
    RenderNode* m_parent{nullptr}, *m_first_child{nullptr}, *m_last_child{nullptr},
               *m_next_sibling{nullptr}, *m_prev_sibling{nullptr};
    size_t m_child_count{0};
    bool m_needs_layout{true}, m_child_needs_layout{false},
         m_needs_paint{true}, m_child_needs_paint{false},
         m_is_relayout_boundary{false}, m_is_repaint_boundary{false},
         m_destroying{false};
};

} // namespace ktui
