// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <mutex>

#include "xbgtasix/trace.h"

namespace xbgtasix::d3d12::diag {

// An opt-in comparison for title CPU constants. Every snapshot has an
// independent backing range kept until device destruction.
class ConstantSnapshots {
public:
    ~ConstantSnapshots() {
        if (mapped_) upload_->Unmap(0, nullptr);
    }

    HRESULT copy(ID3D12Device* device, UINT64 guest, UINT bytes,
                 D3D12_CONSTANT_BUFFER_VIEW_DESC& view) {
        constexpr UINT alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        constexpr UINT max_cbv = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;
        if (!bytes || bytes > max_cbv) return E_INVALIDARG;
        std::array<std::byte, max_cbv> data{};
        SIZE_T read = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(guest),
                               data.data(), bytes, &read) || read != bytes)
            return E_INVALIDARG;
        const UINT padded = (bytes + alignment - 1) & ~(alignment - 1);
        std::lock_guard lock(mutex_);
        if (!upload_) {
            D3D12_HEAP_PROPERTIES props{};
            props.Type = D3D12_HEAP_TYPE_UPLOAD;
            props.CreationNodeMask = props.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = capacity_;
            desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            HRESULT hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload_));
            if (FAILED(hr)) return hr;
            const D3D12_RANGE no_read{0, 0};
            void* mapped = nullptr;
            hr = upload_->Map(0, &no_read, &mapped);
            if (FAILED(hr)) {
                upload_.Reset();
                return hr;
            }
            mapped_ = static_cast<std::byte*>(mapped);
        }
        if (padded > capacity_ - used_) return E_OUTOFMEMORY;
        std::memcpy(mapped_ + used_, data.data(), padded);
        view = {upload_->GetGPUVirtualAddress() + used_, padded};
        used_ += padded;
        if (samples_++ < 12) {
            unsigned nonzero = 0;
            for (UINT i = 0; i < bytes; ++i) nonzero += (data[i] != std::byte{0});
            logf("[d3d12_xs] CBV snapshot guest=0x%llx bytes=%u nonzero=%u aligned=0x%llx",
                 static_cast<unsigned long long>(guest), bytes, nonzero,
                 static_cast<unsigned long long>(view.BufferLocation));
        }
        return S_OK;
    }

private:
    static constexpr SIZE_T capacity_ = 64u << 20;
    std::mutex mutex_;
    Microsoft::WRL::ComPtr<ID3D12Resource> upload_;
    std::byte* mapped_ = nullptr;
    SIZE_T used_ = 0;
    UINT samples_ = 0;
};

}  // namespace xbgtasix::d3d12::diag
