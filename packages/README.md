# packages/ -- NexOS 应用与桌面包源树

> 方案全文：[`docs/PACKAGE_REFACTOR_PLAN.md`](../docs/PACKAGE_REFACTOR_PLAN.md)
> 状态：**P0（规范与骨架）**，尚未接入内核启动路径。
> 决策记录：频道 §7 D-06..D-10（托管壳包、独立地址空间、强制 Ed25519、仅 64 位）。

## 目录布局

```
packages/
├── README.md                  本文件
├── index.json                 构建期 registry：列出参与构建的包
├── schema/
│   └── package.v1.schema.json 包清单 JSON Schema（draft-07）
├── base/                      系统包（引导集，缺一不可）
│   ├── shell/                 桌面壳：任务栏/开始菜单/壁纸/图标/登录
│   ├── pkgservice/            包服务：安装/卸载/依赖/签名校验
│   └── settings/              设置守护：主题/外观/输入法
└── apps/                      应用包
    └── hello/                 P1 的第一个真机验证包（画窗口+收按键）
```

每个包目录 = 一个 `.nexbundle` 的源形态：

```
packages/<id>/
├── manifest.json      必需，符合 schema/package.v1.schema.json
├── signature.json     打包时生成（Ed25519 覆盖 bundle_id+version+树哈希）
├── plugins/<name>/    代码：app.mex（managed）或 main.drv/.elf（native）
├── resources/         图标等资源
└── icon.png           可选，≤ 64 KiB
```

## 规则（P0 冻结）

1. **每包一个 ring-3 进程**（D-07）。包之间不共享内存；需要大块数据交换走
   `IPC_SHM` 能力 + 内核授权配对（`sys_shm_*`）。
2. **签名强制**（D-09）：`.nexbundle` 打包产物必须带 Ed25519 签名才允许安装。
   源树里 `signature.json` 缺失时 `tools/pkg/lint_manifests.py` 只告警
   （源码树不是分发物），打包后的 bundle 无签名即拒绝。开发私钥放**仓库外**
   （对齐 D-04 的补丁仓库外原则），P4 定路径。
3. **能力白名单**：`manifest.json` 的 `capabilities` 只能取 schema 里枚举的
   16 个名字，运行时映射到 `include/nexos/abi_v1.h` 的 `NEX_CAP_*` 位。
   无能力位调用对应 syscall 一律 `-NEX_EPERM`。
4. **`base/*` 不可卸载**：`index.json` 里标 `"boot": true` 的包构成引导集，
   `pkg remove` 拒绝删除；shell 崩溃由 pkgservice 按 `restart: on_crash` 拉起。
5. **系统调用号不 hardcode**：P0 阶段 ABI 头里的编号是**提案**，等 Stage 22
   （ring3 / `sys64_dispatch` 属主）在频道审定后才能两侧同时使用。见
   `include/nexos/abi_v1.h` 顶部说明。

## 校验与打包

```bash
# 校验所有 manifest + index 一致性（P0 起每次改动后必跑）
python3 tools/pkg/lint_manifests.py

# 采集当前基线（构建产物/FPS/应用清单/包树清单）→ build/pkg_baseline_<ts>.txt
bash tools/pkg/baseline_capture.sh

# 组装并真机验证 nexos.app.hello 的 ring-3 载荷（走 Stage 22 的 probe64 路径）
bash tools/pkg/build_hello_ring3.sh            # 产物 → sfs_files/hello_ring3
python3 tools/pkg/test_hello_ring3.py <镜像>   # /tmp/pkg_hello.img 等，见文件头

# （P3/P4 接入）把包目录打成已签名的 .nexbundle
python3 tools/image/nexbundle.py pack --src packages/apps/hello --out build/hello.nexbundle
```

## ring-3 载荷（P1 已交付）

`packages/apps/hello/ring3/hello.S` 是包体系第一个真正跑在 **ring 3** 的载荷：

- 走**现有** `probe64` / `int 0x80` 门 / `user64_exec`（Stage 22 资产，零新增内核代码）；
- 系统调用号复用 Stage 22 核心（`WRITE=4`、`GETPID=20`、`EXIT=1`），见
  `include/nexos/abi_v1.h`——核心编号以 `.attic64/user64.cpp` 为准，包扩展从 `0x0100` 起
  （M-017 约定），`process_spawn` 返回 space 句柄、不暴露 CR3（M-018）。
- COM1 标记 `PKG_RING3_HELLO nexos.app.hello` / `PKG_RING3_ABI_V1` /
  `PKG_RING3_PID_OK`，干净退出码 66（`rc=0x42`）；
- 由 `tools/pkg/test_hello_ring3.py` 断言（独立端口 4456、独立日志
  `/tmp/pkg_hello_ser.log`、一次性镜像副本，不与 badptr64 会话抢槽位）。

## 与旧代码的关系

P0 不动 `src/gui/gui_legacy.cpp`、`.attic64/kernel64.cpp`、`Makefile`。
旧 GUI 仍是唯一桌面；本树只新增文件。P1 起才在 `PACKAGE_MODE=1` 下让新
显示服务与壳包并存（构建开关进 Makefile，等频道 M-014 的构建槽位协调）。