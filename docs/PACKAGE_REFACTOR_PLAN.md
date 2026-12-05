# NexOS 全包化重构方案（应用 + 桌面）

> 状态：**方案稿，等待拍板**（未开始改代码）
> 目标：把「桌面」和「所有应用」都变成可安装/可卸载/可替换的**包**，删除现有单体 GUI 与内建应用抽屉代码。
> 原则：先立 ABI 和包格式，再迁移，最后删；不做一次性大爆炸。

---

## 1. 现状盘点（为什么这是大工程）

| 项 | 现状 | 影响 |
|---|---|---|
| 桌面 + 窗口管理 | `src/gui/gui_legacy.cpp`，**12,271 行 / 590 KB 目标文件** | WM、任务栏、开始菜单、主题、登录、8 个应用抽屉全在这一个文件里 |
| 内建应用 | `APP_*` 枚举约 26 项，`draw_control_panel` / `draw_file_explorer` 等原生抽屉 | 应用与桌面强耦合，无法单独安装/卸载 |
| 托管应用 | 8 个 `.mex`（About/Controls/Demo/Editor/Explorer/Monitor/Motion/Settings），合计 **684 KB** | 已有 MiniCLR 运行时和 `NexOS.Forms`，但启动入口仍由内核硬编码 |
| 包管理 | `pkgmgr.h/.cpp`（506 行）+ `tools/pkg_pack.py`（`.nxpkg` v2） | 有清单/能力/依赖/签名字段，但**没有真正以包为单位启动应用**；安装后不驱动桌面 |
| 插件 | `plugin_core`：无锁路由、句柄代际、未签名沙箱、能力位、热拔插 | 已是可复用的底座，但主要面向驱动/服务，不是 UI 应用 |
| 容量 | `kernel64.bin` 2,700,720 B / 窗口 2,883,584 B（**仅 357 扇区余量**）；SFS **仅 301 KiB 余量** | 不能简单「再加一层」；必须边迁边删 |
| 字体 | FreeType + HarfBuzz 已进内核并驱动 GUI | 字体作为基础服务保留，不包化 |

结论：**这不是「把现有代码包一层」，而是要把 GUI 运行时拆成「内核显示服务 + 桌面壳包 + 应用包」三层**，然后逐块删掉旧实现。

---

## 2. 目标架构

### 2.1 分层

```
┌──────────────────────────────────────────────────────────────┐
│  应用包 (apps/*)       managed(.mex) 或 native(.drv)         │
│  explorer / editor / terminal / calculator / monitor / ...   │
├──────────────────────────────────────────────────────────────┤
│  桌面壳包 (base/shell)  任务栏、开始菜单、壁纸、图标、登录     │
│  设置守护 (base/settings)  主题/外观/输入法                   │
│  包服务 (base/pkgservice)  安装/卸载/依赖/签名/启动            │
├──────────────────────────────────────────────────────────────┤
│  内核基础服务（不可包化，保持极小）                            │
│  内存/调度/中断/块设备/文件系统/网络/音频/字体                │
│  显示服务：surface 分配、窗口 z-order、damage 合成、输入路由  │
│  ABI v1：win/surface/event/fs/net/audio/pkg + MiniCLR 宿主    │
└──────────────────────────────────────────────────────────────┘
```

**关键取舍：**

- **窗口合成器留在内核**（约 2–3 千行），因为要直接访问 framebuffer、要稳定的 60 Hz 合成和输入优先级；把它做成包会引入一次 IPC 往返和额外拷贝。
- **桌面壳（任务栏/开始/壁纸/图标/登录）做成 `base/shell` 包**。这是「桌面变成包」的落点，也是删除 `gui_legacy.cpp` 的主体。
- **应用全部做成包**：默认托管（复用 MiniCLR + `NexOS.Forms`），重负载应用允许 native 包。
- **pkgservice 先留在内核引导阶段，第二阶段再独立成包**：v1 保证能启动，不为了「纯」而卡住进度。

### 2.2 包类型

| 类型 | 载体 | 运行方式 | 典型包 |
|---|---|---|---|
| `managed` | `app.mex` | MiniCLR 槽位，`NexOS.Forms` ABI | 计算器、编辑器、监视器、关于 |
| `native` | `native/*.drv`（ELF64 REL） | `plugin_core` 沙箱 + 能力位 | 桌面壳、浏览器、视频播放 |
| `service` | 同 native，无窗口 | 常驻服务，受配额/看门狗约束 | pkgservice、设置守护、通知 |

### 2.3 包格式：复用 `.nexbundle` v1（强制签名）

**不再新增第三种格式。** 仓库已有：

- `.nexpack`（单应用 ZIP-STORE，`tools/image/nexpack.py`）——保留为兼容格式；
- `.nexbundle`（多插件 ZIP，`tools/image/nexbundle.py`，含 Ed25519、树哈希、能力校验）——**本方案的唯一分发格式**；
- 内核 `pkgmgr` 的 `NEXPKG` 二进制头——P4 只加 `.nexbundle` 适配，不另立格式。

每个应用/壳在 `packages/<id>/manifest.json` 里声明启动所需字段（在 `.nexbundle` 现有字段上扩展）：

```json
{
  "schema_version": 1,
  "bundle_id": "nexos.app.explorer",
  "name": "文件管理器",
  "version": "1.0.0",
  "abi": 1,
  "runtime": "managed",              // managed | native | service
  "entry": "plugins/explorer/app.mex",
  "provides": ["app.explorer"],
  "requires": [{ "id": "nexos.base.shell", "range": ">=1.0" }],
  "capabilities": ["GUI_WINDOW", "FS_READ", "FS_LIST"],
  "window": { "max": 4, "default": [900, 560] },
  "desktop": {
    "categories": ["Utility"],
    "icon": "icon.png",
    "mime": ["inode/directory"]
  },
  "sandbox": { "heap_mb": 8, "network": false, "address_space": "process" },
  "signature": { "alg": "ed25519", "key_id": "nexos-dev-2026", "sig": "…" }
}
```

**签名是强制的**：`bundle_id + version + tree_hash` 由 Ed25519 覆盖；内核/加载器只接受已验证的包，开发包也必须用开发私钥签，不存在 `--unsigned` 开关。

### 2.4 启动与运行流程（进程模型）

```
内核启动
  → 挂载 SFS，读 /packages/index.json
  → 逐包校验 Ed25519 签名 + 树哈希，建立 registry（拒绝即不注册）
  → fork 出独立地址空间的 ring-3 进程，加载 base.shell（托管 .mex）
  → shell 通过 pkg.list() 拿桌面条目，pkg.launch(id) 为每个应用 spawn 独立进程
  → 应用向显示服务注册窗口：surface = 进程共享内存，合成器读它做 z-order/damage
  → 事件经内核 ev 队列按窗口投递到各进程
  → 安装/卸载包 → registry 变更事件 → shell 热更新图标（无需重启）
  → 任一进程崩溃：回收其地址空间/表面，shell 与内核不受影响
```

**依赖：** 进程/地址空间原语 = Stage 22 ring3 隔离加固（`orchestrator` 在建，见 §10 协作边界）。P1 之前必须就绪：per-process PML4、`int 0x80` 系统调用门、ring-3 ELF/flat 载入、进程销毁回收。

### 2.5 ABI v1（必须一次定稳，进程 + 共享内存 + IPC）

包运行在独立地址空间，ABI 是**系统调用表**，不是进程内函数表：

```c
#define NEX_ABI_VERSION 1

// 进程（D-07：每包一个 ring-3 进程；编号段 0x0100 起，M-017 约定）
// spawn 返回 space 句柄（内核 space 表索引），CR3 永不跨 ABI（M-018）。
i64 sys_process_spawn(const char* bundle_id, uint32_t flags);   // -> space handle
i64 sys_process_exit(int code) __attribute__((noreturn));
i64 sys_process_id(void);                                       // -> own space handle

// 内存：与内核/其它进程共享的缓冲区（表面、IPC 大块）
i64 sys_shm_alloc(uint32_t size, uint32_t flags);               // -> handle
i64 sys_shm_map(i64 handle, uint64_t vaddr, uint32_t flags);
i64 sys_shm_free(i64 handle);

// 窗口与表面（surface 指向 shm）
Win  sys_win_create(uint32_t flags, const char* title, int w, int h);
void sys_win_destroy(Win);
Surf sys_surface_attach(Win, i64 shm, uint32_t stride, uint32_t fmt);
void sys_surface_commit(Win, const Rect* damage, int n);

// 事件
i64  sys_ev_poll(Ev* out, int max, i64 timeout_ms);

// 能力门控服务
i64  sys_fs_open/read/write/list/stat(...);
i64  sys_net_socket/connect/send/recv(...);
i64  sys_audio_play(...);

// 包服务
i64  sys_pkg_list(PkgInfo* out, int max);
i64  sys_pkg_launch(const char* bundle_id);
i64  sys_pkg_events(PkgEvent* out, int max);
```

- 通道：复用现有 `int 0x80` → `sys64_entry` 门（Stage 22），参数用寄存器 + 用户态结构体指针，**编号表在 `include/nexos/abi_v1.h` 单点维护**（核心号以 `user64.cpp` 为权威，包段 0x0100 起为 PROPOSAL，由 Stage 22 落地后转 ADOPTED）；
- 托管侧：`NexOS.Forms`/`Gfx` 作为 **UI ABI v1**，底座是上面这套 syscall；旧 `osapi` 的 35 个 icall 收敛进来；
- 两个 ring-3 进程之间不共享内存，除非双方都有 `IPC_SHM` 能力且经内核授权配对。

### 2.6 能力、沙箱、签名

- 清单能力位直接映射 `plugin_core` 的 `PC_CAP_*`；
- **签名强制（D-09）**：Ed25519 覆盖 `bundle_id + version + 树哈希`；内核/加载器只接受验证通过的包，开发包也用开发私钥签，**没有 `--unsigned` 开关**；
- 每包配额：地址空间上限、堆、窗口数、并发调用数、CPU 时间片；
- 包崩溃 = 回收自己的地址空间/表面/句柄，shell 与内核不受影响；
- 未持 `GUI_WINDOW` 能力的进程拿不到表面；未持 `FS_READ` 的 `open` 直接 `EPERM`。

---

## 3. 迁移策略

**原则：并行存在、逐项切换、每删一块都可回滚。**

1. 新增 `packages/` 树和 `PACKAGE_MODE` 构建开关；旧 GUI 继续可用。
2. 先做「显示服务 + 壳包 + 一个示例应用包」，跑通启动链。
3. 每迁移一个应用：新旧两条路径同时存在，用启动参数切换；截图/功能对比通过后，删旧抽屉。
4. 全部应用迁移完，删除 `gui_legacy.cpp` 及旧原生抽屉/内建枚举。
5. 最后删除兼容层、旧资源、旧构建规则和 `.drv` 兼容代码。

不搞「一次性删光再修」，避免长时间不可启动。

---

## 4. 分阶段工作包（P0–P7）

> 估算按 1 名熟悉本仓库的工程师，单位：人周；可并行压缩。

### P0 · 基线与规范（1 周）

> **交付记录（2026-12-05）：** 以下已落盘并通过自检 ——
> - ABI v1 草案：`include/nexos/abi_v1.h`（编号表+结构体，标注**待 Stage 22 审定**，见 M-014）
> - 包树骨架：`packages/`（schema + index + base/shell、base/pkgservice、base/settings、apps/hello）
> - 清单校验器：`tools/pkg/lint_manifests.py`（0 error / 8 expected warning）
> - 基线采集：`tools/pkg/baseline_capture.sh` → `build/pkg_baseline_20261205_113731.txt`
> - 决策落档：本文件 §8/§9；频道 D-06..D-10
> - **暂缓**：`Makefile` 的 `PACKAGE_MODE` 目标（等 M-014 构建槽位协调，ring3 会话正在占用 `BADPTR64_BLOBS`）
> - 协作边界：见 §8（与 Stage 22 ring3）
- 冻结现状基线：启动耗时、FPS、内存、镜像容量、截图、8 个应用功能矩阵。
- 写死 ABI v1 草案、`.nxpkg` v3 草案、能力/配额表。
- 建立自动化：`make play PACKAGE_MODE=1`、串口断言、截图对比。
- **验收**：基线报告 + ABI 文档 + 空壳 `PACKAGE_MODE` 构建通过（行为与旧版一致）。

### P1 · 显示服务与 native 包装载（2–3 周）

> **P1a 交付记录（2026-12-05）：** 包执行层已真机跑通 ——
> - `src/pkg/pkgexec.{h,cpp}`：SFS 注册表（`packages.man` ← manifest 树生成）+ 同步生命周期 + 0x0100 号段处理器（`PKG_LIST` 可用，win/surface/ev 留给 P1b）
> - shell 命令 `pkgs list | pkgs run <id>`；`nexos.app.hello` 经注册表启动、在 ring3 跑完干净退出（`PKGEXEC TEST PASS`，rc=0x42）
> - 容量：kernel64.bin 2,713,072 B（333 spare sectors）；`k64 undefined: 0`
> - 待 Stage 22：`sys64_dispatch` 挂接 0x0100 段（3 行）、导出 `user64_run_blob`（拿真实 rc）——频道 M-021
- 从 `gui_legacy.cpp` 抽出：surface 分配、窗口 z-order、damage 合成、输入队列、裁剪。
- 建立 `win/surface/event` C ABI；实现 `hello` native 包（画一个窗口 + 响应按键）。
- `plugin_core` 接入窗口能力位 `GUI_WINDOW`；未签名包不能拿 framebuffer。
- **验收**：`hello.nxpkg` 从 SFS 安装并热启动；旧 GUI 同时可跑；崩溃不拖垮内核。

### P2 · 桌面壳包（2–3 周）
- 新 `base/shell` 包：壁纸、桌面图标、任务栏、开始菜单、窗口装饰、焦点、通知、登录/锁屏。
- 壳包通过 `pkg.list()` 生成图标；通过 `pkg.launch()` 启动应用。
- 与旧 GUI 做逐像素/交互对照（默认壁纸、图标网格、开始菜单、右键菜单）。
- **验收**：`PACKAGE_MODE=1` 下不再调用 `gui_legacy` 的桌面入口；截图差异在阈值内；FPS ≥ 现状（10–15）。

### P3 · 应用包化（3–4 周，可与 P2 并行）
- 定稿托管包 ABI（`.mex` 入口 + UI ABI v1），把现有 8 个 C# 应用迁到 `packages/apps/*`。
- 原生抽屉改为包：计算器、文件管理器、终端等按收益选择 managed/native。
- 删除 `APP_*` 硬编码枚举与 `render_all` 分发；启动全部走 registry。
- **验收**：功能矩阵全绿；安装/卸载后开始菜单即时增删；无 `APP_` 硬编码。

### P4 · 包服务（2 周）
- `.nxpkg` v3 安装/卸载/依赖解析/签名校验/回滚；安装数据库落 SFS。
- `pkgservice` 从内核引导逻辑中独立出来（base 包），内核只保留最小 registry 读取。
- 仓库索引（本地/HTTP）、版本比较、冲突处理。
- **验收**：`pkg install/remove/list/verify` 全流程；坏包/坏签名/缺依赖被拒绝且系统不崩；热卸载旧句柄返回 `ERR_STALE`。

### P5 · 删除旧代码（1–2 周）
按第 5 节清单逐项删除，每项单独提交并跑回归。**这是「把之前写的全部删掉」的正式阶段。**

### P6 · 硬化与发布（1–2 周）
- 包 fuzz（畸形 manifest/ELF/mex）、越权、配额耗尽、崩溃重启、热插拔。
- 容量回归（`check_k64_fit.sh`、SFS fit）、启动时间、FPS。
- 文档：包开发指南、ABI 参考、签名/发布流程。

### P7 · 收尾（0.5 周）
- 删除兼容开关、旧镜像布局、旧 Makefile 规则。
- 更新 `docs/AGENT_CHANNEL.md` 与验收基线。

**总计：约 11–16 人周**（单人串行）；P2/P3 可并行压到 9–12 周。

---

## 5. 删除清单（按顺序）

> 每一项都以「对应包通过验收」为前置条件；不在 P5 之前删。

1. `src/gui/gui_legacy.cpp`（12,271 行）：WM、任务栏、开始菜单、主题、登录、全部原生应用抽屉。
2. `src/gui/gfx_draw.inc` / `gfx_graphics.inc` 中的控件级绘制（保留底层 blit/光栅到 `src/gfx/`）。
3. `APP_*` 枚举、`render_all`/`launch_app` 中的内建分发、桌面图标硬编码表。
4. `plugins/app_*.cpp`（原生应用 facade，若已被包取代）。
5. `.attic64/kernel64.cpp` 中 GUI 引导、`gui_init` 调用、`APP_` 分发相关段（**只删 GUI 段，不动内存/驱动/网络/AI**）。
6. `ttf_render.c/h`、`font_vec.c/h`、`drivers/font_vec_driver.c`、`drivers/_fontvec_test.c`（字体全部走 FreeType 引擎后）。
7. 旧 `.mex` 演示包（Demo/Controls/Motion 等），替换为 `packages/apps/*` 的包构建产物。
8. `gui.cpp` 中的旧 GUI 入口与 32 位 GUI 兼容分支（保留 32 位引导/命令行走廊）。
9. Makefile 旧规则：`STANDALONE_MEX` 直接拷 SFS、`fontvec-stage`、原生 app 目标。

删除完成后应有：
- `git grep -n "gui_legacy"` 无结果；
- `git grep -n "APP_CONTROL_PANEL"` 无结果；
- `make play` 只依赖 `packages/` + 内核显示服务。

---

## 6. 验收标准

**功能**
- 8 个应用 + 桌面壳全部以包形式安装、启动、卸载。
- 开始菜单/桌面图标随包安装卸载实时增删。
- 窗口移动/缩放/最小化/焦点/剪贴板/输入法行为与现状一致。

**安全**
- 无 `GUI_WINDOW` 能力不能建窗；无 `FS_READ` 不能读文件；未签名包不能写/执行。
- 坏包、坏签名、超配额、越界指针均被拒绝且系统存活。

**工程**
- `make check-k64`：`k64 undefined: 0`。
- `tools/verify/check_k64_fit.sh`：通过；SFS fit 通过。
- 启动时间 ≤ 现状 + 10%；桌面 FPS ≥ 10。
- 热插拔/崩溃恢复后无泄漏（包数量、槽位、surface 计数回到基线）。
- 删除项全部从构建中消失，无死代码引用。

**自动化**
- `make test-packages`：安装/卸载/依赖/签名/能力 5 组用例。
- QEMU 串口断言 + 截图对比纳入 CI 脚本。

---

## 7. 风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| 合成器抽离引入卡顿/撕裂 | 桌面不可用 | 合成器保持内核态、damage 合成、先做只读 parity |
| MiniCLR 在内核里崩溃 | 全系统挂 | 每包槽位隔离 + 看门狗 + 配额；长期迁用户态 |
| SFS 只剩 301 KiB | 装不下包 | P5 删除旧代码/旧 `.mex` 回收空间；包按需安装；镜像分区重排 |
| kernel64 仅 357 扇区余量 | 构建失败 | 新代码先落在包/SFS；内核只加最小 ABI；每次跑 fit 检查 |
| ABI 反复改 | 包全部重编 | P0 冻结 v1；变更走 v2 并保留兼容层 |
| 旧应用行为回归 | 用户不接受 | 每应用 parity 清单 + 截图/交互对比，达标才删旧路径 |
| 多会话并行冲突 | 互相覆盖 | 按包/目录划分占用，频道 §6 声明；新树 `packages/` 与旧树隔离 |

---

## 8. 决策问题与 human 作答原文（2026-12-05）

1. **桌面壳形态**：原生签名包（推荐，性能稳）还是托管包（复用 C#，但合成/任务栏可能掉帧）？托管包
2. **首版隔离级别**：内核内槽位 + 能力/ABI 隔离（推荐，先跑通）还是直接独立地址空间（更纯，工作量大）？独立地址空间
3. **旧应用代码**：直接删除重写，还是把现有 C# 应用体迁进包、只删旧壳/抽屉（推荐后者）？把现有 C# 应用体迁进包、只删旧壳/抽屉
4. **签名策略**：开发阶段允许无签名包（推荐）还是一开始就强制 Ed25519？一开始就强制 Ed25519
5. **32 位侧**：确认只保留引导/命令行，GUI 与包体系只做 64 位（推荐）。yes

---

## 8. 与 Stage 22（ring3）的协作边界

> 另一智能体（`orchestrator`）正在做 Stage 22「ring3 隔离加固」：`.attic64/user64.cpp`、`tools/badptr64_*.S`、`tools/test_badptr64.py`（见频道 §5.1）。本方案的 D-07（独立地址空间）**直接消费**那批原语，边界如下，避免撞车。

| 资源 | 归属 | 说明 |
|---|---|---|
| `.attic64/user64.cpp`、`entry64.asm` 系统调用门、per-process PML4 | **Stage 22**（orchestrator） | 包体系只消费，不改 |
| `tools/badptr64_*`、ring3 测试脚本 | **Stage 22** | 沙箱用例可以提需求，不动文件 |
| `packages/**`、`include/nexos/**`、`tools/pkg/**`、`docs/PACKAGE_REFACTOR_PLAN.md` | **包重构**（plugin-core） | Stage 22 不需要碰 |
| `include/nexos/abi_v1.h` 系统调用编号 | **共同契约** | 包重构起草 → Stage 22 审定后两侧才允许 hardcode |
| `build/os_v2.img`、QEMU、`build/*.o` | **互斥** | 双方运行前在频道声明镜像名/`/tmp` 前缀；并发构建期间用独立构建目录 |

**接口约定：** Stage 22 保持 `int 0x80 → sys64_entry` 门与 TSS.RSP0 机制不变；包侧需要的新入口（`process_spawn` / `shm_*` / `win_*` / `pkg_*`）全部走 `abi_v1.h` 的编号表，由 Stage 22 在 `sys64_entry` 分发器里逐个挂接。

## 9. 已拍板的决策（2026-12-05，human）

| # | 问题 | 决定 |
|---|---|---|
| 1 | 桌面壳形态 | **托管包**（C# / MiniCLR，复用现有应用体） |
| 2 | 首版隔离级别 | **独立地址空间**（每包一个 ring-3 进程） |
| 3 | 旧应用代码 | 把现有 C# 应用体迁进包，只删旧壳/抽屉 |
| 4 | 签名策略 | **一开始就强制 Ed25519** |
| 5 | 32 位侧 | 只保留引导/命令行，GUI 与包体系只做 64 位 |

---

## 10. 建议的下一步

1. ~~你确认第 8 节的 5 个决策~~ → 已拍板（见 §9）。
2. ✅ P0 任务单已开工：ABI 头草案、`packages/` 骨架、清单校验、基线采集脚本，**不动现有 GUI 代码**。
3. P0 验收通过后进入 P1，开始抽显示服务；前置 = Stage 22 的 per-process PML4 + 系统调用门就绪。
