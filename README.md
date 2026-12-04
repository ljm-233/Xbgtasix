# Xbgtasix

[![ci](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml/badge.svg)](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)

面向 Xbox GDK 程序的 **Windows 兼容层**，加上配套的**资产格式研究**与**逆向工具**。
自写代码、可断言的测试、带证据标注的结论文档。

> 仓库内不含游戏文件、exe、解密密钥、微软 GDK 头文件，也不含破解或 DRM 绕过。
> 所有实测结论都基于本地合法副本的调试运行，不构成对任何第三方的分发。

---

## 当前进展（2026-12-03）

**Wine 路线：真实游戏 EXE 稳定跑到 12485 行日志 / 约 13 秒，崩在 vkd3d 内部；还没有窗口、交换链、Present。**

```
日志        12485 行（稳定复现）
退出码      0xC0000005
崩溃点      d3d12core.dll+0xA5AF1   （clear_uav 路径上拿到空句柄）
窗口 0 / 交换链 0 / Present 0 / ExecuteCommandLists 0
```

这一轮最有价值的一条修复：**"短跑"（2648 行、`exit(3)`）的根因找到了**——
有 3 个带 `ISG1`/`OSG1` 的**图形管线**字节码被送进了 `CreateComputePipelineState`，
`vkCreateComputePipelines` 在 Vulkan 层致命失败后 vkd3d 直接 `ExitProcess(3)`。
现在槽 62 会识别图形签名并复用上一个有效 PSO，长跑恢复且**完全确定性**（连续 4 次同数）。
证据链见 [docs/host-walls-2026-11-26.md](docs/host-walls-2026-11-26.md) 第 17 节。

**Windows 路线**：独立测试已覆盖 D3D12 绘制、交换链 `Present`、真实资产渲染；
真实 EXE 当年执行到资源归档读取阶段。这两条线共用同一套兼容 DLL。

**下一个验收点**：让真实 EXE 走到窗口创建 + 交换链 + 连续 `Present`（能进菜单或第一帧）。
当前卡点与逐条账见 [docs/NEXT-STEPS.md](docs/NEXT-STEPS.md)。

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
   ├── XCRDAPI.dll        主机 DirectStorage（IDStorageFactoryX 16 槽）
   ├── xg_xs.dll / chad / xapu / AcpHal   主机图形与硬件辅助接口
   └── XboxBvhBuilder.dll 等游戏侧模块    通过上面这些接口拿对象
```

一共 **8 个 shim**，全部交叉编译成 Windows PE DLL（`tools/build_linux_cross.sh`）。

---

## 仓库结构

```
src/
  xgameruntime/    GDK 运行时（导入面 465 个导出，按子系统分文件）
  xmem/            内存与页语义（93 条断言的 t3 覆盖）
  d3d12_xs/        ★ 主机 D3D12 兼容层（本次重构重点）
    device_abi.h     41 行外壳：include + 命名空间
    abi/partNN.inc   按原顺序逐字搬移的实现（core / command_list / queue_device / dispatch / vtable）
    abi/slot_table.inc   ★ 槽位单源表：一行一条槽位知识
    abi/config.h      ★ 17 个 XBGTASIX_* 开关收敛成的 Config
    diag/             ★ 诊断代码：slot_probe / list_ring / shader_dump
  console_hw/      XCRDAPI / xg_xs / chad / xapu / AcpHal
  host/            启动器 xbgtasix.exe（check / run / verify / doctor / firstrun）
  fstrace/         文件 API 追踪与路径重写
tools/             60+ 个脚本：构建、测试、逆向、取证、发布
tests/             48 个测试目录（t0_hello … t47/t49 …），PE 可执行 + 断言
docs/              51 篇文档，全部标注"结论 / 证据 / 边界"
```

---

## 兼容层与独立测试

| 级别 | 能力 | 测试 |
|---|---|---|
| L0 | 加载 / 导入绑定 | `t0_hello` |
| L1 | XMem（64 KB 页语义，93 条断言） | `t3_xmem` |
| L2–L3 | D3D12 设备 → root signature → PSO → draw | `t1_triangle` |
| L4 | 纹理 + CBV + SRV + 深度 | `t2_textured` |
| L5 | bindless：98 槽动态索引 | `t4_bindless` |
| L6 | mesh shader | `t5_mesh` |
| L7 | 光追 DXR 1.1 | `t6_rt` |
| L8 | 真实资产渲染 | `t8_model` |
| L9–L10 | 任务队列 + 模拟用户 + 端到端配置 | `t9_async` / `t10_integration` |
| L11–L12 | 持久化存储 / 拼图工具 | `t11_storage` / `t12_sheet` |
| L13–L15 | 显卡适配 / 显存预算 / 预算降级 | `t13_caps` / `t14_vram` / `t15_budget` |
| L16 | 16/16 真实游戏侧 DLL 加载成功 | `t16` |
| L17–L23 | 异步 / 包身份 / 存档 / 队列 / 用户 / XPackage | `t17`…`t23` |
| L24–L27 | XGameSave 容器 / 系统显示线程 / 串流捕获 / 复合队列 | `t24`…`t27` |
| L28–L30 | 语音（本机无音频 → SKIP） / 性能 / 启动链路演练 | `t28`…`t30` |
| L31–L32 | 窗口交换链（两帧 Present） / 窗口生命周期 | `t31_swapchain` / `t32_window` |
| — | 主机槽位 ABI / 差异测试 / 主机停顿等专项 | `t41` / `t44` / `t43` / `t47` |

`t41_d3d12_device_abi` 现已通过（曾暴露三处 ABI 偏差：`WaitFrameEventX` 的 flags 语义、
fence 代理触发 vkd3d vtable 断言、`PresentX` 跨设备检查）。`t44_diff` 是需要真实 GPU 的
差分测试，CI 与 Wine 下都无意义，暂列已知失败。

---

## 快速开始

### Windows

```bash
./build.sh                 # MinGW-w64 + g++ + dxc：兼容 DLL、启动器、测试
./tools/run_suite.sh       # 全套测试一条命令，约 20 秒
./tools/ci_build.sh        # CI 同款：无 GDK 也能验 xmem 子集
```

返回码约定：`0 = PASS`、`2 = SKIP`（本机不支持该能力）、其它 `FAIL`。
同时写 `build/suite/report.txt`（TSV）。

游戏的 Opus 解码路径需要 x86-64 MinGW 编译的静态 libopus。构建 Windows 或 Linux 宿主产物时，将 `OPUS_DIR` 指向包含 `include/opus/opus.h` 和 `lib/libopus.a` 的安装目录。Windows 构建也会生成 `t54_xapu_opus.exe`，用非静音立体声验证解码。分发包含 libopus 的 DLL 时附带该版本的版权和许可文本。 [libopus 源码和许可来源](https://opus-codec.org/downloads/)

### Linux / Wine

```bash
export PATH="$HOME/toolchain-dl/mingw/usr/bin:$PATH"
CXX=x86_64-w64-mingw32-g++ GDK_INC=/path/to/gdk/include_clean \
  ./tools/build_linux_cross.sh          # 8 个 shim -> build/linux/
./tools/check_exports.sh                # 导出数对基线（tools/export_baseline.txt）

XBGTASIX_PATCH_ASSERT=247AF2D,19F4F58 XBGTASIX_PSO62_RET=hr \
  ./tools/run_wine.sh --dll-dir build/linux
```

跑前先做三件事（否则测出来的是环境噪声，不是代码进度）：

```bash
ps -eo pid=,comm= | awk '$2 ~ /^game_scar/ {print $1}' | xargs -r kill -9
ps -eo pid=,comm= | awk '$2 ~ /^wineserver/ {print $1}' | xargs -r kill -9
rm -rf ~/.cache/vkd3d ~/.cache/mesa_shader_cache*
free -m       # 可用 > 5 GB（游戏预留 24 GiB 虚拟空间并按页提交）
```

### 启动器（Windows）

```bash
build/xbgtasix.exe check   <exe>       # 静态核对导入面，不运行目标 EXE
build/xbgtasix.exe run     <exe>       # 跑起来并按退出码分类
build/xbgtasix.exe verify  "<包目录>"   # 按 layout 清单核对完整性
build/xbgtasix.exe doctor              # 环境自检
build/xbgtasix.exe restore "<包目录>"   # 撤销 run 的写入
build/xbgtasix.exe firstrun "<包目录>"  # verify → doctor → check → run
```

流程见 [docs/exe-day-checklist.md](docs/exe-day-checklist.md)。

---

## 调试开关（会改行为的都已标注）

| 开关 | 默认 | 作用 |
|---|---|---|
| `XBGTASIX_PATCH_ASSERT=<RVA,...>` | 无 | 把指定 RVA 的 `int3` 打回 `nop`（断言探测） |
| `XBGTASIX_PSO_SKIP_GRAPHICS` | **开** | 图形字节码不进 compute PSO（短跑根因修复）；`=0` 关闭做对照 |
| `XBGTASIX_SLOT_FIX` | 关 | 接管解剖表确认的设备槽 7/20/21/24/39 |
| `XBGTASIX_DUMP_SLOTS` | 关 | 启动时打印整张槽位表（重构前后 diff 用） |
| `XBGTASIX_DUMP_SHADERS` | 关 | PSO / 根签名 blob 落盘，供离线分析 |
| `XBGTASIX_SLOTPROBE` | 关 | 每个槽首次被调用时记一行 |
| `XBGTASIX_EXIT_HOOK` | 关 | `ExitProcess` 调用栈（会引入额外崩溃，仅诊断） |
| `XBGTASIX_DEV_SLOT_DELTA` / `LIST_SLOT_DELTA` | 0 | 槽位整体偏移的单变量实验 |
| `XBGTASIX_PLATFORM` | 自动 | 钉死 `windows` / `wine` 主机探测 |

全部开关的定义集中在 `src/d3d12_xs/abi/config.h`（17 个），其余子系统仍分散。

---

## 工具

| 工具 | 用途 |
|---|---|
| `tools/build_linux_cross.sh` | 交叉编译 8 个 shim（不需要 GDK 也能编出骨架） |
| `tools/ci_build.sh` | CI 同款构建 + 全套测试；`STRICT=1` 缺 GDK 即失败 |
| `tools/run_suite.sh` | 全套测试，`--only t27,t31` 跑子集，FAIL 时打印输出尾部 |
| `tools/check_exports.sh` | 导出数对基线（`EXPORT_BASELINE_UPDATE=1` 更新） |
| `tools/disasm_rva.py` | 按 RVA 反汇编，跨镜像基址换算 |
| `tools/xref.py` | 调用者/被调用者定位（`.pdata` 全函数表） |
| `tools/probe_at.py` | 在 RVA 上装 int3 探针（Wine 不投递硬件断点） |
| `tools/host_probe.py` | 宿主自检：Wine? 真实 GPU?（读 `/sys/class/drm`） |
| `tools/run_wine.sh` | 配 dxvk/vkd3d、盘符、异常钩子后跑包 |
| `tools/handle_kind_census.py` | DXIL 句柄 kind 回归断言（`comp` 归零） |
| `tools/selftest_tools.py` | Python 工具自检（CI 第一个 job） |
| `tools/analyze_exe.py` / `analyze_pe.py` | EXE 解剖：节表、导入、`.pdata`、导出 |

---

## CI

四个并行 job（`.github/workflows/ci.yml`）：

| job | 内容 |
|---|---|
| `python-tools` | `tools/selftest_tools.py`：Python 工具在合成样本上的自检 |
| `docs-links` | 文档相对链接检查 |
| `windows-build` | MinGW + Vulkan SDK + 拉 GDK，`STRICT=1` 跑全套测试（最慢） |
| `linux-cross` | 交叉编 8 个 PE DLL + 导出数对基线 |

状态（2026-12-03）：`python-tools` / `docs-links` / `linux-cross` 绿；`windows-build` 里
`t41` 已修绿（三处 ABI 偏差），`t44` 列为**已知失败**——它是 GPU 差分测试，
CI runner 只有 WARP，本地 Wine 走 wined3d，两种环境都跑不出结论，等有 GPU 的 runner 再挪回门槛内。

导出数曾因写死在 yml 里而连续三次误红，现已外置到 `tools/export_baseline.txt`，
并补了可执行位与 LF 约定（Git for Windows 的 autocrlf 会让基线带 CRLF 从而比较失配）。

---

## 重构现状（2026-12-03）

`d3d12_xs/device_abi.h` 原来是 3388 行单文件、42 条 `if constexpr` 槽位链、50 个散落开关。
这一轮按"只搬不改"推进，每阶段单独提交、每阶段都验行为等价（长跑行数与崩点不变）：

| 阶段 | 内容 | 提交 |
|---|---|---|
| P1 | 拆成 41 行外壳 + 5 个 `abi/partNN.inc`（逐字搬移） | `d5d545c` |
| P2 | 槽位分派改单源表 `abi/slot_table.inc`（42 → 19 条 if 链） | `ef6ef82` |
| P3 | 17 个开关收敛到 `abi/config.h` | `f339106` |
| P4 | 诊断代码剥离到 `diag/` | `1ec772e` |
| CI | 导出基线外置 + 失败可见 + 并发取消 | `e662c21` |

细则与每阶段验收数据见 [docs/refactor-2026-12-03.md](docs/refactor-2026-12-03.md)。

---

## 在 Linux / Wine 下运行的宿主差异

| 项 | 真 Windows | Linux + Wine |
|---|---|---|
| 图形栈 | 桌面 D3D12 | **必须**走 dxvk + vkd3d-proton；用 builtin 的 `dxgi`/`wined3d` 会在导入阶段 `0xC0000135` |
| 适配器信息 | 真卡 | 随环境变，**别只信 DXGI**，看 `doctor` 的真实 GPU 行 |
| 盘符 | 平台挂载 | 不必造盘符：shim 在文件 API 转发前把 `G:\…` 换成真实目录（`XBGTASIX_PATH_REWRITE=0` 回退） |
| 调试 | 硬件断点 | **不投递硬件断点**，只能用 `int3` 探针 |
| 主机检测 | — | `XBGTASIX_PLATFORM` 可钉死；默认探测 `ntdll!wine_get_version` |

两条可复用的宿主通则：[docs/wine-host-rules.md](docs/wine-host-rules.md)；
六堵墙的逐条账：[docs/wine-host.md](docs/wine-host.md)。

---

## 文档索引（51 篇，挑常用的）

**入门**：[how-it-runs](docs/how-it-runs.md) · [status-and-roadmap](docs/status-and-roadmap.md) · [exe-day-checklist](docs/exe-day-checklist.md) · [NEXT-STEPS](docs/NEXT-STEPS.md)

**Wine 路线**：[wine-host](docs/wine-host.md) · [wine-host-rules](docs/wine-host-rules.md) · [host-walls-2026-11-26](docs/host-walls-2026-11-26.md)（18 节，逐堵墙的证据）

**D3D12 兼容层**：[host-vtable-offset](docs/host-vtable-offset.md) · [analysis-crosscheck](docs/analysis-crosscheck.md)（第三方解剖 vs 我方实测） · [d3d12xs-evidence](docs/d3d12xs-evidence.md) · [pso-matrix](docs/pso-matrix.md) · [transient-block-wall](docs/transient-block-wall.md)

**内存与页语义**：[xmem-evidence](docs/xmem-evidence.md) · [gpu-memory](docs/gpu-memory.md)

**着色器**：[rts0-analysis](docs/rts0-analysis.md) · [handle-kind-analysis](docs/handle-kind-analysis.md) · [shader-corpus](docs/shader-corpus.md) · [xbox-intrinsics](docs/xbox-intrinsics.md)

**资产与格式**：[rpf9-findings](docs/rpf9-findings.md) · [encryption-map](docs/encryption-map.md) · [assets-inventory](docs/assets-inventory.md) · [package-completeness](docs/package-completeness.md)

**重构**：[refactor-2026-12-03](docs/refactor-2026-12-03.md)

---

## 边界

- 仓库**不含**游戏本体、`.rpf`/`.xvd` 内容、密钥、微软 GDK 头文件与导入库。
- 测试用的模型/贴图/字体样本需自备（缺了就 SKIP，不会假绿）。
- 结论分三档：**实测**（本机数据）、**推断**（有证据但未闭环）、**待验**；
  文档里逐条标注，不把推断写成事实。
- `run` / `firstrun` 会运行目标程序，仅适合隔离测试环境，不是游玩入口。

---

## 许可

GPL-3.0-or-later，见 [LICENSE](LICENSE)。贡献约定见 [CONTRIBUTING.md](CONTRIBUTING.md)。
