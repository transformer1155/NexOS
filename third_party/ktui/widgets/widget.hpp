#pragma once

#include <ktui/tree/render_box.hpp>
#include <memory>
#include <vector>

#if !defined(KTUI_NOINLINE)
#if defined(_MSC_VER)
#define KTUI_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define KTUI_NOINLINE __attribute__((noinline))
#else
#define KTUI_NOINLINE
#endif
#endif

// 零拷贝双引用限定链式属性宏（确保右值临时链式结尾触发 operator WidgetPtr() &&）
#define KTUI_FLUENT_PROP(Derived, Member, Method, ...)                      \
    Derived& Method(__VA_ARGS__ v)& {                                       \
        Member = std::move(v);                                              \
        return *this;                                                       \
    }                                                                       \
    Derived&& Method(__VA_ARGS__ v)&& {                                     \
        Member = std::move(v);                                              \
        return std::move(*this);                                            \
    }

#define KTUI_FLUENT_PROP_NOEXCEPT(Derived, Member, Method, ...)             \
    Derived& Method(__VA_ARGS__ v) & noexcept {                             \
        Member = v;                                                         \
        return *this;                                                       \
    }                                                                       \
    Derived&& Method(__VA_ARGS__ v) && noexcept {                           \
        Member = v;                                                         \
        return std::move(*this);                                            \
    }

namespace ktui {

class Widget;
using WidgetPtr = std::shared_ptr<Widget>;

// 惰性绑定存储抽象底座（未调用 .bind() 时为 nullptr，0 额外堆分配）
struct BindingStorageBase {
    virtual ~BindingStorageBase() = default;
    virtual void apply(const std::shared_ptr<RenderBox>& node) = 0;
};

// KTUI 声明式组件核心抽象基类 (Widget)
// 彻底解耦“流式链式 DSL 描述”、“交互行为 (Behavior)”与“保留式场景图 (RenderBox)”
class Widget {
public:
    virtual ~Widget() = default;

    // 创建对应的保留式渲染节点 (RenderBox)
    [[nodiscard]] virtual std::shared_ptr<RenderBox> create_render_node() = 0;

    // 就地原地更新渲染节点，复用对象，杜绝无谓的析构重建
    virtual void update_render_node(std::shared_ptr<RenderBox> node) = 0;

    // 获取当前关联挂载的 RenderBox
    [[nodiscard]] std::shared_ptr<RenderBox> render_node() const noexcept {
        return m_render_node.lock();
    }

    void set_render_node(std::shared_ptr<RenderBox> node) noexcept {
        m_render_node = node;
    }

    void set_binding_storage(std::unique_ptr<BindingStorageBase> storage) noexcept {
        m_binding_storage = std::move(storage);
    }

    [[nodiscard]] bool has_bindings() const noexcept {
        return m_binding_storage != nullptr;
    }

protected:
    void apply_bindings(const std::shared_ptr<RenderBox>& node) {
        if (m_binding_storage && node) {
            m_binding_storage->apply(node);
        }
    }

    std::weak_ptr<RenderBox> m_render_node;
    std::unique_ptr<BindingStorageBase> m_binding_storage;
};

// 共享单一 std::_Ref_count<Widget> 控制块，消除 50+ 种 XxxWidget 重复控制块虚表膨胀
template <typename W, typename... Args>
[[nodiscard]] inline WidgetPtr make_widget(Args&&... args) {
    return WidgetPtr(static_cast<Widget*>(new W(std::forward<Args>(args)...)));
}

// 共享单一 std::_Ref_count<RenderNode> 控制块，消除 50+ 种 RenderXxx 重复控制块虚表膨胀
template <typename R, typename... Args>
[[nodiscard]] inline std::shared_ptr<R> make_render_node(Args&&... args) {
    std::shared_ptr<RenderNode> base(static_cast<RenderNode*>(new R(std::forward<Args>(args)...)));
    return std::static_pointer_cast<R>(std::move(base));
}

// 单子节点容器统一更新辅助：优先沿 Widget 自身 render_node 复用，其次检查宿主 RenderBox 当前子节点，
// 并确保子 Widget 被移除时显式清理宿主子节点，避免无谓销毁重建或残留旧节点。
template <typename ParentNode, typename Getter, typename Setter>
inline std::shared_ptr<RenderBox> reconcile_single_child(
    const WidgetPtr& child_widget,
    ParentNode& parent_node,
    Getter&& get_child,
    Setter&& set_child) {
    const auto& existing = get_child(parent_node);
    if (child_widget) {
        if (auto w_node = child_widget->render_node()) {
            if (w_node != existing) set_child(parent_node, w_node);
            child_widget->update_render_node(w_node);
            return w_node;
        }
        if (existing) {
            child_widget->set_render_node(existing);
            child_widget->update_render_node(existing);
            return existing;
        }
        auto created = child_widget->create_render_node();
        if (created) child_widget->set_render_node(created);
        set_child(parent_node, created);
        return created;
    }
    if (existing) {
        set_child(parent_node, nullptr);
    }
    return nullptr;
}

} // namespace ktui
