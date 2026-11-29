// =====================================================================
//  gui_selftest.cpp  --  NexOS 基础 GUI「离屏渲染 + 像素回读」自动化测试
// ---------------------------------------------------------------------
//  【为什么这个文件是被 #include 的，而不是单独编译成一个 .o】
//    struct Graphics 定义在 src/gui/gui_legacy.cpp 的匿名命名空间里
//    (src/gui/gfx_graphics.inc:20)，具有内部链接。一个独立的翻译单元根本
//    看不到 Graphics，也看不到 static Win11Desktop g_wm，更无法直接调用
//    fill_rect / draw_rounded_rect / draw_text_utf8。gfx_draw.inc:2-6 也
//    明确说明「拆到独立 .cpp 需要先做 step A' 外部化重构」。
//    本文件由 gui.cpp 在 gui_legacy.cpp 之后文本包含，属于同一翻译单元，
//    因而可以**直接调用现有 Graphics 方法**，并且不引入任何新的外部符号
//    (check_k64_undefined.sh 的白名单不需要动一行)。
//
//  【为什么整份代码由 __x86_64__ 包起来】
//    32 位内核必须结束在 EBDA 0x9FC00 以下，Makefile:105-118 记录它只剩
//    几百字节余量。把自测代码塞进 gui.o 会直接把 32 位镜像顶爆。64 位
//    内核是 NexOS 的主交付镜像，gui_enter() 由 cmd_gui64() 调用。
//
//  【离屏画布原理】
//    Graphics 的所有绘制 API 只写 backbuffer（行主序、stride = width、
//    像素格式 0x00RRGGBB），只有 present()/present_rect() 才会碰 LFB。
//    测试期间临时把 gfx.backbuffer / width / height 换成一块静态 200x200
//    内存，测完原样恢复；期间绝不调用 present()/force_clear_lfb()/
//    render_all()，真实 backbuffer 一个字节都不会被改动，桌面首帧渲染
//    流程完全不变。
//
//  【避开 SVGA 快路径】
//    fill_rect() 内含 GPU 直写 LFB 的分支 (w>=48 && h>=16)，以及
//    svga_buffer_is_scanout() 分支。本测试所有 fill_rect 调用都保持
//    w<48 或 h<16；整屏清屏直接写内存，不经过 fill_rect，保证测试期间
//    没有任何一次写入落到真实显存。
// =====================================================================

#if defined(__x86_64__)

// ---------------------------------------------------------------------
//  0. 测试画布与常量
// ---------------------------------------------------------------------
enum {
    GT_W = 200,
    GT_H = 200,
    GT_PIXELS = GT_W * GT_H
};

static uint32_t gt_canvas[GT_PIXELS];   // 0x00RRGGBB，离屏内存画布

static constexpr uint32_t GT_BLACK = 0x000000u;
static constexpr uint32_t GT_WHITE = 0xFFFFFFu;
static constexpr uint32_t GT_RED   = 0xFF0000u;
static constexpr uint32_t GT_BLUE  = 0x0000FFu;

enum {
    GT_SHAPES = 0,
    GT_AA     = 1,
    GT_LATIN  = 2,
    GT_CJK    = 3,
    GT_NGROUP = 4
};

static int gt_fails[GT_NGROUP];
static const char* const gt_group_name[GT_NGROUP] = {
    "Basic Shapes", "Anti-Aliasing", "Font Latin", "Font CJK"
};

// ---------------------------------------------------------------------
//  1. 串口日志助手（复用 GUI TU 自带的 serial_puts / serial_putdec /
//     serial_puthex32，零新增符号、零 libc）
// ---------------------------------------------------------------------
static void gt_line(const char* s) {
    serial_puts("[GUI-TEST] ");
    serial_puts(s);
}
static void gt_hex(uint32_t v) {
    serial_puts("0x");
    serial_puthex32(v);
}
static void gt_case_head(int ok) {
    gt_line(ok ? "  PASS " : "  FAIL ");
}
static void gt_detail_dec(const char* label, int v) {
    gt_line("  ");
    serial_puts(label);
    serial_puts(" = ");
    serial_putdec(v);
    serial_puts("\n");
}
static void gt_detail_hex(const char* label, uint32_t v) {
    gt_line("  ");
    serial_puts(label);
    serial_puts(" = ");
    gt_hex(v);
    serial_puts("\n");
}

// 精确像素断言：失败时打印「期望 / 实际」两个颜色值，正是需求里的失败原因格式。
static void gt_eq(int grp, const char* label, uint32_t expected, uint32_t actual) {
    const int ok = (expected == actual);
    if (!ok) gt_fails[grp]++;
    gt_case_head(ok);
    serial_puts(label);
    serial_puts(": expected ");
    gt_hex(expected);
    serial_puts(", actual ");
    gt_hex(actual);
    serial_puts("\n");
}

// 布尔断言：失败时打印人可读的原因字符串。
static void gt_ok(int grp, const char* label, int ok, const char* why) {
    if (!ok) gt_fails[grp]++;
    gt_case_head(ok);
    serial_puts(label);
    if (!ok) {
        serial_puts(" -- ");
        serial_puts(why);
    }
    serial_puts("\n");
}

static void gt_clear(uint32_t c) {
    for (int i = 0; i < GT_PIXELS; i++) gt_canvas[i] = c;
}

// 扫描一个矩形区域，统计「非背景像素」「灰度过渡像素」「有效色域像素」。
// 返回严格处于 (bg, fg) 之间、且高位字节为 0（合法 0x00RRGGBB）的像素数，
// 同时把第一个这样的像素写进 *partial_sample，第一个非背景像素写进
// *ink_sample —— 失败时可以直接把实测值打出来。
static int gt_scan_partial(Graphics& g, int x0, int y0, int x1, int y1,
                           uint32_t bg, uint32_t fg,
                           uint32_t* ink_sample, uint32_t* partial_sample) {
    int partial = 0;
    *ink_sample = bg;
    *partial_sample = bg;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            uint32_t p = g.get_pixel(x, y);
            if (p == bg) continue;
            if (*ink_sample == bg) *ink_sample = p;
            // 高位字节必须为 0：backbuffer 是 0x00RRGGBB，没有 alpha 通道。
            // 任何 0x01xxxxxx 之类的值都说明 blend 的 alpha 溢出 (>=256)，
            // 不是真正的半透明边缘，而是渲染缺陷。
            if ((p & 0xFF000000u) != 0u) continue;
            if (p == bg || p == fg) continue;
            if (*partial_sample == bg) *partial_sample = p;
            partial++;
        }
    }
    return partial;
}

// ---------------------------------------------------------------------
//  2. 阶段一 · 基础图形
// ---------------------------------------------------------------------
static void gt_test_shapes(Graphics& g) {
    gt_line("-- Stage 1A: fill_rect / get_pixel --\n");
    gt_clear(GT_BLACK);

    const int X = 20, Y = 20, W = 40, H = 40;   // 40x40 < 48，避开 GPU 快路径
    g.fill_rect(X, Y, W, H, GT_RED);

    // 测试 A：中心点像素必须完全等于设定颜色
    gt_eq(GT_SHAPES, "fill_rect centre pixel is exactly the requested colour",
          GT_RED, g.get_pixel(X + W / 2, Y + H / 2));
    gt_eq(GT_SHAPES, "fill_rect top-left pixel", GT_RED, g.get_pixel(X, Y));
    gt_eq(GT_SHAPES, "fill_rect bottom-right pixel", GT_RED,
          g.get_pixel(X + W - 1, Y + H - 1));
    gt_eq(GT_SHAPES, "pixel just outside the rect stays background",
          GT_BLACK, g.get_pixel(X - 1, Y - 1));

    // 附加：边界裁剪 + get_pixel 越界保护
    g.fill_rect(GT_W - 10, GT_H - 10, 30, 30, GT_BLUE);
    gt_eq(GT_SHAPES, "fill_rect clips at canvas edge", GT_BLUE,
          g.get_pixel(GT_W - 1, GT_H - 1));
    gt_eq(GT_SHAPES, "get_pixel() out of bounds returns 0", 0u,
          g.get_pixel(GT_W, GT_H - 1));
}

static void gt_test_gradient(Graphics& g) {
    gt_line("-- Stage 1C: fill_gradient (red -> blue) --\n");
    gt_clear(GT_BLACK);

    const int X = 20, Y = 20, W = 40, H = 64;
    g.fill_gradient(X, Y, W, H, GT_RED, GT_BLUE);

    const uint32_t top = g.get_pixel(X + W / 2, Y);
    const uint32_t bot = g.get_pixel(X + W / 2, Y + H - 1);
    const uint32_t mid = g.get_pixel(X + W / 2, Y + H / 2);

    // 起点必须是纯红。
    gt_eq(GT_SHAPES, "gradient start pixel is pure red", GT_RED, top);

    // 终点不能硬编码成 0x0000FF：fill_gradient 用的是整数 lerp
    //   c(row) = top + (bottom - top) * row / h
    // 最后一行 row = h-1，永远差一个量化步长到不了纯蓝。
    // 这里用**完全相同的整数表达式**算出期望值，才是真正验证渲染实现。
    const int tr = 255, tg = 0, tb = 0;
    const int br = 0,   bg = 0, bb = 255;
    const int row = H - 1;
    const int er = tr + (br - tr) * row / H;
    const int eg = tg + (bg - tg) * row / H;
    const int eb = tb + (bb - tb) * row / H;
    const uint32_t exp_bot = ((uint32_t)er << 16) | ((uint32_t)eg << 8) | (uint32_t)eb;
    gt_eq(GT_SHAPES, "gradient end pixel matches integer lerp", exp_bot, bot);
    gt_detail_hex("gradient end expected (quantised)", exp_bot);
    gt_detail_hex("gradient end actual", bot);

    // 中间行必须同时含红、蓝分量，且都不饱和 —— 说明是连续过渡而非硬分段。
    const int mr = (int)((mid >> 16) & 0xFF), mb = (int)(mid & 0xFF);
    gt_ok(GT_SHAPES, "gradient middle row is a red->blue intermediate",
          mr > 0 && mr < 255 && mb > 0 && mb < 255,
          "middle row is not a genuine interpolation step");
    gt_detail_hex("gradient middle actual", mid);
}

// ---------------------------------------------------------------------
//  3. 阶段一 · 抗锯齿 / Alpha 混合
// ---------------------------------------------------------------------
static void gt_test_aa(Graphics& g) {
    gt_line("-- Stage 1B: anti-aliasing / alpha blending --\n");

    // 先单独验证 blend_pixel 的 sRGB alpha-over 公式：
    // 白底 + 红前景 + alpha=128 -> R=255, G=B=127 -> 0xFF7F7F
    gt_clear(GT_WHITE);
    g.blend_pixel(5, 5, GT_RED, 128);
    gt_eq(GT_AA, "blend_pixel sRGB alpha-over formula", 0xFF7F7Fu,
          g.get_pixel(5, 5));

    const int RX = 10, RY = 10, RW = 100, RH = 100, RR = 20;
    // 扫描左上角圆角带（包含圆弧中心 (RX+RR, RY+RR) 及其外侧 2px）
    const int BX0 = RX - 3, BY0 = RY - 3;
    const int BX1 = RX + RR + 10, BY1 = RY + RR + 10;
    uint32_t ink = 0, partial = 0;

    // ---- B1: draw_rounded_rect(..., r=20)，按需求直接调该方法 ----
    gt_clear(GT_BLACK);
    g.draw_rounded_rect(RX, RY, RW, RH, RR, GT_RED);

    // 圆角几何：圆弧圆心 (RX+r, RY+r) 必须是背景色 —— 若这里是前景色，
    // 说明画成了直角矩形，圆角根本没生效。
    gt_eq(GT_AA, "rounded corner arc centre stays background",
          GT_BLACK, g.get_pixel(RX + RR, RY + RR));

    int n_partial = gt_scan_partial(g, BX0, BY0, BX1, BY1,
                                    GT_BLACK, GT_RED, &ink, &partial);
    gt_ok(GT_AA, "draw_rounded_rect paints a 1px corner arc",
          ink != GT_BLACK,
          "no non-background pixel found in the corner band");
    gt_detail_hex("draw_rounded_rect first stroke pixel", ink);

    // 需求的核心断言：圆角边缘像素应处在「既非纯前景、也非纯背景」的
    // 半透明混合状态。这里额外要求颜色必须是合法 0x00RRGGBB。
    // 引擎已修复：draw_rounded_rect / draw_circle 的覆盖率改用与
    // fill_rounded_rect 一致的半像素偏移（边界 128/255），blend_pixel
    // 也补了 alpha>255 硬钳位，不再写出 0x01RRGGBB 非法像素。
    gt_ok(GT_AA, "draw_rounded_rect edge is a valid half-blended colour",
          n_partial > 0,
          "no in-gamut semi-transparent edge pixel: stroke coverage is "
          "not anti-aliased (expected a ~50% blended ring)");
    gt_detail_hex("draw_rounded_rect first partial pixel", partial);
    gt_detail_dec("draw_rounded_rect partial pixel count", n_partial);

    // ---- B2: fill_rounded_rect 的 SDF 边界环（当前引擎真正的 AA 路径）----
    // d==0 的边界像素得到 t=128 -> 约 50% 覆盖率 -> 黑底+红 = 0x800000
    gt_clear(GT_BLACK);
    g.fill_rounded_rect(RX, RY, RW, RH, RR, GT_RED);
    gt_eq(GT_AA, "fill_rounded_rect interior is opaque foreground",
          GT_RED, g.get_pixel(RX + RW / 2, RY + RH / 2));
    n_partial = gt_scan_partial(g, BX0, BY0, BX1, BY1,
                                GT_BLACK, GT_RED, &ink, &partial);
    gt_ok(GT_AA, "fill_rounded_rect has a semi-transparent AA edge ring",
          n_partial > 0,
          "no blended pixel on the rounded corner boundary");
    gt_detail_hex("fill_rounded_rect first AA edge pixel", partial);
    gt_detail_dec("fill_rounded_rect AA edge pixel count", n_partial);
    if (n_partial > 0)
        gt_eq(GT_AA, "fill_rounded_rect edge coverage is ~50%",
              0x00800000u, partial);

    // ---- B3: blend_rounded_rect 的 alpha 叠加 ----
    // 内部 t=256, alpha=128 -> 有效 alpha=128 -> 0x800000
    // 边界 t=128          -> 有效 alpha=64  -> 0x400000
    gt_clear(GT_BLACK);
    g.blend_rounded_rect(RX, RY, RW, RH, RR, GT_RED, 128);
    gt_eq(GT_AA, "blend_rounded_rect(alpha=128) interior composite",
          0x00800000u, g.get_pixel(RX + RW / 2, RY + RH / 2));
    n_partial = gt_scan_partial(g, BX0, BY0, BX1, BY1,
                                GT_BLACK, GT_RED, &ink, &partial);
    gt_ok(GT_AA, "blend_rounded_rect keeps AA edge after alpha scaling",
          n_partial > 0,
          "alpha-scaled rounded edge produced no blended pixel");
    if (n_partial > 0)
        gt_eq(GT_AA, "blend_rounded_rect AA edge is ~25% foreground",
              0x00400000u, partial);
}

// ---------------------------------------------------------------------
//  4. 阶段二 · 字体光栅化
// ---------------------------------------------------------------------
// 统计字形盒里的：非白像素(ink)、纯黑像素(solid)、灰度过渡像素(grey)。
// 白底黑字时，灰度过渡像素满足 R==G==B 且 0 < R < 255。
// 注意：blend_pixel_lin 走 gamma LUT，灰度值不一定是 0x808080，
// 所以这里断言「存在中间灰阶」，而不是硬编码某个具体灰度值。
static void gt_scan_glyph(Graphics& g, int x0, int y0, int w, int h,
                          int* ink, int* solid, int* grey, uint32_t* grey_sample) {
    *ink = 0; *solid = 0; *grey = 0; *grey_sample = GT_WHITE;
    for (int y = y0; y < y0 + h; y++) {
        for (int x = x0; x < x0 + w; x++) {
            const uint32_t p = g.get_pixel(x, y);
            if (p == GT_WHITE) continue;
            (*ink)++;
            if (p == GT_BLACK) { (*solid)++; continue; }
            const int r  = (int)((p >> 16) & 0xFF);
            const int gg = (int)((p >> 8)  & 0xFF);
            const int b  = (int)(p & 0xFF);
            if (r == gg && gg == b && r > 0 && r < 255) {
                (*grey)++;
                if (*grey_sample == GT_WHITE) *grey_sample = p;
            }
        }
    }
}

static void gt_test_font_latin(Graphics& g) {
    gt_line("-- Stage 2: draw_text_utf8 Latin \"A\" --\n");
    gt_clear(GT_WHITE);                         // 需求 1：纯白背景
    g.draw_text_utf8(10, 10, "A", GT_BLACK, GT_WHITE);

    int ink = 0, solid = 0, grey = 0;
    uint32_t grey_sample = GT_WHITE;
    gt_scan_glyph(g, 8, 8, 48, 48, &ink, &solid, &grey, &grey_sample);

    // 断言 A：字形覆盖 —— 区域内必须存在非白像素
    gt_ok(GT_LATIN, "glyph 'A' has non-white coverage", ink > 0,
          "text box is entirely white: draw_text_utf8 drew nothing");
    gt_detail_dec("Latin ink pixels", ink);
    gt_detail_dec("Latin pure-black pixels", solid);

    // 断言 B：抗锯齿边缘 —— 必须存在灰度过渡像素，不能只有纯黑 + 纯白
    gt_ok(GT_LATIN, "glyph 'A' has greyscale AA edge pixels", grey > 0,
          "only pure black/white pixels found: font rasteriser is 1-bit, no AA");
    gt_detail_dec("Latin greyscale AA pixels", grey);
    gt_detail_hex("Latin first greyscale pixel", grey_sample);
}

static void gt_test_font_cjk(Graphics& g) {
    gt_line("-- Stage 2: draw_text_utf8 CJK \"永\" --\n");
    gt_clear(GT_WHITE);

    const int ttf_ok   = vec_ready() ? 1 : 0;
    const int zfont_ok = g_zf_loaded ? 1 : 0;
    gt_detail_dec("TTF (msyh.ttf) loaded", ttf_ok);
    gt_detail_dec("zfont.bin loaded", zfont_ok);

    // "永" = U+6C38 = E6 B0 B8，draw_text_utf8 只处理 3 字节 UTF-8 的 CJK。
    static const char yong[] = "\xE6\xB0\xB8";
    g.draw_text_utf8(10, 60, yong, GT_BLACK, GT_WHITE);

    int ink = 0, solid = 0, grey = 0;
    uint32_t grey_sample = GT_WHITE;
    gt_scan_glyph(g, 8, 58, 48, 48, &ink, &solid, &grey, &grey_sample);

    // 断言 C：只要 TTF 或 zfont.bin 任一加载成功，中文渲染区必须非空。
    // 即便两者都失败，内嵌 GB2312 点阵 / 缺字方框也应留下像素，因此
    // 「非空」这一条始终断言；AA 灰度只在有真实字库时才强制要求。
    gt_ok(GT_CJK, "CJK glyph '永' render region is non-empty", ink > 0,
          "CJK text box is entirely white: no glyph, not even fallback box");
    gt_detail_dec("CJK ink pixels", ink);
    gt_detail_dec("CJK greyscale AA pixels", grey);

    if (ttf_ok || zfont_ok) {
        gt_ok(GT_CJK, "loaded CJK font produces AA greyscale strokes", grey > 0,
              "font asset loaded but glyph has no greyscale coverage");
        gt_detail_hex("CJK first greyscale pixel", grey_sample);
    } else {
        gt_line("  SKIP Font CJK AA: neither zfont.bin nor TTF loaded "
                "(embedded 1-bit fallback has no greyscale)\n");
    }
}

// ---------------------------------------------------------------------
//  5. 阶段三 · 汇总日志（严格按需求格式输出四行）
// ---------------------------------------------------------------------
static void gt_report(void) {
    int total = 0;
    for (int i = 0; i < GT_NGROUP; i++) total += gt_fails[i];

    for (int i = 0; i < GT_NGROUP; i++) {
        gt_line("");
        serial_puts(gt_group_name[i]);
        serial_puts(": ");
        serial_puts(gt_fails[i] ? "FAIL\n" : "PASS\n");
    }
    gt_line("Total: fails=");
    serial_putdec(total);
    serial_puts("\n");
    gt_line("===== off-screen rendering selftest end =====\n");
}

// ---------------------------------------------------------------------
//  6. 唯一对外入口：gui_enter() 启动时调用一次
// ---------------------------------------------------------------------
extern "C" void gui_run_selftest(void) {
    static bool s_ran = false;          // gui_enter() 可被 `gui` 命令多次触发
    if (s_ran) return;
    s_ran = true;

    gt_line("===== off-screen rendering selftest begin =====\n");
    gt_line("canvas=");
    serial_putdec(GT_W);
    serial_puts("x");
    serial_putdec(GT_H);
    serial_puts(" fmt=0x00RRGGBB readback=Graphics::get_pixel\n");
    gt_line("font: mode=");
    serial_putdec(g_font_mode);
    serial_puts(" px=");
    serial_putdec(g_font_px);
    serial_puts("\n");

    Graphics& gfx = g_wm.gfx;
    if (!gfx.initialized || !gfx.backbuffer) {
        gt_line("ABORT: gfx backbuffer not initialised (gui_init must run first)\n");
        for (int i = 0; i < GT_NGROUP; i++) gt_fails[i] = 1;
        gt_report();
        return;
    }

    // ---- 绑定离屏画布；保存现场 ----
    uint32_t* saved_backbuffer = gfx.backbuffer;
    uint16_t  saved_width      = gfx.width;
    uint16_t  saved_height     = gfx.height;
    gfx.backbuffer = gt_canvas;
    gfx.width  = (uint16_t)GT_W;
    gfx.height = (uint16_t)GT_H;

    gt_test_shapes(gfx);
    gt_test_gradient(gfx);
    gt_test_aa(gfx);
    gt_test_font_latin(gfx);
    gt_test_font_cjk(gfx);

    // ---- 恢复现场：真实 backbuffer / 逻辑尺寸一字不改 ----
    gfx.backbuffer = saved_backbuffer;
    gfx.width  = saved_width;
    gfx.height = saved_height;

    gt_report();
}

#endif // __x86_64__
