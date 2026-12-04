# t52_xs_rtv

The test checks the production proxy table before creating a graphics device. A
same-number forward at Xbox slot 52 fails immediately. On a typed clear mapping,
it clears a 1×1 RGBA8 target to black, issues magenta through Xbox slot 52, and
compares the four readback bytes after a fence. All resources are synthetic.

From the repository root (MinGW-w64, x86-64):

```bash
x86_64-w64-mingw32-g++ -std=c++20 -O2 -static -D_WIN32_WINNT=0x0A00 \
  -DNOMINMAX -DWIN32_LEAN_AND_MEAN -Isrc -Iinclude \
  tests/t52_xs_rtv/main.cpp src/trace.cpp -ld3d12 -ldxgi -ldxguid \
  -o build/t52_xs_rtv.exe
wine build/t52_xs_rtv.exe    # Windows: build\\t52_xs_rtv.exe
```

Exit `0` requires the exact pixel `(255,0,255,255)`. Exit `1` indicates a routing,
D3D12, or pixel failure. Exit `2` means the DXGI factory, WARP adapter, or D3D12
device was unavailable.
