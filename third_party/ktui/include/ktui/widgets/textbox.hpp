#pragma once
// L5 TextBox —— data / style / logic 三件套（焦点 + 键盘输入）
#include <ktui/widgets/widget.hpp>
#include <ktui/core/fn.hpp>

namespace ktui {

// ---- data layer ----
struct TextBoxData {
    String text, placeholder;
    size_t cursor{0};          // UTF-8 字节游标
    bool focused{false}, password{false}, disabled{false};
    bool caret_visible{true};
    uint32_t caret_blink{0};   // 由宿主每帧递增
    float font_size{13.5f};
};

// ---- style layer ----
class ITextStyle {
public:
    virtual ~ITextStyle() = default;
    virtual Vec2 measure(const TextBoxData&, const BoxConstraints&) const noexcept = 0;
    virtual void paint(PaintContext&, Vec2, const TextBoxData&, bool focused) noexcept = 0;
};
class FluentTextStyle : public ITextStyle {
public:
    Vec2 measure(const TextBoxData&, const BoxConstraints&) const noexcept override;
    void paint(PaintContext&, Vec2, const TextBoxData&, bool focused) noexcept override;
};

// ---- logic layer ----
class RenderTextBox : public RenderBox {
public:
    TextBoxData data;
    ITextStyle* style{nullptr};
    Fn<void(const char*)> on_commit;
    void perform_layout() noexcept override;
    void paint(PaintContext& p) noexcept override { if (style) style->paint(p,size(),data,is_focused()); }
    InputMessageResult handle_input_message(const InputMessage&) noexcept override;
    void insert_text(const char* s) noexcept;
    void backspace() noexcept;
    void move_cursor(int delta) noexcept;
};

class TextBox : public FluentWidget<TextBox, RenderTextBox> {
public:
    TextBoxData data;
    Fn<void(const char*)> on_commit;
    explicit TextBox(const char* ph) { data.placeholder.assign(ph); }
    KTUI_FLUENT(TextBox, data.text, text, const char*)
    KTUI_FLUENT(TextBox, data.disabled, disabled, bool)
    KTUI_FLUENT(TextBox, data.password, password, bool)
    TextBox& onCommit(Fn<void(const char*)> f) noexcept { on_commit=f; mark_dirty(); return *this; }
    void sync(RenderBox& n) noexcept override {
        auto& r=static_cast<RenderTextBox&>(n); r.data=data; r.on_commit=on_commit;
        if (!r.style) { static FluentTextStyle s; r.style=&s; }
    }
};

Vec2 measure_textbox(const TextBoxData&, const BoxConstraints&) noexcept;
void paint_textbox(PaintContext&, Vec2, const TextBoxData&, bool focused) noexcept;

} // namespace ktui
