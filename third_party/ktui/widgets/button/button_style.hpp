#pragma once

#include "button_data.hpp"
#include <ktui/animation/animation.hpp>
#include <ktui/animation/tactile_press.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/material/surface_material.hpp>
#include <ktui/pal/platform_types.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace ktui {

class RenderBox;

// ==============================================================================
// 按钮视觉枚举 (Style Layer)
// ==============================================================================

// 按钮设计变体
enum class ButtonVariant {
    Standard,   // 默认标准按钮
    Accent,     // 强调主按钮
    Subtle,     // 扁平幽灵按钮
    Danger      // 破坏性危险按钮
};

// 按钮尺寸规范
enum class ButtonSize {
    Compact,    // 极度紧凑型
    Normal,     // 桌面标准型
    Large       // 强调型
};

// 图文按钮中图形/图标相对文字的排布位置
enum class ButtonIconPlacement {
    Leading,    // 左侧（左图右文）
    Trailing,   // 右侧（左文右图）
    Top,        // 上方（上图下文）
    Bottom      // 下方（上文下图）
};

// ==============================================================================
// 按钮通用样式配置与覆写参数 (Style Layer)
// 收拢所有与“看到的一切”相关的视觉配置：变体、尺寸、排版、颜色、圆角、动效开关
// 任意自定义 IButtonStyle 实现均可按需读取这些通用配置
// ==============================================================================
struct ButtonStyleConfig {
    ButtonVariant variant{ButtonVariant::Standard};
    ButtonSize size{ButtonSize::Normal};
    ButtonIconPlacement icon_placement{ButtonIconPlacement::Leading};
    float icon_gap{-1.0f};
    bool text_wrap{false};
    float max_width{-1.0f};

    float image_size{0.0f};
    float image_corner_radius{0.0f};
    bool svg_preserve_color{false};

    bool enable_ripple{true};
    std::optional<bool> enable_pointer_reveal{std::nullopt};
    bool tactile_press{false};
    float tactile_press_scale{0.962f};
    float tactile_tilt_shift{3.0f};

    std::optional<Color> custom_bg;
    std::optional<Color> custom_hover;
    std::optional<Color> custom_active;
    std::optional<Color> custom_text;
    std::optional<Color> custom_border;
    std::optional<float> custom_height;
    std::optional<float> custom_radius;
    std::optional<std::array<float, 4>> custom_radii;
    std::optional<EdgeInsets> custom_padding;
    std::optional<float> custom_font_size;
    float border_width{1.0f};
    bool border_width_explicit{false};
};

// ==============================================================================
// 逻辑层 -> 样式层的语义事件通知
// 逻辑层只报告“发生了什么交互”，具体是否播放水波纹/按压弹簧/光效完全由样式层决定
// ==============================================================================
struct ButtonStyleEvent {
    enum class Kind {
        PointerEnter,
        PointerHover,
        PointerExit,
        PointerCancel,
        PressDown,
        PressUp,
        Activate,       // 键盘 Space/Enter 或无障碍触发
        DoubleClick,
        FocusChanged,
        StateReset      // 禁用/加载状态切换时通知样式层清理进行中的动效
    };

    Kind kind{Kind::StateReset};
    PointF local_pos{0.0f, 0.0f};
    Vec2 bounds_size{0.0f, 0.0f};
    bool is_touch{false};
    bool gained_focus{false};
};

// ==============================================================================
// WinUI 3 / Fluent 2 按钮视觉令牌快照与解析器
// ==============================================================================
struct ResolvedButtonStyle {
    Color background{Color::transparent()};
    Color border{Color::transparent()};
    Color elevation_edge{Color::transparent()};
    bool elevation_on_top{false};
    Color text{Color::white()};
    Color focus_ring{Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 1.0f}};
    Color ripple{Color{1.0f, 1.0f, 1.0f, 0.14f}};

    float height{32.0f};
    float corner_radius{4.0f};
    float border_width{1.0f};
    float font_size{13.5f};
    float icon_gap{6.0f};
    EdgeInsets padding{EdgeInsets(5.0f, 12.0f)};
    float ripple_duration{0.55f};
};

class ButtonStyleResolver {
public:
    static ResolvedButtonStyle resolve(const ButtonStyleConfig& cfg,
                                       const ButtonInteractiveState& state,
                                       const Theme& theme);
};

// ==============================================================================
// IButtonStyle — 可插拔按钮样式抽象接口
// 第三方用户只需新建如 button_material_style.hpp 并继承此类，
// 即可通过 Button().style<MyStyle>() 或 ktui::use_style<IButtonStyle, MyStyle>() 无缝接入框架
// ==============================================================================
class IButtonStyle {
public:
    virtual ~IButtonStyle() = default;

    // 1. 测量与内部排版（决定按钮最终尺寸及 child_box 布局位置）
    [[nodiscard]] virtual Vec2 measure(const ButtonData& data,
                                       const ButtonInteractiveState& state,
                                       const ButtonStyleConfig& cfg,
                                       const BoxConstraints& constraints,
                                       const Theme& theme,
                                       RenderBox* child_box) = 0;

    // 2. 绘制按钮的所有视觉元素（背景、边框、圆角、阴影、水波纹、光效、图文内容）
    virtual void paint(PaintContext& context,
                       const Rect& bounds,
                       const ButtonData& data,
                       const ButtonInteractiveState& state,
                       const ButtonStyleConfig& cfg,
                       const Theme& theme,
                       const SurfaceMaterial* material_override,
                       RenderBox* child_box,
                       StyleHost& host) = 0;

    // 3. 响应逻辑层派发的交互事件（用于驱动水波纹、按压弹簧、过渡动画等）
    virtual void on_event(const ButtonStyleEvent& ev,
                          const ButtonData& data,
                          const ButtonInteractiveState& state,
                          const ButtonStyleConfig& cfg,
                          const Theme& theme,
                          StyleHost& host) {
        (void)ev; (void)data; (void)state; (void)cfg; (void)theme; (void)host;
    }

    // 4. 视觉属性查询（供外层组合控件或裁剪/过渡动画读取）
    [[nodiscard]] virtual float surface_corner_radius(const ButtonStyleConfig& cfg,
                                                      const ButtonInteractiveState& state,
                                                      const Theme& theme) const noexcept {
        (void)state; (void)theme;
        return cfg.custom_radius.value_or(4.0f);
    }

    [[nodiscard]] virtual float resolved_font_size(const ButtonStyleConfig& cfg,
                                                   const ButtonInteractiveState& state,
                                                   const Theme& theme) const noexcept {
        (void)state; (void)theme;
        return cfg.custom_font_size.value_or(13.5f);
    }

    [[nodiscard]] virtual Color resolved_text_color(const ButtonStyleConfig& cfg,
                                                    const ButtonInteractiveState& state,
                                                    const Theme& theme) const noexcept {
        (void)state; (void)theme;
        return cfg.custom_text.value_or(Color::white());
    }

    [[nodiscard]] virtual ResolvedButtonStyle resolve_tokens(const ButtonStyleConfig& cfg,
                                                             const ButtonInteractiveState& state,
                                                             const Theme& theme) const {
        return ButtonStyleResolver::resolve(cfg, state, theme);
    }
};

// ==============================================================================
// FluentButtonStyle — 框架内置默认 WinUI 3 / Fluent 2 按钮样式实现
// 全权负责：WinUI 3 配色与立体边、水波纹动效、触感按压弹簧、Pointer Reveal 光效、图文排版与绘制
// ==============================================================================
class FluentButtonStyle : public IButtonStyle {
public:
    FluentButtonStyle() = default;
    ~FluentButtonStyle() override = default;

    [[nodiscard]] Vec2 measure(const ButtonData& data,
                               const ButtonInteractiveState& state,
                               const ButtonStyleConfig& cfg,
                               const BoxConstraints& constraints,
                               const Theme& theme,
                               RenderBox* child_box) override;

    void paint(PaintContext& context,
               const Rect& bounds,
               const ButtonData& data,
               const ButtonInteractiveState& state,
               const ButtonStyleConfig& cfg,
               const Theme& theme,
               const SurfaceMaterial* material_override,
               RenderBox* child_box,
               StyleHost& host) override;

    void on_event(const ButtonStyleEvent& ev,
                  const ButtonData& data,
                  const ButtonInteractiveState& state,
                  const ButtonStyleConfig& cfg,
                  const Theme& theme,
                  StyleHost& host) override;

    [[nodiscard]] float surface_corner_radius(const ButtonStyleConfig& cfg,
                                              const ButtonInteractiveState& state,
                                              const Theme& theme) const noexcept override;

    [[nodiscard]] float resolved_font_size(const ButtonStyleConfig& cfg,
                                           const ButtonInteractiveState& state,
                                           const Theme& theme) const noexcept override;

    [[nodiscard]] Color resolved_text_color(const ButtonStyleConfig& cfg,
                                            const ButtonInteractiveState& state,
                                            const Theme& theme) const noexcept override;

    [[nodiscard]] ResolvedButtonStyle resolve_tokens(const ButtonStyleConfig& cfg,
                                                     const ButtonInteractiveState& state,
                                                     const Theme& theme) const override;

private:
    void begin_ripple(Vec2 local_pt, Vec2 bounds_size,
                      const ButtonStyleConfig& cfg,
                      const ButtonInteractiveState& state,
                      const Theme& theme,
                      StyleHost& host);
    void sync_tactile_config(const ButtonStyleConfig& cfg);

    // 排版缓存（纯样式层内部状态）
    std::vector<std::string> m_wrapped_lines;
    float m_cached_line_height{0.0f};

    // 水波纹 / Reveal / 触感按压动画状态（100% 归属样式层）
    MotionTween<float> m_ripple_radius_tween;
    MotionTween<float> m_ripple_opacity_tween;
    Vec2 m_ripple_center{0.0f, 0.0f};
    float m_ripple_radius{0.0f};
    float m_ripple_opacity{0.0f};
    bool m_ripple_active{false};
    bool m_reveal_active{false};
    PointF m_reveal_pos{0.0f, 0.0f};
    TactilePressPhysics m_tactile_press;
};

} // namespace ktui
