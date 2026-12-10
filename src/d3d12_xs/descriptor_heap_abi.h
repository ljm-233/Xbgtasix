// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <vector>
#include <new>

#include "xbgtasix/trace.h"
#include "abi/config.h"
#if defined(XBGTASIX_SHADER_BRIDGE)
#include "descriptor_table_scratch.h"
#endif

namespace xbgtasix::d3d12::detail {

struct DescriptorHeapProxy;
inline void forget_descriptor_heap(SIZE_T base);

inline UINT guest_descriptor_increment(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    const UINT native = device->GetDescriptorHandleIncrementSize(type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && cfg::get().view_stride64)
        return std::max(native, 64u);
    return native;
}

struct DescriptorHeapVtable {
    HRESULT (WINAPI* query_interface)(DescriptorHeapProxy*, REFIID, void**);
    ULONG (WINAPI* add_ref)(DescriptorHeapProxy*);
    ULONG (WINAPI* release)(DescriptorHeapProxy*);
    HRESULT (WINAPI* get_private_data)(DescriptorHeapProxy*, REFGUID, UINT*, void*);
    HRESULT (WINAPI* set_private_data)(DescriptorHeapProxy*, REFGUID, UINT, const void*);
    HRESULT (WINAPI* set_private_data_interface)(DescriptorHeapProxy*, REFGUID, const IUnknown*);
    HRESULT (WINAPI* set_name)(DescriptorHeapProxy*, LPCWSTR);
    HRESULT (WINAPI* get_device)(DescriptorHeapProxy*, REFIID, void**);
    D3D12_DESCRIPTOR_HEAP_DESC* (WINAPI* get_desc)(DescriptorHeapProxy*, D3D12_DESCRIPTOR_HEAP_DESC*);
    SIZE_T (WINAPI* get_cpu_start)(DescriptorHeapProxy*);
    UINT64 (WINAPI* get_gpu_start)(DescriptorHeapProxy*);
};
static_assert(offsetof(DescriptorHeapVtable, get_cpu_start) == 9 * sizeof(void*));
static_assert(offsetof(DescriptorHeapVtable, get_gpu_start) == 10 * sizeof(void*));

struct DescriptorHeapProxy {
    const DescriptorHeapVtable* vtable;
    ID3D12DescriptorHeap* pc;
    IUnknown* xbox_device;
    std::atomic<ULONG> refs{1};
    // 主机"标题内存描述符堆"语义：CPU 句柄必须是标题预留 VA 里的地址（实测游戏会断言）。
    // virtual_base 非空时，GetCPUDescriptorHandleForHeapStart 返回它而不是 PC 的真实地址。
    // 尚未做句柄翻译：用这个句柄建视图时还需要把 offset 映射回 PC 堆（见 docs/rendering.md）。
    SIZE_T virtual_cpu_base = 0;
    bool owned_cpu_memory = false;
    bool shader_visible = false;
    UINT guest_count = 0;
#if defined(XBGTASIX_SHADER_BRIDGE)
    std::shared_ptr<TableDescriptorSlots> table_slots;
#endif
    mutable int logged_cpu_start = 0;   // 诊断：只记一次

    static bool supports(REFIID iid) {
        return iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Object) ||
            iid == __uuidof(ID3D12DeviceChild) || iid == __uuidof(ID3D12Pageable) ||
            iid == __uuidof(ID3D12DescriptorHeap);
    }

    static HRESULT WINAPI query_interface(DescriptorHeapProxy* self, REFIID iid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!DescriptorHeapProxy::supports(iid)) {
            const auto* g = reinterpret_cast<const unsigned char*>(&iid);
            xbgtasix::logf("[d3d12_xs] 堆 QI 被拒 iid={%08X-%04X-%04X-%02X%02X-...}（游戏在找别的接口）",
                           *reinterpret_cast<const uint32_t*>(g),
                           *reinterpret_cast<const uint16_t*>(g + 4),
                           *reinterpret_cast<const uint16_t*>(g + 6), g[8], g[9]);
            return E_NOINTERFACE;
        }
        add_ref(self);
        *out = self;
        return S_OK;
    }

    static ULONG WINAPI add_ref(DescriptorHeapProxy* self) {
        return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static ULONG WINAPI release(DescriptorHeapProxy* self) {
        const ULONG refs = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (refs == 0) {
            if (self->virtual_cpu_base) forget_descriptor_heap(self->virtual_cpu_base);
            if (self->owned_cpu_memory)
                VirtualFree(reinterpret_cast<void*>(self->virtual_cpu_base), 0, MEM_RELEASE);
            self->pc->Release();
            self->xbox_device->Release();
            delete self;
        }
        return refs;
    }

    static HRESULT WINAPI get_private_data(DescriptorHeapProxy* self, REFGUID key, UINT* size,
                                            void* data) {
        return self->pc->GetPrivateData(key, size, data);
    }

    static HRESULT WINAPI set_private_data(DescriptorHeapProxy* self, REFGUID key, UINT size,
                                            const void* data) {
        return self->pc->SetPrivateData(key, size, data);
    }

    static HRESULT WINAPI set_private_data_interface(DescriptorHeapProxy* self, REFGUID key,
                                                      const IUnknown* object) {
        return self->pc->SetPrivateDataInterface(key, object);
    }

    static HRESULT WINAPI set_name(DescriptorHeapProxy* self, LPCWSTR name) {
        return self->pc->SetName(name);
    }

    static HRESULT WINAPI get_device(DescriptorHeapProxy* self, REFIID iid, void** out) {
        return self->xbox_device->QueryInterface(iid, out);
    }

    static D3D12_DESCRIPTOR_HEAP_DESC* WINAPI get_desc(DescriptorHeapProxy* self,
                                                      D3D12_DESCRIPTOR_HEAP_DESC* out) {
        *out = self->pc->GetDesc();
        out->NumDescriptors = self->guest_count;
        return out;
    }

    // The title expects the handles in RAX with only the heap in RCX. Desktop
    // COM writes each handle into an explicit aggregate return buffer.
    static SIZE_T WINAPI get_cpu_start(DescriptorHeapProxy* self) {
        const SIZE_T v = self->virtual_cpu_base ? self->virtual_cpu_base
                                                : self->pc->GetCPUDescriptorHandleForHeapStart().ptr;
        if (!self->logged_cpu_start) {
            self->logged_cpu_start = 1;
            xbgtasix::logf("[d3d12_xs] 堆 proxy=%p 的 GetCPUDescriptorHandleForHeapStart -> %p"
                           "（virtual_base=%p，真实=%p）",
                           self, reinterpret_cast<void*>(v),
                           reinterpret_cast<void*>(self->virtual_cpu_base),
                           reinterpret_cast<void*>(self->pc->GetCPUDescriptorHandleForHeapStart().ptr));
        }
        return v;
    }

    static UINT64 WINAPI get_gpu_start(DescriptorHeapProxy* self) {
        if (!self->shader_visible) return 0;
        if (self->virtual_cpu_base) return static_cast<UINT64>(self->virtual_cpu_base);
        return self->pc->GetGPUDescriptorHandleForHeapStart().ptr;
    }
};

// Guest handles have a guest stride. D3D12 handles have the underlying driver's
// stride and valid capacity. Keep both sizes when translating a descriptor index.
struct DescriptorHandleMap {
    SIZE_T virtual_base;
    SIZE_T virtual_size;
    SIZE_T real_base;
    UINT64 real_gpu_base;
    UINT native_increment;
    UINT guest_increment;
    UINT native_count;
};

inline std::vector<DescriptorHandleMap>& handle_maps() {
    static std::vector<DescriptorHandleMap> maps;
    return maps;
}

inline std::mutex& descriptor_maps_mutex() {
    static std::mutex mutex;
    return mutex;
}

inline void forget_descriptor_heap(SIZE_T base) {
    std::lock_guard lock(descriptor_maps_mutex());
    std::erase_if(handle_maps(), [base](const auto& entry) { return entry.virtual_base == base; });
}

inline UINT64 descriptor_offset(const DescriptorHandleMap& map, UINT64 offset, UINT count = 1) {
    const UINT64 index = offset / map.guest_increment;
    const UINT64 within = offset % map.guest_increment;
    if (index >= map.native_count || count > map.native_count - index ||
        within >= map.native_increment) return UINT64_MAX;
    return index * map.native_increment + within;
}

inline D3D12_CPU_DESCRIPTOR_HANDLE translate_cpu(D3D12_CPU_DESCRIPTOR_HANDLE h, UINT count = 1) {
    if (!h.ptr) return h;
    std::lock_guard lock(descriptor_maps_mutex());
    for (const auto& map : handle_maps()) {
        if (h.ptr >= map.virtual_base && h.ptr - map.virtual_base < map.virtual_size) {
            const auto offset = descriptor_offset(map, h.ptr - map.virtual_base, count);
            return {offset == UINT64_MAX ? 0 : map.real_base + offset};
        }
    }
    return h;
}

inline UINT64 translate_gpu(UINT64 h) {
    if (!h) return h;
    std::lock_guard lock(descriptor_maps_mutex());
    for (const auto& map : handle_maps()) {
        if (!map.real_gpu_base) continue;
        if (h >= map.virtual_base && h - map.virtual_base < map.virtual_size) {
            const auto offset = descriptor_offset(map, h - map.virtual_base);
            return offset == UINT64_MAX ? 0 : map.real_gpu_base + offset;
        }
    }
    return h;
}

inline D3D12_CPU_DESCRIPTOR_HANDLE guest_gpu_descriptor_cpu(UINT64 h) {
    std::lock_guard lock(descriptor_maps_mutex());
    for (const auto& map : handle_maps()) {
        if (!map.real_gpu_base || h < map.virtual_base || h - map.virtual_base >= map.virtual_size)
            continue;
        const auto offset = descriptor_offset(map, h - map.virtual_base);
        return {offset == UINT64_MAX ? 0 : map.real_base + offset};
    }
    return {};
}

inline constexpr DescriptorHeapVtable descriptor_heap_vtable{
    DescriptorHeapProxy::query_interface, DescriptorHeapProxy::add_ref, DescriptorHeapProxy::release,
    DescriptorHeapProxy::get_private_data, DescriptorHeapProxy::set_private_data,
    DescriptorHeapProxy::set_private_data_interface, DescriptorHeapProxy::set_name,
    DescriptorHeapProxy::get_device, DescriptorHeapProxy::get_desc,
    DescriptorHeapProxy::get_cpu_start, DescriptorHeapProxy::get_gpu_start,
};

// PC 上"着色器可见 CBV/SRV/UAV 堆"的硬上限（D3D12 Tier-2 = 1,000,000）。
// 实测：游戏按可用显存算堆大小，RTX 5060 上要 1,245,184 项，
// 桌面 D3D12 直接 E_INVALIDARG（0x80070057）；同一份代码在 Intel 核显上只要
// 802,816 项就创建成功了。所以这里对请求量做钳制，并**大声记录**——
// 因为钳制会让游戏以为自己有更多描述符，是已知的有损折中（见 docs/rendering.md）。
inline UINT clamp_descriptor_count(ID3D12Device* pc, const D3D12_DESCRIPTOR_HEAP_DESC* desc) {
    constexpr UINT kPcShaderVisibleMax = 1000000;   // Tier-2 上限
    UINT n = desc->NumDescriptors;
    if (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        if (desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && n > kPcShaderVisibleMax) {
            xbgtasix::logf("[d3d12_xs] 描述符堆请求 %u 项 > PC 上限 %u → 钳制（游戏以为有 %u 项）",
                           n, kPcShaderVisibleMax, n);
            n = kPcShaderVisibleMax;
        }
    }
    (void)pc;
    return n;
}

inline HRESULT create_descriptor_heap_proxy(ID3D12Device* pc, IUnknown* xbox_device,
    const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID iid, void** out) {
    if (!out) return pc->CreateDescriptorHeap(desc, iid, nullptr);
    *out = nullptr;
    if (!DescriptorHeapProxy::supports(iid)) return E_NOINTERFACE;
    if (!desc) return E_INVALIDARG;

    D3D12_DESCRIPTOR_HEAP_DESC adjusted = *desc;
    adjusted.NumDescriptors = clamp_descriptor_count(pc, desc);
    const UINT title_count = adjusted.NumDescriptors;
#if defined(XBGTASIX_SHADER_BRIDGE)
    constexpr UINT max_views = D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2;
    const bool with_table = cfg::get().larp_tables && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) &&
        title_count <= max_views - TableDescriptorSlots::capacity;
    if (with_table) adjusted.NumDescriptors += TableDescriptorSlots::capacity;
#endif
    const D3D12_DESCRIPTOR_HEAP_DESC* use = &adjusted;

    void* native = nullptr;
    const HRESULT hr = pc->CreateDescriptorHeap(use, __uuidof(ID3D12DescriptorHeap), &native);
    if (FAILED(hr)) return hr;
    if (!native) return E_FAIL;

    auto* heap = static_cast<ID3D12DescriptorHeap*>(native);
    const UINT increment = pc->GetDescriptorHandleIncrementSize(desc->Type);
    const UINT guest_increment = guest_descriptor_increment(pc, desc->Type);
    const SIZE_T guest_size = static_cast<SIZE_T>(desc->NumDescriptors) * guest_increment;
    const bool visible = (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0;
    bool owned_cpu_memory = false;
    SIZE_T virtual_base = 0;

    if (visible && desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        using ReserveFn = void* (__cdecl*)(size_t, size_t);
        static const ReserveFn reserve = [] {
            const auto xmem = GetModuleHandleW(L"xmem.dll");
            return xmem ? reinterpret_cast<ReserveFn>(GetProcAddress(xmem, "XMemReserveDescriptorArena"))
                        : nullptr;
        }();
        if (reserve) virtual_base = reinterpret_cast<SIZE_T>(reserve(guest_size, 0x10000));
    }
    if (!virtual_base && guest_increment != increment) {
        virtual_base = reinterpret_cast<SIZE_T>(
            VirtualAlloc(nullptr, guest_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!virtual_base) {
            heap->Release();
            return E_OUTOFMEMORY;
        }
        owned_cpu_memory = true;
    }
    auto* proxy = new (std::nothrow) DescriptorHeapProxy{&descriptor_heap_vtable, heap, xbox_device};
    if (!proxy) {
        if (owned_cpu_memory) VirtualFree(reinterpret_cast<void*>(virtual_base), 0, MEM_RELEASE);
        heap->Release();
        return E_OUTOFMEMORY;
    }
    proxy->virtual_cpu_base = virtual_base;
    proxy->owned_cpu_memory = owned_cpu_memory;
    proxy->shader_visible = visible;
    proxy->guest_count = title_count;
    xbox_device->AddRef();
#if defined(XBGTASIX_SHADER_BRIDGE)
    if (with_table) {
        try {
            proxy->table_slots = std::make_shared<TableDescriptorSlots>(title_count);
        } catch (const std::bad_alloc&) {
            DescriptorHeapProxy::release(proxy);
            return E_OUTOFMEMORY;
        }
    }
#endif
    if (virtual_base) {
        try {
            const auto native_cpu = heap->GetCPUDescriptorHandleForHeapStart().ptr;
            const auto native_gpu = visible ? heap->GetGPUDescriptorHandleForHeapStart().ptr : 0;
            {
                std::lock_guard lock(descriptor_maps_mutex());
                handle_maps().push_back({
                    virtual_base, guest_size, native_cpu, native_gpu,
                    increment, guest_increment, title_count
                });
            }
            xbgtasix::logf("[d3d12_xs] descriptor heap guest=%p stride=%u count=%u -> native GPU=0x%llx stride=%u count=%u",
                reinterpret_cast<void*>(virtual_base), guest_increment, desc->NumDescriptors,
                static_cast<unsigned long long>(native_gpu), increment, adjusted.NumDescriptors);
        } catch (const std::bad_alloc&) {
            DescriptorHeapProxy::release(proxy);
            return E_OUTOFMEMORY;
        }
    }
    *out = proxy;
    return hr;
}

inline DescriptorHeapProxy* descriptor_heap_proxy(ID3D12DescriptorHeap* heap) {
    if (!heap) return nullptr;
    const DescriptorHeapVtable* vtable;
    std::memcpy(&vtable, heap, sizeof(vtable));
    return vtable == &descriptor_heap_vtable ? reinterpret_cast<DescriptorHeapProxy*>(heap) : nullptr;
}

inline ID3D12DescriptorHeap* unwrap_descriptor_heap(ID3D12DescriptorHeap* heap) {
    const auto* proxy = descriptor_heap_proxy(heap);
    return proxy ? proxy->pc : heap;
}

}  // namespace xbgtasix::d3d12::detail
