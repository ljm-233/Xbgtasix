// 诊断：槽位探针（P4 从业务路径剥离）
//
// 用途：XBGTASIX_SLOTPROBE=1 时，把"哪个槽被调用过"记一次，
// 用来确认游戏实际用的是哪套 vtable 布局。
// 注意：这里只做观测，不改变任何转发语义。
// 本文件**在 namespace xbgtasix::d3d12::detail 内部被 include**（需要 DeviceProxy），
// 所以自身不另开命名空间；日志走 ::xbgtasix::logf 全限定名。
#pragma once

#include <atomic>
#include <cstddef>

// 诊断探针：XBGTASIX_SLOTPROBE=1 时把进过的槽位号记一次（每个槽位只记首次），
// 然后照常转发。用来确认"调用方实际用的是哪套 vtable 布局"。
inline bool slot_probe_on() {
    static const bool on = [] {
        char b[8] = {0};
        return GetEnvironmentVariableA("XBGTASIX_SLOTPROBE", b, sizeof(b)) > 0 && b[0] == '1';
    }();
    return on;
}

inline void logf_slot_once(std::size_t n, const char* what) {
    static std::atomic<UINT64> seen[8] = {};
    const std::size_t w = n / 64;
    const std::size_t bit = n % 64;
    if (w < 8) {
        const UINT64 was = seen[w].fetch_or(UINT64(1) << bit, std::memory_order_relaxed);
        if (!(was & (UINT64(1) << bit))) {
            ::xbgtasix::logf("[d3d12_xs] %s 槽 %zu 首次被调用", what, n);
        }
    }
}

inline void log_slot_once(std::size_t n) {
    static std::atomic<UINT64> seen[4] = {};
    const std::size_t w = n / 64;
    const std::size_t bit = n % 64;
    if (w >= 4) return;
    const UINT64 mask = UINT64{1} << bit;
    if ((seen[w].fetch_or(mask, std::memory_order_relaxed) & mask) == 0)
        ::xbgtasix::logf("[d3d12_xs] 槽位探针 slot=%zu", n);
}

template <std::size_t N>
uintptr_t WINAPI slot_probe_forward(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                    uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                    uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                    uintptr_t a9 = 0) {
    log_slot_once(N);
    auto* proxy = static_cast<DeviceProxy*>(self);
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const auto pc_vtable = *reinterpret_cast<void***>(proxy->pc);
    return reinterpret_cast<Fn>(pc_vtable[N])(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}
