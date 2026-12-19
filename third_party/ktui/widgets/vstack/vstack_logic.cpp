#include <ktui/widgets/vstack/vstack_logic.hpp>

namespace ktui {

InputMessageResult RenderFlexBox::handle_input_message(const InputMessage& msg) {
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

void RenderFlexBox::perform_layout() {
    BoxConstraints outer_constraints = m_constraints;
    // 扣除 padding
    BoxConstraints inner_constraints = outer_constraints.deflate(m_padding);

    // 临时设置约束并排版
    m_constraints = inner_constraints;
    RenderFlex::perform_layout();

    // 恢复外部约束，尺寸累加 padding
    m_constraints = outer_constraints;
    Vec2 pad_sz{m_padding.horizontal(), m_padding.vertical()};
    m_size = m_constraints.constrain(m_size + pad_sz);

    // 为所有子节点叠加 padding 偏移
    if (m_padding.left != 0.0f || m_padding.top != 0.0f) {
        for (RenderNode* child = first_child(); child != nullptr; child = child->next_sibling()) {
            if (auto* box = (child ? (child)->as_render_box() : nullptr)) {
                box->set_offset(box->offset() + Vec2{m_padding.left, m_padding.top});
            }
        }
    }
}

void RenderFlexBox::set_child_boxes(std::vector<std::shared_ptr<RenderBox>> boxes) {
    // 解除旧子节点
    while (first_child()) {
        remove_child(first_child());
    }
    m_child_boxes = std::move(boxes);
    for (auto& child : m_child_boxes) {
        if (child) {
            append_child(child.get());
        }
    }
    mark_needs_layout();
}

} // namespace ktui
