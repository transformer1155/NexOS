# NexOS 项目记忆（精简版 · 2026-12-07）

> 细节按日期见同目录 `YYYY-MM-DD.md`；跨会话协作见 `docs/AGENT_CHANNEL.md`（先读 §1 规则 + §4 看板 + §5 占用 + §6 末 3 条）。

## 构建 / 验收
- 主构建在 WSL `kali-restored`：`MSYS_NO_PATHCONV=1 wsl -d kali-restored -- bash -lc 'cd /mnt/e/NexOS/NexOS && make -j2 build/os_v2.img'`；宿主 Git Bash 无 gcc。改源后 `touch` 防 mtime 滞后漏编。
- 门禁 `make check-k64` 必须 `k64 undefined: 0 (clean)`；出镜像后 `cp -f build/os_v2.img E:\NexOS\webemu\os_v2.img`。异步编译 `tools/async_build.ps1 start|status|wait`。
- 常用验收：`test_serial_console.py --suite`、`--irq`、`--drv`、`test_pkgexec.py`、`test_winsrv.py`、`test_badptr64.py`、`make uefi-test`。KVM 缺 `/dev/kvm` 先 `modprobe kvm_amd`。

## 内核 / 用户态
- 64 位内核 `.attic64/kernel64.cpp` + MiniCLR `.mex`；icall 名逐字一致，`CLR_MAX_ICALLS=384`、`CLR_MAX_VMS=12`。identity-map（physical==virtual）。像素 `0x00RRGGBB` 无 alpha；VBE 描述符 0x5000；SFS≈9.96MB；应用清单真源 `sfs_files/packages.man`（由 packages/*/manifest.json 生成）。
- ring3：`PML4[1]` 私有子树 VA `0x8000000000..0x8000200000`；`Sys64Regs` 按 push 逆序（r15..r8,rdi,rsi,rbp,rbx,rdx,rcx,rax,rip,cs,rflags,rsp,ss）。syscall 1/4/20；用户指针逐页查 present+PG_USER；TLB 刷新必须 `mov %reg,%%cr3`。
- IRQ：32..47 用 `k64_irq_common` 专用桩，`g_k64_irq[16]`，中断上下文只计数不打串口。IF=1；`user64_init()` 必须开机调。TCG 不投递外部 IRQ；KVM+IOAPIC FIXED 可投递硬件 tick，`nexos_tick_is_hardware()` 时勿软件补 tick。
- 每进程内核栈 / PML4 / TSS.RSP0 已通。抢占 P3a：IRQ 出口用 `k64_irq_dispatch_c()` 返回目标 `PreemptCtx` 帧指针，汇编切栈 `iretq`；`PreemptCtx` 168B 与推栈序一致。
- 串口 console 是 headless 唯一命令入口（0x3F8 轮询 → `kernel_exec_line()`，`[sh] > ... [sh] done`）；文本模式内层 break 后必须 `if (serial_take_ran()) continue;`。

## 包 / GUI / 兼容层
- `pkgexec_run()` 复用 `cmd_probe64`；0x0100 syscall 段转 `pkg_syscall(nr,a0,a1,a2)`（仅 3 槽）；WIN_CREATE 把 w/h 打包进 a1；SURFACE_BLIT=0x0123，ATTACH/COMMIT 尚 -ENOSYS。
- winsrv ≤8 窗、句柄 1 基、按 owner 校验；blit ≤1MiB；合成每帧无条件做（dirty 清零会让窗口第二帧消失）。验收 `test_winsrv.py` 判据暗/红像素占比 >55%。
- Win32 兼容层 D0 协作式：让出点仅 Sleep/GetMessage/PeekMessage/ExitProcess；`compat_pe_tick` budget 0=下一个让出点挂起；退出码由 naked trampoline 取 eax；`compat_pe_active()>0` 拒绝新加载。
- 文本控制台字体已换 FreeType 引擎：`fb_console_render` → `vec_glyph()`（`src/gui/font_engine.cpp`），80x25 栅格不变、单元格放大到 16x28（`fb_console_layout()`），引擎未就绪退回 8x16；**`vec_glyph()` 缓冲只活 2 次调用**（逐格立即画）。
- 桌面 guest 会话用**本机键盘**：`g_lx_kbd_live` → `lx_kbd_poll` 轮询 i8042(0x64/0x60) → `g_lx_liveq`（guest 0x620）；IOPM arm `0x60` 应答 0 防抢键，`0x622` 报有键盘，**桌面会话忽略 LXC1 命令块**，双击 F12 退出（此时停用 `lx_host_esc_poll`）。guest 内 nxsh 未知行走 `sh -c` → 任意 busybox 命令可跑；仍缺宿主→guest 命令通道、9p 可写、常驻会话、全屏程序 stdin。
- 桌面 "Linux" 图标（`nexos.app.linux`，cap `VM_GUEST`）调 `NEX_SYS_LXGUEST=0x0184`，帧尾 `nexos_lx_guest_request()` → `lx_guest_run()`；guest 上屏靠 IOPM arm `0x3F8..0x3FF` + `term.put_char` 镜像，`fb_console_set_guest_owns()` 允许 gui_mode 下全屏 guest 画屏。**guest 返回后就地重建合成器桌面会 vCPU 三重故障**（已验证 3/4），故先 `gui_exit()` 交屏，返回后停文本控制台，登录后 `gui` 回桌面。`0xCF9` 不可整体 arm（0xCF8 dword 跨越）。验收 `tools/pkg/test_linux_app.py`（需 WSL），见 AGENT_CHANNEL M-052/M-053。

## Stage 5 SMP（全链路已验，2026-12-09）
- AP 地基已修：trampoline 用 `rbx` 存跳 C 目标（`mov al,'Z'` 曾污染 rax 低字节 → 跳进 ap_main 中间 triple fault），等长替换。KVM `-smp 2` + `0x5029=1` 3/3 `1234ZMDEAB` + `online cpus=2`。
- **主体已做**：`smp64.h` 的 `cpu_index`/`smp_rq_*`/`smp_send_ipi`/`smp_load_balance` 全落地；runqueue 只存 `g_sched` slot（不复制进程状态），带 spinlock/push/pop/remove/steal/least-loaded 选核；BSP tick 平衡队列并发 RESCHED IPI；`pkg_sched_launch()` 按目标 CPU 入队，reap 时 `smp_rq_remove()`。
- IPI：`0x50` RESCHED / `0x51` TLB shootdown 有独立 IDT 门、按 LAPIC ID 选 per-CPU 栈、C dispatcher、EOI、`iretq`；AP 会 `lidt+sti`。64 位 MMIO 裸 `[0xFEE00020]` 会符号扩展 → #PF，必须先装 64 位寄存器；ESR=0x280（0x370 是 LVT_ERROR）。
- `--irq` 旧断言过期：KVM 下 IRQ0 被系统时钟占用且 IOAPIC fixed 路由故意屏蔽 PIC。测试驱动改 IRQ1，`irqprobe [line]` 可选向量，`irqstat` 的 `armed` 按实际路由读 IOAPIC RTE。
- **user64 per-CPU 已做**：`g_uctx`/栈深/`g_exit_code`/`g_exit_quiet`/`g_exit_mode` 按 CPU 索引；`pkg_current` 改为 `g_current_cpu[MAX_CPUS]`（`pkgcur <cpu> <id|->` 是 headless 断言面）；8 个 TSS（0x28 + 0x48..0xA8，112 B stride，limit 107），AP 重载 BSP GDT 后 `ltr` 自己的 TSS，IST1 给 8 个 TSS 全写。`smp_init()` 必须放在 `heap_init()` 之后，否则 AP 的 `kmalloc` 分配 RSP0 栈全失败。AP 启动窗口 `g_ncpus` 仍是 1，必须用 trampoline 的 `idx` 调用 `user64_init_cpu(idx)`/`k64_ap_tss_load(idx)`，不能用 `cpu_index()`（会返回 0 → 装 BSP busy TSS → triple fault）。
- **AP 真正跑 ring3 已做**：`pkg_sched_tick_cpu(cpu)` 只 tick 该 CPU 拥有的 slot（BSP 走 cpu0，AP 走 `ap_sched_loop`）；`k64_ap_enter()` 切到独立 16 KiB AP 栈（RSP0 留给陷阱），空闲 `hlt` + IPI 唤醒 + 200000 pause 节流；slot 迁移由 `pkg_sched_on_move()` 同步 `g_sched[].cpu`。`user64_exec` 在 iretq 前按 CPU 累加 `u64run`，`SYS64_EXIT` 累加 `u64sys`，`smpstat` 可断言。COM1 的 `serial_puts`/`ser_puts`/`ser_sink` 与 ring3 `SYS_WRITE` 必须共用 `serial_lock_acquire/release()`，否则字节交错会打散 `[sh] done`。`cmd_pkgcur` 曾因不在拷贝末尾补 NUL 把 `calc` 变成 `calcpad`。
- 全套 8 项回归绿（`test_smp5`、`--suite`、`--irq`、`--drv`、pkgexec、winsrv、badptr64、`check-k64`）。`test_smp5` 现断言 `cpu0 tr=0x28 rsp0=0x30` / `cpu1 tr=0x48 rsp0=0x60`、两侧 `g_current` 不同、`cpu1 u64run/u64sys>0`、两个 payload ticks>0。
- 隔离镜像 `build/stage5_src/build/os_v2.img` 31,063,040 B，sha256 `1d27c9f9…685b7beb`，已同步主 `build/os_v2.img` 与 webemu；`k64 undefined: 0 (clean)`。详见 AGENT_CHANNEL M-033~M-040。
- 仍未做：整树仍被在途 `net/` + `kernel64_threads.cpp` 阻塞（按 R4 不丢弃，验证走隔离树）；winsrv 窗口表本身无跨核锁，GUI 尚不建议多核密集写同一窗口；MLFQ/抢占全局态仍只在 BSP 更新。

## Linux guest（L2）
- guest 内核必须 `7.2.15+kali-amd64`；换内核会让 virtio 模块 vermagic 不符。2-vCPU 要按 flat 逻辑位图解析 ICR 目的地；首次 STARTUP 按 vCPU 下标匹配。
- 中断投递必须 EVENTINJ（`0x80000000|type<<8|vector`），仅 IF=1 时 armed。VMCB word3(0x00C) 同时管 HLT/IOIO/MSR/SHUTDOWN，改它要连带写 0x040/0x048。NPT 非 identity：GPA 0..256MiB→HPA 0x01A00000。
- 网络 virtio-mmio @0xC0200200，对端 10.0.2.2；无 UDP/DHCP/SLIRP。MSI/MSI-X 不可行（非 PCI）。guest `/init` 不 mount proc，用 /dev/kmsg 整行写。
- `build/lx/` 会被外部清空：内核本体常驻 `tools/lx/kernel/vmlinuz-7.2.15+kali-amd64`（指纹 setup_sects=39/payload=20480/init_size=63234048，14,545,408 B），恢复时 cp 到 `build/lx/vmlinuz`，再 `bash tools/lx/build_initramfs.sh` 重建 initramfs.cpio。`run_lx_regressions_parallel.sh -P 4` 全套 10 项（含 9p）约 20 分钟。
- **NMI 端到端已验（2026-12-11）**：guest 用 perf/PMU NMI watchdog 不发 ICR mode=4，旧"拦截 ICR→latch→EVENTINJ"链路是死路径，基线 `nmi_inj=0` 属预期。现已新增两条主动注入路径：headless `lxinject nmi <vcpu>`（shell 注册 + VMRUN 循环内 COM1 扫描 `lx_host_cmd_poll()`，因为 guest 运行期间 shell 被阻塞）与 guest 端口 `0x624`（nxsh `nmi <vcpu>`，OUT vcpu），二者都 latch `nmi_pending`，由 `lx_service_irq()` 在下次 VMRUN 前写 EVENTINJ(type=NMI)。guest 侧 boot.sh 打 NMI baseline、nxsh 打 before/after `/proc/interrupts` NMI 行；实测 `NMI: 0→1`、内核 `Uhhuh. NMI received`、VMM `nmi_cmd=1 nmi_inj=1`。验收脚本 `run_linux_guest_nmi_kvm.sh` 与 `test_lxinject.py` 全 PASS。
- **SVM INTERCEPT_NMI 语义（实测纠偏）**：QEMU flag `0x502A=1` / `lxinject intercept on` 置 VMCB word3 bit 1（日志 `W3=0x99800002`），但 **EVENTINJ 注入的 NMI 绕过该拦截位**：guest 仍消费、计数 +1、`nmi_exit=0`。拦截位管物理外部 NMI，注入事件在 VMRUN 入口直接进 IDT。**不要拿 `nmi_exit>0` 当注入验收条件**；guest `/proc/interrupts` 才是判据。`nmi_exit`/`nmi_int` 只是诊断列。
- UDP 用例（`run_linux_guest_udp_kvm.sh`）是本套里唯一脆弱项：guest 常卡在 `busybox nslookup`（VMM 侧 DNS answer 已发但 guest 未取到），历史上靠 `hlt_cap` 400→20000 才稳定。若单独 FAIL 且 DHCP/DNS query 正常，优先判为时序而非回归。
- **virtio-9p 已通（2026-12-12）**：第三个 virtio-mmio `dev 9` @ 0xC0200400/0x200/GSI 7，tag `nexosshare`，只读、扁平单层。三条硬事实：① guest 请求链 = 1 可读描述符 + **1..N 可写描述符**（回复被内核拆成头部段+数据段），回复必须**散射**回各段，否则 Treaddir 吐 0 字节；② 主通道从盘 LBA 模式是 **`0xF0`**，`0xB0` 是从盘+CHS 必 ERR|DRDY；③ MKFS 磁盘槽 32B ≠ 内核 `FileEntry` 36B，`parent` 在偏移 30（`'<20sIIBxH'`）。ACPI 表由 `svm/nexos_lx.dsl` + `tools/lx/aml_to_header.py` 生成，别手改字节数组。guest 只在 sysfs 报 `0x0009` 时 insmod 9p 栈。
- **常驻 guest（2026-12-12，M-054）**：`svm_lx_bringup` 拆成 `svm_lx_setup/pump/report/teardown`，`svm_lx_pump(slice_us)` 返回 PAUSED 时 VM 原样留在内存 → 新命令 `linux start|run <cmd>|stop|status` 在同一台已开机的 guest 里连跑多条命令（宿主→guest 用 0x620 队列 + `0x01` 前缀，guest `/init` 回 `__NXRC=<n>__`）。四条铁律：① `g_lx_vkbd_len` 必须在 setup **之后**清零（setup 重读磁盘 LXC1 块）；② 启动前 `gui_exit()`（合成器在 guest 后重绘会三重故障）；③ pump 入口见 `g_lx_guest_bye` 直接返回 DONE（不能再 VMRUN 一个正在关机的 guest）；④ 0x3F8(printk) 只镜像不捕获、0x621(nxsh) 才捕获。本镜像裸启动 QEMU 就记 2 次 `CPU Reset`，判据写"不再增加"。验收 `tools/pkg/test_linux_resident.py`。**M-055 流式化**：`g_lx_cap_stream` 取代死旗标 `g_lx_cap_quiet`，0x621 字节在 `lx_con_put()` 直接 `term.put_char()`，小状态机只吞整行 `<digits>__` 的 `__NXRC=` 框架行（误匹配原样吐回）；帧/rc 由 stream 状态机记，不再查会回卷的 ring；`lx_pump_until` 加 `want_frame`，run 超时 180s→30min。**命令行长度**：`run_command()` 的 `normline[HIST_LEN]`(80) 把命令截到 79 字符，已改 `SER_LINE_MAX`(256)，guest `tools/lx/init.c` 的 `line[160]`→256 且必须重建 initramfs。不要在 repaint 中打 COM1 诊断（会撕开 guest 的 0x3F8 行），改为结束后打一行 `[LX] stream paints=N first=Xms end=Yms`。验收 26/26（sleep 期间截图满屏输出、首帧 328ms / 结束 8488ms）。**guest 启动边界**：TCG QEMU 与 webemu（CPUID 强制 SVM=0）都没有 VMRUN，且必须另挂 `tools/lx/mkdisk.py` 生成到 `if=ide,index=2` 的 guest 盘；只挂 `os_v2.img` 会 `cannot read the kernel disk`。正确参数抄 `test_linux_resident.py`（`-enable-kvm -cpu host` + 两块盘）。`lx_guest_run()` / `cmd_linux start` 失败时已回滚 `g_lx_manual_used`，否则一次失败会吃掉 one-shot、连重试都拒。**测试镜像陷阱**：`test_pkgexec.py`/`test_winsrv.py` 默认 `/tmp/pkgexec.img` 旧盘，必须传 `build/os_v2.img`；`test_serial_console.py --suite` 开关要在镜像路径前。
- **smp 用例超时陷阱**：`run_linux_guest_smp_kvm.sh` 满速也要 ~543s，默认超时已 600→1200。被 SIGKILL 时表现为 5 条假 FAIL（`[LX] result:`/`apic:`/`irq:` 缺失）——因为 VMM halt 握手要求所有 vCPU 停同一 exit 点且 300 pass 无中断注入，2 vCPU 下另一核一直吃 timer，握手本就不易成立。**判 FAIL 先看 guest 是否早已 `System halted`，别当回归**。
- net/ 模块化栈（`net/*.cpp`）是未完成的另一条任务线：5 文件 144+ 编译错误，未进 KERNEL64_OBJS；`net.cpp` 已回退到 Stage 21 自洽单体栈（不 include net/*.h、不调 new_handle_*/net_stack_*），改这些前先看 AGENT_CHANNEL M-045。

## 共享工作区规则
- 未提交暂存会被下一个 commit 卷走；提交一律显式路径，禁 `git add -A`，先 `git status`。各会话占用端口/镜像/文件时先看 AGENT_CHANNEL §5，勿互相覆盖。
