#pragma once

#include <cstdint>
#include <string>

namespace ktui {

// 复选框三种业务状态
enum class CheckState : uint8_t {
    Unchecked,      // 未选中
    Checked,        // 已选中
    Indeterminate   // 不确定 / 半选态
};

// 复选框当前交互状态快照 (由 Logic 层维护，只读提供给 Style 层)
struct CheckboxInteractiveState {
    bool is_hovered{false};
    bool is_pressed{false};
    bool is_focused{false};
    bool is_disabled{false};
};

// ==============================================================================
// 复选框数据层 (Data Layer)
// 职责：只保存复选框承载的内容数据与业务状态（标签文本、选中态、三态模式、禁用态）
// ==============================================================================
struct CheckboxData {
    std::string label{""};
    CheckState state{CheckState::Unchecked};
    bool is_three_state{false};
    bool disabled{false};
};

} // namespace ktui
