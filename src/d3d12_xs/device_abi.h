// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

#include "xbgtasix/host_stall.h"
#include "xbgtasix/trace.h"

#include "descriptor_heap_abi.h"
#include "root_sig.h"   // 消费端根签名剥离（blob 里的主机位）   // 句柄翻译表（描述符 CPU 句柄：arena 地址 <-> PC 堆地址）
#include "descriptor_heap_abi.h"
#include "root_sig.h"   // 消费端根签名剥离（blob 里的主机位）
#include "frame_events.h"
#include "present_x.h"

namespace xbgtasix::d3d12 {

// ID3D12Device11 adds CreateSampler2 to Device10. Spell out the IID because
// some supported MinGW headers stop at ID3D12Device10.
inline constexpr GUID kDevice11 = {0x5405c344, 0xd457, 0x444e,
                                    {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};
inline constexpr std::size_t kDeviceSlots = 140;
inline constexpr std::size_t kXboxCreateCommandQueueSlot = 8;
inline constexpr std::size_t kCustomHeapPropertiesSlot = 26;
inline constexpr std::size_t kQueueOrOpenHeapSlot = 48;
inline constexpr std::size_t kXboxCreateCommandListSlot = 73;
inline constexpr GUID kObservedXboxCommandListIid = {0xc3827890, 0x4024, 0x474c,
    {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
inline constexpr GUID kObservedXboxCommandList5Iid = {0x55050859, 0x4024, 0x474c,
    {0x98, 0xcf, 0x64, 0x5b, 0x51, 0xdc, 0x48, 0x74}};
inline constexpr std::size_t kCommandListSlots = 600;
inline int device_version(REFIID iid) {
    if (iid == __uuidof(ID3D12Device)) return 0;
    if (iid == __uuidof(ID3D12Device1)) return 1;
    if (iid == __uuidof(ID3D12Device2)) return 2;
    if (iid == __uuidof(ID3D12Device3)) return 3;
    if (iid == __uuidof(ID3D12Device4)) return 4;
    if (iid == __uuidof(ID3D12Device5)) return 5;
    if (iid == __uuidof(ID3D12Device6)) return 6;
    if (iid == __uuidof(ID3D12Device7)) return 7;
    if (iid == __uuidof(ID3D12Device8)) return 8;
#ifdef __ID3D12Device9_INTERFACE_DEFINED__
    if (iid == __uuidof(ID3D12Device9)) return 9;
#endif
#ifdef __ID3D12Device10_INTERFACE_DEFINED__
    if (iid == __uuidof(ID3D12Device10)) return 10;
#endif
    if (iid == kDevice11) return 11;
    return -1;
}

namespace detail {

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



// 桌面 D3D12 在少数路径上**抛 C++ 异常**而不是返回 HRESULT（实测：
// game+0x1E86853 -> d3d12_xs -> D3D12Core -> ucrtbase -> RaiseException 0xE06D7363）。
// 异常穿透到游戏会直接把它带崩，所以在我们调用驱动的边界上统一收敛成 HRESULT。
template <typename Fn>
inline HRESULT catch_deep(const char* what, Fn&& fn) {
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        xbgtasix::logf("[d3d12_xs] %s 抛 std::bad_alloc -> E_OUTOFMEMORY", what);
        return E_OUTOFMEMORY;
    } catch (const std::exception& e) {
        xbgtasix::logf("[d3d12_xs] %s 抛 std::exception(%s) -> E_FAIL", what, e.what());
        return E_FAIL;
    } catch (...) {
        xbgtasix::logf("[d3d12_xs] %s 抛未知 C++ 异常 -> E_FAIL", what);
        return E_FAIL;
    }
}



inline void* wrap_command_queue(ID3D12CommandQueue* owned_pc_ref);

using Slot = void (WINAPI*)();

struct DeviceProxy {
    const Slot* vtable;
    IUnknown* pc;
    int version;
    std::atomic<ULONG> refs{1};
    FrameEvents frame_events{};
};
static_assert(sizeof(void*) == 8 && offsetof(DeviceProxy, vtable) == 0 &&
              offsetof(DeviceProxy, pc) == 8);

inline ULONG WINAPI add_ref(DeviceProxy* self) {
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline ULONG WINAPI release(DeviceProxy* self) {
    const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
        IUnknown* pc = self->pc;
        delete self;
        pc->Release();
    }
    return refs;
}

inline HRESULT WINAPI query_interface(DeviceProxy* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    const int version = device_version(iid);
    if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) &&
        (version < 0 || version > self->version)) {
        // Do not expose a raw desktop interface through the Xbox proxy.
        return E_NOINTERFACE;
    }
    *out = self;
    add_ref(self);
    return S_OK;
}

inline D3D12_HEAP_PROPERTIES* WINAPI custom_heap_properties(
    D3D12_HEAP_PROPERTIES* out, DeviceProxy* self, UINT node_mask, D3D12_HEAP_TYPE heap_type) {
    // Measured Xbox entry: RCX is the hidden return buffer, RDX is the device.
    // The desktop virtual method has the same slot but receives those in reverse order.
    using PcCall = D3D12_HEAP_PROPERTIES* (WINAPI*)(IUnknown*, D3D12_HEAP_PROPERTIES*,
                                                   UINT, D3D12_HEAP_TYPE);
    const Slot* pc_vtable;
    std::memcpy(&pc_vtable, self->pc, sizeof(pc_vtable));
    return reinterpret_cast<PcCall>(pc_vtable[kCustomHeapPropertiesSlot])(
        self->pc, out, node_mask, heap_type);
}

inline HRESULT create_wrapped_command_queue(DeviceProxy* self, const void* desc, void** out,
                                            std::size_t slot) {
    auto* pc = static_cast<ID3D12Device*>(self->pc);

    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_INVALIDARG;
    struct QueueDesc {
        INT type;
        INT priority;
        UINT flags;
        UINT node_mask;
    } xbox{};
    static_assert(sizeof(QueueDesc) == 16);
    std::memcpy(&xbox, desc, sizeof(xbox));

    constexpr UINT kDisableTimeout = D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    constexpr UINT kObservedXboxExtraFlag = 0x2;
    UINT flags = xbox.flags;
    if (xbox.type == D3D12_COMMAND_LIST_TYPE_COMPUTE &&
        (flags & ~kDisableTimeout) == kObservedXboxExtraFlag) {
        // No desktop equivalent for the extra flag on this observed compute
        // queue. Preserve the documented timeout bit, if set, and log the change.
        flags &= ~kObservedXboxExtraFlag;
    }
    if ((xbox.type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         xbox.type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
         xbox.type != D3D12_COMMAND_LIST_TYPE_COPY) || (flags & ~kDisableTimeout)) {
        xbgtasix::logf("[d3d12_xs] slot %zu unsupported queue type=%d flags=0x%x",
                       slot, xbox.type, xbox.flags);
        return E_INVALIDARG;
    }
    const D3D12_COMMAND_QUEUE_DESC translated{
        static_cast<D3D12_COMMAND_LIST_TYPE>(xbox.type), xbox.priority,
        static_cast<D3D12_COMMAND_QUEUE_FLAGS>(flags), xbox.node_mask};
    void* native_queue = nullptr;
    const HRESULT hr = pc->CreateCommandQueue(&translated, __uuidof(ID3D12CommandQueue), &native_queue);
    if (SUCCEEDED(hr) && native_queue) {
        *out = wrap_command_queue(static_cast<ID3D12CommandQueue*>(native_queue));
    }
    xbgtasix::logf("[d3d12_xs] slot %zu -> CreateCommandQueue type=%d priority=%d "
                   "flags=0x%x->0x%x nodeMask=0x%x hr=0x%08lx proxy=%s", slot, xbox.type,
                   xbox.priority, xbox.flags, flags, xbox.node_mask,
                   static_cast<unsigned long>(hr), *out ? "yes" : "no");
    return (*out || FAILED(hr)) ? hr : E_OUTOFMEMORY;
}

// Slot 8 has the same CreateCommandQueue signature on both platforms. The
// title's direct queue needs the proxy for Xbox queue extensions such as PresentX.
inline HRESULT WINAPI create_command_queue_x(DeviceProxy* self, const void* desc,
                                              REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ID3D12CommandQueue) && iid != __uuidof(IUnknown) &&
        iid != __uuidof(ID3D12Object) && iid != __uuidof(ID3D12DeviceChild) &&
        iid != __uuidof(ID3D12Pageable)) return E_NOINTERFACE;
    return create_wrapped_command_queue(self, desc, out, kXboxCreateCommandQueueSlot);
}

// Xbox calls slot 48 with the command queue IID. Preserve the desktop slot's
// OpenExistingHeapFromAddress behavior for its existing callers.
inline HRESULT WINAPI queue_or_open_heap(DeviceProxy* self, const void* desc,
                                           REFIID iid, void** out) {
    if (iid == __uuidof(ID3D12CommandQueue))
        return create_wrapped_command_queue(self, desc, out, kQueueOrOpenHeapSlot);
    if (self->version < 3) {
        if (out) *out = nullptr;
        return E_NOINTERFACE;
    }
    return static_cast<ID3D12Device3*>(self->pc)->OpenExistingHeapFromAddress(desc, iid, out);
}

inline HRESULT WINAPI create_descriptor_heap_x(DeviceProxy* self,
    const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
    const HRESULT hr = create_descriptor_heap_proxy(static_cast<ID3D12Device*>(self->pc),
        reinterpret_cast<IUnknown*>(self), desc, iid, out);
    if (desc) {
        xbgtasix::logf("[d3d12_xs] device slot 14 CreateDescriptorHeap type=%u descriptors=%u "
                       "flags=0x%x nodeMask=0x%x hr=0x%08lx", static_cast<unsigned>(desc->Type),
                       desc->NumDescriptors, static_cast<unsigned>(desc->Flags), desc->NodeMask,
                       static_cast<unsigned long>(hr));
    }
    return hr;
}

inline HRESULT WINAPI set_frame_interval_x(DeviceProxy* self, IUnknown* output, UINT interval_us,
                                           UINT periodicity, UINT flags) {
    const HRESULT hr = output || flags != 0 ? E_NOTIMPL : S_OK;
    if (SUCCEEDED(hr)) self->frame_events.set_interval(interval_us);
    xbgtasix::logf("[d3d12_xs] device slot 78 SetFrameIntervalX interval=%u periodicity=%u "
                   "output=%p flags=0x%x hr=0x%08lx",
                   interval_us, periodicity, output, flags, static_cast<unsigned long>(hr));
    return hr;
}

inline HRESULT WINAPI schedule_frame_event_x(DeviceProxy* self, UINT type, UINT offset_us,
                                              const void* block, UINT flags) {
    const HRESULT hr = block || flags != 0 ? E_NOTIMPL : self->frame_events.schedule(type, offset_us);
    xbgtasix::logf("[d3d12_xs] device slot 79 ScheduleFrameEventX type=%u offset=%u block=%p "
                   "flags=0x%x hr=0x%08lx", type, offset_us, block, flags,
                   static_cast<unsigned long>(hr));
    return hr;
}

inline HRESULT WINAPI wait_frame_event_x(DeviceProxy* self, UINT type, UINT timeout_ms,
                                          const void* block, UINT flags, UINT64* token) {
    // 实测调用点 game+0x2482448：`call *0x280(%rax)`（槽 80）+ `js -> int3`，
    // 也就是**只检查返回值非负**。带 flags=0x2 / block 的形态以前会返回 E_NOTIMPL，
    // 直接把游戏送进断言。这里改成"永远成功"：本移植的帧事件是本地实现，
    // 等待语义退化为立即返回（记录参数，便于日后补真实等待）。
    const HRESULT hr = (flags == 0 && !block) ? self->frame_events.wait(type, timeout_ms, token) : S_OK;
    const UINT64 issued = SUCCEEDED(hr) && token ? *token : 0;
    xbgtasix::logf("[d3d12_xs] device slot 80 WaitFrameEventX type=%u timeout=%u block=%p "
                   "flags=0x%x token=0x%llx hr=0x%08lx", type, timeout_ms, block, flags,
                   static_cast<unsigned long long>(issued), static_cast<unsigned long>(hr));
    return hr;
}

inline HRESULT WINAPI frame_statistics_x(DeviceProxy*, UINT64 token, UINT type,
                                         UINT* count, void* stats) {
    if (!count) return E_POINTER;
    if (*count != 0 && stats) {
        std::memset(stats, 0, 0x20);
        *static_cast<UINT*>(stats) = type;
    }
    if (*count != 0) *count = 1;
    xbgtasix::logf("[d3d12_xs] device slot 81 GetFrameStatisticsX token=0x%llx type=%u count=%u",
                   static_cast<unsigned long long>(token), type, *count);
    return S_OK;
}

// 主机扩展桩：**必须带槽号**。以前只打参数、不打槽号，排查时根本没法定位是哪个方法
// （实测日志里出现 a=0x18ede4d0000（看着像描述符 arena 地址）b=... c=0xffffffff，
// 却不知道它属于哪个槽）。签名统一按 4 个 u64 收参数 —— 对"不知道签名"的桩这是唯一
// 安全的做法；但**不能**用它替代已知签名的方法（返回值类型不同，见每个已建模槽位）。
//
// ⚠ 谁来实现主机 PSO 创建（60–67 这一段里的 graphics/compute pipeline state）：
//   真实的 `CreateGraphics/ComputePipelineState` 在这一层就是一次**驱动编译**，冷缓存
//   几十秒。必须用 `xbgtasix::host_stall::scope` 把它包起来（见 include/xbgtasix/host_stall.h），
//   否则标题的开机 hang check 会在 30 s 后把进程杀掉（它数的是"主线程没进展的轮数"，
//   而驱动编译在我们线程里，它看不见进展）。参考 Leonida PR #7858 的同一机制。
//   60–67 这一段现在由下方 `host_pso_slot_stub` 接管：**参数 dump 桩**（默认 E_NOTIMPL），
//   唯一真正调用驱动的地方是 env 开关下的可行性实验，那里已经用 host_stall::scope 包好。
// 把"对象 → 它的 vtable 属于哪个模块 + 偏移"打成一行。
// 为什么：对象地址每次跑都变，但 **vtable 偏移是稳定的**。
// 崩溃现场打印 Rcx 的 vtable 之后，只有创建时也记了同一份偏移，才能对上"这是谁给的"。
inline void log_object_vt(const char* tag, void* obj) {
    if (!obj) {
        xbgtasix::logf("[d3d12_xs] %s = null", tag);
        return;
    }
    void* vt = *reinterpret_cast<void**>(obj);
    HMODULE mod = nullptr;
    if (vt && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(vt), &mod) && mod) {
        wchar_t full[MAX_PATH] = {0};
        GetModuleFileNameW(mod, full, MAX_PATH);
        const wchar_t* base = wcsrchr(full, L'\\');
        char name[96] = {0};
        WideCharToMultiByte(CP_UTF8, 0, base ? base + 1 : full, -1, name, sizeof(name), nullptr, nullptr);
        xbgtasix::logf("[d3d12_xs] %s = %p vt=%s+0x%llX", tag, obj, name,
                       static_cast<unsigned long long>(
                           reinterpret_cast<unsigned long long>(vt) -
                           reinterpret_cast<unsigned long long>(mod)));
    } else {
        xbgtasix::logf("[d3d12_xs] %s = %p vt=%p（不在模块内）", tag, obj, vt);
    }
}

// ---------------------------------------------------------------------------
// 主机槽 57 的探针实现（调用频次最高的未建模槽：40 次）
//
// 证据：调用点 game+0x247757E 是 `call *0x1c8(%rax)`（0x1c8/8 = 57），
// 形参 rdx = 描述符结构、r8 = .rdata 里的 GUID 表（首项是 PSO 的 IID
// {765A30F3-...}）、r9 = 输出槽；调用方在一个循环里对每个条目调一次。
// 判定：这是"批量创建/查询管线对象"一类的创建型调用。
//
// 语义还不知道，所以给一个**可用的哑对象**：16 槽 vtable，每槽记一次调用并返回 S_OK。
// 目的不是让它跑通，而是把"拿到非空对象之后游戏会做什么"采下来。
// ---------------------------------------------------------------------------
struct HostExtDummy {
    void** vt;
};
template <unsigned N>
inline uintptr_t WINAPI host_ext_slot(HostExtDummy*, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                                      uintptr_t d = 0) {
    static int seen = 0;
    if (seen++ < 6) {
        xbgtasix::logf("[d3d12_xs] 槽57 哑对象 槽%u 被调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK",
                       N, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
    }
    return 0;
}
inline void** host_ext_vtable() {
    static void** vt = []() {
        auto** v = new void*[16];
        v[0] = reinterpret_cast<void*>(&host_ext_slot<0>);
        v[1] = reinterpret_cast<void*>(&host_ext_slot<1>);
        v[2] = reinterpret_cast<void*>(&host_ext_slot<2>);
        v[3] = reinterpret_cast<void*>(&host_ext_slot<3>);
        v[4] = reinterpret_cast<void*>(&host_ext_slot<4>);
        v[5] = reinterpret_cast<void*>(&host_ext_slot<5>);
        v[6] = reinterpret_cast<void*>(&host_ext_slot<6>);
        v[7] = reinterpret_cast<void*>(&host_ext_slot<7>);
        v[8] = reinterpret_cast<void*>(&host_ext_slot<8>);
        v[9] = reinterpret_cast<void*>(&host_ext_slot<9>);
        v[10] = reinterpret_cast<void*>(&host_ext_slot<10>);
        v[11] = reinterpret_cast<void*>(&host_ext_slot<11>);
        v[12] = reinterpret_cast<void*>(&host_ext_slot<12>);
        v[13] = reinterpret_cast<void*>(&host_ext_slot<13>);
        v[14] = reinterpret_cast<void*>(&host_ext_slot<14>);
        v[15] = reinterpret_cast<void*>(&host_ext_slot<15>);
        return v;
    }();
    return vt;
}

inline HRESULT WINAPI slot57_probe(DeviceProxy*, uintptr_t a1 = 0, uintptr_t a2 = 0, uintptr_t a3 = 0,
                                   uintptr_t a4 = 0, uintptr_t a5 = 0, uintptr_t a6 = 0,
                                   uintptr_t a7 = 0, uintptr_t a8 = 0) {
    static HostExtDummy dummy{host_ext_vtable()};
    static int seen = 0;
    if (seen++ < 8) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 槽57 探针 调用方=+0x%llX a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx "
                       "-> S_OK + 哑对象 %p",
                       rva, a1, a2, a3, a4, static_cast<void*>(&dummy));
    }
    // 输出槽：实测第 3 参（r9）指向可写局部
    if (a3) {
        MEMORY_BASIC_INFORMATION m{};
        if (VirtualQuery(reinterpret_cast<void*>(a3), &m, sizeof(m)) == sizeof(m) &&
            m.State == MEM_COMMIT && (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 &&
            m.Protect != PAGE_READONLY) {
            *reinterpret_cast<void**>(a3) = &dummy;
        }
    }
    return S_OK;
}

template <std::size_t N>
HRESULT WINAPI device_extension_stub_n(DeviceProxy*, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                       UINT64 d = 0) {
    static std::atomic<int> budget{40};
    if (budget.fetch_sub(1) > 0) {
        // 记调用方返回地址（模块内 RVA）：同一槽位在二进制里有多处调用点，
        // 只有知道是谁调的，才能反汇编出真实签名与语义。
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) -
                  reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 未建模的主机扩展 slot=%zu 调用方=+0x%llX "
                       "a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> E_NOTIMPL",
                       N, rva, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
        // 光有指针值认不出方法。主机把"结构体 in/out"塞进参数里（实测 slot 70 的两个
        // 参数相隔 0x40），把前 32 B 打出来，才有机会从字段反推它是哪一个方法。
        // 逐个 VirtualQuery，未提交就跳过 —— 绝不为一条日志去读野指针。
        // 0x40 字节（实测 slot 70 的两个结构相隔 0x40，按 64 B 打全），分两行。
        auto dump64 = [&](const char* tag, UINT64 addr) {
            if (addr < 0x10000) return;
            MEMORY_BASIC_INFORMATION m{};
            if (VirtualQuery(reinterpret_cast<const void*>(addr), &m, sizeof(m)) == 0) return;
            if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return;
            const auto* p = reinterpret_cast<const unsigned char*>(addr);
            for (int half = 0; half < 2; ++half) {
                char hex[3 * 32 + 1] = {0};
                for (int i = 0; i < 32; ++i) {
                    snprintf(hex + i * 3, 4, "%02x ", static_cast<unsigned>(p[half * 32 + i]));
                }
                xbgtasix::logf("[d3d12_xs]   slot=%zu %s+0x%02X@%p: %s", N, tag, half * 32,
                               reinterpret_cast<const void*>(addr + half * 32), hex);
            }
        };
        dump64("a", a);
        dump64("b", b);
        dump64("c", c);
    }
    // 诊断开关（默认关）：把未建模槽一律当成功，用来回答"这个槽在不在崩溃路径上"。
    // 只用于实验，**不是**修复手段——项目规则是"明确失败"，不是伪造成功。
    static const bool unimpl_as_ok = [] {
        const char* v = std::getenv("XBGTASIX_UNIMPL_S_OK");
        return v && *v == '1';
    }();
    return unimpl_as_ok ? S_OK : E_NOTIMPL;
}

// ===========================================================================
// 主机 PSO 槽（55 / 60 / 61 / 62 / 66 / 67）：参数 dump 桩 + 预留实验入口
// ===========================================================================
//
// 证据分级（把"参考实现说的"和"本机实测的"分开写，以后不要再混）：
//
//  [参考] 槽位身份：omonkeyz/xbox-emulator（GPL-3.0，与本仓库同许可）
//         `crates/compat/d3d12_xs/device_wrap.rs` 末尾 `vtable()` 的注释：
//           55 = 派生 PSO（base PSO + 状态补丁）
//           60 = Xbox graphics PSO create
//           61 = 扩展采样器创建
//           62 = Xbox compute PSO create
//           66 / 67 = PSO 序列化 / 反序列化（参考实现用自研 TBPS 容器）
//  [实测] 本仓库 build/ 下 **202 个 .log** 里没有任何一次 slot=60/61/62 的调用：
//         未建模槽只出现过 7/8/9/17/18/20/27/36/39/70/127/133。真机最后停在
//         game+0x247AF2D（XboxBvhBuilder 构造后的自身断言），之前最后一条 D3D 调用是
//         槽 19 CreateUnorderedAccessView（build/real-veh.log 末尾）—— 也就是
//         **根本还没走到 PSO 创建这一步**。
//  [实测] 静态侧也给不出正证据：在 120 MB 的无符号标题 EXE 里 `call [reg+0x1e0]`
//         有 185 处、`call [reg+0x1f0]` 有 373 处，但"基址寄存器就是设备指针"这件事
//         无法只靠字节模式证明（同一位移在任何对象上都可能出现）。
//         ⇒ **签名、参数个数、desc 布局全部未实测。**
//
// 所以这一段的实现分级是：
//   55 / 60 / 61 / 62 / 66 / 67：**桩**，返回 E_NOTIMPL，但必须打出足够定位的信息 ——
//       槽号、调用方模块内 RVA、8 个参数、可读指针的前 64 B、以及（60/62）对每个参数
//       做一次"按桌面 desc 布局读是否完全合法"的形状自检：不合法时给出**第一个非法字段
//       在 desc 内的偏移**，这正是下一次真机实验要对照的数据。
//   真正的 desc 翻译/创建**默认不做**：布局未知时按猜想去解引用等于把野指针喂给驱动
//   （实测 slot 70 同号转发直接崩在 D3D12Core）。唯一的例外是 env 开关
//   `XBGTASIX_HOST_PSO_TRANSLATE=1` 下的**图形 PSO 可行性实验**：形状自检通过才用桌面
//   布局原样试建一次，记 HRESULT 后立刻 Release，**不把指针写回游戏的 out 参数**
//   （位置未知），桩的返回值始终是 E_NOTIMPL。
//
// 两个**独立的后续依赖**（拿到槽 60 的参数也不会自动解决）：
//   1) 主机 PSO desc 是否与桌面 D3D12_GRAPHICS_PIPELINE_STATE_DESC 同构；
//   2) 主机着色器字节码格式 —— docs/d3d12xs-evidence.md 记录 shaders.rpf 里扫不到
//      DXBC/DXIL/SHDR/RDEF 魔数；桌面管线只吃 DXIL，格式不对时 desc 再正确也是
//      E_INVALIDARG（见 docs/graphics-pitfalls.md 第 2 条）。
inline constexpr std::size_t kHostDerivedPsoSlot = 55;
inline constexpr std::size_t kHostGraphicsPsoSlot = 60;
inline constexpr std::size_t kHostSamplerXSlot = 61;
inline constexpr std::size_t kHostComputePsoSlot = 62;
inline constexpr std::size_t kHostPsoSerializeSlot = 66;
inline constexpr std::size_t kHostPsoDeserializeSlot = 67;

constexpr bool is_host_pso_slot(std::size_t slot) {
    return slot == kHostDerivedPsoSlot || slot == kHostGraphicsPsoSlot ||
           slot == kHostSamplerXSlot || slot == kHostComputePsoSlot ||
           slot == kHostPsoSerializeSlot || slot == kHostPsoDeserializeSlot;
}

// 只用于日志里的可读标签；括号里的"参考"= 来自参考实现的槽表，**不是**本机实测。
inline const char* host_pso_slot_name(std::size_t slot) {
    switch (slot) {
        case kHostDerivedPsoSlot: return "派生PSO(base+patch, 参考)";
        case kHostGraphicsPsoSlot: return "graphicsPSO(参考)";
        case kHostSamplerXSlot: return "samplerX(参考)";
        case kHostComputePsoSlot: return "computePSO(参考)";
        case kHostPsoSerializeSlot: return "PSO序列化(参考)";
        case kHostPsoDeserializeSlot: return "PSO反序列化(参考)";
        default: return "?";
    }
}

// ---- 只读"这段内存能不能安全读"：绝不为一条日志去碰野指针 ----
// 返回从 addr 起**可连续读**的字节数（want 与当前已提交区域剩余长度的较小值）。
// 未提交页、PAGE_NOACCESS、PAGE_GUARD 一律返回 0。
inline std::size_t host_readable_span(UINT64 addr, std::size_t want,
                                      MEMORY_BASIC_INFORMATION* out) {
    if (addr < 0x10000) return 0;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &m, sizeof(m)) || m.RegionSize == 0)
        return 0;
    if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    const UINT64 base = reinterpret_cast<UINT64>(m.BaseAddress);
    const UINT64 avail = static_cast<UINT64>(m.RegionSize) - (addr - base);
    if (out) *out = m;
    return avail < want ? static_cast<std::size_t>(avail) : want;
}

inline bool host_is_module_address(UINT64 addr) {
    if (addr < 0x10000) return false;
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(addr)), &mod))
        return false;
    return mod != nullptr;
}

// GUID 的版本位（Data3 的 bits 12..15）与变体位（byte8 高 2 位 = 10）。主机扩展方法
// 经常把 REFIID 直接当参数；先认出"这像不像一个 IID"，日志才读得下去。
// 返回 0 = 不像 GUID；1..8 = 版本号。
inline unsigned host_guid_version(const unsigned char* p16) {
    const unsigned data3 = static_cast<unsigned>(p16[6]) | (static_cast<unsigned>(p16[7]) << 8);
    const unsigned version = (data3 >> 12) & 0xF;
    if (version < 1 || version > 8) return 0;
    if ((p16[8] & 0xC0) != 0x80) return 0;
    return version;
}

// ---- 桌面 desc 的"形状自检" ----
// 这不是在断言"主机 desc 就是桌面布局"，而是把最省事的假设变成一个**可判定**的问题：
// 如果这块内存按桌面 D3D12_GRAPHICS/COMPUTE_PIPELINE_STATE_DESC 读，所有小枚举、布尔、
// 指针都落在合法域里，那么它与桌面布局同构的可能性就很高，值得逐字段比对；否则日志会
// 指出第一个不合法字段的**偏移**，那正是下次真机实验要看的差异位置。
// 注意：形状自检通过 ≠ 能创建成功（还有着色器字节码格式这一关）。
enum class PsoShape : int {
    kPlausible = 0,
    kNotReadable,
    kBadRootSignature,
    kBadShaderBytecode,
    kBadStreamOutput,
    kBadBlend,
    kBadRasterizer,
    kBadDepthStencil,
    kBadInputLayout,
    kBadStripCut,
    kBadTopology,
    kBadRenderTargets,
    kBadRtvFormat,
    kBadDsvFormat,
    kBadSample,
    kBadNodeMask,
    kBadCachedPso,
    kBadFlags,
};

inline const char* pso_shape_name(PsoShape shape) {
    switch (shape) {
        case PsoShape::kPlausible: return "通过";
        case PsoShape::kNotReadable: return "内存不可读";
        case PsoShape::kBadRootSignature: return "根签名指针不像 COM 对象";
        case PsoShape::kBadShaderBytecode: return "着色器字节码指针/长度非法";
        case PsoShape::kBadStreamOutput: return "流输出描述非法";
        case PsoShape::kBadBlend: return "混合状态枚举越界";
        case PsoShape::kBadRasterizer: return "光栅化状态枚举越界";
        case PsoShape::kBadDepthStencil: return "深度/模板状态枚举越界";
        case PsoShape::kBadInputLayout: return "输入布局非法";
        case PsoShape::kBadStripCut: return "IBStripCutValue 越界";
        case PsoShape::kBadTopology: return "PrimitiveTopologyType 越界";
        case PsoShape::kBadRenderTargets: return "NumRenderTargets 越界";
        case PsoShape::kBadRtvFormat: return "RTVFormats 里有非法格式";
        case PsoShape::kBadDsvFormat: return "DSVFormat 非法";
        case PsoShape::kBadSample: return "SampleDesc 非法";
        case PsoShape::kBadNodeMask: return "NodeMask 非法";
        case PsoShape::kBadCachedPso: return "CachedPSO 指针/长度非法";
        case PsoShape::kBadFlags: return "Flags 越界";
    }
    return "?";
}

struct PsoShapeResult {
    PsoShape shape = PsoShape::kPlausible;
    std::size_t offset = 0;  // 第一个可疑字段在 desc 内的偏移
    UINT64 value = 0;        // 该字段的值（或可疑指针）
};

inline PsoShapeResult pso_shape_bad(PsoShape shape, std::size_t offset, UINT64 value) {
    return PsoShapeResult{shape, offset, value};
}

inline PsoShapeResult host_check_bytecode(const D3D12_SHADER_BYTECODE& code,
                                          std::size_t base) {
    constexpr SIZE_T kMaxShaderBytes = 16u << 20;  // 宽松上界：正常 DXIL 远小于 16 MB
    if (!code.pShaderBytecode) {
        if (code.BytecodeLength != 0)
            return pso_shape_bad(PsoShape::kBadShaderBytecode,
                                 base + offsetof(D3D12_SHADER_BYTECODE, pShaderBytecode),
                                 code.BytecodeLength);
        return {};
    }
    if (code.BytecodeLength == 0 || code.BytecodeLength > kMaxShaderBytes)
        return pso_shape_bad(PsoShape::kBadShaderBytecode,
                             base + offsetof(D3D12_SHADER_BYTECODE, BytecodeLength),
                             code.BytecodeLength);
    if (!host_readable_span(reinterpret_cast<UINT64>(code.pShaderBytecode), 4, nullptr))
        return pso_shape_bad(PsoShape::kBadShaderBytecode,
                             base + offsetof(D3D12_SHADER_BYTECODE, pShaderBytecode),
                             reinterpret_cast<UINT64>(code.pShaderBytecode));
    return {};
}

// COM 对象的判据：前 8 B 是模块内地址（vtable 指针）。主机的 root signature 也可能
// 是"句柄"而不是对象指针 —— 那种情况下这里会不合格，正好是我们要在日志里看到的差异。
inline PsoShapeResult host_check_root_signature(ID3D12RootSignature* root, std::size_t base) {
    if (!root) return {};  // 空根签名交给桌面自己回 E_INVALIDARG，不算"形状不合法"
    const UINT64 addr = reinterpret_cast<UINT64>(root);
    if (host_readable_span(addr, 8, nullptr) < 8)
        return pso_shape_bad(PsoShape::kBadRootSignature, base, addr);
    UINT64 vtable_ptr = 0;
    std::memcpy(&vtable_ptr, root, sizeof(vtable_ptr));
    if (!host_is_module_address(vtable_ptr))
        return pso_shape_bad(PsoShape::kBadRootSignature, base, vtable_ptr);
    return {};
}

inline PsoShapeResult host_check_cached_pso(const D3D12_CACHED_PIPELINE_STATE& cached,
                                            std::size_t base) {
    constexpr SIZE_T kMaxCachedBytes = 64u << 20;
    if (!cached.pCachedBlob) {
        if (cached.CachedBlobSizeInBytes != 0)
            return pso_shape_bad(PsoShape::kBadCachedPso,
                                 base + offsetof(D3D12_CACHED_PIPELINE_STATE, pCachedBlob),
                                 cached.CachedBlobSizeInBytes);
        return {};
    }
    if (cached.CachedBlobSizeInBytes == 0 || cached.CachedBlobSizeInBytes > kMaxCachedBytes)
        return pso_shape_bad(
            PsoShape::kBadCachedPso,
            base + offsetof(D3D12_CACHED_PIPELINE_STATE, CachedBlobSizeInBytes),
            cached.CachedBlobSizeInBytes);
    if (!host_readable_span(reinterpret_cast<UINT64>(cached.pCachedBlob),
                            static_cast<std::size_t>(cached.CachedBlobSizeInBytes), nullptr))
        return pso_shape_bad(PsoShape::kBadCachedPso,
                             base + offsetof(D3D12_CACHED_PIPELINE_STATE, pCachedBlob),
                             reinterpret_cast<UINT64>(cached.pCachedBlob));
    return {};
}

// 枚举的合法域直接取自 d3d12.h 的首/末枚举值（不是魔法数字），越小越不容易误判。
// MinGW 的 d3d12.h 里 FILL_MODE 是 2..3、CULL_MODE 是 1..3、COMPARISON_FUNC 是 1..8。
inline PsoShapeResult check_graphics_pso_shape(const void* p) {
    constexpr std::size_t kSize = sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC);
    if (!p || host_readable_span(reinterpret_cast<UINT64>(p), kSize, nullptr) < kSize)
        return pso_shape_bad(PsoShape::kNotReadable, 0, reinterpret_cast<UINT64>(p));
    const auto& d = *static_cast<const D3D12_GRAPHICS_PIPELINE_STATE_DESC*>(p);

    // 1) 根签名
    {
        const auto r = host_check_root_signature(
            d.pRootSignature, offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, pRootSignature));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    // 2) 五个着色器阶段（VS/PS/DS/HS/GS 在结构里是连续数组）
    {
        const std::size_t base = offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, VS);
        const PsoShapeResult stages[] = {
            host_check_bytecode(d.VS, base + 0 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.PS, base + 1 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.DS, base + 2 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.HS, base + 3 * sizeof(D3D12_SHADER_BYTECODE)),
            host_check_bytecode(d.GS, base + 4 * sizeof(D3D12_SHADER_BYTECODE)),
        };
        for (const auto& r : stages)
            if (r.shape != PsoShape::kPlausible) return r;
    }
    // 3) 流输出
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, StreamOutput);
        const auto& so = d.StreamOutput;
        if (so.NumEntries > 64)
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, NumEntries),
                                 so.NumEntries);
        if (so.NumEntries && (!so.pSODeclaration ||
                              !host_readable_span(reinterpret_cast<UINT64>(so.pSODeclaration),
                                                  sizeof(D3D12_SO_DECLARATION_ENTRY) *
                                                      static_cast<std::size_t>(so.NumEntries),
                                                  nullptr)))
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, pSODeclaration),
                                 reinterpret_cast<UINT64>(so.pSODeclaration));
        if (so.NumStrides > 64)
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, NumStrides),
                                 so.NumStrides);
        if (so.NumStrides && (!so.pBufferStrides ||
                              !host_readable_span(reinterpret_cast<UINT64>(so.pBufferStrides),
                                                  sizeof(UINT) *
                                                      static_cast<std::size_t>(so.NumStrides),
                                                  nullptr)))
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, pBufferStrides),
                                 reinterpret_cast<UINT64>(so.pBufferStrides));
        if (so.RasterizedStream > 7)  // 宽松上界：D3D12 实际只用到 0..3
            return pso_shape_bad(PsoShape::kBadStreamOutput,
                                 kBase + offsetof(D3D12_STREAM_OUTPUT_DESC, RasterizedStream),
                                 so.RasterizedStream);
    }
    // 4) 混合状态
    {
        constexpr std::size_t kBlend =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, BlendState);
        constexpr std::size_t kRt = kBlend + offsetof(D3D12_BLEND_DESC, RenderTarget);
        constexpr std::size_t kRtStride = sizeof(D3D12_RENDER_TARGET_BLEND_DESC);
        if (d.BlendState.AlphaToCoverageEnable > 1)
            return pso_shape_bad(PsoShape::kBadBlend,
                                 kBlend + offsetof(D3D12_BLEND_DESC, AlphaToCoverageEnable),
                                 d.BlendState.AlphaToCoverageEnable);
        if (d.BlendState.IndependentBlendEnable > 1)
            return pso_shape_bad(PsoShape::kBadBlend,
                                 kBlend + offsetof(D3D12_BLEND_DESC, IndependentBlendEnable),
                                 d.BlendState.IndependentBlendEnable);
        for (UINT i = 0; i < 8; ++i) {
            // IndependentBlendEnable 为 FALSE 时只有 RT[0] 生效，RT[1..7] 允许为 0
            // （很多标题就是这么初始化的）——只校验"真正会被用到"的那一份，
            // 否则合法 desc 会被误判，日志反而误导下一个人。
            if (i != 0 && !d.BlendState.IndependentBlendEnable) continue;
            const auto& rt = d.BlendState.RenderTarget[i];
            const std::size_t b = kRt + static_cast<std::size_t>(i) * kRtStride;
            if (rt.BlendEnable > 1)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, BlendEnable),
                                     rt.BlendEnable);
            if (rt.LogicOpEnable > 1)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, LogicOpEnable),
                                     rt.LogicOpEnable);
            if (rt.SrcBlend < D3D12_BLEND_ZERO || rt.SrcBlend > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, SrcBlend),
                                     rt.SrcBlend);
            if (rt.DestBlend < D3D12_BLEND_ZERO || rt.DestBlend > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, DestBlend),
                                     rt.DestBlend);
            if (rt.BlendOp < D3D12_BLEND_OP_ADD || rt.BlendOp > D3D12_BLEND_OP_MAX)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, BlendOp),
                                     rt.BlendOp);
            if (rt.SrcBlendAlpha < D3D12_BLEND_ZERO ||
                rt.SrcBlendAlpha > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(
                    PsoShape::kBadBlend,
                    b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, SrcBlendAlpha),
                    rt.SrcBlendAlpha);
            if (rt.DestBlendAlpha < D3D12_BLEND_ZERO ||
                rt.DestBlendAlpha > D3D12_BLEND_INV_ALPHA_FACTOR)
                return pso_shape_bad(
                    PsoShape::kBadBlend,
                    b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, DestBlendAlpha),
                    rt.DestBlendAlpha);
            if (rt.BlendOpAlpha < D3D12_BLEND_OP_ADD || rt.BlendOpAlpha > D3D12_BLEND_OP_MAX)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, BlendOpAlpha),
                                     rt.BlendOpAlpha);
            if (rt.LogicOp > D3D12_LOGIC_OP_OR_INVERTED)
                return pso_shape_bad(PsoShape::kBadBlend,
                                     b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, LogicOp),
                                     rt.LogicOp);
            if (rt.RenderTargetWriteMask & ~0x0Fu)
                return pso_shape_bad(
                    PsoShape::kBadBlend,
                    b + offsetof(D3D12_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask),
                    rt.RenderTargetWriteMask);
        }
    }
    // 5) 光栅化状态
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, RasterizerState);
        const auto& rs = d.RasterizerState;
        if (rs.FillMode < D3D12_FILL_MODE_WIREFRAME || rs.FillMode > D3D12_FILL_MODE_SOLID)
            return pso_shape_bad(PsoShape::kBadRasterizer,
                                 kBase + offsetof(D3D12_RASTERIZER_DESC, FillMode), rs.FillMode);
        if (rs.CullMode < D3D12_CULL_MODE_NONE || rs.CullMode > D3D12_CULL_MODE_BACK)
            return pso_shape_bad(PsoShape::kBadRasterizer,
                                 kBase + offsetof(D3D12_RASTERIZER_DESC, CullMode), rs.CullMode);
        if (rs.FrontCounterClockwise > 1 || rs.DepthClipEnable > 1 ||
            rs.MultisampleEnable > 1 || rs.AntialiasedLineEnable > 1 ||
            rs.ConservativeRaster > 1)
            return pso_shape_bad(PsoShape::kBadRasterizer, kBase,
                                 static_cast<UINT64>(rs.FrontCounterClockwise) |
                                     (static_cast<UINT64>(rs.DepthClipEnable) << 8) |
                                     (static_cast<UINT64>(rs.MultisampleEnable) << 16) |
                                     (static_cast<UINT64>(rs.AntialiasedLineEnable) << 24) |
                                     (static_cast<UINT64>(rs.ConservativeRaster) << 32));
        // ForcedSampleCount 只允许 0/1/2/4/8（D3D12 的合法集合）
        switch (rs.ForcedSampleCount) {
            case 0: case 1: case 2: case 4: case 8: break;
            default:
                return pso_shape_bad(
                    PsoShape::kBadRasterizer,
                    kBase + offsetof(D3D12_RASTERIZER_DESC, ForcedSampleCount),
                    rs.ForcedSampleCount);
        }
    }
    // 6) 深度/模板状态
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, DepthStencilState);
        const auto& ds = d.DepthStencilState;
        // DepthEnable / StencilEnable 为 FALSE 时对应功能不用，标题常把相关字段留 0；
        // 这种 desc 桌面是收的，所以只在功能开启时校验对应枚举（避免误判合法 desc）。
        if (ds.DepthEnable > 1)
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, DepthEnable),
                                 ds.DepthEnable);
        if (ds.DepthWriteMask > D3D12_DEPTH_WRITE_MASK_ALL)
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, DepthWriteMask),
                                 ds.DepthWriteMask);
        if (ds.DepthEnable &&
            (ds.DepthFunc < D3D12_COMPARISON_FUNC_NEVER ||
             ds.DepthFunc > D3D12_COMPARISON_FUNC_ALWAYS))
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, DepthFunc),
                                 ds.DepthFunc);
        if (ds.StencilEnable > 1)
            return pso_shape_bad(PsoShape::kBadDepthStencil,
                                 kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, StencilEnable),
                                 ds.StencilEnable);
        const D3D12_DEPTH_STENCILOP_DESC* faces[] = {&ds.FrontFace, &ds.BackFace};
        const std::size_t face_offsets[] = {
            kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, FrontFace),
            kBase + offsetof(D3D12_DEPTH_STENCIL_DESC, BackFace)};
        for (int f = 0; f < 2 && ds.StencilEnable; ++f) {
            const auto& face = *faces[f];
            const std::size_t b = face_offsets[f];
            const D3D12_COMPARISON_FUNC func = face.StencilFunc;
            if (func < D3D12_COMPARISON_FUNC_NEVER || func > D3D12_COMPARISON_FUNC_ALWAYS)
                return pso_shape_bad(
                    PsoShape::kBadDepthStencil,
                    b + offsetof(D3D12_DEPTH_STENCILOP_DESC, StencilFunc), func);
            const D3D12_STENCIL_OP ops[] = {face.StencilFailOp, face.StencilDepthFailOp,
                                            face.StencilPassOp};
            if (ops[0] < D3D12_STENCIL_OP_KEEP || ops[0] > D3D12_STENCIL_OP_DECR ||
                ops[1] < D3D12_STENCIL_OP_KEEP || ops[1] > D3D12_STENCIL_OP_DECR ||
                ops[2] < D3D12_STENCIL_OP_KEEP || ops[2] > D3D12_STENCIL_OP_DECR)
                return pso_shape_bad(
                    PsoShape::kBadDepthStencil,
                    b + offsetof(D3D12_DEPTH_STENCILOP_DESC, StencilFailOp),
                    static_cast<UINT64>(ops[0]) | (static_cast<UINT64>(ops[1]) << 8) |
                        (static_cast<UINT64>(ops[2]) << 16));
        }
    }
    // 7) 输入布局
    {
        constexpr std::size_t kBase =
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, InputLayout);
        if (d.InputLayout.NumElements > 128)
            return pso_shape_bad(PsoShape::kBadInputLayout,
                                 kBase + offsetof(D3D12_INPUT_LAYOUT_DESC, NumElements),
                                 d.InputLayout.NumElements);
        if (d.InputLayout.NumElements &&
            (!d.InputLayout.pInputElementDescs ||
             !host_readable_span(
                 reinterpret_cast<UINT64>(d.InputLayout.pInputElementDescs),
                 sizeof(D3D12_INPUT_ELEMENT_DESC) *
                     static_cast<std::size_t>(d.InputLayout.NumElements),
                 nullptr)))
            return pso_shape_bad(PsoShape::kBadInputLayout,
                                 kBase + offsetof(D3D12_INPUT_LAYOUT_DESC, pInputElementDescs),
                                 reinterpret_cast<UINT64>(d.InputLayout.pInputElementDescs));
    }
    // 8) 其余小字段
    if (d.IBStripCutValue > D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF)
        return pso_shape_bad(
            PsoShape::kBadStripCut,
            offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, IBStripCutValue), d.IBStripCutValue);
    if (d.PrimitiveTopologyType > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH)
        return pso_shape_bad(PsoShape::kBadTopology,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, PrimitiveTopologyType),
                             d.PrimitiveTopologyType);
    if (d.NumRenderTargets > 8)
        return pso_shape_bad(PsoShape::kBadRenderTargets,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, NumRenderTargets),
                             d.NumRenderTargets);
    for (UINT i = 0; i < d.NumRenderTargets; ++i) {
        const UINT fmt = static_cast<UINT>(d.RTVFormats[i]);
        // 0 = DXGI_FORMAT_UNKNOWN：有 RTV 时桌面一定拒绝，属于"形状不合法"
        if (fmt == 0 || fmt > 0xC0)
            return pso_shape_bad(
                PsoShape::kBadRtvFormat,
                offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, RTVFormats) +
                    static_cast<std::size_t>(i) * sizeof(DXGI_FORMAT),
                fmt);
    }
    {
        const UINT fmt = static_cast<UINT>(d.DSVFormat);
        if (fmt > 0xC0)
            return pso_shape_bad(PsoShape::kBadDsvFormat,
                                 offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, DSVFormat), fmt);
    }
    {
        const UINT n = d.SampleDesc.Count;
        if (n != 1 && n != 2 && n != 4 && n != 8 && n != 16)
            return pso_shape_bad(PsoShape::kBadSample,
                                 offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, SampleDesc) +
                                     offsetof(DXGI_SAMPLE_DESC, Count),
                                 n);
        if (d.SampleDesc.Quality > 0xFFFFu)
            return pso_shape_bad(PsoShape::kBadSample,
                                 offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, SampleDesc) +
                                     offsetof(DXGI_SAMPLE_DESC, Quality),
                                 d.SampleDesc.Quality);
    }
    if (d.NodeMask & ~1u)  // 单节点主机；实测槽 8 的队列描述符 nodeMask=1
        return pso_shape_bad(PsoShape::kBadNodeMask,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, NodeMask),
                             d.NodeMask);
    {
        const auto r = host_check_cached_pso(
            d.CachedPSO, offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, CachedPSO));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    if (d.Flags & ~0xFu)  // 宽松上界：桌面只有 DEBUG=0x1，主机可能多几位
        return pso_shape_bad(PsoShape::kBadFlags,
                             offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, Flags), d.Flags);
    return {};
}

inline PsoShapeResult check_compute_pso_shape(const void* p) {
    constexpr std::size_t kSize = sizeof(D3D12_COMPUTE_PIPELINE_STATE_DESC);
    if (!p || host_readable_span(reinterpret_cast<UINT64>(p), kSize, nullptr) < kSize)
        return pso_shape_bad(PsoShape::kNotReadable, 0, reinterpret_cast<UINT64>(p));
    const auto& d = *static_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(p);
    {
        const auto r = host_check_root_signature(
            d.pRootSignature, offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, pRootSignature));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    {
        const auto r =
            host_check_bytecode(d.CS, offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, CS));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    if (d.NodeMask & ~1u)
        return pso_shape_bad(PsoShape::kBadNodeMask,
                             offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, NodeMask), d.NodeMask);
    {
        const auto r = host_check_cached_pso(
            d.CachedPSO, offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, CachedPSO));
        if (r.shape != PsoShape::kPlausible) return r;
    }
    if (d.Flags & ~0xFu)
        return pso_shape_bad(PsoShape::kBadFlags,
                             offsetof(D3D12_COMPUTE_PIPELINE_STATE_DESC, Flags), d.Flags);
    return {};
}

// ---- 实验入口（默认关）：XBGTASIX_HOST_PSO_TRANSLATE=1 ----
// 每次调用都读一次环境变量（不是 static 缓存）：这样"先跑默认、再开开关"的实验
// 在同一进程内也成立（测试里要用到），PSO 创建本来就不是热路径。
inline bool host_pso_translate_requested() {
    char value[8] = {0};
    return GetEnvironmentVariableA("XBGTASIX_HOST_PSO_TRANSLATE", value, sizeof(value)) > 0 &&
           value[0] == '1';
}

// 图形 PSO 的**可行性实验**：形状自检通过时，用桌面布局**原样**试建一次
// （不做任何字段改写 —— 在布局未知时任何改写都是猜测），记 HRESULT 后立刻 Release。
// **不写回游戏的 out 参数**：它的位置/语义未知，把指针塞进来源不明的内存比明确失败
// 危险得多。因此这个函数不改变桩的返回值（仍是 E_NOTIMPL）。
inline void host_pso_try_create_graphics(DeviceProxy* self, UINT64 desc_addr) {
    if (!self->pc) {
        xbgtasix::logf("[d3d12_xs] slot=60 实验直通跳过：没有真实桌面设备（self->pc 为空）");
        return;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    std::memcpy(&desc, reinterpret_cast<const void*>(desc_addr), sizeof(desc));
    ID3D12PipelineState* created = nullptr;
    HRESULT hr = E_FAIL;
    {
        // 驱动编译可能几十秒；不标成"仅主机侧停顿"会被标题的开机 hang check 杀掉
        xbgtasix::host_stall::scope stall;
        hr = static_cast<ID3D12Device*>(self->pc)->CreateGraphicsPipelineState(
            &desc, __uuidof(ID3D12PipelineState),
            reinterpret_cast<void**>(&created));
    }
    xbgtasix::logf("[d3d12_xs] slot=60 实验直通 CreateGraphicsPipelineState("
                   "VS=%lluB PS=%lluB NumRT=%u RTV0=%d DSV=%d sample=%u/%u nodeMask=0x%x "
                   "cached=%lluB) -> hr=0x%08lx pso=%p（已释放；桩仍返回 E_NOTIMPL）",
                   static_cast<unsigned long long>(desc.VS.BytecodeLength),
                   static_cast<unsigned long long>(desc.PS.BytecodeLength),
                   desc.NumRenderTargets, static_cast<int>(desc.RTVFormats[0]),
                   static_cast<int>(desc.DSVFormat), desc.SampleDesc.Count,
                   desc.SampleDesc.Quality, desc.NodeMask,
                   static_cast<unsigned long long>(desc.CachedPSO.CachedBlobSizeInBytes),
                   static_cast<unsigned long>(hr), static_cast<void*>(created));
    if (created) created->Release();
}

// 主机 PSO 槽的统一桩：8 个参数全部记录，指针能读就 dump 64 B，然后**明确失败**。
// 参数 5..8（e..h）在调用方只传了更少参数时读到的是调用方的影子空间/栈 ——
// 这是安全的（只是读内存），但**可能不是真参数**，日志里要按"疑似"看待。
template <std::size_t N>
HRESULT WINAPI host_pso_slot_stub(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                  UINT64 d = 0, UINT64 e = 0, UINT64 f = 0, UINT64 g = 0,
                                  UINT64 h = 0, UINT64 i = 0, UINT64 j = 0, UINT64 k = 0,
                                  UINT64 l = 0) {
    static_assert(is_host_pso_slot(N), "host_pso_slot_stub 只用于 55/60/61/62/66/67");
    static std::atomic<int> detailed{24};  // 每个槽前 24 次调用打完整 dump
    static std::atomic<UINT64> calls{0};
    const UINT64 call_index = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    // 扩到 12 个：Xbox 的 PSO 创建通常还有 flags/nodeMask/ppPSO 等尾部参数，
    // 8 个不够定位 out 指针（实测首个 slot=62 调用前 8 个里没有可写的栈指针）。
    const UINT64 args[12] = {a, b, c, d, e, f, g, h, i, j, k, l};
    (void)self;

    if (detailed.fetch_sub(1, std::memory_order_relaxed) > 0) {
        // 调用方返回地址必须在本函数自己的栈帧里取：__builtin_return_address(0)
        // 放进 helper 会变成 helper 的调用者。所以这里重复了通用桩里那几行。
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE caller_module = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &caller_module) &&
            caller_module) {
            rva = reinterpret_cast<unsigned long long>(caller) -
                  reinterpret_cast<unsigned long long>(caller_module);
        }
        xbgtasix::logf("[d3d12_xs] 主机 PSO 槽 slot=%zu（%s）第 %llu 次调用 调用方=+0x%llX "
                       "a=0x%llx b=0x%llx c=0x%llx d=0x%llx e=0x%llx f=0x%llx g=0x%llx "
                       "h=0x%llx -> E_NOTIMPL（签名未实测，见 device_abi.h 该段注释）",
                       N, host_pso_slot_name(N), static_cast<unsigned long long>(call_index),
                       rva, static_cast<unsigned long long>(a),
                       static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c),
                       static_cast<unsigned long long>(d),
                       static_cast<unsigned long long>(e),
                       static_cast<unsigned long long>(f),
                       static_cast<unsigned long long>(g),
                       static_cast<unsigned long long>(h));
        for (int arg = 0; arg < 12; ++arg) {
            const UINT64 addr = args[arg];
            if (addr < 0x10000) continue;  // 小整数/空指针：不是可指向的地址
            MEMORY_BASIC_INFORMATION m{};
            const std::size_t span = host_readable_span(addr, 64, &m);
            const char tag = static_cast<char>('a' + i);
            if (span == 0) {
                xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 不可读（未提交/守卫页/"
                               "非用户地址），跳过 dump",
                               N, tag, static_cast<unsigned long long>(addr));
                continue;
            }
            unsigned char bytes[64] = {0};
            std::memcpy(bytes, reinterpret_cast<const void*>(addr), span);
            UINT64 first8 = 0;
            if (span >= 8) std::memcpy(&first8, bytes, sizeof(first8));
            const bool module_like = host_is_module_address(first8);
            const unsigned guid_version = span >= 16 ? host_guid_version(bytes) : 0;
            char note[192] = {0};
            if (module_like) {
                std::snprintf(note, sizeof(note),
                              " | 首 8 B=0x%llx 在模块内（疑似 vtable/函数指针）",
                              static_cast<unsigned long long>(first8));
            } else if (guid_version != 0) {
                std::snprintf(note, sizeof(note),
                              " | 前 16 B 像 GUID（版本 %u，疑似 REFIID 参数）", guid_version);
            }
            xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 区域基址=%p 大小=0x%llx "
                           "保护=0x%lx 可读=0x%zx B%s",
                           N, tag, static_cast<unsigned long long>(addr), m.BaseAddress,
                           static_cast<unsigned long long>(m.RegionSize),
                           static_cast<unsigned long>(m.Protect), span, note);
            for (std::size_t off = 0; off < 64 && off < span; off += 16) {
                char hex[3 * 16 + 1] = {0};
                for (std::size_t k = 0; k < 16 && off + k < span; ++k) {
                    std::snprintf(hex + k * 3, 4, "%02x ",
                                  static_cast<unsigned>(bytes[off + k]));
                }
                xbgtasix::logf("[d3d12_xs]     slot=%zu %c+0x%02zx: %s", N, tag, off, hex);
            }
        }
        // 60/62：对每个参数做"按桌面 desc 布局读是否合法"的自检。
        // 通过 = 最可能的 desc 参数；不合格 = 直接给出第一个非法字段的偏移与值。
        if constexpr (N == kHostGraphicsPsoSlot || N == kHostComputePsoSlot) {
            for (int arg = 0; arg < 12; ++arg) {
                const UINT64 addr = args[arg];
                if (addr < 0x10000) continue;
                const PsoShapeResult shape =
                    N == kHostGraphicsPsoSlot
                        ? check_graphics_pso_shape(reinterpret_cast<const void*>(addr))
                        : check_compute_pso_shape(reinterpret_cast<const void*>(addr));
                const char tag = static_cast<char>('a' + i);
                if (shape.shape == PsoShape::kPlausible) {
                    xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 形状自检=通过"
                                   "（按桌面 %s 读全部合法 → 最可能的 desc 参数）",
                                   N, tag, static_cast<unsigned long long>(addr),
                                   N == kHostGraphicsPsoSlot
                                       ? "GRAPHICS_PIPELINE_STATE_DESC"
                                       : "COMPUTE_PIPELINE_STATE_DESC");
                } else if (shape.shape != PsoShape::kNotReadable) {
                    xbgtasix::logf("[d3d12_xs]   slot=%zu %c=0x%llx 形状自检=不合格 "
                                   "原因=%s 字段偏移=+0x%zx 值=0x%llx",
                                   N, tag, static_cast<unsigned long long>(addr),
                                   pso_shape_name(shape.shape), shape.offset,
                                   static_cast<unsigned long long>(shape.value));
                }
            }
        }
    } else if (call_index % 256 == 0) {
        xbgtasix::logf("[d3d12_xs] 主机 PSO 槽 slot=%zu 已调用 %llu 次"
                       "（完整 dump 只打每个槽的前 24 次）",
                       N, static_cast<unsigned long long>(call_index));
    }

    // 唯一的真实创建入口：默认关，形状自检通过才试，且结果只写日志、不返回给调用方。
    if constexpr (N == kHostGraphicsPsoSlot) {
        if (host_pso_translate_requested()) {
            const PsoShapeResult shape =
                check_graphics_pso_shape(reinterpret_cast<const void*>(a));
            if (shape.shape == PsoShape::kPlausible) {
                host_pso_try_create_graphics(self, a);
            } else {
                xbgtasix::logf("[d3d12_xs] slot=60 实验直通跳过：a=0x%llx 形状自检=不合格 "
                               "原因=%s 字段偏移=+0x%zx 值=0x%llx",
                               static_cast<unsigned long long>(a),
                               pso_shape_name(shape.shape), shape.offset,
                               static_cast<unsigned long long>(shape.value));
            }
        }
    }
    return E_NOTIMPL;
}

// The Xbox command-list interface keeps the ordinary D3D12 list methods at
// their observed positions and adds console methods after the desktop list.
// The game reaches slots 131/132 immediately after creation; those methods are
// state/setup hooks on the console and have no desktop equivalent. They are
// deliberately harmless no-ops until their state semantics are established.
struct CommandListProxy;

struct ObservedCommandListDesc {
    UINT type;
    UINT unknown_04;
    UINT node_mask;
    UINT unknown_0c;
};
static_assert(sizeof(ObservedCommandListDesc) == 16);

inline bool is_xbox_command_list_iid(REFIID iid) {
    return iid == kObservedXboxCommandListIid || iid == kObservedXboxCommandList5Iid;
}

inline ULONG WINAPI list_add_ref(CommandListProxy* self);
inline ULONG WINAPI list_release(CommandListProxy* self);
inline HRESULT WINAPI list_query_interface(CommandListProxy* self, REFIID iid, void** out);
inline HRESULT WINAPI list_close(CommandListProxy* self);
inline HRESULT WINAPI list_reset(CommandListProxy* self, ID3D12CommandAllocator* allocator,
                                 ID3D12PipelineState* initial_pso);
inline void WINAPI list_slot_131(CommandListProxy* self, UINT reg, UINT value, UINT flags,
                                 UINT64 address);
inline void WINAPI list_slot_132(CommandListProxy* self, UINT value, UINT flags, UINT unused,
                                 UINT64 address);

// 命令列表的槽位转发：**不用裸汇编**。
// 设备侧同样的写法被证明在 MinGW 下不可靠（t41 崩在 D3D12Core），
// 这里也换成 C 透传。实测崩溃点 d3d12_xs+0x23EB4 就落在这类跳板里
// （forward_list_this<189>）。
// 边界：浮点参数会丢（命令列表方法没有）；超过 9 个参数丢尾部（D3D12 命令列表最多 8 个）。
// PC 的 ID3D12GraphicsCommandList7 只有约 70 个方法；主机的命令列表 vtable 到 600+。
// 把主机高位槽（>= 80）按同号转发 = 读越界后跳到垃圾地址（实测崩在 forward_list_slot<189>）。
// 未建模的高位槽一律记一次并返回 S_OK（命令列表扩展方法多为 void 语义，返回 S_OK 最安全）。
inline void logf_slot_once(std::size_t n, const char* what);
inline bool slot_probe_on();

template <std::size_t N>
HRESULT WINAPI list_extension_stub(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                   uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0) {
    // 主机命令列表的真实方法落在高位槽（实测 131/132/139 都被调用过），
    // 而桌面同号槽不存在 → 现在一律 S_OK 空操作，于是 vkd3d 那边的列表状态永远是空的，
    // 后面它自己再被调用就拿着空状态崩。
    // 要重建这张表，就得先把"槽号 + 调用方 RVA + 参数"采全：每个槽前 3 次都记。
    static std::atomic<unsigned> per_slot[512] = {};
    const unsigned idx = static_cast<unsigned>(N < 512 ? N : 511);
    const unsigned count = per_slot[idx].fetch_add(1, std::memory_order_relaxed);
    if (count < 3) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 命令列表高位槽 %zu（第 %u 次）调用方=+0x%llX "
                       "a1=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx a5=0x%llx -> S_OK(空操作)",
                       N, count + 1, rva, static_cast<unsigned long long>(a1),
                       static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                       static_cast<unsigned long long>(a4), static_cast<unsigned long long>(a5));
    }
    return S_OK;
}

// 每条命令列表最近用过的 16 个槽（环形）。Close 时打出来：
// vkd3d 的 check_end_of_command_list_cleanup 会在 Close 里处理挂起的 clear/copy，
// 那些操作是哪几个槽录进去的，看这个序列最直接。
struct ListSlotRing {
    unsigned short slot[16]{};
    unsigned char head = 0;
    unsigned char count = 0;
    void push(unsigned short n) {
        slot[head] = n;
        head = static_cast<unsigned char>((head + 1) % 16);
        if (count < 16) ++count;
    }
};

struct ListRingEntry {
    void* owner = nullptr;
    ListSlotRing ring;
};

inline ListSlotRing* list_ring_for(void* owner) {
    static ListRingEntry entries[8] = {};
    if (!owner) return &entries[0].ring;
    for (auto& e : entries) {
        if (e.owner == owner) return &e.ring;
    }
    for (auto& e : entries) {
        if (!e.owner) {
            e.owner = owner;
            return &e.ring;
        }
    }
    return &entries[0].ring;   // 超过 8 条列表就复用第 0 条（只影响诊断）
}

inline void record_list_slot(void* owner, unsigned short n) { list_ring_for(owner)->push(n); }

template <std::size_t N>
uintptr_t WINAPI forward_list_slot(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                   uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                   uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                   uintptr_t a9 = 0) {
    auto* proxy = static_cast<CommandListProxy*>(self);
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    if (slot_probe_on()) {
        // 命令列表这边原来没有探针，"游戏到底用哪些槽"只能靠猜。
        // 打开 XBGTASIX_SLOTPROBE=1 后，每个槽首次进过就记一行。
        logf_slot_once(N, "命令列表");
    }
    // 常驻低噪声记录：每个槽前 2 次调用连同**调用方 RVA**一起记。
    // 目的：vkd3d 内部崩溃时，能对着"崩溃前最后几次转发"判断是谁把坏参数带进去的。
    {
        static std::atomic<unsigned> per_slot[256] = {};
        const unsigned idx = static_cast<unsigned>(N < 256 ? N : 255);
        if (per_slot[idx].fetch_add(1, std::memory_order_relaxed) < 2) {
            const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
            HMODULE mod = nullptr;
            unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
                rva = reinterpret_cast<unsigned long long>(caller) -
                      reinterpret_cast<unsigned long long>(mod);
            }
            xbgtasix::logf("[d3d12_xs] 命令列表转发 槽%zu 调用方=+0x%llX a1=0x%llx a2=0x%llx a3=0x%llx",
                           N, rva, static_cast<unsigned long long>(a1),
                           static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3));
        }
    }
    record_list_slot(proxy, static_cast<unsigned short>(N));
    const auto vt = *reinterpret_cast<void***>(static_cast<ID3D12CommandList*>(proxy->pc));
    // 槽位偏移实验：设备那边有"主机槽 = 桌面槽 + 4"的疑点（见 docs/host-vtable-offset.md），
    // 命令列表也可能不同号。这里用 XBGTASIX_LIST_SLOT_DELTA 做单变量对照，
    // 默认 0（同号转发，当前能跑的状态）。
    static const int delta = []() {
        char b[16] = {0};
        const DWORD n = GetEnvironmentVariableA("XBGTASIX_LIST_SLOT_DELTA", b, sizeof(b));
        return n > 0 ? static_cast<int>(std::strtol(b, nullptr, 10)) : 0;
    }();
    const std::size_t idx = delta == 0 ? N : static_cast<std::size_t>(static_cast<long long>(N) + delta);
    return reinterpret_cast<Fn>(vt[idx])(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

struct CommandListProxy {
    const Slot* vtable;
    ID3D12GraphicsCommandList* pc;
    std::atomic<ULONG> refs{1};
};
static_assert(offsetof(CommandListProxy, vtable) == 0 && offsetof(CommandListProxy, pc) == 8);

inline ULONG WINAPI list_add_ref(CommandListProxy* self) {
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline ULONG WINAPI list_release(CommandListProxy* self) {
    const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
        auto* pc = self->pc;
        delete self;
        pc->Release();
    }
    return refs;
}

inline HRESULT WINAPI list_query_interface(CommandListProxy* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (is_xbox_command_list_iid(iid) || iid == __uuidof(IUnknown) ||
        iid == __uuidof(ID3D12Object) || iid == __uuidof(ID3D12DeviceChild) ||
        iid == __uuidof(ID3D12CommandList) || iid == __uuidof(ID3D12GraphicsCommandList)) {
        *out = self;
        list_add_ref(self);
        return S_OK;
    }
    void* native = nullptr;
    const HRESULT hr = self->pc->QueryInterface(iid, &native);
    if (SUCCEEDED(hr) && native) {
        static_cast<IUnknown*>(native)->Release();
        *out = self;
        list_add_ref(self);
        return S_OK;
    }
    return hr;
}

inline HRESULT WINAPI list_close(CommandListProxy* self) {
    {
        // vkd3d 在 Close 里跑 check_end_of_command_list_cleanup，会把挂起的 clear/copy
        // 真正落到命令流；挂起操作是哪几个槽录进去的，看这个序列最直接。
        static int budget = 40;
        if (budget-- > 0 && list_ring_for(self)->count > 0) {
            const ListSlotRing* r = list_ring_for(self);
            char buf[160] = {0};
            int off = 0;
            for (unsigned i = 0; i < r->count && off < 140; ++i) {
                const unsigned idx = (r->head + 16 - r->count + i) % 16;
                off += std::snprintf(buf + off, sizeof(buf) - off, "%u ", r->slot[idx]);
            }
            xbgtasix::logf("[d3d12_xs] 命令列表 Close 前槽序列: %s", buf);
        }
    }
    xbgtasix::logf("[d3d12_xs] Xbox command list Close");
    return self->pc->Close();
}

inline HRESULT WINAPI list_reset(CommandListProxy* self, ID3D12CommandAllocator* allocator,
                                 ID3D12PipelineState* initial_pso) {
    xbgtasix::logf("[d3d12_xs] Xbox command list Reset allocator=%p pso=%p",
                   static_cast<void*>(allocator), static_cast<void*>(initial_pso));
    return self->pc->Reset(allocator, initial_pso);
}

inline void WINAPI list_set_descriptor_heaps(CommandListProxy* self, UINT count,
                                              ID3D12DescriptorHeap* const* heaps) {
    // D3D12 can bind at most one heap of each shader-visible heap type.
    std::array<ID3D12DescriptorHeap*, 2> native{};
    if (count > native.size() || (count != 0 && !heaps)) return;
    for (UINT i = 0; i < count; ++i) native[i] = unwrap_descriptor_heap(heaps[i]);
    self->pc->SetDescriptorHeaps(count, native.data());
}

inline void WINAPI list_slot_131(CommandListProxy*, UINT reg, UINT value, UINT flags,
                                 UINT64 address) {
    xbgtasix::logf("[d3d12_xs] Xbox command list slot 131 reg=0x%x value=0x%x flags=0x%x "
                   "address=0x%llx (no desktop equivalent)", reg, value, flags,
                   static_cast<unsigned long long>(address));
}

inline void WINAPI list_slot_132(CommandListProxy*, UINT value, UINT flags, UINT unused,
                                 UINT64 address) {
    xbgtasix::logf("[d3d12_xs] Xbox command list slot 132 value=0x%x flags=0x%x unused=0x%x "
                   "address=0x%llx (no desktop equivalent)", value, flags, unused,
                   static_cast<unsigned long long>(address));
}

// ---------------------------------------------------------------------------
// 命令列表上"带描述符句柄"的槽（桌面 46..50）：游戏传的是**主机虚拟句柄**，
// 必须先翻译成真实堆句柄，否则 vkd3d 按自己的堆解析会得到空指针。
// 实测崩点：d3d12_command_list_clear_uav_builtin+0x611 `movb $0x1,0x127(%rbx)`，rbx=0。
// 槽号来自生成的 vkd3d_d3d12.h：46 OMSetRenderTargets / 47 ClearDSV / 48 ClearRTV /
// 49 ClearUAVUint / 50 ClearUAVFloat。
// ---------------------------------------------------------------------------
// 槽 15 = CopyBufferRegion。实测 vkd3d 内部崩在
// `d3d12_command_list_CopyBufferRegion+0x64` 的 `mov 0x1a4(%rsi),%edx`（rsi=1），
// 先把这个调用点的参数与调用方记下来：资源指针是桌面对象还是我们给的代理、
// 偏移/大小的量级对不对，只有打出来才知道。
inline void WINAPI list_copy_buffer_region(CommandListProxy* self, ID3D12Resource* dst,
                                           UINT64 dst_offset, ID3D12Resource* src, UINT64 src_offset,
                                           UINT64 num_bytes) {
    static int seen = 0;
    if (seen++ < 16) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] CopyBufferRegion 调用方=+0x%llX dst=%p dstOff=0x%llx src=%p "
                       "srcOff=0x%llx bytes=0x%llx",
                       rva, static_cast<void*>(dst), static_cast<unsigned long long>(dst_offset),
                       static_cast<void*>(src), static_cast<unsigned long long>(src_offset),
                       static_cast<unsigned long long>(num_bytes));
        if (dst) log_object_vt("  ↳ dst 的 vtable", dst);
        if (src) log_object_vt("  ↳ src 的 vtable", src);
    }
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->CopyBufferRegion(dst, dst_offset, src, src_offset, num_bytes);
}

inline void WINAPI list_om_set_render_targets(CommandListProxy* self, UINT count,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                              BOOL single_handle,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    D3D12_CPU_DESCRIPTOR_HANDLE local[8]{};
    const UINT n = count < 8 ? count : 8;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_t{};
    for (UINT i = 0; i < n; ++i) local[i] = translate_cpu(rtvs[i]);
    if (dsv) dsv_t = translate_cpu(*dsv);
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->OMSetRenderTargets(count, n ? local : nullptr, single_handle, dsv ? &dsv_t : nullptr);
}

inline void WINAPI list_clear_dsv(CommandListProxy* self, D3D12_CPU_DESCRIPTOR_HANDLE dsv,
                                  D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT num_rects,
                                  const D3D12_RECT* rects) {
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->ClearDepthStencilView(translate_cpu(dsv), flags, depth, stencil, num_rects, rects);
}

inline void WINAPI list_clear_rtv(CommandListProxy* self, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                                  const FLOAT color[4], UINT num_rects, const D3D12_RECT* rects) {
    static_cast<ID3D12GraphicsCommandList*>(self->pc)->ClearRenderTargetView(translate_cpu(rtv), color,
                                                                           num_rects, rects);
}

inline void WINAPI list_clear_uav_uint(CommandListProxy* self, D3D12_GPU_DESCRIPTOR_HANDLE gpu,
                                       D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource* res,
                                       const UINT values[4], UINT num_rects, const D3D12_RECT* rects) {
    D3D12_GPU_DESCRIPTOR_HANDLE g{};
    g.ptr = translate_gpu(gpu.ptr);
    // 防御：翻译不出真实句柄（游戏给的地址不在我们登记的 arena 里）时**不要**递给 vkd3d——
    // 它会按自己的堆去解析，拿到 null 后在 clear_uav_builtin 里对 0 解引用（当前崩溃点）。
    // 这种情况直接跳过这次 clear（内容本轮不清），并大声记日志，让下一堵墙露出来。
    if (!g.ptr || !cpu.ptr || !res) {
        static int skipped = 0;
        if (skipped++ < 8) {
            xbgtasix::logf("[d3d12_xs] ClearUAVUint 跳过：gpu=0x%llx->0x%llx cpu=%p res=%p（句柄不可翻译）",
                           static_cast<unsigned long long>(gpu.ptr),
                           static_cast<unsigned long long>(g.ptr), reinterpret_cast<void*>(cpu.ptr),
                           static_cast<void*>(res));
        }
        return;
    }
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] ClearUAVUint 句柄翻译 gpu=%p->%p cpu=%p->%p", reinterpret_cast<void*>(gpu.ptr),
                       reinterpret_cast<void*>(g.ptr), reinterpret_cast<void*>(cpu.ptr),
                       reinterpret_cast<void*>(translate_cpu(cpu).ptr));
    }
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->ClearUnorderedAccessViewUint(g, translate_cpu(cpu), res, values, num_rects, rects);
}

inline void WINAPI list_clear_uav_float(CommandListProxy* self, D3D12_GPU_DESCRIPTOR_HANDLE gpu,
                                        D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource* res,
                                        const FLOAT values[4], UINT num_rects, const D3D12_RECT* rects) {
    D3D12_GPU_DESCRIPTOR_HANDLE g{};
    g.ptr = translate_gpu(gpu.ptr);
    static_cast<ID3D12GraphicsCommandList*>(self->pc)
        ->ClearUnorderedAccessViewFloat(g, translate_cpu(cpu), res, values, num_rects, rects);
}

// 主机命令列表 146 = **ID3D12GraphicsCommandList7::Barrier（增强 barrier）**。
// 出处：PORTING.md「当前使用的精确槽位」。以前这条落在"高位槽空操作"里，
// 等于把引擎录进去的 global/texture/buffer barrier group 全部丢掉——
// 资源状态永远不转换，之后 clear/copy 就会撞上空句柄。
inline void WINAPI list_barrier7(CommandListProxy* self, UINT group_count,
                                 const D3D12_BARRIER_GROUP* groups) {
    static int seen = 0;
    if (seen++ < 8) {
        unsigned total = 0;
        if (groups) {
            for (UINT i = 0; i < group_count; ++i) {
                total += groups[i].NumBarriers;
            }
        }
        xbgtasix::logf("[d3d12_xs] 槽146 增强 Barrier 组=%u 条 barrier=%u groups=%p", group_count, total,
                       static_cast<const void*>(groups));
    }
#if defined(__MINGW64_VERSION_MAJOR) || defined(__d3d12_h__)
    auto* l7 = static_cast<ID3D12GraphicsCommandList7*>(self->pc);
    l7->Barrier(group_count, groups);
#else
    (void)self;
#endif
}

inline Slot command_list_slot(std::size_t n) {
    if (n == 0) return reinterpret_cast<Slot>(&list_query_interface);
    if (n == 1) return reinterpret_cast<Slot>(&list_add_ref);
    if (n == 2) return reinterpret_cast<Slot>(&list_release);
    if (n == 9) return reinterpret_cast<Slot>(&list_close);
    if (n == 10) return reinterpret_cast<Slot>(&list_reset);
    if (n == 28) return reinterpret_cast<Slot>(&list_set_descriptor_heaps);
    if (n == 15) return reinterpret_cast<Slot>(&list_copy_buffer_region);
    if (n == 46) return reinterpret_cast<Slot>(&list_om_set_render_targets);
    if (n == 47) return reinterpret_cast<Slot>(&list_clear_dsv);
    if (n == 48) return reinterpret_cast<Slot>(&list_clear_rtv);
    if (n == 49) return reinterpret_cast<Slot>(&list_clear_uav_uint);
    if (n == 50) return reinterpret_cast<Slot>(&list_clear_uav_float);
    if (n == 146) return reinterpret_cast<Slot>(&list_barrier7);
    if (n == 131) return reinterpret_cast<Slot>(&list_slot_131);
    if (n == 132) return reinterpret_cast<Slot>(&list_slot_132);
    return nullptr;
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_command_list_vtable(std::index_sequence<N...>) {
    // 高位槽不转发（PC vtable 没有），低位按 C 透传
    std::array<Slot, sizeof...(N)> v{
        ((N < 80) ? reinterpret_cast<Slot>(&forward_list_slot<N>)
                  : reinterpret_cast<Slot>(&list_extension_stub<N>))...};
    ((v[N] = command_list_slot(N) ? command_list_slot(N) : v[N]), ...);
    return v;
}

inline const std::array<Slot, kCommandListSlots>& command_list_vtable() {
    static const auto vtable = make_command_list_vtable(
        std::make_index_sequence<kCommandListSlots>{});
    return vtable;
}

inline void* wrap_command_list(ID3D12GraphicsCommandList* owned_pc_ref) {
    auto* proxy = new (std::nothrow) CommandListProxy{command_list_vtable().data(), owned_pc_ref};
    if (!proxy) owned_pc_ref->Release();
    return proxy;
}

inline bool is_command_list_proxy(ID3D12CommandList* list) {
    if (!list) return false;
    const Slot* vtable = nullptr;
    std::memcpy(&vtable, list, sizeof(vtable));
    return vtable == command_list_vtable().data();
}

inline ID3D12CommandList* unwrap_command_list(ID3D12CommandList* list) {
    if (!is_command_list_proxy(list)) return list;
    auto* proxy = reinterpret_cast<CommandListProxy*>(list);
    return static_cast<ID3D12CommandList*>(proxy->pc);
}

inline constexpr std::size_t kCommandQueueSlots = 64;
struct CommandQueueProxy;

inline ULONG WINAPI queue_add_ref(CommandQueueProxy* self);
inline ULONG WINAPI queue_release(CommandQueueProxy* self);
inline HRESULT WINAPI queue_query_interface(CommandQueueProxy* self, REFIID iid, void** out);
inline void WINAPI queue_execute(CommandQueueProxy* self, UINT count,
                                 ID3D12CommandList* const* lists);

struct CommandQueueProxy {
    const Slot* vtable;
    ID3D12CommandQueue* pc;
    std::atomic<ULONG> refs{1};
    std::mutex present_mutex{};
    std::unique_ptr<PresentState> presentation{};
};
static_assert(offsetof(CommandQueueProxy, vtable) == 0);

// 队列槽 35：`FrameSubmissionQueue_Consume`（game+0x2481E90）会调它。
// 桌面队列的方法只到 ~24，35 号越界 → 必须记录调用方与参数才能判断这到底是谁的方法。
template <std::size_t N>
uintptr_t WINAPI forward_queue_slot(CommandQueueProxy* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                     uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                     uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                     uintptr_t a9 = 0) {
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const Slot* pc_vtable;
    std::memcpy(&pc_vtable, self->pc, sizeof(pc_vtable));
    return reinterpret_cast<Fn>(pc_vtable[N])(self->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

inline ULONG WINAPI queue_add_ref(CommandQueueProxy* self) {
    return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline ULONG WINAPI queue_release(CommandQueueProxy* self) {
    const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (refs == 0) {
        auto* pc = self->pc;
        delete self;
        pc->Release();
    }
    return refs;
}

inline HRESULT WINAPI queue_query_interface(CommandQueueProxy* self, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Object) ||
        iid == __uuidof(ID3D12DeviceChild) || iid == __uuidof(ID3D12CommandQueue)) {
        *out = self;
        queue_add_ref(self);
        return S_OK;
    }
    void* native = nullptr;
    const HRESULT hr = self->pc->QueryInterface(iid, &native);
    if (SUCCEEDED(hr) && native) {
        static_cast<IUnknown*>(native)->Release();
        *out = self;
        queue_add_ref(self);
        return S_OK;
    }
    return hr;
}

inline void WINAPI queue_execute(CommandQueueProxy* self, UINT count,
                                 ID3D12CommandList* const* lists) {
    if (!lists && count != 0) return;
    std::array<ID3D12CommandList*, 64> local{};
    std::unique_ptr<ID3D12CommandList*[]> heap;
    ID3D12CommandList** native_lists = local.data();
    if (count > local.size()) {
        heap.reset(new (std::nothrow) ID3D12CommandList*[count]);
        if (!heap) return;
        native_lists = heap.get();
    }
    for (UINT i = 0; i < count; ++i) native_lists[i] = unwrap_command_list(lists[i]);
    xbgtasix::logf("[d3d12_xs] Xbox command queue ExecuteCommandLists count=%u", count);
    self->pc->ExecuteCommandLists(count, native_lists);
}

inline HRESULT present_one_plane(CommandQueueProxy* self, UINT plane_count,
                                 const void* planes, const void* params) {
    if (params || plane_count > 1) return E_NOTIMPL;
    std::lock_guard lock(self->present_mutex);
    if (plane_count == 0) {
        self->presentation.reset();
        return S_OK;
    }
    if (!planes) return E_INVALIDARG;
    PresentPlaneHeader plane{};
    std::memcpy(&plane, planes, sizeof(plane));
    if (plane.resource_count > 1) return E_NOTIMPL;
    if (plane.resource_count == 0 || !plane.resources || !*plane.resources) return E_INVALIDARG;
    if (self->pc->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_NOTIMPL;

    auto* source = *plane.resources;
    const auto desc = source->GetDesc();
    if (!supported_present_texture(desc)) return E_NOTIMPL;
    PresentCom<ID3D12Device> queue_device;
    HRESULT hr = self->pc->GetDevice(IID_PPV_ARGS(queue_device.out()));
    if (FAILED(hr)) return hr;
    PresentCom<ID3D12Device> source_device;
    hr = source->GetDevice(IID_PPV_ARGS(source_device.out()));
    if (FAILED(hr)) return hr;
    if (source_device.get() != queue_device.get()) return E_INVALIDARG;

    if (!self->presentation) {
        std::unique_ptr<PresentState> candidate(new (std::nothrow) PresentState);
        if (!candidate) return E_OUTOFMEMORY;
        hr = candidate->initialize(self->pc, queue_device.get(), desc);
        if (FAILED(hr)) return hr;
        self->presentation = std::move(candidate);
    }
    return self->presentation->present(self->pc, source, desc);
}

inline HRESULT WINAPI queue_present_x(CommandQueueProxy* self, UINT plane_count,
                                      const void* planes, const void* params) {
    // 先把"谁调的、原始参数"记下来，再进 present_one_plane ——
    // 否则内部一崩，就没有任何线索了（上一次就是这么丢的）。
    {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) -
                  reinterpret_cast<unsigned long long>(mod);
        }
        static std::atomic<int> budget{8};
        if (budget.fetch_sub(1) > 0) {
            xbgtasix::logf("[d3d12_xs] 队列槽30 PresentX 调用方=+0x%llX planes=%u ptr=%p params=%p",
                           rva, plane_count, planes, params);
        }
    }
    const HRESULT hr = present_one_plane(self, plane_count, planes, params);
    static std::atomic<unsigned> calls{0};
    const unsigned call = calls.fetch_add(1, std::memory_order_relaxed);
    if (call < 8)
        xbgtasix::logf("[d3d12_xs] queue slot 30 PresentX planes=%u params=%p hr=0x%08lx",
                       plane_count, params, static_cast<unsigned long>(hr));
    return hr;
}

inline uintptr_t WINAPI queue_slot35_probe(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                            uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0) {
    static int seen = 0;
    if (seen++ < 8) {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        unsigned long long rva = reinterpret_cast<unsigned long long>(caller);
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            rva = reinterpret_cast<unsigned long long>(caller) - reinterpret_cast<unsigned long long>(mod);
        }
        xbgtasix::logf("[d3d12_xs] 队列槽35 调用方=+0x%llX self=%p a1=0x%llx a2=0x%llx a3=0x%llx "
                       "a4=0x%llx -> S_OK(探针)",
                       rva, self, static_cast<unsigned long long>(a1),
                       static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                       static_cast<unsigned long long>(a4));
    }
    return S_OK;
}

inline Slot command_queue_slot(std::size_t n) {
    if (n == 0) return reinterpret_cast<Slot>(&queue_query_interface);
    if (n == 1) return reinterpret_cast<Slot>(&queue_add_ref);
    if (n == 2) return reinterpret_cast<Slot>(&queue_release);
    if (n == 10) return reinterpret_cast<Slot>(&queue_execute);
    if (n == 30) return reinterpret_cast<Slot>(&queue_present_x);
    if (n == 35) {
        // 实测：FrameSubmissionQueue_Consume 对某个对象调 35 号槽；先记一次现场。
        return reinterpret_cast<Slot>(&queue_slot35_probe);
    }
    return nullptr;
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_command_queue_vtable(std::index_sequence<N...>) {
    std::array<Slot, sizeof...(N)> v{reinterpret_cast<Slot>(&forward_queue_slot<N>)...};
    ((v[N] = command_queue_slot(N) ? command_queue_slot(N) : v[N]), ...);
    return v;
}

inline const std::array<Slot, kCommandQueueSlots>& command_queue_vtable() {
    static const auto vtable = make_command_queue_vtable(
        std::make_index_sequence<kCommandQueueSlots>{});
    return vtable;
}

inline void* wrap_command_queue(ID3D12CommandQueue* owned_pc_ref) {
    auto* proxy = new (std::nothrow) CommandQueueProxy{command_queue_vtable().data(), owned_pc_ref};
    if (!proxy) owned_pc_ref->Release();
    return proxy;
}

inline HRESULT WINAPI create_command_list_x(DeviceProxy* self, const void* desc,
    ID3D12CommandAllocator* allocator, ID3D12PipelineState* initial_pso,
    const GUID* iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc || !allocator || !iid) return E_INVALIDARG;
    ObservedCommandListDesc args{};
    std::memcpy(&args, desc, sizeof(args));
    const bool xbox_list = is_xbox_command_list_iid(*iid);
    const bool desktop_list = *iid == __uuidof(ID3D12GraphicsCommandList);
    if (!xbox_list && !desktop_list) {
        xbgtasix::logf("[d3d12_xs] Xbox slot 73 -> unrecognized command-list IID (E_NOINTERFACE)");
        return E_NOINTERFACE;
    }
    xbgtasix::logf("[d3d12_xs] Xbox slot 73 CreateCommandListX desc=%08x/%08x/%08x/%08x "
                   "initialPSO=%s requestedABI=%s", args.type, args.unknown_04, args.node_mask,
                   args.unknown_0c, initial_pso ? "present" : "null", xbox_list ? "Xbox" : "desktop");
    if ((args.type != D3D12_COMMAND_LIST_TYPE_DIRECT &&
         args.type != D3D12_COMMAND_LIST_TYPE_COMPUTE &&
         args.type != D3D12_COMMAND_LIST_TYPE_COPY) || args.node_mask == 0) {
        return E_INVALIDARG;
    }
    if (args.unknown_04 != 2 || args.unknown_0c != 0) {
        xbgtasix::logf("[d3d12_xs] Xbox slot 73 preserving unmodeled descriptor words "
                       "word1=0x%x word3=0x%x", args.unknown_04, args.unknown_0c);
    }
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    const UINT pc_node_mask = pc->GetNodeCount() == 1 ? 0 : args.node_mask;
    void* pc_list = nullptr;
    const HRESULT hr = pc->CreateCommandList(pc_node_mask,
        static_cast<D3D12_COMMAND_LIST_TYPE>(args.type), allocator, initial_pso,
        __uuidof(ID3D12GraphicsCommandList), &pc_list);
    xbgtasix::logf("[d3d12_xs] Xbox slot 73 -> desktop CreateCommandList nodeMask=0x%x->0x%x "
                   "hr=0x%08lx", args.node_mask, pc_node_mask,
                   static_cast<unsigned long>(hr));
    if (FAILED(hr) || !pc_list) return FAILED(hr) ? hr : E_FAIL;
    *out = wrap_command_list(static_cast<ID3D12GraphicsCommandList*>(pc_list));
    return *out ? hr : E_OUTOFMEMORY;
}

// Slots whose ABI is shared pass through to the real device. A tail jump means
// we replace only "this" and preserve all other registers, stack arguments and
// return values. These leaf thunks have no stack frame or generated code pages.
// A slot with a differing signature must get its own adapter instead.
// 槽位转发：**不用裸汇编**。
//
// 原来这里是 `__attribute__((naked))` 的 asm 跳板（改 this 后 jmp pc->vtable[N]），
// 实测它在真实调用下会崩（t41 在 D3D12Core 内 AV），而同样语义的 C 版本正常。
// 原因大概是内联汇编在 MinGW 下与 SEH/unwind 或寄存器分配冲突；不值得深究，
// 直接换成"固定参数个数的 C 透传"：x64 下 this 走 rcx，前 4 个整数参数走
// rcx/rdx/r8/r9，其余在栈上 —— C 函数按同样规则收下再原样传出去即可。
// 已知边界：浮点参数会丢（设备方法基本没有）；参数超过 9 个会丢尾部（D3D12 里没有）。
inline void* wrap_host_object(IUnknown* pc, const char* kind);   // 定义在下方

// 主机槽 36 = CreateFence（桌面 32）。文档 docs/host-vtable-offset.md 里它是九个
// 交叉验证点之一；我们一直"同号转发"，于是被当成桌面 SetStablePowerState 调用，
// 游戏拿到的是**裸 fence 对象**（vtable 只有 9 项）。实测崩溃链起点
// `game+0x2482689 call *0x118(%rax)`（槽 35）就是在这种短 vtable 上越界取函数指针，
// 一路跳进 vkd3d 的 CopyBufferRegion 那片代码后崩。
// 这里按桌面签名真实现，并包一层 16 槽主机代理。
inline HRESULT WINAPI create_fence_x(DeviceProxy* self, UINT64 initial_value, UINT flags,
                                     const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    ID3D12Fence* fence = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateFence(
        initial_value, static_cast<D3D12_FENCE_FLAGS>(flags), __uuidof(ID3D12Fence),
        reinterpret_cast<void**>(&fence));
    if (FAILED(hr) || !fence) return hr;
    *ppv = wrap_host_object(fence, "Fence");
    fence->Release();
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] 槽36 CreateFence initial=0x%llx flags=0x%x -> 主机代理 %p",
                       static_cast<unsigned long long>(initial_value), flags, *ppv);
    }
    return S_OK;
}

inline void* wrap_host_object(IUnknown* pc, const char* kind);   // 定义在下方

// 命令分配器（ID3D12CommandAllocator）的裸对象会被游戏按主机布局访问槽 9 → 读到 0。
// 已用符号表钉死：崩在 `call *0x48(%rax)` 的对象，其 vtable = d3d12core.dll 的
// .data+0x4560 = **d3d12_command_allocator_vtbl**（9 项）。
// 主机槽号与桌面槽号并不一致（把主机槽 5 当桌面 CreateCommandAllocator 接会退到 2933 行），
// 所以这里不认槽号，只认**产物的 vtable**：转发回来后扫候选出参，谁是这个类型就换成主机代理。
inline void* d3d12core_base_cached() {
    static void* base = []() {
        HMODULE m = GetModuleHandleW(L"d3d12core.dll");
        return reinterpret_cast<void*>(m);
    }();
    return base;
}

inline bool ptr_is_writable(const void* p) {
    MEMORY_BASIC_INFORMATION m{};
    if (!p || VirtualQuery(p, &m, sizeof(m)) != sizeof(m)) return false;
    if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
    return m.Protect != PAGE_READONLY;
}

inline void wrap_allocator_out_params(uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
    void* base = d3d12core_base_cached();
    if (!base) return;
    const auto target = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(base) + 0x5B0560);
    const uintptr_t cands[4] = {a2, a3, a4, a5};
    for (uintptr_t v : cands) {
        if (v < 0x10000 || v > 0x7FFFFFFFFFFFULL) continue;
        if (!ptr_is_writable(reinterpret_cast<void*>(v))) continue;
        void* obj = *reinterpret_cast<void**>(v);
        if (!obj) continue;
        MEMORY_BASIC_INFORMATION m{};
        if (VirtualQuery(obj, &m, sizeof(m)) != sizeof(m) || m.State != MEM_COMMIT) continue;
        if (!ptr_is_writable(obj)) continue;
        if (*reinterpret_cast<void**>(obj) != target) continue;
        void* wrapped = wrap_host_object(static_cast<IUnknown*>(obj), "CommandAllocator");
        if (!wrapped) continue;
        *reinterpret_cast<void**>(v) = wrapped;
        static int seen = 0;
        if (seen++ < 8) {
            xbgtasix::logf("[d3d12_xs] 命令分配器裸对象 %p -> 主机代理 %p（按 vtable 识别，不认槽号）",
                           obj, wrapped);
        }
    }
}

template <std::size_t N>
uintptr_t WINAPI forward_slot(void* self, uintptr_t a1 = 0, uintptr_t a2 = 0, uintptr_t a3 = 0,
                              uintptr_t a4 = 0, uintptr_t a5 = 0, uintptr_t a6 = 0,
                              uintptr_t a7 = 0, uintptr_t a8 = 0, uintptr_t a9 = 0) {
    auto* proxy = static_cast<DeviceProxy*>(self);
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const auto pc_vtable = *reinterpret_cast<void***>(proxy->pc);
    // ⚠️ 未定论的开放问题：静态反汇编显示"主机槽 = 桌面槽 + 4"（9 个点交叉验证：
    // 8=CreateCommandQueue/PC4、14=CreateDescriptorHeap/PC10、15=IncrementSize/PC11、
    // 19=UAV/PC15、20=RTV/PC16、21=DSV/PC17、25=AllocInfo/PC21、26=CustomHeap/PC22、
    // 36=CreateFence/PC32），但**实测按 -4 转发会让设备在更早处被移除**（0x887a0005），
    // 而同号转发能推进到 game+0x247AF2D。两者矛盾，暂按同号（能跑通的状态），
    // 待逐槽用 call-site RVA + 参数断言确认后再改。见 docs/host-vtable-offset.md。
    //
    // 2026-12-02 更新：第三方静态解剖（docs/analysis-crosscheck.md）给出了完整命名表，
    // 7=GetNodeCount/PC3、9=CreateCommandAllocator/PC5、15=IncrementSize/PC11、
    // 17=CBV/PC13、18=SRV/PC14、20=RTV/PC16、21=DSV/PC17、24=CopyDescriptorsSimple/PC20、
    // 25=AllocInfo/PC21、26=CustomHeapProperties/PC22、27=CommittedResource/PC23、
    // 36=Fence/PC32、39=QueryHeap/PC35、41=Signature/PC37 —— 全部 +4，规则确认。
    // 但早先"整体 -4"实测会让设备被移除，所以做成单变量开关，默认 0 保持基线。
    static const int dev_delta = []() {
        char b[16] = {0};
        const DWORD n = GetEnvironmentVariableA("XBGTASIX_DEV_SLOT_DELTA", b, sizeof(b));
        return n > 0 ? static_cast<int>(std::strtol(b, nullptr, 10)) : 0;
    }();
    const std::size_t pc_index =
        dev_delta == 0 ? N
                       : static_cast<std::size_t>(static_cast<long long>(N) + dev_delta);
    auto fn = reinterpret_cast<Fn>(pc_vtable[pc_index]);
    const uintptr_t ret = fn(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
    // 实验记录（别再踩）：把命令分配器换成代理会让启动直接死在 236 行
    // （game+0x2478B7B int3）——因为游戏随后把分配器交回 CreateCommandList/Reset，
    // 而 vkd3d 认的是它自己的对象，拿到代理就炸。要包代理必须先确认 vkd3d 不按类型强转。
    // if (getenv("XBGTASIX_WRAP_ALLOC")) wrap_allocator_out_params(a2, a3, a4, a5);
    return ret;
}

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
            xbgtasix::logf("[d3d12_xs] %s 槽 %zu 首次被调用", what, n);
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
        xbgtasix::logf("[d3d12_xs] 槽位探针 slot=%zu", n);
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

// 建视图 / 拷贝描述符：把游戏传进来的 arena 句柄翻译成 PC 堆里的真实地址。
//
// **注意：这些函数目前没有绑到任何槽位。**
// 原因是主机设备 vtable 的方法顺序与 PC 头文件不同（实测主机 14 = CreateDescriptorHeap、
// 48 = CreateCommandQueueX、73 = 命令列表创建），按 PC 索引硬套会把 A 方法当 B 方法调。
// 待用 XBGTASIX_SLOTPROBE=1 在真机上逐个确认主机槽位后再绑定。
// 实测：不翻译的话游戏一建视图就崩在 D3D12Core（AV）。
inline void log_view_handle(const char* what, D3D12_CPU_DESCRIPTOR_HANDLE given,
                            D3D12_CPU_DESCRIPTOR_HANDLE mapped) {
    static std::atomic<int> budget{40};
    if (budget.fetch_sub(1) > 0) {
        xbgtasix::logf("[d3d12_xs] 视图创建诊断 %s: 传入=%p 翻译后=%p", what,
                       reinterpret_cast<void*>(given.ptr), reinterpret_cast<void*>(mapped.ptr));
    }
}

inline void WINAPI create_cbv(DeviceProxy* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    const auto mapped = translate_cpu(h);
    log_view_handle("CBV", h, mapped);
    pc->CreateConstantBufferView(d, mapped);
}
inline void WINAPI create_srv(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_SHADER_RESOURCE_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("SRV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateShaderResourceView(r, d, mapped);
}
inline void WINAPI create_uav(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_UNORDERED_ACCESS_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("UAV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateUnorderedAccessView(r, nullptr, d, mapped);
}
// ---------------------------------------------------------------------------
// 按第三方解剖表补齐的标准槽（docs/analysis-crosscheck.md §1）：
//   7  GetNodeCount          -> 桌面 3
//   20 CreateRenderTargetView-> 桌面 16（句柄翻译）
//   21 CreateDepthStencilView-> 桌面 17（句柄翻译）
//   24 CopyDescriptorsSimple -> 桌面 20（两端句柄都要翻译）
//   39 CreateQueryHeap       -> 桌面 35
// 以前这些是"同号转发"，等于把 RTV 当 CopyDescriptorsSimple、把 DSV 当 AllocInfo 调，
// 描述符写进错误位置、堆对象被当成资源——这是描述符体系对不上的直接原因之一。
// ---------------------------------------------------------------------------
inline UINT WINAPI get_node_count_x(DeviceProxy* self) {
    return static_cast<ID3D12Device*>(self->pc)->GetNodeCount();
}

inline void WINAPI copy_descriptors_simple_x(DeviceProxy* self, UINT count,
                                             D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                             D3D12_CPU_DESCRIPTOR_HANDLE src,
                                             UINT heap_type) {
    // 参数顺序取自调用点 0x4ECC87E（edx=1, r8=目标, r9=源, stack=类型）；
    // 桌面签名是 CopyDescriptorsSimple(count, dst, src, type)。
    const auto d = translate_cpu(dst);
    const auto s = translate_cpu(src);
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] 槽24 CopyDescriptorsSimple count=%u dst=%p->%p src=%p->%p type=%u",
                       count, reinterpret_cast<void*>(dst.ptr), reinterpret_cast<void*>(d.ptr),
                       reinterpret_cast<void*>(src.ptr), reinterpret_cast<void*>(s.ptr), heap_type);
    }
    static_cast<ID3D12Device*>(self->pc)->CopyDescriptorsSimple(
        count, d, s, static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(heap_type));
}

inline HRESULT WINAPI create_query_heap_x(DeviceProxy* self, const D3D12_QUERY_HEAP_DESC* desc,
                                          const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12QueryHeap* heap = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateQueryHeap(
        desc, __uuidof(ID3D12QueryHeap), reinterpret_cast<void**>(&heap));
    if (FAILED(hr) || !heap) return hr;
    *out = heap;
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] 槽39 CreateQueryHeap type=%d count=%u -> %p",
                       desc ? static_cast<int>(desc->Type) : -1, desc ? desc->Count : 0,
                       static_cast<void*>(heap));
    }
    return S_OK;
}

inline void WINAPI create_rtv(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_RENDER_TARGET_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("RTV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateRenderTargetView(r, d, mapped);
}
inline void WINAPI create_dsv(DeviceProxy* self, ID3D12Resource* r,
                              const D3D12_DEPTH_STENCIL_VIEW_DESC* d,
                              D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("DSV", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateDepthStencilView(r, d, mapped);
}
inline void WINAPI create_sampler(DeviceProxy* self, const D3D12_SAMPLER_DESC* d,
                                  D3D12_CPU_DESCRIPTOR_HANDLE h) {
    const auto mapped = translate_cpu(h);
    log_view_handle("Sampler", h, mapped);
    static_cast<ID3D12Device*>(self->pc)->CreateSampler(d, mapped);
}
inline void WINAPI copy_descriptors_simple(DeviceProxy* self,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dst, UINT dst_range,
                                           D3D12_CPU_DESCRIPTOR_HANDLE src, UINT src_range,
                                           UINT count) {
    static_cast<ID3D12Device*>(self->pc)->CopyDescriptorsSimple(
        count, translate_cpu(dst), translate_cpu(src),
        static_cast<D3D12_DESCRIPTOR_HEAP_TYPE>(dst_range));
}

// 主机槽位 19 = CreateUnorderedAccessView（五参：(this, pResource, pCounter, pDesc, Dest)）。
// 证据来自崩溃点 game+0x1647616 前的调用序列：
//     mov (%rcx),%rax ; mov %r8,0x20(%rsp) ; xor %r8d,%r8d ; call *0x98(%rax)
// 即 pCounter 被显式清零、目标句柄走第 5 个参数位（栈上）。
inline HRESULT WINAPI create_uav_x(DeviceProxy* self, ID3D12Resource* resource,
                                   ID3D12Resource* counter,
                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    const auto mapped = translate_cpu(dest);
    static std::atomic<int> budget{20};
    if (budget.fetch_sub(1) > 0) {
        xbgtasix::logf("[d3d12_xs] 槽19 CreateUnorderedAccessView res=%p counter=%p desc=%p "
                       "dest=%p -> %p", static_cast<void*>(resource), static_cast<void*>(counter),
                       static_cast<const void*>(desc), reinterpret_cast<void*>(dest.ptr),
                       reinterpret_cast<void*>(mapped.ptr));
    }
    static_cast<ID3D12Device*>(self->pc)->CreateUnorderedAccessView(resource, counter, desc, mapped);
    return S_OK;
}

// 主机槽位 133：**用已有虚拟地址创建 D3D12 资源**。
//
// 调用点证据（GPT 给的 game+0x1E8684C，vtable+0x428 = 槽 133）：
//   RCX = 设备 this
//   RDX = 已映射区间的起始地址
//   R8  = 栈上构造的资源描述
//   R9D = 0xFFFFFFFF
//   [rsp+0x20] = 0
//   [rsp+0x28] = IID_ID3D12Resource
//   [rsp+0x30] = 输出指针（成功后游戏存到 game+0x75DF108）
//
// 注意：0xFFFFFFFF **不是**资源状态，绝不能直接当 D3D12_RESOURCE_STATES 传给桌面。
// 这里统一用 COMMON。
//
// 实现策略（由保真到降级）：
//   1) `OpenExistingHeapFromAddress(基址)` → 在它上面 CreatePlacedResource(offset=0)：
//      资源与游戏那片内存**真正共享**，语义最接近主机
//   2) 退化为 committed buffer（只验证对象 ABI，数据不共享，会记一条警告）
inline HRESULT WINAPI create_resource_from_address_x(DeviceProxy* self, void* base_addr,
                                                     const D3D12_RESOURCE_DESC* desc, UINT a4,
                                                     UINT a5, REFIID riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    xbgtasix::logf("[d3d12_xs] 槽133 用地址建资源 base=%p desc=%p a4=0x%x a5=0x%x riid=%p",
                   base_addr, static_cast<const void*>(desc), a4, a5,
                   static_cast<const void*>(&riid));
    if (!desc) return E_INVALIDARG;
    auto* pc = static_cast<ID3D12Device*>(self->pc);
    xbgtasix::logf("[d3d12_xs] 槽133 desc: dim=%d align=0x%llx w=%llu h=%u fmt=%d flags=0x%x",
                   static_cast<int>(desc->Dimension),
                   static_cast<unsigned long long>(desc->Alignment),
                   static_cast<unsigned long long>(desc->Width), desc->Height,
                   static_cast<int>(desc->Format), static_cast<unsigned>(desc->Flags));

    // 主机资源标志里含 PC 不认的位（实测 flags=0x20004，其中 0x20000 就是主机专属，
    // 桌面 D3D12 直接 E_INVALIDARG）。只保留标准位（低 6 位）再往下走。
    constexpr D3D12_RESOURCE_FLAGS kPcResourceFlagMask =
        static_cast<D3D12_RESOURCE_FLAGS>(0x3F);
    D3D12_RESOURCE_DESC pc_desc = *desc;
    const auto original_flags = pc_desc.Flags;
    pc_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(pc_desc.Flags & kPcResourceFlagMask);
    if (original_flags != pc_desc.Flags) {
        xbgtasix::logf("[d3d12_xs] 槽133 剥离主机资源标志 0x%x -> 0x%x",
                       static_cast<unsigned>(original_flags), static_cast<unsigned>(pc_desc.Flags));
    }

    // 归一化：主机 desc 里带着桌面不认的字段（Layout 只有 0..3、mips/depth/samples 不能是 0），
    // 实测槽 133 直接返回 E_INVALIDARG(0x80070057) 就是这些字段。与槽 25/127 用同一套规则。
    if (static_cast<unsigned>(pc_desc.Layout) > 3u) {
        pc_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    }
    if (pc_desc.MipLevels == 0) pc_desc.MipLevels = 1;
    if (pc_desc.DepthOrArraySize == 0) pc_desc.DepthOrArraySize = 1;
    if (pc_desc.SampleDesc.Count == 0) pc_desc.SampleDesc.Count = 1;
    if (pc_desc.Width == 0) pc_desc.Width = 1;
    if (pc_desc.Height == 0) pc_desc.Height = 1;

    // 1) 首选：把这片内存当成"已存在的堆"，在上面放资源（真正共享数据）
    ID3D12Device3* dev3 = nullptr;
    if (SUCCEEDED(pc->QueryInterface(IID_PPV_ARGS(&dev3))) && dev3) {
        ID3D12Heap* heap = nullptr;
        const HRESULT hr_heap = dev3->OpenExistingHeapFromAddress(base_addr, IID_PPV_ARGS(&heap));
        if (SUCCEEDED(hr_heap) && heap) {
            const HRESULT hr = catch_deep("槽133 CreatePlacedResource", [&] {
                return pc->CreatePlacedResource(heap, 0, &pc_desc, D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, riid, out);
            });
            heap->Release();
            xbgtasix::logf("[d3d12_xs] 槽133 -> placed resource hr=0x%08lx out=%p（与标题内存共享）",
                           static_cast<unsigned long>(hr), out ? *out : nullptr);
            // 注意：dev3 只在函数末尾释放一次。这里若再 Release 会二次释放（GPT 指出的 bug）。
            if (SUCCEEDED(hr)) {
                dev3->Release();
                return hr;
            }
            // 兜底：placed 失败就建 committed resource。数据不再与标题内存共享（会是一块
            // 独立显存），但**初始化能继续往下走**——比让整个 System Init 挂掉要好。
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                hp.CreationNodeMask = 1;
                hp.VisibleNodeMask = 1;
                ID3D12Resource* fallback = nullptr;
                const HRESULT hr2 = pc->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &pc_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    __uuidof(ID3D12Resource), reinterpret_cast<void**>(&fallback));
                if (SUCCEEDED(hr2) && fallback) {
                    static int fb = 0;
                    if (fb++ < 8) {
                        xbgtasix::logf("[d3d12_xs] 槽133 placed 失败(0x%08lx) -> 兜底 committed %p",
                                       static_cast<unsigned long>(hr), static_cast<void*>(fallback));
                    }
                    *out = fallback;
                    dev3->Release();
                    return S_OK;
                }
                xbgtasix::logf("[d3d12_xs] 槽133 兜底也失败 hr=0x%08lx",
                               static_cast<unsigned long>(hr2));
            }
        } else {
            xbgtasix::logf("[d3d12_xs] 槽133 OpenExistingHeapFromAddress 失败 hr=0x%08lx"
                           "（该地址不是已提交的私有分配？）",
                           static_cast<unsigned long>(hr_heap));
        }
        dev3->Release();
    }

    // 2) 降级：committed buffer —— 只能验证对象 ABI，数据不共享
    D3D12_RESOURCE_DESC buffer_desc = pc_desc;
    if (buffer_desc.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN)
        buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    const HRESULT hr = catch_deep("槽133 CreateCommittedResource", [&] {
        return pc->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr, riid, out);
    });
    xbgtasix::logf("[d3d12_xs] 槽133 -> committed 降级 hr=0x%08lx out=%p"
                   "（**数据不与标题内存共享**，仅验证对象 ABI）",
                   static_cast<unsigned long>(hr), out ? *out : nullptr);
    return hr;
}

// 主机槽位 127 = 用**已观测参数**对照出来的 CreateCommittedResource3
// （ID3D12Device10，10 个参数）。证据来自调用点 game+0x193E1B4：
//     RDX = {1,0,0,1,1}      -> D3D12_HEAP_PROPERTIES(DEFAULT)
//     R8D = 8                -> D3D12_HEAP_FLAG_ALLOW_DISPLAY
//     R9  = 资源描述指针      -> 按 D3D12_RESOURCE_DESC1 解读
//     [rsp+0x20] = 3         -> D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS
//     [rsp+0x28..0x40]       -> clear value / 空 protected session / 0 个 castable 格式
//     [rsp+0x48]/[0x50]      -> IID_ID3D12Resource / 输出指针
//
// MinGW 头文件没有 ID3D12Device10，但有 ID3D12Device8::CreateCommittedResource2
// （签名少 NumCastableFormats/pCastableFormats 两项，而我们观测到的正是 0 和空指针），
// 所以降级用它，语义等价。
// ---------------------------------------------------------------------------
// ★ 主机（XS）设备槽位的权威表：来自 game_scarlett_master.exe 的静态分析
//   （移植说明 PORTING.md「当前使用的精确槽位」）：
//     14 CreateDescriptorHeap / 15 GetDescriptorHandleIncrementSize /
//     17 CreateConstantBufferView / 27 CreateCommittedResource /
//     36 CreateFence / 38 GetCopyableFootprints
//   我们过去对 17/27/38 是**同号转发**，等于把 CBV 当 DSV、把 CreateCommittedResource
//   当 CreateSharedHandle、把 GetCopyableFootprints 当 GetResourceTiling 调用——
//   资源创建与足迹计算全错，这也是后面 vkd3d 内部拿到空资源的根源之一。
// ---------------------------------------------------------------------------
inline HRESULT WINAPI host_create_committed_resource(DeviceProxy* self,
                                                     const D3D12_HEAP_PROPERTIES* heap_props,
                                                     D3D12_HEAP_FLAGS heap_flags,
                                                     const D3D12_RESOURCE_DESC* desc,
                                                     D3D12_RESOURCE_STATES initial_state,
                                                     const D3D12_CLEAR_VALUE* clear_value,
                                                     const GUID* riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    ID3D12Resource* res = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateCommittedResource(
        heap_props, heap_flags, desc, initial_state, clear_value, __uuidof(ID3D12Resource),
        reinterpret_cast<void**>(&res));
    if (FAILED(hr) || !res) {
        static int fails = 0;
        if (fails++ < 8) {
            xbgtasix::logf("[d3d12_xs] 主机槽27 CreateCommittedResource 失败 hr=0x%08lx "
                           "dim=%d w=%llu h=%u mips=%u fmt=%d",
                           static_cast<unsigned long>(hr), desc ? static_cast<int>(desc->Dimension) : -1,
                           desc ? static_cast<unsigned long long>(desc->Width) : 0,
                           desc ? desc->Height : 0, desc ? desc->MipLevels : 0,
                           desc ? static_cast<int>(desc->Format) : -1);
        }
        return hr;
    }
    *out = res;
    static int seen = 0;
    if (seen++ < 8) {
        xbgtasix::logf("[d3d12_xs] 主机槽27 CreateCommittedResource -> %p（dim=%d w=%llu h=%u mips=%u "
                       "fmt=%d state=%d）",
                       static_cast<void*>(res), desc ? static_cast<int>(desc->Dimension) : -1,
                       desc ? static_cast<unsigned long long>(desc->Width) : 0, desc ? desc->Height : 0,
                       desc ? desc->MipLevels : 0, desc ? static_cast<int>(desc->Format) : -1,
                       initial_state);
        log_object_vt("  ↳ 资源", res);
    }
    return S_OK;
}

inline void WINAPI host_get_copyable_footprints(DeviceProxy* self, const D3D12_RESOURCE_DESC* desc,
                                               UINT first_sub, UINT sub_count, UINT64 base_offset,
                                               D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                               UINT* rows, UINT64* row_size, UINT64* total) {
    static_cast<ID3D12Device*>(self->pc)->GetCopyableFootprints(desc, first_sub, sub_count,
                                                               base_offset, layouts, rows, row_size,
                                                               total);
}

inline HRESULT WINAPI create_committed_resource3_x(
    DeviceProxy* self, const D3D12_HEAP_PROPERTIES* heap_props, UINT heap_flags,
    const D3D12_RESOURCE_DESC1* desc1, UINT layout, const D3D12_CLEAR_VALUE* clear,
    void* protected_session, UINT num_castable, const void* castable, REFIID riid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc1) return E_INVALIDARG;

    xbgtasix::logf("[d3d12_xs] 槽127 CreateCommittedResource3: heapProps=%p flags=0x%x "
                   "desc1=%p layout=%u clear=%p session=%p castable=%u/%p",
                   static_cast<const void*>(heap_props), heap_flags,
                   static_cast<const void*>(desc1), layout,
                   static_cast<const void*>(clear), protected_session, num_castable, castable);
    xbgtasix::logf("[d3d12_xs] 槽127 desc1: dim=%d align=0x%llx w=%llu h=%u arr=%u mip=%u fmt=%d "
                   "samples=%u/0x%x flags=0x%x",
                   static_cast<int>(desc1->Dimension),
                   static_cast<unsigned long long>(desc1->Alignment),
                   static_cast<unsigned long long>(desc1->Width), desc1->Height,
                   desc1->DepthOrArraySize, desc1->MipLevels, static_cast<int>(desc1->Format),
                   desc1->SampleDesc.Count, desc1->SampleDesc.Quality,
                   static_cast<unsigned>(desc1->Flags));

    // 主机资源标志含 PC 不认的位（实测 0x20000），先剥到标准位
    D3D12_RESOURCE_DESC1 pc_desc = *desc1;
    const auto original_flags = pc_desc.Flags;
    pc_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(pc_desc.Flags & 0x3F);
    if (original_flags != pc_desc.Flags) {
        xbgtasix::logf("[d3d12_xs] 槽127 剥离主机资源标志 0x%x -> 0x%x",
                       static_cast<unsigned>(original_flags), static_cast<unsigned>(pc_desc.Flags));
    }

    ID3D12Device8* dev8 = nullptr;
    const HRESULT hr_qi = static_cast<ID3D12Device*>(self->pc)->QueryInterface(IID_PPV_ARGS(&dev8));
    if (FAILED(hr_qi) || !dev8) {
        xbgtasix::logf("[d3d12_xs] 槽127 取 ID3D12Device8 失败 hr=0x%08lx",
                       static_cast<unsigned long>(hr_qi));
        return FAILED(hr_qi) ? hr_qi : E_NOINTERFACE;
    }

    // 初始布局：3 = UNORDERED_ACCESS。PC 上对应资源状态；失败再退 COMMON。
    auto try_create = [&](D3D12_RESOURCE_STATES state, UINT flags) {
        D3D12_HEAP_PROPERTIES props{};
        if (heap_props) props = *heap_props;
        else { props.Type = D3D12_HEAP_TYPE_DEFAULT; props.CreationNodeMask = 1; props.VisibleNodeMask = 1; }
        return dev8->CreateCommittedResource2(&props, static_cast<D3D12_HEAP_FLAGS>(flags),
                                              &pc_desc, state, clear, nullptr, riid, out);
    };
    HRESULT hr = try_create(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, heap_flags);
    if (FAILED(hr)) {
        xbgtasix::logf("[d3d12_xs] 槽127 首次失败 hr=0x%08lx（state=UNORDERED_ACCESS flags=0x%x）",
                       static_cast<unsigned long>(hr), heap_flags);
        hr = try_create(D3D12_RESOURCE_STATE_COMMON, heap_flags);
    }
    if (FAILED(hr) && (heap_flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY)) {
        hr = try_create(D3D12_RESOURCE_STATE_COMMON,
                        heap_flags & ~static_cast<UINT>(D3D12_HEAP_FLAG_ALLOW_DISPLAY));
        xbgtasix::logf("[d3d12_xs] 槽127 去掉 ALLOW_DISPLAY 重试 hr=0x%08lx",
                       static_cast<unsigned long>(hr));
    }
    dev8->Release();
    if (out && *out) log_object_vt("  ↳ 槽127 资源", *out);
    xbgtasix::logf("[d3d12_xs] 槽127 -> hr=0x%08lx out=%p",
                   static_cast<unsigned long>(hr), out ? *out : nullptr);
    return hr;
}

// 主机槽位 25 = GetResourceAllocationInfo，但 **ABI 是反的**：
//   RCX  = D3D12_RESOURCE_ALLOCATION_INFO* 输出缓冲   ← 不是 this！
//   RDX  = 设备 this
//   R8D  = visibleMask            R9D = numResourceDescs
//   [rsp+0x20] = 资源描述指针
// 证据：调用点 game+0x344182 是 `call *0xC8(%rax)`（0xC8/8 = 25），
// 且调用方第一个动作就是把返回的 Alignment 和 0x1000 比较，不等则清零重查一次。
//
// 通用转发会把 RCX 里的输出缓冲当成设备代理 → 崩。必须显式适配。
// 桌面签名是 (this, visibleMask, numDescs, pDescs) 并**按值返回**结构，
// 所以这里把返回结构写回调用方的缓冲，再把缓冲地址返回（主机约定）。
inline D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_allocation_info_x(
    D3D12_RESOURCE_ALLOCATION_INFO* out, DeviceProxy* self, UINT visible_mask,
    UINT num_resource_descs, const D3D12_RESOURCE_DESC* descs) {
    if (!out) return out;
    static std::atomic<int> budget{24};
    const bool log = budget.fetch_sub(1) > 0;
    if (!num_resource_descs || !descs) {
        out->SizeInBytes = 0;
        out->Alignment = 0;
        return out;
    }
    // 资源标志转换与实际创建路径保持一致（剥掉 PC 不认的主机位）
    D3D12_RESOURCE_DESC masked[8]{};
    const UINT n = num_resource_descs < 8 ? num_resource_descs : 8;
    for (UINT i = 0; i < n; ++i) {
        masked[i] = descs[i];
        masked[i].Flags = static_cast<D3D12_RESOURCE_FLAGS>(masked[i].Flags & 0x3F);
        // 主机 desc 里有几个"0 表示默认"的字段，桌面会当成非法描述并返回
        // SizeInBytes = 0xFFFFFFFFFFFFFFFF（实测 dim=4 TEXTURE3D 1x1 fmt=28 就是这种），
        // 而调用方紧跟一句 `cmpl $0,0x4(%rsi)` —— SizeInBytes 高 32 位非 0 就 int3。
        // 这里按桌面语义补齐成最小值，并把改动记下来（不静默）。
        bool fixed = false;
        if (masked[i].MipLevels == 0) { masked[i].MipLevels = 1; fixed = true; }
        if (masked[i].DepthOrArraySize == 0) { masked[i].DepthOrArraySize = 1; fixed = true; }
        if (masked[i].SampleDesc.Count == 0) { masked[i].SampleDesc.Count = 1; fixed = true; }
        if (masked[i].Width == 0) { masked[i].Width = 1; fixed = true; }
        if (masked[i].Height == 0) { masked[i].Height = 1; fixed = true; }
        // Layout 是主机枚举（实测 261 = 0x105），桌面只有 0..3。留着它桌面直接判非法，
        // 返回 SizeInBytes=0xFFFFFFFFFFFFFFFF，调用方下一行就看高 32 位 -> int3。
        if (static_cast<unsigned>(masked[i].Layout) > D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
            if (log) {
                xbgtasix::logf("[d3d12_xs] 槽25 Layout 归一：主机 %u -> 桌面 UNKNOWN(0)",
                               static_cast<unsigned>(descs[i].Layout));
            }
            masked[i].Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            fixed = true;
        }
        if (fixed && log) {
            xbgtasix::logf("[d3d12_xs] 槽25 描述补齐（主机 0=默认 -> 桌面最小合法值）：mips=%u->%u "
                           "depth/array=%u->%u samples=%u->%u w=%llu->%llu h=%u->%u",
                           static_cast<unsigned>(descs[i].MipLevels), static_cast<unsigned>(masked[i].MipLevels),
                           static_cast<unsigned>(descs[i].DepthOrArraySize), static_cast<unsigned>(masked[i].DepthOrArraySize),
                           static_cast<unsigned>(descs[i].SampleDesc.Count), static_cast<unsigned>(masked[i].SampleDesc.Count),
                           static_cast<unsigned long long>(descs[i].Width), static_cast<unsigned long long>(masked[i].Width),
                           static_cast<unsigned>(descs[i].Height), static_cast<unsigned>(masked[i].Height));
        }
    }
    if (log) {
        xbgtasix::logf("[d3d12_xs] 槽25 GetResourceAllocationInfo: out=%p visible=0x%x num=%u "
                       "desc0={dim=%d w=%llu h=%u fmt=%d flags=0x%x->0x%x align=0x%llx}",
                       static_cast<void*>(out), visible_mask, num_resource_descs,
                       static_cast<int>(descs[0].Dimension),
                       static_cast<unsigned long long>(descs[0].Width), descs[0].Height,
                       static_cast<int>(descs[0].Format), static_cast<unsigned>(descs[0].Flags),
                       static_cast<unsigned>(masked[0].Flags),
                       static_cast<unsigned long long>(descs[0].Alignment));
    }
    const D3D12_RESOURCE_ALLOCATION_INFO info =
        // 注意：必须传 masked（剥离主机标志后的），传原始 descs 会拿到
        // SizeInBytes = 0xFFFFFFFFFFFFFFFF（桌面认为描述无效）
        static_cast<ID3D12Device*>(self->pc)->GetResourceAllocationInfo(visible_mask, n, masked);
    out->SizeInBytes = info.SizeInBytes;
    out->Alignment = info.Alignment;
    if (info.SizeInBytes == 0xFFFFFFFFFFFFFFFFull) {
        // 桌面认为描述非法。把整张 desc 原样打出来（8 个 qword + 关键字段），
        // 否则只看 dim/w/h/fmt 猜不出是哪一栏不合法。
        const auto* raw = reinterpret_cast<const uint64_t*>(&descs[0]);
        static std::atomic<int> dump_budget{8};
        if (dump_budget.fetch_sub(1) > 0) {
            xbgtasix::logf("[d3d12_xs] 槽25/108 桌面拒绝该 desc：raw=%016llx %016llx %016llx %016llx "
                           "%016llx %016llx %016llx %016llx | dim=%u w=%llu h=%u depthOrArray=%u mips=%u "
                           "fmt=%u samples=%u quality=%u layout=%u flags=0x%x",
                           static_cast<unsigned long long>(raw[0]), static_cast<unsigned long long>(raw[1]),
                           static_cast<unsigned long long>(raw[2]), static_cast<unsigned long long>(raw[3]),
                           static_cast<unsigned long long>(raw[4]), static_cast<unsigned long long>(raw[5]),
                           static_cast<unsigned long long>(raw[6]), static_cast<unsigned long long>(raw[7]),
                           static_cast<unsigned>(descs[0].Dimension),
                           static_cast<unsigned long long>(descs[0].Width),
                           static_cast<unsigned>(descs[0].Height),
                           static_cast<unsigned>(descs[0].DepthOrArraySize),
                           static_cast<unsigned>(descs[0].MipLevels),
                           static_cast<unsigned>(descs[0].Format),
                           static_cast<unsigned>(descs[0].SampleDesc.Count),
                           static_cast<unsigned>(descs[0].SampleDesc.Quality),
                           static_cast<unsigned>(descs[0].Layout), static_cast<unsigned>(descs[0].Flags));
        }
        // 调用方只检查"SizeInBytes 高 32 位为 0"。给一对保守合法值让它继续，
        // 但明确记成兜底 —— 真正的修法是把 desc 归一（见上面的补齐 / Layout 归一）。
        out->SizeInBytes = 0x10000;
        out->Alignment = 0x1000;
        if (log) {
            xbgtasix::logf("[d3d12_xs] 槽25/108 兜底：SizeInBytes=64 KiB Alignment=4 KiB（不是算对）");
        }
        return out;
    }
    if (log) {
        xbgtasix::logf("[d3d12_xs] 槽25 -> SizeInBytes=%llu Alignment=0x%llx",
                       static_cast<unsigned long long>(info.SizeInBytes),
                       static_cast<unsigned long long>(info.Alignment));
    }
    return out;
}

// 主机槽 15 = GetDescriptorHandleIncrementSize（桌面槽 11）。
// 实测调用点 game+0x2478E2F 把返回值存进全局 0x1475E7000，之后既当描述符步进
// （`add %rax,%rdi`）又当 slot 70 后 `clwb` 的回写长度。同号透传会打到桌面
// CreateUnorderedAccessView 返回 S_OK=0 → **步进变成 0 → 16 个描述符全写同一地址**。
// 标题自己的描述符 arena 是按 64 B/条目记账的（802816 项 x 64），所以按 0x40 返回。
inline UINT WINAPI get_descriptor_increment_x(DeviceProxy* self, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    constexpr UINT kHostIncrement = 0x40;
    const UINT pc_value = static_cast<ID3D12Device*>(self->pc)->GetDescriptorHandleIncrementSize(type);
    // 实验开关（默认关）：0x40 这个值当初是为了让"标题按 64 B/条目记账"的 arena 对上，
    // 但它被**无条件**用于所有堆类型。实测 slot 70 的目标句柄里两个描述符索引相隔 0x20，
    // 与 0x40 矛盾，所以这里可以按驱动真值走一段，用崩溃点是否移动来判定。
    //   XBGTASIX_INCREMENT_PC=1 -> 全部用驱动值
    //   XBGTASIX_INCREMENT_PC=2 -> 只有非 CBV_SRV_UAV 堆用驱动值
    static const int mode = [] {
        const char* v = std::getenv("XBGTASIX_INCREMENT_PC");
        return v ? std::atoi(v) : 0;
    }();
    UINT answer = kHostIncrement;
    if (mode == 1) {
        answer = pc_value;
    } else if (mode == 2 && type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        answer = pc_value;
    }
    static std::atomic<int> budget{16};
    if (budget.fetch_sub(1) > 0) {
        xbgtasix::logf("[d3d12_xs] 槽15 GetDescriptorHandleIncrementSize(type=%d) -> 0x%x"
                       "（桌面值 0x%x；原策略 64B；实验模式=%d）",
                       static_cast<int>(type), answer, pc_value, mode);
    }
    return answer;
}

// 消费端根签名剥离：序列化时我们把主机位写回了 blob（主机侧反序列化器需要），
// 但桌面 CreateRootSignature 不收带主机位的 blob（实测 0x80004005 E_FAIL）。
// 这里在调用桌面之前把 RTS0 段的主机位清掉。
// 安全性：blob 不是合法 DXBC / 没有 RTS0 / 本来就没有主机位时，**一个字节都不改**，
// 只是原样透传 —— 所以即使这个槽不是 CreateRootSignature 也不会破坏调用。
template <std::size_t N>
uintptr_t WINAPI forward_slot_strip_root(DeviceProxy* proxy, uintptr_t a1 = 0, uintptr_t a2 = 0,
                                         uintptr_t a3 = 0, uintptr_t a4 = 0, uintptr_t a5 = 0,
                                         uintptr_t a6 = 0, uintptr_t a7 = 0, uintptr_t a8 = 0,
                                         uintptr_t a9 = 0) {
    // 根签名创建的参数形状：(nodeMask, pBlob, blobSizeInBytes, riid, ppv) —— blob 在 a2/a3。
    // 对 a1..a3 里所有"看起来像 DXBC 且带主机位"的缓冲区尝试剥位（会在拷贝上做）。
    auto* blob = reinterpret_cast<std::uint8_t*>(a2);
    const auto blob_size = static_cast<std::size_t>(a3);
    if (blob && blob_size >= 32 && blob_size <= (64u << 20) &&
        std::memcmp(blob, "DXBC", 4) == 0) {
        std::uint32_t bits = 0;
        std::size_t at = 0;
        // 落盘用的"剥之前"标志：剥完之后段体里就是 PC 值了，原始主机位只在这里留痕。
        std::uint32_t flags_before = 0;
        {
            xbgtasix::rootsig::Rts0View view{};
            if (xbgtasix::rootsig::find_rts0(blob, blob_size, view) &&
                view.body_off + xbgtasix::rootsig::kRts0FlagsOffset + 4 <= blob_size) {
                std::memcpy(&flags_before, blob + view.body_off +
                            xbgtasix::rootsig::kRts0FlagsOffset, 4);
            }
        }
        // 直接就地剥（这块内存是游戏传进来的 blob，桌面只读它，就地改是可接受的：
        // 主机侧拿到的仍是同一份数据，但主机位已经是"要传给桌面"的值；
        // 若游戏之后还要用原始位，它会重新序列化）。
        const bool stripped = xbgtasix::rootsig::strip_blob_for_pc(blob, blob_size, &bits, &at);
        // ★ 2026-11-25：dump 从"剥离成功分支"里挪出来。
        // 原来只在剥离成功时落盘，于是另一个标题（标志位是 0xC00，旧掩码认不出）
        // 既没有产物也没有日志 —— 静默失效根本看不见。现在不管剥没剥成都落盘。
        dump_root_sig(blob, blob_size, flags_before);
        static std::atomic<int> n{0};
        const int k = n.fetch_add(1, std::memory_order_relaxed);
        if (k < 16) {
            if (stripped) {
                xbgtasix::logf("[d3d12_xs] 消费端根签名剥离：blob=%p size=%zu flags=0x%08X "
                               "主机位=0x%x 位置=+%zu（桌面不收带主机位的 blob）",
                               static_cast<void*>(blob), blob_size, flags_before, bits, at);
            } else {
                xbgtasix::logf("[d3d12_xs] 消费端根签名未剥：blob=%p size=%zu flags=0x%08X"
                               "（没有可剥的主机位：要么本来就是 PC 值，要么掩码不认这个标题）",
                               static_cast<void*>(blob), blob_size, flags_before);
            }
        }
    }
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t, uintptr_t, uintptr_t);
    const auto vt = *reinterpret_cast<void***>(static_cast<ID3D12Device*>(proxy->pc));
    const std::size_t pc_index = N;
    static std::atomic<int> budget{32};
    const uintptr_t ret = catch_deep("槽16/12 转发", [&]() -> uintptr_t {
        return reinterpret_cast<Fn>(vt[pc_index])(proxy->pc, a1, a2, a3, a4, a5, a6, a7, a8, a9);
    });
    if (budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
        unsigned long long caller = 0;
        HMODULE mod = nullptr;
        const auto* ra = static_cast<const unsigned char*>(__builtin_return_address(0));
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(ra), &mod) && mod) {
            caller = reinterpret_cast<unsigned long long>(ra) -
                     reinterpret_cast<unsigned long long>(mod);
        }
        // 第 5 参是 ppv：把**创建出来的桌面对象指针**也记下来。
        // 之后崩在"某个对象的槽 N 是 0"时，就能一眼对上它是不是这里给的裸对象。
        void* created = nullptr;
        if (a5) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(a5), &mbi, sizeof(mbi)) == sizeof(mbi) &&
                mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
                created = *reinterpret_cast<void**>(a5);
            }
        }
        xbgtasix::logf("[d3d12_xs] 槽%zu 转发(vt[%zu]) a1=0x%llx a2=0x%llx a3=0x%llx "
                       "调用方=+0x%llX -> hr=0x%08lx out=%p",
                       N, pc_index, static_cast<unsigned long long>(a1),
                       static_cast<unsigned long long>(a2), static_cast<unsigned long long>(a3),
                       caller, static_cast<unsigned long>(ret & 0xFFFFFFFFULL), created);
        if (created) log_object_vt("  ↳ 创建出的对象", created);
    }
    return ret;
}

// 主机槽 62 = compute PSO 创建。实测参数（12 参 dump）：
//   a = D3D12_COMPUTE_PIPELINE_STATE_DESC*（+0x00 pRootSignature / +0x08 DXBC 字节码 /
//       +0x10 长度 0x1410=5136），d = IID 形态指针，f = 0xffffffff00000002。
// 观察到的这条 ABI 与槽 25 一样是"输出不经标准 out 参数"的风格，因此先试两种返回：
//   XBGTASIX_PSO62_RET=ptr（默认）-> 成功时把 PSO 指针放 RAX
//   XBGTASIX_PSO62_RET=hr         -> 成功时返回 S_OK
// 两种都会把 PSO 缓存起来，日志里能看出游戏到底吃哪一种。
// 定义在下方（主机对象代理）；这里先声明，供槽 62 写回使使用。
inline void* wrap_host_object(IUnknown* pc, const char* kind);

inline ID3D12PipelineState* g_last_good_compute_pso = nullptr;

inline std::uintptr_t WINAPI create_compute_pso_x(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0,
                                                  UINT64 c = 0, UINT64 d = 0, UINT64 e = 0,
                                                  UINT64 f = 0, UINT64 g = 0, UINT64 h = 0,
                                                  UINT64 i = 0, UINT64 j = 0, UINT64 k = 0,
                                                  UINT64 l = 0, UINT64 m = 0, UINT64 n = 0,
                                                  UINT64 o = 0, UINT64 p = 0) {
    (void)b; (void)c; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l;
    (void)m; (void)n; (void)o; (void)p;
    // 调用方 RVA：同一条槽有多个调用点，只有反汇编确认过的那一个把 e 当 ppPSO。
    // 按调用点分组，才能判断"是否某个调用点的 e 不是输出槽"。
    unsigned long long caller_rva = 0;
    {
        const auto* caller = static_cast<const unsigned char*>(__builtin_return_address(0));
        HMODULE mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(caller), &mod) && mod) {
            caller_rva = reinterpret_cast<unsigned long long>(caller) -
                         reinterpret_cast<unsigned long long>(mod);
        }
        static std::atomic<int> budget{64};
        if (budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
            xbgtasix::logf("[d3d12_xs] 槽62 调用方=+0x%llX e=0x%llx", caller_rva,
                           static_cast<unsigned long long>(e));
        }
    }

    auto* desc = reinterpret_cast<const D3D12_COMPUTE_PIPELINE_STATE_DESC*>(a);
    auto* riid = reinterpret_cast<const IID*>(d);
    static std::atomic<int> calls{0};
    const int seq = calls.fetch_add(1, std::memory_order_relaxed) + 1;

    // pso62 防御：只有 desc/riid/字节码都"看起来可读"时才去碰驱动。
    // 没有这层校验时，任何拿垃圾指针调用本槽的代码（包括测试）都会把驱动带崩。
    auto readable = [](const void* p, SIZE_T n) -> bool {
        if (!p || !n) return false;
        MEMORY_BASIC_INFORMATION m{};
        if (!VirtualQuery(p, &m, sizeof(m))) return false;
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
        const auto start = reinterpret_cast<const char*>(p);
        const auto end = start + n;
        const auto region_end = static_cast<const char*>(m.BaseAddress) + m.RegionSize;
        return end <= region_end;
    };
    const bool desc_ok =
        readable(desc, sizeof(D3D12_COMPUTE_PIPELINE_STATE_DESC)) &&
        readable(desc->CS.pShaderBytecode, static_cast<SIZE_T>(desc->CS.BytecodeLength)) &&
        desc->CS.BytecodeLength > 0 && desc->CS.BytecodeLength < (64u << 20) &&
        (desc->pRootSignature == nullptr || readable(desc->pRootSignature, 8));
    if (!desc_ok) {
        if (seq <= 12)
            xbgtasix::logf("[d3d12_xs] 槽62 拒绝：desc/字节码不可读（desc=%p len=%llu）",
                           static_cast<const void*>(desc),
                           desc ? static_cast<unsigned long long>(desc->CS.BytecodeLength) : 0ULL);
        return static_cast<std::uintptr_t>(E_INVALIDARG);
    }

    // 可选：把 shader 字节码落盘（XBGTASIX_DUMP_SHADERS=<目录>）。
    // 两个驱动（Intel igc / NVIDIA）都在编译这批 DXBC 时崩溃，需要把产物拿出来离线分析
    // 它的 DXBC 分块结构（是否含主机专有的 XDAT/FSSM 块、程序块类型是什么）。
    {
        char dir[MAX_PATH] = {0};
        if (GetEnvironmentVariableA("XBGTASIX_DUMP_SHADERS", dir, sizeof(dir)) > 0 && dir[0]) {
            CreateDirectoryA(dir, nullptr);
            char path[MAX_PATH] = {0};
            std::snprintf(path, sizeof(path), "%s\\cs_%02d_len%llu.bin", dir, seq,
                          desc ? static_cast<unsigned long long>(desc->CS.BytecodeLength) : 0ULL);
            HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                DWORD wrote = 0;
                WriteFile(f, desc->CS.pShaderBytecode,
                          static_cast<DWORD>(desc->CS.BytecodeLength), &wrote, nullptr);
                CloseHandle(f);
            }
        }
    }

    // shader 的 RTS0：DXBC 容器里除程序块外还有 RTS0（它编译时用的 root signature）。
    // 如果它声明的是主机语义（memory-based ABI 等），桌面驱动会按错误 ABI 编译 ->
    // 实测 Intel/NVIDIA 两个驱动都在这里崩。所以在创建前对**字节码副本**做同样的剥离。
    std::vector<unsigned char> sanitized;
    const void* bytecode = desc ? desc->CS.pShaderBytecode : nullptr;
    {
        const std::size_t len = desc ? static_cast<std::size_t>(desc->CS.BytecodeLength) : 0;
        // 默认关闭：实测剥离 shader 的 RTS0 会让进度退步（3376 -> 2860 行），
        // 说明程序块与 RTS0 的一致性被破坏。保留为显式实验开关。
        char sr[8] = {0};
        const bool want_strip =
            GetEnvironmentVariableA("XBGTASIX_STRIP_SHADER_RTS0", sr, sizeof(sr)) > 0 && sr[0] == '1';
        if (want_strip && bytecode && len >= 32 && len <= (64u << 20) &&
            std::memcmp(bytecode, "DXBC", 4) == 0) {
            sanitized.assign(static_cast<const unsigned char*>(bytecode),
                             static_cast<const unsigned char*>(bytecode) + len);
            std::uint32_t bits = 0;
            std::size_t at = 0;
            if (xbgtasix::rootsig::strip_blob_for_pc(sanitized.data(), sanitized.size(), &bits, &at)) {
                bytecode = sanitized.data();
                static std::atomic<int> nsh{0};
                if (nsh.fetch_add(1, std::memory_order_relaxed) < 8) {
                    xbgtasix::logf("[d3d12_xs] 槽62 shader 的 RTS0 也剥了主机位 0x%x（位置 +%zu）",
                                   bits, at);
                }
            }
        }
    }

    // 诊断（XBGTASIX_DUMP_SHADERS=1）：把每个 compute shader 在**调用前**落盘。
    // 进程是在 vkd3d 里被 Vulkan 致命错误直接退出(3)的，拿不到返回值，
    // 所以"最后一个文件"就是让 vkCreateComputePipelines 失败的那个 shader。
    {
        const std::size_t dump_len =
            desc ? static_cast<std::size_t>(desc->CS.BytecodeLength) : 0;
        char db[8] = {0};
        if (bytecode && dump_len && GetEnvironmentVariableA("XBGTASIX_DUMP_SHADERS", db, sizeof(db)) > 0 &&
            db[0] == '1') {
            char name[96];
            std::snprintf(name, sizeof(name), "shaders_dump/pso_%03d_len%llu.dxil", seq,
                          static_cast<unsigned long long>(dump_len));
            CreateDirectoryA("shaders_dump", nullptr);
            if (FILE* f = std::fopen(name, "wb")) {
                std::fwrite(bytecode, 1, dump_len, f);
                std::fclose(f);
            }
        }
    }

    // 实测（shaders_dump 落盘分析）：第 29 个被送进 compute PSO 的字节码里带 ISG1/OSG1
    // —— 那是**图形管线**的输入/输出签名段，不是 compute shader。
    // 把它交给 vkCreateComputePipelines 会让 vkd3d 在 Vulkan 层致命失败、直接 exit(3)。
    // 这里做检测：带 ISG1/OSG1 的当成"不是 compute"，直接复用上一个成功 PSO，
    // 让初始化继续（XBGTASIX_PSO_SKIP_GRAPHICS=1 才启用）。
    if (bytecode && desc) {
        char gb[8] = {0};
        // 默认开启：这三条 shader 本来就是图形管线字节码（带 ISG1/OSG1），
        // 交给 vkCreateComputePipelines 必然让 Vulkan 致命失败、vkd3d 直接 exit(3)——
        // 这就是"短跑 2648 行"的根因。要关掉做对照：XBGTASIX_PSO_SKIP_GRAPHICS=0
        static const bool skip_graphics = []() {
            char b[8] = {0};
            if (GetEnvironmentVariableA("XBGTASIX_PSO_SKIP_GRAPHICS", b, sizeof(b)) > 0 &&
                b[0] == '0') {
                return false;
            }
            return true;
        }();
        if (skip_graphics) {
            const auto n = static_cast<std::size_t>(desc->CS.BytecodeLength);
            bool has_sig = false;
            for (std::size_t i = 0; i + 4 <= n && !has_sig; ++i) {
                const auto* q = static_cast<const unsigned char*>(bytecode) + i;
                has_sig = (q[0] == 'I' && q[1] == 'S' && q[2] == 'G' && q[3] == '1') ||
                          (q[0] == 'O' && q[1] == 'S' && q[2] == 'G' && q[3] == '1');
            }
            if (has_sig && g_last_good_compute_pso) {
                static int skipped = 0;
                if (skipped++ < 8) {
                    xbgtasix::logf("[d3d12_xs] 槽62 #%d 带 ISG1/OSG1（图形 shader）-> 复用上一个 PSO %p",
                                   seq, static_cast<void*>(g_last_good_compute_pso));
                }
                g_last_good_compute_pso->AddRef();
                if (e) *reinterpret_cast<void**>(e) = g_last_good_compute_pso;
                return S_OK;
            }
        }
    }

    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = E_INVALIDARG;
    if (desc && riid) {
        // 主机 desc 的 pRootSignature 是我们的代理对象：转交给桌面时需要原生对象。
        D3D12_COMPUTE_PIPELINE_STATE_DESC pc = *desc;
        if (bytecode && bytecode != desc->CS.pShaderBytecode) pc.CS.pShaderBytecode = bytecode;
        hr = catch_deep("槽62 CreateComputePipelineState", [&] {
            return static_cast<ID3D12Device*>(self->pc)->CreateComputePipelineState(
                &pc, *riid, reinterpret_cast<void**>(&pso));
        });
    }
    // 前 12 次全打；**之后只要失败就打**（失败是游戏走错误分支/抛异常的直接原因）
    if (seq <= 12 || FAILED(hr)) {
        xbgtasix::logf("[d3d12_xs] 槽62 compute PSO #%d：desc=%p shader=%p len=%llu -> hr=0x%08lx pso=%p",
                       seq, static_cast<const void*>(desc),
                       desc ? desc->CS.pShaderBytecode : nullptr,
                       desc ? static_cast<unsigned long long>(desc->CS.BytecodeLength) : 0ULL,
                       static_cast<unsigned long>(hr), static_cast<void*>(pso));
        xbgtasix::logf("[d3d12_xs] 槽62 全部参数: a=0x%llx b=0x%llx c=0x%llx d=0x%llx e=0x%llx "
                       "f=0x%llx g=0x%llx h=0x%llx i=0x%llx j=0x%llx k=0x%llx l=0x%llx",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d),
                       static_cast<unsigned long long>(e), static_cast<unsigned long long>(f),
                       static_cast<unsigned long long>(g), static_cast<unsigned long long>(h),
                       static_cast<unsigned long long>(i), static_cast<unsigned long long>(j),
                       static_cast<unsigned long long>(k), static_cast<unsigned long long>(l));
        xbgtasix::logf("[d3d12_xs] 槽62 参数 13-16: m=0x%llx n=0x%llx o=0x%llx p=0x%llx",
                       static_cast<unsigned long long>(m), static_cast<unsigned long long>(n),
                       static_cast<unsigned long long>(o), static_cast<unsigned long long>(p));
    }
    // **签名已确证**（反汇编 XboxBvhBuilder+0xC4E1 的调用点）：
    //     mov (%rcx),%rax / mov %r9,%rdi          ; rdi 保存输出指针
    //     mov 0x1f0(%rax),%r10                    ; 槽 62
    //     lea 0x38(%rsp),%rdx                     ; arg2 = desc
    //     mov %r9,0x28(%rsp)                      ; arg6 = 输出指针
    //     lea <IID>,%rax / mov %rax,0x20(%rsp)    ; arg5 = IID
    //     xor %r9d,%r9d                           ; arg4 = 0
    //     call *%r10
    // 对照我们的参数：a=desc b=0 c=0 d=IID e=输出指针 => **e 就是 ppPSO**。
    // 调用方随后 `mov (%rdi),%rcx; mov (%rcx),%rax; call *0x30(%rax)`，
    // 即若 *e 为空就会空指针崩溃（这就是 XboxBvhBuilder+0xC4F3 那次）。
    // 所以默认写回；只在"可写且当前为空"时写，避免覆盖调用方已有对象。
    {
        char om[16] = {0};
        GetEnvironmentVariableA("XBGTASIX_PSO62_OUT", om, sizeof(om));
        // 默认写回；XBGTASIX_PSO62_OUT=0 可关闭（用于对照实验）。
        const bool write_out = (om[0] != '0');
        // 只在"请求的 IID 就是 ID3D12PipelineState"时才写回。
        // 理由：同一条槽有多个调用点，只有 XboxBvhBuilder 那个（已反汇编确认）
        // 把 e 当 ppPSO；别处若传了别的 IID，e 很可能不是输出槽，写它会破坏内存
        // （实测出现了 0xC0000409 fail-fast）。
        static const IID kPsoIid = __uuidof(ID3D12PipelineState);
        bool iid_is_pso = false;
        if (riid) {
            static std::atomic<int> guidlog{0};
            if (guidlog.fetch_add(1, std::memory_order_relaxed) < 4) {
                const auto* g = reinterpret_cast<const unsigned char*>(riid);
                xbgtasix::logf("[d3d12_xs] 槽62 IID = {%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                               *reinterpret_cast<const unsigned int*>(g),
                               *reinterpret_cast<const unsigned short*>(g + 4),
                               *reinterpret_cast<const unsigned short*>(g + 6), g[8], g[9], g[10],
                               g[11], g[12], g[13], g[14], g[15]);
            }
            iid_is_pso = (std::memcmp(riid, &kPsoIid, sizeof(IID)) == 0);
        }
        if (write_out && iid_is_pso && SUCCEEDED(hr) && pso) {
            auto* slot = reinterpret_cast<void**>(e);
            // 允许覆盖：签名已确证 e 是 ppPSO，同一个输出槽会被多次复用，
            // 之前要求"当前为空"才写，导致第 2 次以后拿到旧对象/空对象。
            if (pso) g_last_good_compute_pso = pso;
            if (readable(slot, sizeof(void*))) {
                void* before = *slot;
                // 包一层 16 槽主机代理：桌面的 ID3D12PipelineState 只有 9 项 vtable，
                // 游戏按主机布局访问槽 9..（实测 game+0x1884FE `call *0x48(%rax)`）会读到 0，
                // 变成"执行地址 0"。0..2 我们自己的 IUnknown，3..8 原样转发，9..15 记录桩。
                // 实验结论（2026-11-26）：把 PSO 换成主机代理**没有**解开槽 9 那一枪，
                // 反而让运行更容易落到"短跑"（2643 行 / 退出码 3）。所以先退回裸对象，
                // 代理能力留在 wrap_host_object 里，等确认了 vkd3d 不会按类型强转再启用。
                void* wrapped = nullptr;
                *slot = wrapped ? wrapped : pso;
                xbgtasix::logf("[d3d12_xs] 槽62 写回 *e：%p -> %p（主机代理 %p）", before,
                               static_cast<void*>(pso), *slot);
            } else {
                xbgtasix::logf("[d3d12_xs] 槽62 写回 *e 失败：e=%p 不可写", static_cast<void*>(slot));
            }
        }
    }

    // **必须返回 HRESULT**（默认）。调用点 14000c4e6 是 `js <失败分支>`
    // （失败分支直接 throw），所以 EAX 只有非负才算成功。
    // 之前默认返回 PSO 指针，低 32 位常 >= 0x80000000 -> 被当成负数 -> 必走失败分支投异常。
    // 对象通过 *e 交给调用方，不经返回值。
    char mode[16] = {0};
    GetEnvironmentVariableA("XBGTASIX_PSO62_RET", mode, sizeof(mode));
    if (mode[0] == 'p') return reinterpret_cast<std::uintptr_t>(pso);   // 对照用，已知会失败
    return static_cast<std::uintptr_t>(SUCCEEDED(hr) ? hr : hr);
}

// 主机槽 74：游戏在同一处 `call *0x250(%rax)`（0x250/8 = 74）后
// `test eax,eax / jns ok / int3` —— **必须返回非负**，否则整个初始化断言。
// 语义未知，先按"记录参数 + 返回 S_OK"处理（游戏只检查成败）。
inline HRESULT WINAPI slot74_ok(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                UINT64 d = 0, UINT64 e = 0, UINT64 f = 0, UINT64 g = 0,
                                UINT64 h = 0) {
    (void)self; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h;
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
        xbgtasix::logf("[d3d12_xs] 槽74 调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// 通用"主机对象代理"（ObjProxy）
//
// 背景：桌面 vkd3d 对象只有 9 项 vtable（IUnknown + 6），而标题按**主机**布局访问，
// 槽 9 及其之后是主机扩展。裸对象在这类调用上读到 0 → "执行地址 0" 的 0xC0000005。
// 实测宿：game+0x1884FE `call *0x48(%rax)`（槽 9），对象 vtable 只有 9 项非空。
//
// 做法：0/1/2 = IUnknown 返代理自己；3..8 原样转发桌面同号槽（这部分布局一致）；
// 9..15 = 记录型桩（返回 S_OK 并记一行）。绝不把桌面裸指针交出去。
// ---------------------------------------------------------------------------
struct ObjProxy {
    void** vt;
    IUnknown* pc;
    unsigned long long refs;
    const char* kind;
};

template <unsigned IDX>
static uintptr_t WINAPI obj_fwd(ObjProxy* s, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                                uintptr_t d = 0, uintptr_t e = 0, uintptr_t f = 0, uintptr_t g = 0,
                                uintptr_t h = 0) {
    using Fn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                             uintptr_t, uintptr_t);
    auto** vt = *reinterpret_cast<void***>(s->pc);
    return reinterpret_cast<Fn>(vt[IDX])(s->pc, a, b, c, d, e, f, g, h);
}

static HRESULT WINAPI obj_qi(ObjProxy* s, const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (!riid) return E_POINTER;
    ++s->refs;
    *ppv = s;
    return S_OK;
}
static unsigned long WINAPI obj_add_ref(ObjProxy* s) { return ++s->refs; }
static unsigned long WINAPI obj_release(ObjProxy* s) {
    if (--s->refs == 0) {
        s->pc->Release();
        delete s;
        return 0;
    }
    return static_cast<unsigned long>(s->refs);
}

template <unsigned N>
static uintptr_t WINAPI obj_trap(ObjProxy* s, uintptr_t a = 0, uintptr_t b = 0, uintptr_t c = 0,
                                 uintptr_t d = 0) {
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] %s 主机槽 %u 被调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK(桩)",
                       s->kind, N, static_cast<unsigned long long>(a),
                       static_cast<unsigned long long>(b), static_cast<unsigned long long>(c),
                       static_cast<unsigned long long>(d));
    }
    return S_OK;
}

static void** obj_vtable(const char* kind, int) {
    // 每种 kind 一份静态 vtable（内容相同，只是便于排查时区分）。
    (void)kind;
    static void** vt = []() {
        auto** v = new void*[16];
        v[0] = reinterpret_cast<void*>(&obj_qi);
        v[1] = reinterpret_cast<void*>(&obj_add_ref);
        v[2] = reinterpret_cast<void*>(&obj_release);
        v[3] = reinterpret_cast<void*>(&obj_fwd<3>);
        v[4] = reinterpret_cast<void*>(&obj_fwd<4>);
        v[5] = reinterpret_cast<void*>(&obj_fwd<5>);
        v[6] = reinterpret_cast<void*>(&obj_fwd<6>);
        v[7] = reinterpret_cast<void*>(&obj_fwd<7>);
        v[8] = reinterpret_cast<void*>(&obj_fwd<8>);
        v[9] = reinterpret_cast<void*>(&obj_trap<9>);
        v[10] = reinterpret_cast<void*>(&obj_trap<10>);
        v[11] = reinterpret_cast<void*>(&obj_trap<11>);
        v[12] = reinterpret_cast<void*>(&obj_trap<12>);
        v[13] = reinterpret_cast<void*>(&obj_trap<13>);
        v[14] = reinterpret_cast<void*>(&obj_trap<14>);
        v[15] = reinterpret_cast<void*>(&obj_trap<15>);
        return v;
    }();
    return vt;
}

inline void* wrap_host_object(IUnknown* pc, const char* kind) {
    if (!pc) return nullptr;
    pc->AddRef();
    return new ObjProxy{obj_vtable(kind, 0), pc, 1, kind};
}

// 主机槽 41 = **CreateCommandSignature**（IID 已确证：{C36A797C-EC80-4F0A-8985-A7B2475082D1}
// = ID3D12CommandSignature，见 vkd3d_d3d12.idl:3213）。
//
// 证据链：
//   1) 调用点 game+0x2479554 / 0x2479590 / 0x24795CC，形状 `call *0x148(%rax)`（0x148/8=41），
//      参数 (device, desc, 0, riid, ppv)，ppv 分别落在 game+0x75E75D8/E0/E8 三个连续全局上；
//   2) 真机 dump（长跑日志）：
//        desc: 00000010 00000001 701ffad0 00000000   → ByteStride=0x10 NumArgumentDescs=1 pArgDescs NodeMask=0
//        argDesc: Type=0（DRAW）      / Type=1（DRAW_INDEXED）
//      与桌面 D3D12_COMMAND_SIGNATURE_DESC 布局**逐字段一致**，Type 编号也和桌面枚举相同；
//   3) 它是窗口初始化函数里三次调用的第一步，`js` 早退会让帧环（game+0x75DF268）永远不初始化，
//      随后 game+0x24844A9 往 `[ring + (idx%3)*0x48]` 一写就 0xC0000005。
//
// 所以按桌面 CreateCommandSignature 真实现，只做形状校验：Type 超出桌面枚举就明确失败并记日志，
// 绝不把主机值原样喂给 vkd3d（那会得到 "Unsupported indirect argument type: 105"）。
// ---------------------------------------------------------------------------
// 命令签名代理对象（SigProxy）
//
// 为什么需要：桌面 ID3D12CommandSignature 只有 4 个槽（IUnknown + GetDesc），而标题按**主机**
// 布局去调它 —— 实测 game+0x1884FE `call *0x48(%rax)`（槽 9）读到的就是 vtable 之外的垃圾，
// 表现为"执行地址 0"的 0xC0000005。裸返回桌面对象在这条路径上必崩。
//
// 所以给一层 16 槽代理：0/1/2 转发 IUnknown、3 转发 GetDesc、4..15 是记录型桩
// （返回 S_OK 并记一次"槽 N 被调用"），既不假造语义，也让下一堵墙露出来。
// ---------------------------------------------------------------------------
struct SigProxy {
    void** vt;
    ID3D12CommandSignature* pc;
    unsigned long long refs;
};
void* g_sig_vt[16];

static HRESULT WINAPI sig_qi(SigProxy* s, const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (!riid) return E_POINTER;
    // 关键：**绝不能把桌面裸指针交出去**。实测标题 QI 到别的 IID 后把结果存进
    // game+0x75DF220 那张表，随后按主机布局调槽 9（`call *0x48(%rax)`），
    // 桌面对象 vtable 只有 4 槽 → 读到 0 → "执行地址 0" 的 0xC0000005。
    // 所以认识的 IID 一律回代理自己，不认识的就明确 E_NOINTERFACE（并记一条）。
    if (*riid == __uuidof(IUnknown) || *riid == __uuidof(ID3D12Object) ||
        *riid == __uuidof(ID3D12DeviceChild) || *riid == __uuidof(ID3D12Pageable) ||
        *riid == __uuidof(ID3D12CommandSignature)) {
        ++s->refs;
        *ppv = s;
        return S_OK;
    }
    char t[40]{};
    const auto* g = reinterpret_cast<const unsigned char*>(riid);
    snprintf(t, sizeof(t), "%08x-%04x-%04x", *reinterpret_cast<const unsigned*>(g),
             *reinterpret_cast<const unsigned short*>(g + 4), *reinterpret_cast<const unsigned short*>(g + 6));
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] 命令签名代理 QI(%s) -> E_NOINTERFACE（不交裸桌面对象）", t);
    }
    return E_NOINTERFACE;
}
static unsigned long WINAPI sig_add_ref(SigProxy* s) { return ++s->refs; }
static unsigned long WINAPI sig_release(SigProxy* s) {
    if (--s->refs == 0) {
        s->pc->Release();
        delete s;
        return 0;
    }
    return static_cast<unsigned long>(s->refs);
}
template <unsigned N>
static HRESULT WINAPI sig_trap(SigProxy*, unsigned long long a = 0, unsigned long long b = 0,
                               unsigned long long c = 0, unsigned long long d = 0) {
    static int seen = 0;
    if (seen++ < 4) {
        xbgtasix::logf("[d3d12_xs] 命令签名主机槽 %u 被调用 a=0x%llx b=0x%llx c=0x%llx d=0x%llx -> S_OK(桩)",
                       N, a, b, c, d);
    }
    return S_OK;
}

template <std::size_t... N>
static void** make_sig_vtable(std::index_sequence<N...>) {
    return new void*[16]{reinterpret_cast<void*>(&sig_qi), reinterpret_cast<void*>(&sig_add_ref),
                         reinterpret_cast<void*>(&sig_release), reinterpret_cast<void*>(&sig_trap<3>),
                         reinterpret_cast<void*>(&sig_trap<4>), reinterpret_cast<void*>(&sig_trap<5>),
                         reinterpret_cast<void*>(&sig_trap<6>), reinterpret_cast<void*>(&sig_trap<7>),
                         reinterpret_cast<void*>(&sig_trap<8>), reinterpret_cast<void*>(&sig_trap<9>),
                         reinterpret_cast<void*>(&sig_trap<10>), reinterpret_cast<void*>(&sig_trap<11>),
                         reinterpret_cast<void*>(&sig_trap<12>), reinterpret_cast<void*>(&sig_trap<13>),
                         reinterpret_cast<void*>(&sig_trap<14>), reinterpret_cast<void*>(&sig_trap<15>)};
}

static void** sig_vtable() {
    static void** vt = make_sig_vtable(std::make_index_sequence<16>{});
    return vt;
}

inline HRESULT WINAPI create_command_signature_x(DeviceProxy* self, const void* desc, void* root_sig,
                                                 const GUID* riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!desc || !riid) return E_INVALIDARG;

    const auto* host = static_cast<const D3D12_COMMAND_SIGNATURE_DESC*>(desc);
    static std::atomic<int> n{0};
    const bool log = n.fetch_add(1, std::memory_order_relaxed) < 8;

    D3D12_COMMAND_SIGNATURE_DESC pc{};
    D3D12_INDIRECT_ARGUMENT_DESC args[8]{};
    const UINT count = host->NumArgumentDescs < 8 ? host->NumArgumentDescs : 8;
    pc.ByteStride = host->ByteStride;
    pc.NumArgumentDescs = count;
    pc.NodeMask = host->NodeMask;
    pc.pArgumentDescs = args;
    for (UINT i = 0; i < count; ++i) {
        args[i] = host->pArgumentDescs[i];
        // 主机独有的间接参数类型（实测 105 = 0x69，stride=12）。桌面枚举里 stride=12 的
        // 只有 DISPATCH 家族（ThreadGroupCountX/Y/Z 三个 u32）。默认映射到 DISPATCH(2)，
        // 可用 XBGTASIX_INDIRECT105=8 改成 DISPATCH_MESH(8) 做对照实验。
        if (static_cast<unsigned>(args[i].Type) == 105u) {
            static const unsigned mapped = []() {
                char buf[8]{};
                const DWORD n = ::GetEnvironmentVariableA("XBGTASIX_INDIRECT105", buf, sizeof(buf));
                const unsigned v = (n > 0) ? static_cast<unsigned>(std::strtoul(buf, nullptr, 0)) : 2u;
                return v <= 8u ? v : 2u;
            }();
            xbgtasix::logf("[d3d12_xs] 槽41 主机间接类型 105 -> 桌面 %u（stride=%u，按 DISPATCH 家族试）",
                           mapped, pc.ByteStride);
            args[i].Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(mapped);
            continue;
        }
        if (static_cast<unsigned>(args[i].Type) > static_cast<unsigned>(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH)) {
            // 主机独有的间接参数类型（实测 105）。桌面没有对应枚举，先把整条描述打全：
            //   stride / num / 每一项 Type 与其后 8 字节（Slot 或常量），
            // 再看它被用在哪条 ExecuteIndirect 上，才能定映射。宁可明确失败，也别喂给 vkd3d。
            xbgtasix::logf("[d3d12_xs] 槽41 CreateCommandSignature 拒绝：stride=%u num=%u arg[%u] Type=%u",
                           pc.ByteStride, pc.NumArgumentDescs, i, static_cast<unsigned>(args[i].Type));
            for (UINT k = 0; k < count; ++k) {
                const auto* raw = reinterpret_cast<const uint32_t*>(&host->pArgumentDescs[k]);
                xbgtasix::logf("[d3d12_xs]   arg[%u]: %08x %08x %08x", k, raw[0], raw[1], raw[2]);
            }
            return E_INVALIDARG;
        }
    }

    // 先建桌面对象，再包一层主机 16 槽代理（裸对象在槽 9 上会崩，见上面的说明）。
    ID3D12CommandSignature* raw = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateCommandSignature(
        &pc, static_cast<ID3D12RootSignature*>(root_sig), __uuidof(ID3D12CommandSignature),
        reinterpret_cast<void**>(&raw));
    if (SUCCEEDED(hr) && raw) {
        auto* proxy = new SigProxy{sig_vtable(), raw, 1};
        *ppv = proxy;
    }
    if (log) {
        xbgtasix::logf("[d3d12_xs] 槽41 CreateCommandSignature: stride=%u num=%u arg0.Type=%u "
                       "rootSig=%p -> hr=0x%08lx sig=%p",
                       pc.ByteStride, pc.NumArgumentDescs,
                       count ? static_cast<unsigned>(args[0].Type) : 0u, root_sig,
                       static_cast<unsigned long>(hr), *ppv);
    }
    return hr;
}

// 主机槽 86：调用点 game+0x2479A87 `call *0x2b0(%rax)`，形态
//   (rcx=device, rdx=?, r8=<.rdata 指针，疑似 IID>, r9=<可写局部，疑似 out>)
// 像一个"创建型"调用。语义未知：先记录 IID 与 out，再返回 S_OK 试探游戏是否只查成败。
inline HRESULT WINAPI slot86_probe(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                   UINT64 d = 0, UINT64 e = 0, UINT64 f = 0, UINT64 g = 0,
                                   UINT64 h = 0) {
    (void)self; (void)b; (void)c; (void)f; (void)g; (void)h;
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 6) {
        char guid[64] = "<不可读>";
        MEMORY_BASIC_INFORMATION m{};
        if (c && VirtualQuery(reinterpret_cast<LPCVOID>(c), &m, sizeof(m)) && m.State == MEM_COMMIT &&
            !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            const auto* q = reinterpret_cast<const unsigned char*>(c);
            std::snprintf(guid, sizeof(guid), "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                          *reinterpret_cast<const unsigned int*>(q),
                          *reinterpret_cast<const unsigned short*>(q + 4),
                          *reinterpret_cast<const unsigned short*>(q + 6), q[8], q[9], q[10], q[11],
                          q[12], q[13], q[14], q[15]);
        }
        xbgtasix::logf("[d3d12_xs] 槽86 调用 a=0x%llx b=0x%llx c=%s d=0x%llx -> S_OK（试探）",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                       guid, static_cast<unsigned long long>(d));
    }
    (void)a; (void)d; (void)e;
    return S_OK;
}

// 主机槽 132：调用点 game+0x24745E4 `call *0x420(%rax)`，
// 形态 (设备代理, edx=3)，返回值未被检查；紧随其后的是
// XMemFree -> SetUnhandledExceptionFilter -> int3 的"决定终止"路径。
// 先按"记录参数 + S_OK"试探（与槽 74 同样的处理）。
inline HRESULT WINAPI slot132_ok(DeviceProxy* self, UINT64 a = 0, UINT64 b = 0, UINT64 c = 0,
                                 UINT64 d = 0) {
    (void)self; (void)c; (void)d;
    static std::atomic<int> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8) {
        xbgtasix::logf("[d3d12_xs] 槽132 调用 a=0x%llx b=0x%llx -> S_OK（试探）",
                       static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    }
    return S_OK;
}

// 桌面槽 5 = CreateCommandAllocator、槽 24 = CreateHeap：两者都把裸桌面对象交给游戏。
// 桌面这两个接口都只有 9 项 vtable，游戏按主机布局访问槽 9 会读到 0（"执行地址 0"）。
// 所以创建后统一包一层主机代理。
inline HRESULT WINAPI create_command_allocator_x(DeviceProxy* self, D3D12_COMMAND_LIST_TYPE type,
                                                 const GUID* riid, void** ppv) {
    ID3D12CommandAllocator* alloc = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateCommandAllocator(
        type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    if (FAILED(hr) || !alloc) return hr;
    *ppv = wrap_host_object(alloc, "CommandAllocator");
    alloc->Release();
    xbgtasix::logf("[d3d12_xs] 槽5 CreateCommandAllocator type=%d -> 主机代理 %p", static_cast<int>(type), *ppv);
    return S_OK;
}

inline HRESULT WINAPI create_heap_x(DeviceProxy* self, const D3D12_HEAP_DESC* desc, const GUID* riid,
                                    void** ppv) {
    ID3D12Heap* heap = nullptr;
    const HRESULT hr = static_cast<ID3D12Device*>(self->pc)->CreateHeap(
        desc, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    if (FAILED(hr) || !heap) return hr;
    *ppv = wrap_host_object(heap, "Heap");
    heap->Release();
    xbgtasix::logf("[d3d12_xs] 槽24 CreateHeap size=0x%llx align=0x%llx -> 主机代理 %p",
                   static_cast<unsigned long long>(desc ? desc->SizeInBytes : 0),
                   static_cast<unsigned long long>(desc ? desc->Alignment : 0), *ppv);
    return S_OK;
}

template <std::size_t N>
Slot device_slot() {
    if constexpr (N == 0) return reinterpret_cast<Slot>(&query_interface);
    if constexpr (N == 1) return reinterpret_cast<Slot>(&add_ref);
    if constexpr (N == 2) return reinterpret_cast<Slot>(&release);
    if constexpr (N == kXboxCreateCommandQueueSlot)
        return reinterpret_cast<Slot>(&create_command_queue_x);
    // 桌面槽号 10 也是 CreateDescriptorHeap。原来它走 forward_slot 原样转发，
    // 交给游戏的是**裸桌面堆对象** —— 游戏按主机布局调槽 9 就读到 0。
    if constexpr (N == 10 || N == 14) return reinterpret_cast<Slot>(&create_descriptor_heap_x);
    // 注意：**主机槽号 ≠ 桌面槽号**。实测把 5/24 当桌面 CreateCommandAllocator/CreateHeap
    // 接住会把运行打到 2933 行（d3d12core+0x1D898 崩），所以这两条先关掉，
    // 等反汇编确认主机槽 5/24 的真实签名再接（函数体留着，别重复写）。
    // if constexpr (N == 5) return reinterpret_cast<Slot>(&create_command_allocator_x);
    // if constexpr (N == 24) return reinterpret_cast<Slot>(&create_heap_x);
    if constexpr (N == 19) return reinterpret_cast<Slot>(&create_uav_x);
    // 主机设备 17 = CreateConstantBufferView（PORTING.md）。以前同号转发到桌面
    // CreateDepthStencilView，CBV 会被当成 DSV 建，描述符内容全错。
    // ⚠ 实测（2026-11-26 18:40）：接上之后日志里只出现 1 次 CBV，随后进程
    // `NtTerminateProcess exit_code 3`（**主动退出**，不是崩溃），且连续 6 次复现。
    // 所以先用环境开关做单变量：默认关闭，XBGTASIX_CBV17=1 才启用。
    if constexpr (N == 17) {
        static const bool on = []() {
            char b[8] = {0};
            return GetEnvironmentVariableA("XBGTASIX_CBV17", b, sizeof(b)) > 0 && b[0] == '1';
        }();
        if (on) return reinterpret_cast<Slot>(&create_cbv);
    }
    // 实验记录（别重复踩）：按 docs/host-vtable-offset.md 把 15/20/21 接到
    // GetDescriptorHandleIncrementSize / CreateRTV / CreateDSV 之后，
    // 运行从"12711 行、崩在 vkd3d clear_uav"变成"2605 行、崩在 game+0x1F77023"——
    // 说明**这个方向是对的（离开了 vkd3d 内部崩溃），但步进值/句柄体系没对齐**：
    // 游戏按 64 B/条目记账，而我们返回的是驱动真值或另一套翻译，寻址立刻错位。
    // 下一步要先钉死"槽 15 到底该返回什么"，再一起启用 20/21，否则一改就早退。
    // 实测（2026-11-26）：单独把槽 15 接到 get_descriptor_increment_x 会让启动早退——
    //   模式 0（返回 0x40）-> 2617 行；模式 1（返回驱动真值 0x20）-> 2655 行；
    // 而"同号转发"能跑到 12711 行。说明这个调用点的实参**不是**堆类型枚举，
    // 或者主机槽 15 根本不是 IncrementSize。接线已撤回，等反汇编 0x2478E2F 确认实参再动。
    // 槽 15 / 20 / 21 按 docs/host-vtable-offset.md 的交叉验证接线。
    // 配套改动：句柄翻译已改成**按索引**换算（host 64 B/条目 -> 驱动 32 B/条目），
    // 所以现在返回 0x40 不再和翻译打架。
    // 实验记录（2026-11-26）：句柄翻译改成按索引换算（host 64B -> 驱动 32B）之后，
    // 再把 15/20/21 接上，仍然在 game+0x1F77023 早退（约 2900 行）。
    // 说明"步长口径"只是这一环，槽 15 的真实语义（或 20/21 的实参顺序）还没对上。
    // 先只保留索引式翻译（对已有路径更正确），三条接线继续关着。
    // if constexpr (N == 15) return reinterpret_cast<Slot>(&get_descriptor_increment_x);
    // if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
    // if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
    // if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
    // if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
    if constexpr (N == 133) return reinterpret_cast<Slot>(&create_resource_from_address_x);
    if constexpr (N == 127) return reinterpret_cast<Slot>(&create_committed_resource3_x);
    // 实测（2026-11-26）：按 PORTING.md 把 27/38 接成 CreateCommittedResource /
    // GetCopyableFootprints 后，启动稳定退到 2648 行（连续 4 次），且槽 27 **一次都没被调用**，
    // 说明游戏在那一刻之前就走了别的路径（或主机的 27 号在这个阶段另有语义）。
    // 接线先撤回；slot 表本身是权威结论，等能稳定长跑后再逐条替换验证。
    // if constexpr (N == 27) return reinterpret_cast<Slot>(&host_create_committed_resource);
    // if constexpr (N == 38) return reinterpret_cast<Slot>(&host_get_copyable_footprints);
    if constexpr (N == 25) return reinterpret_cast<Slot>(&get_allocation_info_x);
    // 槽 108 的调用点（game+0xABFE07 `call *0x360(%rax)`）与槽 25 **完全同形**：
    //   rcx=out（16 字节 {u64 size, u64 align}）、rdx=自己、r8d=visibleMask、r9d=numDescs，
    // 调用方紧接着 `cmpl $0,0x4(%rsi)` —— SizeInBytes 高 32 位非 0 就 int3。
    // 所以按同一份实现接住（实现里已经对"桌面判非法"做了兜底）。
    if constexpr (N == 108) return reinterpret_cast<Slot>(&get_allocation_info_x);
    // 根签名创建（主机槽号未定论：12 与 16 都挂上，剥离函数对非根签名数据是无操作）
    if constexpr (N == 12 || N == 16) return reinterpret_cast<Slot>(&forward_slot_strip_root<N>);
    // 按解剖表补齐（见 docs/analysis-crosscheck.md）。做单变量开关：
    // XBGTASIX_SLOT_FIX=1 才接管 7/20/21/24/39，默认关闭——否则分不清"短跑是环境还是改动"。
    if constexpr (N == 7 || N == 20 || N == 21 || N == 24 || N == 39) {
        static const bool slot_fix = []() {
            char b[8] = {0};
            return GetEnvironmentVariableA("XBGTASIX_SLOT_FIX", b, sizeof(b)) > 0 && b[0] == '1';
        }();
        if (slot_fix) {
            if constexpr (N == 7) return reinterpret_cast<Slot>(&get_node_count_x);
            if constexpr (N == 20) return reinterpret_cast<Slot>(&create_rtv);
            if constexpr (N == 21) return reinterpret_cast<Slot>(&create_dsv);
            if constexpr (N == 24) return reinterpret_cast<Slot>(&copy_descriptors_simple_x);
            if constexpr (N == 39) return reinterpret_cast<Slot>(&create_query_heap_x);
        }
    }
    if constexpr (N == kCustomHeapPropertiesSlot)
        return reinterpret_cast<Slot>(&custom_heap_properties);
    if constexpr (N == kQueueOrOpenHeapSlot)
        return reinterpret_cast<Slot>(&queue_or_open_heap);
    if constexpr (N == kXboxCreateCommandListSlot)
        return reinterpret_cast<Slot>(&create_command_list_x);
    if constexpr (N == 78) return reinterpret_cast<Slot>(&set_frame_interval_x);
    if constexpr (N == 79) return reinterpret_cast<Slot>(&schedule_frame_event_x);
    if constexpr (N == 80) return reinterpret_cast<Slot>(&wait_frame_event_x);
    if constexpr (N == 81) return reinterpret_cast<Slot>(&frame_statistics_x);
    // 主机 PSO 相关槽：55/60/61/62/66/67 走带完整参数 dump 的专用桩（仍是 E_NOTIMPL，
    // 但打出槽号、调用方 RVA、8 个参数、可读指针的前 64 B 与桌面 desc 形状自检）。
    if constexpr (is_host_pso_slot(N))
        if constexpr (N == 62) {
            return reinterpret_cast<Slot>(&create_compute_pso_x);
        } else {
            return reinterpret_cast<Slot>(&host_pso_slot_stub<N>);
        }
    // 主机扩展槽（>= 44）在 PC 设备上**不存在**，按同号转发会把参数喂给别的方法
    // （实测 slot 70 直接崩在 D3D12Core）。未实现的一律走"明确失败 + 记一次"，
    // 让游戏走它自己的降级/报错路径，而不是在驱动内部炸掉。
    if constexpr (N == 41) return reinterpret_cast<Slot>(&create_command_signature_x);
    if constexpr (N == 36) return reinterpret_cast<Slot>(&create_fence_x);
    // 槽 57 探针：实测返回"哑对象"后行数反而从 12716 掉到 12439，且仍崩在同一处，
    // 所以默认关闭。要用就 XBGTASIX_SLOT57=1（记录参数 + 给哑对象）。
    if constexpr (N == 57) {
        static const bool on = []() {
            char b[8] = {0};
            return GetEnvironmentVariableA("XBGTASIX_SLOT57", b, sizeof(b)) > 0 && b[0] == '1';
        }();
        if (on) return reinterpret_cast<Slot>(&slot57_probe);
    }
    if constexpr (N == 74) return reinterpret_cast<Slot>(&slot74_ok);
    if constexpr (N == 132) return reinterpret_cast<Slot>(&slot132_ok);
    if constexpr (N >= 44) return reinterpret_cast<Slot>(&device_extension_stub_n<N>);
    if (slot_probe_on()) return reinterpret_cast<Slot>(&slot_probe_forward<N>);  // 仅诊断用
    return reinterpret_cast<Slot>(&forward_slot<N>);
}

template <std::size_t... N>
std::array<Slot, sizeof...(N)> make_vtable(std::index_sequence<N...>) {
    return {device_slot<N>()...};
}

}  // namespace detail

inline void* wrap_device(IUnknown* owned_pc_ref, int version) {
    static const auto vtable = detail::make_vtable(std::make_index_sequence<kDeviceSlots>{});
    auto* proxy = new (std::nothrow) detail::DeviceProxy{vtable.data(), owned_pc_ref, version};
    if (!proxy) owned_pc_ref->Release();
    return proxy;
}

}  // namespace xbgtasix::d3d12
