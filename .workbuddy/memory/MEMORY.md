# NexOS 项目记忆（精简版 · 2026-12-05 重整）

> 细碎历史见同目录 `YYYY-MM-DD.md`。**跨会话频道 `docs/AGENT_CHANNEL.md`**：接手前读 §1 规则 + §4 看板 + §5 占用 + §6 末 3 条消息。

## 构建 / 验收入口
- **主构建 WSL `kali-restored`**（`kali-linux` 已不存在）：`MSYS_NO_PATHCONV=1 wsl -d kali-restored -- bash -lc 'cd /mnt/e/NexOS/NexOS && make -j2 build/os_v2.img'`。宿主 Git Bash **无 gcc**，勿直接 make。备 VBox 通道 `vm-run "<cmd>"`（`C:\windows\vm-run.bat`）。
- `/dev/kvm` 缺失先 `modprobe kvm_amd`。共享目录 mtime 滞后 → 改源后 `touch`，否则 make 漏编（`HEADLESS_STAGE` 变了不会重编，必须 touch）。
- 门禁：`make check-k64` → 须 `k64 undefined: 0 (clean)`（64 位内核 `--unresolved-symbols=ignore-all`，裸调未定义符号→跳 0→三故障）。另 `tools/verify/check_k64_fit.sh`。
- **出镜像后必同步**：`cp -f build/os_v2.img E:\NexOS\webemu\os_v2.img`。
- 异步编译 `tools/async_build.ps1 start|status|wait`，标记 `build/.building`。
- WSL 坑：路径要 `MSYS_NO_PATHCONV=1`；复杂逻辑写 `.sh` 传 `bash /mnt/e/...`；WSL 内 `/tmp` 宿主不可见（在 WSL 里 grep）。`echo "$s"` 这类变量在本宿主 shell 里可能被吞，验收命令要写死参数。
- VBox VM 名 **NexOS**（串口→`build/vbox_serial.log`）；缺 `build/os_v2_vbox.vdi`，`tools/vbox_sync.ps1` 会报错，创建命令曾被安全策略拦。

## 架构要点
- 64 位内核 `.attic64/kernel64.cpp` + MiniCLR 托管层 `.mex`；`mforms_*` native↔C# icall 名须逐字一致。`CLR_MAX_ICALLS=384`、`CLR_MAX_VMS=12`。
- 像素 `0x00RRGGBB` 无 alpha；VBE 描述符 0x5000；SFS≈9.96MB；`sfs_files/apps.man` 是应用清单真源（`apms.inc`，`APMS_APP_MAX=32`）。
- 64 位内核 identity-map physical==virtual（`big_alloc`）。
- UI 只有 Demo（`NEX_DEMO_ONLY ?= 1`）：`Demo.cs`→`sfs_files/Demo.mex`，7 个 Gfx icall（231/384）。
- 内核态插件已实机通过，`K64_PLUGIN_CORE ?= 1` 默认链入；OS API L0–L3 实机 `fails=0`。
- `HEADLESS_STAGE 0/1/2/3` 只注入 `build/kernel64.o` 编译行，勿进 `CXX64FLAGS`。

## ring3 / 用户态隔离
- `PML4[1]` 私有子树 VA `0x8000000000..0x8000200000`（2 MiB）；`PML4[0]` identity 子树与内核**共享同一张 PDPT**。用户段 0x38/0x40，RPL3 = 0x3B/0x43。
- API（`user64.cpp` static）：`space_create/space_switch/space_destroy`、`map_in/mapped_in`；`space_destroy` **只释放 slot 1**。
- **`Sys64Regs` 是低→高内存序 = push 逆序**（`r15..r8, rdi, rsi, rbp, rbx, rdx, rcx, rax`，再 rip/cs/rflags/rsp/ss）。写反 → 参数全错位，`rax` 读到 `r15`，报 `unknown syscall <字节数>`。
- syscall：`1 EXIT / 4 WRITE / 20 GETPID`；`int 0x80` DPL3 门 → `sys64_entry`。入口栈对齐恰好正确，别乱加 `sub rsp`。
- **用户指针逐页走查 present+PG_USER**（`user_range_mapped`）；只比区间会漏未映射页 → supervisor #PF → `cli;hlt`。
- **TLB 刷新必须 `mov %0, %%cr3`（AT&T 源,目标）**；写成 `mov %%cr3,%0` 只读不刷，症状是"页表读回完全正确，CPU 却执行上一个程序的代码"（iTLB 留旧翻译）。
- 验收：`python3 tools/test_badptr64.py build/os_v2.img` → `BADPTR64 TEST PASS`；4 个 `cr2` 互不相同、`B_mapped=0`、`RING3_OK_64`/`exit code 7`。

## 驱动框架（Stage 24）
- 入口 `drvlist/drvload/drvunload/drvreload/drvstat`。历史坑：`DriverRec::image` 从未赋值 → unload 漏整张镜像。
- 不变式 `DriverStats.image_bytes_live`：取用/记账都在 `image_ingest()`，释放只在 `image_release()`；**load→unload 必须回基线**（`--drv` 末条断言）。
- 夹具 `drvtest_v1/v2.mod` 必须是 `.mod`：boot scan 只枚举 `*.drv`，`.drv` 会被开机自动加载；hot reload 要求版本递增。
- 验收 `--drv`（15 步，含 rollback）。

## 硬件 IRQ（Stage 25）
- `entry64.asm` 的 256 个 stub **全部**进 `fault_common()`（`cli;hlt`）→ 32..47 换成专用桩（`k64_irq_common`，16 KiB 专用栈，`iretq`）；vector 0xFF 需裸 `iretq` 的 spurious 桩。
- 分发 `g_k64_irq[16]`（handler/ctx/owner/src/fired），EOI 按 `src` 送 PIC 或 LAPIC。中断上下文**只数数**，绝不 `serial_puts`（带锁→死锁）。
- **IF 自 Stage 25 起为 1**（`irq_subsystem_init()` 末尾 `sti`）；`cmd_lxguest` 返回后曾 `cli` 导致驱动永久失聪（已改 `sti`）。
- `user64_init()` 必须开机调（补 TSS.RSP0），否则 ring3 来 IRQ 加载垃圾栈。
- 热重载带 IRQ：先 `detach`（存 handler/ctx）→ 新登记挪开 → 旧 `unload()`+reclaim → 放回；失败回挂。`api_free_irq` 必须"无主则不动作"。
- **⚠️ 这台 QEMU 不向 guest 注入外部中断**：8259 `IRR` 挂着、IMR 已清、IF=1、**ISR 被置位（INTA 真发生）**但 `gate_entry=0`；IOAPIC GSI2 ExtINT 回读正确也无派发；LAPIC 定时器 TMCCT 递减但 IRR 恒 0；`qemu -d int` remap 后零条 `INT=0x20`。故 `irq_delivery_selftest()` 开机实测并如实报告。
- 验收 `--irq`（8 步）：`irqprobe` 用软件 `int $0x20` 走门→桩→分发→**驱动 handler**→EOI，判据 `driver handler ran N time(s) from interrupt context`。**先证明链路、再证明硬件**。

## 包体系 / P1b winsrv
- 注册表 `sfs_files/packages.man`（由 `tools/pkg/gen_packages_man.py` 从 `packages/*/manifest.json` 生成，manifest 树是唯一真源）；`src/pkg/pkgexec.{h,cpp}` 独立 TU，只进 KERNEL64_OBJS；`pkgexec_run()` 复用 `cmd_probe64` 路径。
- 0x0100 段经 `sys64_dispatch` default 分支转发 `pkg_syscall(nr,a0,a1,a2)` —— **只有 3 个参数槽**，所以 `WIN_CREATE` 把 w/h 打包进 a1 `(h<<16)|w`，title 走 a0。`SURFACE_BLIT=0x0123`（a1=packed `x|y<<12|w<<24|h<<36`），`ATTACH/COMMIT=0x0124/0x0125` 仍 `-ENOSYS`。
- winsrv：最多 8 窗，句柄 1 基，按 `owner` 校验归属，用户指针区间校验，单次 blit ≤1 MiB，事件环 16，`ev_poll` 单次 ≤8 条。
- **合成必须每帧无条件做**：legacy 桌面每帧整屏重绘（`[PERF] dfull=8 fr=8`），`dirty` 清零后窗口第二帧就消失——表现是"全链路日志都对、屏幕上什么都没有"。窗口像素 = 内容型，装饰属 shell 包（P2）。
- 验收 `python3 tools/pkg/test_winsrv.py build/os_v2.img` → `WINSRV TEST PASS`，判据含 `win_create hello2 420x280 ... handle 1`、`rc=0x…43`、窗口矩形暗/红像素占比 >55%（实测 99%）。串口槽 4458 / `/tmp/pkgwin_*`。

## Win32 兼容层 D0（协作式 PE）
- 链：`win64_run()` → `compat_pe_start` → 首片 `compat_pe_resume(1)` → 补齐 8 片 → 仍 RUNNING 交 `compat_pump()`（每帧 4）。
- 让出点仅 4 类：`Sleep`/`GetMessageA,W`/`PeekMessageA`/`ExitProcess`，首行 `PE_TICK()`（非 64 位展开为空）。无让出点的 PE 就是同步跑完，语义边界不是 bug。
- `compat_pe_tick` budget：`0`=下一个让出点立刻挂起（首片），`N`=过 N 个让出点挂起。
- 寄存器上下文**每槽一份**（`PeContext.ctx`）；退出码必须由 naked trampoline 取 eax（普通 C prologue 冲掉 eax，`pending_ret` 曾无写入点→退出码恒 0）。
- `compat_pe_active()>0` 时 `win64_run` 返 -8，否则新加载会释放挂起 PE 正在跑的镜像。
- 验收 `./tools/verify/test_pe_fiber_host.sh`（宿主，1 秒，15 断言）；机内 `winapp hello64.exe` → `PE session 1 exited rc=0 calls=1`。

## 串口命令控制台（Stage 23，headless 唯一命令入口）
- 64 位内核启动即 GUI（只认 PS/2），故 `serial_cmd_poll()` 是 headless 下 `run_command` 的唯一路径：轮询 0x3F8 拼行 → `kernel_exec_line()`；输出用 `term_swap_ssh_sink(ser_sink)` 镜像。协议 `[sh] > <cmd>` … `[sh] done`。
- 轮询点在 GUI 帧循环 + 文本模式两个循环。**坑**：文本内层 break 后 inlen=0，MODE_WRITE 当"空行=保存" → 必须 `if (serial_take_ran()) continue;`。
- QEMU 侧 `-chardev socket,id=ser,path=...,server=on,wait=off`（QEMU 11 不认 `server=nowait`；`-serial file:` 无输入方向）。套件 `--suite`（6 命令/13 正则，含 ring3 正负例 + PE 端到端）。

## Linux guest（L2）
- **guest 内核必须恰好 `7.2.15+kali-amd64`**（14,545,408 B，`setup_sects=39`），`tools/lx/modules/*.ko` vermagic 就是它。换 Alpine 6.6.142 → `this_module section size must match` → virtio 全挂 + `nmi_selftest` 空转烧穿滴答配额，**看着像驱动全崩，其实是内核装错**。持久副本 `tools/lx/kernel/vmlinuz-7.2.15+kali-amd64`，恢复 `tools/lx/fetch_guest_kernel.sh`。
- 2-vCPU（`0x5025=1`）已通（`45fe60c`）：ICR 目的要按 **flat 逻辑**解析（`ICR[11]=1` 时 `ICR[19:12]` 是**位图** CPU0=bit0/CPU1=bit1，不是物理 id）；首次 STARTUP 按 **vCPU 下标**匹配（AP 的 LAPIC 对象在 `lx_start_ap()` 里 `lapic_init(idx,idx)` 之后才存在）。7 条网络/存储脚本默认单 vCPU 是**为了快**（双 vCPU 约三倍墙钟），`LXSMP=1` 开。
- 预算常量都是失控保护：`LX_EXIT_BUDGET`/`LX_TICK_GOAL`(2e6)/`hlt_cap`(20000，曾只有 400)。**400 次 HLT 就停**曾把 udp 验收截断在 DHCP+DNS 之后，看着像"网络栈坏了"——先确认运行还在不在。
- NMI 已实现（`LX_EVENTINJ_NMI=0x80000000|(2<<8)`，在 `lx_service_irq()` 的 IF 门控**之前**注入）但 guest 未进自检（`nmi_inj=0`）——**别当已验证**。
- 入口：`-device loader,addr=0x5023,data=1` → `svm_lx_bringup()`；`0x5024` 多 vCPU；`0x5027` virtio selftest。真机无 loader → 用命令行 `lxguest`。跑完 `outl(0x501,0)`，须带 `-device isa-debug-exit,iobase=0x501,iosize=0x04`。
- 内核盘 IDE 次级 master（`if=ide,index=2`，0x170/0xE0）**只能逐扇区读**，多扇区 READ 静默只返第 1 扇区。
- LX NPT **非 identity**：GPA 0..256MiB → HPA 0x01A00000；GPA 0xC0000000..4GiB → 同一 2MiB 零页。
- cmdline：`console=ttyS0,115200 earlycon=uart,io,0x3f8,115200n8 ignore_loglevel nokaslr no-kvmclock rdinit=/init pci=off maxcpus=<N> nox2apic no_timer_check apic=debug panic=1 loglevel=7 tsc_early_khz=<...>`。**`nosmp` 绝不能出现**；`no-kvmclock` 必需（否则 pvclock 除零 #DE）。
- **中断投递必须 EVENTINJ**（VMCB 0x0A8 = `0x80000000|type<<8|vector`）；`int_ctl` 的 V_IRQ 在嵌套下无效（`injected=3330/eoi=0`）。只在 IF=1 时 armed，每次 exit 清。
- **拦截字陷阱**：`VMCB word3(0x00C)` 同放 HLT(24)/IOIO(27)/MSR(28)/SHUTDOWN(31)，只写 HLT|SHUTDOWN 会清掉 IOPM/MSRPM 生效位 → 端口直通宿主、虚拟 8259 收不到 ICW。改它要连带写 `0x040`/`0x048`。
- MSR_PROT 位图只覆盖 0x0000-0x1FFF 与 0xC0000000-0xC0001FFF，其余 MSR 恒被拦截（读回 0、忽略写）。
- MADT + LAPIC timer 已通（`svm/acpi_tables.h:186-321`，TSC-deadline，`lvt_active=0x000400EC`）。
- 网络：VIO1 virtio-net @ `0xC0200200` GSI6（rx q0 / tx q1，仅 MAC+VERSION_1）。VMM 内对端 `10.0.2.2` 答 ARP/ICMP/TCP:80（`NEXOS-TCP-OK`），无 UDP/DHCP/SLIRP。坑：头长 12 不是 10；IP Total Length 大端；校验和网络序；回 SYN|ACK 目的 IP 取 `ip+12`。
- 另有 `net_rtl8139.cpp`、LXBLK01 ATA（`tools/lx/mkdisk.py` 写 512B 配置块，`LXBLK_SECTORS` 触发）。
- **MSI/MSI-X 不可行（D-01）**：guest 设备是 virtio-mmio 非 PCI，无 config space。勿再立项。
- guest `/init`：不要 `mount("proc")`（输出全消失）；用 `/dev/kmsg` 整行一次写。
- **timer 配额**：VMM 约 10001 个已确认中断后 `stopping the run`；多打日志 = 假 FAIL。

## 常见坑
- **VMRUN 只能走 `svmk_vmrun_raw()`**：`#VMEXIT` 只恢复 RIP/RSP/段+CR，GPR 仍是 guest 值；`clobber memory,cc` 的 inline asm 必崩。全文 `0x0f,0x01,0xd8` 应恒出现 1 次。
- freestanding 下 `<stdint.h>` 不保证 `NULL`；未用静态函数要 `__attribute__((used))`。
- `is_valid_user_ptr()` 返回 `1` 合法 / 负值拒绝，调用点须 `!= 1`。
- `lx_run_guest` GPR 槽位按架构序（RAX0/RCX1/RDX2/RBX3/…RBP5/RSI6/RDI7）。
- 示例 csproj 必须带 `STANDALONE_APP`，否则 `Forms.cs` 拉进 Desktop/Voice 分支。
- `clr_new_str` 在 mforms_init 阶段返回 0 → 走 C 字符串 API，icall 自测易假绿。
- 共享工作区：**未提交的暂存条目会被下一个 commit 卷走**；提交一律显式路径（禁 `git add -A`），先 `git status` 看暂存区。
