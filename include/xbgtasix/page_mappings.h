// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

namespace xbgtasix {

inline constexpr std::uint64_t kGpuPageSize = 0x10000;

enum class PageMappingKind : std::uint32_t {
    Increment,
    Repeat,
    Unmap,
    Skip,
};

struct PageMappingRange {
    PageMappingKind kind;
    std::uint32_t first_page;
    std::uint32_t page_count;
};

struct PageMappingBatch {
    std::uint64_t destination;
    std::uint32_t range_count;
    const PageMappingRange* ranges;
};

static_assert(sizeof(PageMappingRange) == 12);
static_assert(sizeof(PageMappingBatch) == 24 && offsetof(PageMappingBatch, ranges) == 16);

}  // namespace xbgtasix
