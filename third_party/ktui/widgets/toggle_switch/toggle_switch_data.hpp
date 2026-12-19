#pragma once

#include <string>

namespace ktui {

// ==============================================================================
// 开关交互状态快照 (由 Logic 层维护，只读提供给 Style 层)
// ==============================================================================
struct ToggleSwitchInteractiveState {
    bool is_hovered{false};
    bool is_pressed{false};
    bool is_focused{false};
    bool is_disabled{false};
    bool is_dragging{false};
    float drag_progress{0.0f}; // 0.0 ~ 1.0，仅在 is_dragging == true 时有效
};

// ==============================================================================
// 开关数据层 (ToggleSwitch Data Layer)
// 职责：只保存开关承载的内容数据与业务状态（选中态、标题、标签、开关文案、禁用态）
// ==============================================================================
struct ToggleSwitchData {
    std::string label{""};
    bool checked{false};
    bool disabled{false};

    std::string header{""};        // 可选顶部标题文字
    std::string on_content{""};    // 开启态右侧文案（label 为空时生效）
    std::string off_content{""};   // 关闭态右侧文案（label 为空时生效）
};

} // namespace ktui
