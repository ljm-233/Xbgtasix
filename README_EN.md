<div align="center">

# Xbgtasix

Runs **Xbox Series x64 titles** on Windows / Wine: an ABI compatibility layer built on same-named DLL
replacement, plus assert-driven regression tests, a runtime benchmark and evidence-tagged documentation.

**English** · [简体中文](README.md)

[![ci](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml/badge.svg)](https://github.com/ljm-233/Xbgtasix/actions/workflows/ci.yml)
[![license](https://img.shields.io/badge/license-GPL--3.0--or--later-blue.svg)](LICENSE)
![platform](https://img.shields.io/badge/platform-Windows%20%7C%20Wine-blue)
![exports](https://img.shields.io/badge/exports-495-informational)
![tests](https://img.shields.io/badge/tests-54%20suites-informational)

[Quick start](#5-step-quick-start) · [Troubleshooting](#troubleshooting) · [Docs hub](#docs-hub) · [How it works](#how-it-works) · [Build from source](#build-from-source) · [Contributing](CONTRIBUTING.md)

</div>

---

> **This repository contains no game files, executables, keys or Microsoft GDK headers.** Bring your own
> legitimate copy. Not affiliated with or endorsed by the game's developer, publisher or Microsoft.
> No DRM circumvention.

**State as of 2026-12-06**: initialisation, window, swap chain and continuous present all work
(600 frames in 90 seconds) — **the picture is still black**. Strongest current suspect: 37 of 37 memory
resources in slot 133 degrade to allocations that do not share the game's memory.

---

## Features

- **Eight DLLs, 495 exports**: `xgameruntime`(465) / `xmem`(16) / `d3d12_xs`(20) / `AcpHal`(9) /
  `xapu`(5) / `chad`(5) / `xg_xs`(2) / `XCRDAPI`(1). CI checks every count against a baseline.
- **Single-source slot table**: 140 device slots, 600 command-list slots, dumped and diffed from one place.
- **Pixel-level regressions**: not "did it error", but "what RGBA did we read back". `t52` pins slot 52
  with `(255,0,255,255)`.
- **Runtime benchmark**: `R_median` varies 2.2 %, A/A noise floor 0.6 % — turning "5× difference in 30 s"
  into a comparable number.
- **Read-only isolated runs**: `bwrap` read-only mounts plus sha256 before/after, so a 209 GB package
  is never written by accident.
- **Logs reach the terminal even in GUI processes**: Proton's wine gives GUI processes no stderr; the layer
  reopens the host `fd 2` itself.
- **Honest failure**: unimplementable interfaces return `E_NOTIMPL` and log, instead of pretending
  (`chad`'s DSP is the example).

## Current state

| Item | Measurement |
|---|---|
| Present | `consecutive=600` (90 s, ≈47 presents/s), swap chain 3840×2160 `R10G10B10A2_UNORM` |
| Read-back | frames 0/30/120/480: `source_lit=0 backbuffer_lit=0 rgba_diff=0` |
| Geometry | 47 draws reach the geometry stage after RECTLIST expansion, but **PS=0** on the present target |
| Memory | slot 133: 39 creations, 37 `OpenExistingHeapFromAddress` failures, 2 `placed` failures → empty resources |
| Audio | `AcpHal`/`XApu`/`XDsp` stop after connect; no Opus decode, no PCM submit, no host endpoint |
| Pacing | game requests 30 Hz (`interval=33333`); actual ≈48/s = 5 vblanks of a 240 Hz display |

**Four fixes with red/green evidence**:

| Fix | Evidence |
|---|---|
| Command-list slot 52 was wired to desktop `BeginQuery` | `t52` pixel regression: red before, `(255,0,255,255)` after |
| Slots 70–77 were forwarded to ray-tracing APIs | `Invalid src address for RTAS copy` went from one per frame to zero |
| `xmem` wrote into reserved-but-uncommitted pages | `ucrtbase` AVs went from 1512 per 30 s to zero |
| Swap chain created its own window (two windows on screen) | Reuses the game window; `xdotool` count is now 1 |

Stage goals and acceptance criteria: [status-and-roadmap.md](docs/status-and-roadmap.md).

---

## Docs hub

| Document | What it covers |
|---|---|
| **[how-it-runs.md](docs/how-it-runs.md)** | Why "same-named DLL replacement" works, how PE dependencies are satisfied, where it fails |
| **[status-and-roadmap.md](docs/status-and-roadmap.md)** | Four-stage acceptance criteria: what counts as running, what counts as correct |
| **[official-device-slots.md](docs/official-device-slots.md)** | Reading the official slot table, and why `+7` cannot be trusted blindly |
| **[graphics-pitfalls.md](docs/graphics-pitfalls.md)** | Graphics traps, each one having actually crashed or silently drawn nothing |
| **[wine-host-rules.md](docs/wine-host-rules.md)** | Two host constraints: no hardware breakpoints, no stderr in GUI processes |
| **[rendering.md](docs/rendering.md)** | Host present model and what porting it to PC requires |
| **[gpu-memory.md](docs/gpu-memory.md)** | VRAM budget: what is reported versus what is usable |
| **[pso-matrix.md](docs/pso-matrix.md)** | Whether 53 game compute shaders compile on the Vulkan path |
| **[path-rewrite.md](docs/path-rewrite.md)** | Path rewriting: replacing drive-letter creation with string substitution |
| **[audio-video.md](docs/audio-video.md)** | Audio/video dependency surface: APU heaps, Opus, the real limits of XDsp |
| **[diff-tests.md](docs/diff-tests.md)** | Differential tests: comparing real ABI calls with desktop results |
| **[relay/README.md](relay/README.md)** | Hand-off letters between collaborating agents |

Other topics (asset formats, encryption, GPU adaptation, UI host, release flow) live under `docs/`.

---

## 5-step quick start

> ⚠️ **Note**: `run_game.sh` **copies eight DLLs into the game package** (originals kept as `.orig`).
> Use [isolated mode](#running-the-game) if you want zero writes.

1. **Prepare**: put the game package anywhere; on Windows install MSYS2/MinGW-w64, on Linux install
   `mingw-w64-gcc` + `wine`.
2. **Fetch GDK headers** (not in the repo): `python tools/fetch_gdk.py --out ../gdk`
3. **Build**: `./build.sh` on Windows; cross-compilation is described in [Build from source](#build-from-source).
4. **Run**: `./tools/run_game.sh --timeout 30` — no timeout by default; Ctrl-C cleans up the process group.
5. **Inspect**: the script prints present peak, submit count and FATAL count, and archives this run to
   `logs/<timestamp>-<package>.log` plus a `.meta` file with the eight DLL sha256 values.

Restore the package afterwards with `./tools/run_game.sh --restore`.

---

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| **`0xC0000139` at startup** | Import name mismatch: check the eight DLLs sit next to the exe, or run `tools/check_exports.sh` against the baseline |
| **Two windows on screen** | Old bug, fixed (game window is reused); only appears on the fallback path |
| **No layer logs in the terminal at all** | GUI processes have no stderr; logs go to `XBGTASIX_LOG`, the terminal is fed via `fd 2` |
| **Game window survives the script** | Old bug, fixed (`setsid` + trap kills the process group); `kill -9` on the script still leaves it until timeout |
| **Frame count is tiny or zero** | Window too short: first frame arrives at 12–17 s, so a 10 s run is always `INVALID_NO_RENDER` |
| **Two benchmark groups are `NOT_COMPARABLE`** | `env_hash` differs: rebuilt DLLs, cold/warm mismatch, or a new environment variable missing from `wine_env` |
| **Isolated mode dies earlier** | Known: `game+0x5925915` (IGameInput assert). Isolated mode protects the package, it is not for behavioural comparison |
| **`Ignoring flags` in the log** | dxvk ignores `MakeWindowAssociation`; expected |
| **`XDspActivate` returns `E_NOTIMPL`** | By design: DSP convolution/FFT is not ported, and pretending otherwise is worse |
| **Black picture while present keeps climbing** | The main open problem; see [Current state](#current-state) — present works, content is empty |

---

## How it works

### Three layers

```
① Import surface (names)     export tables of the eight DLLs — what the game can link against
② ABI proxy (shape)          host object vtable slots, calling conventions, struct layouts
③ Desktop mapping (behaviour) host semantics → desktop D3D12 / DirectStorage / XAudio2 / Win32
```

**Not an emulator**: Xbox output is already standard Windows x64 PE. Loading, relocation, TLS and import
resolution are all done by the system loader; the layer only supplies what those DLLs should contain.
**No CPU instruction translation.**

### Life of a frame

```
game logic
  → CreateCommandListX (command-list slot 73) → proxy list (600-slot vtable)
  → record: CopyBufferRegion / ClearRTV / OMSetRenderTargets / root signature / barriers
  → Close → ExecuteCommandLists → desktop queue
  → WaitFrameEventX (device slot 80) → FrameEvents (real implementation, but the game passes timeout=0)
  → PresentX (queue slot 32) → source texture → CopyResource → DXGI Present
```

## The eight DLLs

| DLL | Exports | Role | Desktop counterpart |
|---|---|---|---|
| `xgameruntime.dll` | 465 | GDK runtime: task queues, users, storage, packages, streaming, input, UI | Win32 / XInput / filesystem |
| `xmem.dll` | 16 | Xbox memory and page semantics (64 KB pages, physical pages, working sets, scatter) | `VirtualAlloc` family + documented gaps |
| `d3d12_xs.dll` | 20 | Xbox D3D12 entry (140-slot device, 600-slot command list) | Desktop D3D12 |
| `AcpHal.dll` | 9 | Audio co-processor: APU heaps, shape contexts, message queues | Pure software (no SHAPE engine) |
| `xapu.dll` | 5 | Opus decode streams (256 streams × depth 2) | Statically linked libopus |
| `chad.dll` | 5 | DSP: convolution/FFT (`XDspActivate` currently `E_NOTIMPL`) | Not ported |
| `xg_xs.dll` | 2 | Texture compression/tiling helpers | Pure software |
| `XCRDAPI.dll` | 1 | DirectStorage factory (16-slot vtable + bundled inflate) | CPU file backend |

---

## Mechanisms and traps

- **Never trust `+7` blindly.** The official table indices 42–45 suggest slots 49/50/51/52, yet the pixel
  regression pins `52 = ClearRenderTargetView`, and the descriptor-heap region is offset by `+4`.
  **Every disputed slot must be pinned by a pixel or contract assertion.**
- **Descriptors use an arena plus handle translation.** The host keeps descriptors in the game's own
  address space; the layer returns the arena address and translates back with
  `real = pc_real_base + (virtual - virtual_base)` when a view is created.
- **Guest buffers become read-only views by address.** Vertex/index buffers are host virtual addresses
  (e.g. `0xd2500000`); slot 133 creates a resource by address and slots 48/47 hand the host GPU address
  to the desktop. This is exactly where the current failure sits.
- **PresentX carries no window handle.** The layer finds the game's own window via `EnumWindows` and reuses
  it. Do **not** call `GetWindowTextW` inside the callback — it is a cross-thread `SendMessage` and
  deadlocks the render thread against the UI thread.
- **GUI processes have no stderr.** `GetStdHandle` is NULL and `fwrite` always fails; the layer resolves its
  own sink and reopens the host `fd 2` when needed.

Details: [official-device-slots.md](docs/official-device-slots.md),
[graphics-pitfalls.md](docs/graphics-pitfalls.md), [wine-host-rules.md](docs/wine-host-rules.md).

---

## Build from source

| Platform | Requirements | Output |
|---|---|---|
| Windows | MSYS2/MinGW-w64, CMake, Vulkan SDK, GDK headers | eight DLLs under `build/` |
| Linux | `g++-mingw-w64-x86-64`, `wine` (optional `bwrap`), GDK headers | eight PE DLLs under `build/linux/` |

```bash
# Windows
./build.sh

# Linux cross-compilation
export PATH=/path/to/mingw/usr/bin:$PATH
CXX=x86_64-w64-mingw32-g++ GDK_INC=../gdk/include_clean OUT=build/linux \
  OPUS_DIR=$PWD/build/opus-mingw ./tools/build_linux_cross.sh

# Build a single module (audio regression only needs xapu, no GDK)
ONLY=xapu ./tools/build_linux_cross.sh

# Audio chain: opus → xapu → t54 → run under wine (same command CI uses)
./tools/verify_audio.sh
```

### Running the game

| Command | Writes the package | Use | Notes |
|---|---|---|---|
| `./tools/run_game.sh --timeout 30` | **Yes** | Real debugging, benchmark | No timeout by default; archives `logs/`; `--restore` reverts |
| `Xbgtasix.exe run -- <exe>` | Yes | Extra backup and timeout handling | See `--help` |
| `./tools/run_isolated.sh --seconds 20` | **No** | Protect the package | `bwrap` read-only mount + sha256; known early exit |

---

## Tests and CI

**Exit code 0 is not a pass**: `run_suite.sh` requires assertion evidence (`PASS` / `N checks, 0 failures`),
otherwise the run is reported as a false green. Known failures are registered with `run_known_fail`, printed
honestly, counted separately and excluded from the gate; fixing one means switching it back to `run_one`
(`t45` graduated that way). The only `KNOWN` entry today is `t47_pso`.

| CI job | Content |
|---|---|
| `python-tools` | Tool self-tests + `bench.py selftest` (11 fixtures, no game or GPU needed) |
| `docs-links` | Relative link check across the docs |
| `windows-build` | MinGW with `STRICT=1`, full suite (45 PASS / 3 SKIP / 1 KNOW) |
| `linux-cross` | Cross-compile the eight DLLs + export counts against the baseline |
| `audio-opus` | Build opus on Ubuntu → `ONLY=xapu` → build t54 → run under wine |
| `gate` | Aggregates the five jobs with `needs`; branch protection only needs this one check |

Pushes touching only `relay/` do not trigger CI.

## Runtime benchmark

```bash
python3 tools/bench.py run --cold --tag before --seconds 30 --runs 5
python3 tools/bench.py compare --baseline before --candidate after
python3 tools/bench.py envdiff <run1> <run2>   # should be IDENTICAL after ignoring volatile keys
```

Four rules: **① the metric is `R_median`** (present interval rate inside the effective window), not
`presents ÷ total time` — the latter includes the 12–17 s startup and varies by 34 %, which is where the
historic "8 / 28 / 42 fps" numbers came from; **② a 10 s window is meaningless**; **③ `env_hash` includes the
sha256 of all eight DLLs**, so rebuilding makes old groups `NOT_COMPARABLE` by design; **④ cold and warm
runs are not comparable**. Reference values: `R_median` 47–48, `MAD` 0.4 %, A/A noise floor 0.6 %.

## Debug switches

Switches marked ★ change behaviour. Full list in `src/d3d12_xs/abi/config.h`.

| Switch | Default | Effect |
|---|---|---|
| `XBGTASIX_LOG` | next to the exe | Log file path |
| `XBGTASIX_LOG_TS=1` | off | Prefix every line with `[+sec.ms]` (breaks line-anchored greps) |
| `XBGTASIX_LOG_DIAG=1\|2` | off | Record where the terminal sink resolved to |
| `XBGTASIX_NO_COLOR=1` / `CLICOLOR_FORCE=1` | auto | Disable / force terminal colouring |
| `XBGTASIX_VEH` | on ★ | Exception hooks: CLZERO / monitor-wait emulation, null-call handling |
| `XBGTASIX_PATCH_ASSERT=<RVA,...>` | none ★ | Patch `int3` at the given RVAs back to `nop` |
| `XBGTASIX_PSO62_RET=<hr>` | ptr ★ | Slot 62 returns S_OK instead of a PSO pointer |
| `XBGTASIX_PSO_SKIP_GRAPHICS` | on ★ | Keep graphics bytecode out of compute PSOs (legacy guard) |
| `XBGTASIX_PATH_REWRITE` / `NO_PATH_REWRITE` | on ★ | Map `G:\…` to real directories (no Wine drive letters) |
| `XBGTASIX_PLATFORM` / `ADAPTER` | auto | Pin host type / select Vulkan adapter |
| `XBGTASIX_DUMP_SLOTS` / `SLOTPROBE` | off | Dump the slot table / log each slot's first call |
| `XBGTASIX_LIST_SLOT_DELTA` / `DEV_SLOT_DELTA` | 0 ★ | Whole-table slot shift experiments — **do not touch** |

## Repository layout

| Path | Size | Contents |
|---|---|---|
| `src/xgameruntime/` | 7271 lines | GDK runtime (465 exports, split by subsystem) |
| `src/d3d12_xs/` | 5781 lines | Xbox D3D12 layer: `abi/partNN.inc` in original order + single-source slot table |
| `src/console_hw/` | 4167 lines | `AcpHal` / `xapu` / `chad` / `xg_xs` / `XCRDAPI` |
| `src/host/` | 2328 lines | Launcher `xbgtasix.exe` (check / run / verify / doctor / firstrun) |
| `src/fstrace/` | 1566 lines | File API tracing and path rewriting |
| `src/xmem/` | 965 lines | Memory and page semantics |
| `src/trace.cpp` | 1638 lines | Log sinks, terminal colouring, exception hooks |
| `tools/` | 43 scripts | Build, test, benchmark, reverse engineering, evidence, release |
| `tests/` | 54 directories | t0…t55 + `bench_fixtures` + `log_color` |
| `docs/` | 53 documents | Conclusion / evidence / boundary |
| `relay/` | — | Hand-off letters between collaborating agents |

## Contributing and governance

Read these before touching anything:

| File | Contents |
|---|---|
| [CONTRIBUTING.md](CONTRIBUTING.md) | Environment, build, the three ways to run the game, test conventions, pre-commit gates, what must never enter the repo |
| [AGENTS.md](AGENTS.md) | Instruction routing: which document to read before editing which area; three hard limits |
| [REVIEW.md](REVIEW.md) | Commit / push / review / archive discipline, handling of external PRs, role split when several people work in parallel |
| [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) | Contributor Covenant 2.1, reporting channel and enforcement ladder |
| [COPYING.md](COPYING.md) | Licence boundaries: what is not ours, dependency licences, trademark notice |

Several people (and automated collaborators) work in parallel; hand-offs go through letters under `relay/`
(`sender_to_receiver-YYYYMMDD-HHMM.md`) that contain only **verified facts with line numbers**, with
inferences marked as such. Corrections are written as new letters, never by editing old ones.

## Credits

Standing on: **Wine** and **Proton** (Win32 and the graphics stack), **vkd3d-proton** (D3D12 → Vulkan),
**DXVK** (DXGI/D3D11), **libopus** (Opus decoding), **MinGW-w64** (cross toolchain),
**bubblewrap** (read-only isolation).

## Licence

[GPL-3.0-or-later](LICENSE).
