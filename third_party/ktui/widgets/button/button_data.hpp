#pragma once

#include <ktui/presentation/image_buffer.hpp>
#include <memory>
#include <string>

namespace ktui {

// ==============================================================================
// 按钮交互状态快照 (由 Logic 层维护，只读提供给 Style 层驱动视觉与动画)
// ==============================================================================
struct ButtonInteractiveState {
    bool is_hovered{false};
    bool is_pressed{false};
    bool is_focused{false};
    bool is_disabled{false};
    bool is_loading{false};
};

// ==============================================================================
// 按钮数据层 (Data Layer)
// 职责：只保存按钮承载的内容数据与业务状态（文字、图标、SVG、图片、选中/禁用/加载）
// 严禁混入任何样式配置（颜色、圆角、字号、排版、动画开关）或事件回调！
// ==============================================================================
struct ButtonData {
    std::string text{""};
    std::string icon{""};               // 可选字符/字形图标
    std::string svg_path{""};           // SVG Path 矢量数据
    std::string svg_xml{""};            // SVG XML 矢量数据
    std::string svg_file{""};           // SVG 文件路径
    std::shared_ptr<ImageBuffer> image{}; // 位图数据
    std::string image_src{""};          // 位图文件路径

    bool disabled{false};               // 业务禁用态
    bool loading{false};                // 业务加载态
    bool focusable{true};               // 是否允许获取焦点
    bool toggleable{false};             // 是否为可切换按钮（Toggle 模式）
    bool checked{false};                // Toggle 模式下的选中数据
};

} // namespace ktui
