#include <ktui/widgets/label/label_logic.hpp>

namespace ktui {

InputMessageResult RenderLabel::handle_input_message(const InputMessage& msg) {
    switch (msg.kind) {
        case InputMessageKind::Pointer:    return route_pointer_input(msg);
        case InputMessageKind::Keyboard:   return route_keyboard_input(msg);
        case InputMessageKind::TextInput:  return route_text_input(msg);
        case InputMessageKind::Focus:      return route_focus_input(msg);
        case InputMessageKind::Semantics:  return route_semantics_input(msg);
        case InputMessageKind::SystemBack: return route_system_back_input(msg);
        case InputMessageKind::DragDrop:   return route_drag_drop_input(msg);
    }
    return InputMessageResult::Ignored;
}

void RenderLabel::set_properties(const std::string& text,
                        LabelVariant variant,
                        bool pill,
                        bool required,
                        const std::string& svg_path,
                        float font_size_override,
                        bool disabled,
                        FontWeight font_weight,
                        bool bold,
                        bool italic,
                        bool underline,
                        bool strikethrough) {
    FontWeight eff_weight = bold ? FontWeight::Bold : font_weight;
    if (eff_weight == FontWeight::Regular &&
        (variant == LabelVariant::Title || variant == LabelVariant::Subtitle)) {
        eff_weight = FontWeight::SemiBold;
    }
    bool relayout = (m_data.text != text || m_data.variant != variant || m_data.pill != pill ||
                     m_data.required != required || m_data.svg_path != svg_path ||
                     m_data.font_weight != eff_weight || m_data.italic != italic ||
                     std::abs(m_data.font_size_override - font_size_override) > 0.001f);
    m_data.text = text;
    m_data.variant = variant;
    m_data.pill = pill;
    m_data.required = required;
    m_data.svg_path = svg_path;
    m_data.font_size_override = font_size_override;
    m_data.disabled = disabled;
    m_data.font_weight = eff_weight;
    m_data.italic = italic;
    m_data.underline = underline;
    m_data.strikethrough = strikethrough;
    if (relayout) mark_needs_layout();
    else mark_needs_paint();
}

void RenderLabel::perform_layout() {
    if (!m_style) {
        set_size(m_constraints.constrain(Vec2{0.0f, 0.0f}));
        return;
    }
    const Theme& theme = ThemeContext::current();
    set_size(m_style->measure(m_data, m_constraints, theme));
}

void RenderLabel::paint(PaintContext& ctx) {
    if (!m_style) {
        return;
    }
    const Theme& theme = ThemeContext::current();
    m_style->paint(ctx, size(), m_data, theme);
}

} // namespace ktui
