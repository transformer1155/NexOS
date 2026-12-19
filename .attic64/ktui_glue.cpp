// =============================================================================
//  KTUI L6 glue —— NexOS 内核接线 + 串口自测
//
//  分层：L1 core/pal → L2 paint → L3 tree → L4 theme/layout → L5 widgets → 本层
//  上游 KerneTile 光栅器（M-067）在更底层，本层只发 80B UiPrimitive。
//
//  约束：自带 COM1 轮询输出；render() 单核串行；字体未 init 时 draw_text
//        退化为位置标记（布局自测仍有效）。
// =============================================================================
#include <ktui.h>
#include <cstdint>
#include <cstddef>
#include <new>

extern "C" int  ttf_render_ready(void);
extern "C" int  ttf_measure(const char* text, int font_size);
extern "C" int  ttf_raster_mask(const char* text, int font_size,
                                uint8_t* out, int out_w, int out_h, int stride,
                                int* out_advance);
extern "C" int  ktui_comp_selftest(void);
extern "C" void ktui_comp_status(void);
extern "C" int  ktui_comp_demo(void);
extern "C" int  ktui_input_selftest(void);
extern "C" void ktui_input_status(void);
extern "C" int  ktui_input_demo(void);
extern "C" void ktui_input_unbind(void);
extern "C" int  ktui_desktop_selftest(void);
extern "C" void ktui_desktop_status(void);
extern "C" int  ktui_desktop_demo(void);

// 内核没有全局 operator new/delete（grep 全仓确认）。KTUI 的虚析构会生成
// sized delete，必须提供，否则链接期静默缺符号。
void operator delete(void* p, unsigned long) noexcept { kt_free(p); }
void operator delete(void* p) noexcept { kt_free(p); }

namespace {

// ---- COM1 轮询 ---------------------------------------------------------------
constexpr uint16_t kCom1=0x3F8;
inline void out8(uint16_t p,uint8_t v) noexcept { __asm__ __volatile__("outb %0,%1"::"a"(v),"Nd"(p):"memory"); }
inline uint8_t in8(uint16_t p) noexcept { uint8_t v=0; __asm__ __volatile__("inb %1,%0":"=a"(v):"Nd"(p):"memory"); return v; }
void s_init() noexcept {
    out8(kCom1+1,0); out8(kCom1+3,0x80); out8(kCom1,3); out8(kCom1+1,0);
    out8(kCom1+3,3); out8(kCom1+2,0xC7); out8(kCom1+4,0x0B);
}
void s_putc(char c) noexcept {
    for(uint32_t i=0;i<100000u;++i) if((in8(kCom1+5)&0x20u)!=0) break;
    out8(kCom1,static_cast<uint8_t>(c));
}
void s_puts(const char* s) noexcept { if(!s)return; while(*s){ if(*s=='\n')s_putc('\r'); s_putc(*s++); } }
void s_dec(uint64_t v) noexcept {
    char b[24]; int n=0;
    if(!v){s_putc('0');return;}
    while(v&&n<23){b[n++]=char('0'+v%10u);v/=10u;}
    while(n) s_putc(b[--n]);
}
int g_ready=0, g_pass=0, g_fail=0;
void check(bool c,const char* what) noexcept {
    if(c){++g_pass;s_puts("  [ok]   ");} else {++g_fail;s_puts("  [FAIL] ");}
    s_puts(what); s_puts("\n");
}

// ---- IFontEngine → 内核 ttf_render -------------------------------------------
class NexosFontEngine final : public ktui::IFontEngine {
public:
    bool ready() const noexcept override { return ttf_render_ready()!=0; }
    ktui::GlyphMetrics measure_utf8(const char* text, float size, ktui::FontWeight) const noexcept override {
        ktui::GlyphMetrics m{};
        if (!text) return m;
        size_t n=0; while(text[n]) ++n;
        if (ready()) {
            // ttf_measure 吃 int 字号；先按 px 取整再量
            const int px = size < 1 ? 1 : (size > 72 ? 72 : static_cast<int>(size+0.5f));
            const int w = ttf_measure(text, px);
            if (w > 0) { m.advance=static_cast<float>(w); m.width=m.advance; m.height=px*1.25f; return m; }
        }
        // 无字体时给 ASCII 近似，保证布局自测可跑
        m.advance=size*0.62f*static_cast<float>(n);
        m.height=size*1.25f;
        m.width=m.advance;
        return m;
    }
    bool rasterize_utf8(const char* text, float size, ktui::FontWeight,
                        uint8_t* out, uint32_t out_w, uint32_t out_h,
                        uint32_t& out_advance) const noexcept override {
        if (!ready() || !text || !out || out_w == 0 || out_h == 0) return false;
        const int px = size < 1 ? 1 : (size > 72 ? 72 : static_cast<int>(size + 0.5f));
        int adv = 0;
        const int pen = ttf_raster_mask(text, px, out,
                                        static_cast<int>(out_w),
                                        static_cast<int>(out_h),
                                        static_cast<int>(out_w), &adv);
        out_advance = adv > 0 ? static_cast<uint32_t>(adv) : 0u;
        return pen != 0;
    }
} g_font;

// ---- 工具 --------------------------------------------------------------------
ktui::InputMessage msg(ktui::InputKind k, float x=0, float y=0, uint32_t key=0) noexcept {
    ktui::InputMessage m; m.kind=k; m.pos={x,y}; m.key=key; return m;
}
size_t prim_count(const std::vector<kernetile::core::UiPrimitive>& v) noexcept { return v.size(); }

} // namespace

// =============================================================================
//  自测：8 控件端到端
// =============================================================================
extern "C" int ktui_selftest(void) {
    if (!g_ready) { s_init(); g_ready=1; }
    g_pass=0; g_fail=0;
    ktui::set_font_engine(&g_font);
    s_puts("[KTUI] L1..L5 selftest (8 widgets)\n");

    std::vector<kernetile::core::UiPrimitive> prims;
    prims.reserve(256);
    ktui::PaintContext ctx(&prims);

    // ---- 1. Label: 文字量宽 + 布局 + 绘制 ------------------------------------
    ktui::Label label("Hello NexOS");
    auto* lr = label.create_render_node();
    check(lr!=nullptr, "Label: render node created");
    lr->set_bounds(kernetile::math::Rect{0,0,0,0});
    label.sync(*lr);
    lr->layout_tree(ktui::BoxConstraints::loose({400,400}));
    check(lr->size().x>0 && lr->size().y>0, "Label: perform_layout produced non-zero size");
    prims.clear(); lr->paint_tree(ctx);
    check(prim_count(prims)>0, "Label: paint emitted UiPrimitives");

    // ---- 2. Button: 点击回调 --------------------------------------------------
    int clicks=0;
    ktui::Button button("OK");
    button.onClick([&clicks](){ ++clicks; });
    auto* br=button.create_render_node();
    br->set_bounds(kernetile::math::Rect{0,0,0,0});
    button.sync(*br);
    br->handle_input_message(msg(ktui::InputKind::PointerDown,5,5));
    br->handle_input_message(msg(ktui::InputKind::PointerUp,5,5));
    check(clicks==1, "Button: pointer down+up fires exactly one click");
    br->handle_input_message(msg(ktui::InputKind::KeyDown,0,0,' '));
    check(clicks==2, "Button: Space key activates button");

    // ---- 3. Checkbox: 状态翻转 ------------------------------------------------
    ktui::Checkbox cb("Enable");
    int cb_changes=0;
    cb.onChanged([&](bool){ ++cb_changes; });
    auto* cr=cb.create_render_node(); cr->set_bounds(kernetile::math::Rect{0,0,0,0}); cb.sync(*cr);
    auto* cb_logic=static_cast<ktui::RenderCheckbox*>(cr);
    check(!cb_logic->data.checked, "Checkbox: initial state off");
    cr->handle_input_message(msg(ktui::InputKind::PointerUp,4,8));
    check(cb_logic->data.checked && cb_changes==1, "Checkbox: pointer toggles + notifies");

    // ---- 4. ToggleSwitch ------------------------------------------------------
    ktui::ToggleSwitch tog;
    int tog_changes=0;
    tog.onChanged([&](bool){ ++tog_changes; });
    auto* tr=tog.create_render_node(); tr->set_bounds(kernetile::math::Rect{0,0,0,0}); tog.sync(*tr);
    tr->handle_input_message(msg(ktui::InputKind::PointerUp,10,10));
    check(static_cast<ktui::RenderToggle*>(tr)->data.on && tog_changes==1,
          "ToggleSwitch: pointer toggles + notifies");

    // ---- 5. Slider: 拖动改值 --------------------------------------------------
    ktui::Slider slider;
    slider.data.minimum=0; slider.data.maximum=100;
    auto* sr=slider.create_render_node();
    sr->set_bounds(kernetile::math::Rect{0,0,200,26});
    slider.sync(*sr);
    sr->handle_input_message(msg(ktui::InputKind::PointerDown,100,13));
    const float sv=static_cast<ktui::RenderSlider*>(sr)->data.value;
    check(sv>45 && sv<55, "Slider: midpoint drag lands near 50");

    // ---- 6. TextBox: 键盘插入 -------------------------------------------------
    ktui::TextBox tb("hint");
    auto* xr=tb.create_render_node(); xr->set_bounds(kernetile::math::Rect{0,0,0,0}); tb.sync(*xr);
    xr->handle_input_message(msg(ktui::InputKind::KeyDown,0,0,'A'));
    xr->handle_input_message(msg(ktui::InputKind::KeyDown,0,0,'B'));
    check(static_cast<ktui::RenderTextBox*>(xr)->data.text=="AB", "TextBox: key events insert chars");
    xr->handle_input_message(msg(ktui::InputKind::KeyDown,0,0,'\b'));
    check(static_cast<ktui::RenderTextBox*>(xr)->data.text=="A", "TextBox: backspace removes char");

    // ---- 7. VStack: 两个子节点顺序排布 ---------------------------------------
    ktui::VStack vstack;
    vstack.data.spacing=10;
    vstack.add(&label); vstack.add(&button);
    auto* vr=vstack.create_render_node();
    vr->set_bounds(kernetile::math::Rect{0,0,0,0});
    vstack.sync(*vr);
    vr->layout_tree(ktui::BoxConstraints::loose({400,400}));
    check(vr->child_count()==2, "VStack: two children attached");
    // 注意：label / button 已被 VStack 接管，前面单独测过的指针不可再改布局
    auto* c0=vr->first_child(), *c1=c0?c0->next_sibling():nullptr;
    check(c0 && c1 && c1->as_render_box()->bounds().min_y >= c0->as_render_box()->bounds().max_y,
          "VStack: second child is below first");

    // ---- 8. 整树绘制 + 图元计数 ----------------------------------------------
    prims.clear();
    vr->paint_tree(ctx);
    check(prim_count(prims)>0, "VStack: composite paint emits primitives");
    s_puts("  primitives = "); s_dec(prim_count(prims)); s_puts("\n");

    // ---- 9. 命中测试下沉 ------------------------------------------------------
    ktui::HitTestResult hit;
    bool h = vr->hit_test(hit, {10, 10});
    check(h && hit.target!=nullptr, "VStack: hit test routes to a child");

    // ---- 10. sRGB LUT 单调性 --------------------------------------------------
    check(ktui::linear_to_srgb(0.0f)==0.0f && ktui::linear_to_srgb(1.0f)==1.0f,
          "linear->sRGB maps endpoints exactly");
    check(ktui::linear_to_srgb(0.25f)>0.25f, "linear->sRGB brightens midtones (no dark desktop)");

    s_puts("[KTUI] selftest "); s_dec(static_cast<uint64_t>(g_pass));
    s_puts(" passed, "); s_dec(static_cast<uint64_t>(g_fail)); s_puts(" failed\n");
    return g_fail==0 ? 1 : 0;
}

extern "C" void ktui_status(void) {
    if (!g_ready) { s_init(); g_ready=1; }
    s_puts("[KTUI] NexOS freestanding subset: L1 core/pal, L2 paint, L3 tree,\n");
    s_puts("[KTUI]   L4 theme/layout, L5 widgets(8). L0 rasterizer: kernetile.\n");
    s_puts("[KTUI]   widgets: label button vstack hstack textbox checkbox toggle slider\n");
    s_puts("[KTUI]   font: ");
    s_puts(ttf_render_ready() ? "ttf_render READY" : "ttf_render NOT INIT (position markers only)");
    s_puts("\n");
    s_puts("[KTUI]   threading: SINGLE CPU ONLY (no TLS in kernel)\n");
}

extern "C" void ktui_cmd(const char* args) {
    if (!g_ready) { s_init(); g_ready=1; }
    const char* p=args ? args : "";
    while(*p==' ') ++p;
    if (p[0]=='s' && p[1]=='t') { ktui_status(); return; }
    if (p[0]=='s' && p[1]=='e') { ktui_selftest(); return; }
    if (p[0]=='i' && p[1]=='n' && p[2]=='p' && p[3]=='u' && p[4]=='t') {
        const char* q = p + 5;
        while (*q==' ') ++q;
        if (*q=='-') ++q;
        if (q[0]=='s' && q[1]=='e') { ktui_input_selftest(); return; }
        if (q[0]=='s' && q[1]=='t') { ktui_input_status(); return; }
        if (q[0]=='d') { ktui_input_demo(); return; }
        if (q[0]=='u') { ktui_input_unbind();
            s_puts("[KTUI-INPUT] unbound\n"); return; }
        s_puts("[KTUI] usage: ktui input [selftest|status|demo|unbind]\n");
        return;
    }
    if (p[0]=='d' && p[1]=='e' && p[2]=='s' && p[3]=='k' && p[4]=='t' && p[5]=='o' && p[6]=='p') {
        const char* q = p + 7;
        while (*q==' ') ++q;
        if (*q=='-') ++q;
        if (q[0]=='s' && q[1]=='e') { ktui_desktop_selftest(); return; }
        if (q[0]=='s' && q[1]=='t') { ktui_desktop_status(); return; }
        if (q[0]=='d') { ktui_desktop_demo(); return; }
        s_puts("[KTUI] usage: ktui desktop [selftest|status|demo]\n");
        return;
    }
    if (p[0]=='c' && p[1]=='o' && p[2]=='m' && p[3]=='p') {
        const char* q = p + 4;
        while (*q==' ') ++q;
        // "comp-selftest" / "comp-status" also arrive here as comp-selftest;
        // accept both spellings so the shell command is forgiving.
        if (q[0]=='-') ++q;
        if (q[0]=='s' && q[1]=='e') { ktui_comp_selftest(); return; }
        if (q[0]=='s' && q[1]=='t') { ktui_comp_status(); return; }
        if (q[0]=='d') { ktui_comp_demo(); return; }
        s_puts("[KTUI] usage: ktui comp [selftest|status|demo]\n");
        return;
    }
    s_puts("[KTUI] usage: ktui [selftest|status|comp ...|input ...|desktop ...]\n");
}
