# AGENTS.md — Working in this repository (humans and agents)

This repository is a **Windows/Wine compatibility layer for Xbox GDK titles**: eight same-named DLLs
replace the Xbox runtime and graphics entry points. Most of the code is **ABI semantics translation**,
where a wrong guess does not crash — it silently renders the wrong thing. Read the routed document
before editing.

## Instruction routing

Root rules apply everywhere; more specific files refine them for their subtree.

| Changed area | Read first |
|---|---|
| `src/d3d12_xs/abi/**` (slots, command lists, queues) | [docs/official-device-slots.md](docs/official-device-slots.md), [docs/graphics-pitfalls.md](docs/graphics-pitfalls.md) |
| `src/d3d12_xs/` (descriptors, present, root signatures) | [docs/rendering.md](docs/rendering.md), [docs/gpu-memory.md](docs/gpu-memory.md) |
| `src/xmem/**` | [docs/host-walls-2026-11-26.md](docs/host-walls-2026-11-26.md), `tests/t3_xmem` |
| `src/console_hw/**` (audio, storage, DSP) | [docs/audio-video.md](docs/audio-video.md) |
| `src/host/**` (launcher) | [docs/launcher.md](docs/launcher.md) |
| `src/fstrace/**` (path rewrite) | [docs/path-rewrite.md](docs/path-rewrite.md) |
| `tools/**`, `.github/**` | [REVIEW.md](REVIEW.md), the rules in `tools/policy.py`, [CONTRIBUTING.md](CONTRIBUTING.md) |
| `docs/**`, `README.md` | conclusion / evidence / boundary structure; links must pass `tools/check_docs.py` |
| `relay/**` | [relay/README.md](relay/README.md) |
| Any Linux/Wine behaviour difference | [docs/wine-host-rules.md](docs/wine-host-rules.md) |

## Repository map

```
src/xgameruntime/   GDK runtime (465 exports, split by subsystem)
src/d3d12_xs/       Xbox D3D12 layer: abi/partNN.inc in original order + single-source slot table
src/console_hw/     AcpHal / xapu / chad / xg_xs / XCRDAPI
src/host/           launcher xbgtasix.exe (check / run / verify / doctor / restore / firstrun)
src/fstrace/        file API tracing and path rewriting
src/xmem/           memory and page semantics
src/trace.cpp       log sinks, terminal colouring, exception hooks
tools/              43 scripts: build, test, benchmark, reverse engineering, evidence, release
tests/              54 directories (t0…t55 + bench_fixtures + log_color)
docs/               53 documents, conclusion / evidence / boundary
relay/              hand-off letters between collaborating agents
```

## Verification and commits

- Run the gates for the line you changed, per [CONTRIBUTING.md](CONTRIBUTING.md). Do not run everything blindly.
- Commit, push, review and archiving discipline lives in [REVIEW.md](REVIEW.md) — that file is the single home for it.
- Use Conventional Commits; the body explains *why*.
- Stage specific paths only (`git add <path>`). The worktree may hold other people's in-flight changes
  (`build/` experiments, new `relay/` letters) — never `git add -A`.

## Three hard limits

1. **Never fabricate evidence.** If you did not run it, say so; if you cannot verify a line number, say so.
   A test that exits 0 without assertion evidence counts as a failure.
2. **Never write the game package silently.** `run_game.sh` copies eight DLLs into it (with `.orig` backups and
   `--restore`); `run_isolated.sh` is read-only by default. State it up front and keep a rollback path.
3. **Never take over someone else's work in flight.** Other branches, uncommitted changes and experiment
   directories are not yours to decide; stop and ask when they conflict.

## Tool output

- Filter long logs before reading (`grep -a` — the logs contain binary fragments).
- Cite `file:line`, not just a conclusion.
- Write experiment artefacts under `build/` (git-ignored), never into tracked directories.
- Report one finding per statement; keep multiple findings as separate bullets.

## Technical standards

- C++20; the build target is a Windows x64 PE. Linux is only a host and CI platform.
- Slot numbering follows the official `gdk/official/d3d12_x.h` Function_Table, **but do not trust `+7` blindly**:
  the descriptor-heap region is offset by `+4`, and the `Clear*` region does not match the table.
  Every disputed slot must be pinned by a pixel or contract assertion.
- Before adding an interface, ask whether the desktop has an equivalent. If it does not, return `E_NOTIMPL`
  honestly and log it — do not fake success.
- When something "succeeds but the object is empty", suspect the argument count or the struct layout first.
