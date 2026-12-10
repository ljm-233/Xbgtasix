// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace xbgtasix::d3d12::detail {

class TableDescriptorSlots {
public:
    static constexpr UINT capacity = 8192;

    explicit TableDescriptorSlots(UINT first) : first_(first) {}

    UINT acquire() {
        std::lock_guard lock(mutex_);
        if (free_count_) return free_[--free_count_];
        if (allocated_ == capacity) return UINT_MAX;
        return first_ + allocated_++;
    }

    void release(UINT slot) {
        std::lock_guard lock(mutex_);
        free_[free_count_++] = slot;
    }

private:
    const UINT first_;
    std::mutex mutex_;
    std::array<UINT, capacity> free_{};
    UINT free_count_ = 0;
    UINT allocated_ = 0;
};

class TableScratch {
    using Resource = Microsoft::WRL::ComPtr<ID3D12Resource>;

    struct Page {
        Resource buffer;
        std::byte* mapped = nullptr;
        UINT used = 0;
    };

    struct Descriptor {
        std::shared_ptr<TableDescriptorSlots> slots;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
        UINT index;
    };

public:
    ~TableScratch() {
        reset();
        for (auto& page : pages_) page.buffer->Unmap(0, nullptr);
    }

    void reset() {
        // A successful command allocator reset follows GPU completion of
        // its work. A command-list reset alone cannot recycle these views.
        for (const auto& descriptor : descriptors_) descriptor.slots->release(descriptor.index);
        descriptors_.clear();
        for (auto& page : pages_) page.used = 0;
        page_index_ = 0;
    }

    bool store(ID3D12Device* device, const void* data, UINT size,
               ID3D12Resource*& buffer, UINT& offset) {
        constexpr UINT alignment = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
        if (!size || size > page_size_) return false;
        const UINT aligned = (size + alignment - 1) & ~(alignment - 1);
        if (page_index_ < pages_.size() && aligned > page_size_ - pages_[page_index_].used)
            ++page_index_;
        if (page_index_ == pages_.size() && !add_page(device)) return false;

        auto& page = pages_[page_index_];
        offset = page.used;
        buffer = page.buffer.Get();
        std::memcpy(page.mapped + offset, data, size);
        std::memset(page.mapped + offset + size, 0, aligned - size);
        page.used += aligned;
        return true;
    }

    UINT allocate(const std::shared_ptr<TableDescriptorSlots>& slots, ID3D12DescriptorHeap* heap) {
        if (!slots) return UINT_MAX;
        const auto index = slots->acquire();
        if (index == UINT_MAX) return UINT_MAX;
        try {
            descriptors_.push_back({slots, heap, index});
        } catch (const std::bad_alloc&) {
            slots->release(index);
            return UINT_MAX;
        }
        return index;
    }

private:
    bool add_page(ID3D12Device* device) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = page_size_;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_UPLOAD;
        props.CreationNodeMask = props.VisibleNodeMask = 1;
        Resource buffer;
        if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer)))) return false;
        const D3D12_RANGE no_reads{0, 0};
        void* mapped = nullptr;
        if (FAILED(buffer->Map(0, &no_reads, &mapped))) return false;
        try {
            pages_.push_back({buffer, static_cast<std::byte*>(mapped)});
        } catch (const std::bad_alloc&) {
            buffer->Unmap(0, nullptr);
            return false;
        }
        return true;
    }

    static constexpr UINT page_size_ = 64 * 1024;
    std::vector<Page> pages_;
    std::vector<Descriptor> descriptors_;
    SIZE_T page_index_ = 0;
};

inline bool read_table_cbv(UINT64 record, UINT required, UINT64& address, UINT& bytes) {
    // Inline Xbox CBVs carry a GPU address and a size in 16-byte units.
    // The observed buffer format uses these tag bits in the two qwords.
    constexpr UINT64 address_tag = 0x0010000000000000ull;
    constexpr UINT64 format_tag = 0x0002403c00000000ull;
    UINT64 words[2]{};
    SIZE_T copied = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(record), words,
                           sizeof(words), &copied) || copied != sizeof(words)) return false;
    if ((words[0] & ~(address_tag - 1)) != address_tag || (words[0] & 15) ||
        (words[1] & 0xffffffff00000000ull) != format_tag) return false;
    const UINT64 location = words[0] & (address_tag - 1);
    const UINT count = static_cast<UINT>(words[1]);
    if (!location || !count || count > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT ||
        required > count * 16) return false;
    address = location;
    bytes = count * 16;
    return true;
}

}  // namespace xbgtasix::d3d12::detail
