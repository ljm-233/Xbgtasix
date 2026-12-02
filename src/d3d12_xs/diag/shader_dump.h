// 诊断：把 shader / 根签名 blob 落盘（P4 从业务路径剥离）
//
// 用途：XBGTASIX_DUMP_SHADERS=<目录> 时，把即将交给驱动的东西存下来做离线分析。
// 只写文件、不改语义；不设该环境变量时是一个空函数调用。
// 本文件在 namespace xbgtasix::d3d12::detail 内部被 include。
#pragma once

// 把槽 16（CreateRootSignature）收到的 blob 落盘，供 t49_pso_warp 用**游戏自己的**
// 根签名去试编译 shader —— 空根签名必然 E_INVALIDARG，考不出 DXIL 是否合法。
// flags_before_strip：**剥位之前**的 RTS0 段头 flags。
// 落盘内容永远是"即将交给桌面的那一份"（已剥位，桌面才收），
// 原始主机位只留在文件名里 —— 这样"到底剥掉了什么"一眼可见，
// 也不会因为喂给 t49 的 blob 带主机位而被桌面拒绝。
inline void dump_root_sig(const void* blob, std::size_t size, std::uint32_t flags_before_strip) {
    char dir[MAX_PATH] = {0};
    if (GetEnvironmentVariableA("XBGTASIX_DUMP_SHADERS", dir, sizeof(dir)) == 0 || !dir[0]) return;
    if (!blob || size < 32 || size > (1u << 20)) return;
    CreateDirectoryA(dir, nullptr);
    static std::atomic<int> n{0};
    char path[MAX_PATH] = {0};
    std::snprintf(path, sizeof(path), "%s\\rs_%02d_len%zu_flags%08X.bin", dir,
                  n.fetch_add(1, std::memory_order_relaxed) + 1, size, flags_before_strip);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(f, blob, static_cast<DWORD>(size), &wrote, nullptr);
    CloseHandle(f);
}
