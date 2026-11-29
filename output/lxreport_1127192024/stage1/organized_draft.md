# 真实 Linux Guest：bzImage 加载 · boot_params · 中断控制器 · 多 vCPU

日期：2026-11-21　构建通道：WSL kali-linux　测试环境：QEMU + KVM（嵌套 AMD-V）
测试内核：**Linux 7.2.15+kali-amd64**（Debian/Kali，非自己裁剪的内核）

---

## 0. 一句话结论

**一个未修改的原版 Linux bzImage，在 NexOS 自己实现的 SVM VMM 里完成了完整引导，
一路跑到用户态 `/init` 并打印出日志。** 这条链路里没有任何“假装”：
bzImage 的 setup header 是真解析的，boot_params 是真构造的，NPT 是把 guest PA
重定位到 host PA 的真四级页表，进入 64 位入口前只靠一条 trampoline 补齐
VMCB 无法承载的 GPR。

```
[    0.660000] Memory: 199932K/261752K available (19246K kernel code, ...)
[    1.024000] clocksource: Switched to clocksource refined-jiffies
[    2.112068] Run /init as init process
[GUEST-INIT] ===== NexOS Linux guest: user space is alive =====
[GUEST-INIT] pid=1 running /init from the initramfs
[GUEST-INIT] argv[0x0000000000000000] = /init
```

验收脚本 `tools/verify/run_linux_guest_kvm.sh`：**8/8 PASS，ACCEPTANCE_RC=0**。
Route B 旧阶段（0x5022）回归：**10/10 PASS**，未被本次改动影响。
多 vCPU（0x5024）：**5/5 PASS，连续 10 次 `ACCEPTANCE_RC=0`**。
`svm/lx_boot.h` host 单测：**36/36 PASS**。

---

## 1. 五层栈与它意味着什么

```
Hyper-V (L0)
  └─ WSL2 KVM (L1)            ← 真正的硬件虚拟化在这里
      └─ NexOS (L2)           ← 我们写的 64 位内核，自己在跑 SVM
          └─ VMCB/NPT (L2 提供的虚拟化)
              └─ Linux 7.2.15 (L3)  ← 本次跑起来的 guest
```

也就是说这次不是“在 Linux 上跑一个 VMM”，而是**在已经是 guest 的内核里再虚拟化一层**，
并且 L3 跑的是一整个现代 Linux。所有下面这些坑都是这个栈形状造成的。

---

## 2. 做了什么

### 2.1 bzImage 解析（`svm/lx_boot.h`，host 单测 36/36 PASS）

纯 inline 头文件，内核与 host 单测共用同一份逻辑（`svm/test_lx_boot.cpp`，
对拍 `svm_boot_params.h` 的 `static_assert` 布局）：

| 字段 | 偏移 | 实测值 |
|---|---|---|
| boot flag | 0x1FE | `0xAA55` |
| setup_sects | 0x1F1 | 39 → payload 从 20480 开始 |
| "HdrS" | 0x202 | `0x53726448` |
| version | 0x206 | 0x020F (2.15) |
| code32_start | 0x214 | 0x00100000 |
| kernel_alignment | 0x230 | 0x00200000 |
| xloadflags | 0x236 | 0x7F（含 `XLF_KERNEL_64`）|
| pref_address | 0x258 | 0x01000000 |
| init_size | 0x260 | 63234048（60.3 MiB）|

拒绝路径也单测过：坏 boot flag / 缺 HdrS / setup_sects 越界 / 协议 < 2.00 /
init_size=0 / 非 64 位内核 / code32 未对齐，共 7 种。

### 2.2 内核盘的读取（为什么只能一扇区一条命令）

内核放在 **IDE 次级通道 master**（`if=ide,index=2`），和 NexOS 自己的启动盘
（primary master）物理隔离。14.5 MB 走 ATA PIO：

- 试过 `READ SECTORS count=128` 批读，**抽样校验抓到数据与逐扇区重读不一致**，
  于是整条快路径被删掉，只保留每扇区一条命令 + `rep insl`（32 位传输，比 `insw`
  少一半端口访问）。
- 现在的代价是约 60 秒加载时间（双重嵌套下每次端口访问都是一次 VMEXIT），
  但**正确**。加载完成会打印 `bulk read`/进度行，完成后才进入 VMRUN。

### 2.3 NPT 重定位（这是必须的，不是优化）

Linux 要求在 0x100000 加载，而 0x100000 正是 NexOS 自己的代码段。
所以 LX 模式的 NPT 不是 identity map，而是：

```
guest PA 0x00000000 .. 0x10000000  ->  host PA 0x01A00000 .. 0x11A00000   (128 × 2MiB)
guest PA 0xC0000000 .. 0xFFFFFFFF  ->  同一个 2MiB 零页（“设备不存在”语义，读回 0）
```

第二行是必需的：Linux 早期无条件探测 `0xFED00000`(HPET)、`0xFEC00000`(IOAPIC)、
`0xFEE00000`(LAPIC)。这些地址没有设备，若留空就是 NPF；而我们没有指令解码器无法
模拟。**把整段高位 1 GiB 别名到一页零内存**，正好等价于“设备不存在，读回 0”，
Linux 于是安静地判定没有这些设备。

### 2.4 boot_params / E820 / initrd

- 零页放在 **GPA 0x00090000**，把 bzImage 自带的 123 字节 `setup_header` 原样拷进去，
  再覆盖 bootloader 该写的字段：`loadflags |= LOADED_HIGH|KEEP_SEGMENTS`、
  `type_of_loader=0xFF`、`cmd_line_ptr`、`cmdline_size`、`ramdisk_image/size`。
- E820 四条：`0..0x9FC00` RAM、`0x9FC00..0xA0000` reserved、`0xF0000..0x100000`
  reserved、`0x100000..256MiB` RAM (Linux 实测 `199932K/261752K available`)。
- initrd：盘上 LBA 32768 处是自描述块（`LXR1` + u32 size + 填充），后面接 newc cpio。
  加载到 **GPA 0x05000000**。`tools/lx/init.c` 静态编译成 746 KiB，`mk_initramfs.py`
  按 newc 规范打包。

### 2.5 64 位入口（VMCB 承载不了的寄存器）

`XLF_KERNEL_64` 置位，所以直接进 `code32_start+0x200`。协议要求
`RSI = boot_params`、`RBX = RBP = 0`，但 **SVM 的 VMCB 只保存 RAX 和 RSP**，
其余 GPR 是宿主的物理寄存器，VMM 无法从 VMCB 里设置。

解法：在 guest RAM 的 GPA 0x1000 放一条 26 字节的 trampoline：

```
48 BE <imm64>   movabs rsi, 0x90000      ; boot_params
31 DB           xor    ebx, ebx
31 ED           xor    ebp, ebp
48 B8 <imm64>   movabs rax, 0x100200     ; 内核 64 位入口
FF E0           jmp    rax
```

VMCB 的 RIP 指向 trampoline，trampoline 自己把 RSI/RBX/RBP 摆好再跳进内核。
这样宿主侧一行寄存器操作都不需要。

### 2.6 中断控制器：虚拟 8259A + V_IRQ 注入

`lx_pic_write/lx_pic_read` 实现了完整的 8259 语义：ICW1..4（单/级联）、
OCW1 屏蔽字、OCW2 EOI（清最高 ISR）、OCW3 读 ISR/IRR 选择。
IOPM 只拦截 **0x20/0x21/0xA0/0xA1** 四个口 —— 这样 guest 的 PIC 写入不会落到
QEMU 的真 PIC 上（否则真 PIC 的 IRQ0 会被注入到 **NexOS 自己**身上）。

投递走架构正道：往 VMCB `int_ctl`(0x060) 写 `V_IRQ | vector`，VMRUN 装载，
CPU 在 guest IF 允许时抛出。宿主侧只需在每次 VMRUN 前后 arm/observe。

**实测结果要如实说明**：`pic_writes=0`。也就是说这个 7.2.15 内核在
`acpi=off` 下选择了

```
APIC: Switch to virtual wire mode setup with no configuration
```

这条路径，**从不发 ICW 序列**，因此整套 PIC 模拟虽然已接线、却没被 guest 触发。
它的价值是“guest 一旦要中断，管线在”和“真 PIC 不再被污染”；要看到它真的搬运
中断，需要一个会主动编程 8259 的 guest（或补上 IOAPIC/LAPIC 模型让内核走正常路径）。

### 2.7 多 vCPU：两套 VMCB + 两套 NPT + 轮转

`0x5024` 模式建两套完全独立的 VMCB + 各自一套 NPT + 各自 2 MiB RAM 窗口，
轮流 VMRUN。每个 vCPU 的 stub 从**自己的**“设备寄存器”页读 id 并记下来，
所以能证明两个地址空间是真的隔离。

```
[MC] vcpu0: VMCB=005E4000 nCR3=005E6000 RAM=01A00000
[MC] vcpu1: VMCB=005E9000 nCR3=005EB000 RAM=01C00000
[MC-D] v0 cr0=80000031 cr3=00004000 cr4=00000020 efer=00001D00 rflags=00000002 rip=00001000 rsp=00002800
[MC-D] v0 nctl=00000001 ncr3=005E6000 asid=00000001 w3=81000000 iopm=01600000 msrpm=01620000
[MC] vcpu0: runs=8 halts=8 counter=8 runs_seen=8 id_seen=AA000000
[MC] vcpu1: runs=8 halts=8 counter=8 runs_seen=8 id_seen=AA000001
[MC] two VMCBs, two NPTs, round-robin scheduling: OK
```

`mc_dump_vmcb()` 是这一节留下的资产：VMRUN 是**架构层面**校验 guest 状态的指令
（CR0.PE/PG、EFER.LME/LMA、nCR3 对齐、base PA 对齐…），一旦它 #GP，串口上这几个
数字就是全部诊断面，比事后猜要快得多。

**它曾经不稳定，根因已定位并修掉**——见第 3 节最后一行。
修复后连续 10 次 `run_multi_vcpu_kvm.sh` 全部 `ACCEPTANCE_RC=0`（5/5 PASS）。

---

## 3. 踩过的坑（都是真实故障，值得写下来）

| 现象 | 根因 | 修复 |
|---|---|---|
| `bzImage parse failed rc=3` | 多扇区 READ 只填了第 1 扇区，其余为 0，还报成功 | 改逐扇区 + `insl`，删掉批读 |
| 三重故障 @ rip=0x1000 | guest 页表建在 PMM 帧里，CR3 却指向 GPA，CPU 走到的是内核镜像字节 | 页表搬进 guest RAM 顶部，CR3 指向自己的 GPA |
| `pvclock_tsc_khz+0x17` #DE | CPUID 仍报告 KVM（SVM 不能拦 CPUID），内核用嵌套 KVM 给的 `tsc_to_system_mul=0` 做除法 | cmdline 加 `no-kvmclock` |
| NPF @ GPA 0xFED803C0 | HPET/PCH MMIO 探测，无设备即无映射 | 高位 1 GiB 别名到零页（读回 0） |
| `#VMEXIT code=0x84` | STGI/CLGI/WBINVD/MONITOR/RDTSCP 这类指令在 SVM 下可被拦截 | 通用“无害指令跳过”，RDTSCP 真执行后回填 |
| 4 分钟才加载完 | 每扇区 ~8ms（双重嵌套端口访问 = VMEXIT） | `rep insl` + 加载不在关键路径上 |
| 内核走到 `VFS: Unable to mount root fs` | 没有根文件系统 | 加自描述 initrd 块 + 静态 /init |
| 多 vCPU 时好时坏，第一次 VMRUN 处宿主 `#GP`（vec=13） | **`#VMEXIT` 只恢复 RIP/RSP 和段/控制寄存器**，其余 GPR 仍是 guest 的值。原来 VMRUN 写成 inline asm 且 clobber 只列了 `memory,cc`，编译器把活指针放在 RBX/R12 里，一返回就成了垃圾 | 把 VMRUN 收敛成唯一的 `svmk_vmrun_raw()` 汇编函数：push/pop 六个 callee-saved 寄存器，CF 存进全局。函数调用的 ABI 本身就把 caller-saved 当成已破坏，问题自然消失 |

最后一条值得单独说：这是**一个真实的、会让任何 SVM VMM 随机崩在宿主的坑**，
和 “删一行打印就好了/坏了” 那种现象级表现完全对得上——因为寄存器分配变了。
修复后 `svmk_vmrun()` / `lx_vmrun()` / `mc_run_vcpu()` 三个调用点共用同一条汇编，
`grep -c "0x0f, 0x01, 0xd8"` 在 `kernel64.cpp` 里应该恒为 1。

---

## 4. 明确边界

- **guest 是 256 MiB / 单 vCPU / `nosmp`**。Linux SMP 需要 INIT/SIPI 投递和
  LAPIC/IOAPIC 模型，目前没有。多 vCPU 已在双 VMCB / 双 NPT / 轮转调度层面验证
  （10/10 稳定），但那是**设备模型**层面的两个 vCPU，不是一个 SMP Linux。
- **中断控制器已实现但没被这个内核触发**（见 2.6）。要打通真实中断投递，
  下一步是补 LAPIC + IOAPIC MMIO 模型，让内核走正常 APIC 路径。
- **MMIO 的“直通载体”仍是 framebuffer**（Route B 的 0x5022 模式）。
  LX 模式用的是“设备空洞读回 0”，不是真实设备模型；没有指令解码器之前，
  真正的 MMIO 设备读写模拟做不了。
- **PIO 加载慢**（14.5 MB ≈ 60 s）。这是双重嵌套的固有成本，除非换成共享内存/
  fw_cfg 之类不经过端口的方式。
- **没有 virtio、没有磁盘、没有网络**：/init 是唯一进程，根文件系统就是那 746 KiB。

---

## 5. 文件清单

| 文件 | 作用 |
|---|---|
| `svm/lx_boot.h` | bzImage 解析 + boot_params 写入（header-only，内核与单测共用）|
| `svm/test_lx_boot.cpp` | 36 项 host 单测（含真实 vmlinuz 解析）|
| `.attic64/kernel64.cpp` | `svm_lx_bringup()` / `svm_mc_bringup()` / 虚拟 8259 / NPT 重定位 |
| `tools/lx/init.c` | guest 的 /init（静态）|
| `tools/lx/mk_initramfs.py` | newc cpio 打包 |
| `tools/lx/build_initramfs.sh` | 编译 + 打包 |
| `tools/verify/run_linux_guest_kvm.sh` | LX 验收（组合 kernel+initrd 盘，8 项检查）|
| `tools/verify/run_multi_vcpu_kvm.sh` | 多 vCPU 验收（5 项检查，10/10 稳定）|

---

# SMP 收尾章节（2026-11-22 下午，续写）

## 结果

**SMP 验收 ACCEPTANCE_RC=0 闭环**：`run_linux_guest_smp_kvm.sh` 连续两次全绿
（run23、run24，各 19 PASS / 0 FAIL），`run_linux_guest_kvm.sh`（单核）16 PASS / 0 FAIL
（single24），host 单测 211/211。guest 端到端证据（`lx_serial_run23_green.log`）：

- 328 行：`[    9.353163] smp: Brought up 1 node, 2 CPUs`
- 329 行：`[    9.355438] smpboot: Total of 2 processors activated (15169.77 BogoMIPS)`
- 529 行：`[   23.651918] Run /init as init process`
- 536-543 行：GUEST-INIT 五次 nanosleep 全部返回，`completed 5/5 sleeps in 1406 ms`
- 终态：两 vCPU 停在 `stop_this_cpu+0x65`（正常 halt，无 triple fault）

## 坏形态的完整机理（此前"SMP 时好时坏"的解释）

旧镜像在两种形态间随机交替。坏形态（run15/17/18）的链条：

1. VMM 用宿主 8254 测 TSC 频率写入 `tsc_early_khz=`（窗口仅 1.7 ms，latch 采样
   单端读数，实测噪声 ±12%：3791661 vs 3391890 kHz）。
2. guest 内核周期 LAPIC timer 校准（`calibrate_APIC_clock`）以 TSC 计时 100 ms
   窗口测 APIC delta，再用 jiffies（PIT tick）verify。反汇编证实判据是
   `sub $0x17; cmp $0x4; ja` —— **jiffies 推进必须在 [23,27]**，且数学上
   `jiffies = 校准窗口 wall / 4 ms`，即**校准窗口必须是 100 ms 墙钟 ±8%**。
3. 校准窗口内的嵌套 VMEXIT 噪声（QEMU PIT tick 投递 ~3.7 ms/次、[LX] pass
   心跳串口行 ~9 ms/行）把窗口推到 150~192 ms → 38~48 jiffies →
   `APIC timer disabled due to verification failure`。
4. LAPIC timer 被内核禁用 → 系统退到 tick broadcast：BSP 在
   `default_send_IPI_mask_sequence_phys` 反复给 AP 软转发 timer IPI，
   AP 的 LAPIC timer 永不编程（a=00000000 t=0），整体时间膨胀 5 倍，
   /init 在 180 s 墙钟内跑不完。好形态纯粹是窗口恰好没被污染。

## 修复（根治：启用 TSC-deadline）

周期校准路径的 ±8% 墙钟容差在嵌套虚拟化下无法满足，故让内核完全跳过它：
TSC-deadline 模式下 `calibrate_APIC_clock` 直接 return，timer 直绑 TSC。

| 文件 | 改动 |
|---|---|
| `.attic64/kernel64.cpp` `lx_build_boot_params()` | cmdline 去掉 `lapic=notscdeadline` |
| `.attic64/kernel64.cpp` CPUID leaf 1 处理 | ECX 置 bit24（TSC-deadline 可用） |
| `.attic64/kernel64.cpp` MSR exit（0x7C） | 新增 `IA32_TSC_DEADLINE`（0x6E0）读写 → per-vCPU `lapic.timer_deadline_tsc`；读方向返回当前值 |
| `.attic64/kernel64.cpp` MSRPM 构建 | 拦截 0x6E0 读写两位（低段 byte 0x1B8）。不拦则该写会落到物理 LAPIC |
| `svm/apic_model.h` | `apic_lapic` 增加 `timer_deadline_tsc` 字段（`lapic_init` 清零）；`lapic_timer_poll` 支持 deadline 模式（now >= deadline 即 fire，one-shot 自动 disarm，guest 重写 MSR 再武装） |
| `.attic64/kernel64.cpp` `lx_measure_tsc_khz()` | 1.7 ms 单端采样 → 13.7 ms 中点对称采样 ×3 取中位数（样本离散从 ±12% 降到 ~1%） |
| `.attic64/kernel64.cpp` 调度主循环心跳 | `[LX] pass=` 心跳 200→1000 pass（降低落入任何 guest 时间敏感窗口的概率） |
| `.attic64/kernel64.cpp` HLT 处理 | 等待循环 2M→200K spin 且**每轮检查 `lapic_pending()`**。旧循环不响应 IRR：v0 idle（NO_HZ 已 disarm deadline）时 v1 的 smp_call_function 永远唤不醒它，v1 死等回调、双方在 `css_rstat_flush` 的自旋锁上对峙（run19 的 95 s 停摆）；2M spin 还使 idle vCPU 每次偷走 ~18 ms 调度量子 |
| `.attic64/kernel64.cpp` EFER 写掩码 | `0x0D00` → `0x0D01`，放行 **EFER.SCE**（bit0）。旧掩码丢 SCE：AP 的 MSRPM 拦截 EFER，`syscall_init()` 的 SCE 置位在 AP 上被吞，AP 调度的 init 第一次 `brk()` 即 #UD panic（run22 `init[1] trap invalid opcode`）。BSP 不受影响只因它的 MSRPM 不拦 EFER |
| `.attic64/kernel64.cpp` 诊断退役 | bsp-stack 栈回溯（run16 已采集：栈面只含正常 `start_kernel→init_IRQ` 路径，非死锁）与 ICR 读打印（run15/16 已证伪 ICR DS 死等）均 `if(0)` 关闭 |
| `tools/verify/run_linux_guest_smp_kvm.sh` | 1) `smpboot: CPU1 is up` 断言（已证伪：该串仅由 CPU 热插拔 thaw 路径打印）替换为内核真实 bring-up 报告 `smp: Brought up 1 node, 2 CPUs`；2) LAPIC timer "programmed" 断言接受 TSC-deadline 形态（`lvt_active` bit18=1，icr=0 是该模式预期值） |
| `tools/verify/run_linux_guest_kvm.sh` | 同样的 deadline 形态断言修正（单核也走 TSC-deadline） |

## 验证数字

| 项 | 结果 |
|---|---|
| SMP 验收 run23 | 19 PASS / 0 FAIL，ACCEPTANCE_RC=0 |
| SMP 验收 run24（复现） | 19 PASS / 0 FAIL，ACCEPTANCE_RC=0 |
| 单核回归 single24 | 16 PASS / 0 FAIL，ACCEPTANCE_RC=0 |
| host 单测 test_mmio | 211 passed, 0 failed |
| AP 上线证据 | `smp: Brought up 1 node, 2 CPUs`（run23 日志 328 行） |
| /init 证据 | `Run /init as init process` + GUEST-INIT 5/5 sleeps（536-543 行） |
| TSC-deadline 生效 | `lvt_active=0x000400EC`（LVT mode bits=10），icr=0 符合预期 |
| 中断平衡 | injected=884 acked=884（run23）/ injected=888 acked=888（run24） |

## 遗留风险

1. **`cal=4294967295` 探针读数**：心跳里读 guest 校准计数器拿到 0xFFFFFFFF
   （地址/时机问题），诊断读数本身失真，不影响功能；后续如需该数据应先修读法。
2. **TSC-deadline 只实现 one-shot 语义**：fire 后自动 disarm，依赖 guest 重写
   MSR 0x6E0。Linux 的 clockevent 正是如此工作；但任何直接写 LVT periodic +
   0x6E0 混用的代码路径未覆盖。
3. **HLT 等待循环 200K spin ≈ 2 ms 仍是忙等**：两 vCPU 单线程轮转的调度量子
   问题只是缓解（18 ms→2 ms），没有事件驱动唤醒；空载 host CPU 占用可观。
4. **`tsc_early_khz` 测量仍基于宿主 8254**：中位数化后剩 ~1% 残差，仅影响
   内核早期时钟精度；TSC-deadline 使 LAPIC timer 不再依赖它。
5. **单核验收的 tick 计数变小**（200 ticks/201 EOIs vs 旧 27/402）：deadline
   one-shot 的注入节奏与 periodic 不同，属预期形态变化。

---

# 第 10 阶段：实时终端（live keyboard）— 从「能跑脚本」到「能用」

前九个阶段的交互闭环靠的是**盘上预置的命令块**（LXC1）：命令在构建镜像时就写死，
guest 起来只是把它回放一遍。这在验收上是充分的，在「能用」上完全不充分——真人
无法输入，也无法读回结果。本阶段把这条链路换成真正的终端。

## 新增通道（三个端口，一个 UART）

| 端口 | 方向 | 含义 |
|---|---|---|
| 0x620 | IN  | 键盘字节。先出盘上 LXC1 块，读完再出实时环形队列；空 = 没有按键 |
| 0x622 | IN  | **键盘是否挂载**（1=有）。`/init` 用它决定进 nxsh 还是跑自检 |
| 0x623 | OUT | **关机握手**：guest 在 `reboot(2)` 前写 1，VMM 收到后在下一次 HLT 退出结束本轮 |

宿主侧：QEMU 给这台 VM 再挂一个 16550（`-device isa-serial,iobase=0x640,irq=10`），
chardev 是 unix socket。VMM 在主循环里 poll 0x645 (LSR) → 0x640 (RBR) 收字节入环。
选 0x640 是因为 guest 的 8250 驱动只探测 0x3F8/0x2F8/0x3E8/0x2E8 四个标准口，
不会来抢（0x3E8 曾经就是这样被驱动吃空的）。

**存在性探测必须做**：未分配端口读回 0xFF，而 0xFF 的 bit0 恰好是「数据就绪」，
不加保护就会每轮把 0xFF 塞满队列。首次 poll 读一次 LSR 定生死，答案同时供 0x622。
首次探测时顺带写 `0x642=0x07` 打开接收 FIFO——QEMU 未开 FIFO 时只存 1 字节，
第二个字节直接置 overrun 丢弃，粘贴一行命令就会掉字符。

## 本轮修掉的三个真问题

1. **`c0 == 0` 不等于「没有键盘」**。旧 `/init` 用「第一次读 0x620 是否为 0」判断
   键盘挂载。实时终端下操作者可能几分钟不敲键，于是 guest 判为无人值守、跑完自检
   直接关机——人还没开始打字机器已经关了。改为显式的 0x622 存在性查询。
2. **halt 之后可能一个可拦截事件都不产生**。`reboot: Power off not available:
   System halted instead` 之后，guest 的 halt 路径（`cli; hlt` 循环）在这套嵌套环境里
   使 VMRUN 长时间不返回：串口再无一行输出，pass 计数停在 5000，本轮跑满 3m30 才被
   harness 杀掉。先后试过两种「事后检测」（固定 stop_this_cpu RIP；(exit,rip) 签名
   300 pass 无中断注入）都在这条路径上失效——**因为根本没有退出可看**。最终改成
   **事前握手**：guest 在 `reboot(2)` 之前写 0x623，VMM 置位后在下一次 HLT 退出立刻
   结束运行。耗时从 3m30 掉到 1m53，且「干净关机」从猜测变成 guest 的自述。
3. **`echo $((...))` 打不出结果**。nxsh 的内置 echo 不做任何展开，`echo CALC-$((850+315))`
   原样打印。转发给 busybox sh 的判据从「含 `>|<|;|&`」扩到「含 `$ \` " ' *`」，
   算术/变量/通配一律走真 shell。这条是实时键盘验收暴露出来的——预置脚本里没人
   写过带展开的命令。

## 人机界面

```
bash tools/lx/lx_terminal.sh
```

构建 guest 盘（LXC1 块长度为 0）、启动 QEMU、把 guest 控制台（宿主 ttyS1 文件）
接到你的 stdout、把你的原始按键（raw mode）送进 socket。`Ctrl-A x` 退出。
VMM 自己的 `[LX]` 调试行走 `/tmp/lxterm_serial.log`，不干扰终端画面。

## 验证

| 项 | 结果 |
|---|---|
| `run_linux_guest_term_kvm.sh`（新增，实时键盘） | **PASS**，1m53 |
| └ 断言 | 提示符出现后才打字 / `echo` / `uname` / **运行期随机算式** `CALC-<a+b>` / `ls /bin` / `poweroff` / VMM 报告 live keyboard |
| `run_linux_guest_shell_kvm.sh`（预置脚本回归） | 13 PASS / 0 FAIL，1m48（此前 5m00） |
| `run_linux_guest_kvm.sh`（单核无键盘回归） | 16 PASS / 0 FAIL |
| webemu 镜像 | `build/os_v2.img` 已同步，`cmp` 一致 |

「运行期随机算式」是这套验收的核心：驱动现场抽两个三位数，命令里只出现
`$((a+b))`，输出里必须出现算好的和——盘上不可能预置，只能真的被 shell 算出来。

## 遗留

- 键盘是**轮询**的：VMM 每个主循环 pass 收一次字节，guest 每 20 ms 读一次 0x620。
  快速粘贴（<20 ms 送完整行）会撞上 guest 的轮询间隙，字符在 VMM 环形队列里排队等，
  不会丢，但表现为「粘贴比打字慢」。真人打字（20 ms/字符）无感。
- 无行编辑历史（上下键）、无 Tab 补全——nxsh 只是把行交给 busybox `sh -c`，
  真正的交互式 readline 需要 guest 里跑 `busybox sh` 并把它接到 tty，属下一阶段。
- 实时通道依赖宿主额外挂一个 isa-serial；没有它的平台（例如 webemu 浏览器模拟器）
  仍走 LXC1 预置块那条老路，两条路互不影响。

---

# 第 11 阶段：持久化存储 — guest 自己开、自己挂、跨重启留得住

目标不是「宿主替 guest 挂一个盘」，而是**guest 自己**：自己 `insmod` 传输层与
文件系统的模块、自己认块设备、自己 `mount`、自己读写，断电重启后数据还在。

## 为什么不能用内核自带的块驱动

kali 的 `7.2.15+kali-amd64` 内建块驱动为 **0**：`/proc/devices` 的
`Block devices` 只有 `259 blkext`。ata_piix/libata/virtio_blk 全是模块，模块树
在 initramfs 里不存在，宿主也没有这个内核版本的构建产物。

PCI 也不可用（`pci=off`，且没有 PCI host bridge 模型），所以只能走
**virtio-mmio**：它是唯一不依赖 PCI 的块传输层。

## 三个必须一起成立的环节

### 1. 模块从哪来

从官方包 `linux-modules-7.2.15+kali-amd64_7.2.15-1kali1_amd64.deb` 里取 6 个
`.ko`（`vermagic` 与内核逐字匹配：`7.2.15+kali-amd64 SMP preempt mod_unload`）：

```
virtio_mmio  virtio_blk  jbd2  mbcache  crc16  ext4
```

放进 initramfs 的 `/lib/modules/7.2.15+kali-amd64/`，由 guest 的 `/boot.sh`
自己 `busybox insmod`。**virtio 核心是内建的**，所以不需要 `virtio.ko`。

### 2. 设备怎么"出现"（这一步最容易走错）

kali 内核没开 `CONFIG_VIRTIO_MMIO_CMDLINE_DEVICES` —— `virtio_mmio.device=`
这个参数串在模块二进制里出现 **0 次**，写 cmdline 完全无效（试过，静默无效）。

所以改用 ACPI 实例化：DSDT 里一个 `_HID "LNRO0005"` 的设备节点，

```asl
Device (VIO0) {
    Name (_HID, "LNRO0005")
    Name (_UID, 0)
    Name (_CRS, ResourceTemplate () {
        Memory32Fixed (ReadWrite, 0xC0200000, 0x200)
        Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) { 5 }
    })
}
```

`iasl` 编译成 103 字节 AML 嵌进 `svm/acpi_tables.h`（`ACPI_DSDT_LEN` 用
`sizeof` 自动跟随），`acpi_build_n()` 逐字节拷进 DSDT 表。
设备洞在 NPT 里**故意不映射**：`0xC0200000` 那个 PDE 清成 NOT PRESENT，
NPF 交给既有的 x86 解码器变成寄存器读写，和 LAPIC/IOAPIC 是同一套机制。

### 3. 后端存到哪

宿主 ATA 从盘（`-drive if=ide,index=3`，即 secondary slave，驱动选择 `0xB0`/`0xF0`），
QEMU 用 `cache=writeback`，写就是写进镜像文件 —— 所以"持久"是天然的，
不是我们模拟出来的。

## VMM 侧的 virtio-mmio 块设备模型

`lx_vio_reg_*` 实现 magic/version/device-id/feature 选择/队列三地址/queue
select/num/ready/notify/InterruptStatus/InterruptACK/status，加上 `0x100` 起的
`capacity`（8 字节，按字节寻址，因为驱动会按任意宽度拼读）。

队列处理在 `lx_vio_kick()`：读 avail ring 的 idx，对每个新增项走描述符链
（`header / data / status`），按 `type` 分发（0=IN 读、1=OUT 写、4=FLUSH 空操作、
8=GET_ID），写 used ring 的 id/len 并把 idx 前移，然后置 `intr_status |= 1`。

一条请求的数据可能从 header 描述符中间开始（头部 16 字节之后就是数据），也可能
跨多个描述符，所以按字节偏移累加，`lx_data_rw()` 用字节偏移做读-改-写（不足
一扇区的部分走 bounce buffer）。**这里有个坑**：virtio 请求头里带的是**扇区号**，
而 `lx_data_rw()` 收的是**字节偏移**。一开始直接把扇区号传进去，结果
`sec = lba >> 9` 把 1..511 扇区全部归零 —— 表现是分区表读得对（扇区 0），
ext4 一挂就 `EINVAL`。只有"读得到扇区 0、读不到别的扇区"这种形态才能定位它。

## 中断：这一轮真正的难关

块设备不通的表现是 `busybox insmod virtio_blk` 卡死不动。串口侧的硬证据链是：

```
[LX] vio notify 1 ok=1 in=1 out=0 err=0       ← 描述符解析成功，容量已读到
[LX] vio raise vec=00000021 is=00000001      ← 向量已挂进 LAPIC IRR
[LX] vio irq try: rte=00008021 vec=00000021  ← IOAPIC 路由正确、未屏蔽、向量有效
[LX] vio ACK ...                             ← 从来没有任何一次
```

内核自己已经打出 `virtio_blk virtio0: [vda] 16384 512-byte logical blocks`，
所以设备模型本身是对的；缺的只是"完成通知送不进 guest"。

排掉的猜测（每一个都真跑过一轮启动）：

| 猜测 | 做法 | 结果 |
|---|---|---|
| 完成一次就够 | 每次 kick 只注入一次 | 丢了就永久卡住 |
| EVENTINJ 被丢 | 改成电平语义，`intr_status` 未清就反复重投 | 仍然 no ACK |
| LAPIC 优先级饿死 | 新增 `lapic_pending_deliverable()`（跳过已在 ISR 的向量）| 仍然 no ACK |
| TPR 优先级检查 | `int_ctl.V_IGN_TPR = 1` | 仍然 no ACK |
| 触发方式 | DSDT 从 `Level` 改 `Edge`（对齐能工作的 irq4）| 仍然 no ACK |
| 宿主中断抢占 | 整个 guest 循环 `cli` | 仍然 no ACK |

然后让 guest 自己说话：`/proc/interrupts` 里

```
   5:          0          0  IO-APIC     5-fasteoi   virtio0
```

两个计数器都是 **CPU0 0 次 / CPU1 0 次**。看起来"没送到"，实际是分列的：
最后一列才是 CPU1。

真正的根因是 **IOAPIC 重定向项的目标 CPU 不是 BSP**：

```
[LX] vio raise vec=00000021 is=00000001 dest=1
```

`dest=1`，即 APIC id 1（vCPU 1）。我们一直往 vCPU 0 注入。Linux 的
`vector_irq[]` 是**每 CPU** 的，只有 RTE 指定的那个 CPU 上才登记了
向量 0x21 的处理程序；送到别的 CPU 会被当成 spurious 静默丢弃 —— 于是
"中断发出去了、guest 什么都没做"。

修法只有三行（`lx_ioapic_dest()` 读 RTE 高 32 位 bit24-31）：

```cpp
if (g_lx_vio.q_ready && (g_lx_vio.intr_status & 1u) &&
    g_lx_cur == lx_ioapic_dest(LX_VIO_IRQ)) { ... }
```

改完当场变绿：

```
[LX] vio raise vec=00000021 is=00000001 dest=1
[LX] vio read IS=00000001
[LX] vio ACK #1 val=00000001 was=00000001
[LX] vio notify 2 ok=2 in=2 out=0 err=0
```

`/proc/interrupts` 变成 `5: 0 52 IO-APIC 5-edge virtio0`（CPU1 上 52 次），
`virtio_blk` 的 probe 走完，`insmod` 返回。

顺带修掉的两处同类问题：

- **HLT 等待不看设备中断**：guest 空转时 VMM 会自旋最多 200000 次等定时器，
  期间设备完成也唤不醒。加了 `if (g_lx_vio.intr_status & 1u) break;`。
- **`lx_data_rw` 扇区/字节单位混用**（见上），以及 FLUSH 分支里一句
  `lx_data_sector(0u, (uint8_t*)0, 0)` 的"空操作" —— 它会真的 `rep insw`
  512 字节写到地址 0，已删除。

## guest 侧：一切由它自己做

`tools/lx/boot.sh`（打进 initramfs，由 `/init` 在交出控制台前调用）依次：

```
mount proc / sysfs / devtmpfs
insmod virtio_mmio.ko
insmod virtio_blk.ko        → /dev/vda
insmod jbd2 / mbcache / crc16 / ext4
mount -t ext4 /dev/vda /mnt/data
```

两个注意点，都是踩出来的：

- initramfs 里没有 `/bin` 链接农场，且 busybox sh 没开 standalone applet 回退，
  所以**每条外部命令都必须写 `busybox <applet>`**，裸 `mkdir` 直接 "not found"。
- `/boot.sh` 里**不能有 sleep**：一次 20 ms 的 nanosleep 在这个嵌套 VMM 里
  可能要几秒墙钟。等待一律改成"立刻失败就重试"（mount 不在就立即返回）。

### 没插数据盘时不许付这笔钱

各阶段实测（`boot.sh` 每个 `insmod` 后都打 `stamp`，单位 guest 秒）：

| 阶段 | 累计 t | 增量 |
|---|---|---|
| `insmod virtio_mmio.ko` | 37.9 | 33 |
| `insmod virtio_blk.ko` | 61.2 | 23 |
| `jbd2 + mbcache + crc16` | 132.7 | 71 |
| **`insmod ext4.ko`** | **317.9** | **185** |
| `mount` 尝试（4 次重试） | 320.9 | 3 |

也就是说 ext4.ko 一个模块就占了整条 bring-up 的 60%，折成墙钟约 340 秒。
所以 `boot.sh` 在**加载 ext4 之前**就判"有没有盘"：

- 判据必须是 `/sys/block/vda/size` 非空且非 `0`，**不能是 `[ -b /dev/vda ]`**：
  没有 ATA 从盘时 VMM 报容量 0，virtio_blk 照样建出 `/dev/vda`（此时 mount 报
  `Input/output error`）。这个坑是实测出来的。
- 无盘时打 `[boot] no data disk attached (...); skipping the ext4 stack` 就退出，
  省掉 185 guest 秒。

结尾统一打 `[boot] ready`，作为"可以敲键盘了"的就绪标记。**交互类验收必须等这一行，
不能等 `entering nxsh`**：`/boot.sh` 正好跑在那两行之间，分钟级。

## 验收

```
bash tools/verify/run_linux_guest_storage_kvm.sh
```

宿主用 `mke2fs -t ext4` 造一个 8 MiB 镜像，然后**两次独立启动**同一个镜像：
boot #1 挂载并写入带随机 token 的文件、关机；boot #2 不做任何宿主写入，
必须挂上同一个盘并读回那个 token。9 条断言：

| # | 断言 | 证明什么 |
|---|---|---|
| 1 | `[LX] data disk: present` | VMM 在 ATA 从盘上找到了盘 |
| 2 | `virtio-mmio 0xC0200000` | 它被导出成 virtio-mmio 设备 |
| 3 | `[boot] block device /dev/vda is up` | guest 内核自己绑上了 virtio_blk |
| 4 | `[vda] 16384 512-byte logical blocks` | guest 通过 virtqueue 读到了真实容量 |
| 5 | `persistent store mounted` | guest 自己挂上了 ext4 |
| 6 | token（boot #1） | guest 自己写进去了 |
| 7 | `persistent store mounted`（boot #2） | 同一块盘第二次挂上 |
| 8 | token（boot #2） | 关机重启后数据还在 |
| 9 | 宿主 `debugfs -R 'cat /persist.txt'` == token | **字节真的落在镜像上**，不靠 guest 自述 |

第 9 条是在 boot #1 结束、boot #2 还没开始时取样的，所以"数据在盘上"这件事
与第二次启动无关；它也是唯一能在 guest 说谎时抓住问题的断言（见下一节）。

本轮收口时五个 guest 验收脚本串行全绿（`SWEEP_FAIL=0`，各自 `ACCEPTANCE_RC=0`）：

| 脚本 | 断言 | 墙钟 |
|---|---|---|
| `run_linux_guest_kvm.sh` | 12 | 2.8 min |
| `run_linux_guest_shell_kvm.sh` | 13 | 3.5 min |
| `run_linux_guest_smp_kvm.sh` | 13 | 6.3 min |
| `run_linux_guest_term_kvm.sh` | 6 | 2.8 min |
| `run_linux_guest_storage_kvm.sh` | 9 | 14.9 min |

guest 侧日志（boot #1）：

```
[boot] virtio stack loaded
[boot] block device /dev/vda is up
[boot] filesystem stack loaded
[boot] stacks up t=449.53
[boot] mount attempted t=474.59
[boot] persistent store mounted at /mnt/data:
lost+found
   5:          0         53  IO-APIC     5-edge      virtio0
nxsh> busybox sh -c 'echo TOK7565234 > /mnt/data/persist.txt'
nxsh> busybox cat /mnt/data/persist.txt
TOK7565234
nxsh> poweroff
nxsh: powering off
nxsh: filesystems synced          <- 这一行是数据能留住的原因
```

boot #2（全新进程、全新 VMM、盘上只有 boot #1 留下的字节）：

```
[boot] persistent store mounted at /mnt/data:
lost+found
persist.txt
nxsh> busybox cat /mnt/data/persist.txt
TOK7565234
```

## 数据一开始没留住：关机路径没有 sync

第一次双启动验收是 `ACCEPTANCE_RC=1`，而且现象很误导人：boot #2 **挂得上、
`ls` 看得见 `persist.txt`**，只有 `cat` 是空的。三条线索把方向掰回来了：

1. 宿主 `debugfs` 直接读镜像：`persist.txt` 的 **inode size = 0、Blockcount = 0**。
   它不是"文件不存在"，而是"文件建出来了，内容一个字节都没进盘"。
2. boot #2 的 `EXT4-fs (vda): recovery complete` —— 日志重放过了，说明
   **写路径是通的**（否则日志本身写不下去）。
3. 一次单启动探针（`build/lxstor/probe_write.sh`：写入 → `busybox sync` → 关机 →
   宿主 `debugfs` 读原始镜像）直接拿到 `WR313313`，on-disk size 9、Blockcount 2。

根因不在 virtio，而在 guest 的关机路径：`/init` 里 `poweroff` 走的是
`reboot(2)` → `kernel_power_off()`，**它不会 sync 文件系统**。systemd 和
busybox init 都会在关机前 sync，裸 init 得自己干。不 sync 的后果是脏页被丢掉，
只有已经提交的 journal 事务（建文件的元数据）留在盘上——正好是"文件在、内容空"。

修法就在 `tools/lx/init.c`：两处 `reboot(RB_POWER_OFF)` 之前都加 `sync()`
（诊断路径和 nxsh 的 `poweroff` 各一处），nxsh 那条还打一行
`nxsh: filesystems synced` 作为可见回执。

顺带记一笔**诊断陷阱**：`[LX] vio notify N ok=N in=N out=0` 这类串口计数在重 I/O
期间会丢行（guest 的 printk 和 VMM 的探针共用同一条 UART，字符丢了就是丢了）。
当时"out=0 却写着盘"看着像矛盾，实际是日志不全。所以结论必须由**宿主侧
`debugfs` 读原始镜像**这种不可丢失的证据来定，不能由串口自述来定。

## 边界（说清楚，别当成没有）

- **一次一条扇区命令**。这个模拟 PIIX 上多扇区 PIO 会把第一条之后的数据打乱，
  且这个通道和内核盘共用（secondary master），不能发 reset。代价是慢：
  一次 4 KiB 读 ≈ 8 次扇区命令 ≈ 300 次 VMEXIT。
- **guest 时间约为墙钟的 0.55 倍**。启动到挂载完成需要 ~475 guest 秒（≈14 分钟
  墙钟），所以验收超时设为 1500 s/次启动。这不是设备慢，是整机每 pass 一次
  VMRUN 的固有开销加上 HLT 自旋等待。
- 没有 writeback 之外的缓存语义：`FLUSH` 是空操作，因为宿主侧
  `cache=writeback` 本来就直接写镜像文件。"拔电丢最近几秒" 这种行为在这里
  不存在，但也没有真实的屏障保证。

## 文件清单（本轮）

| 文件 | 作用 |
|---|---|
| `tools/lx/boot.sh` | guest 侧 bring-up（mount 伪文件系统、insmod 6 个模块、挂 ext4） |
| `tools/lx/modules/*.ko` | 6 个 vermagic 严格匹配的官方模块 |
| `tools/lx/build_initramfs.sh` | 打包 initramfs（含模块与 boot.sh） |
| `build/lx/acpi/nexos_lx.dsl` | DSDT 源（virtio-mmio 节点） |
| `svm/acpi_tables.h` | 嵌入 103 字节 AML，`ACPI_DSDT_LEN` 跟随 `sizeof` |
| `svm/apic_model.h` | 新增 `lapic_pending_deliverable()` / `lapic_accept_vec()` |
| `.attic64/kernel64.cpp` | virtio-mmio 设备模型、`lx_ioapic_dest()`、NPT 设备洞 |
| `tools/lx/init.c` | 关机路径补 `sync()`（诊断路径与 nxsh `poweroff` 各一处） |
| `tools/verify/run_linux_guest_storage_kvm.sh` | 双启动持久化验收（9 断言，含宿主 debugfs 旁证） |
| `tools/verify/lxterm_drive.py` | 就绪判据从 `entering nxsh` 改为 `[boot] ready` |
| `build/lxstor/probe_write.sh` | 单启动写盘探针（写入 → sync → 关机 → debugfs 验字节） |
