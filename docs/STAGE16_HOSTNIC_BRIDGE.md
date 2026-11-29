# 第 16 阶段方案：L1 宿主 NIC 透传桥接

| 项目   | 内容                                                                                                                |
| ---- | ----------------------------------------------------------------------------------------------------------------- |
| 日期   | 2026-11-28                                                                                                        |
| 状态   | **方案定稿，待实施**；本轮只做调研与文档，未改任何驱动/内核代码                                                                                |
| 触发   | 第 15 阶段 UDP/DHCP/DNS 收口后，"让 guest 真联网"的下一关：把 L2 流量送出这台机器                                                          |
| 事实来源 | 本机源码逐行核对：`net.cpp`、`net_virtio.cpp`、`.attic64/kernel64.cpp`、`Makefile`、`tools/verify/*.sh`、`docs/PERFORMANCE.md`  |
| 关联   | `docs/linux_guest_net.md`（旧的 QEMU user-net 拓扑）、`build/lx/linux_guest_report.md` 第 11–15 章、`docs/内核现状评估与模型外置方案.md` |

---

## 0. 一句话结论

**当前 L2 Linux guest 的"网络"是 VMM 进程内的纯软件合成对端，NexOS 本体没有任何可用网卡。** 要真出机，最小改动不是先把 virtio-net 驱动写对，而是做一条 **opt-in 的 NE2000 + QEMU user 后端透传桥**：宿主帧经 L1 NE2000 收/发，L2 的 virtio-net 帧在 `lx_net_tx()` 与 VMRUN 循环两处接上，默认路径继续走合成对端，任何新验收脚本失败都能一键回退。

---

## 1. 现状（按实测，不按设计稿）

### 1.1 "链接进镜像"不等于"可用"

`net.cpp:5379` 末尾 `#include "net_virtio.cpp"`，因此该文件被编进 `net.o`（`Makefile:486`）和 `net64.o`（`Makefile:1873`），后者在 `KERNEL64_OBJS`（`Makefile:2010`）里。`net_init()`（`net.cpp:3749`）在 `virtio_net_probe()` 成功时置 `g_use_virtio=true`，而 64 位内核在 `.attic64/kernel64.cpp:15541` 开机就调 `net_init()`。

但这份驱动是**未验证原型**，`docs/PERFORMANCE.md:131` 自己也标了"待真机/QEMU 验证"。五个致命缺陷：

| # | 缺陷                                                                                             | 位置                                      | 后果                                                                  |
| - | ---------------------------------------------------------------------------------------------- | --------------------------------------- | ------------------------------------------------------------------- |
| 1 | 描述符按 4 个 u32 `[addr,len,flags,next]` 写；真实 virtio desc 是 `[addr 8B, len 4B, flags 2B, next 2B]` | `net_virtio.cpp:94-100,166-169,204-207` | `len=1514` 写进 addr 高 32 位 → DMA 到 `0x5EE00000000`；`next` 实际取到 flags |
| 2 | queue ring 只 kmalloc 8 字节对齐，desc 不在页首、used ring 不独立页                                           | `net_virtio.cpp:111-124`                | legacy virtio 要求 desc 页对齐 + used ring 独立页对齐；QEMU 直接不认               |
| 3 | 从不写 PCI 配置 `0x04` 开 IO space / bus master                                                      | `virtio_net_probe_and_init()`           | 设备 BAR 不可访问                                                         |
| 4 | TX used ring 不消费，描述符不回收                                                                        | `vq_alloc_desc()`                       | 256 包后永久返回 -1                                                       |
| 5 | RX 每次只处理一个包且 `last_used=cur`                                                                   | 收包路径                                    | 多包到达时跳包                                                             |

另有：只支持 legacy IO BAR + device `0x1000`，无 MMIO/现代 virtio 回退；`virt_to_phys` 截 32 位只因当前 identity-map 低 4G 才成立；仓库无 MSI/MSI-X 代码。

**正确写法就在同一仓库**：`.attic64/kernel64.cpp:725-805` 的 legacy virtio-blk 已实机验证，含 `*(uint64_t*)(d+0)=addr; *(uint32_t*)(d+8)=len; *(uint16_t*)(d+12)=flags; *(uint16_t*)(d+14)=next;`、`big_alloc` 4K 对齐、以及 PCI command 使能。

### 1.2 现有验收链路根本没有宿主 NIC

`tools/verify/run_linux_guest_{kvm,net,tcp,ipv6,udp,storage,smp,shell,term}_kvm.sh` 全部只挂 2 块 IDE + loader + `isa-debug-exit` + serial，**没有 `-netdev` / `-nic` / `-device virtio-net-pci`**。唯一给 NexOS 挂网卡的是旧 32 位链路 `test_net.sh:36`（`-net nic,model=ne2k_isa -net user`），不在当前 L2 验收体系里。

L2 网络设备模型在 `.attic64/kernel64.cpp:10556-10570`，注释明写 "no host socket and no SLIRP"；对端 MAC/IP 写死（`52:54:00:AB:CD:EF` / `10.0.2.2`）。第 12–15 阶段的 ARP/ICMP/TCP/HTTP/IPv6/DHCP/DNS 全部是这个合成对端的功效。

### 1.3 可复用资产

- `drivers/pci.cpp`：PCI 配置空间读写。
- `.attic64/kernel64.cpp:725-805`：已验证的 legacy virtio-pci 初始化模板（路径 A 用）。
- `tools/lx/lxterm_drive.py:39-54`：`-chardev socket + isa-serial@0x640` 的宿主↔NexOS 字节通道先例。
- `.attic64/kernel64.cpp:10045-10105`（`lx_kbd_poll()`）与 `:5725`（`serial_voice_poll()`）：轮询式帧协议先例。
- `net.cpp:298` `nic_send()` / `:386` `nic_receive()` / `:222` `nic_init()`：NE2000 PIO 收发已可用。

---

## 2. 目标与非目标

**目标**：L2 Linux guest 的流量经 NexOS L1 到达 QEMU user 网络（`10.0.2.2` 网关侧），guest 能 ping 通网关并拿到真实 DHCP/DNS/UDP 响应；现有合成对端作为默认路径不受影响。

**非目标（本阶段明确不做）**：

- 不修 `net_virtio.cpp` 的五个缺陷，不换 virtio-net-pci（那是路径 A / 后续阶段）。
- 不改 NexOS L1 自身的 TCP/IP 协议栈行为，不做 L1/L2 双向 NAT。
- 不追求吞吐：NE2000 是 10 Mbps PIO 轮询，够协议验证，不够性能。
- 不改任何现有 `run_linux_guest_*.sh`（新脚本独立），不动 `HEAP_START` 之外的启动布局。

---

## 3. 方案选型

| 路径    | 做法                                                                 | 改动面                                        | 风险                                         | 结论        |
| ----- | ------------------------------------------------------------------ | ------------------------------------------ | ------------------------------------------ | --------- |
| A     | 给 NexOS 挂 `virtio-net-pci`，按 §1.1 缺陷清单重写 64 位 legacy virtio-net 驱动 | `net_virtio.cpp` 大改 + QEMU 脚本 + 桥接层        | 高：描述符/页对齐/PCI command/收发回收逐项踩坑，容易"能探测不能收发" | 后续性能优化    |
| **B** | **NE2000 + QEMU user 后端，L2 帧透传到 L1 NIC**                           | `net.cpp` 小改 + `kernel64.cpp` 两处钩子 + 新验收脚本 | 低：NE2000 在旧链路已验证；opt-in 开关可一键回退            | **本阶段采用** |

选 B 的理由：第 15 阶段刚证明 L2 侧 DHCP/DNS/UDP 协议已通，缺的只是"出机"这一跳；路径 B 只替换传输载体，协议层完全复用。路径 A 的价值是吞吐，不是打通链路的前置条件。

---

## 4. 架构与数据流

```
                    QEMU user backend (SLIRP)  10.0.2.2
                              │
                    -netdev user,id=n0
                              │
                    NE2000 ISA (10 Mbps, PIO)
                              │
   ┌──────────────────────────┼──────────────────────────┐
   │  NexOS L1 (ring0)        │                          │
   │  net.cpp (bridge mode)   │                          │
   │    nic_receive() ────────┼──> net_nic_send_raw()    │
   │    RCR |= 0x01 (promisc) │         ▲                │
   │                          │         │                │
   │  .attic64/kernel64.cpp   │         │                │
   │    nexos_bridge_rx() ────┼─────────┘                │
   │         │                │                          │
   │    lx_net_pend_push()    │                          │
   │         │                │                          │
   │    lx_net_rx_flush()     │                          │
   └─────────┼────────────────┴──────────────────────────┘
             │  L2 virtio-net-mmio @ 0xC0200200
   ┌─────────┼──────────────────────────────────────────┐
   │  Linux guest (L2)  eth0 10.0.2.15/24               │
   │  DHCP → DNS → UDP → ICMP 全部走真实 SLIRP          │
   └─────────────────────────────────────────────────────┘
```

三条关键路径：

1. **guest → host**：`lx_net_tx()` 从 TX ring 取帧 → 桥接开关开时调 `net_nic_send_raw()` 送 NE2000 → QEMU SLIRP。
2. **host → guest**：VMRUN 循环里的 host RX pump 调 `nic_receive()` → `nexos_bridge_rx()` → `lx_net_pend_push()` → `lx_net_rx_flush()` 注入 guest RX ring。  
   |  |  |  
   | --- | --- |
3. **广播/ARP/DHCP**：L1 NE2000 必须开混杂（`RCR |= 0x01`）才能收到回给 guest MAC 的帧；合成对端在桥接模式下不再处理这些帧。

**为什么 RX pump 必须放在 VMRUN 循环**：guest 运行期间主 shell 的 `net_poll()` 不会被调用，只在 `lx_net_rx_flush()`（`.attic64/kernel64.cpp:14742`）旁边显式泵一次宿主 RX。

---

## 5. 详细改动清单

### 5.1 新文件：`tools/verify/run_linux_guest_hostnic_kvm.sh`

复制 `run_linux_guest_net_kvm.sh`，**仅增加 QEMU 参数**：

```
-netdev user,id=n0,hostfwd=tcp::8081-:8081 \
-net nic,model=ne2k_isa,netdev=n0 \
-device loader,addr=0x5026,data=1,data-len=1
```

`0x5026` 是空闲 boot 标志（现有仅 `0x5021/0x5022/0x5023/0x5024/0x5025` 被占用）。不要改现有任何 `run_linux_guest_*.sh`。

### 5.2 `net.cpp`

桥接模式（由 `0x5026` 或独立编译期开关控制）下：

|   |   |   |   |
| - | - | - | - |

- `nic_init()`（`:222`，当前 `noutb(NE_BASE + NE_RCR, 0x04 | 0x08)` 在 `:235`）把 RCR 改为 `0x04 | 0x08 | 0x01`（PRO 混杂位）。
- 导出 `net_nic_send_raw()`：包装 `nic_send()`（`:298`），供 `kernel64.cpp` 调用；注意 `nic_send()` 的 in-path 发送必须经 `net_poll()` 后的 TX 队列（`:349-380`），**不可在 `nic_receive()` 内嵌套调用**。
- `net_poll()`（`:3779` 附近）在 `nic_receive()` 之后增加 hook，把原始帧交给桥接层，并跳过 L1 自身的 `handle_ethernet()`，避免 L1/L2 抢同一个 `10.0.2.15`。

### 5.3 `.attic64/kernel64.cpp`

现行行号（第 15 阶段 UDP 块加入后）：

| 锚点                     | 行号                   | 改动                                                                              |
| ---------------------- | -------------------- | ------------------------------------------------------------------------------- |
| `lx_net_pend_push()`   | 10743                | 不动，作为桥接 RX 注入点                                                                  |
| `lx_net_rx_flush()`    | 11613                | 不动                                                                              |
| `lx_net_tx()`          | 11662                | 其中调用 `lx_net_input()` 约 11715：桥接开关开时改送 `net_nic_send_raw()`                     |
| `lx_net_tx()` 末尾 flush | 11727                | 保留合成对端路径                                                                        |
| `lx_net_kick()`        | 11730（flush 在 11734） | 不动                                                                              |
| VMRUN 循环 flush         | 14742                | 旁边加一次 host RX pump：`nic_receive()` → `nexos_bridge_rx()` → `lx_net_pend_push()` |

必须保持：**开关关闭时 `lx_net_input()` 合成对端行为逐字不变**，第 15 阶段 UDP 验收继续绿。

### 5.4 地址规划

| 角色       | 地址                  | 说明                            |
| -------- | ------------------- | ----------------------------- |
| SLIRP 网关 | `10.0.2.2`          | QEMU user 后端，DHCP/DNS 由它提供    |
| L2 guest | `10.0.2.15/24`      | 保持第 15 阶段 DHCP 逻辑，不动 guest 脚本 |
| L1 NexOS | **不占用 `10.0.2.15`** | 桥接模式跳过自身 `net_init()` 的地址配置   |

---

## 6. 开关与默认行为

- 默认：无 `0x5026` → 合成对端，第 11–15 阶段全部验收原样通过。
- 桥接：`0x5026=1` → 帧透传到 NE2000，合成对端旁路。
- 回退：新验收脚本失败时，去掉 `0x5026` 与 `-netdev/-nic` 即恢复原状，不需要改代码。

---

## 7. 验收方案

新脚本至少断言：

1. `[NET] NE2000 initialized` 或等价的 L1 网卡初始化证据。
2. guest 侧 `ping -c 3 10.0.2.2` → `3 packets transmitted, 3 packets received`（这次由 SLIRP 真应答，不是合成对端）。
3. 复用第 15 阶段 guest 脚本：`[udp] bound ip=10.0.2.15`、`[udp] dns answer ok`、`[udp] echo ok`、`[udp] MATCH`。
4. VMM 侧确认桥接计数（新增独立 counter，不与合成对端 `g_lx_net` 混淆）。
5. 默认路径回归：`run_linux_guest_udp_kvm.sh` 仍 16/16，`run_linux_guest_net_kvm.sh` 仍 10/10。

**证据纪律**：串口会丢行，结论以宿主侧可持久化证据和 `ACCEPTANCE_RC` 为准；不允许只凭 `grep` 到一行日志宣告通过。

---

## 8. 风险与边界

| 风险              | 说明                             | 缓解                                   |
| --------------- | ------------------------------ | ------------------------------------ |
| NE2000 突发丢包     | 10 Mbps PIO、无 DMA，高负载下 ring 溢出 | 只做协议验证，不做吞吐基准                        |
| L1/L2 地址冲突      | 两边都配 `10.0.2.15` 会互相抢包         | 桥接模式 L1 不配地址                         |
| 混杂模式副作用         | L1 会收到所有 SLIRP 帧，包括发给别人的       | 桥接层只转发目的 MAC 属于 guest 的帧             |
| 同文件并发           | 与第 15 阶段共用 `kernel64.cpp`      | 本方案已等第 15 阶段合并后才实施                   |
| `nic_send()` 嵌套 | 在 `nic_receive()` 内直接发会死锁      | 沿用 `net_poll()` 后的 TX 队列（`:349-380`） |

**明确没做**：无 MSI/MSI-X、无 virtio-net-pci、无 L1/L2 NAT、无 IPv6 over bridge（第 14 阶段的 IPv6 仍是合成对端）、无 TCP 性能优化。

---

## 9. 后续演进（路径 A）

桥接打通后，按 §1.1 缺陷清单把 `net_virtio.cpp` 改成正确的 64 位 legacy virtio-net 驱动：

1. 描述符布局改 8+4+2+2，参考 `kernel64.cpp:781-801`。
2. ring 改 `big_alloc` + 4K 对齐，参考 `kernel64.cpp:752-776`。
3. 写 PCI command `0x04`，参考 `kernel64.cpp:731-734`。
4. TX used ring 消费与描述符回收，RX 多包处理。
5. QEMU 参数把 `ne2k_isa` 换成 `virtio-net-pci`，验收脚本不变。

这一步是性能优化，不是打通链路的前置条件。

---

## 10. 文件清单

| 文件                                            | 作用                                                       |
| --------------------------------------------- | -------------------------------------------------------- |
| `docs/STAGE16_HOSTNIC_BRIDGE.md`              | 本方案文档                                                    |
| `tools/verify/run_linux_guest_hostnic_kvm.sh` | **待新增** 桥接模式验收（opt-in，不改现有脚本）                            |
| `net.cpp`                                     | **待改** RCR 混杂、raw send/recv 钩子、跳过 L1 自身协议栈               |
| `.attic64/kernel64.cpp`                       | **待改** `lx_net_tx()` 转发、VMRUN 循环 host RX pump、独立 counter |
| `build/lx/linux_guest_report.md`              | 实施后追加第 16 章                                              |
| `build/lx/linux_guest_report.docx`            | 同步第 16 章与目录域                                             |
