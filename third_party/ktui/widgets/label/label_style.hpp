#pragma once

#include "label_data.hpp"
#include <ktui/layout/box_constraints.hpp>
#include <ktui/pal/platform_types.hpp>
#include <ktui/presentation/paint_context.hpp>
#include <ktui/theme/style_registry.hpp>
#include <ktui/theme/theme.hpp>

#include <memory>

namespace ktui {

// Label 解析后视觉样式快照 (Fluent 2 Resolved Visual Tokens)
struct ResolvedLabelStyle {
    Color background{Color::transparent()};
    Color surface{Color::transparent()};
    Color border{Color::transparent()};
    Color text_primary{Color::white()};
    Color text_secondary{Color::white()};
    Color accent{Color::transparent()};
    Color hover_overlay{Color::transparent()};
    Color active_overlay{Color::transparent()};
    Color focus_ring{Color::transparent()};
    float corner_radius{4.0f};
    float font_size{13.0f};
    EdgeInsets padding{EdgeInsets(4.0f, 8.0f)};
};

// Label 主题样式解析器 (Style Layer)
class LabelStyleResolver {
public:
    [[nodiscard]] static ResolvedLabelStyle resolve(const Theme& theme) noexcept;
};

// =========================================================================
// Label 样式抽象接口 (Label Pluggable Style Interface)
// =========================================================================
class ILabelStyle {
public:
    virtual ~ILabelStyle() = default;

    [[nodiscard]] virtual std::unique_ptr<ILabelStyle> clone() const = 0;

    [[nodiscard]] virtual Vec2 measure(const LabelData& data,
                                       const BoxConstraints& constraints,
                                       const Theme& theme) const = 0;

    virtual void paint(PaintContext& ctx,
                       Vec2 size,
                       const LabelData& data,
                       const Theme& theme) = 0;
};

// =========================================================================
// 默认 WinUI 3 / Fluent 2 Label 样式 (FluentLabelStyle)
// =========================================================================
class FluentLabelStyle : public ILabelStyle {
public:
    FluentLabelStyle() = default;
    ~FluentLabelStyle() override = default;

    [[nodiscard]] std::unique_ptr<ILabelStyle> clone() const override {
        return std::make_unique<FluentLabelStyle>();
    }

    [[nodiscard]] Vec2 measure(const LabelData& data,
                               const BoxConstraints& constraints,
                               const Theme& theme) const override;

    void paint(PaintContext& ctx,
               Vec2 size,
               const LabelData& data,
               const Theme& theme) override;

private:
    [[nodiscard]] static float effective_font_size(const LabelData& data) noexcept;
    static void resolve_colors(LabelVariant variant, bool is_dark, Color& fg, Color& bg, Color& bd) noexcept;
};

} // namespace ktui
