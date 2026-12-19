#pragma once
// L5 Slider —— data / style / logic 三件套
#include <ktui/widgets/widget.hpp>
#include <ktui/core/fn.hpp>

namespace ktui {

// ---- data layer ----
struct SliderData {
    float value{0}, minimum{0}, maximum{100}, step{1};
    bool dragging{false}, disabled{false};
    float track_height{4}, thumb_radius{9};
    float normalized() const noexcept {
        const float span = maximum - minimum;
        return span > 0.0001f ? clamp01_((value-minimum)/span) : 0;
    }
    static float clamp01_(float v) noexcept { return v<0?0:(v>1?1:v); }
};

// ---- style layer ----
class ISliderStyle {
public:
    virtual ~ISliderStyle() = default;
    virtual Vec2 measure(const SliderData&, const BoxConstraints&) const noexcept = 0;
    virtual void paint(PaintContext&, Vec2, const SliderData&, bool focused) noexcept = 0;
};
class FluentSliderStyle : public ISliderStyle {
public:
    Vec2 measure(const SliderData&, const BoxConstraints&) const noexcept override;
    void paint(PaintContext&, Vec2, const SliderData&, bool focused) noexcept override;
};

// ---- logic layer ----
class RenderSlider : public RenderBox {
public:
    SliderData data;
    ISliderStyle* style{nullptr};
    Fn<void(float)> on_changed;
    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override { if (style) style->paint(p,size(),data,is_focused()); }
    InputMessageResult handle_input_message(const InputMessage&) noexcept override;
    bool wants_pointer_capture() const noexcept override { return !data.disabled; }
    void cancel_pointer() noexcept override {
        if (data.dragging) { data.dragging = false; mark_needs_paint(); }
    }
};

class Slider : public FluentWidget<Slider, RenderSlider> {
public:
    SliderData data;
    Fn<void(float)> on_changed;
    KTUI_FLUENT(Slider, data.value, value, float)
    KTUI_FLUENT(Slider, data.minimum, minimum, float)
    KTUI_FLUENT(Slider, data.maximum, maximum, float)
    KTUI_FLUENT(Slider, data.disabled, disabled, bool)
    Slider& onChange(Fn<void(float)> f) noexcept { on_changed=f; mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r=static_cast<RenderSlider&>(n); r.data=data; r.on_changed=on_changed;
        if (!r.style) { static FluentSliderStyle s; r.style=&s; }
    }
};

Vec2 measure_slider(const SliderData&, const BoxConstraints&) noexcept;
void paint_slider(PaintContext&, Vec2, const SliderData&, bool focused) noexcept;

} // namespace ktui
