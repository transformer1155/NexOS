#pragma once
// L4 layout: Flutter 盒约束模型。忠实于上游 layout/box_constraints.hpp，
// 仅把 <cmath> 去掉（freestanding 阻断），语义不变。
#include <ktui/pal/types.hpp>
#include <algorithm>
#include <limits>

namespace ktui {
struct BoxConstraints {
    static constexpr float kInfinity = std::numeric_limits<float>::infinity();
    float min_width{0}, max_width{kInfinity}, min_height{0}, max_height{kInfinity};

    constexpr BoxConstraints() noexcept = default;
    constexpr BoxConstraints(float minw, float maxw, float minh, float maxh) noexcept
        : min_width(std::max(0.0f, minw)), max_width(std::max(min_width, maxw)),
          min_height(std::max(0.0f, minh)), max_height(std::max(min_height, maxh)) {}

    static constexpr BoxConstraints tight(Vec2 s) noexcept { return {s.x,s.x,s.y,s.y}; }
    static constexpr BoxConstraints tight_for(float w=-1.0f, float h=-1.0f) noexcept {
        return {w>=0?w:0, w>=0?w:kInfinity, h>=0?h:0, h>=0?h:kInfinity};
    }
    static constexpr BoxConstraints loose(Vec2 max) noexcept { return {0,max.x,0,max.y}; }
    constexpr BoxConstraints loosen() const noexcept { return {0,max_width,0,max_height}; }
    constexpr Vec2 biggest() const noexcept {
        return {has_bounded_width()?max_width:min_width, has_bounded_height()?max_height:min_height};
    }
    constexpr bool is_tight() const noexcept { return has_tight_width() && has_tight_height(); }
    constexpr bool has_tight_width() const noexcept { return has_bounded_width() && min_width >= max_width; }
    constexpr bool has_tight_height() const noexcept { return has_bounded_height() && min_height >= max_height; }
    constexpr bool has_bounded_width() const noexcept { return max_width < kInfinity; }
    constexpr bool has_bounded_height() const noexcept { return max_height < kInfinity; }
    constexpr float constrain_width(float w) const noexcept { return std::clamp(w,min_width,max_width); }
    constexpr float constrain_height(float h) const noexcept { return std::clamp(h,min_height,max_height); }
    constexpr Vec2 constrain(Vec2 s) const noexcept { return {constrain_width(s.x),constrain_height(s.y)}; }

    constexpr BoxConstraints deflate(const EdgeInsets& e) const noexcept {
        const float h = e.left + e.right, v = e.top + e.bottom;
        return {std::max(0.0f,min_width-h), max_width==kInfinity?kInfinity:std::max(0.0f,max_width-h),
                std::max(0.0f,min_height-v), max_height==kInfinity?kInfinity:std::max(0.0f,max_height-v)};
    }
};
} // namespace ktui
