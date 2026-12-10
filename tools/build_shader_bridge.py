#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the optional Rust shader translator for the MinGW D3D12 shim."""

import argparse
import json
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("translator_root", type=Path, help="checkout containing victory-shader or larp-shader")
    parser.add_argument("--out", type=Path, default=Path("build/shader-bridge"))
    args = parser.parse_args()
    dependency = (args.translator_root / "crates/victory-shader").resolve()
    larp = not (dependency / "Cargo.toml").is_file()
    if larp:
        dependency = (args.translator_root / "crates/larp-shader").resolve()
    if not (dependency / "Cargo.toml").is_file():
        parser.error(f"no victory-shader or larp-shader found under {args.translator_root / 'crates'}")

    source = Path(__file__).resolve().parent.parent / "src/d3d12_xs/shader_bridge.rs"
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    manifest = out / "Cargo.toml"
    features = '[features]\ndefault = ["larp"]\nlarp = []\n\n' if larp else '[features]\nlarp = []\n\n'
    package = 'package = "larp-shader", ' if larp else ""
    extra_dependencies = 'blake3 = { version = "1", features = ["pure"] }\n' if larp else ""
    manifest.write_text(
        """[package]
name = "xbgtasix-shader-bridge"
version = "0.1.0"
edition = "2024"

[workspace]

[lib]
crate-type = ["staticlib"]
"""
        f"path = {json.dumps(source.as_posix())}\n\n"
        + features
        + "[dependencies]\n"
        f"victory-shader = {{ {package}path = {json.dumps(dependency.as_posix())} }}\n"
        + extra_dependencies,
        encoding="utf-8",
    )
    target = "x86_64-pc-windows-gnu"
    subprocess.run(
        ["cargo", "rustc", "--manifest-path", str(manifest), "--target", target,
         "--target-dir", str(out / "target"), "--release", "--", "--print", "native-static-libs"],
        check=True,
    )
    print(out / "target" / target / "release" / "libxbgtasix_shader_bridge.a")


if __name__ == "__main__":
    main()
