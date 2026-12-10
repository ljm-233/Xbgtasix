<div align="center">

# Xbgtasix

让 **Xbox Series 的 x64 程序**跑在 Windows / Wine 上：一层同名 DLL 替换的 ABI 兼容层，
加上可断言的回归测试、运行时基准与带证据标注的文档。

**中文** · [English](README_EN.md)

[![ci](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml/badge.svg)](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)
![platform](https://img.shields.io/badge/platform-Windows%20%7C%20Wine-blue)
![exports](https://img.shields.io/badge/exports-495-informational)
![tests](https://img.shields.io/badge/tests-54%20suites-informational)

[快速开始](#5-步快速开始) · [故障速查](#故障速查) · [文档中心](#文档中心) · [工作原理](#工作原理) · [从源码构建](#从源码构建) · [参与与治理](#参与与治理)

</div>

---

> **本仓库不含游戏文件、exe、密钥或微软 GDK 头文件。** 你需要自备合法副本。
> 与游戏开发商、发行商、微软均无关联，也未获其背书。不含 DRM 绕过。

**一句话现状（2026-12-06）**：初始化、窗口、交换链、连续呈现全通了（90 秒 600 帧），
**画面仍是黑的**。当前最强嫌疑：槽 133 的内存资源 37/37 全部退化成"不与游戏内存共享"的空资源。

---

## 特性

- **八个兼容 DLL，495 个导出**：`xgameruntime`(465) / `xmem`(16) / `d3d12_xs`(20) / `AcpHal`(9) /
  `xapu`(5) / `chad`(5) / `xg_xs`(2) / `XCRDAPI`(1)，导出数由 CI 对基线**硬校验**。
- **槽位单源表**：设备 140 槽、命令列表 600 槽，全部从 `abi/slot_table.inc` 生成，可 dump、可 diff。
- **像素级回归**：不看"有没有报错"，看读回的 RGBA。`t52` 用 `(255,0,255,255)` 钉死槽 52 的归属。
- **运行时基准**：`R_median` 波动 2.2%、A/A 噪声底 0.6%，把"同样 30 秒差 5 倍"的假象压回可比较。
- **只读隔离跑**：`bwrap` 只读挂载 + 跑前跑后 sha256，跑真游戏不写坏 209 GB 原包。
- **日志在 GUI 子系统也能上屏**：Proton 的 wine 不给 GUI 进程 stderr，兼容层自己重开宿主 fd 2。
- **诚实失败**：做不到的接口返回 `E_NOTIMPL` 并记日志，不假装成功（`chad` 的 DSP 就是这样）。

## 当前状态

| 项 | 实测 |
|---|---|
| 呈现 | `consecutive=600`（90 秒，≈47 presents/s），交换链 3840×2160 `R10G10B10A2_UNORM` |
| 读回 | 第 0/30/120/480 帧：`source_lit=0 backbuffer_lit=0 rgba_diff=0` |
| 几何 | RECTLIST 展开后 47 次绘制进入几何阶段，但写入呈现目标的**像素着色 PS=0** |
| 内存 | 槽 133：39 次创建，37 次 `OpenExistingHeapFromAddress` 失败、2 次 `placed` 失败，全部退化为空资源 |
| 音频 | `AcpHal`/`XApu`/`XDsp` 只走到 connect，无 Opus 解码、无 PCM 提交、无宿主端点 |
| 节拍 | 游戏声明 30 Hz（`interval=33333`），实际是 240 Hz 的 5 个 vblank 量化（≈48/s） |

**已修好并有红/绿证据的四件事**：

| 修复 | 证据 |
|---|---|
| 命令列表槽 52 曾错接桌面 `BeginQuery` | `t52` 像素回归：旧码红，新码读回 `(255,0,255,255)` |
| 槽 70–77 曾同号转发到射线追踪 API | `Invalid src address for RTAS copy` 从每帧一条降到 0 |
| xmem 往"仅保留未提交"的页写 | `ucrtbase` 的 AV 从 1512 条/30 秒降到 0 |
| 交换链曾自建窗口导致两个窗口 | 现在复用游戏窗口，`xdotool` 计数只剩 1 |

阶段目标与验收口径见 [status-and-roadmap.md](docs/status-and-roadmap.md)。

---

## 文档中心

| 文档 | 讲什么 |
|---|---|
| **[how-it-runs.md](docs/how-it-runs.md)** | 机制：为什么"同名 DLL 替换"成立，PE 依赖怎么被满足，失败点在哪 |
| **[status-and-roadmap.md](docs/status-and-roadmap.md)** | 四阶段验收口径：什么算"跑起来"、什么算"画面正确" |
| **[official-device-slots.md](docs/official-device-slots.md)** | 官方 GDK 头的槽位表怎么读，以及为什么 `+7` 不能盲信 |
| **[graphics-pitfalls.md](docs/graphics-pitfalls.md)** | 图形侧踩过的坑，每条都真实崩过或静默画不出东西 |
| **[wine-host-rules.md](docs/wine-host-rules.md)** | Wine 宿主的两条硬约束：硬件断点不投递、GUI 进程没有 stderr |
| **[rendering.md](docs/rendering.md)** | 主机呈现模型与 PC 侧移植要点（PresentX、交换链、帧事件） |
| **[gpu-memory.md](docs/gpu-memory.md)** | 显存预算：账面额度 vs 真能拿到 |
| **[pso-matrix.md](docs/pso-matrix.md)** | 53 个游戏 compute shader 在 Vulkan 路线上能不能编 |
| **[path-rewrite.md](docs/path-rewrite.md)** | 路径重写：从"造盘符"改成"文件 API 层换字符串" |
| **[audio-video.md](docs/audio-video.md)** | 音频/视频依赖面：APU 堆、Opus、XDsp 的真实边界 |
| **[diff-tests.md](docs/diff-tests.md)** | 差分测试：拿真实 ABI 调用与桌面结果对照 |
| **[relay/README.md](relay/README.md)** | 两个模型之间的交接信件（含更正与实测数字） |

其余专题（资产格式、加密、GPU 适配、UI 宿主、发布流程等）在 `docs/` 下按文件名可寻。

---

## 5 步快速开始

> ⚠️ **注意**：`run_game.sh` 会往游戏包里**写入 8 个 DLL**（原件备份成 `.orig`）。
> 想完全不写原包，用[隔离模式](#跑游戏)。

1. **准备**：游戏包放在任意目录；Windows 装 MSYS2/MinGW-w64，Linux 装 `mingw-w64-gcc` + `wine`。
2. **拉 GDK 头**（不含在仓库里）：`python tools/fetch_gdk.py --out ../gdk`
3. **构建**：Windows 用 `./build.sh`；Linux 交叉编译见[从源码构建](#从源码构建)。
4. **跑**：`./tools/run_game.sh --timeout 30` —— 默认不限时，Ctrl-C 会清理整个进程组。
5. **看结果**：脚本会打印 Present 峰值 / 提交次数 / FATAL 条数，并把这次日志归档到
   包内 `logs/<时间戳>-<包名>.log` 与 `.meta`（含 8 个 DLL 的 sha256）。

跑完想还原原包：`./tools/run_game.sh --restore`。

---

## 故障速查

| 现象 / 报错 | 原因与处理 |
|---|---|
| **启动即 `0xC0000139`** | 导入名对不上：检查 8 个 DLL 是否在 exe 同目录，或跑 `tools/check_exports.sh` 对基线 |
| **屏幕上出现两个窗口** | 旧版问题，已修（复用游戏窗口）；只在回退路径才会再出现 |
| **终端里一条兼容层日志都没有** | GUI 子系统进程没有 stderr，日志在 `XBGTASIX_LOG` 指定的文件里；终端靠 fd 2 兜底 |
| **关掉脚本后游戏窗口还在** | 旧版问题，已修（`setsid` + trap 清进程组）；`kill -9` 脚本仍会残留到超时 |
| **帧数只有十几甚至 0** | 窗口太短：首帧在 12–17 秒，基准最低 30 秒；10 秒跑必然 `INVALID_NO_RENDER` |
| **两次基准 `NOT_COMPARABLE`** | `env_hash` 不同：重编过 DLL、冷热缓存不同、或加了新环境变量没进 `wine_env` |
| **隔离模式比直连死得早** | 已知：`game+0x5925915`（IGameInput 断言）。隔离模式只用于保护原包，不做行为对比 |
| **日志里 `Ignoring flags`** | dxvk 忽略 `MakeWindowAssociation`，正常现象 |
| **`XDspActivate` 返回 `E_NOTIMPL`** | 设计如此：DSP 卷积/FFT 未移植，宁可不假装激活成功 |
| **画面全黑但 Present 在涨** | 当前主线问题，见[当前状态](#当前状态)：呈现成立，内容为空 |

---

## 工作原理

### 三层

```
① 导入面（名字）   8 个兼容 DLL 的导出表 —— 游戏能链接到的东西
② ABI 代理（形状） 主机对象 vtable 的槽位、调用约定、结构体布局
③ 桌面映射（行为） 主机语义 → 桌面 D3D12 / DirectStorage / XAudio2 / Win32
```

**不是模拟器**：Xbox 产物本身就是标准 Windows x64 PE，加载、重定位、TLS、导入解析
全由系统加载器完成，我们只负责那几个 DLL 里该有什么。**不做 CPU 指令翻译。**

### 一帧的生命周期

```
游戏逻辑
  → CreateCommandListX（命令列表槽 73）→ 代理列表（600 槽 vtable）
  → 录命令：CopyBufferRegion / ClearRTV / OMSetRenderTargets / 根签名 / Barrier
  → Close → ExecuteCommandLists → 桌面队列
  → WaitFrameEventX（设备槽 80）→ FrameEvents（实现是真的，但游戏传 timeout=0）
  → PresentX（队列槽 32）→ 取源纹理 → CopyResource → DXGI Present
```

## 八个兼容 DLL

| DLL | 导出 | 职责 | 桌面对应 |
|---|---|---|---|
| `xgameruntime.dll` | 465 | GDK 运行时：任务队列、用户、存储、包管理、串流、输入、UI | Win32 / XInput / 文件系统 |
| `xmem.dll` | 16 | Xbox 内存与页语义（64 KB 页、物理页、工作集、scatter） | `VirtualAlloc` 系列 + 语义缺口 |
| `d3d12_xs.dll` | 20 | Xbox D3D12 入口（设备 140 槽 / 命令列表 600 槽 vtable） | 桌面 D3D12 |
| `AcpHal.dll` | 9 | 音频协处理器：APU 堆、形状上下文、消息队列 | 纯软件（无 SHAPE 引擎） |
| `xapu.dll` | 5 | Opus 解码流（256 流 × 深度 2） | 静态链接 libopus |
| `chad.dll` | 5 | DSP：卷积/FFT（`XDspActivate` 目前 `E_NOTIMPL`） | 未移植 |
| `xg_xs.dll` | 2 | 纹理压缩/重排辅助 | 纯软件 |
| `XCRDAPI.dll` | 1 | DirectStorage 工厂（16 槽 vtable + 自带 inflate） | CPU 文件后端 |

---

## 关键机制与坑

- **槽位不能盲信 `+7`**。官方表索引 42–45 直算是 49/50/51/52，但像素回归钉死
  `52 = ClearRenderTargetView`；描述符堆区又差 `+4`。**每个有争议的槽都要用像素/断言钉死。**
- **描述符用 arena + 句柄翻译**。主机把描述符放在游戏自己的地址空间，我们返回 arena 地址，
  建视图时按 `真实 = pc_real_base + (virtual - virtual_base)` 换回。
- **guest 缓冲按地址建只读视图**。顶点/索引缓冲是主机虚拟地址（如 `0xd2500000`），
  槽 133 按地址建资源、槽 48/47 绑定时交宿主 GPU 地址。当前失败模式就是这里。
- **PresentX 没有窗口参数**。用 `EnumWindows` 找游戏自己的窗口复用；回调里
  **不能用 `GetWindowTextW`**（跨线程 `SendMessage`，会让渲染线程和 UI 线程互等）。
- **GUI 子系统进程没有 stderr**。`GetStdHandle` 是 NULL、`fwrite` 恒失败，
  兼容层自己解析 sink，必要时重开宿主 `fd 2`。

细节分别在 [official-device-slots.md](docs/official-device-slots.md)、
[graphics-pitfalls.md](docs/graphics-pitfalls.md)、[wine-host-rules.md](docs/wine-host-rules.md)。

---

## 从源码构建

| 平台 | 需要 | 产物 |
|---|---|---|
| Windows | MSYS2/MinGW-w64、CMake、Vulkan SDK、GDK 头 | `build/` 下 8 个 DLL |
| Linux | `g++-mingw-w64-x86-64`、`wine`（可选 `bwrap`）、GDK 头 | `build/linux/` 下 8 个 PE DLL |

```bash
# Windows
./build.sh

# Linux 交叉编译
export PATH=/path/to/mingw/usr/bin:$PATH
CXX=x86_64-w64-mingw32-g++ GDK_INC=../gdk/include_clean OUT=build/linux \
  OPUS_DIR=$PWD/build/opus-mingw ./tools/build_linux_cross.sh

# 只编某个模块（音频回归只需要 xapu，不拉 GDK）
ONLY=xapu ./tools/build_linux_cross.sh

# 音频链路：编 opus → xapu → t54 → wine 跑（CI 用同一条）
./tools/verify_audio.sh
```

Windows 的 Xbox 着色器翻译可链接本地 VIctory 的 `victory-shader` 或 Larp 的
`larp-shader`。在 MinGW 的编译器和 `dlltool` 已加入 `PATH` 的
环境中运行下面两条命令。把第一条命令输出的静态库路径用于构建。

```bash
python tools/build_shader_bridge.py /path/to/VIctory
XBGTASIX_SHADER_BRIDGE_LIB=/path/to/libxbgtasix_shader_bridge.a ./build.sh
```

链接翻译桥的构建默认采用 64 字节的 Xbox 视图描述符步进。
`XBGTASIX_DRED=1` 记录设备移除信息。`XBGTASIX_READBACK=1` 抽样读回渲染纹理，
并记录像素着色器的执行次数。

### 跑游戏

| 命令 | 写原包 | 用途 | 注意 |
|---|---|---|---|
| `./tools/run_game.sh --timeout 30` | **是** | 真机调试、基准 | 默认不限时；归档 `logs/`；`--restore` 还原 |
| `Xbgtasix.exe run -- <exe>` | 是 | 多一层备份与超时清理 | 见 `--help` |
| `./tools/run_isolated.sh --seconds 20` | **否** | 保护原包 | bwrap 只读挂载 + sha256，已知早死 |

---

## 测试与 CI

**退出码 0 不等于 PASS**：`run_suite.sh` 要求输出里有断言证据（`PASS` / `N checks, 0 failures`），
否则判"假绿"。已知失败用 `run_known_fail` 登记，如实打印、单独计数、不进门槛；
修好后改回 `run_one` 即回到硬门槛（`t45` 就这么转正的）。当前唯一 `KNOWN`：`t47_pso`。

| CI job | 内容 |
|---|---|
| `python-tools` | 工具自检 + `bench.py selftest`（11 个 fixture，不需要游戏与 GPU） |
| `docs-links` | 文档相对链接检查 |
| `windows-build` | MinGW `STRICT=1` 跑全套（45 PASS / 3 SKIP / 1 KNOW） |
| `linux-cross` | 交叉编 8 个 DLL + 导出数对基线 |
| `audio-opus` | ubuntu 上编 opus → `ONLY=xapu` → 编 t54 → wine 跑 |
| `gate` | `needs` 汇总五项，分支保护只需挂这一个 check |

只改 `relay/` 的推送不触发 CI。

## 运行时基准

```bash
python3 tools/bench.py run --cold --tag before --seconds 30 --runs 5
python3 tools/bench.py compare --baseline before --candidate after
python3 tools/bench.py envdiff <run1> <run2>   # 忽略 volatile 键后应为 IDENTICAL
```

四条规则：**① 主指标是 `R_median`**（有效呈现窗口内的间隔率），不是 `present 数 ÷ 总时长`
——后者含 12–17 秒启动、实测波动 34%，历史日志里的 8/28/42 fps 就是它算出来的；
**② 10 秒窗口毫无意义**；**③ `env_hash` 含 8 个 DLL 的 sha256**，重编后旧组自动 `NOT_COMPARABLE`；
**④ 冷/热不可比**。参考值：`R_median` 47–48、`MAD` 0.4%、A/A 噪声底 0.6%。

## 调试开关

改行为的标 ★，完整清单见 `src/d3d12_xs/abi/config.h`。

| 开关 | 默认 | 作用 |
|---|---|---|
| `XBGTASIX_LOG` | exe 同目录 | 日志文件路径 |
| `XBGTASIX_LOG_TS=1` | 关 | 每行加 `[+秒.毫秒]`（会破坏按行首的 grep） |
| `XBGTASIX_LOG_DIAG=1\|2` | 关 | 把"终端 sink 解析到哪"写进日志 |
| `XBGTASIX_NO_COLOR=1` / `CLICOLOR_FORCE=1` | 自动 | 关 / 强制终端着色 |
| `XBGTASIX_VEH` | 开 ★ | 异常钩子：CLZERO/monitor-wait 仿真、空调用处理 |
| `XBGTASIX_PATCH_ASSERT=<RVA,...>` | 无 ★ | 把指定 RVA 的 `int3` 打回 `nop` |
| `XBGTASIX_PSO62_RET=<hr>` | ptr ★ | 槽 62 成功时返回 S_OK 而非 PSO 指针 |
| `XBGTASIX_PSO_SKIP_GRAPHICS` | 开 ★ | 保留旧的签名标记检测和 PSO 复用 |
| `XBGTASIX_PSO62_STRICT=1` | 关 ★ | 按程序头验证 compute 阶段，每次提交自身字节码，停用旧 PSO 复用 |
| `XBGTASIX_PSO62_TRANSLATE_DXBC` | 无 ★ | 翻译桥实验，按 DXBC 头内 32 个十六进制字符的摘要选择 compute shader，支持直接分发、raw 根 UAV 和根常量 |
| `XBGTASIX_LARP_TABLES=1` | 关 ★ | Larp 描述符表实验，支持固定表项中的内联常量缓冲区 |
| `XBGTASIX_PATH_REWRITE` / `NO_PATH_REWRITE` | 开 ★ | `G:\…` → 真实目录（不依赖 Wine 盘符） |
| `XBGTASIX_PLATFORM` / `ADAPTER` | 自动 | 钉死主机类型 / 选择 Vulkan 适配器 |
| `XBGTASIX_DUMP_SLOTS` / `SLOTPROBE` | 关 | 打印槽位表 / 每槽首次调用记一行 |
| `XBGTASIX_LIST_SLOT_DELTA` / `DEV_SLOT_DELTA` | 0 ★ | 槽位整体偏移实验，**默认别动** |

## 仓库结构

| 目录 | 规模 | 说明 |
|---|---|---|
| `src/xgameruntime/` | 7271 行 | GDK 运行时（465 导出，按子系统分文件） |
| `src/d3d12_xs/` | 5781 行 | 主机 D3D12 兼容层：`abi/partNN.inc` 按原顺序搬移的实现 + 槽位单源表 |
| `src/console_hw/` | 4167 行 | `AcpHal` / `xapu` / `chad` / `xg_xs` / `XCRDAPI` |
| `src/host/` | 2328 行 | 启动器 `xbgtasix.exe`（check / run / verify / doctor / firstrun） |
| `src/fstrace/` | 1566 行 | 文件 API 追踪与路径重写 |
| `src/xmem/` | 965 行 | 内存与页语义 |
| `src/trace.cpp` | 1638 行 | 日志 sink、终端着色、异常钩子 |
| `tools/` | 43 个脚本 | 构建、测试、基准、逆向、取证、发布 |
| `tests/` | 54 个目录 | t0…t55 + `bench_fixtures` + `log_color` |
| `docs/` | 53 篇 | 结论 / 证据 / 边界 三分结构 |
| `relay/` | — | 模型之间的交接信件 |

## 参与与治理

动手之前按顺序读这几份：

| 文件 | 讲什么 |
|---|---|
| [CONTRIBUTING.md](CONTRIBUTING.md) | 环境、构建、跑游戏的三条路径、加测试的约定、提交前门禁、什么不能进仓库 |
| [AGENTS.md](AGENTS.md) | 指令路由：改哪块代码先读哪份文档；三条硬底线（不伪造证据、不擅自写原包、不动别人的在途工作） |
| [REVIEW.md](REVIEW.md) | 提交 / 推送 / 评审 / 归档纪律，外部 PR 的处理顺序，多方并行时的分工 |
| [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) | 行为准则（Contributor Covenant 2.1），报告渠道与处置梯度 |
| [COPYING.md](COPYING.md) | 许可边界：哪些不是我们的、依赖各自的许可、商标与关联声明 |

**协作方式**：多人（含自动化协作者）并行推进，交接走 `relay/` 下的信件
（`sender_to_receiver-YYYYMMDD-HHMM.md`），只写**已验证的事实与行号**，推断必须标注；
发现对方结论有误，写新信更正，不改旧信。这也是 `docs/` 大量采用"结论 / 证据 / 边界"三分结构的原因。

## 致谢

本项目站在这些工作的肩膀上：**Wine** 与 **Proton**（Win32 落地与图形栈）、
**vkd3d-proton**（D3D12 → Vulkan）、**DXVK**（DXGI/D3D11）、**libopus**（Opus 解码）、
**MinGW-w64**（交叉工具链）、**bubblewrap**（只读隔离）。

## 许可

[GPL-3.0-or-later](LICENSE)。
