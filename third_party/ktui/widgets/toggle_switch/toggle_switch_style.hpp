#pragma once

#include "toggle_switch_data.hpp"
#include <ktui/animation/cubic_bezier.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/pal/platform_types.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>

#include <chrono>
#include <string>
#include <vector>

namespace ktui {

// 开关通用样式配置 (Style Layer)
struct ToggleSwitchStyleConfig {
    float track_width{40.0f};
    float track_height{20.0f};
    float font_size{13.0f};
    float gap{8.0f};
    bool inset_shadow{false};
};

// 逻辑层 -> 样式层的语义事件
struct ToggleSwitchStyleEvent {
    enum class Kind {
        CheckedChanged,
        DragUpdate,
        DragCancel,
        PointerEnter,
        PointerExit,
        FocusChanged
    };

    Kind kind{Kind::CheckedChanged};
    bool checked{false};
    bool animate{true};
    float drag_progress{0.0f};
};

struct ResolvedToggleSwitchStyle {
    Color track_off{Color{1.0f, 1.0f, 1.0f, 0.22f}};
    Color track_on{Color{0.0f, 0.525f, 0.941f, 1.0f}};
    Color thumb{Color::white()};
    Color cross_color{Color{0.28f, 0.30f, 0.34f, 0.90f}};
    Color check_color{Color{0.0f, 0.525f, 0.941f, 1.0f}};
    Color label_color{Color{0.95f, 0.95f, 0.98f, 1.0f}};

    float track_width{40.0f};
    float track_height{20.0f};
    float thumb_diameter{14.0f};
    float thumb_offset{3.0f};
    float font_size{13.0f};
    float gap{8.0f};
};

class ToggleSwitchStyleResolver {
public:
    static ResolvedToggleSwitchStyle resolve(const ToggleSwitchStyleConfig& cfg,
                                             const ToggleSwitchInteractiveState& state,
                                             const Theme& theme);
};

// ==============================================================================
// IToggleSwitchStyle — 可插拔开关样式抽象接口
// ==============================================================================
class IToggleSwitchStyle {
public:
    virtual ~IToggleSwitchStyle() = default;

    [[nodiscard]] virtual Vec2 measure(const ToggleSwitchData& data,
                                       const ToggleSwitchInteractiveState& state,
                                       const ToggleSwitchStyleConfig& cfg,
                                       const BoxConstraints& constraints,
                                       const Theme& theme) = 0;

    virtual void paint(PaintContext& ctx,
                       const Rect& bounds,
                       const ToggleSwitchData& data,
                       const ToggleSwitchInteractiveState& state,
                       const ToggleSwitchStyleConfig& cfg,
                       const Theme& theme,
                       StyleHost& host) = 0;

    virtual void on_event(const ToggleSwitchStyleEvent& ev,
                          const ToggleSwitchData& data,
                          const ToggleSwitchInteractiveState& state,
                          const ToggleSwitchStyleConfig& cfg,
                          const Theme& theme,
                          StyleHost& host) {
        (void)ev; (void)data; (void)state; (void)cfg; (void)theme; (void)host;
    }
};

// ==============================================================================
// FluentToggleSwitchStyle — 框架内置默认开关样式（含四路弹性动效、尾随高光与折行排版）
// ==============================================================================
class FluentToggleSwitchStyle : public IToggleSwitchStyle {
public:
    FluentToggleSwitchStyle() = default;
    ~FluentToggleSwitchStyle() override = default;

    [[nodiscard]] Vec2 measure(const ToggleSwitchData& data,
                               const ToggleSwitchInteractiveState& state,
                               const ToggleSwitchStyleConfig& cfg,
                               const BoxConstraints& constraints,
                               const Theme& theme) override;

    void paint(PaintContext& ctx,
               const Rect& bounds,
               const ToggleSwitchData& data,
               const ToggleSwitchInteractiveState& state,
               const ToggleSwitchStyleConfig& cfg,
               const Theme& theme,
               StyleHost& host) override;

    void on_event(const ToggleSwitchStyleEvent& ev,
                  const ToggleSwitchData& data,
                  const ToggleSwitchInteractiveState& state,
                  const ToggleSwitchStyleConfig& cfg,
                  const Theme& theme,
                  StyleHost& host) override;

private:
    static constexpr float kDurationSec = 0.20f;
    static constexpr CubicBezier kBounceCurve{0.27f, 0.20f, 0.25f, 1.51f};
    static constexpr CubicBezier kEffectCurve{0.42f, 0.00f, 0.58f, 1.00f};

    bool m_anim_initialized{false};
    float m_from{0.0f};
    float m_to{0.0f};
    float m_bounce_val{0.0f};
    float m_effect_val{0.0f};
    float m_elapsed{kDurationSec};
    std::chrono::steady_clock::time_point m_last_tick_time{};
    std::vector<std::string> m_wrapped_lines;
};

} // namespace ktui
