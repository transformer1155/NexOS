#pragma once

#include "../widget.hpp"
#include <ktui/binding/binding.hpp>
#include <ktui/pal/platform_types.hpp>
#include <cstdint>
#include <memory>
#include <string>

namespace ktui {

// WinUI 3 / Fluent 2 语义标签变体
enum class LabelVariant : uint8_t {
    Body = 0,     // 正文主色 (13.5px)
    Caption = 1,  // 次级说明色 (12px)
    Subtitle = 2, // 小标题 (16px)
    Title = 3,    // 大标题 (20px)
    Accent = 4,   // 主题强调色
    Success = 5,  // 成功绿
    Warning = 6,  // 警告琥珀
    Error = 7     // 错误红
};

// Label 数据层契约 (Label Data Layer)
struct LabelData {
    std::string text;
    LabelVariant variant{LabelVariant::Body};
    bool pill{false};
    bool required{false};
    std::string svg_path;
    float font_size_override{0.0f};
    bool disabled{false};
    FontWeight font_weight{FontWeight::Regular};
    bool italic{false};
    bool underline{false};
    bool strikethrough{false};
};

} // namespace ktui
