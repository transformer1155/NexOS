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

## 共享工作区规则
- 未提交暂存会被下一个 commit 卷走；提交一律显式路径，禁 `git add -A`，先 `git status`。各会话占用端口/镜像/文件时先看 AGENT_CHANNEL §5，勿互相覆盖。
