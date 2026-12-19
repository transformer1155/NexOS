#pragma once
// L5 Button —— data / style / logic 三件套
#include <ktui/widgets/widget.hpp>
#include <ktui/core/fn.hpp>

namespace ktui {

// ---- data layer ----
enum class ButtonAppearance : uint8_t { Primary, Secondary, Accent, Danger };
struct ButtonData {
    String text;
    ButtonAppearance appearance{ButtonAppearance::Secondary};
    bool pressed{false}, hovered{false}, disabled{false};
    float radius{6};
};

// ---- style layer ----
struct ResolvedButtonStyle { Color bg, bg_hover, bg_press, fg, border, focus; float radius{6}; };
class IButtonStyle {
public:
    virtual ~IButtonStyle() = default;
    virtual Vec2 measure(const ButtonData&, const BoxConstraints&) const noexcept = 0;
    virtual void paint(PaintContext&, Vec2, const ButtonData&, bool focused) noexcept = 0;
};
class FluentButtonStyle : public IButtonStyle {
public:
    Vec2 measure(const ButtonData&, const BoxConstraints&) const noexcept override;
    void paint(PaintContext&, Vec2, const ButtonData&, bool focused) noexcept override;
};

// ---- logic layer ----
class RenderButton : public RenderBox {
public:
    ButtonData data;
    IButtonStyle* style{nullptr};
    Fn<void()> on_click;
    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override { if (style) style->paint(p,size(),data,is_focused()); }
    InputMessageResult handle_input_message(const InputMessage& m) noexcept override;
    void cancel_pointer() noexcept override {
        if (data.pressed) { data.pressed = false; mark_needs_paint(); }
    }
};

class Button : public FluentWidget<Button, RenderButton> {
public:
    ButtonData data;
    Fn<void()> on_click;
    explicit Button(const char* t) { data.text.assign(t); }
    KTUI_FLUENT(Button, data.text, text, const char*)
    KTUI_FLUENT(Button, data.appearance, appearance, ButtonAppearance)
    KTUI_FLUENT(Button, data.disabled, disabled, bool)
    Button& onClick(Fn<void()> f) noexcept { on_click = f; mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r = static_cast<RenderButton&>(n);
        r.data = data; r.on_click = on_click;
        if (!r.style) { static FluentButtonStyle s; r.style = &s; }
    }
};

Vec2 measure_button(const ButtonData&, const BoxConstraints&) noexcept;
void paint_button(PaintContext&, Vec2, const ButtonData&, bool focused) noexcept;

} // namespace ktui
