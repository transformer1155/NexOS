// =============================================================================
//  KTUI L1~L5 实现层（NexOS freestanding 原生实现）
//  架构与类名对齐上游 KerneTile/KTUI，但去掉 shared_ptr/unique_ptr/异常/RTTI/
//  动画/绑定/a11y/gesture，所有分配走 kt_alloc。
// =============================================================================
#include <ktui.h>
#include <algorithm>

namespace ktui {

// =========================== L2 字体引擎 =====================================
namespace {
IFontEngine* g_font = nullptr;
}

IFontEngine* font_engine() noexcept { return g_font; }
void set_font_engine(IFontEngine* e) noexcept { g_font = e; }

// =========================== L5 Label ========================================
Vec2 measure_label(const LabelData& d, const BoxConstraints& c) noexcept {
    const float fs = d.font_size > 0 ? d.font_size :
        (d.variant==LabelVariant::Caption ? 12.0f :
         d.variant==LabelVariant::Subtitle ? 16.0f :
         d.variant==LabelVariant::Title ? 20.0f : 13.5f);
    IFontEngine* fe = font_engine();
    float w = fs * 0.62f * static_cast<float>(d.text.size());
    float h = fs * 1.25f;
    if (fe && fe->ready()) {
        GlyphMetrics m = fe->measure_utf8(d.text.c_str(), fs, FontWeight::Regular);
        if (m.advance > 0) { w = m.advance; h = m.height > 0 ? m.height : h; }
    }
    if (d.pill) { w += 20; h = std::max(h, 24.0f); }
    if (d.required) w += 10;
    return c.constrain(Vec2{w, h});
}

void paint_label(PaintContext& p, Vec2 s, const LabelData& d, bool focused) noexcept {
    const Theme& t = Theme::current();
    Color fg = t.colors.text_primary, bg = Color::transparent(), bd = Color::transparent();
    switch (d.variant) {
        case LabelVariant::Caption:   fg = t.colors.text_secondary; break;
        case LabelVariant::Accent:    fg = t.colors.primary; break;
        case LabelVariant::Success:   fg = t.colors.success; break;
        case LabelVariant::Warning:   fg = t.colors.warning; break;
        case LabelVariant::Error:     fg = t.colors.error; break;
        default: break;
    }
    if (d.disabled) fg = t.colors.disabled;
    if (d.pill) {
        bg = t.colors.surface; bd = t.colors.border;
        p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), bg, s.y*0.5f);
        p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), bd, s.y*0.5f, 1.0f);
    }
    if (focused) p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), t.colors.focus_ring, 4, 1);
    const float fs = d.font_size > 0 ? d.font_size : 13.5f;
    p.draw_text(d.text.c_str(), {d.pill?10.0f:0.0f, (s.y-fs*1.25f)*0.5f}, fs, fg,
                d.bold ? FontWeight::Bold : FontWeight::Regular);
    if (d.required) p.draw_text("*", {s.x-10, (s.y-fs*1.25f)*0.5f}, fs, t.colors.error);
}

Vec2 FluentLabelStyle::measure(const LabelData& d, const BoxConstraints& c) const noexcept { return measure_label(d,c); }
void FluentLabelStyle::paint(PaintContext& p, Vec2 s, const LabelData& d, bool f) noexcept { paint_label(p,s,d,f); }
void RenderLabel::perform_layout() noexcept {
    const Vec2 s = measure_label(data, BoxConstraints::loose({8192,8192}));
    set_bounds(Rect::from_xywh(bounds().min_x, bounds().min_y, s.x, s.y));
}

// =========================== L5 Button =======================================
Vec2 measure_button(const ButtonData& d, const BoxConstraints& c) noexcept {
    IFontEngine* fe = font_engine();
    float w = 13.5f*0.62f*static_cast<float>(d.text.size()) + 24;
    if (fe && fe->ready()) {
        GlyphMetrics m = fe->measure_utf8(d.text.c_str(), 13.5f, FontWeight::Regular);
        if (m.advance > 0) w = m.advance + 24;
    }
    return c.constrain(Vec2{w, 32});
}

void paint_button(PaintContext& p, Vec2 s, const ButtonData& d, bool focused) noexcept {
    const Theme& t = Theme::current();
    Color bg = t.colors.surface, fg = t.colors.text_primary, bd = t.colors.border;
    switch (d.appearance) {
        case ButtonAppearance::Primary: bg = t.colors.primary; fg = Color{0.05f,0.05f,0.08f,1}; break;
        case ButtonAppearance::Accent:  bg = t.colors.primary; break;
        case ButtonAppearance::Danger:  bg = t.colors.error; fg = Color::white(); break;
        default: break;
    }
    if (d.hovered) bg = t.mix(bg, Color::white(), 0.08f);
    if (d.pressed) bg = t.mix(bg, Color::black(), 0.12f);
    if (d.disabled) { bg = t.colors.surface; fg = t.colors.disabled; }
    p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), bg, d.radius);
    p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), bd, d.radius, 1.0f);
    if (focused) p.draw_rect(Rect::from_xywh(1,1,s.x-2,s.y-2), t.colors.focus_ring, d.radius, 2.0f);
    p.draw_text(d.text.c_str(), {(s.x-13.5f*0.62f*static_cast<float>(d.text.size()))*0.5f, (s.y-17)*0.5f}, 13.5f, fg);
}

Vec2 FluentButtonStyle::measure(const ButtonData& d, const BoxConstraints& c) const noexcept { return measure_button(d,c); }
void FluentButtonStyle::paint(PaintContext& p, Vec2 s, const ButtonData& d, bool f) noexcept { paint_button(p,s,d,f); }
void RenderButton::perform_layout() noexcept {
    const Vec2 s = measure_button(data, BoxConstraints::loose({8192,8192}));
    set_bounds(Rect::from_xywh(bounds().min_x,bounds().min_y,s.x,s.y));
}
InputMessageResult RenderButton::handle_input_message(const InputMessage& m) noexcept {
    if (!is_enabled()) return InputMessageResult::Ignored;
    if (m.kind == InputKind::PointerDown) { data.pressed=true; mark_needs_paint(); return InputMessageResult::Handled; }
    if (m.kind == InputKind::PointerUp) {
        const bool was = data.pressed; data.pressed=false; mark_needs_paint();
        if (was && on_click) on_click();
        return InputMessageResult::Handled;
    }
    if (m.kind == InputKind::KeyDown && (m.key==' ' || m.key=='\r')) {
        if (on_click) on_click();
        return InputMessageResult::Handled;
    }
    return InputMessageResult::Ignored;
}

// =========================== L5 Stack ========================================
void FluentStackStyle::paint(PaintContext&, Vec2, const StackData&) noexcept { /* 容器透明 */ }

void layout_stack(RenderStack& r, const BoxConstraints& c) noexcept {
    const bool vert = r.orientation == Orientation::Vertical;
    float cur = (vert ? r.data.padding.top : r.data.padding.left);
    float cross = 0;
    for (RenderNode* n=r.first_child(); n; n=n->next_sibling()) {
        auto* b=n->as_render_box(); if (!b) continue;
        const Vec2 s = vert ? c.constrain(Vec2{c.max_width-r.data.padding.horizontal(), c.max_height})
                            : c.constrain(Vec2{c.max_width, c.max_height-r.data.padding.vertical()});
        if (b->needs_layout()) b->layout_tree(BoxConstraints::loose(s));
        if (vert) { b->set_position({r.data.padding.left, cur}); cur += b->size().y + r.data.spacing; cross=std::max(cross,b->size().x); }
        else     { b->set_position({cur, r.data.padding.top}); cur += b->size().x + r.data.spacing; cross=std::max(cross,b->size().y); }
    }
    const Vec2 mine = vert ? Vec2{cross+r.data.padding.horizontal(), cur-r.data.spacing+r.data.padding.bottom}
                           : Vec2{cur-r.data.spacing+r.data.padding.right, cross+r.data.padding.vertical()};
    r.set_bounds(Rect::from_xywh(r.bounds().min_x, r.bounds().min_y,
                                 c.constrain(mine).x, c.constrain(mine).y));
}
void RenderStack::perform_layout() noexcept { layout_stack(*this, BoxConstraints::loose({4096,4096})); }
bool hit_test_stack(RenderStack& r, HitTestResult& out, Vec2 pos) noexcept {
    for (RenderNode* n=r.last_child(); n; n=n->prev_sibling()) {
        auto* b=n->as_render_box();
        if (b && b->bounds().contains(pos)) return b->hit_test(out,pos);
    }
    return r.RenderBox::hit_test(out,pos);
}
bool RenderStack::hit_test(HitTestResult& out, Vec2 pos) noexcept { return hit_test_stack(*this,out,pos); }

// =========================== L5 Checkbox =====================================
Vec2 measure_checkbox(const CheckboxData& d, const BoxConstraints& c) noexcept {
    const float tw = 13.5f*0.62f*static_cast<float>(d.text.size());
    return c.constrain(Vec2{d.box+6+tw+16, d.box+8});
}
void paint_checkbox(PaintContext& p, Vec2 s, const CheckboxData& d, bool focused) noexcept {
    const Theme& t=Theme::current();
    const Rect box=Rect::from_xywh(0,(s.y-d.box)*0.5f,d.box,d.box);
    p.draw_rect(box, t.colors.surface, 4, 1);
    if (d.checked) {
        p.draw_rect(Rect::from_xywh(4,(s.y-d.box)*0.5f+4,d.box-8,d.box-8), t.colors.primary, 3);
    }
    p.draw_text(d.text.c_str(), {d.box+6,(s.y-17)*0.5f}, 13.5f, d.disabled?t.colors.disabled:t.colors.text_primary);
    if (focused) p.draw_rect(Rect::from_xywh(-2,(s.y-d.box)*0.5f-2,d.box+4,d.box+4), t.colors.focus_ring, 5, 1);
}
Vec2 FluentCheckboxStyle::measure(const CheckboxData& d,const BoxConstraints& c) const noexcept { return measure_checkbox(d,c); }
void FluentCheckboxStyle::paint(PaintContext& p,Vec2 s,const CheckboxData& d,bool f) noexcept { paint_checkbox(p,s,d,f); }
void RenderCheckbox::perform_layout() noexcept {
    const Vec2 s=measure_checkbox(data,BoxConstraints::loose({8192,8192}));
    set_bounds(Rect::from_xywh(bounds().min_x,bounds().min_y,s.x,s.y));
}
InputMessageResult RenderCheckbox::handle_input_message(const InputMessage& m) noexcept {
    if (!is_enabled()) return InputMessageResult::Ignored;
    if (m.kind==InputKind::PointerUp) {
        data.checked=!data.checked; mark_needs_paint();
        if (on_changed) on_changed(data.checked);
        return InputMessageResult::Handled;
    }
    return InputMessageResult::Ignored;
}

// =========================== L5 Toggle =======================================
Vec2 measure_toggle(const ToggleData& d, const BoxConstraints& c) noexcept {
    return c.constrain(Vec2{d.width,d.height});
}
void paint_toggle(PaintContext& p, Vec2 s, const ToggleData& d, bool focused) noexcept {
    const Theme& t=Theme::current();
    p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), d.on?t.colors.primary:t.colors.surface_alt, s.y*0.5f);
    const float r=s.y*0.5f-3;
    const float cx=d.on ? s.x-r-3 : r+3;
    p.draw_rect(Rect::from_xywh(cx-r,3,r*2,r*2), Color::white(), r);
    if (focused) p.draw_rect(Rect::from_xywh(-1,-1,s.x+2,s.y+2), t.colors.focus_ring, s.y*0.5f+1, 1);
}
Vec2 FluentToggleStyle::measure(const ToggleData& d,const BoxConstraints& c) const noexcept { return measure_toggle(d,c); }
void FluentToggleStyle::paint(PaintContext& p,Vec2 s,const ToggleData& d,bool f) noexcept { paint_toggle(p,s,d,f); }
void RenderToggle::perform_layout() noexcept {
    const Vec2 s=measure_toggle(data,BoxConstraints::loose({8192,8192}));
    set_bounds(Rect::from_xywh(bounds().min_x,bounds().min_y,s.x,s.y));
}
InputMessageResult RenderToggle::handle_input_message(const InputMessage& m) noexcept {
    if (!is_enabled()) return InputMessageResult::Ignored;
    if (m.kind==InputKind::PointerUp) {
        data.on=!data.on; mark_needs_paint();
        if (on_changed) on_changed(data.on);
        return InputMessageResult::Handled;
    }
    return InputMessageResult::Ignored;
}

// =========================== L5 Slider =======================================
Vec2 measure_slider(const SliderData& d, const BoxConstraints& c) noexcept {
    return c.constrain(Vec2{200, d.thumb_radius*2+8});
}
void paint_slider(PaintContext& p, Vec2 s, const SliderData& d, bool focused) noexcept {
    const Theme& t=Theme::current();
    const float cy=s.y*0.5f, r=d.thumb_radius;
    p.draw_rect(Rect::from_xywh(r,cy-d.track_height*0.5f,s.x-r*2,d.track_height), t.colors.surface_alt, d.track_height*0.5f);
    const float x=r+(s.x-r*2)*d.normalized();
    p.draw_rect(Rect::from_xywh(r,cy-d.track_height*0.5f,x-r,d.track_height), t.colors.primary, d.track_height*0.5f);
    p.draw_rect(Rect::from_xywh(x-r,cy-r,r*2,r*2), Color::white(), r, 1);
    if (focused) p.draw_rect(Rect::from_xywh(x-r-2,cy-r-2,r*2+4,r*2+4), t.colors.focus_ring, r+2, 1);
}
Vec2 FluentSliderStyle::measure(const SliderData& d,const BoxConstraints& c) const noexcept { return measure_slider(d,c); }
void FluentSliderStyle::paint(PaintContext& p,Vec2 s,const SliderData& d,bool f) noexcept { paint_slider(p,s,d,f); }
void RenderSlider::perform_layout() noexcept {
    const Vec2 s=measure_slider(data,BoxConstraints::loose({8192,8192}));
    set_bounds(Rect::from_xywh(bounds().min_x,bounds().min_y,s.x,s.y));
}
InputMessageResult RenderSlider::handle_input_message(const InputMessage& m) noexcept {
    if (!is_enabled()) return InputMessageResult::Ignored;
    if (m.kind==InputKind::PointerDown || (m.kind==InputKind::PointerMove && data.dragging)) {
        if (m.kind==InputKind::PointerDown) data.dragging=true;
        const float usable=size().x-data.thumb_radius*2;
        if (usable>0) {
            float t=(m.pos.x-data.thumb_radius)/usable;
            if (t<0) t=0;
            if (t>1) t=1;
            float v=data.minimum+t*(data.maximum-data.minimum);
            if (data.step>0) v=data.minimum+((v-data.minimum)/data.step+0.5f)*data.step;
            if (v!=data.value) { data.value=v; mark_needs_paint(); if (on_changed) on_changed(v); }
        }
        return InputMessageResult::Handled;
    }
    if (m.kind==InputKind::PointerUp && data.dragging) { data.dragging=false; return InputMessageResult::Handled; }
    return InputMessageResult::Ignored;
}

// =========================== L5 TextBox ======================================
Vec2 measure_textbox(const TextBoxData& d, const BoxConstraints& c) noexcept {
    IFontEngine* fe=font_engine();
    const char* s=d.text.empty()?" ":d.text.c_str();
    float w=13.5f*0.62f*static_cast<float>(d.text.size())+16;
    if (fe && fe->ready()) { GlyphMetrics m=fe->measure_utf8(s,13.5f,FontWeight::Regular); if(m.advance>0) w=m.advance+16; }
    return c.constrain(Vec2{std::max(w,120.0f),32});
}
void paint_textbox(PaintContext& p, Vec2 s, const TextBoxData& d, bool focused) noexcept {
    const Theme& t=Theme::current();
    p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), t.colors.background, 4, 1);
    p.draw_rect(Rect::from_xywh(0,0,s.x,s.y), focused?t.colors.focus_ring:t.colors.border, 4, focused?2:1);
    String shown;
    if (d.password) { for (size_t i=0;i<d.text.size();++i) shown.push_back('*'); }
    else shown=d.text;
    p.draw_text(shown.c_str(), {8,(s.y-17)*0.5f}, 13.5f, t.colors.text_primary);
    if (focused && (d.caret_blink & 1)) p.draw_rect(Rect::from_xywh(8+13.5f*0.62f*d.text.size(),6,1,20), t.colors.text_primary);
}
Vec2 FluentTextStyle::measure(const TextBoxData& d,const BoxConstraints& c) const noexcept { return measure_textbox(d,c); }
void FluentTextStyle::paint(PaintContext& p,Vec2 s,const TextBoxData& d,bool f) noexcept { paint_textbox(p,s,d,f); }
void RenderTextBox::perform_layout() noexcept {
    const Vec2 s=measure_textbox(data,BoxConstraints::loose({8192,8192}));
    set_bounds(Rect::from_xywh(bounds().min_x,bounds().min_y,s.x,s.y));
}
InputMessageResult RenderTextBox::handle_input_message(const InputMessage& m) noexcept {
    if (!is_enabled()) return InputMessageResult::Ignored;
    if (m.kind==InputKind::KeyDown) {
        if (m.key=='\b') { data.text.pop_back(); mark_needs_paint(); return InputMessageResult::Handled; }
        if (m.key=='\r' || m.key=='\n') { if (on_commit) on_commit(data.text.c_str()); return InputMessageResult::Handled; }
        if (m.key>=32 && m.key<127) { data.text.push_back(static_cast<char>(m.key)); mark_needs_paint(); return InputMessageResult::Handled; }
    }
    return InputMessageResult::Ignored;
}

} // namespace ktui
