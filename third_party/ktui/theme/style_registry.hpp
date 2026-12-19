#pragma once

#include <ktui/core/fn.hpp>
#include <concepts>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace ktui {

// ==============================================================================
// StyleHost — 样式层向逻辑层宿主请求重绘/重排的最小抽象接口
// 样式层不直接依赖 RenderBox 或任何具体 RenderXxx 类，保持彻底解耦
// ==============================================================================
class StyleHost {
public:
    virtual ~StyleHost() = default;
    virtual void request_paint() = 0;
    virtual void request_layout() = 0;
};

// ==============================================================================
// StyleFactory<IStyle> — 控件样式工厂函数
// 每个控件实例持有独立的 Style 实例（确保水波纹、弹簧等动画状态互不串扰）
// ==============================================================================
template <typename IStyle>
using StyleFactory = Fn<std::unique_ptr<IStyle>()>;

namespace detail {

template <typename IStyle>
struct StyleSlot {
    static StyleFactory<IStyle>& global_factory() noexcept {
        static StyleFactory<IStyle> s_factory{};
        return s_factory;
    }

    static std::vector<StyleFactory<IStyle>>& scope_stack() {
        thread_local std::vector<StyleFactory<IStyle>> s_stack;
        return s_stack;
    }
};

} // namespace detail

// ==============================================================================
// StyleRegistry — 可插拔样式注册表（零 RTTI、O(1) 查找）
// 查找优先级：单控件 .style(...) > 局部 StyleScopeGuard > 全局 StyleRegistry > 内置默认样式
// ==============================================================================
class StyleRegistry {
public:
    // 注册全局样式类型（无参构造）：StyleRegistry::use<IButtonStyle, MaterialButtonStyle>()
    template <typename IStyle, typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IStyle> && std::default_initializable<ConcreteStyle>
    static void use() {
        detail::StyleSlot<IStyle>::global_factory() = []() -> std::unique_ptr<IStyle> {
            return std::make_unique<ConcreteStyle>();
        };
    }

    // 注册全局样式原型（带配置参数拷贝构造）：StyleRegistry::use<IButtonStyle>(MaterialButtonStyle{.elevation = 4.0f})
    template <typename IStyle, typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    static void use(ConcreteStyle&& prototype) {
        using T = std::decay_t<ConcreteStyle>;
        detail::StyleSlot<IStyle>::global_factory() =
            [proto = T(std::forward<ConcreteStyle>(prototype))]() -> std::unique_ptr<IStyle> {
                return std::make_unique<T>(proto);
            };
    }

    // 注册自定义样式工厂
    template <typename IStyle>
    static void use_factory(StyleFactory<IStyle> factory) {
        detail::StyleSlot<IStyle>::global_factory() = std::move(factory);
    }

    // 重置该控件类型的全局样式（恢复框架内置默认样式）
    template <typename IStyle>
    static void reset() {
        detail::StyleSlot<IStyle>::global_factory() = nullptr;
    }

    // 按优先级解析并创建一份新的样式实例：局部作用域 > 全局注册 > 内置默认样式
    template <typename IStyle, typename DefaultStyle>
        requires std::derived_from<DefaultStyle, IStyle> && std::default_initializable<DefaultStyle>
    [[nodiscard]] static std::unique_ptr<IStyle> create() {
        auto& stack = detail::StyleSlot<IStyle>::scope_stack();
        for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
            if (*it) {
                if (auto inst = (*it)()) {
                    return inst;
                }
            }
        }
        auto& global = detail::StyleSlot<IStyle>::global_factory();
        if (global) {
            if (auto inst = global()) {
                return inst;
            }
        }
        return std::make_unique<DefaultStyle>();
    }
};

// ==============================================================================
// StyleScopeGuard — RAII 局部样式作用域守卫（类似 ThemeScopeGuard）
// 用法：
//   ktui::StyleScopeGuard scope;
//   scope.use<ktui::IButtonStyle, MaterialButtonStyle>();
//   // 该作用域内创建的 Button 自动采用 MaterialButtonStyle，离开作用域自动恢复
// ==============================================================================
class StyleScopeGuard {
public:
    StyleScopeGuard() = default;

    ~StyleScopeGuard() {
        for (auto it = m_pops.rbegin(); it != m_pops.rend(); ++it) {
            if (*it) (*it)();
        }
    }

    StyleScopeGuard(const StyleScopeGuard&) = delete;
    StyleScopeGuard& operator=(const StyleScopeGuard&) = delete;
    StyleScopeGuard(StyleScopeGuard&&) = delete;
    StyleScopeGuard& operator=(StyleScopeGuard&&) = delete;

    template <typename IStyle, typename ConcreteStyle>
        requires std::derived_from<ConcreteStyle, IStyle> && std::default_initializable<ConcreteStyle>
    StyleScopeGuard& use() {
        return use_factory<IStyle>([]() -> std::unique_ptr<IStyle> {
            return std::make_unique<ConcreteStyle>();
        });
    }

    template <typename IStyle, typename ConcreteStyle>
        requires std::derived_from<std::decay_t<ConcreteStyle>, IStyle> &&
                 std::copy_constructible<std::decay_t<ConcreteStyle>>
    StyleScopeGuard& use(ConcreteStyle&& prototype) {
        using T = std::decay_t<ConcreteStyle>;
        return use_factory<IStyle>(
            [proto = T(std::forward<ConcreteStyle>(prototype))]() -> std::unique_ptr<IStyle> {
                return std::make_unique<T>(proto);
            });
    }

    template <typename IStyle>
    StyleScopeGuard& use_factory(StyleFactory<IStyle> factory) {
        detail::StyleSlot<IStyle>::scope_stack().push_back(std::move(factory));
        m_pops.push_back([]() {
            auto& stack = detail::StyleSlot<IStyle>::scope_stack();
            if (!stack.empty()) {
                stack.pop_back();
            }
        });
        return *this;
    }

private:
    std::vector<Fn<void()>> m_pops;
};

// ==============================================================================
// 顶层快捷辅助函数：一行完成全局样式对接
//   ktui::use_style<ktui::IButtonStyle, MaterialButtonStyle>();
//   ktui::use_style<ktui::IButtonStyle>(MaterialButtonStyle{ .elevation = 4.0f });
//   ktui::reset_style<ktui::IButtonStyle>();
// ==============================================================================
template <typename IStyle, typename ConcreteStyle>
    requires std::derived_from<ConcreteStyle, IStyle> && std::default_initializable<ConcreteStyle>
inline void use_style() {
    StyleRegistry::use<IStyle, ConcreteStyle>();
}

template <typename IStyle, typename ConcreteStyle>
    requires std::derived_from<std::decay_t<ConcreteStyle>, IStyle> &&
             std::copy_constructible<std::decay_t<ConcreteStyle>>
inline void use_style(ConcreteStyle&& prototype) {
    StyleRegistry::use<IStyle>(std::forward<ConcreteStyle>(prototype));
}

template <typename IStyle>
inline void reset_style() {
    StyleRegistry::reset<IStyle>();
}

} // namespace ktui
