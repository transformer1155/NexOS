#pragma once

#include <cstdint>

namespace ktui {

enum class SliderOrientation : uint8_t {
    Horizontal = 0, ///< 水平滑动条
    Vertical   = 1, ///< 垂直滑动条
};

// ==============================================================================
// 滑块交互状态快照 (由 Logic 层维护，只读提供给 Style 层)
// ==============================================================================
struct SliderInteractiveState {
    bool is_hovered{false};
    bool is_pressed{false};
    bool is_dragging{false};
    bool is_focused{false};
    bool is_disabled{false};
    int active_thumb{0};     // 双滑块模式下当前活动手柄 (0=start, 1=end)
    int hovered_thumb{-1};   // 双滑块模式下当前悬停手柄 (-1=无)
    float drag_norm{0.0f};   // 拖拽中的归一化位置 [0, 1]
};

// ==============================================================================
// 滑块数据层 (Slider Data Layer)
// 职责：只保存滑块的数值范围、步进、单双滑块业务值、方向与禁用态
// ==============================================================================
struct SliderData {
    float value{0.0f};
    float min_value{0.0f};
    float max_value{100.0f};
    float step{0.0f};
    bool disabled{false};

    SliderOrientation orientation{SliderOrientation::Horizontal};
    bool range_mode{false};
    float range_start{20.0f};
    float range_end{80.0f};
};

} // namespace ktui
