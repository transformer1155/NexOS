#pragma once
// L4 theme: 样式注册表。上游用 std::unique_ptr + thread_local vector，
// 这里改为全局单工厂（无 TLS、无堆上的 vector）。
#include <ktui/core/fn.hpp>
#include <ktui/core/string.hpp>
#include <concepts>
#include <new>

namespace ktui {

// 内核没有全局 operator new；统一走 kt_alloc + placement new。
template <typename T, typename... A>
T* kt_new(A&&... a) noexcept {
    void* p = kt_alloc(sizeof(T));
    return p ? ::new (p) T(static_cast<A&&>(a)...) : nullptr;
}
template <typename T> void kt_delete(T* p) noexcept {
    if (p) { p->~T(); kt_free(p); }
}

class IStyle { public: virtual ~IStyle() = default; };

namespace detail {
template <typename I> struct StyleSlot { static Fn<I*()>& factory() noexcept {
    static Fn<I*()> f; return f;
} };
}

template <typename I, typename C>
    requires std::derived_from<C, I> && std::default_initializable<C>
void register_style() noexcept { detail::StyleSlot<I>::factory() = []() -> I* { return kt_new<C>(); }; }

template <typename I>
I* create_style() noexcept {
    auto& f = detail::StyleSlot<I>::factory();
    return f ? f() : nullptr;
}

} // namespace ktui
