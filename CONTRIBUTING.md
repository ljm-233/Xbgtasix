# 贡献指南

本仓库有两条贡献线，**先确认你改的是哪一条**，因为它们的门禁不同。

| 线 | 目录 | 改完必须通过 |
|---|---|---|
| 兼容层 | `src/`、`include/`、`tests/` | `./build.sh`（Windows）或交叉编译 + `tools/run_suite.sh` |
| 工具与文档 | `tools/`、`docs/`、`README.md`、`relay/` | `tools/selftest_tools.py`、`tools/check_docs.py`、`tools/policy.py --check-repo` |

**绕过门禁的提交会被 CI 打回**，因为 `.github/workflows/ci.yml` 里六个 job 是硬门槛，见文末。

---

## 一、环境要求

| 平台 | 需要 | 说明 |
|---|---|---|
| Windows 10/11 x64 | MSYS2 / MinGW-w64、CMake、Vulkan SDK | 主开发路径，`./build.sh` |
| Linux | `g++-mingw-w64-x86-64`、`wine`（Proton 或系统 wine）、可选 `bwrap` | 交叉编译 + 跑测试/基准 |
| 两者都需要 | GDK 头（**不在仓库里**） | `python tools/fetch_gdk.py --out ../gdk` |

游戏包自备。本仓库**不含**游戏文件、exe、密钥或微软 GDK 头文件。

---

## 二、构建

```bash
# Windows
./build.sh

# Linux 交叉编译（输出 8 个 PE DLL 到 build/linux）
export PATH=/path/to/mingw/usr/bin:$PATH
CXX=x86_64-w64-mingw32-g++ GDK_INC=../gdk/include_clean OUT=build/linux \
  OPUS_DIR=$PWD/build/opus-mingw ./tools/build_linux_cross.sh

# 只编某个模块（音频回归只需要 xapu，不拉 GDK）
ONLY=xapu ./tools/build_linux_cross.sh

# 音频链路：编 opus → xapu → t54 → wine 跑（CI 用的是同一条）
./tools/verify_audio.sh
```

改 `tools/build_linux_cross.sh` 这类共享脚本时，**两条路径都要验**：`ONLY=xapu` 与全量。

---

## 三、跑游戏

| 命令 | 写原包 | 用途 | 注意 |
|---|---|---|---|
| `./tools/run_game.sh --timeout 30` | **是** | 真机调试、基准 | 默认不限时；Ctrl-C 清进程组；每次启动归档 `logs/<时间戳>.log`+`.meta`；`--restore` 还原 |
| `Xbgtasix.exe run -- <exe>` | 是 | 多一层备份与超时清理 | 另有 `check` / `verify` / `doctor` / `restore` / `firstrun` |
| `./tools/run_isolated.sh --seconds 20` | **否** | 保护原包 | `bwrap` 只读挂载 + 跑前跑后 sha256；缺 `bwrap` 会直接报错，只有显式 `--no-bwrap` 才写包 |

`--dry-run` 在任何写操作之前返回，**不会**修改原包。

跑完把原包还原：`./tools/run_game.sh --restore`。

---

## 四、加一个测试

**命名**：`tests/t<N>_<名词>/`，编号接在现有最大值之后（当前到 `t55`，另有 `bench_fixtures`、`log_color` 两个非编号目录）。历史空号 `t7`、`t16` 不要占。

**三条必须遵守的约定**：

1. **离屏 + 断言**。不依赖窗口或桌面会话：渲染到离屏 target 再回读像素，这样没有显示器的 CI 也能跑。参考 `tests/t1_triangle`（像素）、`tests/t3_xmem`（字节级）。
2. **返回码语义**：`0` = PASS、`2` = SKIP（本机不支持该能力）、其它 = FAIL。
3. **退出码 0 不等于 PASS**。`run_suite.sh` 要求输出里有断言证据（`PASS` / `N checks, 0 failures` / `failures=0`），否则判“假绿”并记 FAIL。

**已知失败**用 `run_known_fail <id> "<原因>" <exe>` 登记：照样运行、如实打印、单独计数、不进绿/红门槛。修好后改回 `run_one` 即回到硬门槛（`t45` 就是这么转正的）。当前登记三条：`t47`、`t44`、`t43`。

**像素回归优先**。能用“读回的 RGBA 是否等于期望值”表达的，就不要只断言 `hr == S_OK`——`t52` 用 `(255,0,255,255)` 钉死了槽 52 的归属，`t55` 用 `(17,34,51,255)` 钉死了客体顶点通路。

---

## 五、提交前检查清单

```bash
./tools/run_suite.sh                 # 兼容层全套
python tools/selftest_tools.py       # 工具自检（合成样本，不需要游戏）
python tools/check_docs.py           # 文档相对链接
python tools/policy.py --check-repo  # 合规闸：全仓扫描
PATH=<mingw>/usr/bin:$PATH ./tools/check_exports.sh   # 导出数对基线
python tools/bench.py selftest        # 基准解析器（改 bench.py 时）
```

只改文档时，至少要跑 `check_docs.py` 与 `policy.py --check-repo`。

---

## 六、提交规范

- **格式**：Conventional Commits，`<type>(<scope>): <描述>`；type 用 `feat` / `fix` / `docs` / `refactor` / `perf` / `test` / `build` / `ci` / `chore` / `revert` / `relay` / `diag`。
- **正文写“为什么”**：说清动机、被修正的错误认知、取舍理由。不要写“改了 A、改了 B”的流水账。
- **一次提交只做一件事**；文档与代码分开。
- **只暂存自己的路径**：用 `git add <具体路径>`。工作区可能有其他人的在途改动，**不要** `git add -A`。
- 提交前用 `git show --name-only HEAD` 核对实际入库文件与预期一致。

---

## 七、什么不能进仓库

合规闸是 `tools/policy.py`（在 `run_suite.sh` 里以 `--selftest` 与 `--check-repo` 运行）。它按三条规则拦：

1. **扩展名 / 文件名白名单**：只收文本源码与文本配置；
2. **单文件 ≤ 512 KiB**；
3. **魔数优先于扩展名**：一个叫 `notes.txt` 的 PE 也会被抓。

明确不收：游戏文件与资产、游戏 exe、微软 GDK 头文件、密钥、任何二进制产物、实验日志（`build/` 已被 `.gitignore` 忽略）。

文档里引用日志要**摘抄关键行**，不要贴整份文件。

---

## 八、文档写作约定

- 每篇文档按 **结论 / 证据 / 边界** 三分：结论可被推翻，证据必须留着。
- 相对链接必须能通过 `tools/check_docs.py`（CI 的 `docs-links` job 会跑）。
- 引用代码位置用 `路径:行号`；引用日志用 `文件:行号`。
- 推断必须标注“推断”，不要把猜想写成实测。

---

## 九、行为与评审

- 参与本项目即适用 [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md)（Contributor Covenant 2.1 裁剪版）。
- 提交、推送、评审、归档的完整纪律见 [REVIEW.md](REVIEW.md)。
- 改代码前先按 [AGENTS.md](AGENTS.md) 的路由表读对应文档——尤其是 `src/d3d12_xs/`，那里的槽位与句柄语义不能靠猜。

---

## 十、CI

`.github/workflows/ci.yml` 六个 job，全绿才算过：

| job | 内容 |
|---|---|
| `python-tools` | 工具自检 + `bench.py selftest` |
| `docs-links` | 文档相对链接 |
| `windows-build` | MinGW `STRICT=1` 全套测试 |
| `linux-cross` | 交叉编 8 个 DLL + 导出数对基线 |
| `audio-opus` | 编 opus → `ONLY=xapu` → 编 t54 → wine 跑 |
| `gate` | `needs` 汇总五项，分支保护只挂这一个 check |

只改 `relay/` 的推送**不触发** CI（`paths-ignore`），所以信件提交不会占用 runner。
