#pragma once
// L5 Label —— data / style / logic 三件套（对应上游三个同名文件）
#include <ktui/widgets/widget.hpp>
#include <ktui/paint/font_engine.hpp>

namespace ktui {

// ---- data layer ----
enum class LabelVariant : uint8_t { Body, Caption, Subtitle, Title, Accent, Success, Warning, Error };
struct LabelData {
    String text;
    LabelVariant variant{LabelVariant::Body};
    bool pill{false}, required{false}, disabled{false}, bold{false}, italic{false};
    float font_size{0};
};

// ---- style layer ----
struct ResolvedLabelStyle {
    Color fg{1,1,1,0.96f}, bg{0,0,0,0}, bd{1,1,1,0.11f}, focus{0.38f,0.65f,1,1};
    float radius{4}, font{13.5f}, pad_x{4}, pad_y{2};
};
class ILabelStyle {
public:
    virtual ~ILabelStyle() = default;
    virtual Vec2 measure(const LabelData&, const BoxConstraints&) const noexcept = 0;
    virtual void paint(PaintContext&, Vec2, const LabelData&, bool focused) noexcept = 0;
};
class FluentLabelStyle : public ILabelStyle {
public:
    Vec2 measure(const LabelData& d, const BoxConstraints& c) const noexcept override;
    void paint(PaintContext& p, Vec2 s, const LabelData& d, bool focused) noexcept override;
};

// ---- logic layer ----
class RenderLabel : public RenderBox {
public:
    LabelData data;
    ILabelStyle* style{nullptr};
    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override {
        if (style) style->paint(p, size(), data, is_focused());
    }
    InputMessageResult handle_input_message(const InputMessage&) noexcept override { return InputMessageResult::Ignored; }
};

class Label : public FluentWidget<Label, RenderLabel> {
public:
    LabelData data;
    explicit Label(const char* t) { data.text.assign(t); }
    KTUI_FLUENT(Label, data.text, text, const char*)
    KTUI_FLUENT(Label, data.variant, variant, LabelVariant)
    KTUI_FLUENT(Label, data.pill, pill, bool)
    KTUI_FLUENT(Label, data.disabled, disabled, bool)
    KTUI_FLUENT(Label, data.font_size, font_size, float)
    void sync(RenderBox& n) noexcept override {
        auto& r = static_cast<RenderLabel&>(n);
        r.data = data;
        if (!r.style) { static FluentLabelStyle s; r.style = &s; }
    }
};

Vec2 measure_label(const LabelData& d, const BoxConstraints& c) noexcept;
void paint_label(PaintContext& p, Vec2 s, const LabelData& d, bool focused) noexcept;

} // namespace ktui
