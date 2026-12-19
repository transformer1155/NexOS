# KerneTile 移植补丁记录（M-067，M-072 增补）

上游：<https://github.com/Laster-dev/KerneTile>（MIT，见 `LICENSE`）
拉取脚本：`tools/fetch_kernetile.sh`
补丁脚本：`tools/patch_kernetile.py`（`--check` 只报告命中数，不写入）

## 只搬了什么

从 `core/` 里取了 **纯 CPU 路径**，其余全部丢弃：

| 取用 | 丢弃 |
|---|---|
| `src/cpu/cpu_rasterizer.cpp`（3135 行） | `src/compute/*`（D3D9/11/12、Vulkan、Metal、WebGPU） |
| `src/tile/tile_binner.cpp` | `src/text/*`（dwrite / coretext / pango / web / android） |
| `src/tile/dirty_tracker.cpp` | `src/hal/d3d12/*` |
| `src/fx/clip_stack.cpp` | `KTUI/`（4.53 MB，45 个控件 + 布局引擎） |
| `src/fx/dual_kawase_blur.cpp` | `shaders/*`（HLSL / Metal / WGSL） |
| `include/kernetile/{core,tile,fx,atlas,math,text}/*` | |

原因：NexOS 没有 GPU 驱动，也没有完整 C++20 STL / 异常 / `std::function`。
文本走内核已有的 FreeType + HarfBuzz（`KERNEL64_LIBS`）。

## 自写垫片（`shim/`，非上游代码）

GCC 16 的 libstdc++ 在 `-ffreestanding` 下用 `bits/requires_hosted.h` 硬阻断
`<vector>` / `<cmath>` / `<mutex>` / `<thread>` / `<condition_variable>`。
实测（`tools/probe_std_headers.sh`）：`<algorithm>` `<array>` `<span>`
`<optional>` `<atomic>` `<memory>` `<cstring>` `<cstdio>` `<type_traits>`
`<utility>` `<limits>` 等**在 freestanding 下全部可用**，所以只补了两个头：

- `shim/vector` —— 最小 `std::vector`（构造/赋值/容量/访问/迭代/修改，
  1.5x 扩容，POD 走 `memcpy` 快路径）。**故意不提供 `assign(It, It)`**：
  无约束模板会被 `assign(n, value)` 抢先匹配，报 `invalid type argument of unary '*'`。
- `shim/cmath` —— 零 libm 符号依赖。`floor/ceil/round/lround` 走整数截断
  （SSE2 基线下 `__builtin_floorf` 会退化成 libm 调用）；`sqrt` 走 `sqrtss`；
  `pow/exp/cbrt` 用 log2/exp2 多项式（float ~1e-4，double ~4e-5）。
- `shim/kt_alloc.cpp` —— 接内核 `kmalloc`/`kfree`，**强制 16 字节对齐**
  （见下方"踩过的坑"），外加 `__cxa_atexit` / `__dso_handle` /
  `__cxa_pure_virtual` / `__cxa_guard_*` 桩。
- `shim/nexos_kt_prelude.h` —— `-include` 强制注入，定义 `KT_THREAD_LOCAL`
  与 `<emmintrin.h>` 需要的 `malloc`/`free` 声明。

## 对上游源码的 3 处补丁

全部由 `tools/patch_kernetile.py` 机械施加，可重跑。

### P1 —— 线程池 guard（3 处）

```diff
-#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
+#if (!defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)) \
+    && !defined(NEXOS_KT_NO_THREADS)
```
以及 `render()` 内两处：
```diff
-#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
+#if (defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)) \
+    || defined(NEXOS_KT_NO_THREADS)
```

上游本来就为 WASM 单线程准备了串行回退分支，这里只是让它在 NexOS 上也生效。
编译时加 `-DNEXOS_KT_NO_THREADS=1`，整条 `CpuTileThreadPool`（含
`std::thread`/`std::mutex`/`std::condition_variable` 成员）被完全剔除。

**代价**：失去 KerneTile 的多线程 Work Stealing 瓦片调度。

### P2 —— 线程相关 include（1 处）

```diff
+#if !defined(NEXOS_KT_NO_THREADS)
 #include <condition_variable>
 #include <mutex>
 #include <thread>
+#endif
```

### P3 —— `thread_local` → `KT_THREAD_LOCAL`（13 处）

```diff
-thread_local std::vector<uint8_t> tl_dirty_mask;
+KT_THREAD_LOCAL std::vector<uint8_t> tl_dirty_mask;
```

`KT_THREAD_LOCAL` 在 `NEXOS_KT_NO_THREADS` 下展开为 `static`。
理由：内核没有建立 TLS（`%fs` 基址未初始化），`thread_local` 会访问未初始化的
段寄存器。串行执行时 `static` 与 `thread_local` 语义等价。

**代价**：`render()` **不可在多个 CPU 上并发调用**，否则这些 scratch 缓冲
互相踩。接线进 winsrv 时必须由合成器单线程持有。

## 踩过的坑

### 16 字节对齐（#GP，首次实机自测崩在这里）

`kernetile::core::UiPrimitive` / `ClipRect` 都是 `alignas(16)`。最初
`kt_alloc` 直接返回 `kmalloc`（只保证 8 字节对齐），编译器对 vector 元素生成的

```asm
movaps %xmm1, 0x10(%rbx)
```

在 8 对齐目标上触发 **#GP（vec=13）**，`kt selftest` 崩在第一个 `make_rect()`。
`std::allocator` 在 x86-64 上承诺的是 `alignof(max_align_t) == 16`，垫片必须
按同样契约实现（多申请 32 字节，返回 16 对齐地址，原始指针存在 `[aligned-8]`）。

### 输出是线性光，不是 sRGB

实测：50% 白压黑底得到 `128,128,128`，而不是 sRGB 编码后的 ~188。
**实心图元路径不做 linear→sRGB 编码**（`enable_font_gamma` 只管字形）。
NexOS 帧缓冲按 sRGB 显示，接线时必须自己补一次编码，否则整个桌面会偏暗。

### 静态 LUT 的 `__cxa_atexit`

`cpu_rasterizer.cpp` / `dual_kawase_blur.cpp` 有函数内静态局部
（`ColorSpaceLuts` / `FastGlyphLuts` / `CtGamma18Luts`）。`__cxa_guard_*`
已用 `-fno-threadsafe-statics` 消除，但 `__cxa_atexit` 仍需桩。
内核永不退出，析构永不执行，桩返回 0 且故意不保存回调。

### `sqrtf` 残留

`__builtin_sqrtf` 在默认 `-fmath-errno` 下仍会生成 `sqrtf` 外部调用。
加 `-fno-math-errno` 后落到 `sqrtss`，未定义符号表里不再有 `sqrtf`。

## 构建标志（`Makefile` 的 `KT64FLAGS`）

在 `HW64FLAGS`（= `CXX64FLAGS -O2`）基础上追加：

```
-DNEXOS_KT_NO_THREADS=1 -DNDEBUG
-fno-threadsafe-statics -fno-math-errno
-Ithird_party/kernetile/shim      # 必须排在系统头之前
-Ithird_party/kernetile/include
-include third_party/kernetile/shim/nexos_kt_prelude.h
```

## 体积

| 对象 | text | bss |
|---|---|---|
| `kt_cpu_rasterizer.o` | 93,955 | 6,664 |
| `kt_dual_kawase_blur.o` | 15,981 | 72 |
| `kt_glue.o` | 8,110 | 20 |
| `kt_tile_binner.o` | 6,209 | 0 |
| `kt_dirty_tracker.o` | 2,273 | 0 |
| `kt_clip_stack.o` | 1,450 | 0 |
| `kt_alloc.o` | 713 | 8 |
| **合计** | **~128.7 KiB** | **~6.8 KiB** |

这直接导致了三处布局扩容：

1. `SFS_LBA` 7808 → 8320（窗口 5760 → 6272 扇区）
2. `LINUX_SFS_LBA` 25728 → 27136（SFS 槽位被吃掉 512 扇区）
3. `HEAP_START` 0x820000 → 0x840000 + `HEAP_SIZE` 0xFE0000 → 0xFC0000
   （实测 `__bss_end = 0x8313B0`，超旧值 70,576 B）

## 验证

```
python3 tools/test_kernetile.py build/os_v2.img
```

QEMU headless 启动 → 登录 → `kt status` / `kt selftest`。
9 条 check 全过，其中最关键的两条：

- `frame2 dirty tiles = 0` —— 图元不变时零脏瓦片（**移植的核心收益**）
- `frame3 dirty tiles = 6 (of 16)` —— 1px 移动只重绘 6/16 瓦片

另有 `px(17,17) = 255,0,0` 证明四角圆角走的是真 SDF 而非直角。

## M-072 增补：atlas 头的取用（字形 IsGlyph 路径）

`include/kernetile/atlas/` 三个头自 M-067 起就 vendored 但从未被编译。M-072
把字形接进 `IsGlyph` 脏瓦片路径时按"优先移植"原则取用：

- **`atlas_types.hpp` + `shelf_packer.hpp`：原样 include，零 diff。**
  `ShelfAtlasPacker`（Best-Height-Fit shelf）在 `-Ithird_party/kernetile/shim`
  垫片下直接可用（`<optional>`/`<algorithm>` freestanding 可用，`<vector>`
  走 shim）。它被嵌入 `ktui_compositor.cpp` 的字形图集管理器——但最终打包
  用的是 `font_atlas.hpp` 里等价的定长 shelf 实现，见下。
- **`dynamic_atlas.hpp`：未采用**。原因有二：(1) 它的像素缓冲是
  `std::vector<uint8_t>`，grow 失败走 shim 的 `kt_oom()` **停机**语义——
  内核渲染路径对一个 128 KiB 的图集不能接受停机，改走 `kt_alloc` 返回
  nullptr 的优雅降级（图集分配失败 → draw_text 退回半透明占用带）；
  (2) 它的增量脏矩形列表是 GPU 纹理上传用的，CPU 光栅器直读内存用不上。
  它的 **1px 防渗色边距 + 边框置零**约定被保留（`font_atlas.hpp` 的
  `kPad`）。

### 与上游 DynamicAtlas 的布局差异（`third_party/ktui/include/ktui/paint/font_atlas.hpp`）

| 上游 DynamicAtlas | NexOS font_atlas |
|---|---|
| `std::vector<Shelf>` 货架 | 定长数组推进（512x256 图集最多 ~96 排） |
| `std::vector<uint8_t>` 像素（kt_oom 停机） | `kt_alloc` 一次分配，失败 nullptr 降级 |
| 分配失败置 `m_overflowed` 由调用方 reset | 图集/槽表满 → 拒绝新 key → 占用带兜底 |
| 槽位可被调用方 reset 后重用 | **槽矩形终身固定**（见下） |
| `AtlasRegion` 16-bit 定点 UV | 同一套 16-bit 定点（`u*65535+0.5`） |

**槽矩形终身固定**是 NexOS 侧的硬约束：DirtyTracker 对 80B 图元整哈希，
`atlas_u0..v1` 逐帧不变才拿得到零脏瓦片。上游 reset-重分配模型会移动槽位
→ 图元变 → 静止帧也全脏。因此不做 LRU 逐出/搬移，key（FNV-1a 64 of
text^px）→ 槽号 → 矩形三段映射全静态；图集满时拒绝新 key，draw_text 退回
占用带（512x256 ≈ 数百个 UI 字符串槽位，实机不触发）。

### 顺带修掉的组合器 blit 两处语义错（`.attic64/ktui_compositor.cpp`）

1. **预乘当 straight 用**：RGBA8 缓冲是预乘（`tile_r = color*cov`），旧 blit
   直接按 straight 混合 → 半透明有效 alpha 被平方（0.18 带实际 0.032）、
   字形 AA 边缘偏暗。现在先反预乘再混合。
2. **脏瓦片叠写**：脏瓦片 RGBA 是整瓦片从零重算的完整内容（本层无
   IsBackdropFilter，`load_from_dst` 恒 false），旧 blit 把它往上一帧的
   surface 像素上叠 → 同一瓦片每重绘一次墨水浓一档（自测抓到 8→12→14）。
   现在统一与 `v.bg` 混合（a==0 直接写 bg 语义不变）。

验证：`python3 tools/test_ktui_atlas.py build/os_v2.img`（M-072 验收，含
打包/UV/脏瓦片模型/像素等价/无残影五组断言），KTUI 全层回归不破。
