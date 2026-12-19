#pragma once
// L1 pal: 类型底座。直接复用 M-067 已移植的 kernetile::math。
#include <kernetile/math/vec.hpp>
#include <kernetile/math/rect.hpp>
#include <kernetile/math/color.hpp>
#include <cstdint>

namespace ktui {
using Vec2 = kernetile::math::Vec2;
using Rect = kernetile::math::Rect;
using Color = kernetile::math::Color;
using PointF = Vec2;

struct EdgeInsets {
    float top{0}, right{0}, bottom{0}, left{0};
    constexpr EdgeInsets() noexcept = default;
    constexpr explicit EdgeInsets(float all) noexcept : top(all), right(all), bottom(all), left(all) {}
    constexpr EdgeInsets(float v, float h) noexcept : top(v), right(h), bottom(v), left(h) {}
    constexpr EdgeInsets(float t, float r, float b, float l) noexcept : top(t), right(r), bottom(b), left(l) {}
    constexpr float horizontal() const noexcept { return left + right; }
    constexpr float vertical() const noexcept { return top + bottom; }
    static constexpr EdgeInsets zero() noexcept { return {}; }
};

enum class FontWeight : uint16_t { Thin=100, Light=300, Regular=400, Medium=500, Semibold=600, Bold=700, Black=900 };
enum class TextAlign : uint8_t { Start, Center, End };
enum class Orientation : uint8_t { Horizontal, Vertical };

// 输入：与 include/nexos/abi_v1.h 的 NEX_EV_* 一一对应（在 glue 层映射）
enum class InputKind : uint8_t { PointerMove, PointerDown, PointerUp, KeyDown, KeyUp, FocusGained, FocusLost, Other };
enum class PointerButton : uint8_t { None=0, Primary=1, Secondary=2, Middle=3 };

struct InputMessage {
    InputKind kind{InputKind::Other};
    PointerButton button{PointerButton::None};
    Vec2 pos{0,0};
    uint32_t key{0};        // NexOS 扫描码或 ASCII
    uint32_t flags{0};      // bit0 shift bit1 ctrl bit2 alt
};

enum class InputMessageResult { Ignored, Handled };
enum class CursorShape : uint8_t { Arrow, IBeam, PointingHand, Forbidden };
} // namespace ktui
