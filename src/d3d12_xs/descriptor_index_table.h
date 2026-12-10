// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <mutex>

namespace xbgtasix::d3d12::detail {

inline constexpr UINT kLarpTableSlot = 252;
inline constexpr UINT kLarpTableRecordBytes = 32;

inline bool descriptor_table_word(UINT64 heap_start, UINT count, UINT native_stride,
                                  UINT guest_stride, UINT64 table_start, UINT entry_offset,
                                  UINT& table_word) {
    if (!heap_start || !native_stride || !guest_stride || guest_stride % kLarpTableRecordBytes ||
        table_start < heap_start) return false;
    const UINT64 delta = table_start - heap_start;
    const UINT64 first = delta / native_stride;
    if (delta % native_stride || first >= count || entry_offset % guest_stride ||
        entry_offset / guest_stride >= count - first || first * guest_stride > UINT_MAX) return false;
    // The translator divides this encoded byte address by 32, then loads
    // a dword from t252 for that descriptor record.
    table_word = static_cast<UINT>(first * guest_stride);
    return true;
}

inline D3D12_GPU_VIRTUAL_ADDRESS descriptor_index_table(ID3D12Device* device,
        ID3D12DescriptorHeap* heap, UINT count, UINT guest_stride) {
    constexpr GUID key{0x838d86cb, 0x449e, 0x431e, {0xb0, 0x92, 0x4d, 0x15, 0xe0, 0xed, 0xc5, 0x34}};
    if (!device || !heap || !count || guest_stride % kLarpTableRecordBytes) return 0;
    const UINT records = guest_stride / kLarpTableRecordBytes;
    if (!records || UINT64{count} * guest_stride > UINT_MAX) return 0;
    // Keep the immutable lookup with the native heap. Recording and later
    // submission both use that same heap, so no scratch allocation is recycled.
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    ID3D12Resource* existing = nullptr;
    UINT size = sizeof(existing);
    if (SUCCEEDED(heap->GetPrivateData(key, &size, &existing)) && existing) {
        Microsoft::WRL::ComPtr<ID3D12Resource> table;
        table.Attach(existing);
        return table->GetGPUVirtualAddress();
    }

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = UINT64{count} * records * sizeof(UINT);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES upload{};
    upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    upload.CreationNodeMask = upload.VisibleNodeMask = heap->GetDesc().NodeMask;
    if (!upload.CreationNodeMask) upload.CreationNodeMask = upload.VisibleNodeMask = 1;
    Microsoft::WRL::ComPtr<ID3D12Resource> table;
    if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&table)))) return 0;
    const D3D12_RANGE no_reads{0, 0};
    void* mapped = nullptr;
    if (FAILED(table->Map(0, &no_reads, &mapped))) return 0;
    auto* words = static_cast<UINT*>(mapped);
    for (UINT index = 0; index < count; ++index) {
        for (UINT record = 0; record < records; ++record)
            words[SIZE_T{index} * records + record] = index;
    }
    table->Unmap(0, nullptr);
    if (FAILED(heap->SetPrivateDataInterface(key, table.Get()))) return 0;
    return table->GetGPUVirtualAddress();
}

}  // namespace xbgtasix::d3d12::detail
