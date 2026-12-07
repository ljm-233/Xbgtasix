# Copying guidelines

This file records **what is not ours** and under which terms it is used. The full licence text for this
project itself lives in [LICENSE](LICENSE).

## This project

Xbgtasix is released under **GPL-3.0-or-later**. Code and documentation written for this project under
`src/`, `tools/`, `tests/` and `docs/` carry that licence.

## Not distributed by this repository

The repository contains **none** of the following; users supply their own:

- Game binaries, game assets (`.rpf` archives, shader bundles, textures) and the game executable;
- Microsoft GDK headers and libraries (`python tools/fetch_gdk.py` obtains them from your own environment);
- Decryption keys or DRM circumvention tooling;
- Any build output (`.dll` / `.exe`).

## Runtime dependencies (not vendored)

| Dependency | Role | Licence |
|---|---|---|
| [Wine](https://www.winehq.org/) | Win32 and graphics host | LGPL-2.1-or-later |
| [Proton](https://github.com/ValveSoftware/Proton) | Wine distribution (bundles DXVK / vkd3d-proton) | LGPL-2.1-or-later, components under their own terms |
| [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) | D3D12 → Vulkan translation | LGPL-2.1-or-later |
| [DXVK](https://github.com/doitsujin/dxvk) | DXGI / D3D11 → Vulkan | Zlib |
| [libopus](https://opus-codec.org/) | Opus audio decoding | BSD-3-Clause |
| [MinGW-w64](https://www.mingw-w64.org/) | Cross toolchain | Component licences (with GCC runtime exception) |
| [bubblewrap](https://github.com/containers/bubblewrap) | Read-only isolated runs | LGPL-2.0-or-later |

`tools/build_opus_mingw.sh` downloads the opus sources from upstream and verifies a pinned sha256.
**Downloaded sources never enter the repository.**

## Trademarks and affiliation

Xbox, Xbox Series, GDK, DirectX and Windows are trademarks of Microsoft Corporation. This project is
**not affiliated with or endorsed by** Microsoft, the game's developer or its publisher.

Nothing here claims any right to those marks, and no official SDK is redistributed.

## Behaviour references from other compatibility layers

Slot 133's host precondition check (`src/xmem/xmem.cpp`, "宿主 D3D12 堆导入判定") was
written after reading two other free-software projects. **No source code is copied**;
what is used is the observable contract of an interface, restated in this project's own
terms:

| Project | Licence | What was read | Where it is used |
|---|---|---|---|
| [larp](https://github.com/gamingwithhomie/larp) (VIctory community fork) | GPL-3.0-or-later | which console-side hooks a title under this GDK build needs (`apps/larp/src/hooks.rs`: the write-combined heap capacities, the audio mix lock, the constant-buffer alignment), used as a **requirements list**, not as code | the gap matrix in `build/gap-matrix-larp.md`; the reasoning behind "a heap import cannot fix an interior address" |
| [vkd3d](https://gitlab.winehq.org/wine/vkd3d) | LGPL-2.1-or-later | the four `VirtualQuery` checks in `d3d12_device_OpenExistingHeapFromAddress` (`libs/vkd3d/device.c`) | re-implemented independently as a *classification* (`XMemHeapImportCheck`) so the reason a title address cannot be imported is named instead of guessed |

larp is GPL-3.0-or-later like this repository, so even verbatim reuse would be
licence-compatible; the citations above are kept anyway, per `AGENTS.md`'s
"never fabricate evidence" rule.

## Documentation and logs

Log excerpts, pixel read-back values and disassembly fragments under `docs/` were produced by local
debugging and contain no third-party material. Disassembly excerpts are quoted to explain ABI semantics.

## Code of conduct

[CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) is adapted from Contributor Covenant 2.1 (CC BY 4.0). That licence
is independent of this project's GPL-3.0-or-later.
