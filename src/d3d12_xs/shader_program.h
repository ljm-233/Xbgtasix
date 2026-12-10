// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

namespace xbgtasix::d3d12::detail {

inline constexpr std::uint16_t compute_shader_kind = 5;

inline bool shader_digest_matches(std::span<const std::byte> container, std::string_view digest) {
    constexpr std::size_t digest_bytes = 16;
    if (digest.size() != 2 * digest_bytes || container.size() < 32 ||
        std::memcmp(container.data(), "DXBC", 4) != 0) return false;
    constexpr std::string_view hex = "0123456789abcdef";
    const auto lower = [](char c) { return c >= 'A' && c <= 'F' ? static_cast<char>(c + ('a' - 'A')) : c; };
    for (std::size_t i = 0; i < digest_bytes; ++i) {
        const auto value = std::to_integer<unsigned>(container[4 + i]);
        if (lower(digest[2 * i]) != hex[value >> 4] || lower(digest[2 * i + 1]) != hex[value & 15])
            return false;
    }
    return true;
}

// Inspect executable parts, as in Larp's dxbc.rs/dxil.rs and Neo's shader/dxbc.cpp.
// Signature and reflection parts can be present regardless of the program stage.
inline std::optional<std::uint16_t> shader_program_kind(std::span<const std::byte> container) {
    constexpr std::size_t header_size = 32;
    constexpr std::size_t part_header_size = 8;
    constexpr std::size_t dxil_header_size = 24;
    const auto read_word = [](const std::byte* bytes) {
        std::uint32_t word;
        std::memcpy(&word, bytes, sizeof(word));
        return word;
    };
    if (container.size() < header_size || std::memcmp(container.data(), "DXBC", 4) != 0)
        return std::nullopt;

    const std::size_t total = read_word(container.data() + 24);
    if (total < header_size || total > container.size()) return std::nullopt;
    const std::size_t part_count = read_word(container.data() + 28);
    if (part_count > (total - header_size) / 4) return std::nullopt;
    const std::size_t table_end = header_size + 4 * part_count;

    std::optional<std::uint16_t> kind;
    for (std::size_t i = 0; i < part_count; ++i) {
        const std::size_t offset = read_word(container.data() + header_size + 4 * i);
        if (offset < table_end || offset > total || total - offset < part_header_size)
            return std::nullopt;
        const auto* part = container.data() + offset;
        const std::size_t size = read_word(part + 4);
        if (size > total - offset - part_header_size) return std::nullopt;
        const bool dxil = std::memcmp(part, "DXIL", 4) == 0;
        if (!dxil && std::memcmp(part, "SHEX", 4) != 0 && std::memcmp(part, "SHDR", 4) != 0)
            continue;
        if (kind || size < (dxil ? dxil_header_size : 8)) return std::nullopt;
        const auto* program = part + part_header_size;
        const std::size_t program_size = std::size_t{read_word(program + 4)} * 4;
        if (program_size < (dxil ? dxil_header_size : 8) || program_size > size)
            return std::nullopt;
        if (dxil) {
            // The bitcode offset is relative to the inner DXIL magic at byte 8.
            const std::size_t start = std::size_t{read_word(program + 16)} + 8;
            const std::size_t length = read_word(program + 20);
            if (std::memcmp(program + 8, "DXIL", 4) != 0 || start < dxil_header_size ||
                start > program_size || length < 4 || length > program_size - start ||
                std::memcmp(program + start, "BC\xc0\xde", 4) != 0) return std::nullopt;
        }
        kind = static_cast<std::uint16_t>(read_word(program) >> 16);
    }
    return kind;
}

}  // namespace xbgtasix::d3d12::detail
