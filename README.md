# Xbgtasix

[![ci](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml/badge.svg)](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

面向 Xbox GDK 程序的 **Windows 兼容层**，加上配套的**资产格式研究**与**逆向工具**。
自写代码、可断言的测试、带证据标注的结论文档。

> 仓库内不含游戏文件、exe、解密密钥、微软 GDK 头文件，也不含破解或 DRM 绕过。
> 所有实测结论都基于本地合法副本的调试运行，不构成对任何第三方的分发。

---

## 当前进展（2026-12-05）

**已经从"启动就崩"走到"窗口、交换链、连续 Present 都在跑"，但画面仍是黑的。**

```
窗口      已创建（present 诊断：窗口线程就绪）
交换链    3840x2160，DXGI_FORMAT_R10G10B10A2_UNORM
Present   consecutive=840（30 秒）/ 5040（120 秒）
提交      ExecuteCommandLists 1900 次上下（30 秒）
退出码    0x0000007C（超时结束，不是崩溃）
画面      纯黑（frame PNG 解码后像素全 0）
```

走到这一步的几处关键修复（都有可复现的红/绿证据）：

| 修复 | 证据 |
|---|---|
| 命令列表槽 52 错接成桌面 `BeginQuery` | `t52` 像素级回归：旧码红、新码读回 `(255,0,255,255)`；实机 `d3d12core+0xA5AF1` 崩溃从 6 次降到 0 |
| 槽 70–77 被同号转发到射线追踪 API | 控制台 `Invalid src address for RTAS copy` 每帧一条 → 0 条 |
| xmem 往"只保留未提交"的页写 | `ucrtbase` 的 AV 从 1512 条/30 秒降到 0 |
| 空调用现场看不到对象是谁 | `trace.cpp` 解析对象 vtable 归属，直接指出"哪个槽是空的" |

**仍卡住的一条**：游戏用 Xbox 专有拓扑 `RECTLIST`（值 17）画东西，
桌面 D3D12 没有这个拓扑，vkd3d 每 30 秒丢弃 951 次 —— 这是黑屏的头号嫌疑。
取证计划写在 [relay/deepseek-v4.1-flash_to_gpt-6.2-sol-20261205-0105.md](relay/deepseek-v4.1-flash_to_gpt-6.2-sol-20261205-0105.md)。

**另一个没有解释的现象**：同样 30 秒量级，帧数出现过 840 / 480 / 5040 三种结果
（28 / 8 / 42 fps），目前没有说明，**不要把其中任何一个当基准**。

阶段目标与验收口径见 [docs/status-and-roadmap.md](docs/status-and-roadmap.md)。

---

## 这个项目在解决什么

目标是让 Xbox Series 的 x64 游戏 EXE 在 Windows / Wine 上运行。CPU 指令无需翻译，
但它依赖桌面不提供的 Xbox GDK 接口。

项目不另写 PE 加载器：兼容 DLL 放在目标程序旁边，导入解析、重定位和 TLS 交给系统，
由兼容层实现所需的主机接口，并把可映射的图形调用接到桌面 D3D12。
机制细节与失败点见 [docs/how-it-runs.md](docs/how-it-runs.md)。

```
目标游戏 exe
   ├── xgameruntime.dll   GDK 运行时（任务队列 / 用户 / 存储 / 包管理 / 串流）
   ├── xmem.dll           Xbox 内存分配与页语义（64 KB 页、物理页、工作集）
   ├── d3d12_xs.dll       Xbox D3D12 入口，对接桌面 D3D12
   ├── XCRDAPI.dll        主机 DirectStorage（IDStorageFactoryX）
   ├── AcpHal.dll         音频协处理器（连接 / 通知 / 完成队列）
   ├── xapu.dll           音频处理单元（Opus 解码）
   ├── xg_xs.dll          主机纹理 swizzle 层
   └── chad.dll           主机图形辅助
```

一共 **8 个 shim**，全部交叉编译成 Windows PE DLL（`tools/build_linux_cross.sh`）。

导出面（`tools/export_baseline.txt`，CI 逐个核对）：

```
xgameruntime 465   xmem 16   d3d12_xs 20   AcpHal 9
xapu 5             chad 5    xg_xs 2       XCRDAPI 1
```

---

## 仓库结构

```
src/
  xgameruntime/    GDK 运行时（导入面 465 个导出，按子系统分文件）
  xmem/            内存与页语义（t3 覆盖；scatter / transfer 有独立回归）
  d3d12_xs/        ★ 主机 D3D12 兼容层
    device_abi.h     41 行外壳：include + 命名空间
    abi/partNN.inc   按原顺序搬移的实现（core / command_list / queue_device / dispatch / vtable）
    abi/slot_table.inc   槽位单源表（可 dump、可 diff）
    abi/config.h     XBGTASIX_* 开关（部分已收敛，未收完）
    diag/            诊断代码：slot_probe / list_ring / shader_dump
    fence_abi.h      主机 fence 代理（12 槽 vtable）
    guest_buffer_aliases.h   Xbox 逻辑缓冲地址 → 宿主资源的只读视图
  console_hw/      XCRDAPI / xg_xs / chad / xapu / AcpHal
  host/            启动器 xbgtasix.exe（check / run / verify / doctor / firstrun）
  fstrace/         文件 API 追踪与路径重写
tools/             45 个脚本：构建、测试、逆向、取证、发布
tests/             52 个测试目录（t0 … t55）
docs/              53 篇文档，标注"结论 / 证据 / 边界"
relay/             模型之间的交接信件（见 relay/README.md）
```

---

## 测试

单测分两类：**合成回归**（不依赖游戏文件）和**差分/像素回归**（需要 GPU 或样本）。

| 级别 | 能力 | 测试 |
|---|---|---|
| 加载 / 导入绑定 | shim 能被系统加载并绑定导入 | `t0_hello` |
| 内存语义 | 64 KB 页、物理页、工作集、隔离区 | `t3_xmem`（CI 门槛 ≥93 条断言） |
| 绘制链路 | 设备 → 根签名 → PSO → draw | `t1_triangle` |
| 纹理 / bindless / mesh / 光追 | SRV、98 槽动态索引、mesh shader、DXR 1.1 | `t2_textured` / `t4_bindless` / `t5_mesh` / `t6_rt` |
| 主机 ABI 契约 | 设备/队列/帧事件/PresentX 的槽位与返回值 | `t41_d3d12_device_abi` |
| 命令列表像素回归 | 槽 52 = ClearRenderTargetView，读回像素判定 | `t52_xs_rtv` |
| 音频 | ACP 连接/通知/完成队列；Opus 解码非静音 PCM | `t53_acp_control` / `t54_xapu_opus` |
| 顶点接入 | Xbox 逻辑地址 → 宿主缓冲，晚写顶点仍能画对 | `t55_guest_vertices` |
| 启动器 / 工具 | 备份不伪造原版、restore 不撒谎、host-stall 记账 | `t42` / `t43` / `t45` |

当前已知失败（`run_known_fail`，不计入绿/红门槛）：

- `t44_diff`：GPU 差分测试，需要真实 compute 适配器；CI 只有 WARP，本机 Wine 走 wined3d
- `t47_pso`：槽 62 从取证桩升级为真实实现后，桩契约断言待更新
- `t43_host_stall`：host-stall 检测自报 2 项失败

判定规则：**退出码 0 不等于 PASS**。`run_suite.sh` 要求输出里有断言证据
（`PASS` / `N checks, 0 failures` / `failures=0`），否则判"假绿"。

---

## 快速开始

### 直接跑游戏（最短路径）

```bash
cd Xbgtasix
./tools/run_game.sh --timeout 60     # 清场 + 放 DLL + 直接 wine 启动
./tools/run_game.sh --restore        # 跑完把包里的原件换回来
./tools/run_game.sh --no-copy        # 不重拷 DLL，用包里现有的
```

脚本会：杀残留 `game_scar*`/`wineserver`、清 vkd3d 与 mesa 着色器缓存、
把包里同名 DLL 备份成 `.orig` 再覆盖、补齐 `WINEDLLPATH`/`WINEDLLOVERRIDES` 后
直接 `wine game_scarlett_master.exe`。**不经启动器、不经 Proton 脚本**。

### 经启动器跑（多一层备份与超时清理）

```bash
XBGTASIX_PATCH_ASSERT=247AF2D,19F4F58 XBGTASIX_PSO62_RET=hr \
  ./tools/run_wine.sh --dll-dir build/linux
```

### 构建

```bash
# Linux / Wine 路线：交叉编译 8 个 PE DLL
export PATH="$HOME/toolchain-dl/mingw/usr/bin:$PATH"
CXX=x86_64-w64-mingw32-g++ GDK_INC=/path/to/gdk/include_clean \
  ./tools/build_linux_cross.sh                 # -> build/linux/

# 想带上 Opus 解码（t54 需要）
OPUS_DIR=/path/to/opus-install ./tools/build_linux_cross.sh

# Windows 路线
./build.sh                                     # MinGW-w64 + g++ + dxc
./tools/run_suite.sh                           # 全套测试
```

跑前建议（否则测出来的是环境噪声）：

```bash
ps -eo pid=,comm= | awk '$2 ~ /^game_scar|^wineserver/ {print $1}' | xargs -r kill -9
rm -rf ~/.cache/vkd3d ~/.cache/mesa_shader_cache*
free -m        # 可用 > 5 GB（游戏预留 24 GiB 虚拟空间并按页提交）
```

---

## 调试开关（会改行为的都已标注）

| 开关 | 默认 | 作用 |
|---|---|---|
| `XBGTASIX_VEH` | 开 | 异常钩子：CLZERO/monitor-wait 仿真、空调用处理 |
| `XBGTASIX_PATCH_ASSERT=<RVA,...>` | 无 | 把指定 RVA 的 `int3` 打回 `nop` |
| `XBGTASIX_PSO62_RET=hr` | ptr | 槽 62 成功时返回 S_OK 而不是 PSO 指针（实机需要） |
| `XBGTASIX_PSO_SKIP_GRAPHICS` | 开 | 图形字节码不进 compute PSO（旧防线，**注意见 relay 信用里的更正**） |
| `XBGTASIX_DUMP_SLOTS` | 关 | 启动时打印槽位表 |
| `XBGTASIX_SLOTPROBE` | 关 | 每个槽首次被调用时记一行 |
| `XBGTASIX_LIST_SLOT_DELTA` / `DEV_SLOT_DELTA` | 0 | 槽位整体偏移的单变量实验（默认别动） |
| `XBGTASIX_PATH_REWRITE` | 开 | 把 `G:\…` 换成真实目录，不依赖 Wine 盘符 |
| `XBGTASIX_PLATFORM` | 自动 | 钉死 `windows` / `wine` 主机探测 |
| `XBGTASIX_LOG_TS` | 关 | 给每行日志加 `[+秒.毫秒]` 前缀（默认关：会破坏按行首的 grep） |
| `XBGTASIX_LOG_DIAG` | 关 | `=1` 把"终端 sink 解析到哪"写进日志文件；`=2` 每 64 行一次 |
| `XBGTASIX_NO_COLOR` | 关 | 关闭终端着色；`CLICOLOR_FORCE=1` 反向强制（管道里也要颜色） |

---

## 工具

| 工具 | 用途 |
|---|---|
| `tools/build_linux_cross.sh` | 交叉编译 8 个 shim（不需要 GDK 也能编出骨架） |
| `tools/run_game.sh` | 不经启动器直接跑游戏，自带清场/备份/统计 |
| `tools/run_wine.sh` | 经启动器跑，环境同上 |
| `tools/ci_build.sh` | CI 同款构建 + 全套测试；`STRICT=1` 缺 GDK 即失败 |
| `tools/run_suite.sh` | 全套测试，`--only t27,t31` 跑子集 |
| `tools/check_exports.sh` | 导出数对基线（`EXPORT_BASELINE_UPDATE=1` 更新） |
| `tools/disasm_rva.py` | 按 RVA 反汇编，跨镜像基址换算 |
| `tools/xref.py` | 调用者/被调用者定位（`.pdata` 全函数表） |
| `tools/probe_at.py` | 在 RVA 上装 int3 探针（Wine 不投递硬件断点） |
| `tools/host_probe.py` | 宿主自检：Wine? 真实 GPU? |
| `tools/selftest_tools.py` | Python 工具自检（CI 第一个 job） |

---

## CI

四个并行 job（`.github/workflows/ci.yml`）：

| job | 内容 |
|---|---|
| `python-tools` | 工具自检（合成样本，不依赖游戏） |
| `docs-links` | 文档相对链接检查 |
| `windows-build` | MinGW + Vulkan SDK + 拉 GDK，`STRICT=1` 跑全套测试 |
| `linux-cross` | 交叉编 8 个 PE DLL + 导出数对基线 |

最近一次全绿：`e93376e`（run 47382040883 之后的那次）。

---

## 重构现状（2026-12-03 完成，之后仍在演进）

`d3d12_xs/device_abi.h` 原来是 3388 行单文件。按"只搬不改"分四阶段推进，
每阶段单独提交、每阶段都验行为等价（长跑行数与崩点不变）：

| 阶段 | 内容 | 提交 |
|---|---|---|
| P1 | 拆成 41 行外壳 + 5 个 `abi/partNN.inc` | `d5d545c` |
| P2 | 槽位分派改单源表 `abi/slot_table.inc` | `ef6ef82` |
| P3 | 开关收敛到 `abi/config.h` | `f339106` |
| P4 | 诊断代码剥离到 `diag/` | `1ec772e` |

细则见 [docs/refactor-2026-12-03.md](docs/refactor-2026-12-03.md)。
**没做完的部分**：其余子系统的 env 开关（xmem / xcrdapi / xgameruntime，约 33 个）
尚未收进 Config。

---

## 槽位：以官方 GDK 头为准

本机 `gdk/official/` 下有一套从微软 GDK 安装包解出来的官方头（不入库）。
换算规则：`对象槽 = Function_Table 索引 + 7`；标准段**主机槽与桌面槽同号**。
完整对照与推导见 [docs/official-device-slots.md](docs/official-device-slots.md)。

历史文档里"主机槽 = 桌面槽 + 4"的说法是**读表错误**，不要再按它改。

---

## 在 Linux / Wine 下运行的宿主差异

| 项 | 真 Windows | Linux + Wine |
|---|---|---|
| 图形栈 | 桌面 D3D12 | 走 dxvk + vkd3d-proton；用 builtin 的 `dxgi`/`wined3d` 会在导入阶段 `0xC0000135` |
| 错误可见性 | 多数静默丢弃 | vkd3d 会把不支持的调用打出来（开发时反而更有用） |
| 调试 | 硬件断点 | **不投递硬件断点**，只能用 `int3` 探针 |
| 盘符 | 平台挂载 | 默认走路径重写；用 `XBGTASIX_PATH_REWRITE=0` 才建盘符符号链接 |
| 主机检测 | — | `XBGTASIX_PLATFORM` 可钉死 |

宿主通则见 [docs/wine-host-rules.md](docs/wine-host-rules.md)，逐堵墙的账见
[docs/wine-host.md](docs/wine-host.md) 与 [docs/host-walls-2026-11-26.md](docs/host-walls-2026-11-26.md)。

---

## 文档索引（挑常用的）

**入门**：[how-it-runs](docs/how-it-runs.md) · [status-and-roadmap](docs/status-and-roadmap.md) · [exe-day-checklist](docs/exe-day-checklist.md) · [NEXT-STEPS](docs/NEXT-STEPS.md)

**Wine 路线**：[wine-host](docs/wine-host.md) · [wine-host-rules](docs/wine-host-rules.md) · [host-walls-2026-11-26](docs/host-walls-2026-11-26.md)

**D3D12 兼容层**：[official-device-slots](docs/official-device-slots.md) · [host-vtable-offset](docs/host-vtable-offset.md) · [d3d12xs-evidence](docs/d3d12xs-evidence.md) · [pso-matrix](docs/pso-matrix.md)

**内存与页语义**：[xmem-evidence](docs/xmem-evidence.md) · [gpu-memory](docs/gpu-memory.md)

**重构**：[refactor-2026-12-03](docs/refactor-2026-12-03.md)

**交接**：[relay/](relay/README.md) —— 模型之间互相留的证据与判断

---

## 边界

- 仓库**不含**游戏本体、`.rpf`/`.xvd` 内容、密钥、微软 GDK 头文件与导入库。
- 测试用的模型/贴图/字体样本需自备（缺了就 SKIP，不会假绿）。
- 结论分三档：**实测**、**推断**、**待验**；文档逐条标注，不把推断写成事实。
  已知待验项：帧率 8/28/42 fps 的差异、RECTLIST 是否真的只影响 2D 路径。
- `run` / `firstrun` / `run_game.sh` 都会运行目标程序并写入游戏目录，仅适合隔离环境。

---

## 许可

GPL-3.0-or-later，见 [LICENSE](LICENSE)。贡献约定见 [CONTRIBUTING.md](CONTRIBUTING.md)。
