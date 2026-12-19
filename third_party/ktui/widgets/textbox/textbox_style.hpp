#pragma once

// From Uiverse.io by WhiteNervosa - https://uiverse.io/WhiteNervosa/bad-mole-33
// MIT License, Copyright (c) WhiteNervosa (WhiteNervosa)

#include "textbox_data.hpp"
#include <ktui/animation/animation.hpp>
#include <ktui/animation/cubic_bezier.hpp>
#include <ktui/animation/spring_caret.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/material/material_painter.hpp>
#include <ktui/pal/platform_types.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace ktui {

// 文本框完全解析后的视觉样式快照 (Resolved Visual Tokens)
struct ResolvedTextBoxStyle {
    Color background{Color{0.14f, 0.14f, 0.16f, 1.0f}};
    Color border{Color::transparent()};                // 四周描边默认完全透明 (无左/右/顶边框)
    Color underline{Color{1.0f, 1.0f, 1.0f, 0.08f}};   // 底部 1px 静止底线 (:before)
    Color text{Color{0.95f, 0.95f, 0.98f, 1.0f}};
    Color placeholder{Color{0.50f, 0.50f, 0.55f, 1.0f}};
    Color caret{Color{0.0f, 0.525f, 0.941f, 1.0f}};
    Color selection{Color{0.0f, 120.0f / 255.0f, 212.0f / 255.0f, 1.0f}};
    Color selection_text{Color{1.0f, 1.0f, 1.0f, 1.0f}};
    Color focus_indicator{Color{0.0f, 0.525f, 0.941f, 1.0f}}; // 底部 2px 扩展高光线 (:after)

    float height{28.0f};            // 恢复原基准高度 28px
    float corner_radius{5.0f};      // 顶部圆角 5px (5px 5px 0px 0px)
    float border_width{0.0f};       // 默认无左/右/顶描边
    float underline_height{1.0f};   // 底部静止底线厚度 1px (:before)
    float focus_line_height{2.0f};  // 底部活动高亮线厚度 2px (:after)
    EdgeInsets padding{EdgeInsets(4.0f, 8.0f)};
    float font_size{13.0f};         // 恢复原基准字号 13px
    float caret_width{1.5f};        // 1.5px 精致光标
    uint32_t caret_blink_ms{530};   // 530ms 工业标准光标闪烁周期
};

// 文本框样式解析器 (TextBox Style Layer)
class TextBoxStyleResolver {
public:
    static ResolvedTextBoxStyle resolve(const TextBoxData& data,
                                        const TextBoxInteractiveState& state,
                                        const Theme& theme,
                                        std::optional<Color> custom_bg = std::nullopt,
                                        std::optional<Color> custom_border = std::nullopt,
                                        std::optional<Color> custom_focused_border = std::nullopt,
                                        std::optional<Color> custom_text = std::nullopt,
                                        std::optional<Color> custom_placeholder = std::nullopt,
                                        std::optional<float> custom_height = std::nullopt,
                                        std::optional<float> custom_radius = std::nullopt,
                                        std::optional<EdgeInsets> custom_padding = std::nullopt,
                                        std::optional<float> custom_font_size = std::nullopt);
};

// TextBox 渲染期只读状态快照 (由逻辑层传入样式层)
struct TextBoxPaintState {
    std::string display_text;
    size_t preedit_start{0};
    std::string_view ime_preedit;
    size_t ime_preedit_cursor{0};
    bool has_selection{false};
    size_t sel_start_display{0};
    size_t sel_end_display{0};
    float scroll_offset_x{0.0f};
    bool blink_visible{true};
    bool borderless_inline{false};
    bool smooth_caret{true};
    bool inset_shadow{false};
    std::string_view ghost_suffix;
    std::string_view ghost_badge;
    bool show_status_dot{false};
    Color status_dot_color{0.10f, 0.72f, 0.45f, 1.0f};
    const SurfaceMaterial* surface_override{nullptr};
};

// =========================================================================
// TextBox 样式抽象接口 (TextBox Pluggable Style Interface)
// =========================================================================
class ITextBoxStyle {
public:
    virtual ~ITextBoxStyle() = default;

    [[nodiscard]] virtual std::unique_ptr<ITextBoxStyle> clone() const = 0;

    [[nodiscard]] virtual Vec2 measure(const TextBoxData& data,
                                       const TextBoxInteractiveState& state,
                                       const ResolvedTextBoxStyle& resolved,
                                       float preferred_width,
                                       const BoxConstraints& constraints,
                                       const Theme& theme) const = 0;

    virtual void on_focus_changed(bool /*focused*/, StyleHost& /*host*/) {}
    virtual void on_caret_activity() {}
    virtual void on_reset_caret() {}

    virtual void paint(PaintContext& ctx,
                       const Rect& bounds,
                       const TextBoxData& data,
                       const TextBoxInteractiveState& state,
                       const ResolvedTextBoxStyle& resolved,
                       const TextBoxPaintState& paint_state,
                       const Theme& theme,
                       StyleHost& host) = 0;
};

// =========================================================================
// 默认 WinUI 3 / Fluent 2 TextBox 样式 (FluentTextBoxStyle)
// =========================================================================
class FluentTextBoxStyle : public ITextBoxStyle {
public:
    FluentTextBoxStyle() = default;
    ~FluentTextBoxStyle() override = default;

    [[nodiscard]] std::unique_ptr<ITextBoxStyle> clone() const override {
        return std::make_unique<FluentTextBoxStyle>();
    }

    [[nodiscard]] Vec2 measure(const TextBoxData& data,
                               const TextBoxInteractiveState& state,
                               const ResolvedTextBoxStyle& resolved,
                               float preferred_width,
                               const BoxConstraints& constraints,
                               const Theme& theme) const override;

    void on_focus_changed(bool focused, StyleHost& host) override;
    void on_caret_activity() override;
    void on_reset_caret() override;

    void paint(PaintContext& ctx,
               const Rect& bounds,
               const TextBoxData& data,
               const TextBoxInteractiveState& state,
               const ResolvedTextBoxStyle& resolved,
               const TextBoxPaintState& paint_state,
               const Theme& theme,
               StyleHost& host) override;

private:
    static Color lerp_color(const Color& a, const Color& b, float t) noexcept;

    static constexpr float kBeforeDurationSec = 0.20f;
    static constexpr float kAfterDurationSec = 0.25f;
    static constexpr float kPlaceholderDurationSec = 0.25f;
    static constexpr float kBgDurationSec = 0.20f;
    static constexpr CubicBezier kCurveBefore{0.4f, 0.0f, 0.2f, 1.0f};
    static constexpr CubicBezier kCurveAfter{0.0f, 0.0f, 0.2f, 1.0f};
    static constexpr CubicBezier kCurveBg{0.25f, 0.8f, 0.25f, 1.0f};

    MotionTween<float> m_focus_line_tween;
    std::chrono::steady_clock::time_point m_last_tick_time{};

    float m_before_from{0.0f};
    float m_before_to{0.0f};
    float m_before_progress{0.0f};
    float m_before_elapsed{kBeforeDurationSec};

    float m_after_from{0.0f};
    float m_after_to{0.0f};
    float m_after_scale{0.0f};
    float m_after_elapsed{kAfterDurationSec};

    float m_placeholder_from{1.0f};
    float m_placeholder_to{1.0f};
    float m_placeholder_opacity{1.0f};
    float m_placeholder_elapsed{kPlaceholderDurationSec};

    bool m_bg_initialized{false};
    Color m_bg_from{};
    Color m_bg_to{};
    Color m_bg_current{};
    float m_bg_elapsed{kBgDurationSec};

    SpringCaretSolver m_spring_caret;
};

} // namespace ktui
