#pragma once
// L5 ToggleSwitch —— data / style / logic 三件套
#include <ktui/widgets/widget.hpp>
#include <ktui/core/fn.hpp>

namespace ktui {

// ---- data layer ----
struct ToggleData { bool on{false}, pressed{false}, disabled{false}; float width{40}, height{20}; };

// ---- style layer ----
class IToggleStyle {
public:
    virtual ~IToggleStyle() = default;
    virtual Vec2 measure(const ToggleData&, const BoxConstraints&) const noexcept = 0;
    virtual void paint(PaintContext&, Vec2, const ToggleData&, bool focused) noexcept = 0;
};
class FluentToggleStyle : public IToggleStyle {
public:
    Vec2 measure(const ToggleData&, const BoxConstraints&) const noexcept override;
    void paint(PaintContext&, Vec2, const ToggleData&, bool focused) noexcept override;
};

// ---- logic layer ----
class RenderToggle : public RenderBox {
public:
    ToggleData data;
    IToggleStyle* style{nullptr};
    Fn<void(bool)> on_changed;
    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override { if (style) style->paint(p,size(),data,is_focused()); }
    InputMessageResult handle_input_message(const InputMessage&) noexcept override;
};

class ToggleSwitch : public FluentWidget<ToggleSwitch, RenderToggle> {
public:
    ToggleData data;
    Fn<void(bool)> on_changed;
    KTUI_FLUENT(ToggleSwitch, data.on, on, bool)
    KTUI_FLUENT(ToggleSwitch, data.disabled, disabled, bool)
    ToggleSwitch& onChanged(Fn<void(bool)> f) noexcept { on_changed=f; mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r=static_cast<RenderToggle&>(n); r.data=data; r.on_changed=on_changed;
        if (!r.style) { static FluentToggleStyle s; r.style=&s; }
    }
};

Vec2 measure_toggle(const ToggleData&, const BoxConstraints&) noexcept;
void paint_toggle(PaintContext&, Vec2, const ToggleData&, bool focused) noexcept;

} // namespace ktui
