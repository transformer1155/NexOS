# NexOS 项目记忆（2026-12-19）

> 细节见 `YYYY-MM-DD.md`、`docs/AGENT_CHANNEL.md`、`docs/KTUI_LAYERS.md`、
> `third_party/kernetile/PATCHES.md`。此处只留"不看就会踩坑"的硬事实。

## 构建 / 验收
- 仅 WSL `kali-restored` 构建：`make -j2 build/os_v2.img`（宿主无 gcc）；改源先 `touch`；`make check-k64` 须 clean。镜像同步走 `tools/sync_webemu.ps1`。
- 测试显式传 `build/os_v2.img`；serial `--suite` 开关在镜像前；`build/` 外部会话可改，判 FAIL 先验 `data_vol.raw`。QEMU 每次启动写 LBA1500 → 交付 sha 只认未启动的新镜像；`make uefi` 会重打。
- `SFS_LBA=8320` 三处同步：Makefile、`boot32_min.cpp KERNEL64_SECTORS=6272`、`tools/make_gpt_uefi.py`；`LINUX_SFS_LBA=27136`。
- `HEAP_START=0x844000 + HEAP_SIZE=0xFBE000 = 0x1800000=LMBOOT_BASE`，`linker64.ld ASSERT` 同步；新模块用 `-O2`（`-Oz` 致 NVMe #UD）。

## 内核 / 用户态
- ring3：PML4[1] VA 0x8000000000..0x8000200000；Sys64Regs push 逆序；TLB 刷新 `mov %reg,%%cr3`。SMP：AP 用 trampoline `idx` 调 `user64_init_cpu`，TSS 8×112，COM1 与 SYS_WRITE 共用 `serial_lock_*`。
- 无全局 `new/delete`（`ktui_glue.cpp` 提供 `operator delete`）；`kt_alloc` 必须 16B 对齐（`UiPrimitive alignas(16)`）。

## 包 / GUI / 媒体
- 多实例：`EV_POLL` 按 `inst` 过滤；`sched_of_current()` 读 per-CPU `g_cur_sched_cpu`。freestanding 中文用 `nexfont_cjk_data.h`（改文案重跑生成器）。
- 拖放：arm 用最后采样 `g_pt_x/y`，命中用按下坐标，`DRAG_END` 先于普通 UP。
- HDA：stream 0–3 input、4–7 output（播放用 SD4+）；verb 前 ACK + 两级枚举 + AMP 0x8000|0x2000|0x1000|0x4a；LPIB 每块重编程。`AUDIO_PLAY=0x0160` 非阻塞；视频须 `FRAME_HOLD=0x013B`。
- 桌面 `present` 218–300ms/帧；L7 脏瓦片已证局部重绘，桌面主体仍走 `gfx_draw.inc`。

## KerneTile / KTUI
- `third_party/kernetile/` 只纯 CPU 路径；KTUI 只有 `include/ktui/**` + `src/ktui_core.cpp` 参与编译，顶层上游副本勿改。分层见 `docs/KTUI_LAYERS.md`。
- GCC16 freestanding 禁 `<vector>/<cmath>/<string>/<mutex>/<thread>`；可用 `<algorithm>/<span>/<array>/<optional>/<atomic>/<cstring>/<type_traits>`。
- sRGB 用 64 段 LUT（别引 `powf`）；`KT_THREAD_LOCAL=static`；`layout_tree()` 只清 layout 脏位；KerneTile 输出线性光，需显式编码 sRGB。
- L7 `.attic64/ktui_compositor.cpp`：`RenderBox` + TileBinner/DirtyTracker/CpuTileRasterizer → 脏瓦片合成；`ttf_raster_mask()` 写真字形，surface pitch==w。`gui_legacy.cpp::render_all()` present 前 weak 调 `ktui_comp_overlay()`（`extern "C"` 声明须在 namespace scope）。
- shell：`kt`、`ktui`、`ktui comp-[selftest|status|demo]`；测试 `tools/test_{kernetile,ktui,ktui_comp}.py`。

## 其他子系统
- 6 个骨架 TU `.attic64/{paging64,nvme64,usb64,pm64,wifi64,security64}.*`，入口 `hw <module>`；均未完整可用，别宣称验过。PCI class `(cc>>8)&0xFFFFFF`。
- 三卷 FS：0 SFS 只读、1 MKFS 可写、2 FAT32 只读。`FS_OP=0x0148` 按 op 校验能力；READ 的 `max` 是字节偏移（≤8KiB，算扇区含 skip）；`FileEntry` packed；FAT32 名 8.3 大写。
- Linux guest：内核 `7.2.15+kali-amd64`，EVENTINJ 投递中断；启动前 `gui_exit()`，返回后别就地重建合成器；TCG 无 VMRUN 须另挂 IDE 盘 index=2。
- 提交显式路径，禁 `git add -A`；端口/镜像占用先看 `docs/AGENT_CHANNEL.md` §5。
