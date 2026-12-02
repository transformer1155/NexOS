# NexOS 项目记忆（精简 · 2026-11-14 整理）

## 构建 / 验证入口（必读）
- 唯一构建通道：宿主 `vm-run "<cmd>"`（`C:\windows\vm-run.bat` → SSH 到 VBox VM **Linux** Ubuntu；共享 `E:\NexOS\NexOS` ↔ VM `/media/sf_NexOS/NexOS`）。宿主勿直接 make/gcc。
- **WSL kali 也可直接构建/验收**（2026-11-21 起，VBox VM 卡死时的替代通道）：**发行名自 2026-11-28 起改为 `kali-restored`（旧名 `kali-linux` 已不存在）**：`wsl -d kali-restored -- bash -lc 'cd /mnt/e/NexOS/NexOS && make -j2 build/os_v2.img'`，同在 `/mnt/e` 共享目录，verify 脚本直接复用，链路更短。`/dev/kvm` 缺失时先 `modprobe kvm_amd`。
- 异步编译：`tools/async_build.ps1 start|status|log|wait|stop [-Jobs 1]`（前端）→ `tools/async_build.sh`（VM 内 `setsid` + `flock /tmp/nexos_vm.lock` + `make -j2 build/os_v2.img`），状态/日志/心跳在 `build/async_build.*`，保护标记 `build/.building`（僵死只报警不自动删）。
- 完整镜像：`make -j1 all MODEL_GGUF=build/qwen2-0_5b-instruct-q4_k_m.gguf`；`MODEL_GGUF` 指向不存在路径 → 不嵌模型，os_v2.img 约 31MB。
- **构建后必同步 webemu 镜像**（2026-11-22 用户要求）：每次产出新 `build/os_v2.img` 后 `cp -f build/os_v2.img E:\NexOS\webemu\os_v2.img`（浏览器 WASM 模拟器跑的就是这份盘；前端 main.js 直接 fetch 文件名、无大小硬编码，直接覆盖即可）。
- `vm-run push x.sh /tmp/x.sh` 需 Git Bash 加 `MSYS_NO_PATHCONV=1` 且三参不带引号；复杂逻辑写脚本再 `vm-run "bash /tmp/x.sh"`。
- 共享目录 mtime 滞后 → make 漏编：改动源后先 `touch`；`.o` 比源新会跳过重编（曾致 check-k64 误报）。
- **check-k64 门禁**：64 位内核 `--unresolved-symbols=ignore-all`，裸调用未定义符号→跳 0→三故障重启。`tools/check_k64_undefined.sh` 比对 `tools/k64_undefined_allowlist.txt`，须 `0 (clean)`；另有 `tools/verify/check_k64_fit.sh` / `check_kernel_sizes.sh`。
- VBox 测试 VM 名 **NexOS**（串口 uartmode1=file→`build/vbox_serial.log`）。换镜像：`VBoxManage controlvm NexOS poweroff`（不响应 ACPI，须硬断电）→ `powershell tools/vbox_sync.ps1`（TEMP 副本 convertfromraw 避免 VERR_SHARING_VIOLATION；`.building` 存在时拒绝同步；try/finally 重新 attach）→ `python tools/vbox_check.py` 校验 IN SYNC。VBoxManage=`C:\Program Files\Oracle\VBoxManage.exe`。
- VM 卡死（ssh banner 超时 / VERR_SHARING_VIOLATION on obj/Release/*.dll）：`controlvm Linux poweroff` → `startvm Linux --type headless`。

## 当前 UI 架构（2026-11-14 16:40 起：应用已清空，只剩 Demo + UI API v2）
- **只保留 Demo**：删除 20 个 built-in 应用的源码/工程/`.mex` 产物、旧桌面 shell 源码、`csharp/winhost`、`tools/split_app_sources.py`；`sfs_files/` 只剩 `Demo.mex`，`apps.man` 只剩 `kind=11|Demo`（git 历史可恢复）。`Makefile` 的 `NEX_DEMO_ONLY ?= 1` 是唯一受支持配置（`SHELL_MEX`/`SFS_EXTRA_MEX` 恒空），Notepad/hello/shell/winhost 规则已删；`tools/gen_standalone_apps.py` 只生成 1 个工程并产出 `tools/standalone_apps.mk`。
- `verify_all.py` 第 5 阶段改编译 Demo 工程；`fastverify.sh` / `preflight_image_sync.sh` / `rebuild_k64.sh` / `rebuild_osapi.sh` 的 shell.mex 引用改为 Demo.mex。
- **UI API v2**：`csharp/NexOS.Forms/UiApi.cs`（UiColor/Ease/Motion/Lay/Trig/UiBuf/Draw/Tx/Wx/Hit/SysInfo/Ui，全整数、无数组参数、UTF-8 感知 Tx）；由生成器加入 Demo 的 Compile 列表；`W.Edge` 改 public 供 Wx 复用；`App.Main::Init` 显式 `UiBuf.Init()`（持久堆）。Demo.cs 重写为全屏 API 画廊，按 `p` 触发 `Ui.SelfTest()` 串口报告。
- **7 个新 native icall**：`Gfx::{BlendRect,BlendRound,Glow,Pixel,ReadPixel,TextBold,TextShadow}`。链路：`mforms.h` MFormsHost 新增 6 槽 → `gui_legacy.cpp` mh_* thunks + mforms_boot 赋值 → `mforms.cpp` g_* icall（每槽 NULL 检查，退化不崩）+ g_regs 注册 → `Forms.cs` extern。`glow` 槽原本就有只是没暴露。注册总数 231 / `CLR_MAX_ICALLS=384`，Gfx extern 与注册表 35/35 对齐。
- **Demo-only 模式**：`NEX_DEMO_ONLY ?= 1`（Makefile 默认）。`SHELL_MEX` 置空、`STANDALONE_MEX` 只留 `sfs_files/Demo.mex`、`SFS_WILD` 过滤掉所有 `.mex`。`-DNEX_DEMO_ONLY` 只注入 `mforms64.o`。
- `mforms_start()` 不再 `clr_load("shell.mex")`，改加载 `Demo.mex` 并调 `App.Main::Init`；`demo_fullscreen_paint()` 全屏绘制，wall/desktop 缓存禁用、每帧重绘；`mforms_desktop_click/key` 转发 `App.Main::Click/Key`；`mforms_has_desktop()` 仍返回 1。
- UI 源码：`csharp/apps/Shell/Demo.cs`（由 `csharp/apps/standalone/Demo` 工程产出 `sfs_files/Demo.mex`）+ `csharp/NexOS.Forms/Forms.cs`（`T` 主题 tokens Light/Dark/Ocean/Rose、`W` 控件、`Btn.SetPressScale` 默认 100 不缩小、`Gfx.Glass` 液态玻璃、`Host.TickMs()` 整数三角波边缘动画）。
- native 绘制：`src/gui/gfx_draw.inc` / `gfx_graphics.inc`（AA SDF coverage、半像素偏移、`blend_pixel` alpha clamp）。`Graphics` 在 `gui_legacy.cpp` 匿名命名空间 → `gui.cpp` 用同 TU include 拼装 `gui_selftest.cpp`；`gui_enter()` 开头跑一次 `gui_run_selftest()`，串口 `[GUI-TEST] ... PASS/FAIL`。`gui_sio_flush()` 64 位分支补 UART 0x3FD THRE 等待防 FIFO 丢字符。

## 架构要点
- 64 位内核 `kernel64.cpp`（kernel.elf）；MiniCLR 托管层 `.mex`；`mforms_*` native↔C# icall，注册名须与 C# 方法逐字一致；`CLR_MAX_ICALLS=384`、`CLR_MAX_VMS=12`、`NEX_APP_HANDLE_BASE=64`。`clr_new_str` 在 mforms_init 阶段返回 0 → 走 C 字符串 API，icall 自测易假绿。
- 像素格式 `0x00RRGGBB` 无 alpha；帧缓冲 VBE 描述符 0x5000；SFS≈9.96MB；`sfs_files/apps.man`（kind|名称|mex|色|字母|说明）为应用清单真源，内核 `apms.inc` 解析（`APMS_APP_MAX=32`），`app_registry.h` 为编译期镜像。
- 64 位内核 identity-map physical==virtual（`big_alloc`），`pmm_alloc_range()` 的 uint32 可直接当指针。
- 三重故障回归已修：`fault_ist_setup()`/`gdt_install_tss()` —— 显式 `lgdt gdt64`、TSS access byte 写描述符 +5、IST1 偏移 36 且指向栈顶。

## 既有子系统（已完成，细节见 docs/）
- 内核态插件：`plugins/loader/plugin_loader.*`（能力位/沙盒/128 槽/句柄代际）、`plugin_core.*`（spinlock/路由回移/inflight 配额）、`plugin_bridge.*`（weak 符号接线 + icall `NexOS.Plugin::Dispatch/Count`）、`malicious_plugin.*` + `breach_test.cpp`。`K64_PLUGIN_CORE ?= 1` 默认链入（+.bss 93552，余量约 130544B）。验证：`make plugin-loader-selftest`(33)、`plugin-core-selftest`(68)、`plugin-core-breach`(40)。边界见 `docs/PLUGIN_CORE.md` §5（无 ring3/抢占/分页隔离）。
- `.nexbundle`：ZIP 全 STORE + manifest + 确定性时间戳 + 纯 Python Ed25519，`tools/image/nexbundle.py`；`plugins/samples/sysinfo/` 示例。
- OS API L0–L3 + L12 配置存储（错误通道 per-token、全局句柄表、VFS/文件/进程/Glob/Cfg）已实机 `fails=0`；headless 需在 `headless_run()` 显式跑全部 `osapi_ic_*_self_test`。
- AI Win32 兼容层 D0–D4+E **骨架已编译但执行路径未接线**：`compat_pe_start/note_call/pe_yield` 零调用点，`win64_run` 仍同步。
- HEADLESS_STAGE 0/1/2/3 开关只注入 `build/kernel64.o` 编译行，勿进 `CXX64FLAGS`。

## 常见坑速查
- **`#VMEXIT` 只恢复 RIP/RSP/段+控制寄存器，其余 GPR 仍是 guest 的值**。所以 VMRUN 绝不能写成 clobber 只列 `memory,cc` 的 inline asm——编译器会把活指针放进 RBX/R12/R13，第一次 exit 返回就是垃圾 → 宿主 `#GP`。本仓库 VMRUN 已收敛为唯一汇编函数 `svmk_vmrun_raw()`（`.attic64/kernel64.cpp`，push/pop 六个 callee-saved + CF 存 `g_vmrun_fail`）；全文 `0x0f,0x01,0xd8` 出现次数应恒为 1。任何新加 VMRUN 一律调它。
- freestanding 下 `<stdint.h>` 不保证 `NULL`；未用静态函数要 `__attribute__((used))`（`maybe_unused` 对函数无效会告警）。
- `plugin_bridge.cpp` 必须 `#include "clr.h"`，不要手写 `extern "C" clr_str/clr_new_str` 原型（已修）。
- `is_valid_user_ptr()` 返回 `1` 合法 / 负值拒绝，调用点须 `!= 1`。
- `gui_cb_list_files()` 返回条目数不是字节数。
- 示例 csproj 必须带 `STANDALONE_APP`，否则 `Forms.cs` 拉进 Desktop/Voice 分支。

## 真实 Linux guest（2026-11-21 起）
- 模式开关：`-device loader,addr=0x5023,data=1` → `svm_lx_bringup()` 真 bzImage 引导；`0x5024` → `svm_mc_bringup()`（多 vCPU，10/10 稳定）。跑完都 `outl(0x501,0)`，测试须带 `-device isa-debug-exit,iobase=0x501,iosize=0x04`。
- 内核盘在 **IDE 次级 master**（`if=ide,index=2`，base 0x170，drv 0xE0）。**只能逐扇区读**：多扇区 READ 会静默返回第 1 扇区正确、其余全 0。14.5MB ≈ 60s。
- LX NPT **不是 identity**：GPA 0..256MiB → HPA 0x01A00000；GPA 0xC0000000..4GiB → 同一 2MiB 零页（“设备不存在读回 0”，否则 HPET 探测 NPF）。
- 64 位入口靠 guest 内 26 字节 trampoline 设 RSI/RBX/RBP（VMCB 只存 RAX/RSP）。
- cmdline **现行**（2026-11-22 起，`.attic64/kernel64.cpp:12916-12931`）：`console=ttyS0,115200 earlycon=uart,io,0x3f8,115200n8 ignore_loglevel nokaslr no-kvmclock rdinit=/init pci=off maxcpus=<N> nox2apic no_timer_check apic=debug panic=1 loglevel=7 tsc_early_khz=<...>`。**`acpi=off` 与 `nosmp` 早已移除**——`nosmp` 会禁用整个 APIC 初始化，绝不能出现；`maxcpus` 才是受支持的 CPU 数旋钮，且必须与 MADT 一致。`no-kvmclock` 仍必需（否则 pvclock_tsc_khz 除零 #DE）。旧记录"cmdline 必须含 acpi=off pci=off nosmp"已作废。
- initrd：盘上 LBA 32768 自描述块（`LXR1`+u32 size）→ GPA 0x05000000；newc cpio，`tools/lx/`。
- 虚拟 8259/8254 已打通（2026-11-21 阶段 9）：PIT ch0 250Hz → `pit_poll()` → 8259 IRQ0 → 注入 vector 0x30，guest 的 `mask_and_ack_8259A` 真读 ISR/写 EOI。guest 侧证据是 `/init` 的 5×nanosleep 全部返回；VMM 侧 `injected == eoi`。
- **中断投递必须用 EVENTINJ（VMCB 0x0A8 = `0x80000000 | type<<8 | vector`）**，不要用 `int_ctl` 的 V_IRQ：嵌套环境下 V_IRQ `injected=3330 / eoi=0`，补 V_IGN_TPR/V_INTR_PRIO 也无效；EVENTINJ 在 VMRUN 入口确定性注入，实测 100% 送达。仍须"只在 RFLAGS.IF=1 时 armed、每次 exit 清掉"。
- **拦截字陷阱**：`VMCB word3(0x00C)` 一个 32 位字同时放 HLT(24)/IOIO_PROT(27)/MSR_PROT(28)/SHUTDOWN(31)，只写 HLT|SHUTDOWN 会把 IOPM/MSRPM 生效位清掉 → guest 所有端口 I/O 直通宿主，虚拟 8259 永远收不到 ICW。改配置时连带写 `IOPM_BASE_PA(0x040)`/`MSRPM_BASE_PA(0x048)`。
- **第 12 阶段（2026-11-27）网络已通**：VIO1 virtio-net @ `0xC0200200` GSI 6（与块设备同一 2MiB 未 present PDE），DSDT 两节点共 163 字节 AML。特性只广告 `MAC`+`VERSION_1`，两队列 q0=rx/q1=tx。对端在 VMM 内：`10.0.2.2` 答 ARP + ICMP echo（无 TCP/UDP/DHCP/SLIRP）。三个坑：①头长是 **12** 不是 10（按 ethertype 落点自校正）；②IP `Total Length` 大端，别用 `lx_net_rd16`；③校验和求和/写回都用网络序（字节序反了验证仍过、写出是错的）。帧缓冲走 `big_alloc`（`.bss` 距 HEAP_START 只剩约 4 KiB）。验收 `tools/verify/run_linux_guest_net_kvm.sh`（10 断言，单启动 6.7 分钟）。
- **第 13 阶段（2026-11-27）TCP/HTTP 已通**：复用 VIO1，仅 `lx_net_ipv4()` 加 `ip[9]==6` 分派；4 槽状态机、固定 ISN、20 字节 TCP 头、BE 序号 helper、伪首部网络序校验；对端 10.0.2.2:80 回固定 `NEXOS-TCP-OK`。两个坑：①回 SYN|ACK 的**目的 IP 必须取入向帧的源地址 `ip+12`**，用 `ip+16` 会写成 10.0.2.2 自己，guest 重传 SYN 不握手（校验和是对的，只能看原始帧）；②initramfs 无 `/tmp`，busybox wget 需在脚本里先 `mkdir -p /tmp`，否则 TCP 全通但 body 空。验收 `tools/verify/run_linux_guest_tcp_kvm.sh`（15 断言，单启动约 7.5 分钟）。
- **`lx_run_guest` GPR 槽位必须按架构序**（RAX0/RCX1/RDX2/RBX3/…RBP5/RSI6/RDI7/R8-15）；曾把前三个错位，guest 无感但 C 侧读 RCX 得到 RBX。
- MSR_PROT 位图只覆盖 0x0000-0x1FFF 与 0xC0000000-0xC0001FFF，**其余 MSR 恒被拦截** → 未知 MSR 必须读回 0/忽略写，不能停机。
- **MADT + LAPIC timer 早已打通（2026-11-22 起，旧记录"未被选中/需造 MADT"作废）**：`svm/acpi_tables.h:186-321` 构建完整 RSDP/XSDT/FADT/MADT/DSDT，`.attic64/kernel64.cpp:12888-12889` 调 `acpi_build_n()`；MADT 含 IOAPIC@0xFEC00000 + IRQ0→GSI2 override（`:248-294`）。guest 广告 TSC-deadline（CPUID.1 ECX bit 24）并建模 MSR 0x6E0，内核 LAPIC timer 直驱 TSC，实测 `lvt_active=0x000400EC`（mode bits=10）。`tools/verify/run_linux_guest_kvm.sh:110-155` 含 3 条 ACPI/APIC 断言 + LAPIC timer 编程/开火断言。PIOAPIC 路由 GSI2 成功即旁路 8259 fallback。
- **MSI/MSI-X 不可行（第 20D 调研，2026-12-02）**：guest 设备是 **virtio-mmio**（DSDT VIO0/VIO1，GSI5/6），非 PCI；`kernel64.cpp:10206` 注释明确 `no PCI config space, no MSI-X, one interrupt line`。virtio-mmio 规范无 MSI capability（只在 PCI 配置空间），cmdline `pci=off` 且无 config space 可放 capability。0xCF8/0xCFC 拦截是 Route B 直通代理（转发到宿主真 PCI），不是 guest 虚拟设备配置空间。强行做需虚拟 PCI config space + virtio-pci 设备模型 + 重建 guest 内核/initramfs（触硬约束），而收益≈0：现有每次中断只是 `ioapic_route()` 两次数组读 + LAPIC IRR/ISR 置位 + 一次 EVENTINJ，MSI 省不掉 VMEXIT/EVENTINJ 开销。若真要做须单独立项，不与常规阶段耦合。
- guest `/init`：**不要 mount("proc")**（挂了之后所有输出消失）；用 /dev/kmsg 整行一次写出（printk 会按换行拆记录）。
- 报告：build/lx/linux_guest_report.md；验收：tools/verify/run_linux_guest_kvm.sh（11 项，含 sleep 证据与 injected==eoi）、run_multi_vcpu_kvm.sh（实验性）；host 单测 `svm/test_mmio.cpp` 94/94。
