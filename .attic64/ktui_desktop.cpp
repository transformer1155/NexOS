// =============================================================================
//  KTUI L9 —— 桌面主体渲染树
//
//  把"桌面背景 + 任务栏 + 桌面图标"做成一棵 RenderBox 树，交给 L7 合成器
//  用 16x16 脏瓦片刷进 backbuffer。L8 输入路由通过 overlay_rect/root 自动
//  指向这棵树，所以点击任务栏按钮会改控件状态 -> 只重绘那几块瓦片。
//
//  这不是替换 gfx_draw.inc 的全部：窗口层、光标、C# shell 仍走老路径。
//  本层证明的是"桌面主体可以走脏瓦片局部重绘"，为最终替换准备可测基础。
//
//  约束同 L7/L8：单线程、无全局 C++ 构造（状态放函数内 static）、
//  kt_alloc 16B 对齐、surface 一律紧凑 (pitch == w)。
// =============================================================================
#include <ktui.h>
#include <kernetile/tile/tile_grid.hpp>
#include <cstdint>
#include <cstring>

extern "C" void* kmalloc(unsigned int size);
extern "C" void  kfree(void* p);
extern "C" void* kt_alloc(size_t bytes) noexcept;
extern "C" void  kt_free(void* p) noexcept;
extern "C" int   ktui_comp_create(int w, int h, uint32_t* dst);
extern "C" void  ktui_comp_attach(int id, void* root);
extern "C" void  ktui_comp_desktop_bind(int id);
extern "C" int   ktui_comp_desktop_active(void);
extern "C" int   ktui_comp_frame(int id);
extern "C" int   ktui_comp_overlay(uint32_t* bb, int w, int h, int* dmg);
extern "C" int   ktui_comp_overlay_rect(int* out);
extern "C" void  ktui_comp_stats(int* out);

namespace {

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
    out8(kCom1 + 1, 0); out8(kCom1 + 3, 3);
    out8(kCom1 + 2, 0xC7); out8(kCom1 + 4, 0x0B);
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

// 桌面根：自己画背景 + 任务栏底板，子控件绝对定位。
class DesktopRoot : public ktui::RenderBox {
public:
    void perform_layout() noexcept override {
        // 子节点由 build() 绝对定位；这里不重排，避免覆盖位置。
    }

    void paint(ktui::PaintContext& ctx) noexcept override {
        const ktui::Rect r = bounds();
        const float h = r.max_y - r.min_y;
        const float w = r.max_x - r.min_x;
        ctx.draw_rect(ktui::Rect{r.min_x, r.min_y, r.max_x, r.min_y + h * 0.45f},
                      ktui::Color{0.035f, 0.055f, 0.100f, 1.0f});
        ctx.draw_rect(ktui::Rect{r.min_x, r.min_y + h * 0.45f, r.max_x, r.min_y + h * 0.78f},
                      ktui::Color{0.050f, 0.090f, 0.180f, 1.0f});
        ctx.draw_rect(ktui::Rect{r.min_x, r.min_y + h * 0.78f, r.max_x, r.max_y},
                      ktui::Color{0.020f, 0.035f, 0.070f, 1.0f});
        // 任务栏底板（高 48）
        ctx.draw_rect(ktui::Rect{r.min_x, r.max_y - 48.0f, r.max_x, r.max_y},
                      ktui::Color{0.015f, 0.022f, 0.038f, 0.94f});
        // 桌面标题的占用带让标题区域参与脏瓦片追踪；真字形由 L7 写。
        ctx.draw_text("NexOS Desktop", ktui::PointF{24.0f, 20.0f}, 18.0f,
                      ktui::Color{0.80f, 0.88f, 1.0f, 1.0f});
        (void)w;
    }

    ktui::InputMessageResult handle_input_message(const ktui::InputMessage&) noexcept override {
        return ktui::InputMessageResult::Ignored;
    }

    bool hit_test(ktui::HitTestResult& out, ktui::Vec2 pos) noexcept override {
        for (ktui::RenderNode* n = first_child(); n; n = n->next_sibling()) {
            if (auto* b = n->as_render_box()) {
                ktui::HitTestResult t;
                if (b->hit_test(t, pos)) { out = t; return true; }
            }
        }
        return ktui::RenderBox::hit_test(out, pos);
    }
};

struct DesktopState {
    DesktopRoot root;
    ktui::Button start{"Start"}, files{"Files"}, term{"Term"}, clock{"12:00"};
    ktui::Checkbox pc{"This PC"}, bin{"Recycle Bin"};
    int view{0};
    uint32_t* srf{nullptr};
    bool built{false};
    int clicks{0};
};

// 内核不跑 C++ 全局构造函数：放函数内 static，首次进入才构造 vptr。
DesktopState& desk() noexcept {
    static DesktopState s;
    return s;
}

void place(ktui::RenderBox* b, float x, float y, float w, float h) noexcept {
    if (b) b->set_bounds(ktui::Rect::from_xywh(x, y, w, h));
}

int build(int w, int h) noexcept {
    DesktopState& d = desk();
    if (!d.srf) {
        d.srf = static_cast<uint32_t*>(kt_alloc(static_cast<size_t>(w) * h * 4u));
        if (!d.srf) return 0;
    }
    memset(d.srf, 0, static_cast<unsigned>(w) * h * 4u);

    if (!d.built) {
        // onClick 必须在 create_render_node() 之前注册：sync() 只在节点
        // 首次创建时把 Widget 的回调拷进 RenderButton，晚注册不会生效。
        d.start.onClick([]() { ++desk().clicks; });
        d.root.append_child(d.start.create_render_node());
        d.root.append_child(d.files.create_render_node());
        d.root.append_child(d.term.create_render_node());
        d.root.append_child(d.clock.create_render_node());
        d.root.append_child(d.pc.create_render_node());
        d.root.append_child(d.bin.create_render_node());
        d.built = true;
    }

    d.root.set_bounds(ktui::Rect::from_xywh(0, 0, static_cast<float>(w),
                                            static_cast<float>(h)));
    d.root.layout_tree(ktui::BoxConstraints::loose(
        {static_cast<float>(w), static_cast<float>(h)}));

    // 任务栏 4 键 + 左侧 2 个桌面图标（绝对坐标）。
    place(d.start.render_node(), 12.0f, static_cast<float>(h - 42), 76.0f, 32.0f);
    place(d.files.render_node(), 96.0f, static_cast<float>(h - 42), 76.0f, 32.0f);
    place(d.term.render_node(), 180.0f, static_cast<float>(h - 42), 76.0f, 32.0f);
    place(d.clock.render_node(), static_cast<float>(w - 112),
          static_cast<float>(h - 42), 100.0f, 32.0f);
    place(d.pc.render_node(), 24.0f, 64.0f, 140.0f, 28.0f);
    place(d.bin.render_node(), 24.0f, 104.0f, 140.0f, 28.0f);

    if (d.view <= 0) {
        d.view = ktui_comp_create(w, h, d.srf);
        if (d.view <= 0) return 0;
        ktui_comp_attach(d.view, &d.root);
    }
    return d.view;
}

void click_start(int h) noexcept {
    ktui::RenderBox* b = desk().start.render_node();
    if (!b) return;
    ktui::InputMessage down{};
    down.kind = ktui::InputKind::PointerDown;
    down.button = ktui::PointerButton::Primary;
    down.pos = {30.0f, static_cast<float>(h - 26)};
    b->handle_input_message(down);
    ktui::InputMessage up = down;
    up.kind = ktui::InputKind::PointerUp;
    b->handle_input_message(up);
}

} // namespace

// ---- shell API --------------------------------------------------------------

extern "C" int ktui_desktop_selftest(void) {
    ensure_ser();
    g_pass = 0; g_fail = 0;
    s_puts("[KTUI-DESKTOP] L9 selftest\n");

    constexpr int W = 1024, H = 768;
    const int id = build(W, H);
    check(id > 0, "full-screen desktop view created (64x48 tiles)");
    if (id <= 0) return 0;

    // 首帧：背景 + 底板 + 6 控件 -> 全屏脏瓦片。
    const int d1 = ktui_comp_frame(id);
    s_puts("  frame1 dirty = "); s_dec(static_cast<uint64_t>(d1)); s_puts("\n");
    check(d1 > 0, "first frame rasterises desktop tiles");

    // 第二帧：图元不变 -> 零重绘（桌面主体版的核心收益）。
    const int d2 = ktui_comp_frame(id);
    s_puts("  frame2 dirty = "); s_dec(static_cast<uint64_t>(d2)); s_puts("\n");
    check(d2 == 0, "unchanged desktop -> zero dirty tiles");

    // 点击任务栏 Start：点击回调 + 只重绘按钮覆盖的少数瓦片。
    const int before = desk().clicks;
    click_start(H);
    check(desk().clicks == before + 1, "taskbar button click reaches widget");
    // 按钮 down/up 后 pressed 回到 false，图元与上一帧相同 -> 必然零脏。
    // 要验证"局部脏瓦片"需要一个持久状态变化：翻转桌面图标复选框。
    auto* cr0 = static_cast<ktui::RenderCheckbox*>(desk().pc.render_node());
    if (cr0) cr0->data.checked = !cr0->data.checked;
    const int d3 = ktui_comp_frame(id);
    s_puts("  frame3 dirty = "); s_dec(static_cast<uint64_t>(d3));
    s_puts(" of "); s_dec(static_cast<uint64_t>(
        kernetile::tile::TileGrid(W, H).get_total_tiles())); s_puts("\n");
    check(d3 > 0 && d3 < 3072, "one checkbox toggle -> local dirty tiles only");

    // L8 路由：桌面绑定后矩形应为全屏。
    ktui_comp_desktop_bind(id);
    int r[4] = {0, 0, 0, 0};
    check(ktui_comp_overlay_rect(r) == 1 && r[0] == 0 && r[1] == 0 &&
          r[2] == W && r[3] == H, "L8 input rect follows full-screen desktop");

    // backbuffer 按脏瓦片刷：只写脏区，区外保持哨兵色。
    uint32_t* bb = static_cast<uint32_t*>(kt_alloc(static_cast<size_t>(W) * H * 4u));
    check(bb != nullptr, "test backbuffer allocated on heap");
    if (bb) {
        for (int i = 0; i < W * H; ++i) bb[i] = 0xCCCCCCCCu;
        // 必须真的改图元：mark_needs_paint() 在 m_needs_paint 已置位时是
        // no-op，只有 data 变化让 paint() 发出不同图元，DirtyTracker 才报脏。
        auto* cr = static_cast<ktui::RenderCheckbox*>(desk().pc.render_node());
        if (cr) cr->data.checked = !cr->data.checked;
        int dmg[4] = {0, 0, 0, 0};
        const int n = ktui_comp_overlay(bb, W, H, dmg);
        s_puts("  blit tiles = "); s_dec(static_cast<uint64_t>(n));
        s_puts(" bbox="); s_dec(static_cast<uint64_t>(dmg[0])); s_puts(",");
        s_dec(static_cast<uint64_t>(dmg[1])); s_puts(" ");
        s_dec(static_cast<uint64_t>(dmg[2])); s_puts("x");
        s_dec(static_cast<uint64_t>(dmg[3])); s_puts("\n");
        check(n > 0 && n < 3072, "desktop blit writes only dirty tiles");
        check(dmg[2] > 0 && dmg[3] > 0 && dmg[2] < W,
              "damage bbox is local, not full-screen");
        bool inside_written = false, outside_intact = true;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                const bool in = x >= dmg[0] && x < dmg[0] + dmg[2] &&
                                y >= dmg[1] && y < dmg[1] + dmg[3];
                const uint32_t v = bb[static_cast<size_t>(y) * W + x];
                if (in && v != 0xCCCCCCCCu) inside_written = true;
                if (!in && v != 0xCCCCCCCCu) outside_intact = false;
            }
        }
        check(inside_written, "dirty rect pixels copied to backbuffer");
        check(outside_intact, "clean rect untouched (local repaint proven)");
        kt_free(bb);
    }

    ktui_comp_desktop_bind(0);
    s_puts("[KTUI-DESKTOP] selftest "); s_dec(static_cast<uint64_t>(g_pass));
    s_puts(" passed, "); s_dec(static_cast<uint64_t>(g_fail)); s_puts(" failed\n");
    return g_fail == 0 ? 1 : 0;
}

extern "C" void ktui_desktop_status(void) {
    ensure_ser();
    int out[8] = {0};
    ktui_comp_stats(out);
    s_puts("[KTUI-DESKTOP] active="); s_dec(static_cast<uint64_t>(out[4]));
    s_puts(" last_dirty="); s_dec(static_cast<uint64_t>(out[5]));
    s_puts(" clicks="); s_dec(static_cast<uint64_t>(desk().clicks));
    s_puts(" view="); s_dec(static_cast<uint64_t>(desk().view));
    s_puts(" built="); s_dec(static_cast<uint64_t>(desk().built ? 1 : 0));
    s_puts("\n");
}

extern "C" int ktui_desktop_demo(void) {
    ensure_ser();
    const int id = build(1024, 768);
    if (id <= 0) { s_puts("[KTUI-DESKTOP] demo OOM\n"); return 0; }
    ktui_comp_desktop_bind(id);
    ktui_comp_frame(id);
    s_puts("[KTUI-DESKTOP] demo bound, view=");
    s_dec(static_cast<uint64_t>(id)); s_puts("\n");
    return id;
}
