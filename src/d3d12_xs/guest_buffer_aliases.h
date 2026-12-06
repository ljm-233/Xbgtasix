// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "xbgtasix/trace.h"

namespace xbgtasix::d3d12::detail {

class GuestBufferAliases {
    using Buffer = Microsoft::WRL::ComPtr<ID3D12Resource>;

    struct Span {
        UINT64 base;
        UINT64 bytes;

        bool contains(UINT64 address, UINT64 count) const {
            return address >= base && address - base < bytes && count <= bytes - (address - base);
        }
    };

    struct Alias {
        Span span;
        Buffer buffer;
    };

    struct Region {
        Span span;
        std::vector<Alias> aliases;
    };

    // A native logical buffer owns its registration and the imported buffers.
    // The registry never holds a strong reference to native resources.
    class Registration final : public IUnknown {
    public:
        explicit Registration(std::shared_ptr<Region> region) : region_(std::move(region)) {}

        HRESULT WINAPI QueryInterface(REFIID iid, void** out) override {
            if (!out) return E_POINTER;
            *out = nullptr;
            if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        ULONG WINAPI AddRef() override { return ++refs_; }
        ULONG WINAPI Release() override {
            const auto count = --refs_;
            if (!count) delete this;
            return count;
        }

    private:
        std::shared_ptr<Region> region_;
        std::atomic<ULONG> refs_{1};
    };

public:
    struct View {
        Buffer resource;
        UINT64 offset = 0;
    };

    void add(ID3D12Resource* logical, const void* guest_base, UINT64 bytes) {
        if (!guest_base || !bytes) return;
        try {
            auto region = std::make_shared<Region>();
            region->span = {reinterpret_cast<UINT64>(guest_base), bytes};
            Microsoft::WRL::ComPtr<IUnknown> token;
            token.Attach(new Registration(region));
            constexpr GUID key{0xfa5fc22b, 0xe23f, 0x49e1, {0xb7, 0x99, 0x8c, 0xb8, 0xda, 0xeb, 0x07, 0x43}};
            if (FAILED(logical->SetPrivateDataInterface(key, token.Get()))) return;
            std::lock_guard lock(mutex_);
            std::erase_if(regions_, [](const auto& entry) { return entry.expired(); });
            regions_.push_back(region);
        } catch (const std::bad_alloc&) {
            xbgtasix::logf("[d3d12_xs] Cannot register guest buffer: out of memory");
        }
    }

    HRESULT translate_read(ID3D12Device* device, D3D12_GPU_VIRTUAL_ADDRESS& address, UINT64 bytes,
                           View* view = nullptr) {
        if (!address || !bytes) return S_FALSE;
        std::lock_guard lock(mutex_);
        for (auto it = regions_.rbegin(); it != regions_.rend(); ++it) {
            const auto region = it->lock();
            if (!region || !region->span.contains(address, 1)) continue;
            if (!region->span.contains(address, bytes)) return E_INVALIDARG;
            for (const auto& alias : region->aliases) {
                if (!alias.span.contains(address, bytes)) continue;
                const UINT64 offset = address - alias.span.base;
                if (view) *view = {alias.buffer, offset};
                address = alias.buffer->GetGPUVirtualAddress() + offset;
                return S_OK;
            }
            return import(device, *region, address, bytes, view);
        }
        return S_FALSE;
    }

    HRESULT translate_committed_read(ID3D12Device* device, D3D12_GPU_VIRTUAL_ADDRESS& address,
                                     UINT64 bytes, View* view = nullptr) {
        MEMORY_BASIC_INFORMATION info{};
        if (!address || !bytes ||
            !VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) ||
            info.State != MEM_COMMIT || info.Type != MEM_PRIVATE ||
            (info.Protect & PAGE_GUARD) || (info.Protect & 0xff) != PAGE_READWRITE) {
            return S_FALSE;
        }

        std::lock_guard lock(mutex_);
        for (const auto& alias : committed_.aliases) {
            if (!alias.span.contains(address, bytes)) continue;
            const UINT64 offset = address - alias.span.base;
            if (view) *view = {alias.buffer, offset};
            address = alias.buffer->GetGPUVirtualAddress() + offset;
            return S_OK;
        }
        // These constant buffers have no logical resource that can own the alias.
        // Keep the imported allocations alive with their device and its descriptors.
        return import(device, committed_, address, bytes, view);
    }

private:
    static HRESULT import(ID3D12Device* device, Region& region,
                          D3D12_GPU_VIRTUAL_ADDRESS& address, UINT64 bytes, View* view) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return E_INVALIDARG;
        // A query at an interior address can describe only the pages from
        // that page onward. OpenExistingHeap requires the allocation base.
        const auto* allocation = info.AllocationBase;
        if (!VirtualQuery(allocation, &info, sizeof(info)) || info.BaseAddress != allocation ||
            info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return E_INVALIDARG;
        const Span span{reinterpret_cast<UINT64>(info.BaseAddress), info.RegionSize};
        if (!span.contains(address, bytes)) return E_INVALIDARG;

        Microsoft::WRL::ComPtr<ID3D12Device3> dev3;
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dev3));
        if (FAILED(hr)) return hr;
        Microsoft::WRL::ComPtr<ID3D12Heap> heap;
        hr = dev3->OpenExistingHeapFromAddress(info.BaseAddress, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) return hr;
        const auto heap_desc = heap->GetDesc();
        if (heap_desc.SizeInBytes < span.bytes) return E_INVALIDARG;

        // The logical Xbox buffer can span several CPU allocations. Import
        // just this committed allocation and bind its GPU address plus offset.
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = span.bytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (heap_desc.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        Buffer buffer;
        hr = dev3->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
                                        nullptr, IID_PPV_ARGS(&buffer));
        if (FAILED(hr)) return hr;
        const D3D12_RANGE no_access{0, 0};
        void* mapped = nullptr;
        hr = buffer->Map(0, &no_access, &mapped);
        if (FAILED(hr)) return hr;
        buffer->Unmap(0, &no_access);
        // Some backends emulate OpenExistingHeap with independent memory.
        // Only use this path if Map exposes the actual guest allocation.
        if (mapped != info.BaseAddress) return E_NOTIMPL;

        const UINT64 gpu_address = buffer->GetGPUVirtualAddress();
        if (!gpu_address) return E_FAIL;
        try {
            region.aliases.push_back({span, std::move(buffer)});
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        xbgtasix::logf("[d3d12_xs] Xbox buffer memory cpu=%p bytes=0x%llx -> gpu=0x%llx",
                       info.BaseAddress, static_cast<unsigned long long>(span.bytes),
                       static_cast<unsigned long long>(gpu_address));
        const UINT64 offset = address - span.base;
        if (view) *view = {region.aliases.back().buffer, offset};
        address = gpu_address + offset;
        return S_OK;
    }

    Region committed_{};
    std::mutex mutex_;
    std::vector<std::weak_ptr<Region>> regions_;
};

}  // namespace xbgtasix::d3d12::detail
