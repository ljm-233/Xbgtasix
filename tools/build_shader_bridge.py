#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the optional Rust shader translator for the MinGW D3D12 shim."""

import argparse
import json
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("victory_root", type=Path, help="checkout containing victory-shader")
    parser.add_argument("--out", type=Path, default=Path("build/shader-bridge"))
    args = parser.parse_args()
    dependency = (args.victory_root / "crates/victory-shader").resolve()
    if not (dependency / "Cargo.toml").is_file():
        parser.error(f"victory-shader is missing at {dependency}")

    source = Path(__file__).resolve().parent.parent / "src/d3d12_xs/shader_bridge.rs"
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    manifest = out / "Cargo.toml"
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
        "[dependencies]\n"
        f"victory-shader = {{ path = {json.dumps(dependency.as_posix())} }}\n",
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
