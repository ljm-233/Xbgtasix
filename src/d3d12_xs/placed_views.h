// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstddef>
#include <mutex>
#include <vector>

#include "descriptor_heap_abi.h"

namespace xbgtasix::d3d12::detail {

// CreatePlacedRawShaderResourceViewX can target a record in title memory.
// The title copies that record into a shader-visible table before binding it.
class PlacedRawViews {
public:
    bool record(ID3D12Device* device, ID3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                D3D12_CPU_DESCRIPTOR_HANDLE guest) {
        MEMORY_BASIC_INFORMATION memory{};
        if (!guest.ptr || !VirtualQuery(reinterpret_cast<const void*>(guest.ptr), &memory, sizeof(memory)) ||
            memory.State != MEM_COMMIT || (memory.Protect & PAGE_GUARD) ||
            ((memory.Protect & 0xff) != PAGE_READWRITE && (memory.Protect & 0xff) != PAGE_WRITECOPY))
            return false;
        const auto offset = guest.ptr - reinterpret_cast<SIZE_T>(memory.BaseAddress);
        if (offset >= memory.RegionSize || sizeof(Marker) > memory.RegionSize - offset) return false;
        const auto direct = guest_gpu_descriptor_cpu(guest.ptr);
        std::lock_guard lock(mutex_);
        const Marker marker{signature(), views_.size() + 1};
        views_.push_back({resource, desc});
        SIZE_T written = 0;
        if (!WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(guest.ptr), &marker,
                                sizeof(marker), &written) || written != sizeof(marker)) {
            views_.pop_back();
            return false;
        }
        if (direct.ptr) device->CreateShaderResourceView(resource, &desc, direct);
        return true;
    }

    bool materialize(ID3D12Device* device, UINT64 guest) {
        const auto native = guest_gpu_descriptor_cpu(guest);
        if (!native.ptr) return false;
        Marker marker{};
        SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(guest), &marker,
                               sizeof(marker), &read) || read != sizeof(marker) ||
            marker.signature != signature() || marker.id == 0) return false;
        std::lock_guard lock(mutex_);
        if (marker.id > views_.size()) return false;
        const auto& view = views_[marker.id - 1];
        device->CreateShaderResourceView(view.resource.Get(), &view.desc, native);
        return true;
    }

private:
    struct Marker { UINT64 signature, id; };
    struct View {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc;
    };

    UINT64 signature() const { return UINT64{0x5842475453525601} ^ reinterpret_cast<UINT64>(this); }

    std::mutex mutex_;
    std::vector<View> views_;
};

}  // namespace xbgtasix::d3d12::detail
