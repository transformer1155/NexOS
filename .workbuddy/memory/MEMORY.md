# NexOS 项目记忆（精简版 · 2026-12-04 重整）

> 细碎历史见同目录 `YYYY-MM-DD.md` 日日志；本文件只留"每次都要用"的硬事实。
> **跨会话协作频道：`docs/AGENT_CHANNEL.md`**（谁在做什么 / 占了哪些资源 / 已定决策 / 消息区）。接手前先读 §1 规则 + §4 看板 + §6 末 3 条消息。

## 构建 / 验收入口
- **主构建通道 WSL `kali-restored`**（旧名 `kali-linux` 已不存在）：`wsl -d kali-restored -- bash -lc 'cd /mnt/e/NexOS/NexOS && make -j2 build/os_v2.img'`。另备 VBox 通道 `vm-run "<cmd>"`（`C:\windows\vm-run.bat`，共享 `/media/sf_NexOS/NexOS`）。宿主 Git Bash **无 gcc**，勿直接 make。
- `/dev/kvm` 缺失时先 `modprobe kvm_amd`。
- check-k64 门禁：64 位内核 `--unresolved-symbols=ignore-all`，裸调未定义符号→跳 0→三故障重启。`tools/check_k64_undefined.sh` 须输出 `0 (clean)`；另有 `tools/verify/check_k64_fit.sh`。
- **产出新 `build/os_v2.img` 后必同步**：`cp -f build/os_v2.img E:\NexOS\webemu\os_v2.img`（浏览器 WASM 跑这份盘）。
- 共享目录 mtime 滞后 → make 漏编：改源后先 `touch`。
- 异步编译：`tools/async_build.ps1 start|status|wait`，保护标记 `build/.building`。
- WSL 调用坑：路径必须加 `MSYS_NO_PATHCONV=1`；复杂逻辑写 `.sh` 再 `bash /mnt/e/...`；WSL 内 `/tmp` 日志宿主不可见（要在 WSL 里 grep）。
- VBox 测试 VM 名 **NexOS**（串口→`build/vbox_serial.log`）；换盘 `VBoxManage controlvm NexOS poweroff` → `tools/vbox_sync.ps1` → `tools/vbox_check.py`。

## 架构要点
- 64 位内核 `.attic64/kernel64.cpp`（kernel.elf）+ MiniCLR 托管层 `.mex`；`mforms_*` native↔C# icall，注册名须与 C# 逐字一致。`CLR_MAX_ICALLS=384`、`CLR_MAX_VMS=12`。
- 像素 `0x00RRGGBB` 无 alpha；帧缓冲 VBE 描述符 0x5000；SFS≈9.96MB；`sfs_files/apps.man` 是应用清单真源（内核 `apms.inc` 解析，`APMS_APP_MAX=32`）。
- 64 位内核 identity-map physical==virtual（`big_alloc`）。
- **UI 只有 Demo**（`NEX_DEMO_ONLY ?= 1`）：`csharp/apps/Shell/Demo.cs` → `sfs_files/Demo.mex`；`csharp/NexOS.Forms/{Forms.cs,UiApi.cs}`；7 个新 Gfx icall 已接（注册 231/384）。`mforms_start()` 加载 `Demo.mex` 调 `App.Main::Init`。
- 内核态插件（plugin loader/core/bridge）已实机通过，`K64_PLUGIN_CORE ?= 1` 默认链入。OS API L0–L3 实机 `fails=0`。
- AI Win32 兼容层 D0–D4 骨架已编译但执行路径未接线。
- HEADLESS_STAGE 0/1/2/3 只注入 `build/kernel64.o` 编译行，勿进 `CXX64FLAGS`。

## ring3 / 用户态隔离（2026-12-05 建立并验证）
- **结构**：`PML4[1]` 私有子树 VA `0x8000000000..0x8000200000`（2 MiB）；`PML4[0]` 的 identity 子树与内核**共享同一张 PDPT**（切 CR3 只 flush 一次，内核栈/堆/IDT/GDT/TSS.RSP0/帧缓冲仍可达）。用户段 0x38(code)/0x40(data)，RPL3 = 0x3B/0x43。
- **API**（`user64.cpp` 内 static）：`space_create/space_switch/space_destroy`、`map_in/mapped_in`。`space_destroy` **只释放 slot 1**，绝不碰 slot 0。
- **`Sys64Regs` 字段是低→高内存序 = push 顺序的逆序**（`r15..r8, rdi, rsi, rbp, rbx, rdx, rcx, rax`，然后 rip/cs/rflags/rsp/ss）。写反的后果：所有 syscall 参数错位，`rax` 读到 `r15`，表现为 `unknown syscall <某个字节数>`。
- syscall 号：`1 EXIT / 4 WRITE / 20 GETPID`，`int 0x80` DPL3 门 → `sys64_entry`（entry64.asm）。入口栈对齐恰好正确（CPU 5×8 + push 15×8，call 前 rsp%16==0），别乱加 sub rsp。
- **用户指针必须逐页走查 present+PG_USER**（`user_range_mapped`）。只做区间比较会漏掉窗口内未映射页，内核自己解引用 → supervisor #PF → 不是 ring3 unwind 路径 → `cli;hlt` 停机。
- **TLB 刷新必须写 `mov %0, %%cr3`（AT&T 源,目标）**。写成 `mov %%cr3,%0` 只是读 CR3，TLB 从不刷新，症状是"页表内容经内核读回完全正确，但 CPU 执行的是上一个程序的代码"（dTLB 因写入新建条目所以对，iTLB 留着旧翻译）。`map_in` 里另有逐页 `invlpg`。
- **验收**：`python3 tools/test_badptr64.py build/os_v2.img` → 期望 `=== BADPTR64 TEST PASS ===`。含 6 个 payload（NULL/LOW/HIGH/KERNEL/UNMAPPED/ring64ok）+ `ringspace` 两空间隔离自测。判据：4 个 `cr2` 互不相同（`0x0/0x1000/0xFFFFFFFFC0000000/0x100000`）、`B_mapped=0`、`RING3_OK_64`/`PID_OK_64`/`exit code 7`。

## 驱动框架（Stage 24：运行时加载 / 热重载）
- 入口：`drvlist` / `drvload <img>` / `drvunload <name>` / `drvreload <name> [img]` / `drvstat`（`.attic64/kernel64.cpp`）。此前**唯一调用点是 boot scan**，热重载是不可达死代码。
- **历史坑（已修）**：`DriverRec::image` 从未被赋值 → `teardown()` 的 `if (d->image) free` 永不执行 → 每次 unload 漏整张镜像；热重载成功后旧镜像也不释放；回滚路径漏 staged 镜像。
- **不变式**：`DriverStats.image_bytes_live`。取用+记账都在 `image_ingest()`，释放只有 `image_release()`。**load→unload 必须回到基线**，这是 `--drv` 套件最后的断言。
- **夹具**：`drvtest_v1/v2.mod`（同名 1.0/1.1）。**必须是 `.mod`**：boot scan 只枚举 `*.drv`，用 `.drv` 会被开机自动加载，运行时加载就测不到。hot reload 还要求版本递增。
- **验收**：`python3 tools/verify/test_serial_console.py --drv build/os_v2.img`（15 步，含 rollback）。

## 硬件 IRQ（Stage 25）关键事实
- **门**：`entry64.asm` 的 256 个 stub **全部**进 `fault_common()`（`cli;hlt`）——所以 32..47 必须换成专用桩（`k64_irq_common`，16 KiB 专用栈，`iretq`）。vector 0xFF 还要一个裸 `iretq` 的 spurious 桩（APIC 一开就可能来）。
- **分发**：`g_k64_irq[16]` 每线一张表（handler/ctx/owner/src/fired），EOI 按 `src` 送 PIC 或 LAPIC。中断上下文**只能数数**，绝不 `serial_puts`（带锁，IRQ 打进去必死锁）。
- **IF 从 Stage 25 起是 1**（`irq_subsystem_init()` 末尾 `sti`）。任何"已知 IF=0"的假设都得改——已经踩过 `cmd_lxguest` 返回后 `cli` 导致驱动永久失聪。
- **`user64_init()` 必须开机调用**：它补 TSS.RSP0；原来只在 `probe64` 里惰性调，没跑过 probe64 时 ring3 来 IRQ 会加载垃圾栈。
- **热重载带 IRQ**：先 `detach`（存 handler/ctx）→ 新 init 的登记先**挪开** → 旧 `unload()` + reclaim → 再放回；失败回挂。`api_free_irq` 必须"无主则不动作"，否则旧镜像的 `free_irq` 会关掉新镜像的门。
- **⚠️ 这台 QEMU 不向 guest 注入外部中断**（不是我们写错）：8259 `IRR=0x01` + IMR 已清 + IF=1 + **ISR 被置位（INTA 真发生）** 但 `gate_entry=0`；IOAPIC GSI2 ExtINT 回读正确也无派发；**LAPIC 定时器 TMCCT 递减但 LAPIC IRR 恒 0**；`qemu -d int` 只有 BIOS 期 `INT=0x08`，remap 后零条 `INT=0x20`。所以 `irq_delivery_selftest()` 开机实测并如实报告，不假装。
- **验收**：`--irq`（8 步）。关键判据 `driver handler ran N time(s) from interrupt context` —— `irqprobe` 用 `int $0x20` 走真实门→桩→分发→**驱动 handler**→EOI，计数由驱动自己在中断上下文数。**先证明链路、再证明硬件**，别把虚拟化限制当自己的 bug。

## Win32 兼容层 D0（协作式 PE）关键事实
- **调用链**：`win64_run()` 加载完 → `compat_pe_start(entry_rva, base)` → 首片 `compat_pe_resume(1)`（跑到第一个让出点）→ 最多 8 片补齐 → 仍在 RUNNING 就交给 `compat_pump()`（`mforms.cpp:3090` 每帧 `compat_pump(4)`）。
- **让出点只有 4 类**：`Sleep` / `GetMessageA,W` / `PeekMessageA` / `ExitProcess`，函数体第一行 `PE_TICK()`（`#define PE_TICK() compat_pe_tick()`，非 64 位编译为空）。没有让出点的 PE 就是同步跑完，这是语义边界不是 bug。
- **`compat_pe_tick` 的 budget 语义**：`budget==0` = 下一个让出点立刻挂起（首片用）；`budget==N` = 过 N 个让出点后挂起。
- **PE 的寄存器上下文必须每槽一份**（`PeContext.ctx`），原来全局单例 `g_pe_ctx` 让 `COMPAT_PE_MAX=4` 实际只能跑一个。
- **退出码必须由 naked trampoline 取 eax**：普通 C 函数 prologue 会冲掉 eax，且 `pending_ret` 历史上从无写入点 → 所有 PE 退出码恒 0。
- **并发保护**：`compat_pe_active()>0` 时 `win64_run` 返回 -8，否则新加载会 `w32_free_image()` 掉挂起 PE 正在执行的镜像。
- **验收**：`./tools/verify/test_pe_fiber_host.sh`（宿主 g++，1 秒，15 条断言，含两次挂起/恢复点/退出码/无让出点/fault 路径）。
- **✅ 机内已验证（Stage 23 起）**：`winapp hello64.exe` → `[app] Hello from Win64 PE!` / `[compat] PE session 1 exited rc=0 calls=1` / `State : exited`，期间桌面继续出帧。

## 串口命令控制台（Stage 23，64 位 headless 的唯一命令入口）
- 64 位内核启动即 GUI（无控制台、输入只有 PS/2），所以 `serial_cmd_poll()` 是 **headless 下调用 `run_command` 的唯一路径**：轮询 COM1 0x3F8 拼行 → `kernel_exec_line()`；输出用 `term_swap_ssh_sink(ser_sink)` 镜像到串口。协议 `[sh] > <cmd>` … `[sh] done`。
- 轮询点在 GUI 帧循环 + 文本模式内外两个循环。**坑**：文本内层循环 break 后 inlen=0，MODE_WRITE 会当成"空行=保存" → 必须 `if (serial_take_ran()) continue;`。
- 自动化：`python3 tools/verify/test_serial_console.py --suite build/os_v2.img`（6 命令/13 正则，含 ring3 正负例 + PE 端到端）。QEMU 侧 `-chardev socket,...,server=on,wait=off`（QEMU 11 不认 `server=nowait`；`-serial file:` 只有输出方向）。

## Linux guest（L2）关键事实
- **guest 内核必须恰好是 `7.2.15+kali-amd64`**（14,545,408 B，`setup_sects=39 payload=20480 init_size=63234048`），因为 `tools/lx/modules/*.ko` 的 vermagic 就是它。用别的内核（如 `linux_root/vmlinuz` 那个 Alpine 6.6.142）会得到 `this_module section size must match` → virtio 全部加载失败 + 跑 `nmi_selftest` 空转 30–200 秒烧穿滴答配额，**看起来像驱动全崩，实际是内核装错**。持久副本在 `tools/lx/kernel/vmlinuz-7.2.15+kali-amd64`（不进 build/），恢复用 `tools/lx/fetch_guest_kernel.sh`（自带指纹校验）。
- **2-vCPU（`0x5025=1`）Linux guest 已通**（commit `45fe60c`）：关键是 ICR 目的解析——Linux 用 **flat 逻辑目的模式**发 IPI（`ICR[11]=1`，此时 `ICR[19:12]` 是**位图** CPU0=bit0/CPU1=bit1，不是物理 apic id），按物理 id 解析会丢掉全部 INIT/SIPI；另外首次 STARTUP 必须按 **vCPU 下标**匹配（AP 的 LAPIC 对象要等 `lx_start_ap()` 里 `lapic_init(idx,idx)` 之后才存在）。`run_linux_guest_smp_kvm.sh` 19/19 含 `CPU1 came up under Linux`。7 条网络/存储脚本仍默认单 vCPU 是**为了快**（2 vCPU 会翻倍 HLT exits、约三倍墙钟），`LXSMP=1` 可开。
- **运行预算常量都是失控保护，不是功能边界**：`LX_EXIT_BUDGET` / `LX_TICK_GOAL`(2e6) / `hlt_cap`(20000，单 vCPU 曾只有 400) 三处都踩过坑。**400 次 HLT 就停**导致 udp 验收在 DHCP+DNS 之后被截断，表现为"网络栈坏了"——怀疑子系统之前先确认运行还在不在。
- NMI 投递已实现（`LX_EVENTINJ_NMI = 0x80000000|(2<<8)`，在 `lx_service_irq()` 里 IF 门控**之前**一次性注入），但最终镜像里 guest 没进 NMI 自检（`nmi_inj=0`），**属"已实现、未端到端激发"**，不要当成已验证。
- 入口：QEMU `-device loader,addr=0x5023,data=1` → `svm_lx_bringup()`；`0x5024` 多 vCPU；`0x5027` virtio selftest。**真机无 loader 写入 → 进不去**，故第 21 阶段新增命令行 `lxguest` 入口。跑完 `outl(0x501,0)`，须带 `-device isa-debug-exit,iobase=0x501,iosize=0x04`。
- 内核盘 IDE 次级 master（`if=ide,index=2`，base 0x170，drv 0xE0）：**只能逐扇区读**，多扇区 READ 静默只返第 1 扇区。
- LX NPT **非 identity**：GPA 0..256MiB → HPA 0x01A00000；GPA 0xC0000000..4GiB → 同一 2MiB 零页。
- cmdline 现行：`console=ttyS0,115200 earlycon=uart,io,0x3f8,115200n8 ignore_loglevel nokaslr no-kvmclock rdinit=/init pci=off maxcpus=<N> nox2apic no_timer_check apic=debug panic=1 loglevel=7 tsc_early_khz=<...>`。**`nosmp` 绝不能出现**（会禁掉整个 APIC 初始化）；`acpi=off` 已移除；`no-kvmclock` 必需（否则 pvclock 除零 #DE）。
- **中断投递必须 EVENTINJ**（VMCB 0x0A8 = `0x80000000|type<<8|vector`）。`int_ctl` 的 V_IRQ 在嵌套下 `injected=3330/eoi=0`，无效。只在 RFLAGS.IF=1 时 armed、每次 exit 清掉。
- **拦截字陷阱**：`VMCB word3(0x00C)` 一个 32 位字同放 HLT(24)/IOIO(27)/MSR(28)/SHUTDOWN(31)，只写 HLT|SHUTDOWN 会清掉 IOPM/MSRPM 生效位 → 端口 I/O 直通宿主，虚拟 8259 收不到 ICW。改配置要连带写 `0x040`/`0x048`。
- MSR_PROT 位图只覆盖 0x0000-0x1FFF 与 0xC0000000-0xC0001FFF，其余 MSR 恒被拦截 → 未知 MSR 读回 0、忽略写。
- MADT + LAPIC timer 已通（`svm/acpi_tables.h:186-321`，TSC-deadline，`lvt_active=0x000400EC`）。
- 网络：VIO1 virtio-net @ `0xC0200200` GSI6（rx q0 / tx q1，仅广告 MAC+VERSION_1）。对端在 VMM 内：`10.0.2.2` 答 ARP/ICMP/TCP:80（`NEXOS-TCP-OK`），无 UDP/DHCP/SLIRP。坑：头长 12 不是 10；IP Total Length 大端；校验和全网络序；回 SYN|ACK 目的 IP 取 `ip+12` 不是 `ip+16`。
- 第 21 阶段新增：`net_rtl8139.cpp`（PCI 8139 驱动）、`lxguest` 命令行入口、LXBLK01 ATA 存储后端（`tools/lx/mkdisk.py` 写 512B 配置块，`LXBLK_SECTORS` 触发）。
- **MSI/MSI-X 不可行（第 20D 定论）**：guest 设备是 virtio-mmio 非 PCI，无 config space 放 capability；收益≈0。勿再立项。
- guest `/init`：不要 `mount("proc")`（挂了输出全消失）；用 `/dev/kmsg` 整行一次写。
- **timer 配额**：VMM 约 10001 个已确认中断后 `stopping the run`；多打日志会烧穿配额导致假 FAIL。

## 常见坑
- **VMRUN 只能走 `svmk_vmrun_raw()`**：`#VMEXIT` 只恢复 RIP/RSP/段+CR，GPR 仍是 guest 值；写成 `clobber memory,cc` 的 inline asm 必崩。全文 `0x0f,0x01,0xd8` 出现次数应恒为 1。
- freestanding 下 `<stdint.h>` 不保证 `NULL`；未用静态函数要 `__attribute__((used))`。
- `is_valid_user_ptr()` 返回 `1` 合法 / 负值拒绝，调用点须 `!= 1`。
- `lx_run_guest` GPR 槽位按架构序（RAX0/RCX1/RDX2/RBX3/…RBP5/RSI6/RDI7）。
- 示例 csproj 必须带 `STANDALONE_APP`，否则 `Forms.cs` 拉进 Desktop/Voice 分支。
- `clr_new_str` 在 mforms_init 阶段返回 0 → 走 C 字符串 API，icall 自测易假绿。
