# KTUI 分层架构（NexOS 落地记录，M-068）

上游：[Laster-dev/KerneTile](https://github.com/Laster-dev/KerneTile) 的 `KTUI/`（MIT）。
本轮目标：**把 KTUI 拆成可独立演进的层，先落地控件层**。

## 1. 分层与依赖方向

依赖严格自上而下，禁止反向引用：

```
L6  .attic64/ktui_glue.cpp      NexOS 接线：ttf_render 字体适配器、COM1 自测、`ktui` 命令
L5  include/ktui/widgets/       8 控件：label button vstack hstack textbox
                                checkbox toggle slider（每个含 data/style/logic 三段）
L4  include/ktui/theme/         Theme（Fluent 2 令牌）+ StyleRegistry（无 TLS 单工厂）
    include/ktui/layout/        BoxConstraints（Flutter 约束模型）
L3  include/ktui/tree/          RenderNode（侵入式四指针树）+ RenderBox（layout/paint/hit/input）
L2  include/ktui/paint/         PaintContext → 80B UiPrimitive；IFontEngine 抽象
L1  include/ktui/core/          String（SSO 96B）、Fn（24B SBO）、i18n 表
    include/ktui/pal/           Vec2/Rect/Color/EdgeInsets/输入枚举（复用 kernetile::math）
L0  third_party/kernetile/      CPU 瓦片光栅器（M-067 已验）
```

## 2. 为什么不整包搬

上游 8 控件会拖进 30 个头（gesture_recognizer 67KB、keyboard_keys 51KB、
animation、binding、material、a11y），且依赖 `std::string` / `shared_ptr` /
`unique_ptr` / 全局 `operator new`。GCC 16 在 `-ffreestanding` 下阻断
`<string>` `<vector>` `<cmath>`，内核没有全局 new/delete。

| 上游 | NexOS 替代 |
|---|---|
| `std::string` | `ktui::String`（SSO 96B，堆走 `kt_alloc`） |
| `std::function` | 上游 `core/fn.hpp` 的 `ktui::Fn<Sig>`（SBO 24B） |
| `shared_ptr<Widget>` | 裸指针 + 显式所有权；`RenderNode` 本来就是侵入式树 |
| `GestureRecognizer` | 不搬；NEX_EV_* 直接映射 `InputMessage` |
| `dwrite/coretext/pango` | `IFontEngine` → 内核 `ttf_render` |
| 动画 / 绑定 / a11y | 不搬；状态由 data 层持有 |

`PaintContext::draw_rect` 把 Fluent 颜色补一次 **linear→sRGB**（64 段 LUT，
避免引入 `powf`）——M-067 实测 KerneTile 实心图元输出线性光，不补会整体偏暗。

## 3. 本轮交付

- 8 控件全部有 data/style/logic 三段、链式 DSL、measure/paint/输入处理。
- 构建：两个 TU（`ktui_core.o` text 20.2KB + `ktui_glue.o` text 24KB），
  `check-k64` clean，`kernel64.bin` 3,104,128 / 3,145,728 B（余 81 扇区）。
- 布局微调：`.bss` 端点 `0x841950` 超旧 `HEAP_START=0x840000`，
  抬到 `0x844000` + `HEAP_SIZE=0xFBE000`（`HEAP_END` 仍 0x1800000），
  `linker64.ld` ASSERT 同步。SFS_LBA / KERNEL64_SECTORS 未动。
- 实机：`python3 tools/test_ktui.py build/os_v2.img` → **17 passed, 0 failed, PASS**。

## 4. 已知边界（别当成完整 UI 框架）

1. **未接线 winsrv**：桌面仍走 `gfx_draw.inc`；控件层目前只在 `ktui selftest` 里跑。
2. **文本是位置标记**：`ttf_render` 在 headless 自测里未 init，`IFontEngine::rasterize_utf8`
   返回 false；`draw_text` 只画半透明占用带。`ttf_render` 没有 alpha-mask 出口，
   真字形要等 present 阶段由桌面文本栈补。
3. **布局是简单流式**：`RenderStack` 顺序排布，上游 `flex_engine` 没搬。
4. **单线程**：`KT_THREAD_LOCAL → static`，不可跨核并发 `render()`。
5. **无动画 / 绑定 / a11y**；`draw_line` 用扁矩形近似，`draw_inset_shadow` 用四条边近似。

## 5. L7 合成器桥接层（M-069，已验）

上一轮列的"下一层"里，**前两条已完成**：

1. **`ttf_render.c` 新增 `ttf_raster_mask()`** —— 8bpp alpha-mask 出口，复用现有
   `ttf_glyph` / `ttf_advance` / LRU 缓存与严格裁剪。`NexosFontEngine::rasterize_utf8`
   不再是恒 false 的桩。
2. **`.attic64/ktui_compositor.cpp`（L7）** —— 把图元接进帧泵：

```
L5 widgets → RenderBox::paint_tree → PaintContext → 80B UiPrimitive
          → TileBinner → DirtyTracker → CpuTileRasterizer (16x16 脏瓦片)
          → RGBA8 → 0x00RRGGBB 合成（只写脏瓦片）→ TextRun 真字形覆盖
          → ktui_comp_overlay() → 桌面 backbuffer + dirty_add
```

关键设计：

- **字形暂走直写路径**：内核没有 R8 atlas 打包器，`IsGlyph` 图元用不了。
  `PaintContext::draw_text` 发一条 alpha=0.18 的占用带图元（让脏瓦片追踪发现
  文字区域变化），同时记一条 `TextRun`；L7 在瓦片合成后用 `ttf_render` 把真字形
  覆盖写进 surface，并清掉上一帧字形留下的像素。
- **surface 一律紧凑**（pitch == w, origin 0,0），贴到桌面的偏移由 `overlay()`
  负责 —— 否则 `ttf_render_set_surface` 不支持 pitch 会写错行。
- **单线程 + 弱符号 hook**：`gui_legacy.cpp::render_all()` 在 present 前通过
  weak `ktui_comp_overlay()` 调用；未挂 view 时完全 no-op，不碰现有桌面路径。

实机（`python3 tools/test_ktui_comp.py build/os_v2.img`）：

```
frame1 dirty tiles = 6       首帧只有 6/48 瓦片有图元
frame2 dirty tiles = 0       图元不变 → 零脏瓦片（核心收益）
frame3 dirty tiles = 2       一个 Checkbox 翻转 → 只重绘 2/48
KTUI-COMP selftest 6 passed, 0 failed → RESULT: PASS
```

shell 入口：`ktui comp-selftest` / `ktui comp-status` / `ktui comp-demo`。
`ktui comp-demo` 建一个 320x200 的 VStack(Label/Button/Checkbox/Toggle/Slider)
overlay view 贴在桌面右上角，每帧由 render_all 的 hook 推进。

体积：`ktui_compositor.o` text 25.4 KB + bss 3.8 KB；`kernel64.bin`
3,121,160 / 3,145,728 B（余 **47 扇区**）。SFS_LBA / HEAP_START 这次未动。

## 6. 仍待做

- **字形走 KerneTile `IsGlyph` atlas**：需要 R8 atlas 打包器 + UV 生成，
  那样文字也进脏瓦片路径，不再需要"清上一帧字形"的补丁。
- **输入路由**：`ktui comp-demo` 目前只展示不交互；要把 winsrv 的
  `NEX_EV_*` 转成 `InputMessage` 并做命中测试下沉。
- **桌面替换**：现在只是 overlay 叠在现有 `gfx_draw.inc` 桌面上，老的全屏
  重绘成本还在；真正解决 present 218–300ms 要把桌面主体也迁到这条路径。
- `flex_engine` 完整约束求解、animation / binding；a11y 长期跳过。
