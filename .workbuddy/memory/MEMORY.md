# NexOS 项目记忆（2026-12-19）

> 细节见 `YYYY-MM-DD.md` / `docs/AGENT_CHANNEL.md` / `docs/KTUI_LAYERS.md`。

## 构建
- WSL `kali-restored` 构建 `make -j2 build/os_v2.img`（宿主无 gcc）；改源先 `touch`；`check-k64` 须 clean。镜像同步 `tools/sync_webemu.ps1`。
- 测试传 `build/os_v2.img`；serial `--suite` 在镜像前；QEMU 启动写 LBA1500，交付 sha 只认未启动新镜像。
- `SFS_LBA=8448` 四处同步：Makefile / `boot32_min.cpp KERNEL64_SECTORS=6400` / `make_gpt_uefi.py` / `LINUX_SFS_LBA=27264`。`K64_STAGING_ADDR=0x500000` 定 blit 上限（222 扇区）；`HEAP_START=0x854000` / `HEAP_SIZE=0xFAC000` / linker64.ld ASSERT 同步；模块 `-O2`（`-Oz` 致 NVMe #UD）。

## 内核/用户态
- ring3：PML4[1] VA 0x8000000000..0x8000200000；Sys64Regs push 逆序；TLB 刷新 `mov %reg,%%cr3`。SMP：AP 用 trampoline `idx` 调 `user64_init_cpu`，TSS 8×112，COM1 与 SYS_WRITE 共用 `serial_lock_*`。
- 无全局 `new/delete`；`kt_alloc` 16B 对齐。外部会话在改 `user64.cpp`，构建失败先查看板。

## 包/GUI/媒体
- 多实例：`EV_POLL` 按 `inst` 过滤；`sched_of_current()` 读 per-CPU `g_cur_sched_cpu`。freestanding 中文用 `nexfont_cjk_data.h`，改文案重跑生成器。
- 拖放：arm 用最后采样 `g_pt_x/y`，命中用按下坐标，`DRAG_END` 先于普通 UP。
- HDA：stream 0–3 input、4–7 output；verb 前 ACK + 两级枚举 + AMP `0x8000|0x2000|0x1000|0x4a`；LPIB 每块重编程。`AUDIO_PLAY=0x0160` 非阻塞；视频须 `FRAME_HOLD=0x013B`。
- 桌面 `present` 218–300ms/帧；L9 已证桌面主体可脏瓦片局部重绘，默认未绑定。

## KerneTile/KTUI
- 只编 `include/ktui/**` + `src/ktui_core.cpp`；上游副本勿改。GCC16 freestanding 禁 `<vector>/<cmath>/<string>/<mutex>/<thread>`。
- sRGB 用 64 段 LUT（别引 `powf`）；`KT_THREAD_LOCAL=static`；`layout_tree()` 只清 layout 脏位；KerneTile 线性光须显式编码 sRGB。
- L7 compositor：图元 → TileBinner/DirtyTracker/CpuTileRasterizer → 脏瓦片合成；surface pitch==w；`render_all()` present 前 weak 调 `ktui_comp_overlay()`（声明在 namespace scope）。
- L8 input：winsrv → overlay 矩形 → `hit_test` → `InputMessage`；焦点只收 Handled 键；Slider 捕获、Button `cancel_pointer()`；同控件 down/up 间不能 cancel；控件必须函数内 static；`sync()` 单向，输入后状态只在 RenderNode。
- L9 desktop：全屏桌面树 → `desktop_blit()` 按脏瓦片刷 backbuffer；`ktui desktop-[selftest|status|demo]`；测试 `tools/test_ktui_desktop.py`（11/11）。`onClick` 须在 `create_render_node()` 前注册；`mark_needs_paint()` 已置位时 no-op，须真改 data。
- shell：`kt`、`ktui comp-*` / `input-*` / `desktop-*`；测试 `tools/test_{kernetile,ktui,ktui_comp,ktui_input,ktui_desktop}.py`。

## 其他
- 6 骨架 TU `{paging64,nvme64,usb64,pm64,wifi64,security64}` 入口 `hw <module>`，未完整可用；PCI class `(cc>>8)&0xFFFFFF`。
- 三卷 FS：0 SFS 只读、1 MKFS 可写、2 FAT32 只读；`FS_OP=0x0148` 按 op 校验能力；READ `max` 是字节偏移（≤8KiB）；`FileEntry` packed；FAT32 名 8.3 大写。
- Linux guest：内核 `7.2.15+kali-amd64`，EVENTINJ 中断；启动前 `gui_exit()`；TCG 无 VMRUN 须另挂 IDE 盘 index=2。
- 提交显式路径禁 `git add -A`。
