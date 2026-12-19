#pragma once

#include "slider_data.hpp"
#include <ktui/layout/box_constraints.hpp>
#include <ktui/pal/platform_types.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>

#include <chrono>

namespace ktui {

// 滑块通用样式配置 (Style Layer)
struct SliderStyleConfig {
    float track_height{4.0f};
    float thumb_radius{10.0f};
    float width{180.0f};
    float height{32.0f};
    float tick_frequency{0.0f};
    bool show_ticks{false};
    bool inset_shadow{false};
};

// 逻辑层 -> 样式层的语义事件
struct SliderStyleEvent {
    enum class Kind {
        InteractionChanged,
        ValueChanged,
        FocusChanged
    };
    Kind kind{Kind::InteractionChanged};
};

struct ResolvedSliderStyle {
    Color track_inactive;
    Color track_active;
    Color thumb_fill;
    Color thumb_border;
    Color thumb_core;
    Color shadow_color;
    Color tick_color;
    Color focus_ring;

    float track_height{4.0f};
    float thumb_radius{10.0f};
    float thumb_scale{1.0f};
    float border_width{1.0f};
    float core_radius{5.5f};
};

class SliderStyleResolver {
public:
    static ResolvedSliderStyle resolve(const SliderStyleConfig& cfg,
                                       const SliderInteractiveState& state,
                                       const Theme& theme,
                                       float hover_progress = 0.0f,
                                       float press_progress = 0.0f);
};

// ==============================================================================
// ISliderStyle — 可插拔滑块样式抽象接口
// ==============================================================================
class ISliderStyle {
public:
    virtual ~ISliderStyle() = default;

    [[nodiscard]] virtual Vec2 measure(const SliderData& data,
                                       const SliderInteractiveState& state,
                                       const SliderStyleConfig& cfg,
                                       const BoxConstraints& constraints,
                                       const Theme& theme) = 0;

    virtual void paint(PaintContext& ctx,
                       const Rect& bounds,
                       const SliderData& data,
                       const SliderInteractiveState& state,
                       const SliderStyleConfig& cfg,
                       const Theme& theme,
                       StyleHost& host) = 0;

    virtual void on_event(const SliderStyleEvent& ev,
                          const SliderData& data,
                          const SliderInteractiveState& state,
                          const SliderStyleConfig& cfg,
                          const Theme& theme,
                          StyleHost& host) {
        (void)ev; (void)data; (void)state; (void)cfg; (void)theme; (void)host;
    }

    // 样式层返回手柄碰撞半径（供逻辑层将指针坐标精确映射到归一化数值）
    [[nodiscard]] virtual float thumb_hit_radius(const SliderStyleConfig& cfg) const noexcept {
        return cfg.thumb_radius > 0.0f ? cfg.thumb_radius : 10.0f;
    }
};

// ==============================================================================
// FluentSliderStyle — 框架内置默认 WinUI 3 / Fluent 2 滑块样式
// ==============================================================================
class FluentSliderStyle : public ISliderStyle {
public:
    FluentSliderStyle() = default;
    ~FluentSliderStyle() override = default;

    [[nodiscard]] Vec2 measure(const SliderData& data,
                               const SliderInteractiveState& state,
                               const SliderStyleConfig& cfg,
                               const BoxConstraints& constraints,
                               const Theme& theme) override;

    void paint(PaintContext& ctx,
               const Rect& bounds,
               const SliderData& data,
               const SliderInteractiveState& state,
               const SliderStyleConfig& cfg,
               const Theme& theme,
               StyleHost& host) override;

    void on_event(const SliderStyleEvent& ev,
                  const SliderData& data,
                  const SliderInteractiveState& state,
                  const SliderStyleConfig& cfg,
                  const Theme& theme,
                  StyleHost& host) override;

private:
    void update_animations(const SliderInteractiveState& state, StyleHost& host);

    float m_hover_progress{0.0f};
    float m_press_progress{0.0f};
    std::chrono::steady_clock::time_point m_last_anim_time{};
};

} // namespace ktui
