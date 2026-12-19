#pragma once

#include <kernetile/math/vec.hpp>
#include <kernetile/math/rect.hpp>
#include <kernetile/math/color.hpp>
#include <string>
#include <vector>
#include <cstdint>

namespace ktui {

using Vec2 = kernetile::math::Vec2;
using Rect = kernetile::math::Rect;
using Color = kernetile::math::Color;
using PointF = kernetile::math::Vec2;
using RectF = kernetile::math::Rect;

// 边缘内边距/外边距 (Top, Right, Bottom, Left)
struct EdgeInsets {
    float top{0.0f};
    float right{0.0f};
    float bottom{0.0f};
    float left{0.0f};

    constexpr EdgeInsets() noexcept = default;
    constexpr EdgeInsets(float all) noexcept : top(all), right(all), bottom(all), left(all) {}
    constexpr EdgeInsets(float vertical, float horizontal) noexcept
        : top(vertical), right(horizontal), bottom(vertical), left(horizontal) {}
    constexpr EdgeInsets(float in_top, float in_right, float in_bottom, float in_left) noexcept
        : top(in_top), right(in_right), bottom(in_bottom), left(in_left) {}

    [[nodiscard]] constexpr float horizontal() const noexcept { return left + right; }
    [[nodiscard]] constexpr float vertical() const noexcept { return top + bottom; }
    [[nodiscard]] static constexpr EdgeInsets zero() noexcept { return EdgeInsets{0.0f, 0.0f, 0.0f, 0.0f}; }

    bool operator==(const EdgeInsets&) const noexcept = default;
};

// 窗口类型
enum class WindowType {
    Normal,         // 标准应用窗口
    ToolWindow,     // 工具箱子窗口
    ModalDialog,    // 模态对话框
    Popup           // 无边框置顶浮窗 (右键菜单/下拉列表)
};

// 窗口呈现状态
enum class WindowState {
    Normal,
    Minimized,
    Maximized,
    Fullscreen
};

// 鼠标光标形状 (对齐 Flutter MouseCursor: Defer 向祖先委托，根节点兜底为 Arrow)
enum class CursorShape : uint8_t {
    Defer = 0,
    Arrow,
    IBeam,
    PointingHand,
    ResizeEW,
    ResizeNS,
    ResizeNWSE,
    ResizeNESW,
    Crosshair,
    Forbidden
};

// 自定义沉浸式标题栏命中测试分类
enum class TitlebarHitTest {
    Client,          // 客户区普通内容
    Caption,         // 可拖拽移动窗口的标题栏
    MinimizeBtn,     // 最小化按钮
    MaximizeBtn,     // 最大化/还原按钮
    CloseBtn,        // 关闭按钮
    BorderLeft,      // 边缘拉伸区域
    BorderRight,
    BorderTop,
    BorderBottom,
    BorderTopLeft,
    BorderTopRight,
    BorderBottomLeft,
    BorderBottomRight
};

// 窗口创建描述符
struct WindowDesc {
    std::string title = "KTUI Window";
    Vec2 size = {800.0f, 600.0f};
    Vec2 min_size = {100.0f, 100.0f};
    Vec2 max_size = {16384.0f, 16384.0f};
    Vec2 position = {-1.0f, -1.0f}; // -1 表示居中或系统默认
    bool resizable = true;
    bool decorated = false;          // 默认无边框自绘；设为 true 可回退系统原生标题栏与边框
    bool custom_titlebar = true;     // 无边框模式下是否启用框架内置自绘标题栏
    bool transparent = false;        // 是否开启透明通道
    bool always_on_top = false;
    WindowType type = WindowType::Normal;
    void* parent_handle = nullptr;
    bool dithering_enabled = true;
    bool pixel_snapping_enabled = true;
    bool font_gamma_enabled = true;
    bool acrylic_grain_enabled = false;
    bool use_composition = false;    // 是否启用 DirectComposition 无重定向位图窗口 (Windows 11 原生材质必需)
};

// 键盘修饰键状态
struct KeyModifiers {
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    bool meta = false; // Windows 徽标键 / macOS Command 键

    [[nodiscard]] constexpr bool primary_shortcut() const noexcept {
#if defined(__APPLE__)
        return meta || ctrl;
#else
        return ctrl;
#endif
    }

    constexpr bool operator==(const KeyModifiers&) const noexcept = default;
};

// 指针按键标识 (单键变更语义)
enum class PointerButton : uint8_t {
    None = 0,
    Primary,    // 鼠标左键 / 触控接触 / 笔尖
    Secondary,  // 鼠标右键 / 笔侧键
    Auxiliary,  // 鼠标滚轮中键
    Back,       // 鼠标侧后退键 (X1)
    Forward     // 鼠标侧前进键 (X2)
};

// 指针按键位掩码 (对齐 Flutter PointerButtons，支持多键同时按住与 Hover buttons==0 判定)
namespace PointerButtons {
inline constexpr uint32_t kNone      = 0u;
inline constexpr uint32_t kPrimary   = 1u << 0;
inline constexpr uint32_t kSecondary = 1u << 1;
inline constexpr uint32_t kMiddle    = 1u << 2;
inline constexpr uint32_t kBack      = 1u << 3;
inline constexpr uint32_t kForward   = 1u << 4;

[[nodiscard]] constexpr uint32_t from_button(PointerButton btn) noexcept {
    switch (btn) {
        case PointerButton::Primary:   return kPrimary;
        case PointerButton::Secondary: return kSecondary;
        case PointerButton::Auxiliary: return kMiddle;
        case PointerButton::Back:      return kBack;
        case PointerButton::Forward:   return kForward;
        case PointerButton::None:
        default:                       return kNone;
    }
}

[[nodiscard]] constexpr PointerButton first_button(uint32_t mask) noexcept {
    if (mask & kPrimary)   return PointerButton::Primary;
    if (mask & kSecondary) return PointerButton::Secondary;
    if (mask & kMiddle)    return PointerButton::Auxiliary;
    if (mask & kBack)      return PointerButton::Back;
    if (mask & kForward)   return PointerButton::Forward;
    return PointerButton::None;
}
} // namespace PointerButtons

// 指针输入设备类别 (对齐 Flutter PointerDeviceKind)
enum class PointerDeviceKind : uint8_t {
    Mouse = 0,
    Touch = 1,
    Pen = 2,
    InvertedStylus = 3,
    Trackpad = 4,
    Unknown = 5
};

// 物理键盘键位 (USB HID Usage Page << 16 | Usage ID，与键盘布局无关)
struct PhysicalKeyboardKey {
    uint32_t usb_hid_usage{0};

    constexpr PhysicalKeyboardKey() noexcept = default;
    explicit constexpr PhysicalKeyboardKey(uint32_t usage) noexcept : usb_hid_usage(usage) {}

    [[nodiscard]] constexpr bool valid() const noexcept { return usb_hid_usage != 0; }
    constexpr bool operator==(const PhysicalKeyboardKey&) const noexcept = default;
};

// 逻辑键盘键位 (对齐 Flutter LogicalKeyboardKey: Unicode 平面 + 0x00100000000 控制键平面)
struct LogicalKeyboardKey {
    uint64_t key_id{0};

    constexpr LogicalKeyboardKey() noexcept = default;
    explicit constexpr LogicalKeyboardKey(uint64_t id) noexcept : key_id(id) {}

    [[nodiscard]] constexpr bool valid() const noexcept { return key_id != 0; }
    constexpr bool operator==(const LogicalKeyboardKey&) const noexcept = default;
};

// 跨平台触感反馈类型 (对齐 Flutter HapticFeedback)
enum class HapticFeedbackKind : uint8_t {
    LightImpact = 0,
    MediumImpact,
    HeavyImpact,
    SelectionClick,
    Vibrate
};

// 系统预测性返回手势触发边缘
enum class BackGestureEdge : uint8_t {
    Left = 0,
    Right = 1
};

// 跨平台统一输入与系统事件类型 (对齐 Flutter PointerData + KeyData + TextInput + BackGesture)
enum class PlatformEventType {
    // 指针 / 触控 / 鼠标 / 触控板 (PointerData)
    PointerAdded,
    PointerRemoved,
    PointerHover,
    PointerDown,
    PointerMove,
    PointerUp,
    PointerCancel,
    PointerScroll,
    PointerPanZoomStart,
    PointerPanZoomUpdate,
    PointerPanZoomEnd,

    // 物理键盘 (KeyData)
    KeyDown,
    KeyUp,
    KeyRepeat,

    // IME 与文本输入通道 (TextInput)
    ImeComposition,
    ImeCommit,
    ImeAction,
    ImeEditingValue,
    ViewInsetsChanged,

    // 系统导航与预测性返回手势 (Predictive Back / SystemNavigation)
    SystemBackStart,
    SystemBackProgress,
    SystemBackCommit,
    SystemBackCancel,

    // 窗口与文件拖放
    WindowResize,
    WindowMoved,
    WindowCloseRequested,
    WindowFocusGained,
    WindowFocusLost,
    DpiChanged,
    FileDragEnter,
    FileDragOver,
    FileDragLeave,
    FileDrop
};

// 跨平台统一事件结构体 (Embedder -> Engine)
struct PlatformEvent {
    PlatformEventType type = PlatformEventType::PointerMove;
    void* window_handle = nullptr;          // 事件所属原生窗口句柄 (供多窗口精准路由)

    // 指针数据 (PointerData)
    Vec2 position = {0.0f, 0.0f};           // 窗口客户区逻辑坐标
    Vec2 delta = {0.0f, 0.0f};              // 位移增量或滚轮偏移
    PointerButton button = PointerButton::None; // 本次发生状态变化的按钮
    uint32_t buttons = PointerButtons::kNone;   // 当前仍处于按下态的按钮位掩码
    PointerDeviceKind device_kind = PointerDeviceKind::Mouse;
    uint32_t pointer_id = 0;                // 单次接触追踪 ID (多指触控独立 ID)
    int32_t device_id = 0;                  // 物理设备 ID (供 MouseTracker 多设备追踪)
    Vec2 contact_size = {0.0f, 0.0f};       // 触控接触椭圆面积 (逻辑像素)
    float pressure = 1.0f;                  // 压感 [pressure_min, pressure_max]
    float pressure_min = 0.0f;
    float pressure_max = 1.0f;
    float tilt = 0.0f;                      // 笔倾斜角 (弧度)
    float orientation = 0.0f;               // 笔/手指朝向角 (弧度)
    Vec2 pan = {0.0f, 0.0f};                // 触控板平移累计量
    Vec2 pan_delta = {0.0f, 0.0f};          // 触控板单帧平移增量
    float scale = 1.0f;                     // 触控板捏合缩放比
    float rotation = 0.0f;                  // 触控板双指旋转弧度
    bool synthesized = false;               // 是否为状态一致性自动合成事件

    // 物理键盘数据 (KeyData)
    PhysicalKeyboardKey physical_key{};     // USB HID 物理扫描码
    LogicalKeyboardKey logical_key{};       // 布局相关逻辑键值
    std::string character;                  // 与按键关联的可打印字符 (供 KeyEvent::character 查询，不替代 IME)

    // 文本与 IME 通道数据 (TextInput)
    std::string text;                       // 预编辑或提交文本 (UTF-8)
    size_t ime_cursor_byte = std::string::npos;
    uint8_t ime_action = 0;                 // 对应 TextInputAction
    size_t ime_selection_base = 0;
    size_t ime_selection_extent = 0;
    EdgeInsets view_insets{};               // 软键盘等系统遮挡区域 (viewInsets)

    // 系统导航 / 预测性返回手势数据
    float back_progress = 0.0f;             // [0.0, 1.0]
    BackGestureEdge back_edge = BackGestureEdge::Left;

    // 拖放与窗口附加数据
    std::vector<std::string> dropped_files;
    KeyModifiers modifiers;
    float dpi_scale = 1.0f;
    uint64_t timestamp_ms = 0;
};

} // namespace ktui
