// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "xbgtasix/trace.h"

namespace xbgtasix::d3d12::diag {

inline bool readback_enabled() {
    static const bool enabled = [] {
        char value[8]{};
        return GetEnvironmentVariableA("XBGTASIX_READBACK", value, sizeof(value)) > 0 && value[0] == '1';
    }();
    return enabled;
}

inline constexpr GUID kRenderTargetSource{
    0xc5e86c29, 0xf09a, 0x42bd, {0xb3, 0x6e, 0xf3, 0x14, 0x1b, 0xd8, 0x94, 0x0a}
};

inline void tag_render_target(ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc, UINT slot) {
    if (readback_enabled() && desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        resource->SetPrivateData(kRenderTargetSource, sizeof(slot), &slot);
    }
}

struct SampleTarget {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    UINT source_slot = 0;
};

class SampleTargets {
public:
    void set(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* resource) {
        UINT slot = 0;
        UINT size = sizeof(slot);
        const bool tracked = resource &&
            SUCCEEDED(resource->GetPrivateData(kRenderTargetSource, &size, &slot));
        std::lock_guard lock(mutex_);
        if (tracked) targets_[handle.ptr] = {resource, slot};
        else targets_.erase(handle.ptr);
    }

    SampleTarget get(D3D12_CPU_DESCRIPTOR_HANDLE handle) {
        std::lock_guard lock(mutex_);
        const auto entry = targets_.find(handle.ptr);
        return entry == targets_.end() ? SampleTarget{} : entry->second;
    }

private:
    std::mutex mutex_;
    std::unordered_map<SIZE_T, SampleTarget> targets_;
};

class RgbaReadback {
public:
    bool initialize(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT images) {
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
            images < 1 || images > 2) return false;
        switch (desc.Format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_UNORM:
                pixel_bytes_ = 4;
                rgb_mask_ = 0xffffff;
                break;
            case DXGI_FORMAT_R10G10B10A2_UNORM:
                pixel_bytes_ = 4;
                rgb_mask_ = 0x3fffffff;
                break;
            case DXGI_FORMAT_R11G11B10_FLOAT:
                pixel_bytes_ = 4;
                rgb_mask_ = 0xffffffff;
                break;
            case DXGI_FORMAT_R16G16B16A16_FLOAT:
                pixel_bytes_ = 8;
                rgb_mask_ = 0xffffffffffffULL;
                break;
            default:
                return false;
        }
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &location_, nullptr, nullptr, &bytes);
        if (!bytes || bytes == UINT64_MAX) return false;
        constexpr UINT alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        stride_ = (bytes + alignment - 1) & ~(UINT64{alignment} - 1);
        width_ = static_cast<UINT>(desc.Width);
        height_ = desc.Height;
        images_ = images;
        D3D12_RESOURCE_DESC readback{};
        readback.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readback.Width = stride_ * images;
        readback.Height = readback.DepthOrArraySize = readback.MipLevels = readback.SampleDesc.Count = 1;
        readback.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &readback,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer_)));
    }

    void record(ID3D12GraphicsCommandList* list, ID3D12Resource* source, UINT image) const {
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = source;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = buffer_.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = location_;
        to.PlacedFootprint.Offset += stride_ * image;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }

    void report(const char* label, UINT64 serial) const {
        if (!buffer_) return;
        const D3D12_RANGE read{0, stride_ * images_}, no_write{0, 0};
        void* mapped = nullptr;
        if (FAILED(buffer_->Map(0, &read, &mapped))) return;
        const auto* first = static_cast<const std::uint8_t*>(mapped);
        const auto* second = images_ == 2 ? first + stride_ : nullptr;
        const UINT row_pitch = location_.Footprint.RowPitch;
        UINT64 lit[2]{}, differences = 0;
        std::uint64_t rgb_hash = 0xcbf29ce484222325ULL;
        for (UINT y = 0; y < height_; ++y) {
            for (UINT x = 0; x < width_; ++x) {
                const SIZE_T offset = SIZE_T{y} * row_pitch + SIZE_T{x} * pixel_bytes_;
                const auto a = rgb(first + offset);
                lit[0] += a != 0;
                rgb_hash = (rgb_hash ^ a) * 0x100000001b3ULL;
                if (second) {
                    const auto b = rgb(second + offset);
                    lit[1] += b != 0;
                    differences += a != b;
                }
            }
        }
        buffer_->Unmap(0, &no_write);
        logf("[d3d12_xs] readback %s=%llu %ux%u images=%u RGB pixels=%llu/%llu different=%llu hash=%016llx",
             label, static_cast<unsigned long long>(serial), width_, height_, images_,
             static_cast<unsigned long long>(lit[0]), static_cast<unsigned long long>(lit[1]),
             static_cast<unsigned long long>(differences), static_cast<unsigned long long>(rgb_hash));
    }

private:
    UINT64 rgb(const std::uint8_t* pixel) const {
        UINT64 packed = 0;
        std::memcpy(&packed, pixel, pixel_bytes_);
        return packed & rgb_mask_;
    }

    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT location_{};
    UINT64 stride_ = 0;
    UINT width_ = 0, height_ = 0, images_ = 0;
    UINT pixel_bytes_ = 0;
    UINT64 rgb_mask_ = 0;
};

class DrawStatistics {
public:
    void begin(ID3D12Device* device, ID3D12GraphicsCommandList* list) {
        const D3D12_QUERY_HEAP_DESC queries{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, 0};
        if (FAILED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&queries_)))) return;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        desc.Height = desc.MipLevels = desc.DepthOrArraySize = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer_)))) {
            list->BeginQuery(queries_.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        }
    }

    void end(ID3D12GraphicsCommandList* list) {
        if (!buffer_) return;
        list->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        list->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, buffer_.Get(), 0);
    }

    void report(UINT target_slot, UINT64 serial, D3D12_PRIMITIVE_TOPOLOGY topology) const {
        if (!buffer_) return;
        D3D12_QUERY_DATA_PIPELINE_STATISTICS result{};
        const D3D12_RANGE read{0, sizeof(result)}, none{0, 0};
        void* data = nullptr;
        if (FAILED(buffer_->Map(0, &read, &data))) return;
        std::memcpy(&result, data, sizeof(result));
        buffer_->Unmap(0, &none);
        logf("[d3d12_xs] pipeline stats slot=%u draw=%llu topology=%u IA primitives=%llu VS=%llu "
             "GS=%llu clipped=%llu PS=%llu",
             target_slot, static_cast<unsigned long long>(serial), topology,
             static_cast<unsigned long long>(result.IAPrimitives),
             static_cast<unsigned long long>(result.VSInvocations),
             static_cast<unsigned long long>(result.GSInvocations),
             static_cast<unsigned long long>(result.CPrimitives),
             static_cast<unsigned long long>(result.PSInvocations));
    }

private:
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffer_;
};

}  // namespace xbgtasix::d3d12::diag
