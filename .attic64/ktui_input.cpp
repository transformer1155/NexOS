// =============================================================================
//  KTUI L8 —— winsrv input routing (screen point -> widget tree)
//
//  上游：gui_legacy / pkgs -> winsrv_motion|mouse_button|key
//  本层：把屏幕坐标减去 L7 overlay 矩形，做 RenderBox::hit_test 下沉，
//        维护焦点与指针捕获，再把 NEX_EV_* 语义翻译成 ktui::InputMessage。
//
//  刻意的设计：
//   1. 只有 wants_pointer_capture() 的控件（Slider）拿捕获；松手在 overlay
//      之外也一定送达，否则 dragging 会粘住。Button 用 cancel_pointer()
//      清按下态，不会在树外松手时误触发点击。
//   2. 按键只在焦点控件 Handled 时才吞掉；否则退回 shell 热键。
//   3. 提供 input-bind / input-demo 测试门：headless 没有 PS/2 鼠标，
//      `pkgs click` 走真实 winsrv 入口，但必须显式给一个 view 矩形。
// =============================================================================
#include <ktui.h>
#include <cstdint>
#include <cstddef>

extern "C" int  ktui_comp_overlay_rect(int* out);
extern "C" void* ktui_comp_overlay_root(void);

namespace {

// ---- COM1 轮询输出（与 L6/L7 同风格，避免依赖 serial 锁）---------------------
constexpr uint16_t kCom1 = 0x3F8;
inline void out8(uint16_t p, uint8_t v) noexcept {
    __asm__ __volatile__("outb %0,%1" :: "a"(v), "Nd"(p) : "memory");
}
inline uint8_t in8(uint16_t p) noexcept {
    uint8_t v = 0;
    __asm__ __volatile__("inb %1,%0" : "=a"(v) : "Nd"(p) : "memory");
    return v;
}
void s_init() noexcept {
    out8(kCom1 + 1, 0); out8(kCom1 + 3, 0x80); out8(kCom1, 3);
    out8(kCom1 + 1, 0); out8(kCom1 + 3, 3); out8(kCom1 + 2, 0xC7);
    out8(kCom1 + 4, 0x0B);
}
void s_putc(char c) noexcept {
    for (uint32_t i = 0; i < 100000u; ++i)
        if ((in8(kCom1 + 5) & 0x20u) != 0) break;
    out8(kCom1, static_cast<uint8_t>(c));
}
void s_puts(const char* s) noexcept {
    if (!s) return;
    while (*s) { if (*s == '\n') s_putc('\r'); s_putc(*s++); }
}
void s_dec(uint64_t v) noexcept {
    char b[24]; int n = 0;
    if (!v) { s_putc('0'); return; }
    while (v && n < 23) { b[n++] = char('0' + v % 10u); v /= 10u; }
    while (n) s_putc(b[--n]);
}
int g_ser = 0, g_pass = 0, g_fail = 0;
void ensure_ser() noexcept { if (!g_ser) { s_init(); g_ser = 1; } }
void check(bool ok, const char* what) noexcept {
    if (ok) { ++g_pass; s_puts("  [ok]   "); }
    else    { ++g_fail; s_puts("  [FAIL] "); }
    s_puts(what); s_puts("\n");
}

// ---- Router state -----------------------------------------------------------
struct Router {
    ktui::RenderBox* root{nullptr};
    ktui::RenderBox* focus{nullptr};
    ktui::RenderBox* pressed{nullptr};
    ktui::RenderBox* capture{nullptr};
    int  manual{0};
    int  x{0}, y{0}, w{0}, h{0};
    uint32_t routes{0}, moves{0}, keys{0};
} g_rt;

bool get_rect(int* r) noexcept {
    if (!r) return false;
    if (g_rt.manual) {
        r[0] = g_rt.x; r[1] = g_rt.y; r[2] = g_rt.w; r[3] = g_rt.h;
        return r[2] > 0 && r[3] > 0;
    }
    return ktui_comp_overlay_rect(r) != 0;
}

ktui::RenderBox* get_root() noexcept {
    return g_rt.manual ? g_rt.root
                       : static_cast<ktui::RenderBox*>(ktui_comp_overlay_root());
}

bool inside(int x, int y, const int* r) noexcept {
    return x >= r[0] && y >= r[1] && x < r[0] + r[2] && y < r[1] + r[3];
}

bool send(ktui::RenderBox* t, ktui::InputKind kind,
          float x, float y, uint32_t key = 0,
          ktui::PointerButton btn = ktui::PointerButton::Primary) noexcept {
    if (!t) return false;
    ktui::InputMessage m;
    m.kind = kind; m.button = btn; m.pos = {x, y}; m.key = key;
    return t->handle_input_message(m) == ktui::InputMessageResult::Handled;
}

// 控件局部坐标：view 局部 = 屏幕 - overlay 原点；再减控件 bounds 原点。
bool widget_local(ktui::RenderBox* t, int sx, int sy, ktui::Vec2& out) noexcept {
    int r[4];
    if (!get_rect(r)) return false;
    const ktui::Rect b = t->bounds();
    out = {static_cast<float>(sx - r[0]) - b.min_x,
           static_cast<float>(sy - r[1]) - b.min_y};
    return true;
}

void set_focus(ktui::RenderBox* t) noexcept {
    if (g_rt.focus == t) return;
    if (g_rt.focus) {
        send(g_rt.focus, ktui::InputKind::FocusLost, 0, 0);
        g_rt.focus->set_focused(false);
    }
    g_rt.focus = t;
    if (g_rt.focus) {
        g_rt.focus->set_focused(true);
        send(g_rt.focus, ktui::InputKind::FocusGained, 0, 0);
    }
}

void clear_pointer() noexcept {
    if (g_rt.pressed) g_rt.pressed->cancel_pointer();
    g_rt.pressed = nullptr;
    g_rt.capture = nullptr;
}

void reset() noexcept {
    set_focus(nullptr);
    clear_pointer();
    g_rt.routes = 0; g_rt.moves = 0; g_rt.keys = 0;
}

// ---- Headless demo tree（供 pkgs click / pkgs key 打真实 winsrv 路径）--------
struct DemoState {
    ktui::VStack stack;
    ktui::Button button{"OK"};
    ktui::Checkbox checkbox{"Enabled"};
    ktui::ToggleSwitch toggle;
    ktui::Slider slider;
    ktui::TextBox textbox{"hint"};
    int clicks{0};
};
// 内核不跑 C++ 全局构造函数：demo 控件必须是函数内 static，首次调用时
// 才完成构造。全局对象只会被零初始化，String/vector 的 SBO 状态虽侥幸能
// 用，Fn/Style 成员却会在后续 create_render_node() 里踩到坏 vptr。
static DemoState* g_demo = nullptr;

void build_demo() noexcept {
    static DemoState demo;
    g_demo = &demo;
    static bool built = false;
    if (!built) {
        demo.stack.data.spacing = 6;
        demo.stack.add(&demo.button);
        demo.stack.add(&demo.checkbox);
        demo.stack.add(&demo.toggle);
        demo.stack.add(&demo.slider);
        demo.stack.add(&demo.textbox);
        demo.button.onClick([](){ ++g_demo->clicks; });
        built = true;
    }
    ktui::RenderBox* root = demo.stack.create_render_node();
    if (!root) { s_puts("[KTUI-INPUT] demo root OOM\n"); return; }
    root->set_bounds(kernetile::math::Rect{0, 0, 0, 0});
    demo.stack.sync(*root);
    root->layout_tree(ktui::BoxConstraints::loose({240, 260}));
}

ktui::RenderBox* child_at(int i) noexcept {
    if (!g_demo || !g_demo->stack.render_node()) return nullptr;
    ktui::RenderNode* n = g_demo->stack.render_node()->first_child();
    for (int k = 0; k < i && n; ++k) n = n->next_sibling();
    return n ? n->as_render_box() : nullptr;
}

} // namespace

// ---- Public C API -----------------------------------------------------------

extern "C" int ktui_input_motion(int x, int y, int left) {
    if (!get_root() || (!g_rt.manual && ktui_comp_overlay_rect(nullptr) == 0))
        return 0;
    (void)left;   // 手势级的拖拽仍归 winsrv/L3，这里只路由 hover 与捕获移动
    if (g_rt.capture) {
        ktui::Vec2 p{0, 0};
        if (widget_local(g_rt.capture, x, y, p))
            send(g_rt.capture, ktui::InputKind::PointerMove, p.x, p.y);
        ++g_rt.moves;
        return 1;
    }
    int r[4] = {0, 0, 0, 0};
    if (!get_rect(r) || !inside(x, y, r)) return 0;
    ktui::HitTestResult hit;
    if (!get_root()->hit_test(hit, {static_cast<float>(x - r[0]),
                                    static_cast<float>(y - r[1])})) return 0;
    send(hit.target, ktui::InputKind::PointerMove, hit.local.x, hit.local.y);
    ++g_rt.moves;
    return 1;
}

extern "C" int ktui_input_button(int x, int y, int down, int right) {
    if (right) return 0;   // 右键菜单继续由 winsrv / shell 处理
    if (!down) {
        if (g_rt.capture) {
            ktui::Vec2 p{0, 0};
            widget_local(g_rt.capture, x, y, p);
            send(g_rt.capture, ktui::InputKind::PointerUp, p.x, p.y);
            g_rt.capture = nullptr;
            g_rt.pressed = nullptr;
            ++g_rt.routes;
            return 1;
        }
        if (!get_root()) return 0;
        int r[4] = {0, 0, 0, 0};
        if (!get_rect(r)) return 0;
        ktui::RenderBox* prev = g_rt.pressed;
        g_rt.pressed = nullptr;
        if (!inside(x, y, r)) { if (prev) prev->cancel_pointer(); return 0; }
        ktui::HitTestResult hit;
        if (!get_root()->hit_test(hit, {static_cast<float>(x - r[0]),
                                        static_cast<float>(y - r[1])})) {
            if (prev) prev->cancel_pointer();
            return 0;
        }
        // 同一个控件按下/抬起必须保留 pressed 标志，否则 Button 的 click
        // 在 PointerUp 里永远看不到按下态；换目标时才取消前一个控件。
        if (prev && prev != hit.target) prev->cancel_pointer();
        send(hit.target, ktui::InputKind::PointerUp, hit.local.x, hit.local.y);
        ++g_rt.routes;
        return 1;
    }
    if (!get_root()) return 0;
    int r[4] = {0, 0, 0, 0};
    if (!get_rect(r) || !inside(x, y, r)) return 0;
    ktui::HitTestResult hit;
    if (!get_root()->hit_test(hit, {static_cast<float>(x - r[0]),
                                    static_cast<float>(y - r[1])})) return 0;
    set_focus(hit.target);
    send(hit.target, ktui::InputKind::PointerDown, hit.local.x, hit.local.y);
    g_rt.pressed = hit.target;
    if (hit.target->wants_pointer_capture()) g_rt.capture = hit.target;
    ++g_rt.routes;
    return 1;
}

extern "C" int ktui_input_key(unsigned int key, int flags) {
    if (!g_rt.focus) return 0;
    ktui::InputMessage m;
    m.kind = ktui::InputKind::KeyDown;
    m.key = key;
    m.flags = static_cast<uint32_t>(flags);
    if (g_rt.focus->handle_input_message(m) != ktui::InputMessageResult::Handled)
        return 0;
    ++g_rt.keys;
    return 1;
}

extern "C" void ktui_input_bind(int x, int y, int w, int h, void* root) {
    reset();
    g_rt.manual = 1;
    g_rt.x = x; g_rt.y = y; g_rt.w = w; g_rt.h = h;
    g_rt.root = static_cast<ktui::RenderBox*>(root);
}

extern "C" void ktui_input_unbind(void) {
    reset();
    g_rt.manual = 0;
    g_rt.root = nullptr;
}

extern "C" void ktui_input_stats(int* out) {
    if (!out) return;
    for (int i = 0; i < 8; ++i) out[i] = 0;
    out[0] = g_rt.manual || ktui_comp_overlay_rect(nullptr) ? 1 : 0;
    out[1] = static_cast<int>(g_rt.routes);
    out[2] = static_cast<int>(g_rt.moves);
    out[3] = static_cast<int>(g_rt.keys);
    out[4] = g_rt.capture ? 1 : 0;
    out[5] = g_rt.focus ? 1 : 0;
}

extern "C" int ktui_input_demo(void) {
    ensure_ser();
    build_demo();
    if (!g_demo || !g_demo->stack.render_node()) {
        s_puts("[KTUI-INPUT] demo build failed\n");
        return 0;
    }
    ktui_input_bind(100, 100, 240, 260, g_demo->stack.render_node());
    s_puts("[KTUI-INPUT] demo bound at 100,100 240x260\n");
    return 1;
}

extern "C" void ktui_input_status(void) {
    ensure_ser();
    int s[8] = {0};
    ktui_input_stats(s);
    s_puts("[KTUI-INPUT] attached="); s_dec(static_cast<uint64_t>(s[0]));
    s_puts(" routes="); s_dec(static_cast<uint64_t>(s[1]));
    s_puts(" moves="); s_dec(static_cast<uint64_t>(s[2]));
    s_puts(" keys="); s_dec(static_cast<uint64_t>(s[3]));
    s_puts(" capture="); s_dec(static_cast<uint64_t>(s[4]));
    s_puts(" focus="); s_dec(static_cast<uint64_t>(s[5]));
    s_puts("\n");
    s_puts("[KTUI-INPUT] demo: clicks=");
    s_dec(static_cast<uint64_t>(g_demo ? g_demo->clicks : 0));
    s_puts(" checkbox="); s_dec(static_cast<uint64_t>(
        static_cast<ktui::RenderCheckbox*>(child_at(1))
            ? static_cast<ktui::RenderCheckbox*>(child_at(1))->data.checked : 0));
    s_puts(" toggle="); s_dec(static_cast<uint64_t>(
        static_cast<ktui::RenderToggle*>(child_at(2))
            ? static_cast<ktui::RenderToggle*>(child_at(2))->data.on : 0));
    s_puts(" slider="); s_dec(static_cast<uint64_t>(
        static_cast<ktui::RenderSlider*>(child_at(3))
            ? static_cast<ktui::RenderSlider*>(child_at(3))->data.value : 0));
    // 输入后文本只存在 RenderTextBox 节点里（sync 是单向拷贝），不能读 Widget。
    ktui::RenderBox* tb = child_at(4);
    s_puts(" text=");
    s_puts(tb ? static_cast<ktui::RenderTextBox*>(tb)->data.text.c_str() : "");
    s_puts("\n");
}

// ---- 自测：不经 winsrv，直接验证路由语义 ------------------------------------
extern "C" int ktui_input_selftest(void) {
    ensure_ser();
    g_pass = 0; g_fail = 0;
    s_puts("[KTUI-INPUT] L8 routing selftest\n");

    // 控件与回调必须静态：RenderBox 节点在堆上长期存活，若控件对象在
    // 自测返回时析构，节点里的 Fn 会留下悬空捕获，下一次命令就 #GP。
    static ktui::VStack stack;
    static ktui::Button button("OK");
    static ktui::Checkbox checkbox("Ck");
    static ktui::ToggleSwitch toggle;
    static ktui::Slider slider;
    static ktui::TextBox textbox("hint");
    static int clicks = 0;
    static bool built = false;
    if (!built) {
        button.onClick([](){ ++clicks; });
        stack.data.spacing = 6;
        stack.add(&button); stack.add(&checkbox); stack.add(&toggle);
        stack.add(&slider); stack.add(&textbox);
        built = true;
    }
    clicks = 0;
    checkbox.data.checked = false;
    toggle.data.on = false;
    slider.data.value = 0; slider.data.dragging = false;
    textbox.data.text.clear();
    ktui::RenderBox* root = stack.create_render_node();
    check(root != nullptr, "tree created");
    if (!root) return 0;
    root->set_bounds(kernetile::math::Rect{0, 0, 0, 0});
    stack.sync(*root);
    root->layout_tree(ktui::BoxConstraints::loose({240, 260}));
    ktui_input_bind(100, 100, 240, 260, root);

    auto node_at = [&](int i) -> ktui::RenderBox* {
        ktui::RenderNode* n = root->first_child();
        for (int k = 0; k < i && n; ++k) n = n->next_sibling();
        return n ? n->as_render_box() : nullptr;
    };
    auto aim_at = [&](int i, int& x, int& y) {
        ktui::RenderBox* b = node_at(i);
        x = 104; y = 104;
        if (b) {
            x = 100 + static_cast<int>(b->bounds().min_x) + 8;
            y = 100 + static_cast<int>(b->bounds().min_y + b->size().y * 0.5f);
        }
    };
    int x = 0, y = 0;

    aim_at(0, x, y);
    ktui_input_button(x, y, 1, 0);
    ktui_input_button(x, y, 0, 0);
    check(clicks == 1, "Button: routed down+up fires click");

    aim_at(1, x, y);
    ktui_input_button(x, y, 1, 0);
    ktui_input_button(x, y, 0, 0);
    check(static_cast<ktui::RenderCheckbox*>(node_at(1))->data.checked,
          "Checkbox: routed pointer toggles");

    aim_at(2, x, y);
    ktui_input_button(x, y, 1, 0);
    ktui_input_button(x, y, 0, 0);
    check(static_cast<ktui::RenderToggle*>(node_at(2))->data.on,
          "Toggle: routed pointer toggles");

    aim_at(3, x, y);
    ktui_input_button(x, y, 1, 0);
    int s[8] = {0};
    ktui_input_stats(s);
    check(s[4] == 1, "Slider: pointer capture latched on down");
    ktui_input_motion(x + 120, y, 1);
    ktui_input_button(x + 120, y, 0, 0);
    check(static_cast<ktui::RenderSlider*>(node_at(3))->data.value > 50,
          "Slider: captured motion changes value");
    ktui_input_stats(s);
    check(s[4] == 0, "Slider: capture released on up");

    // 树外松手必须清 dragging，不能粘住
    aim_at(3, x, y);
    ktui_input_button(x, y, 1, 0);
    ktui_input_button(10, 500, 0, 0);
    check(!static_cast<ktui::RenderSlider*>(node_at(3))->data.dragging,
          "Slider: release outside overlay cancels drag");

    aim_at(4, x, y);
    ktui_input_button(x, y, 1, 0);
    ktui_input_button(x, y, 0, 0);
    check(ktui_input_key('A', 0) == 1, "TextBox: focused key consumed");
    check(static_cast<ktui::RenderTextBox*>(node_at(4))->data.text == "A",
          "TextBox: routed key inserts char");

    ktui_input_unbind();
    ktui_input_stats(s);
    check(s[5] == 0 && s[0] == 0, "unbind clears focus and attachment");
    check(ktui_input_key('B', 0) == 0, "no focus: key falls back to shell");

    s_puts("[KTUI-INPUT] selftest "); s_dec(static_cast<uint64_t>(g_pass));
    s_puts(" passed, "); s_dec(static_cast<uint64_t>(g_fail)); s_puts(" failed\n");
    return g_fail == 0 ? 1 : 0;
}
