#pragma once

#include "render_node.hpp"
#include <ktui/a11y/semantics.hpp>
#include <ktui/layout/box_constraints.hpp>
#include <ktui/layout/flex_types.hpp>
#include <ktui/material/surface_material.hpp>
#include <ktui/event/event_types.hpp>
#include <ktui/event/hit_test_tree.hpp>
#include <ktui/event/gesture_recognizer.hpp>
#include <ktui/event/input_contract.hpp>
#include <ktui/event/pointer_signal_resolver.hpp>
#include <ktui/event/touch_metrics.hpp>
#include <algorithm>
#include <atomic>
#include <span>

namespace kernetile {
class KerneTileRenderer;
namespace core {
struct UiPrimitive;
}
} // namespace kernetile

namespace ktui {

class PaintContext;

// 2D 盒模型渲染对象 (RenderBox)
// 统一实现自顶向下传递 BoxConstraints，自底向上决定 Size，并推导 Relayout Boundary
class RenderBox : public RenderNode {
public:
    using DestroyHook = void(*)(RenderBox*) noexcept;
    inline static DestroyHook s_destroy_hook = nullptr;

    RenderBox() noexcept = default;
    ~RenderBox() override {
        invalidate_alive_token();
        if (s_destroy_hook) {
            s_destroy_hook(this);
        }
    }

    [[nodiscard]] RenderBox* as_render_box() noexcept override { return this; }
    [[nodiscard]] const RenderBox* as_render_box() const noexcept override { return this; }

    // 核心入口：执行排版布局
    // parent_uses_size 表示父节点是否依赖当前节点的最终计算尺寸
    void layout(const BoxConstraints& constraints, bool parent_uses_size = true) {
        // 自动判定重排边界：
        // 1. 显式指定了强行重排边界 (m_force_relayout_boundary)；
        // 2. 父级给入的是紧约束 (尺寸由父级硬性规定)；
        // 3. 父级排版并不依赖子级的计算尺寸 (!parent_uses_size)；
        // 4. 根节点 (无父级)。
        bool is_boundary = m_force_relayout_boundary || !parent_uses_size || constraints.is_tight() || (m_parent == nullptr);
        m_is_relayout_boundary = is_boundary;

        if (!m_needs_layout && constraints == m_constraints) {
            if (m_child_needs_layout) {
                for (RenderNode* child = first_child(); child != nullptr; child = child->next_sibling()) {
                    if (auto* child_box = (child ? (child)->as_render_box() : nullptr)) {
                        if (child_box->needs_layout() || child_box->child_needs_layout()) {
                            child_box->layout(child_box->constraints(), !child_box->is_relayout_boundary());
                        }
                    }
                }
                m_child_needs_layout = false;
            }
            return; // 约束未变且非脏状态，跳过重复布局
        }

        m_constraints = constraints;
        perform_layout();
        m_needs_layout = false;
        m_child_needs_layout = false;
        mark_needs_paint();
    }

    // 子类必须实现具体排版算法 (例如 Flex 求解或文本折行)
    virtual void perform_layout() = 0;

    // 测量固有内在尺寸 (Intrinsic Size)
    [[nodiscard]] virtual Vec2 compute_intrinsic_size(const BoxConstraints& constraints) const {
        return constraints.constrain(Vec2{0.0f, 0.0f});
    }

    // 返回当前装饰容器的物理圆角半径 (< 0 表示非装饰圆角表面，用于无 RTTI 的同心圆角推导)
    [[nodiscard]] virtual float surface_corner_radius() const noexcept {
        return -1.0f;
    }

    virtual void set_nested_in_expander(bool) noexcept {}

    // ==================== 命中测试 (Hit Testing, 对齐 Flutter HitTestBehavior) ====================
    [[nodiscard]] virtual HitTestBehavior get_hit_test_behavior() const noexcept {
        return hit_test_behavior;
    }

    virtual bool hit_test_children(HitTestResult& result, PointF position) {
        for (RenderNode* child = last_child(); child != nullptr; child = child->prev_sibling()) {
            if (auto* child_box = (child ? child->as_render_box() : nullptr)) {
                PointF child_pos = PointF{position.x - child_box->offset().x, position.y - child_box->offset().y};
                if (child_box->hit_test(result, child_pos)) {
                    return true;
                }
            }
        }
        return false;
    }

    [[nodiscard]] virtual bool hit_test_self(PointF position) const noexcept {
        (void)position;
        return true;
    }

    virtual bool hit_test(HitTestResult& result, PointF position) {
        if (!bounds().contains(position)) {
            return false;
        }
        if (hit_test_children(result, position)) {
            result.add(this, position);
            return true;
        }
        const HitTestBehavior beh = get_hit_test_behavior();
        if (beh == HitTestBehavior::Translucent) {
            result.add(this, position);
            return false; // 自身入栈接收事件，但不阻断底层同区域兄弟节点
        }
        if (beh == HitTestBehavior::Opaque || hit_test_self(position)) {
            result.add(this, position);
            return true;
        }
        return false;
    }

    // 触控命中测试：自动沿渲染树透传并允许小尺寸叶子控件覆写隐式扩张 44px 触控热区
    virtual bool hit_test_touch(HitTestResult& result, PointF position) {
        Rect expanded = touch::expand_hit_rect_for_touch(bounds(), touch::kMinTargetSize);
        if (!expanded.contains(position)) {
            return false;
        }
        for (RenderNode* child = last_child(); child != nullptr; child = child->prev_sibling()) {
            if (auto* child_box = (child ? child->as_render_box() : nullptr)) {
                PointF child_pos = PointF{position.x - child_box->offset().x, position.y - child_box->offset().y};
                if (child_box->hit_test_touch(result, child_pos)) {
                    result.add(this, position);
                    return true;
                }
            }
        }
        if (bounds().contains(position)) {
            if (get_hit_test_behavior() == HitTestBehavior::Translucent) {
                result.add(this, position);
                return false;
            }
            result.add(this, position);
            return true;
        }
        return false;
    }

    // ==================== 绘制管线 (Painting Pipeline) ====================
    virtual void paint(PaintContext& context);

    // 路线 1-A: 高频控件纯 CPU/GDI 直通局部刷新 (彻底绕过全树遍历、TileBinner 与 DirtyTracker)
    virtual bool try_direct_cpu_repaint(
        uint8_t* dst_bgra, uint32_t fb_w, uint32_t fb_h,
        float render_scale,
        const Rect& screen_plot_px,
        const Rect& clip_px,
        uint32_t& out_dirty_x, uint32_t& out_dirty_y,
        uint32_t& out_dirty_w, uint32_t& out_dirty_h) {
        (void)dst_bgra; (void)fb_w; (void)fb_h; (void)render_scale;
        (void)screen_plot_px; (void)clip_px;
        out_dirty_x = out_dirty_y = out_dirty_w = out_dirty_h = 0u;
        return false;
    }

    // 路线 1-B: 滚动容器纯 CPU/GDI 直通窄条滚动 (memcpy 搬移安全视口 + 仅录制/光栅新露出窄条与滚动条，绕过全树与全屏 4000 瓦片分箱)
    virtual bool try_direct_cpu_scroll_repaint(
        kernetile::KerneTileRenderer* renderer,
        uint8_t* dst_bgra, uint32_t fb_w, uint32_t fb_h,
        float render_scale, bool pixel_snapping,
        Vec2 world_origin_logical,
        const Rect& clip_px,
        std::span<const kernetile::core::UiPrimitive> backdrop_prims,
        uint32_t& out_dirty_x, uint32_t& out_dirty_y,
        uint32_t& out_dirty_w, uint32_t& out_dirty_h) {
        (void)renderer; (void)dst_bgra; (void)fb_w; (void)fb_h;
        (void)render_scale; (void)pixel_snapping; (void)world_origin_logical;
        (void)clip_px; (void)backdrop_prims;
        out_dirty_x = out_dirty_y = out_dirty_w = out_dirty_h = 0u;
        return false;
    }

    // 路线 1-C 可选钩子：返回控件内部的精准局部脏矩形（逻辑坐标），例如 DataGrid 仅返回旧/新悬停两行，进一步缩减光栅瓦片数
    virtual bool take_local_dirty_rect_logical(Rect& out_local_rect) noexcept {
        (void)out_local_rect;
        return false;
    }

    // ==================== 几何信息 ====================
    [[nodiscard]] const BoxConstraints& constraints() const noexcept { return m_constraints; }
    [[nodiscard]] Vec2 size() const noexcept { return m_size; }
    [[nodiscard]] Vec2 offset() const noexcept { return m_offset; }

    void set_size(Vec2 sz) noexcept { m_size = sz; }
    void set_offset(Vec2 off) noexcept { m_offset = off; }

    // 本地包围盒 (原点为 0,0)
    [[nodiscard]] Rect bounds() const noexcept {
        return Rect::from_xywh(0.0f, 0.0f, m_size.x, m_size.y);
    }

    // 相对于父节点的局部坐标包围盒
    [[nodiscard]] Rect frame() const noexcept {
        return Rect::from_xywh(m_offset.x, m_offset.y, m_size.x, m_size.y);
    }

    // 计算相对于根视口的全局绝对坐标
    [[nodiscard]] Vec2 global_offset() const noexcept {
        Vec2 pt = m_offset;
        RenderNode* p = m_parent;
        while (p) {
            if (auto* box = (p ? (p)->as_render_box() : nullptr)) {
                pt = pt + box->offset();
            }
            p = p->parent();
        }
        return pt;
    }

    // ==================== 交互与事件回调 (Flutter 对齐管线) ====================
    bool is_hovered{false};
    bool is_active{false};
    bool is_focusable{false};
    bool is_draggable{false};
    bool is_drop_target{false};
    int32_t tab_index{0}; // 0 表示按默认树序参与 Tab 遍历；<0 表示不参与 Tab 遍历；>0 按升序优先遍历
    CursorShape cursor_shape{CursorShape::Defer};
    HitTestBehavior hit_test_behavior{HitTestBehavior::DeferToChild};

    // 注册手势识别器（生命周期由具体控件自己持有，销毁时由自身析构安全注销）
    void add_recognizer(GestureRecognizer* recognizer) {
        if (!recognizer) return;
        if (std::find(m_recognizers.begin(), m_recognizers.end(), recognizer) == m_recognizers.end()) {
            m_recognizers.push_back(recognizer);
        }
    }

    void remove_recognizer(GestureRecognizer* recognizer) noexcept {
        if (!recognizer) return;
        m_recognizers.erase(std::remove(m_recognizers.begin(), m_recognizers.end(), recognizer), m_recognizers.end());
    }

    [[nodiscard]] const std::vector<GestureRecognizer*>& recognizers() const noexcept {
        return m_recognizers;
    }

    [[nodiscard]] bool has_pointer_handlers() const noexcept {
        return !m_recognizers.empty() ||
               on_pointer_down || on_pointer_move || on_pointer_up || on_pointer_cancel ||
               on_pointer_hover || on_pointer_enter || on_pointer_exit || on_pointer_scroll ||
               on_pointer_pan_zoom_start || on_pointer_pan_zoom_update || on_pointer_pan_zoom_end;
    }

    // 强制全通道输入消息契约：每个控件子类都必须显式实现并穷举处理全部 7 种输入消息
    virtual InputMessageResult handle_input_message(const InputMessage& msg) = 0;

    // 对齐 Flutter RenderObject::handleEvent(event, entry)
    virtual void handle_event(PointerEvent& event, const HitTestEntry& entry,
                              GestureBindingContext* binding_ctx = nullptr,
                              PointerSignalResolver* signal_resolver = nullptr) {
        event.local_position = entry.local_position;
        event.local_delta = event.delta;

        switch (event.kind_tag) {
            case PointerEventKind::Down: {
                auto recs = m_recognizers;
                auto self_alive = alive_token();
                for (GestureRecognizer* r : recs) {
                    if (r) {
                        if (binding_ctx) r->bind_context(binding_ctx);
                        r->add_pointer(event);
                        if (auto g = self_alive.lock(); !g || !*g) return;
                    }
                }
                if (on_pointer_down) on_pointer_down(event);
                break;
            }
            case PointerEventKind::Move:
                if (on_pointer_move) on_pointer_move(event);
                break;
            case PointerEventKind::Up:
                if (on_pointer_up) on_pointer_up(event);
                break;
            case PointerEventKind::Cancel:
                if (on_pointer_cancel) on_pointer_cancel(event);
                break;
            case PointerEventKind::Hover:
                if (on_pointer_hover) on_pointer_hover(event);
                break;
            case PointerEventKind::Enter:
                if (on_pointer_enter) on_pointer_enter(event);
                break;
            case PointerEventKind::Exit:
                if (on_pointer_exit) on_pointer_exit(event);
                break;
            case PointerEventKind::Scroll:
                if (on_pointer_scroll) {
                    if (signal_resolver) {
                        const auto cb = on_pointer_scroll;
                        const PointF lp = entry.local_position;
                        signal_resolver->register_signal(static_cast<const PointerSignalEvent&>(event),
                            [cb, lp](const PointerSignalEvent& sig) {
                                PointerEvent copy = sig;
                                copy.local_position = lp;
                                copy.local_delta = sig.delta;
                                cb(copy);
                            });
                    } else {
                        on_pointer_scroll(event);
                    }
                }
                break;
            case PointerEventKind::PanZoomStart: {
                const auto& pz = static_cast<const PointerPanZoomStartEvent&>(event);
                auto recs = m_recognizers;
                auto self_alive = alive_token();
                for (GestureRecognizer* r : recs) {
                    if (r) {
                        if (binding_ctx) r->bind_context(binding_ctx);
                        r->add_pointer_pan_zoom(pz);
                        if (auto g = self_alive.lock(); !g || !*g) return;
                    }
                }
                if (on_pointer_pan_zoom_start) on_pointer_pan_zoom_start(event);
                break;
            }
            case PointerEventKind::PanZoomUpdate:
                if (on_pointer_pan_zoom_update) on_pointer_pan_zoom_update(event);
                break;
            case PointerEventKind::PanZoomEnd:
                if (on_pointer_pan_zoom_end) on_pointer_pan_zoom_end(event);
                break;
            default:
                break;
        }
    }

    // ==================== 焦点与无障碍 (Accessibility) ====================
    [[nodiscard]] uint32_t a11y_id() const noexcept { return m_a11y_id; }

    // 控件处于禁用态时返回 true，Tab 遍历将自动跳过
    [[nodiscard]] virtual bool is_focus_disabled() const noexcept { return false; }

    // 滚动容器覆写此方法：当键盘 Tab 聚焦或软键盘遮挡到不可见后代节点时自动滚动使其进入视口
    virtual void scroll_child_into_view(RenderBox* descendant, float bottom_inset = 0.0f) {
        (void)descendant;
        (void)bottom_inset;
    }

    // 返回 true 表示控件自行绘制焦点视觉反馈（例如 TextBox/TextArea 底部高亮线），Window 不再叠加通用焦点环
    [[nodiscard]] virtual bool draws_own_focus_ring() const noexcept {
        return as_text_input_client() != nullptr;
    }

    // 虚拟自绘复合控件（如 NavigationView）可覆写此方法，返回当前聚焦子项的局部矩形，
    // 让 Window 集中绘制的 WinUI 3 双层焦点环精准套在内部子项上
    [[nodiscard]] virtual Rect focus_ring_local_rect() const noexcept {
        return bounds();
    }

    // 上报无障碍语义信息 (默认零开销空实现，交互控件按需覆写)
    virtual void describe_semantics(SemanticInfo& out) const { (void)out; }

    // 执行来自读屏器 / UIA / Web 语义 DOM 的远程操作
    virtual bool perform_a11y_action(const A11yAction& action) {
        (void)action;
        return false;
    }

    A11yOverrides& a11y_overrides() {
        if (!m_a11y_overrides) {
            m_a11y_overrides = std::make_unique<A11yOverrides>();
        }
        return *m_a11y_overrides;
    }

    [[nodiscard]] const A11yOverrides* a11y_overrides_if_any() const noexcept {
        return m_a11y_overrides.get();
    }

    Fn<void(PointerEvent&)> on_pointer_down;
    Fn<void(PointerEvent&)> on_pointer_up;
    Fn<void(PointerEvent&)> on_pointer_cancel;
    Fn<void(PointerEvent&)> on_pointer_move;
    Fn<void(PointerEvent&)> on_pointer_hover;
    Fn<void(PointerEvent&)> on_pointer_scroll;
    Fn<void(PointerEvent&)> on_pointer_enter;
    Fn<void(PointerEvent&)> on_pointer_exit;
    Fn<void(PointerEvent&)> on_pointer_pan_zoom_start;
    Fn<void(PointerEvent&)> on_pointer_pan_zoom_update;
    Fn<void(PointerEvent&)> on_pointer_pan_zoom_end;
    Fn<KeyEventResult(const KeyEvent&)> on_key_event;
    Fn<void(FocusEvent&)> on_focus;
    Fn<InputMessageResult(const InputMessage&)> on_system_back;
    Fn<InputMessageResult(DragEvent&)> on_drag_drop;

    // 拖拽与文件拖放回调 (按需惰性分配，避免非拖拽节点白占 240 字节)
    struct DragHandlers {
        Fn<void(DragEvent&)> on_drag_start;
        Fn<void(DragEvent&)> on_drag_enter;
        Fn<void(DragEvent&)> on_drag_over;
        Fn<void(DragEvent&)> on_drag_leave;
        Fn<void(DragEvent&)> on_drop;
        Fn<void(DragEvent&)> on_drag_end;
    };

    DragHandlers& drag_handlers() {
        if (!m_drag_handlers) {
            m_drag_handlers = std::make_unique<DragHandlers>();
        }
        return *m_drag_handlers;
    }

    [[nodiscard]] const DragHandlers* drag_handlers_if_any() const noexcept {
        return m_drag_handlers.get();
    }

    [[nodiscard]] DragHandlers* drag_handlers_if_any() noexcept {
        return m_drag_handlers.get();
    }

    // ==================== Flex Item 附加属性 ====================
    [[nodiscard]] const FlexItemData& flex_data() const noexcept { return m_flex_data; }
    FlexItemData& flex_data() noexcept { return m_flex_data; }
    void set_flex_data(const FlexItemData& data) noexcept { m_flex_data = data; }

    // ==================== 材质注入接口 (Material Injection) ====================
    void set_material(const SurfaceMaterial& mat) {
        if (!m_material_override) {
            m_material_override = std::make_unique<SurfaceMaterial>(mat);
        } else {
            *m_material_override = mat;
        }
        mark_needs_paint();
    }

    void clear_material() {
        if (m_material_override) {
            m_material_override.reset();
            mark_needs_paint();
        }
    }

    [[nodiscard]] const SurfaceMaterial* material_override() const noexcept {
        return m_material_override.get();
    }

    [[nodiscard]] SurfaceMaterial resolve_surface_material(const SurfaceMaterial& fallback) const noexcept {
        return m_material_override ? *m_material_override : fallback;
    }

protected:
    [[nodiscard]] InputMessageResult route_pointer_input(const InputMessage& msg) {
        if (!msg.pointer) return InputMessageResult::Ignored;
        HitTestEntry fallback_entry{this, msg.pointer->local_position};
        handle_event(*msg.pointer, msg.hit_entry ? *msg.hit_entry : fallback_entry,
                     msg.binding_ctx, msg.signal_resolver);
        if (msg.pointer->is_propagation_stopped()) return InputMessageResult::ConsumedAndStop;
        return has_pointer_handlers() ? InputMessageResult::Handled : InputMessageResult::Ignored;
    }

    [[nodiscard]] InputMessageResult route_keyboard_input(const InputMessage& msg) {
        if (!msg.key_event || !on_key_event) return InputMessageResult::Ignored;
        const KeyEventResult res = on_key_event(*msg.key_event);
        if (res == KeyEventResult::Handled) return InputMessageResult::Handled;
        if (res == KeyEventResult::SkipRemainingHandlers) return InputMessageResult::ConsumedAndStop;
        return InputMessageResult::Ignored;
    }

    [[nodiscard]] InputMessageResult route_text_input(const InputMessage& msg) {
        ITextInputClient* client = as_text_input_client();
        if (!client || !client->accepts_text_input()) return InputMessageResult::Ignored;
        switch (msg.text_input_kind) {
            case TextInputMessageKind::Composition:
                client->on_ime_preedit(std::string(msg.text), msg.ime_cursor_byte);
                return InputMessageResult::Handled;
            case TextInputMessageKind::Commit:
                client->on_ime_commit(std::string(msg.text));
                return InputMessageResult::Handled;
            case TextInputMessageKind::Action:
                client->on_text_input_action(msg.text_action);
                return InputMessageResult::Handled;
            case TextInputMessageKind::EditingValue:
                if (msg.editing_value) {
                    client->update_editing_value(*msg.editing_value);
                    return InputMessageResult::Handled;
                }
                return InputMessageResult::Ignored;
            case TextInputMessageKind::ViewInsetsChanged:
                return InputMessageResult::Ignored;
        }
        return InputMessageResult::Ignored;
    }

    [[nodiscard]] InputMessageResult route_focus_input(const InputMessage& msg) {
        if (!msg.focus_event || !on_focus) return InputMessageResult::Ignored;
        on_focus(*msg.focus_event);
        return InputMessageResult::Handled;
    }

    [[nodiscard]] InputMessageResult route_semantics_input(const InputMessage& msg) {
        if (!msg.a11y_action) return InputMessageResult::Ignored;
        return perform_a11y_action(*msg.a11y_action) ? InputMessageResult::Handled : InputMessageResult::Ignored;
    }

    [[nodiscard]] InputMessageResult route_system_back_input(const InputMessage& msg) {
        if (on_system_back) return on_system_back(msg);
        return InputMessageResult::Ignored;
    }

    [[nodiscard]] InputMessageResult route_drag_drop_input(const InputMessage& msg) {
        if (!msg.drag_event) return InputMessageResult::Ignored;
        if (on_drag_drop) {
            const InputMessageResult r = on_drag_drop(*msg.drag_event);
            if (r != InputMessageResult::Ignored) return r;
        }
        if (auto* dh = drag_handlers_if_any()) {
            switch (msg.drag_event->type) {
                case DragEventType::DragStart: if (dh->on_drag_start) dh->on_drag_start(*msg.drag_event); break;
                case DragEventType::DragEnter: if (dh->on_drag_enter) dh->on_drag_enter(*msg.drag_event); break;
                case DragEventType::DragOver:  if (dh->on_drag_over)  dh->on_drag_over(*msg.drag_event);  break;
                case DragEventType::DragLeave: if (dh->on_drag_leave) dh->on_drag_leave(*msg.drag_event); break;
                case DragEventType::Drop:      if (dh->on_drop)       dh->on_drop(*msg.drag_event);       break;
                case DragEventType::DragEnd:   if (dh->on_drag_end)   dh->on_drag_end(*msg.drag_event);   break;
            }
            if (msg.drag_event->accepted) return InputMessageResult::Handled;
        }
        return InputMessageResult::Ignored;
    }

    static uint32_t next_a11y_id() noexcept {
        static std::atomic<uint32_t> s_next_id{100u};
        return s_next_id.fetch_add(1u, std::memory_order_relaxed);
    }

    BoxConstraints m_constraints;
    Vec2 m_size{0.0f, 0.0f};
    Vec2 m_offset{0.0f, 0.0f};
    FlexItemData m_flex_data;
    uint32_t m_a11y_id{next_a11y_id()};
    std::unique_ptr<DragHandlers> m_drag_handlers;
    std::unique_ptr<A11yOverrides> m_a11y_overrides;
    std::unique_ptr<SurfaceMaterial> m_material_override;
    std::vector<GestureRecognizer*> m_recognizers;
};

} // namespace ktui

#include <ktui/presentation/paint_context.hpp>

namespace ktui {

inline void RenderBox::paint(PaintContext& context) {
    // 默认遍历所有子节点，平移到子节点的局部 offset 并递归绘制
    // 大页面滚动视口剔除：完全落在当前有效裁剪视口外（含 64px 阴影安全外扩）的子树直接跳过
    const bool clip_active = context.has_clip();
    for (RenderNode* child = first_child(); child != nullptr; child = child->next_sibling()) {
        if (auto* child_box = (child ? (child)->as_render_box() : nullptr)) {
            if (clip_active) {
                const Vec2 sz = child_box->size();
                if (sz.x > 0.0f && sz.y > 0.0f &&
                    !context.is_rect_visible(child_box->frame(), 64.0f)) {
                    continue;
                }
            }
            PaintContext::OffsetScope scope(context, child_box->offset());
            child_box->paint(context);
        }
    }
}

} // namespace ktui
