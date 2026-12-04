// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <array>
#include <cstddef>
#include <cstdint>

namespace xbgtasix::acp {

struct Message {
    std::uint32_t kind;
    std::uint32_t dropped;
    std::uint32_t usec;
    std::array<std::uint8_t, 16> data;
};
static_assert(sizeof(Message) == 28 && offsetof(Message, data) == 12);

struct Interface;
struct Methods {
    HRESULT (WINAPI* connect)(Interface*, UINT commands, UINT messages);
    HRESULT (WINAPI* disconnect)(Interface*);
    HRESULT (WINAPI* submit)(Interface*, UINT command, UINT64 id, UINT frame,
                             const void* payload, UINT notification);
    bool (WINAPI* pop_message)(Interface*, Message*);
    UINT (WINAPI* message_count)(Interface*);
    void (WINAPI* release)(Interface*);
};

}  // namespace xbgtasix::acp
