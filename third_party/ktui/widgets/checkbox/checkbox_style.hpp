#pragma once

#include "checkbox_data.hpp"
#include <ktui/animation/motion.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/pal/platform_types.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace ktui {

// 复选框通用样式配置与覆写参数 (Style Layer)
struct CheckboxStyleConfig {
    float box_size{18.0f};
    float corner_radius{3.0f};
    float font_size{13.0f};
    float gap{8.0f};

    std::optional<Color> custom_bg_normal;
    std::optional<Color> custom_bg_checked;
    std::optional<Color> custom_border;
    std::optional<Color> custom_check_mark;
    std::optional<Color> custom_text;
    std::optional<float> custom_box_size;
    std::optional<float> custom_radius;
    std::optional<float> custom_font_size;
};

// 逻辑层 -> 样式层的语义事件
struct CheckboxStyleEvent {
    enum class Kind {
        StateChanged,
        PointerEnter,
        PointerExit,
        PressDown,
        PressUp,
        FocusChanged
    };

    Kind kind{Kind::StateChanged};
    CheckState state{CheckState::Unchecked};
    bool animate{true};
    bool gained_focus{false};
};

// 复选框解析后的视觉样式快照
struct ResolvedCheckboxStyle {
    Color box_background{Color::transparent()};
    Color box_border{Color{1.0f, 1.0f, 1.0f, 0.45f}};
    Color check_mark{Color::white()};
    Color text{Color{0.95f, 0.95f, 0.98f, 1.0f}};
    Color focus_ring{Color{0.0f, 0.525f, 0.941f, 1.0f}};

    float box_size{18.0f};
    float corner_radius{3.0f};
    float border_width{1.2f};
    float stroke_width{1.9f};
    float font_size{13.0f};
    float gap{8.0f};
    EdgeInsets padding{EdgeInsets(2.0f, 4.0f)};
};

class CheckboxStyleResolver {
public:
    static ResolvedCheckboxStyle resolve(const CheckboxData& data,
                                         const CheckboxInteractiveState& state,
                                         const CheckboxStyleConfig& cfg,
                                         const Theme& theme);
};

// ==============================================================================
// ICheckboxStyle — 可插拔复选框样式抽象接口
// ==============================================================================
class ICheckboxStyle {
public:
    virtual ~ICheckboxStyle() = default;

    [[nodiscard]] virtual Vec2 measure(const CheckboxData& data,
                                       const CheckboxInteractiveState& state,
                                       const CheckboxStyleConfig& cfg,
                                       const BoxConstraints& constraints,
                                       const Theme& theme) = 0;

    virtual void paint(PaintContext& context,
                       const Rect& bounds,
                       const CheckboxData& data,
                       const CheckboxInteractiveState& state,
                       const CheckboxStyleConfig& cfg,
                       const Theme& theme,
                       StyleHost& host) = 0;

    virtual void on_event(const CheckboxStyleEvent& ev,
                          const CheckboxData& data,
                          const CheckboxInteractiveState& state,
                          const CheckboxStyleConfig& cfg,
                          const Theme& theme,
                          StyleHost& host) {
        (void)ev; (void)data; (void)state; (void)cfg; (void)theme; (void)host;
    }

    [[nodiscard]] virtual ResolvedCheckboxStyle resolve_tokens(const CheckboxData& data,
                                                               const CheckboxInteractiveState& state,
                                                               const CheckboxStyleConfig& cfg,
                                                               const Theme& theme) const {
        return CheckboxStyleResolver::resolve(data, state, cfg, theme);
    }
};

// ==============================================================================
// FluentCheckboxStyle — 内置默认 WinUI / Fluent 复选框样式
// 负责：方框/边框/对勾生长动效/半选横杠动效/折行排版与绘制
// ==============================================================================
class FluentCheckboxStyle : public ICheckboxStyle {
public:
    FluentCheckboxStyle() : m_last_tick_time(std::chrono::steady_clock::now()) {}
    ~FluentCheckboxStyle() override = default;

    [[nodiscard]] Vec2 measure(const CheckboxData& data,
                               const CheckboxInteractiveState& state,
                               const CheckboxStyleConfig& cfg,
                               const BoxConstraints& constraints,
                               const Theme& theme) override;

    void paint(PaintContext& context,
               const Rect& bounds,
               const CheckboxData& data,
               const CheckboxInteractiveState& state,
               const CheckboxStyleConfig& cfg,
               const Theme& theme,
               StyleHost& host) override;

    void on_event(const CheckboxStyleEvent& ev,
                  const CheckboxData& data,
                  const CheckboxInteractiveState& state,
                  const CheckboxStyleConfig& cfg,
                  const Theme& theme,
                  StyleHost& host) override;

private:
    MotionTween<float> m_fill_tween;
    MotionTween<float> m_check_tween;
    MotionTween<float> m_indeterminate_tween;
    std::chrono::steady_clock::time_point m_last_tick_time;
    std::vector<std::string> m_wrapped_lines;
};

} // namespace ktui
