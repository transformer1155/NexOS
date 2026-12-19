#include <ktui/widgets/label/label_style.hpp>
#include <ktui/presentation/svg_engine.hpp>
#include <ktui/presentation/text_measure.hpp>

#include <algorithm>
#include <cmath>

namespace ktui {

ResolvedLabelStyle LabelStyleResolver::resolve(const Theme& theme) noexcept {
    ResolvedLabelStyle style;
    style.background = theme.colors.background;
    style.surface = theme.colors.surface;
    style.border = theme.colors.border;
    style.text_primary = theme.colors.text_primary;
    style.text_secondary = theme.colors.text_secondary;
    style.accent = theme.colors.primary;
    style.hover_overlay = theme.colors.hover_overlay;
    style.active_overlay = theme.colors.active_overlay;
    style.focus_ring = theme.colors.focus_ring;
    style.corner_radius = theme.radii.md;
    style.font_size = theme.typography.base;
    style.padding = EdgeInsets(theme.spacing.xs, theme.spacing.md);
    return style;
}

float FluentLabelStyle::effective_font_size(const LabelData& data) noexcept {
    if (data.font_size_override > 0.0f) return data.font_size_override;
    switch (data.variant) {
        case LabelVariant::Caption:  return 12.0f;
        case LabelVariant::Subtitle: return 16.0f;
        case LabelVariant::Title:    return 20.0f;
        default:                     return data.pill ? 12.0f : 13.5f;
    }
}

void FluentLabelStyle::resolve_colors(LabelVariant variant, bool is_dark, Color& fg, Color& bg, Color& bd) noexcept {
    if (is_dark) {
        switch (variant) {
            case LabelVariant::Caption:
                fg = Color{1.0f, 1.0f, 1.0f, 0.68f};
                bg = Color{1.0f, 1.0f, 1.0f, 0.06f};
                bd = Color{1.0f, 1.0f, 1.0f, 0.10f};
                break;
            case LabelVariant::Accent:
                fg = Color{96.0f / 255.0f, 205.0f / 255.0f, 255.0f / 255.0f, 1.0f};
                bg = Color{96.0f / 255.0f, 205.0f / 255.0f, 255.0f / 255.0f, 0.14f};
                bd = Color{96.0f / 255.0f, 205.0f / 255.0f, 255.0f / 255.0f, 0.28f};
                break;
            case LabelVariant::Success:
                fg = Color{108.0f / 255.0f, 203.0f / 255.0f, 95.0f / 255.0f, 1.0f};
                bg = Color{108.0f / 255.0f, 203.0f / 255.0f, 95.0f / 255.0f, 0.14f};
                bd = Color{108.0f / 255.0f, 203.0f / 255.0f, 95.0f / 255.0f, 0.28f};
                break;
            case LabelVariant::Warning:
                fg = Color{252.0f / 255.0f, 225.0f / 255.0f, 0.0f, 1.0f};
                bg = Color{252.0f / 255.0f, 225.0f / 255.0f, 0.0f, 0.13f};
                bd = Color{252.0f / 255.0f, 225.0f / 255.0f, 0.0f, 0.26f};
                break;
            case LabelVariant::Error:
                fg = Color{255.0f / 255.0f, 153.0f / 255.0f, 164.0f / 255.0f, 1.0f};
                bg = Color{255.0f / 255.0f, 153.0f / 255.0f, 164.0f / 255.0f, 0.14f};
                bd = Color{255.0f / 255.0f, 153.0f / 255.0f, 164.0f / 255.0f, 0.28f};
                break;
            default:
                fg = Color{1.0f, 1.0f, 1.0f, 0.96f};
                bg = Color{1.0f, 1.0f, 1.0f, 0.07f};
                bd = Color{1.0f, 1.0f, 1.0f, 0.11f};
                break;
        }
    } else {
        switch (variant) {
            case LabelVariant::Caption:
                fg = Color{0.0f, 0.0f, 0.0f, 0.62f};
                bg = Color{0.0f, 0.0f, 0.0f, 0.045f};
                bd = Color{0.0f, 0.0f, 0.0f, 0.08f};
                break;
            case LabelVariant::Accent:
                fg = Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 1.0f};
                bg = Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 0.10f};
                bd = Color{0.0f, 95.0f / 255.0f, 184.0f / 255.0f, 0.22f};
                break;
            case LabelVariant::Success:
                fg = Color{15.0f / 255.0f, 123.0f / 255.0f, 15.0f / 255.0f, 1.0f};
                bg = Color{15.0f / 255.0f, 123.0f / 255.0f, 15.0f / 255.0f, 0.10f};
                bd = Color{15.0f / 255.0f, 123.0f / 255.0f, 15.0f / 255.0f, 0.22f};
                break;
            case LabelVariant::Warning:
                fg = Color{157.0f / 255.0f, 93.0f / 255.0f, 0.0f, 1.0f};
                bg = Color{157.0f / 255.0f, 93.0f / 255.0f, 0.0f, 0.10f};
                bd = Color{157.0f / 255.0f, 93.0f / 255.0f, 0.0f, 0.22f};
                break;
            case LabelVariant::Error:
                fg = Color{196.0f / 255.0f, 43.0f / 255.0f, 28.0f / 255.0f, 1.0f};
                bg = Color{196.0f / 255.0f, 43.0f / 255.0f, 28.0f / 255.0f, 0.10f};
                bd = Color{196.0f / 255.0f, 43.0f / 255.0f, 28.0f / 255.0f, 0.22f};
                break;
            default:
                fg = Color{0.0f, 0.0f, 0.0f, 0.90f};
                bg = Color{0.0f, 0.0f, 0.0f, 0.045f};
                bd = Color{0.0f, 0.0f, 0.0f, 0.09f};
                break;
        }
    }
}

Vec2 FluentLabelStyle::measure(const LabelData& data,
                               const BoxConstraints& constraints,
                               const Theme& /*theme*/) const {
    const float fs = effective_font_size(data);
    const float pad_x = data.pill ? 10.0f : 0.0f;
    const float pad_y = data.pill ? 4.0f : 2.0f;
    const bool has_icon = !data.svg_path.empty();
    const float icon_sz = std::clamp(fs + 1.0f, 12.0f, 18.0f);

    Vec2 ts = data.text.empty() ? Vec2{0.0f, fs * 1.25f} : TextMeasure::measure(data.text, fs, data.font_weight, data.italic);
    float w = pad_x * 2.0f + ts.x + (data.italic ? 2.0f : 0.0f);
    if (has_icon) w += icon_sz + (data.text.empty() ? 0.0f : 6.0f);
    if (data.required) w += 10.0f;
    float h = std::max(ts.y, has_icon ? icon_sz : 0.0f) + pad_y * 2.0f;
    if (data.pill) h = std::max(h, 24.0f);

    return constraints.constrain(Vec2{std::ceil(w), std::ceil(h)});
}

void FluentLabelStyle::paint(PaintContext& ctx,
                             Vec2 size,
                             const LabelData& data,
                             const Theme& theme) {
    const float fs = effective_font_size(data);
    const float pad_x = data.pill ? 10.0f : 0.0f;
    const bool has_icon = !data.svg_path.empty();
    const float icon_sz = std::clamp(fs + 1.0f, 12.0f, 18.0f);

    Color fg, bg, bd;
    resolve_colors(data.variant, theme.is_dark, fg, bg, bd);
    if (data.disabled) {
        fg.a *= 0.42f;
        bg.a *= 0.5f;
        bd.a *= 0.5f;
    }

    Rect b = Rect::from_xywh(0.0f, 0.0f, size.x, size.y);
    if (data.pill) {
        float rad = size.y * 0.5f;
        ctx.draw_rect(b, bg, rad, 0.0f);
        ctx.draw_rect(b, bd, rad, 1.0f);
    }

    float cur_x = pad_x;
    if (has_icon) {
        Rect ir = Rect::from_xywh(
            std::round(cur_x),
            std::round((size.y - icon_sz) * 0.5f),
            icon_sz, icon_sz);
        SvgEngine::draw_svg_path(ctx, data.svg_path, 24.0f, 24.0f, ir, fg);
        cur_x += icon_sz + 6.0f;
    }

    if (!data.text.empty()) {
        Vec2 ts = TextMeasure::measure(data.text, fs, data.font_weight, data.italic);
        float tx = std::round(cur_x);
        float ty = std::round((size.y - ts.y) * 0.5f);
        ctx.draw_text(data.text, PointF{tx, ty}, fs, fg, data.font_weight, data.italic);
        if (data.underline) {
            float uy = std::round(ty + ts.y - 1.5f);
            ctx.draw_rect(Rect::from_xywh(tx, uy, ts.x, 1.0f), fg, 0.0f, 0.0f);
        }
        if (data.strikethrough) {
            float sy = std::round(ty + ts.y * 0.52f);
            ctx.draw_rect(Rect::from_xywh(tx, sy, ts.x, 1.0f), fg, 0.0f, 0.0f);
        }
        cur_x += ts.x;
    }

    if (data.required) {
        Color star_col = theme.is_dark
            ? Color{1.0f, 0.60f, 0.64f, data.disabled ? 0.4f : 1.0f}
            : Color{0.77f, 0.17f, 0.11f, data.disabled ? 0.4f : 1.0f};
        Vec2 ss = TextMeasure::measure("*", fs);
        ctx.draw_text("*", PointF{std::round(cur_x + 3.0f), std::round((size.y - ss.y) * 0.5f)}, fs, star_col);
    }
}

} // namespace ktui
