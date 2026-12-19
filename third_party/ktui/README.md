# KTUI on NexOS — 分层说明

上游：[Laster-dev/KerneTile](https://github.com/Laster-dev/KerneTile) `KTUI/`（MIT）。
本目录只保留 **8 个控件所需的最小分层**，按 NexOS freestanding 约束重写上层实现。

## 分层（依赖只能自上而下）

```
L6  glue/        NexOS 接线：ttf_render 字体适配器、串口 selftest、shell 命令
L5  widgets/     8 个控件：Label / Button / VStack / HStack /
                 TextBox / Checkbox / ToggleSwitch / Slider
                 每个控件仍是 data / logic / style 三件套（放在同一个头里，
                 用 // ---- data|style|logic ---- 分段，与上游三个文件一一对应）
L4  theme/       Theme / ColorPalette / DesignTokens / StyleRegistry
    layout/      BoxConstraints（Flutter 约束模型）
L3  tree/        RenderNode（侵入式四指针树）+ RenderBox（layout/paint/hit/input）
    input/       InputMessage / InputMessageResult / HitTestResult
L2  paint/       PaintContext（只发 80B UiPrimitive）+ IFontEngine 适配器
L1  core/        Fn<Sig>（24B SBO，替 std::function）+ String（SSO）
    pal/         Vec2 / Rect / Color / EdgeInsets / FontWeight / 输入枚举
L0  kernetile/   math + cpu_rasterizer + tile_binner + dirty_tracker
                （third_party/kernetile/，M-067 已验）
```

## 为什么不全搬上游

上游 8 控件会拖进 30 个头（gesture_recognizer 67KB、keyboard_keys 51KB、
animation、binding、material、a11y），且强依赖 `std::string` / `shared_ptr` /
`unique_ptr` / C++20 异常与 RTTI。GCC 16 在 `-ffreestanding` 下直接阻断
`<string>` / `<vector>` / `<cmath>`，内核也没有全局 `operator new/delete`。

因此：

| 上游 | NexOS |
|---|---|
| `std::string` | `ktui::String`（SSO 96B，堆走 `kt_alloc`） |
| `std::function` | `ktui::Fn<Sig>`（上游 `core/fn.hpp`，24B SBO） |
| `std::shared_ptr<Widget>` | 裸指针 + 显式 `destroy()`，所有权归调用方 |
| `GestureRecognizer` | 不搬；直接把 NEX_EV_* 映射成 InputMessage |
| `FontResolver` / dwrite / coretext | `IFontEngine` 适配器 → 内核 `ttf_render` |
| 动画 / 绑定 / a11y | 不搬；控件状态直接由 data 层持有 |

## 目录说明（重要）

- **参与编译**：只有 `include/ktui/**`、`include/ktui.h`、`src/ktui_core.cpp`（21 个文件）。
- **上游参考副本**：顶层 `core/ layout/ pal/ presentation/ theme/ tree/ widgets/` 是
  `tools/fetch_ktui.sh` 原样拉下来的上游源码，**不参与编译**，只用于对照
  data/logic/style 三件套的语义与 Fluent 配色。别改它们，改 `include/ktui/**`。

## 三条硬约束

1. **单线程**：`render()` 不可跨核并发（`KT_THREAD_LOCAL → static`，见 M-067）。
2. **颜色空间**：KerneTile 实心图元输出**线性光**，NexOS 帧缓冲按 sRGB 显示，
   `PaintContext` 必须补一次 linear→sRGB（上游不做）。
3. **文本**：`IFontEngine` 未接上时 `draw_text` 退化为空心框，控件仍可用于布局自测。

## L7 合成器桥接（M-069）

- `.attic64/ktui_compositor.cpp` 是 L7：图元 → 脏瓦片 → 0x00RRGGBB surface。
  上游 `PaintContext` 产出的 `UiPrimitive` 经 TileBinner/DirtyTracker/CpuTileRasterizer
  只重绘变化瓦片（`frame2 dirty tiles = 0` 已实机验证）。
- 字形暂不进 `IsGlyph` atlas（内核没有 R8 打包器）：`ttf_render.c` 新增
  `ttf_raster_mask()`，`TextRun` 记录文本，L7 合成阶段用 `ttf_render` 直接写
  真字形到 surface。surface 必须紧凑（pitch == w）。
- `gui_legacy.cpp::render_all()` 通过 weak `ktui_comp_overlay()` 接入帧泵；
  未挂 view 时 no-op。`ktui comp-demo` 可挂一个右上角 320x200 演示 view。
- 验收 `tools/test_ktui_comp.py`：6/6 PASS。源码细节见 `docs/KTUI_LAYERS.md` §5。
