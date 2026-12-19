#pragma once
// L5 Checkbox —— data / style / logic 三件套
#include <ktui/widgets/widget.hpp>
#include <ktui/core/fn.hpp>

namespace ktui {

// ---- data layer ----
struct CheckboxData { String text; bool checked{false}, pressed{false}, hovered{false}, disabled{false}; float box{18}; };

// ---- style layer ----
class ICheckboxStyle {
public:
    virtual ~ICheckboxStyle() = default;
    virtual Vec2 measure(const CheckboxData&, const BoxConstraints&) const noexcept = 0;
    virtual void paint(PaintContext&, Vec2, const CheckboxData&, bool focused) noexcept = 0;
};
class FluentCheckboxStyle : public ICheckboxStyle {
public:
    Vec2 measure(const CheckboxData&, const BoxConstraints&) const noexcept override;
    void paint(PaintContext&, Vec2, const CheckboxData&, bool focused) noexcept override;
};

// ---- logic layer ----
class RenderCheckbox : public RenderBox {
public:
    CheckboxData data;
    ICheckboxStyle* style{nullptr};
    Fn<void(bool)> on_changed;
    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override { if (style) style->paint(p,size(),data,is_focused()); }
    InputMessageResult handle_input_message(const InputMessage&) noexcept override;
};

class Checkbox : public FluentWidget<Checkbox, RenderCheckbox> {
public:
    CheckboxData data;
    Fn<void(bool)> on_changed;
    explicit Checkbox(const char* t) { data.text.assign(t); }
    KTUI_FLUENT(Checkbox, data.text, text, const char*)
    KTUI_FLUENT(Checkbox, data.checked, checked, bool)
    KTUI_FLUENT(Checkbox, data.disabled, disabled, bool)
    Checkbox& onChanged(Fn<void(bool)> f) noexcept { on_changed=f; mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r=static_cast<RenderCheckbox&>(n); r.data=data; r.on_changed=on_changed;
        if (!r.style) { static FluentCheckboxStyle s; r.style=&s; }
    }
};

Vec2 measure_checkbox(const CheckboxData&, const BoxConstraints&) noexcept;
void paint_checkbox(PaintContext&, Vec2, const CheckboxData&, bool focused) noexcept;

} // namespace ktui
