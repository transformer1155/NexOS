# NexOS 现代化路线图（2026-12-06 立项）

> 目标：把 NexOS 从"垂直打通很深、水平覆盖很窄"的教学/研究型系统，推进到能跑在真机、
> 能承载真实工作负载的现代操作系统。**UEFI 是全程引导方式，不是可选路径。**

## 阶段 0：UEFI 引导（已完成，2026-12-06）

`make uefi` → `build/os_uefi.img`（GPT + ESP + 裸 kernel64 + 裸 SFS），
`make uefi-test` → `tools/verify/test_uefi_boot.py`。

修掉的两个真问题：

1. **GCC ≥ 15 让 UEFI 引导器编译不过**。`"Nd"(0x3F8)` 在旧 GCC 上落 `%dx`，
   在 GCC 16 上 gcc 把 int 常量装进 `%edx` 传给约束，gas 报
   `operand type mismatch for 'out'`。修法：端口操作数强制转 `unsigned short`。
   涉及 `uefi/bootuefi.c:136`（SERIAL_PUTC）与 `uefi/efi_min.c:32`（serial_putc）。
2. **GPT 布局碰撞**。`tools/make_gpt_uefi.py` 里 `SFS_LBA` 停留在 4096，
   而 kernel64 已长到 5395 扇区（2048+5395=7443），直接压到 SFS 上。
   SFS 改为 7680（**必须等于 Makefile 的 SFS_LBA**，因为 `Sfs::init()` 不认固件），
   ESP 改到 20480。

验收链：OVMF → BOOTX64.EFI 打印 banner → `[GOP]` 取到帧缓冲 → kernel64 起来 →
串口控制台**能回答命令** → screendump 像素方差 ≥ 8（不是白屏）。

---

## 阻塞已解除：硬件中断现在真的会进来（2026-12-06）

原来的结论是"这台 QEMU 不向 guest 投递任何外部中断"。**这个结论是错的**——
它把"TCG 模式不注入"当成了"硬件不行"。加上 `kvm` 组权限后同一份镜像立刻通过：

```
[K64-IRQ] self-test: line 0 delivered via IOAPIC fixed delivery, GSI=2 vector=32 (ticks seen = 4)
[K64-IRQ] system clock armed on IRQ0 (hardware tick)
[K64-IRQ] clock check: ticks=8 in one window (~10 expected at 100 Hz)
```

### 三条结论

1. **投递路径是 IOAPIC fixed delivery**：不是 LINT0 虚拟线、不是 GSI2 ExtINT、
   也不是 legacy PIC 模式。三者在本机都被实测排除，只有 IOAPIC 给真实向量的那条通。
2. **TCG 与 KVM 的中断注入行为不同**，所以任何依赖硬件中断的验收都必须在 KVM 下跑。
   串口套件已加 `NEX_KVM=1` 开关（`tools/verify/test_serial_console.py`）；默认不开，
   因为 KVM 下每个端口 IO 都是一次 VM exit，ATA PIO 读内核会慢到几分钟。
3. **EOI 必须送给真正抬线的控制器**。本轮修掉的第四个真 bug：IOAPIC fixed 路由下
   中断的 in-service 位在 **LAPIC**，若照旧往 8259 发 EOI，vector 32 永久阻塞，
   每条线只响一次——表现和"驱动死了"一模一样。`IRQ_SRC_IOAPIC` 就是为此新增的。

### 现在系统有了时钟

`g_k64_ticks` 是全局单调计数器：有可投递中断时由 IRQ0 的 handler 推进（实测 ~80 Hz
对应 PIT 100 Hz 设置），否则由帧循环推进。`irqstat` 末尾的
`[irq] clock ticks=N hw=0|1` 明确报告是哪一种。开机还会跑一个 100 ms 测量窗，把
"挂上了但不动"这种最坏的失败模式当场暴露，而不是留到后面某个超时集体挂死。

---

## 阶段划分（依赖顺序）

### 阶段 1：中断投递 + 抢占式调度
- ~~先让 timer tick 真的进来~~ **已完成**：IRQ0 上挂的是内核自己的时钟
  （`k64_clock_tick`），~80 Hz 实测连续计数；`irqstat` 报 `clock ticks=N hw=1`。
- 剩下的就是抢占本身。设计已经定型，因为不改它就必然踩两个坑：
  1. **每进程内核栈**。现在 `user64_res_tick()` 在调用者（帧循环）的栈上跑
     `user64_exec()`，所以进程被抢占后它的内核栈帧会被下一个进程覆盖；进程以后
     真正退出时就会返回进垃圾。必须给每个 sched 槽一份内核栈，并在切换时写
     `TSS.RSP0`（`user64_init()` 现在只写一次）。
  2. **IRQ 出口换栈**。`entry64.asm` 的 `k64_irq_common` 现在固定
     `mov rsp, [rsp]` 回到被打断的栈。要抢占就必须让 `k64_irq_dispatch_c()`
     返回"该用哪个 frame"，asm 采用返回值再 `iretq`；帧本身存进每槽的
     `PreemptCtx`（15 个 GPR + vec + err + rip/cs/rflags/rsp/ss）。
- `pkg_sched_tick_impl()`（`src/pkg/pkgexec.cpp:2013`）现在是**每帧一次的协作式轮转**，
  进程必须自己 yield；一个不 yield 的 payload 直接卡住整个 UI。
- 目标：`pkg_sched` 改成就绪队列 + 时间片 + 由 tick 驱动的抢占；`proc.cpp`
  从"Foundation 0 无调度器"变成真正的进程表（状态机 RUNNING/READY/SLEEP/WAIT）。
- 验收：两个都不主动 yield 的 payload 同时跑，UI 仍然响应；`pkgs ps` 显示两者
  的时间片都推进。

### 阶段 2：内存管理（按需分页 / CoW / 回收）
- 现状：`pmm_alloc_range` 区间分配 + identity map，进程创建时整段预映射。
- 目标：page fault (#PF) 驱动的按需分配、`fork()` 用 CoW、页回收、每进程内存上限；
  数据页置 NX 位做 W^X；用户态栈自动增长。
- 无需中断，**可以先做**。
- 验收：`probe64` 新 payload：touch 未映射页 → 内核补页 → 继续执行；fork 后
  双方写同一页触发一次 CoW 且物理页计数 +1；越界写仍被拒（现有 badptr 套件不回归）。

### 阶段 3：持久化可写文件系统
- 现状：`vfs.cpp:62` 明确 "SFS 只读 + RAMFS 易失"，重启即丢。
- 目标：SFS 加写入（空闲位图 + 追加式日志/两阶段提交），或新增一个独立可写卷；
  `VFS` 增加 `sync/fsync`；断电一致性有最小保证。
- 硬件层仍是 IDE PIO（`ata` 逐扇区），够用；AHCI/NVMe 另立。
- 验收：写文件 → 重启 → 读回一致；人为在写中途 kill 掉 QEMU，重启后 fsck 通过。

### 阶段 4：设备驱动覆盖（真机可用性）
- **USB 栈（UHC I/EHCI + HID + Mass Storage）**：今天的真机上没有 USB 键盘鼠标，
  内核完全收不到输入。这是"上真机"的第一道墙。QEMU 可用 `usb-kbd`/`usb-storage` 验证。
- **AHCI / NVMe**：替代 IDE PIO。
- **ACPI**：电源键、睡眠/唤醒、温度、电池。
- **GPU**：先做 2D 加速 + 真正合成（当前全是 CPU 软件绘制）。

### 阶段 5：SMP 真正并行
- `smp_impl64.o` + `ap_trampoline.o` 已链入，AP 能起来打印 "CPUx online"，
  然后 **park 在 halt 循环**。没有 per-CPU runqueue、没有 IPI 调度。
- 依赖阶段 1（没有稳定 tick 就没有 per-CPU 调度）。

### 阶段 6：用户态线程与同步原语
- 现状：只有 D0 协作式 fiber（4 类让出点），语义上等于 Windows 3.1。
- 目标：`clone`/线程、futex、mutex/condvar/semaphore、TLS。
- 依赖阶段 1（抢占）与阶段 2（栈按需增长）。

### 阶段 7：安全链
- 用户账户/认证（内核侧现在没有 uid 表，`perm64` 只做 capability 位）。
- 驱动签名强制（`K64_PLUGIN_CORE` 目前是"能检测恶意"，不是"能拒绝"）。
- ASLR、系统调用过滤、审计日志。

---

## 约定

- 每个阶段都必须有**可自动化的验收门**，且加进 `test-all`。没有门的功能视为未完成。
- BIOS 与 UEFI 两条引导路径都要过同一套门（`make test` + `make uefi-test`）。
- 存量门禁不得回归：`test_winsrv.py` / `test_pkgexec.py` / serial `--suite --drv --irq` /
  `test_badptr64.py` / `test_pe_fiber_host.sh` / `check-k64`。
