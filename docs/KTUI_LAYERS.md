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

| 上游                      | NexOS 替代                                    |
| ----------------------- | ------------------------------------------- |
| `std::string`           | `ktui::String`（SSO 96B，堆走 `kt_alloc`）       |
| `std::function`         | 上游 `core/fn.hpp` 的 `ktui::Fn<Sig>`（SBO 24B） |
| `shared_ptr<Widget>`    | 裸指针 + 显式所有权；`RenderNode` 本来就是侵入式树           |
| `GestureRecognizer`     | 不搬；NEX_EV\_* 直接映射 `InputMessage`            |
| `dwrite/coretext/pango` | `IFontEngine` → 内核 `ttf_render`             |
| 动画 / 绑定 / a11y          | 不搬；状态由 data 层持有                             |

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
- **桌面替换**：现在只是 overlay 叠在现有 `gfx_draw.inc` 桌面上，老的全屏  
  重绘成本还在；真正解决 present 218–300ms 要把桌面主体也迁到这条路径。
- `flex_engine` 完整约束求解、animation / binding；a11y 长期跳过。

## 7. L8 输入路由层（M-070，已验）

`.attic64/ktui_input.cpp` 把 winsrv 输入下沉到控件树：

```
gui_legacy (真实指针/键盘) / pkgs click|key (headless 测试门)
        -> winsrv_motion / winsrv_mouse_button / winsrv_key
        -> L8: overlay 矩形 -> view 局部 -> RenderBox::hit_test
        -> InputMessage(PointerDown/Up/Move, KeyDown, Focus*)
        -> 控件 logic 改状态 -> 脏位 -> L7 只重绘脏瓦片
```

关键设计：

- **焦点与捕获**：按键只发给焦点控件，且只有 `Handled` 才吞掉（否则退回  
  shell 热键）。`RenderBox` 新增 `wants_pointer_capture()` / `cancel_pointer()`：  
  只有 Slider 拿捕获，松手在 overlay 外也送达；Button 用 `cancel_pointer()`  
  清按下态，避免在树外松手误触发点击。
- **同控件按下/抬起不能取消**：`PointerUp` 前若目标未变，必须保留 `pressed`  
  标志，否则 Button 的 click 永远看不到按下态（自测抓到过这个 bug）。
- **内核不跑 C++ 全局构造函数**：demo 控件必须放函数内 `static`，首次调用  
  才构造；全局对象只零初始化，后续 `create_render_node()` 会踩坏 vptr #GP。
- **状态读取方向**：`sync()` 是 Widget→RenderNode 单向拷贝，输入后的文本/值  
  只在 RenderNode 上；`ktui input-status` 必须读 RenderNode，不能读 Widget。  
  |  |  |  |  |  
  | --- | --- | --- | --- |
- **测试门**：`ktui input-[selftest|status|demo|unbind]`；`input-demo` 把  
  240x260 控件树绑到 (100,100)，让 `pkgs click/key` 在 headless 下走真实  
  winsrv 入口。`pkgs` 的回显走文本终端，不进 COM1，验收用路由计数断言。

实机（`python3 tools/test_ktui_input.py build/os_v2.img`）：

```
[KTUI-INPUT] selftest 12 passed, 0 failed
[KTUI-INPUT] attached=1 routes=8 moves=0 keys=1 capture=0 focus=1
[KTUI-INPUT] demo: clicks=1 checkbox=1 toggle=1 slider=0 text=A
RESULT: PASS
```

`make check-k64` clean；KTUI L5 17/17、L7 6/6 回归 PASS。体积：`kernel64.bin`  
约 3.143 MB / 3,145,728 B（**余量只剩个位数扇区**；外部会话还在改 `user64.cpp`，  
具体数字会漂，继续加东西前先推 SFS_LBA）。

**边界（诚实）：** 仅绑定/命中的 overlay 视图可交互；点击窗口外的 widget 不  
接收事件；右键仍归 winsrv 菜单；没有手势识别、a11y、动画。桌面主体仍是  
`gfx_draw.inc` 全屏重绘，L8 没有解决 present 218–300ms 的老问题。

## 8. L9 桌面主体渲染树（M-071，已验）

`.attic64/ktui_desktop.cpp` 把"桌面背景三段渐变 + 任务栏底板 + 4 个任务栏按钮
+ 2 个桌面图标"做成全屏 `RenderBox` 树，交给 L7 合成器按 16×16 脏瓦片写回
backbuffer；L8 的 `overlay_rect/root` 在桌面绑定后自动返回全屏矩形与桌面树根，
所以点击任务栏按钮直接走控件树，无需额外接线。

```
DesktopRoot(paint: 背景/任务栏)  +  Button×4 / Checkbox×2（绝对定位）
    -> L7 TileBinner/DirtyTracker/CpuTileRasterizer
    -> desktop_blit(): 只把脏瓦片从 surface 贴到 backbuffer，返回脏区 bbox
    -> render_all 的 present hook 只 dirty_add 该 bbox
```

先决扩容（**三处必须同步**）：`SFS_LBA 8320→8448`、`KERNEL64_SECTORS 6272→6400`、
`LINUX_SFS_LBA 27136→27264`、`tools/make_gpt_uefi.py` 同步；真正的瓶颈是 blit
目标上限 `K64_STAGING_ADDR - 0x100000`，抬 `0x400000→0x500000` 后 `K64 fit`
从 3 扇区变成 222 扇区；`HEAP_START 0x844000→0x854000`、`HEAP_SIZE→0xFAC000`
与 `linker64.ld ASSERT` 同步（HEAP_END 仍钉在 0x1800000）。

实机（`python3 tools/test_ktui_desktop.py build/os_v2.img`）：
```
frame1 dirty = 3072 (64×48 全屏)   frame2 dirty = 0
frame3 dirty = 2   (一个 Checkbox 翻转)
blit tiles = 2 bbox=0,0 16x32；脏区外 0xCCCCCCCC 哨兵完全未触碰
[KTUI-DESKTOP] selftest 11 passed, 0 failed → RESULT: PASS
```
`make check-k64` clean；KerneTile 9/9、L5 17/17、L7 6/6、L8 12/12 回归 PASS。
shell：`ktui desktop-[selftest|status|demo]`。

**边界（诚实）：** 这是"桌面主体可走脏瓦片路径"的可测基础，不是桌面替换：
窗口层、软光标、C# shell 仍走 `gfx_draw.inc`；`desktop-demo` 默认未绑定，
真机启动仍是老桌面；真字形仍走 L7 直写（无 R8 atlas）；没有动画/a11y。
