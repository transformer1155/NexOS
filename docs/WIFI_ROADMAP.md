# Wi-Fi 子系统路线图（NexOS 64 位内核）

## 本轮已交付：`wifi64.h` / `wifi64.cpp`

本轮把 Wi-Fi 模块推进到**扫描/解析层的现实上限**：能识别无线控制器、能健壮解析真实风格的 802.11 管理帧、能维护多 AP 扫描表；但**仍不是可联网的 Wi-Fi 栈**。

- **网卡探测**：自包含 PCI 配置空间访问（0xCF8/0xCFC），扫描 bus 0..7 的 class 0x0280 设备；打印 `BDF / vendor:device / SUBSYS / 芯片名 / BAR0..BAR5 / IRQ line+pin`。内置 Intel、Atheros/Qualcomm、Realtek、Broadcom 常见 PCI ID 名称表；NIC 表容量 8。无设备时明确打印 `no 0x0280 controller (expected in VM)`。
- **radiotap 解析**：校验 version/pad 与 `it_len`，支持多个 present word、extended presence、vendor namespace；按 bit 顺序和自然对齐定位 `DBM_ANTSIGNAL`（bit 5），并处理 radiotap flags 中“尾部带 4 字节 FCS”的情况。畸形/radiotap 越界直接拒绝。
- **802.11 管理帧解析**：只接受 management beacon(8) / probe response(5)，固定长度与 tagged IE 全部做边界检查；IE 长度越界、尾部半截 IE 头都返回 0，不越界读。
- **tagged IE**：解析 IE0 SSID、IE3 DS 信道，并把 IE61 HT primary channel 作为 2.4/5 GHz 信道兜底；解析 IE48 RSN 和 IE221 WPA/厂商 IE，识别 WPA / WPA2-PSK / WPA2-Enterprise / WPA3-SAE 以及混合模式。非 WPA 的 00:11:22 之类厂商 IE 安全跳过。
- **SSID 安全打印**：只保留 0x20..0x7E 可打印 ASCII，非 ASCII/控制字符统一替换为 `.`；长度截断到 32 字节并 NUL 结尾。内置样例含 UTF-8 `é` 与 `0x01`，期望打印 `Caf...`。
- **AP 表**：`wifi64_get_aps()` 返回最多 16 项的表，按 RSSI 从强到弱排序，按 BSSID 去重；重复 BSSID 保留 RSSI 更强的记录，无 radiotap 信号者排在最弱。
- **selftest**：喂 3 个不同真实风格样例（不同 SSID/BSSID/信道/RSSI/安全模式，含不同 radiotap 布局、probe response、RSN/WPA 混合 IE），另喂一个同 BSSID 的弱信号副本验证去重；同时验证截断 radiotap 与畸形 IE 被拒绝，最后打印 AP 表格与 PASS/FAIL。

## 诚实说明：现在仍然不能联网

本轮**没有**实现任何让 Wi-Fi 真正关联并传输 IP 报文的关键部分：

1. **没有真实射频扫描**：不发 Probe Request，不切信道，没有 dwell/listen 调度，没有 beacon 老化。样例帧是常量测试向量，不代表附近真实 AP。
2. **没有驱动/固件**：不加载 `.ucode`/固件，不初始化 MMIO、命令队列、Tx/Rx ring、MSI-X。当前机器 QEMU 没有 class 0x0280 设备，selftest 因而走无网卡路径。
3. **没有关联与认证**：没有 authentication / association，没有 WPA/WPA2 4-way handshake，没有 EAPOL 收发，没有 PMK/PTK/GTK 派生。
4. **没有加密**：没有 CCMP/AES、TKIP 或 WPA3 SAE 数据路径，无法解密 802.11 数据帧。
5. **没有网络层接入**：没有向 `net.cpp` 注册 netif，没有 DHCP/ARP 联动，没有漫游和断线重连。
6. **验证边界**：解析器做了长度/边界校验，但不是正式 fuzz 套件；真实抓包仍需在拥有无线网卡的机器上回放验证。

## 分阶段路线（需硬件的已标注）

| 阶段 | 工作 | 关键交付 | 需要真实硬件验证 |
| --- | --- | --- | --- |
| A：扫描/解析（本轮） | PCI 识别、radiotap/IE 健壮解析、多 AP 表、多帧 selftest | 解析层与表格；“DEMO only”日志 | 否；样例帧可离线验证 |
| B：真实抓包回放 | 收集真实 beacon/probe response pcap，逐帧跑解析器并做畸形帧 fuzz | 覆盖更多 radiotap 字段、HT/VHT HE IE、隐藏 SSID | 建议有；可用离线 pcap 先做 |
| C：网卡初始化 | 选一块目标卡（如 Intel AX200 或 Atheros），实现 MMIO BAR 映射、固件下载、命令队列、中断、Tx/Rx ring | 能收发原始 802.11 管理帧 | **是**；固件与设备行为必须真机验证 |
| D：主动扫描 | 发 Probe Request、2.4/5 GHz 信道切换、dwell 调度、beacon/probe response 收集、AP 老化 | 用真实空中帧替换 DEMO 表 | **是** |
| E：关联 | authentication / association 状态机、能力协商、重关联/断开 | 开放网络可传数据 | **是** |
| F：WPA2 安全 | EAPOL 状态机、4-way handshake、PMK/PTK/GTK、CCMP 加解密（或移植轻量 supplicant） | PSK/Enterprise 安全关联 | **是** |
| G：网络接入 | 注册无线 netif 到现有协议栈、DHCP、ARP/ND、默认路由、DNS、漫游 | Wi-Fi 获得 IP 并通流量 | **是** |
| H：增强 | WPA3 SAE/OWE、802.11r/k/v、电源管理、扫描优化 | 完整现代 Wi-Fi 能力 | **是** |

阶段 A 已完成；阶段 B 可在无网卡环境用真实抓包文件继续推进；阶段 C 起到 G 都依赖真实无线硬件或可信的设备模拟/直通环境，本轮不宣称完成。

## 集成方式（供主智能体参考，本子任务不改这些文件）

- `kernel64.cpp`：在合适初始化点声明并调用 `extern "C" int wifi64_init(void);`、`wifi64_scan();`、`wifi64_selftest();`。
- Makefile：把 `.attic64/wifi64.cpp` 加入 64 位内核源文件列表（`-std=c++17 -m64 -ffreestanding`）。
- 头文件：需要访问 AP 表或安全标志时 `#include "wifi64.h"`。

## 语法自检

本子智能体不运行构建，仅做语法自检：

`wsl g++ -fsyntax-only -std=c++17 -m64 .attic64/wifi64.cpp`

构建、链接与串口验收由主智能体统一执行。
