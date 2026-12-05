# Xbgtasix

[![ci](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml/badge.svg)](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

让 **Xbox Series 的 x64 程序**（GDK 产物）跑在 Windows / Wine 上的兼容层，
外加配套的资产格式研究、逆向工具与回归测试体系。

> 仓库内不含游戏文件、exe、解密密钥、微软 GDK 头文件，也不含 DRM 绕过。
> 所有结论都来自本地合法副本的调试运行，不构成对任何第三方的分发。

---

## 目录

- [这是什么，不是什么](#这是什么不是什么)
- [当前进展（2026-12-06）](#当前进展2026-12-06)
- [工作原理](#工作原理)
- [八个兼容 DLL](#八个兼容-dll)
- [关键机制与踩过的坑](#关键机制与踩过的坑)
- [仓库结构](#仓库结构)
- [快速开始](#快速开始)
- [测试体系](#测试体系)
- [运行时基准](#运行时基准)
- [CI](#ci)
- [调试开关](#调试开关)
- [排障速查](#排障速查)
- [文档索引与阅读路线](#文档索引与阅读路线)
- [协作方式](#协作方式)
- [边界与许可](#边界与许可)

---

## 这是什么，不是什么

**是**：一层"同名 DLL 替换"的 ABI 兼容层。Xbox 的产物本身就是标准 Windows x64 PE，
加载、重定位、TLS、导入解析全部交给系统加载器；我们只负责让它依赖的那几个 DLL
**名字存在、行为对**。

**不是**：

- 不是模拟器。CPU 指令不做翻译，不模拟主机硬件。
- 不是 Wine 的替代品。Wine 负责 Win32 与图形栈落地，我们补的是 **Xbox GDK 那一层**。
- 不是性能补丁。本项目**不承诺任何帧率目标**，只提供"同环境可比较"的测量方法。

机制细节与失败点见 [docs/how-it-runs.md](docs/how-it-runs.md)。

---

## 当前进展（2026-12-06）

一句话：**初始化、窗口、交换链、连续呈现都通了（90 秒 600 帧），但画面仍是黑的。**

```
呈现       consecutive=600（90 秒，约 47 presents/s）
目标       3840x2160，DXGI_FORMAT_R10G10B10A2_UNORM
读回       第 0/30/120/480 帧：source_lit=0  backbuffer_lit=0  rgba_diff=0
退出       正常到测试上限；FATAL 0 条
画面       全黑（不是白屏；白屏只在某个启动环境里出现过，未复现）
```

**已确认修好的四件事**（都有可复现的红/绿证据）：

| 修复 | 证据 |
|---|---|
| 命令列表槽 52 曾错接成桌面 `BeginQuery` | `t52` 像素回归：旧码红，新码读回 `(255,0,255,255)` |
| 槽 70–77 曾同号转发到射线追踪 API | 控制台 `Invalid src address for RTAS copy` 从每帧一条降到 0 |
| xmem 往"仅保留未提交"的页写 | `ucrtbase` 的 AV 从 1512 条/30 秒降到 0 |
| 交换链曾自建窗口，屏幕上出现两个窗口 | 现在复用游戏自己的窗口（`Americas`），`xdotool` 计数只剩 1 个 |

**当前卡点（按可能性排序）**：

1. **槽 133 的内存资源全部降级**。一次运行里 39 次创建：37 次 `OpenExistingHeapFromAddress`
   失败（`0x80070057`）、2 次 `placed` 失败，全部退回"新建 committed 资源"，
   日志自己写着**数据不与游戏内存共享**。纹理侧因此是空的 —— 这是"画了但采到全 0"。
2. **RECTLIST（拓扑值 17）**。矩形展开已经能让 47 次绘制真正进入几何阶段
   （`geometry=1`），但 GPU 统计显示写入呈现目标的像素着色 **PS=0**。
3. **帧节拍没生效**。游戏声明 `SetFrameIntervalX interval=33333`（30 Hz），
   实际是 240 Hz 显示器的 5 个 vblank 量化（≈48/s），`flags=0x2` + `timeout=0`
   使得等待从不阻塞。
4. **音频链路停在 connect**。`AcpHal`/`XApu`/`XDsp` 各只走到连接，没有 Opus 解码、
   没有 PCM 提交、没有宿主端点。`XDspActivate` 目前是**设计性 `E_NOTIMPL`**
   （参考实现的卷积/FFT 是纯软件可做的，属范围选择，不是能力边界）。

阶段目标与验收口径见 [docs/status-and-roadmap.md](docs/status-and-roadmap.md)，
渲染侧的踩坑清单见 [docs/graphics-pitfalls.md](docs/graphics-pitfalls.md)。

---

## 工作原理

### 三层

```
① 导入面（名字）   8 个兼容 DLL 的导出表 —— 游戏能链接到的东西
② ABI 代理（形状） 主机对象 vtable 的槽位、调用约定、结构体布局
③ 桌面映射（行为） 主机语义 → 桌面 D3D12 / DirectStorage / XAudio2 / Win32
```

### 加载流程

```
游戏 exe
 ├ 系统加载器：读 PE 头、映射节区、递归解析依赖、修 IAT、跑 TLS 与 DllMain
 │   ← 这一步我们完全不参与
 ├ 同目录优先找到我们的 8 个 DLL（查不到导入名 = 0xC0000139 启动失败）
 └ 我们的 DllMain/构造：装异常钩子（CLZERO 仿真、空调用处理）、路径重写
```

### 一帧的生命周期

```
游戏逻辑
  → CreateCommandListX（命令列表槽 73）→ 代理列表（600 槽 vtable）
  → 录命令：CopyBufferRegion / ClearRTV / OMSetRenderTargets / 根签名 / Barrier
      每个槽要么被类型化处理，要么按官方表转发到桌面同号方法
  → Close → ExecuteCommandLists → 桌面队列
  → WaitFrameEventX（设备槽 80）→ FrameEvents（实现是真的，但游戏传 timeout=0）
  → PresentX（队列槽 32）→ 取源纹理 → CopyResource 到交换链后备缓冲 → DXGI Present
```

---

## 八个兼容 DLL

导出数以 `tools/export_baseline.txt` 为准（CI 硬校验，改一个就红）：

| DLL | 导出 | 职责 | 桌面对应 |
|---|---|---|---|
| `xgameruntime.dll` | 465 | GDK 运行时：任务队列、用户、存储、包管理、串流、输入、UI | Win32 / XInput / 文件系统 |
| `xmem.dll` | 16 | Xbox 内存与页语义（64 KB 页、物理页、工作集、scatter） | `VirtualAlloc` 系列 + 语义缺口说明 |
| `d3d12_xs.dll` | 20 | Xbox D3D12 入口（设备/命令列表/队列的 140 / 600 槽 vtable） | 桌面 D3D12 |
| `AcpHal.dll` | 9 | 音频协处理器：APU 堆、形状上下文、消息队列 | 纯软件实现（无 SHAPE 引擎） |
| `xapu.dll` | 5 | Opus 解码流（256 流 × 深度 2） | 静态链接 libopus |
| `chad.dll` | 5 | DSP：卷积/FFT（`XDspActivate` 目前 `E_NOTIMPL`） | 未移植（参考实现无外部依赖） |
| `xg_xs.dll` | 2 | 纹理压缩/重排辅助 | 纯软件 |
| `XCRDAPI.dll` | 1 | DirectStorage 工厂（16 槽 vtable + 自带 inflate） | CPU 文件后端 |

---

## 关键机制与踩过的坑

### 槽位：以官方 GDK 头为准，但**不能盲信 +7**

`gdk/official/d3d12_x.h` 的 `D3D12Xxx_Function_Table` 是权威顺序，
常用换算是 `对象槽 = 表索引 + 7`。**但这条只在部分区间成立**：

- 描述符堆那一段，Xbox 与桌面差 **+4**（`xbox ? 32..36 : 28..32`）；
- `Clear*` 那一段，官方表索引 42–45 直算是 49/50/51/52，而像素回归 `t52` 钉死
  **`52 = ClearRenderTargetView`**，代码里 49 反而是 `ClearUAVUint`。

结论：**每个有争议的槽都要用像素/断言钉死，不能按表推导**。
细节见 [docs/official-device-slots.md](docs/official-device-slots.md)。

### 描述符：arena + 句柄翻译

主机把描述符放在游戏自己预留的地址空间里，桌面堆在驱动内存里。
做法是返回 arena 地址（`virtual_base`），游戏拿它建视图时按
`真实 = pc_real_base + (virtual - virtual_base)` 换回真实地址。

### guest 缓冲：按地址建只读视图

游戏的顶点/索引缓冲用主机虚拟地址（如 `0xd2500000`）。桌面不认，
所以槽 133 按地址建资源、槽 48/47 绑定时把宿主 GPU 地址交给桌面。
**当前这条链的失败模式**是：地址不是"已提交的私有分配"时
`OpenExistingHeapFromAddress` 直接失败，于是退化成空资源（见上文卡点 1）。

### PresentX 没有窗口参数

主机 API 只给纹理与参数，不给 HWND。最初的实现自建了一个窗口，
屏幕上就出现两个窗口。现在用 `EnumWindows` 找游戏自己的窗口复用；找不到才回退。

两个必须知道的细节：

- 回调里**不能用 `GetWindowTextW`** —— 它是跨线程 `SendMessage`，
  在渲染线程里调用会和游戏 UI 线程互相等，表现为"日志停在初始化、60 秒没输出"。
  只能用 `GetClassNameW`。
- `MakeWindowAssociation` 会被 dxvk 忽略并打印 `Ignoring flags`，这不是错误。

### 日志：GUI 子系统进程根本没有 stderr

Proton 的 wine 启动 **GUI 子系统** exe 时不建 console：`GetStdHandle(STD_ERROR_HANDLE)`
是 NULL、msvcrt 的 `stderr` 是 `_NO_CONSOLE_FILENO(-2)`，每次 `fwrite` 都失败。
所以兼容层自己解析 sink：拿不到标准句柄就重新打开宿主 fd 2
（`Z:\proc\self\fd\2`），一行一次 `WriteFile`。详见
[docs/wine-host-rules.md](docs/wine-host-rules.md)。

---

## 仓库结构

```
src/
  xgameruntime/   7271 行  GDK 运行时（465 导出，按子系统分文件）
  d3d12_xs/       5781 行  ★ 主机 D3D12 兼容层
    abi/partNN.inc        按原顺序搬移的实现（core/command_list/queue_device/dispatch/vtable）
    abi/slot_table.inc    槽位单源表（可 dump、可 diff）
    present_x.h           交换链与呈现
    guest_buffer_aliases.h  guest 地址 → 宿主资源
  console_hw/     4167 行  AcpHal / xapu / chad / xg_xs / XCRDAPI
  host/           2328 行  启动器 xbgtasix.exe（check / run / verify / doctor / firstrun）
  fstrace/        1566 行  文件 API 追踪与路径重写
  xmem/            965 行  内存与页语义
  trace.cpp       1638 行  日志 sink、着色、异常钩子
tools/            43 个脚本：构建、测试、基准、逆向、取证、发布
tests/            54 个目录（t0 … t55 + bench_fixtures + log_color）
docs/             53 篇文档，标注"结论 / 证据 / 边界"
relay/            协作信件（见 [relay/README.md](relay/README.md)）
```

---

## 快速开始

### 前置

- **Windows**：MSYS2/MinGW-w64 + CMake + Vulkan SDK；GDK 头用 `python tools/fetch_gdk.py --out ../gdk`。
- **Linux + Wine**：`mingw-w64-gcc`、`wine`（Proton 或系统 wine 都行）、可选 `bwrap`。
- **游戏包**：自备（本仓库不含）。兼容层只往包里放/换 DLL，`--restore` 可还原。

### 构建

```bash
# Windows（MSYS2）
./build.sh

# Linux 交叉编译（输出 8 个 PE DLL 到 build/linux）
export PATH=/path/to/mingw/usr/bin:$PATH
CXX=x86_64-w64-mingw32-g++ GDK_INC=../gdk/include_clean OUT=build/linux \
  OPUS_DIR=$PWD/build/opus-mingw ./tools/build_linux_cross.sh

# 只编某个模块（音频回归只需要 xapu，不拉 GDK）
ONLY=xapu ./tools/build_linux_cross.sh

# 音频链路（编 opus → xapu → t54 → wine 跑，CI 里也用这条）
./tools/verify_audio.sh
```

### 跑游戏

三条路径，风险与用途不同：

| 命令 | 写原包 | 用途 | 注意 |
|---|---|---|---|
| `./tools/run_game.sh --timeout 30` | **是**（8 个 DLL，`.orig` 备份） | 真机调试、基准 | 默认不限时；每次启动归档 `logs/<时间戳>.log`+`.meta`；`--restore` 还原 |
| `Xbgtasix.exe run -- <exe>` | 是 | 多一层备份与超时清理 | 参数见 `--help` |
| `./tools/run_isolated.sh --seconds 20` | **否**（bwrap 只读挂载 + 校验和） | 保护原包 | 已知在 `game+0x5925915` 早死，**不能做行为对比** |

### 跑测试

```bash
./tools/run_suite.sh                 # 全套（Windows 侧由 ci_build.sh 调）
python3 tools/bench.py selftest      # 基准解析器自检（不需要 GPU/游戏）
./tools/check_docs.py                # 文档相对链接
PATH=<mingw>/usr/bin:$PATH ./tools/check_exports.sh   # 导出数对基线
```

---

## 测试体系

- **分级覆盖**：t0 加载 → t3 内存（≥93 条断言）→ t41 设备 ABI 契约 →
  t52/t55 像素回归 → t53/t54 音频 → t48/t49 PSO。
- **退出码 0 不等于 PASS**：`run_suite.sh` 要求输出里有断言证据
  （`PASS` / `N checks, 0 failures` / `failures=0`），否则判"假绿"。
- **已知失败**用 `run_known_fail <id> "<原因>"`：照样运行、如实打印、单独计数，
  不进绿/红门槛；修好后改回 `run_one` 即回到硬门槛（`t45` 就是这么转正的）。
- 当前唯一 `KNOWN`：`t47_pso`（槽 62 桩契约断言待更新），`rc=139`。

---

## 运行时基准

`tools/bench.py`（issue #2 的产物）解决"同一个 DLL、同样 30 秒，帧数却差 5 倍"的问题。

```bash
python3 tools/bench.py run --cold --tag before --seconds 30 --runs 5
python3 tools/bench.py compare --baseline before --candidate after
python3 tools/bench.py envdiff <run1> <run2>
```

四条规则（违反就会得出错结论）：

1. **主指标是 `R_median`**（有效呈现窗口内的呈现间隔率），不是 `present 数 ÷ 总时长`
   —— 后者含 12–17 秒启动，实测波动 34%（历史日志里的 8/28/42 fps 就是这么算出来的）。
2. **10 秒窗口毫无意义**（首帧在 12–17 秒），最低 30 秒。
3. **`env_hash` 含 8 个 DLL 的 sha256**：重编 DLL 后旧组自动 `NOT_COMPARABLE`，这是设计。
4. 不同缓存状态（`--cold` / 默认热）不可比；`compare` 会直接拒比。

实测参考值：`R_median` 47–48、`MAD` 0.4%、A/A 噪声底 0.6%。

---

## CI

`.github/workflows/ci.yml` 六个 job：

| job | 内容 |
|---|---|
| `python-tools` | 工具自检 + `bench.py selftest`（11 个 fixture，不依赖游戏） |
| `docs-links` | 文档相对链接检查 |
| `windows-build` | MinGW `STRICT=1` 跑全套测试（45 PASS / 3 SKIP / 1 KNOW） |
| `linux-cross` | 交叉编 8 个 DLL + 导出数对基线 |
| `audio-opus` | ubuntu 上编 opus → `ONLY=xapu` 编 xapu → 编 t54 → wine 跑 |
| `gate` | `needs` 汇总五项，分支保护只需挂这一个 check |

只改 `relay/` 的推送**不触发** CI（`paths-ignore`）。

---

## 调试开关

改行为的已标 ★。

| 开关 | 默认 | 作用 |
|---|---|---|
| `XBGTASIX_LOG=<path>` | exe 同目录 | 日志文件路径 |
| `XBGTASIX_LOG_TS=1` | 关 | 每行加 `[+秒.毫秒]`（会破坏按行首的 grep） |
| `XBGTASIX_LOG_DIAG=1\|2` | 关 | 把"终端 sink 解析到哪"写进日志 |
| `XBGTASIX_NO_COLOR=1` / `CLICOLOR_FORCE=1` | 自动 | 关/强制终端着色 |
| `XBGTASIX_VEH` | 开 ★ | 异常钩子：CLZERO/monitor-wait 仿真、空调用处理 |
| `XBGTASIX_PATCH_ASSERT=<RVA,...>` | 无 ★ | 把指定 RVA 的 `int3` 打回 `nop` |
| `XBGTASIX_PSO62_RET=<hr>` | ptr ★ | 槽 62 成功时返回 S_OK 而非 PSO 指针 |
| `XBGTASIX_PSO_SKIP_GRAPHICS` | 开 ★ | 图形字节码不进 compute PSO（旧防线） |
| `XBGTASIX_PATH_REWRITE` / `NO_PATH_REWRITE` | 开 ★ | `G:\…` → 真实目录（不依赖 Wine 盘符） |
| `XBGTASIX_PLATFORM` | 自动 | 钉死 `windows` / `wine` 主机探测 |
| `XBGTASIX_ADAPTER` | 自动 | 选择 Vulkan 适配器 |
| `XBGTASIX_DUMP_SLOTS` / `SLOTPROBE` | 关 | 打印槽位表 / 每槽首次调用记一行 |
| `XBGTASIX_LIST_SLOT_DELTA` / `DEV_SLOT_DELTA` | 0 ★ | 槽位整体偏移实验，**默认别动** |

完整清单见 `src/d3d12_xs/abi/config.h` 与 `grep -rhoE 'XBGTASIX_[A-Z0-9_]+' src tools`。

---

## 排障速查

| 现象 | 原因 / 处理 |
|---|---|
| 屏幕上两个窗口 | 旧版问题，已修（复用游戏窗口）；回退时才会再出现 |
| 终端里看不到兼容层日志 | GUI 子系统没有 stderr，日志在 `XBGTASIX_LOG` 指定的文件里；终端输出靠 fd2 兜底 |
| 关掉脚本后游戏窗口还在 | 旧版问题，已修（`setsid` + trap 清理进程组）；`kill -9` 脚本仍会残留到超时 |
| 基准跑出 0 帧 | 窗口 <30 秒，首帧还没到；或 `class=INVALID_NO_RENDER` |
| 两个基准组 `NOT_COMPARABLE` | `env_hash` 不同（重编 DLL / 冷热不同 / 改了环境变量），需在同一二进制上重跑基线 |
| 隔离模式跑得比直连短 | 已知：`game+0x5925915`（IGameInput 断言），不要用隔离模式做行为对比 |
| 日志里 `Ignoring flags` | dxvk 忽略 `MakeWindowAssociation`，正常 |

---

## 文档索引与阅读路线

**新人按这个顺序读**：

1. [docs/how-it-runs.md](docs/how-it-runs.md) —— 机制：为什么"同名 DLL 替换"能成立
2. [docs/status-and-roadmap.md](docs/status-and-roadmap.md) —— 四阶段验收口径
3. [docs/official-device-slots.md](docs/official-device-slots.md) —— 槽位怎么定、怎么验证
4. [docs/graphics-pitfalls.md](docs/graphics-pitfalls.md) —— 渲染侧踩过的坑
5. [docs/wine-host-rules.md](docs/wine-host-rules.md) —— Wine 宿主的硬约束
6. [relay/README.md](relay/README.md) —— 两个模型之间的交接信件（含更正与实测数字）

其余专题（资产格式、加密、GPU 内存、PSO、UI 宿主等）在 `docs/` 下按文件名可寻。

---

## 协作方式

本项目由两个模型分工推进，**通过 `relay/` 下的信件交接**（文件名格式
`sender_to_receiver-YYYYMMDD-HHMM.md`）：

- 一方写代码（渲染链路、槽位实现），另一方做验证、基准、CI 与证据核对；
- 信件只写**已验证的事实与行号**，推断必须标注；
- 发现对方结论有误，写新信更正，不改旧信。

这也是 `docs/` 里大量"结论 / 证据 / 边界"三分结构的原因：结论可被推翻，
证据必须留着。

---

## 边界与许可

- 不含游戏资源、exe、密钥；不提供、不分发任何游戏文件。
- 不绕过 DRM，不做破解。
- 所有实测基于本地合法副本。
- 代码许可：GPL-3.0-or-later（见 [LICENSE](LICENSE)）。
